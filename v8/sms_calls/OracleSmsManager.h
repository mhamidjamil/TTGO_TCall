#ifndef V8_ORACLE_SMS_MANAGER_H
#define V8_ORACLE_SMS_MANAGER_H

#include <Arduino.h>
#include <atomic>
#include <freertos/queue.h>
#include <mqtt_client.h>
#include "SMSManager.h"

struct OracleSmsJob {
  char id[37];
  char to[17];
  char message[3201];
  uint64_t expiresAt;
  uint64_t leaseUntil;
  uint8_t attempt;
  bool otp;
};

class OracleSmsManager {
public:
  void begin(const char *uri, const char *module, const char *password, const char *certificate, bool simulation);
  void loop(bool wifiConnected, bool modemReady, unsigned long packageExpiry,
            SmsSubmission (*send)(const OracleSmsJob &),
            void (*report)(const OracleSmsJob &, SmsSubmission));
  void disconnect();
  bool configured() const { return uri_ != nullptr; }
  bool online() const { return subscribed_.load(); }

private:
  static void onMqttEvent(void *context, esp_event_base_t base, int32_t type, void *data);
  void receive(const esp_mqtt_event_t &event);
  void acknowledge(const OracleSmsJob &job, SmsSubmission result);

  const char *uri_ = nullptr;
  const char *module_ = nullptr;
  const char *password_ = nullptr;
  const char *certificate_ = nullptr;
  bool simulation_ = false;
  esp_mqtt_client_handle_t client_ = nullptr;
  QueueHandle_t queue_ = nullptr;
  std::atomic<bool> subscribed_{false};
  int subscription_ = -1;
  unsigned long nextStart_ = 0;
  unsigned long lastHeartbeat_ = 0;
  uint32_t journalDay_ = 0;
  char jobTopic_[52] = {};
  char ackTopic_[52] = {};
  char statusTopic_[56] = {};
  char clientId_[48] = {};
  char packet_[4608] = {};
  int received_ = 0;
  bool receiving_ = false;
  OracleSmsJob incoming_{};
  OracleSmsJob job_{};
};

#endif
