#include "OracleSmsManager.h"

#include <ArduinoJson.h>
#include <LittleFS.h>
#include <sys/time.h>
#include "Logger.h"

namespace {
constexpr uint32_t kReceiptDays = 32;
constexpr uint64_t kValidClock = 1'700'000'000'000ULL;

struct Receipt {
  uint8_t id[16];
  uint8_t attempt;
  SmsSubmission result;
};
static_assert(sizeof(Receipt) == 18);

uint64_t clockMs() {
  timeval now{};
  gettimeofday(&now, nullptr);
  return uint64_t(now.tv_sec) * 1000 + now.tv_usec / 1000;
}

int hexDigit(char ch) {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
  return -1;
}

bool decodeId(const char *text, uint8_t (&out)[16]) {
  if (strlen(text) != 36) return false;
  size_t j = 0;
  for (size_t i = 0; i < 36;) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (text[i++] != '-') return false;
      continue;
    }
    int high = hexDigit(text[i++]);
    int low = hexDigit(text[i++]);
    if (high < 0 || low < 0) return false;
    out[j++] = uint8_t(high * 16 + low);
  }
  return j == sizeof(out);
}

bool validNumber(const char *text) {
  const size_t len = strlen(text);
  return len >= 9 && len <= 16 && text[0] == '+' && text[1] != '0' &&
         strspn(text + 1, "0123456789") == len - 1;
}

void journalPath(char (&name)[33], uint32_t day, bool simulation) {
  snprintf(name, sizeof(name), "/oracle-%c-%08lu.log", simulation ? 's' : 'l', (unsigned long)day);
}

void pruneJournal(uint32_t day, bool simulation) {
  File directory = LittleFS.open("/");
  if (!directory) return;
  char prefix[] = "oracle-l-";
  if (simulation) prefix[7] = 's';
  for (File entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
    String path = entry.path();
    const char *name = entry.name();
    if (*name == '/') ++name;
    char *end = nullptr;
    unsigned long date = strtoul(name + (strncmp(name, prefix, 9) == 0 ? 9 : 0), &end, 10);
    const bool expired = strncmp(name, prefix, 9) == 0 && end == name + 17 &&
                         strcmp(end, ".log") == 0 && date + kReceiptDays <= day;
    entry.close();
    if (expired && !LittleFS.remove(path)) Logger::warn("ORACLE", "Could not remove expired send receipts");
  }
}

bool hasPriorReceipt(uint32_t day, bool simulation, const Receipt &wanted, SmsSubmission &result, bool &found) {
  bool previousFailed = false;
  found = false;
  for (uint32_t age = 0; age < kReceiptDays; ++age) {
    char path[33];
    journalPath(path, day - age, simulation);
    if (!LittleFS.exists(path)) continue;
    File file = LittleFS.open(path, "r");
    if (!file || file.size() % sizeof(Receipt) != 0) return false;
    Receipt block[16];
    while (file.available()) {
      const size_t size = file.read((uint8_t *)block, sizeof(block));
      if (!size || size % sizeof(Receipt) != 0) return false;
      for (size_t i = 0; i < size / sizeof(Receipt); ++i) {
        const Receipt &entry = block[i];
        if (memcmp(entry.id, wanted.id, sizeof(entry.id)) != 0) continue;
        if (entry.result == SmsSubmission::Sent) {
          result = SmsSubmission::Sent;
          found = true;
          return true;
        }
        if (entry.attempt == wanted.attempt && (!found || result == SmsSubmission::Sending)) {
          result = entry.result;
          found = true;
        }
        if (entry.attempt + 1 == wanted.attempt && entry.result == SmsSubmission::Failed) previousFailed = true;
      }
    }
  }
  if (!found && wanted.attempt > 1 && !previousFailed) {
    result = SmsSubmission::Unknown;
    found = true;
  }
  return true;
}

bool appendReceipt(uint32_t day, bool simulation, const Receipt &receipt) {
  char path[33];
  journalPath(path, day, simulation);
  File file = LittleFS.open(path, "a");
  if (!file) return false;
  const size_t expected = file.size() + sizeof(receipt);
  const size_t written = file.write((const uint8_t *)&receipt, sizeof(receipt));
  file.close();
  File verify = LittleFS.open(path, "r");
  Receipt saved{};
  return written == sizeof(receipt) && verify && verify.size() == expected &&
         verify.seek(expected - sizeof(receipt)) &&
         verify.read((uint8_t *)&saved, sizeof(saved)) == sizeof(saved) &&
         memcmp(&saved, &receipt, sizeof(saved)) == 0;
}
}

void OracleSmsManager::begin(const char *uri, const char *module, const char *password,
                             const char *certificate, bool simulation) {
  const size_t moduleLength = strlen(module);
  if (strncmp(uri, "mqtts://", 8) != 0 || !moduleLength || moduleLength > 40 ||
      strspn(module, "abcdefghijklmnopqrstuvwxyz0123456789-") != moduleLength ||
      !*password || !*certificate) {
    Logger::info("ORACLE", "Broker is not provisioned");
    return;
  }
  uri_ = uri;
  module_ = module;
  password_ = password;
  certificate_ = certificate;
  simulation_ = simulation;
  snprintf(jobTopic_, sizeof(jobTopic_), "sms/%s/job", module);
  snprintf(ackTopic_, sizeof(ackTopic_), "sms/%s/ack", module);
  snprintf(statusTopic_, sizeof(statusTopic_), "sms/%s/status", module);
  snprintf(clientId_, sizeof(clientId_), "module-%s", module);
  queue_ = xQueueCreate(1, sizeof(OracleSmsJob));
  if (!queue_) Logger::warn("ORACLE", "Could not allocate the broker job slot");
}

void OracleSmsManager::onMqttEvent(void *context, esp_event_base_t, int32_t type, void *data) {
  auto &self = *static_cast<OracleSmsManager *>(context);
  const auto &event = *static_cast<esp_mqtt_event_t *>(data);
  switch (type) {
    case MQTT_EVENT_CONNECTED:
      self.subscription_ = esp_mqtt_client_subscribe(event.client, self.jobTopic_, 1);
      if (self.subscription_ < 0) Logger::warn("ORACLE", "Job subscription failed");
      break;
    case MQTT_EVENT_SUBSCRIBED:
      if (event.msg_id == self.subscription_ &&
          (!event.data_len || (uint8_t)event.data[0] < 0x80)) {
        self.subscribed_.store(true);
        Logger::info("ORACLE", "Secure job subscription ready");
      }
      break;
    case MQTT_EVENT_DISCONNECTED:
      self.subscribed_.store(false);
      self.receiving_ = false;
      Logger::warn("ORACLE", "Broker disconnected. Queued jobs wait on Oracle");
      break;
    case MQTT_EVENT_ERROR:
      self.subscribed_.store(false);
      if (event.error_handle) {
        Serial.printf("[ORACLE] broker error type=%d code=%d tls=%d\n",
                      event.error_handle->error_type, event.error_handle->connect_return_code,
                      event.error_handle->esp_tls_last_esp_err);
      }
      break;
    case MQTT_EVENT_DATA:
      self.receive(event);
      break;
  }
}

void OracleSmsManager::receive(const esp_mqtt_event_t &event) {
  if (event.current_data_offset == 0) {
    received_ = 0;
    receiving_ = !event.retain && event.qos == 1 && event.total_data_len > 0 &&
        event.total_data_len <= (int)sizeof(packet_) &&
        event.topic_len == (int)strlen(jobTopic_) &&
        memcmp(event.topic, jobTopic_, event.topic_len) == 0;
  }
  if (!receiving_ || event.current_data_offset != received_ || event.data_len < 0 ||
      received_ + event.data_len > event.total_data_len || event.total_data_len > (int)sizeof(packet_)) {
    receiving_ = false;
    return;
  }
  memcpy(packet_ + received_, event.data, event.data_len);
  received_ += event.data_len;
  if (received_ != event.total_data_len) return;
  receiving_ = false;

  JsonDocument doc;
  if (deserializeJson(doc, (const char *)packet_, received_)) return;
  const char *id = doc["id"] | "";
  const char *number = doc["to"] | "";
  const char *message = doc["message"] | "";
  const char *kind = doc["kind"] | "";
  int attempt = doc["attempt"] | 0;
  uint8_t decoded[16];
  if (!decodeId(id, decoded) || !validNumber(number) || !*message ||
      strlen(message) >= sizeof(incoming_.message) || strchr(message, 26) || strchr(message, 27) ||
      attempt < 1 || attempt > 3 || !doc["simulation"].is<bool>() ||
      doc["simulation"].as<bool>() != simulation_ ||
      (simulation_ && (strncmp(number, "+155501", 7) != 0 || strlen(number) != 12))) return;
  incoming_.expiresAt = doc["expires_at"] | 0ULL;
  incoming_.leaseUntil = doc["lease_until"] | 0ULL;
  if (!incoming_.expiresAt || !incoming_.leaseUntil) return;
  incoming_.attempt = (uint8_t)attempt;
  incoming_.otp = strcmp(kind, "otp") == 0;
  strlcpy(incoming_.id, id, sizeof(incoming_.id));
  strlcpy(incoming_.to, number, sizeof(incoming_.to));
  strlcpy(incoming_.message, message, sizeof(incoming_.message));
  if (xQueueSend(queue_, &incoming_, 0) != pdPASS) Logger::warn("ORACLE", "Job slot busy. Oracle will retry delivery");
}

void OracleSmsManager::acknowledge(const OracleSmsJob &job, SmsSubmission result) {
  const char *state = "unknown";
  switch (result) {
    case SmsSubmission::Sending: state = "sending"; break;
    case SmsSubmission::Sent: state = "sent"; break;
    case SmsSubmission::Failed: state = "failed"; break;
    case SmsSubmission::Expired: state = "expired"; break;
    case SmsSubmission::Unknown: break;
  }
  char payload[112];
  snprintf(payload, sizeof(payload), "{\"id\":\"%s\",\"attempt\":%u,\"status\":\"%s\"}",
           job.id, job.attempt, state);
  if (esp_mqtt_client_enqueue(client_, ackTopic_, payload, 0, 1, 0, true) < 0) {
    Logger::warn("ORACLE", "Could not enqueue acknowledgement. Receipt kept locally");
  }
  Serial.printf("[ORACLE] job=%s attempt=%u status=%s\n", job.id, job.attempt, state);
}

void OracleSmsManager::disconnect() {
  if (client_) {
    esp_mqtt_client_publish(client_, statusTopic_, "{\"online\":false}", 0, 1, 1);
    esp_mqtt_client_destroy(client_);
    client_ = nullptr;
    subscribed_.store(false);
    lastHeartbeat_ = 0;
  }
  if (queue_) xQueueReset(queue_);
}

void OracleSmsManager::loop(bool wifiConnected, bool modemReady, unsigned long packageExpiry,
                            SmsSubmission (*send)(const OracleSmsJob &),
                            void (*report)(const OracleSmsJob &, SmsSubmission)) {
  if (!queue_) return;
  uint64_t now = clockMs();
  if (!client_ && wifiConnected && now >= kValidClock && (int32_t)(millis() - nextStart_) >= 0) {
    esp_mqtt_client_config_t config{};
    config.broker.address.uri = uri_;
    config.broker.verification.certificate = certificate_;
    config.credentials.username = module_;
    config.credentials.client_id = clientId_;
    config.credentials.authentication.password = password_;
    config.session.protocol_ver = MQTT_PROTOCOL_V_3_1_1;
    config.session.keepalive = 25;
    config.session.last_will.topic = statusTopic_;
    config.session.last_will.msg = "{\"online\":false}";
    config.session.last_will.qos = 1;
    config.session.last_will.retain = 1;
    config.network.timeout_ms = 5000;
    config.network.reconnect_timeout_ms = 5000;
    config.task.stack_size = 6144;
    config.buffer.size = 2048;
    config.buffer.out_size = 1024;
    client_ = esp_mqtt_client_init(&config);
    if (!client_ || esp_mqtt_client_register_event(client_, MQTT_EVENT_ANY, onMqttEvent, this) != ESP_OK ||
        esp_mqtt_client_start(client_) != ESP_OK) {
      if (client_) esp_mqtt_client_destroy(client_);
      client_ = nullptr;
      nextStart_ = millis() + 15000;
      Logger::warn("ORACLE", "Could not start broker connection");
    }
  }

  if (!client_ || !online() || !wifiConnected || now < kValidClock) {
    lastHeartbeat_ = 0;
    return;
  }
  if (!modemReady && !simulation_) return;

  if (!lastHeartbeat_ || millis() - lastHeartbeat_ >= 25000UL) {
    JsonDocument status;
    status["online"] = true;
    status["simulation"] = simulation_;
    status["at"] = now;
    if (packageExpiry) status["package_expires_at"] = uint64_t(packageExpiry) * 1000;
    char payload[140];
    serializeJson(status, payload);
    if (esp_mqtt_client_enqueue(client_, statusTopic_, payload, 0, 1, 1, true) >= 0) lastHeartbeat_ = millis();
  }

  if (xQueueReceive(queue_, &job_, 0) != pdPASS) return;
  const uint32_t day = now / 86400000ULL;
  if (day != journalDay_) {
    pruneJournal(day, simulation_);
    journalDay_ = day;
  }
  Receipt receipt{};
  decodeId(job_.id, receipt.id);
  receipt.attempt = job_.attempt;
  bool found = false;
  if (!hasPriorReceipt(day, simulation_, receipt, receipt.result, found)) {
    Logger::warn("ORACLE", "Send journal could not be read");
    acknowledge(job_, SmsSubmission::Unknown);
    return;
  }
  if (found) {
    acknowledge(job_, receipt.result == SmsSubmission::Sending ? SmsSubmission::Unknown : receipt.result);
    return;
  }
  now = clockMs();
  if (now >= job_.expiresAt) {
    acknowledge(job_, SmsSubmission::Expired);
    return;
  }
  if (now >= job_.leaseUntil) return;
  receipt.result = SmsSubmission::Sending;
  if (!appendReceipt(day, simulation_, receipt)) {
    Logger::warn("ORACLE", "Send journal could not be written");
    acknowledge(job_, SmsSubmission::Unknown);
    return;
  }
  acknowledge(job_, SmsSubmission::Sending);
  now = clockMs();
  if (now >= job_.expiresAt) receipt.result = SmsSubmission::Expired;
  else if (now >= job_.leaseUntil) receipt.result = SmsSubmission::Unknown;
  else receipt.result = simulation_ ? SmsSubmission::Sent : send(job_);
  if (!appendReceipt(day, simulation_, receipt)) receipt.result = SmsSubmission::Unknown;
  acknowledge(job_, receipt.result);
  if (!simulation_) report(job_, receipt.result);
}
