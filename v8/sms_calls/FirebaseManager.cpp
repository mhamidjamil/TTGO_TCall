#include "FirebaseManager.h"
#include "Logger.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <WiFi.h>
#include <time.h>

#if __has_include(<Firebase_ESP_Client.h>)
#include <Firebase_ESP_Client.h>
#define V8_HAS_FIREBASE_CLIENT 1
#else
#define V8_HAS_FIREBASE_CLIENT 0
class FirebaseAuth {};
class FirebaseConfig {};
class FirebaseData {};
class Firebase_ESP_Client {
public:
  void begin(FirebaseConfig *, FirebaseAuth *) {}
  bool ready() const { return false; }
};
#endif

namespace {
#if V8_HAS_FIREBASE_CLIENT
FirebaseData fbdo;
FirebaseAuth auth;
FirebaseConfig fbconfig;
Firebase_ESP_Client firebase;
#endif

// Firestore layout: sim_module > { device, sms, calls }. Paths alternate
// collection/document, so sms/calls are container documents whose records live
// in number-keyed subcollections (doc id = phone number).
constexpr const char *kDevicePath = "sim_module/device";   // doc: config, health, block lists, counters
constexpr const char *kSmsDocPath = "sim_module/sms";      // container doc
constexpr const char *kCallsDocPath = "sim_module/calls";  // container doc
constexpr const char *kSmsJobsPath = "sim_module/sms/sms_jobs";
constexpr const char *kSmsReceivedPath = "sim_module/sms/sms_received";
constexpr const char *kCallJobsPath = "sim_module/calls/call_jobs";
constexpr const char *kCallReceivedPath = "sim_module/calls/call_received";

void setHttpStatusError(String &error, const char *op, int statusCode, const String &body) {
  error = String(op) + String(" failed code=") + statusCode + String(" body=") + body;
}

bool parseBoolVariant(const JsonVariantConst &variant, bool &outValue) {
  if (variant.is<bool>()) {
    outValue = variant.as<bool>();
    return true;
  }
  if (variant.is<int>()) {
    outValue = variant.as<int>() != 0;
    return true;
  }
  if (variant.is<const char *>()) {
    String text = variant.as<const char *>();
    text.toLowerCase();
    if (text == "true" || text == "1" || text == "yes" || text == "on") {
      outValue = true;
      return true;
    }
    if (text == "false" || text == "0" || text == "no" || text == "off") {
      outValue = false;
      return true;
    }
  }
  return false;
}

bool parseIntervalVariant(const JsonVariantConst &variant, uint32_t &outValue) {
  long parsed = -1;
  if (variant.is<int>()) {
    parsed = variant.as<int>();
  } else if (variant.is<const char *>()) {
    parsed = String(variant.as<const char *>()).toInt();
  } else {
    return false;
  }

  if (parsed < 3 || parsed > 3600) {
    return false;
  }

  outValue = (uint32_t)parsed;
  return true;
}

bool parseLimitVariant(const JsonVariantConst &variant, int &outValue) {
  long parsed = -1;
  if (variant.is<int>()) {
    parsed = variant.as<int>();
  } else if (variant.is<const char *>()) {
    parsed = String(variant.as<const char *>()).toInt();
  } else {
    return false;
  }

  if (parsed < 0 || parsed > 100000) {
    return false;
  }

  outValue = (int)parsed;
  return true;
}

// URL-only reader: rejects anything that is not http(s), so a half-typed ntfy
// topic in the console cannot replace a working one. Do NOT use it for ordinary
// text fields (tokens, SSIDs, message bodies) - it rejects every one of them.
bool parseUrlVariant(const JsonVariantConst &variant, String &outValue) {
  if (!variant.is<const char *>()) {
    return false;
  }
  String parsed = variant.as<const char *>();
  parsed.trim();
  if (!parsed.startsWith("http://") && !parsed.startsWith("https://")) {
    return false;
  }
  outValue = parsed;
  return true;
}

bool parseTextVariant(const JsonVariantConst &variant, String &outValue) {
  if (!variant.is<const char *>()) {
    return false;
  }
  outValue = String(variant.as<const char *>());
  outValue.trim();
  return true;
}

String firestoreStringField(const JsonObjectConst &fields, const char *name) {
  JsonVariantConst field = fields[name];
  if (field["stringValue"].is<const char *>()) {
    return String(field["stringValue"].as<const char *>());
  }
  return String();
}

int firestoreIntField(const JsonObjectConst &fields, const char *name, int defaultValue) {
  JsonVariantConst field = fields[name];
  if (field["integerValue"].is<const char *>()) {
    return String(field["integerValue"].as<const char *>()).toInt();
  }
  if (field["doubleValue"].is<float>()) {
    return (int)field["doubleValue"].as<float>();
  }
  if (field["stringValue"].is<const char *>()) {
    return String(field["stringValue"].as<const char *>()).toInt();
  }
  return defaultValue;
}

bool firestoreBoolField(const JsonObjectConst &fields, const char *name, bool defaultValue) {
  JsonVariantConst field = fields[name];
  if (field["booleanValue"].is<bool>()) {
    return field["booleanValue"].as<bool>();
  }
  if (field["integerValue"].is<const char *>()) {
    return String(field["integerValue"].as<const char *>()).toInt() != 0;
  }
  if (field["stringValue"].is<const char *>()) {
    String text = field["stringValue"].as<const char *>();
    text.toLowerCase();
    if (text == "false" || text == "0" || text == "no" || text == "off") {
      return false;
    }
    if (text == "true" || text == "1" || text == "yes" || text == "on") {
      return true;
    }
  }
  return defaultValue;
}

unsigned long firestoreEpochField(const JsonObjectConst &fields, const char *name, unsigned long defaultValue) {
  JsonVariantConst field = fields[name];
  if (field["integerValue"].is<const char *>()) {
    return (unsigned long)String(field["integerValue"].as<const char *>()).toInt();
  }
  return defaultValue;
}

String firestoreDocumentId(const String &name) {
  int slash = name.lastIndexOf('/');
  if (slash < 0 || slash >= (int)name.length() - 1) {
    return name;
  }
  return name.substring(slash + 1);
}

String safeFirestoreDocumentId(const String &value) {
  String id;
  for (size_t i = 0; i < value.length(); ++i) {
    char c = value.charAt(i);
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '_') {
      id += c;
    } else {
      id += '_';
    }
  }
  id.trim();
  if (id.length() == 0 || id == "." || id == "..") {
    return String("unknown");
  }
  return id;
}

// Render an epoch as a Pakistan-time string, or "" for 0. This is the format the
// package node is STORED in (not a mirror of some other field): what the operator
// reads is what the device parses back, so there is nothing to drift.
String formatPktTimestamp(unsigned long epochSeconds) {
  if (epochSeconds < 1000000000UL) {
    return String("");
  }
  time_t pkt = (time_t)epochSeconds + 5 * 60 * 60;
  struct tm timeInfo;
  if (!gmtime_r(&pkt, &timeInfo)) {
    return String("");
  }
  char buffer[28];
  strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M PKT", &timeInfo);
  return String(buffer);
}

// Parse "YYYY-MM-DD HH:MM" with an optional ":SS" and an optional trailing zone
// word back to epoch seconds. Pakistan time (UTC+5) is assumed, matching what
// formatPktTimestamp writes. Returns 0 for empty or unreadable text, which the
// callers treat as "unknown" rather than "expired".
unsigned long parsePktTimestamp(const String &text) {
  String value = text;
  value.trim();
  if (value.length() < 16) {
    return 0;
  }
  if (value.charAt(4) != '-' || value.charAt(7) != '-' || value.charAt(13) != ':') {
    return 0;
  }
  int year = value.substring(0, 4).toInt();
  int month = value.substring(5, 7).toInt();
  int day = value.substring(8, 10).toInt();
  int hour = value.substring(11, 13).toInt();
  int minute = value.substring(14, 16).toInt();
  int second = (value.length() >= 19 && value.charAt(16) == ':') ? value.substring(17, 19).toInt() : 0;
  if (year < 2020 || year > 2100 || month < 1 || month > 12 || day < 1 || day > 31 ||
      hour > 23 || minute > 59 || second > 59) {
    return 0;
  }
  long epochDays = daysFromCivil(year, month, day);
  return (unsigned long)(epochDays * 86400L + hour * 3600L + minute * 60L + second - 5 * 3600L);
}

// Percent-encode a document ID for use as a URL path segment. Google's HTTP
// front-end decodes a raw '+' in the path as a SPACE, so an unencoded
// PATCH .../sms_jobs/+923001234567 writes to a DIFFERENT (auto-created)
// document " 923001234567" — the original job then stays pending forever and
// the device re-sends it in an endless loop. Encoding '+' as %2B routes every
// claim/update to the real document.
String urlEncodeDocId(const String &raw) {
  static const char *hexDigits = "0123456789ABCDEF";
  String out;
  out.reserve(raw.length() + 4);
  for (size_t i = 0; i < raw.length(); ++i) {
    char c = raw.charAt(i);
    bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
    if (unreserved) {
      out += c;
    } else {
      out += '%';
      out += hexDigits[((unsigned char)c >> 4) & 0xF];
      out += hexDigits[(unsigned char)c & 0xF];
    }
  }
  return out;
}

void appendFirestoreArrayStrings(const JsonVariantConst &field, String *numbers, size_t maxNumbers, size_t &numberCount) {
  JsonArrayConst values = field["arrayValue"]["values"].as<JsonArrayConst>();
  for (JsonVariantConst value : values) {
    if (numberCount >= maxNumbers) {
      return;
    }
    String number = value["stringValue"] | "";
    number.trim();
    if (number.length() > 0) {
      numbers[numberCount++] = number;
    }
  }
}

String isoTimestampFromEpoch(unsigned long epochSeconds) {
  if (epochSeconds <= 1000) {
    epochSeconds = millis() / 1000UL;
  }
  time_t raw = (time_t)epochSeconds;
  struct tm timeInfo;
  if (!gmtime_r(&raw, &timeInfo)) {
    return String("1970-01-01T00:00:00Z");
  }
  char buffer[25];
  strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &timeInfo);
  return String(buffer);
}

String dayKeyFromEpoch(unsigned long epochSeconds) {
  if (epochSeconds <= 1000) {
    epochSeconds = millis() / 1000UL;
  }
  time_t raw = (time_t)epochSeconds;
  struct tm timeInfo;
  if (!gmtime_r(&raw, &timeInfo)) {
    return String("1970-01-01");
  }
  char buffer[12];
  strftime(buffer, sizeof(buffer), "%Y-%m-%d", &timeInfo);
  return String(buffer);
}

unsigned long currentFirestoreEpoch() {
  time_t now = time(nullptr);
  if (now > 1000) {
    return (unsigned long)now;
  }
  return millis() / 1000UL;
}

void setStringField(JsonObject fields, const char *name, const String &value) {
  fields[name]["stringValue"] = value;
}

void setBoolField(JsonObject fields, const char *name, bool value) {
  fields[name]["booleanValue"] = value;
}

void setIntField(JsonObject fields, const char *name, int value) {
  fields[name]["integerValue"] = String(value);
}

void setTimestampField(JsonObject fields, const char *name, unsigned long epochSeconds) {
  fields[name]["timestampValue"] = isoTimestampFromEpoch(epochSeconds);
}

unsigned long firestoreUtcSeconds(const char *timestamp) {
  int year, month, day, hour, minute, second;
  if (!timestamp || sscanf(timestamp, "%d-%d-%dT%d:%d:%d", &year, &month, &day, &hour, &minute, &second) != 6 ||
      year < 2000 || year > 2099 || month < 1 || month > 12 || day < 1 || day > 31 ||
      hour < 0 || hour > 23 || minute < 0 || minute > 59 || second < 0 || second > 59) return 0;
  return daysFromCivil(year, month, day) * 86400UL + hour * 3600UL + minute * 60UL + second;
}

void parseFirestoreJob(const JsonObjectConst &document, FirestoreJob &outJob) {
  outJob = FirestoreJob();
  outJob.updateTime = document["updateTime"] | "";
  outJob.id = firestoreDocumentId(document["name"] | "");
  JsonObjectConst fields = document["fields"].as<JsonObjectConst>();
  outJob.phoneNumber = firestoreStringField(fields, "phone_number");
  // Jobs are keyed by phone number (doc id == number), so fall back to the id
  // when the writer did not also store a phone_number field.
  if (outJob.phoneNumber.length() == 0) {
    outJob.phoneNumber = outJob.id;
  }
  outJob.message = firestoreStringField(fields, "message");
  outJob.status = firestoreStringField(fields, "status");
  outJob.error = firestoreStringField(fields, "error");
  outJob.enqueBy = firestoreStringField(fields, "enque_by");
  outJob.kind = firestoreStringField(fields, "kind");
  const unsigned long created = firestoreUtcSeconds(fields["created_at"]["timestampValue"] | "");
  const unsigned long serverCreated = firestoreUtcSeconds(document["createTime"] | "");
  const unsigned long updated = firestoreUtcSeconds(document["updateTime"] | "");
  unsigned long queued = created ? created : serverCreated;
  if (updated && queued > updated) queued = updated;
  if (queued) outJob.expiresAt = queued + (outJob.kind == "otp" ? 600UL : 3600UL);
  outJob.userPicked = firestoreBoolField(fields, "user_picked", false);
  outJob.durationSeconds = firestoreIntField(fields, "duration_seconds", 0);
  outJob.processingStartedEpoch = firestoreEpochField(fields, "processing_started_epoch", 0);
}
}

// Days since 1970-01-01 for a civil date. Done by hand because mktime() applies
// the device's local timezone, which on the ESP32 is whatever NTP setup left it.
long daysFromCivil(int year, int month, int day) {
  year -= month <= 2;
  int era = (year >= 0 ? year : year - 399) / 400;
  unsigned yearOfEra = (unsigned)(year - era * 400);
  unsigned dayOfYear = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  unsigned dayOfEra = yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
  return (long)era * 146097 + (long)dayOfEra - 719468;
}

bool FirebaseManager::begin(const V8Config &incomingConfig) {
  config = incomingConfig;
  ready = false;
  tokenExpiresAtMs = 0;
  idToken = String();
  error = String();

  if (String(config.firebaseProjectId).isEmpty() || String(config.firebaseDatabaseUrl).isEmpty() ||
      String(config.firebaseApiKey).isEmpty()) {
    error = "Firebase config missing";
    return false;
  }

  if (!config.firebaseUseAnonymous &&
      (String(config.firebaseUserEmail).isEmpty() || String(config.firebaseUserPassword).isEmpty())) {
    error = "Firebase email/password missing";
    return false;
  }

#if V8_HAS_FIREBASE_CLIENT
  fbconfig.api_key = config.firebaseApiKey;
  fbconfig.database_url = config.firebaseDatabaseUrl;
  auth.user.email = config.firebaseUserEmail;
  auth.user.password = config.firebaseUserPassword;
  firebase.begin(&fbconfig, &auth);
  ready = authenticate();
#else
  // We still support Firebase through HTTPS REST in this build.
  ready = authenticate();
#endif

  if (ready && !bootstrapPaths()) {
    ready = false;
  }

  return ready;
}

bool FirebaseManager::isReady() const {
  return ready;
}

bool FirebaseManager::pollCommands() {
  if (!ready) {
    return false;
  }

  return ensureAuthenticated();
}

bool FirebaseManager::fetchNextCommand(FirebaseCommand &outCommand) {
  if (!ensureAuthenticated()) {
    return false;
  }

  String url = buildPathUrl(String(config.firebaseCommandPath));
  String body;
  int statusCode = 0;
  if (!httpGetJson(url, body, statusCode)) {
    return false;
  }

  if (statusCode < 200 || statusCode >= 300 || body == "null") {
    return false;
  }

  DynamicJsonDocument doc(6144);
  if (deserializeJson(doc, body)) {
    error = "command parse failed";
    return false;
  }

  JsonObject root = doc.as<JsonObject>();
  for (JsonPair kv : root) {
    JsonObject cmdObj = kv.value().as<JsonObject>();
    String status = cmdObj["status"] | "pending";
    if (!(status == "pending" || status == "unsent" || status == "new")) {
      continue;
    }

    outCommand.id = String(kv.key().c_str());
    outCommand.type = cmdObj["type"] | "sms";
    outCommand.number = cmdObj["number"] | "";
    outCommand.message = cmdObj["message"] | "";
    outCommand.status = status;
    outCommand.errorReason = String();

    String claimUrl = buildPathUrl(String(config.firebaseCommandPath) + "/" + outCommand.id);
    DynamicJsonDocument claimDoc(256);
    claimDoc["status"] = "processing";
    claimDoc["claimedAtMs"] = millis();
    String payload;
    serializeJson(claimDoc, payload);
    String claimResp;
    int claimCode = 0;
    if (!httpPatchJson(claimUrl, payload, claimResp, claimCode) || claimCode < 200 || claimCode >= 300) {
      error = "claim failed";
      return false;
    }
    return true;
  }

  return false;
}

bool FirebaseManager::updateCommandStatus(const FirebaseCommand &command, const String &status, const String &errorReason) {
  if (!ensureAuthenticated()) {
    return false;
  }

  String commandUrl = buildPathUrl(String(config.firebaseCommandPath) + "/" + command.id);
  DynamicJsonDocument statusDoc(512);
  statusDoc["status"] = status;
  statusDoc["processedAtMs"] = millis();
  if (errorReason.length() > 0) {
    statusDoc["errorReason"] = errorReason;
  }
  String commandPayload;
  serializeJson(statusDoc, commandPayload);

  String commandResp;
  int commandCode = 0;
  if (!httpPatchJson(commandUrl, commandPayload, commandResp, commandCode) || commandCode < 200 || commandCode >= 300) {
    if (commandCode < 200 || commandCode >= 300) {
      setHttpStatusError(error, "status update", commandCode, commandResp);
    }
    return false;
  }

  DynamicJsonDocument historyDoc(768);
  historyDoc["commandId"] = command.id;
  historyDoc["type"] = command.type;
  historyDoc["number"] = command.number;
  historyDoc["status"] = status;
  historyDoc["processedAtMs"] = millis();
  if (errorReason.length() > 0) {
    historyDoc["errorReason"] = errorReason;
  }
  String historyPayload;
  serializeJson(historyDoc, historyPayload);

  String historyResp;
  int historyCode = 0;
  String historyUrl = buildPathUrl(String(config.firebaseHistoryPath));
  if (!httpPatchJson(historyUrl, String("{\"") + command.id + String("\":") + historyPayload + String("}"), historyResp, historyCode)) {
    return false;
  }

  if (historyCode < 200 || historyCode >= 300) {
    setHttpStatusError(error, "history update", historyCode, historyResp);
    return false;
  }

  return true;
}

bool FirebaseManager::updateCounterSnapshot(int dailyCount,
                                            int weeklyCount,
                                            int monthlyCount,
                                            const String &dayKey,
                                            const String &weekKey,
                                            const String &monthKey) {
  if (!ensureAuthenticated()) {
    return false;
  }

  DynamicJsonDocument doc(384);
  doc["sentToday"] = dailyCount;
  doc["sentWeek"] = weeklyCount;
  doc["sentMonth"] = monthlyCount;
  doc["dayKey"] = dayKey;
  doc["weekKey"] = weekKey;
  doc["monthKey"] = monthKey;

  String payload;
  serializeJson(doc, payload);

  String response;
  int statusCode = 0;
  if (!httpPatchJson(buildPathUrl(String(config.firebaseCounterPath)), payload, response, statusCode)) {
    return false;
  }

  if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "counter update", statusCode, response);
    return false;
  }

  return true;
}

bool FirebaseManager::fetchCounterSnapshot(int &dailyCount,
                                          int &weeklyCount,
                                          int &monthlyCount,
                                          String &dayKey,
                                          String &weekKey,
                                          String &monthKey) {
  if (!ensureAuthenticated()) {
    return false;
  }

  dailyCount = 0;
  weeklyCount = 0;
  monthlyCount = 0;
  dayKey = String();
  weekKey = String();
  monthKey = String();

  String response;
  int statusCode = 0;
  if (!httpGetJson(buildPathUrl(String(config.firebaseCounterPath)), response, statusCode)) {
    return false;
  }

  // A missing node is a valid fresh start: report zeros and let the caller seed
  // the node on its next push, rather than spending a write here.
  if (statusCode == 404 || response == "null") {
    Serial.println("[RATE_LIMIT] counters node missing — starting from zero");
    error = String();
    return true;
  }

  if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "counter fetch", statusCode, response);
    return false;
  }

  DynamicJsonDocument doc(512);
  if (deserializeJson(doc, response)) {
    error = String("counter parse failed body=") + response;
    return false;
  }

  dailyCount = doc["sentToday"] | 0;
  weeklyCount = doc["sentWeek"] | 0;
  monthlyCount = doc["sentMonth"] | 0;
  // Counters written by older firmware carry no window keys. Treating them as
  // "unknown window" is the safe read: the totals restart cleanly instead of a
  // stale sentMonth being carried into a new month.
  dayKey = doc["dayKey"] | "";
  weekKey = doc["weekKey"] | "";
  monthKey = doc["monthKey"] | "";
  return true;
}

String FirebaseManager::lastError() const {
  return error;
}

bool FirebaseManager::ensureAuthenticated() {
  if (!ready) {
    return false;
  }
  if (idToken.length() == 0 || millis() > tokenExpiresAtMs) {
    return authenticate();
  }
  return true;
}

bool FirebaseManager::authenticate() {
  if (WiFi.status() != WL_CONNECTED) {
    error = "wifi disconnected";
    return false;
  }

  auto authWithMode = [&](bool useAnonymous, String &outBody, int &outCode) -> bool {
    String url;
    DynamicJsonDocument authDoc(512);
    if (useAnonymous) {
      url = String("https://identitytoolkit.googleapis.com/v1/accounts:signUp?key=") + config.firebaseApiKey;
      authDoc["returnSecureToken"] = true;
    } else {
      url = String("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=") + config.firebaseApiKey;
      authDoc["email"] = config.firebaseUserEmail;
      authDoc["password"] = config.firebaseUserPassword;
      authDoc["returnSecureToken"] = true;
    }

    String payload;
    serializeJson(authDoc, payload);

    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    if (!http.begin(client, url)) {
      error = "auth begin failed";
      return false;
    }

    http.addHeader("Content-Type", "application/json");
    outCode = http.POST(payload);
    outBody = http.getString();
    http.end();
    return true;
  };

  String body;
  int code = 0;
  if (!authWithMode(config.firebaseUseAnonymous, body, code)) {
    return false;
  }

  if (code < 200 || code >= 300) {
    error = String("auth failed code=") + code + String(" body=") + body;
    if (config.firebaseUseAnonymous && String(config.firebaseUserEmail).length() > 0 && String(config.firebaseUserPassword).length() > 0) {
      String fallbackBody;
      int fallbackCode = 0;
      if (authWithMode(false, fallbackBody, fallbackCode) && fallbackCode >= 200 && fallbackCode < 300) {
        body = fallbackBody;
        code = fallbackCode;
      } else {
        error = String("auth failed code=") + code + String(" body=") + body + String(" | fallback code=") + fallbackCode + String(" body=") + fallbackBody;
        return false;
      }
    } else {
      return false;
    }
  }

  DynamicJsonDocument tokenDoc(1536);
  if (deserializeJson(tokenDoc, body)) {
    error = String("auth parse failed body=") + body;
    return false;
  }

  String token = tokenDoc["idToken"] | "";
  long expiresIn = String((const char *)(tokenDoc["expiresIn"] | "0")).toInt();
  if (token.length() == 0 || expiresIn <= 0) {
    error = String("auth token missing body=") + body;
    return false;
  }

  idToken = token;
  tokenExpiresAtMs = millis() + (unsigned long)(expiresIn - 60) * 1000UL;
  error = String();

  // Print the uid every time. An anonymous sign-in mints a NEW uid on every
  // renewal, so a changing uid here is the symptom of the device filling the
  // project's user list, and it is invisible without this line.
  Serial.print("[FIREBASE] signed in as ");
  Serial.print(config.firebaseUseAnonymous ? "anonymous" : config.firebaseUserEmail);
  Serial.print(" uid=");
  Serial.println((const char *)(tokenDoc["localId"] | "unknown"));
  return true;
}

bool FirebaseManager::pushTelemetry(float temperature, float humidity, unsigned long epochSeconds) {
  if (!ensureAuthenticated()) {
    return false;
  }

  DynamicJsonDocument doc(512);
  doc["temperature"] = temperature;
  doc["humidity"] = humidity;
  doc["timestamp"] = epochSeconds;

  String payload;
  serializeJson(doc, payload);

  String response;
  int statusCode = 0;
  if (!httpPatchJson(buildPathUrl(String(config.firebaseTelemetryPath)), payload, response, statusCode)) {
    return false;
  }

  if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "telemetry push", statusCode, response);
    return false;
  }

  return true;
}

bool FirebaseManager::pushStartupStatus(const String &bootTime, const String &wifiMode, const String &ipAddress, bool firebaseReady) {
  if (!ensureAuthenticated()) {
    return false;
  }

  DynamicJsonDocument doc(512);
  doc["bootTime"] = bootTime;
  doc["wifiMode"] = wifiMode;
  doc["ipAddress"] = ipAddress;
  doc["firebaseReady"] = firebaseReady;

  String payload;
  serializeJson(doc, payload);

  String response;
  int statusCode = 0;
  if (!httpPatchJson(buildPathUrl(String(config.firebaseStatusPath)), payload, response, statusCode)) {
    return false;
  }

  if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "startup status push", statusCode, response);
    return false;
  }

  return true;
}

bool FirebaseManager::fetchFirebaseSyncDelay(uint32_t &seconds) {
  if (!ensureAuthenticated()) return false;
  String response;
  int status = 0;
  if (!httpGetJson(buildPathUrl(rootPathFromConfig() + "/settings/runtime/firebaseSyncDelaySeconds"), response, status)) return false;
  if (status != 200) {
    setHttpStatusError(error, "Firebase SMS interval", status, response);
    return false;
  }
  StaticJsonDocument<64> value;
  if (deserializeJson(value, response)) {
    error = "Invalid Firebase SMS interval response";
    return false;
  }
  const uint32_t delaySeconds = value.as<JsonVariantConst>().is<uint32_t>() ? value.as<uint32_t>() : 0;
  seconds = delaySeconds >= 5 && delaySeconds <= 3600 ? delaySeconds : 600;
  if (seconds != delaySeconds) Logger::warn("SMS", "Missing or invalid firebaseSyncDelaySeconds, using 600");
  return true;
}

bool FirebaseManager::saveSmsProtocol(bool firebase) {
  if (!ready || !ensureAuthenticated()) return false;
  const String payload = firebase ? "{\"smsProtocol\":\"firebase\"}" : "{\"smsProtocol\":\"oracle\"}";
  String response;
  int status = 0;
  return httpPatchJson(buildPathUrl(rootPathFromConfig() + "/settings/runtime"), payload, response, status) &&
         status >= 200 && status < 300;
}

bool FirebaseManager::pushConnectedSsid(const String &ssid) {
  if (!ready) {
    return false;
  }
  if (!ensureAuthenticated()) {
    return false;
  }
  String runtimePath = rootPathFromConfig() + "/settings/runtime";
  String escaped = ssid;
  escaped.replace("\\", "\\\\");
  escaped.replace("\"", "\\\"");
  String payload = String("{\"connectedSsid\":\"") + escaped + String("\"}");
  String response;
  int statusCode = 0;
  if (!httpPatchJson(buildPathUrl(runtimePath), payload, response, statusCode)) {
    return false;
  }
  if (statusCode < 200 || statusCode >= 300) {
    error = String("connectedSsid push http ") + String(statusCode);
    return false;
  }
  return true;
}

bool FirebaseManager::fetchPackageState(PackageState &outState, const String &defaultTokens, int defaultSafetyMarginDays) {
  if (!ensureAuthenticated()) {
    return false;
  }

  outState = PackageState();
  outState.matchTokens = defaultTokens;
  outState.safetyMarginDays = defaultSafetyMarginDays;

  String packagePath = rootPathFromConfig() + String("/package");
  String response;
  int statusCode = 0;
  if (!httpGetJson(buildPathUrl(packagePath), response, statusCode)) {
    return false;
  }

  if (statusCode == 404 || response == "null") {
    // No node yet — seed it with detection defaults so the operator can edit
    // the tokens/margin in Firebase. expiresAt stays empty (allow-when-unknown).
    outState.createdNode = true;
  } else if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "package state fetch", statusCode, response);
    return false;
  } else {
    DynamicJsonDocument readDoc(1536);
    if (deserializeJson(readDoc, response)) {
      error = String("package state parse failed body=") + response;
      return false;
    }
    JsonObject root = readDoc.as<JsonObject>();

    bool haveExpiresAt = false;
    String expiresText;
    if (parseTextVariant(root["expiresAt"], expiresText) && expiresText.length() > 0) {
      haveExpiresAt = true;
      outState.expiryEpoch = parsePktTimestamp(expiresText);
      if (outState.expiryEpoch == 0) {
        // Typed by hand and unreadable. Treat as unknown (sending stays allowed)
        // and say so loudly rather than silently ignoring the operator's edit.
        Serial.print("[PACKAGE] expiresAt not understood, ignoring it: \"");
        Serial.print(expiresText);
        Serial.println("\" (expected \"YYYY-MM-DD HH:MM PKT\")");
        outState.createdNode = true;
      }
    }
    String subscribedText;
    if (parseTextVariant(root["subscribedAt"], subscribedText) && subscribedText.length() > 0) {
      outState.subscribedEpoch = parsePktTimestamp(subscribedText);
    }

    // One-time migration off the old expiryEpoch/expiryHuman/subscribedEpoch/
    // subscribedHuman/known layout: two fields per instant meant a hand edit to
    // one of them was silently ignored. Adopt the old epochs, then delete them.
    if (!root["expiryEpoch"].isNull() || !root["expiryHuman"].isNull() ||
        !root["subscribedEpoch"].isNull() || !root["subscribedHuman"].isNull() ||
        !root["known"].isNull()) {
      outState.legacyFieldsPresent = true;
      outState.createdNode = true;
      if (outState.expiryEpoch == 0) {
        outState.expiryEpoch = root["expiryEpoch"] | 0UL;
      }
      if (outState.subscribedEpoch == 0) {
        outState.subscribedEpoch = root["subscribedEpoch"] | 0UL;
      }
      bool knownValue = true;
      // An explicit known=false used to mean "no package"; honour it once, but
      // never let the stale flag override an expiresAt that is already there.
      if (!haveExpiresAt && parseBoolVariant(root["known"], knownValue) && !knownValue) {
        outState.expiryEpoch = 0;
      }
    }

    outState.validityDays = root["validityDays"] | 0;
    outState.smsAllowance = root["smsAllowance"] | 0L;
    int marginParsed = 0;
    if (parseLimitVariant(root["safetyMarginDays"], marginParsed)) {
      outState.safetyMarginDays = marginParsed;
    } else {
      outState.createdNode = true;  // heal the margin key
    }
    String tokensParsed;
    if (parseTextVariant(root["matchTokens"], tokensParsed) && tokensParsed.length() > 0) {
      outState.matchTokens = tokensParsed;
    } else {
      outState.createdNode = true;  // heal the tokens key
    }
    parseTextVariant(root["lastMessage"], outState.lastMessage);
  }

  if (outState.createdNode) {
    // Write back the (possibly partial) state so the node exists with defaults.
    if (!pushPackageState(outState)) {
      return false;  // error already set by pushPackageState
    }
  }

  error = String();
  return true;
}

bool FirebaseManager::pushPackageState(const PackageState &state) {
  if (!ensureAuthenticated()) {
    return false;
  }

  DynamicJsonDocument doc(1536);
  // expiresAt is the whole truth about the deadline: the operator edits this one
  // field in plain PKT text and the device parses that same field back. Empty
  // means "no package known", which allows sending.
  doc["expiresAt"] = formatPktTimestamp(state.expiryEpoch);
  doc["subscribedAt"] = formatPktTimestamp(state.subscribedEpoch);
  doc["validityDays"] = state.validityDays;
  doc["smsAllowance"] = state.smsAllowance;
  doc["safetyMarginDays"] = state.safetyMarginDays;
  doc["matchTokens"] = state.matchTokens;
  doc["lastMessage"] = state.lastMessage;
  if (state.legacyFieldsPresent) {
    // RTDB deletes a key when a PATCH sets it to null: clear the old duplicated
    // pairs so only one field per fact is left in the console.
    doc["known"] = serialized("null");
    doc["subscribedEpoch"] = serialized("null");
    doc["subscribedHuman"] = serialized("null");
    doc["expiryEpoch"] = serialized("null");
    doc["expiryHuman"] = serialized("null");
  }

  String payload;
  serializeJson(doc, payload);

  String packagePath = rootPathFromConfig() + String("/package");
  String response;
  int statusCode = 0;
  if (!httpPatchJson(buildPathUrl(packagePath), payload, response, statusCode)) {
    return false;
  }
  if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "package state write", statusCode, response);
    return false;
  }
  error = String();
  return true;
}

bool FirebaseManager::fetchRuntimeSettings(FirebaseRuntimeSettings &outSettings,
                                           uint32_t defaultIntervalOfDhtSeconds,
                                           bool defaultShowFirebasePushLogs,
                                           bool defaultShowThingSpeakPushLogs,
                                           const String &defaultNtfyUrl) {
  if (!ensureAuthenticated()) {
    return false;
  }

  outSettings = FirebaseRuntimeSettings();
  outSettings.intervalOfDhtSeconds = defaultIntervalOfDhtSeconds;
  outSettings.showFirebasePushLogs = defaultShowFirebasePushLogs;
  outSettings.showThingSpeakPushLogs = defaultShowThingSpeakPushLogs;
  outSettings.jobLogs = true;
  outSettings.dailySmsLimit = config.dailySmsLimit;
  outSettings.weeklySmsLimit = config.weeklySmsLimit;
  outSettings.monthlySmsLimit = config.monthlySmsLimit;
  outSettings.ntfyUrl = defaultNtfyUrl.length() > 0 ? defaultNtfyUrl : String(config.ntfyUrl);
  outSettings.ntfyLogUrl = String(config.ntfyLogUrl);

  String runtimePath = rootPathFromConfig() + String("/settings/runtime");
  String response;
  int statusCode = 0;
  if (!httpGetJson(buildPathUrl(runtimePath), response, statusCode)) {
    return false;
  }

  DynamicJsonDocument writeDoc(768);
  bool shouldWriteBack = false;

  if (statusCode == 404 || response == "null") {
    outSettings.createdIntervalOfDht = true;
    outSettings.createdPushDhtToFirebase = true;
    outSettings.createdShowFirebasePushLogs = true;
    outSettings.createdShowThingSpeakPushLogs = true;
    outSettings.createdJobLogs = true;
    outSettings.createdDailySmsLimit = true;
    outSettings.createdWeeklySmsLimit = true;
    outSettings.createdMonthlySmsLimit = true;
    outSettings.createdNtfyUrl = true;
    outSettings.createdNtfyLogUrl = true;
    shouldWriteBack = true;
  } else if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "runtime settings fetch", statusCode, response);
    return false;
  } else {
    DynamicJsonDocument readDoc(1536);
    if (deserializeJson(readDoc, response)) {
      error = String("runtime settings parse failed body=") + response;
      return false;
    }

    JsonObject root = readDoc.as<JsonObject>();
    outSettings.firebaseSms = root["smsProtocol"] == "firebase";
    uint32_t intervalParsed = 0;
    if (parseIntervalVariant(root["intervalOfDhtSeconds"], intervalParsed)) {
      outSettings.intervalOfDhtSeconds = intervalParsed;
    } else {
      outSettings.createdIntervalOfDht = true;
      shouldWriteBack = true;
    }

    bool pushDhtValue = false;
    if (parseBoolVariant(root["pushDhtToFirebase"], pushDhtValue)) {
      outSettings.pushDhtToFirebase = pushDhtValue;
    } else {
      outSettings.createdPushDhtToFirebase = true;
      shouldWriteBack = true;
    }

    bool logsValue = defaultShowFirebasePushLogs;
    if (parseBoolVariant(root["showFirebasePushLogs"], logsValue)) {
      outSettings.showFirebasePushLogs = logsValue;
    } else {
      outSettings.createdShowFirebasePushLogs = true;
      shouldWriteBack = true;
    }

    bool tsLogsValue = defaultShowThingSpeakPushLogs;
    if (parseBoolVariant(root["showThingSpeakPushLogs"], tsLogsValue)) {
      outSettings.showThingSpeakPushLogs = tsLogsValue;
    } else {
      outSettings.createdShowThingSpeakPushLogs = true;
      shouldWriteBack = true;
    }

    bool jobLogsValue = true;
    if (parseBoolVariant(root["jobLogs"], jobLogsValue)) {
      outSettings.jobLogs = jobLogsValue;
    } else {
      outSettings.createdJobLogs = true;
      shouldWriteBack = true;
    }

    int dailyLimitParsed = 0;
    if (parseLimitVariant(root["dailySmsLimit"], dailyLimitParsed)) {
      outSettings.dailySmsLimit = dailyLimitParsed;
    } else {
      outSettings.createdDailySmsLimit = true;
      shouldWriteBack = true;
    }

    int weeklyLimitParsed = 0;
    if (parseLimitVariant(root["weeklySmsLimit"], weeklyLimitParsed)) {
      outSettings.weeklySmsLimit = weeklyLimitParsed;
    } else {
      outSettings.createdWeeklySmsLimit = true;
      shouldWriteBack = true;
    }

    int monthlyLimitParsed = 0;
    if (parseLimitVariant(root["monthlySmsLimit"], monthlyLimitParsed)) {
      outSettings.monthlySmsLimit = monthlyLimitParsed;
    } else {
      outSettings.createdMonthlySmsLimit = true;
      shouldWriteBack = true;
    }

    String parsedNtfyUrl;
    if (parseUrlVariant(root["ntfyUrl"], parsedNtfyUrl)) {
      outSettings.ntfyUrl = parsedNtfyUrl;
    } else {
      outSettings.createdNtfyUrl = true;
      shouldWriteBack = true;
    }

    String parsedNtfyLogUrl;
    if (parseUrlVariant(root["ntfyLogUrl"], parsedNtfyLogUrl)) {
      outSettings.ntfyLogUrl = parsedNtfyLogUrl;
    } else {
      outSettings.createdNtfyLogUrl = true;
      shouldWriteBack = true;
    }

    // WiFi pairs are optional and managed from the dashboard. Read them when
    // present; absence just means "no dashboard override set" (we do not heal
    // these keys so the runtime node stays clean until the operator sets them).
    String parsedWifi;
    if (parseTextVariant(root["wifiSsid1"], parsedWifi)) outSettings.wifiSsid1 = parsedWifi;
    if (parseTextVariant(root["wifiPass1"], parsedWifi)) outSettings.wifiPass1 = parsedWifi;
    if (parseTextVariant(root["wifiSsid2"], parsedWifi)) outSettings.wifiSsid2 = parsedWifi;
    if (parseTextVariant(root["wifiPass2"], parsedWifi)) outSettings.wifiPass2 = parsedWifi;
  }

  if (shouldWriteBack) {
    writeDoc["intervalOfDhtSeconds"] = outSettings.intervalOfDhtSeconds;
    writeDoc["pushDhtToFirebase"] = outSettings.pushDhtToFirebase;
    writeDoc["showFirebasePushLogs"] = outSettings.showFirebasePushLogs;
    writeDoc["showThingSpeakPushLogs"] = outSettings.showThingSpeakPushLogs;
    writeDoc["jobLogs"] = outSettings.jobLogs;
    writeDoc["dailySmsLimit"] = outSettings.dailySmsLimit;
    writeDoc["weeklySmsLimit"] = outSettings.weeklySmsLimit;
    writeDoc["monthlySmsLimit"] = outSettings.monthlySmsLimit;
    writeDoc["ntfyUrl"] = outSettings.ntfyUrl;
    writeDoc["ntfyLogUrl"] = outSettings.ntfyLogUrl;

    String payload;
    serializeJson(writeDoc, payload);

    String writeResp;
    int writeCode = 0;
    if (!httpPatchJson(buildPathUrl(runtimePath), payload, writeResp, writeCode)) {
      return false;
    }
    if (writeCode < 200 || writeCode >= 300) {
      setHttpStatusError(error, "runtime settings write", writeCode, writeResp);
      return false;
    }
  }

  error = String();
  return true;
}

bool FirebaseManager::bootstrapGateway(const String &deviceName,
                                       int pollIntervalSeconds,
                                       bool missedCallMode) {
  if (!ensureAuthenticated()) {
    return false;
  }

  // Create the device document with seeded block lists/counters if missing.
  if (!ensureDeviceDocument()) {
    return false;
  }

  // Patch the config/identity fields. SMS limits are intentionally NOT stored
  // here; they live only in RTDB /ttgo_tcall/settings/runtime (no duplication).
  String url = buildFirestoreUrl(kDevicePath);
  DynamicJsonDocument doc(768);
  JsonObject fields = doc.createNestedObject("fields");
  setStringField(fields, "name", deviceName);
  setBoolField(fields, "active", true);
  setIntField(fields, "poll_interval_seconds", pollIntervalSeconds);
  setBoolField(fields, "missed_call_mode", missedCallMode);
  setStringField(fields, "source", "ttgo_tcall_v8");

  String payload;
  serializeJson(doc, payload);

  String response;
  int statusCode = 0;
  String patchUrl = url +
                    "?updateMask.fieldPaths=name"
                    "&updateMask.fieldPaths=active"
                    "&updateMask.fieldPaths=poll_interval_seconds"
                    "&updateMask.fieldPaths=missed_call_mode"
                    "&updateMask.fieldPaths=source";
  if (!httpPatchBearerJson(patchUrl, payload, response, statusCode)) {
    return false;
  }
  if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "gateway bootstrap", statusCode, response);
    return false;
  }

  error = String();
  return true;
}

// Run a structured query for jobs with the given status. Only matching docs are
// returned by the server, so finished (sent/failed/blocked) jobs never reach the
// device and the response stays tiny regardless of how large the collection grows.
bool FirebaseManager::queryJobsByStatus(const String &parentPath, const char *collectionId, const char *statusValue,
                                        int limit, FirestoreJob *outJobs, int maxJobs, int &outCount) {
  outCount = 0;
  if (!ensureAuthenticated()) {
    return false;
  }

  String payload = String("{\"structuredQuery\":{\"from\":[{\"collectionId\":\"") + collectionId +
                   "\"}],\"where\":{\"fieldFilter\":{\"field\":{\"fieldPath\":\"status\"},"
                   "\"op\":\"EQUAL\",\"value\":{\"stringValue\":\"" + statusValue + "\"}}},\"limit\":" +
                   String(limit) + "}}";

  String url = buildFirestoreUrl(parentPath) + ":runQuery";
  String response;
  int statusCode = 0;
  if (!httpPostBearerJson(url, payload, response, statusCode)) {
    return false;
  }
  if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "pending jobs query", statusCode, response);
    return false;
  }

  DynamicJsonDocument doc(8192);
  if (deserializeJson(doc, response)) {
    error = String("pending jobs parse failed body=") + response;
    return false;
  }

  JsonArray results = doc.as<JsonArray>();
  for (JsonVariant element : results) {
    if (outCount >= maxJobs) {
      break;
    }
    if (!element.containsKey("document")) {
      continue;  // readTime-only elements when there are no matches
    }
    FirestoreJob job;
    parseFirestoreJob(element["document"].as<JsonObjectConst>(), job);
    if (job.status != statusValue) {
      continue;
    }
    outJobs[outCount++] = job;
  }

  error = String();
  return true;
}

// Mark a job in_progress right before we act on it (crash-recovery marker).
bool FirebaseManager::claimJob(const String &collectionPath, const FirestoreJob &job) {
  if (!ensureAuthenticated()) {
    return false;
  }
  DynamicJsonDocument claimDoc(768);
  JsonObject fields = claimDoc.createNestedObject("fields");
  setStringField(fields, "status", "in_progress");
  unsigned long now = currentFirestoreEpoch();
  setTimestampField(fields, "processing_started_at", now);
  setIntField(fields, "processing_started_epoch", (int)now);
  String payload;
  serializeJson(claimDoc, payload);

  String claimResponse;
  int claimStatus = 0;
  if (job.status != "pending" || !job.updateTime.length()) {
    error = "Missing pending job version";
    return false;
  }
  String claimUrl = buildFirestoreUrl(collectionPath + "/" + urlEncodeDocId(job.id)) +
                    "?currentDocument.updateTime=" + urlEncodeDocId(job.updateTime) +
                    "&updateMask.fieldPaths=status"
                    "&updateMask.fieldPaths=processing_started_at"
                    "&updateMask.fieldPaths=processing_started_epoch";
  if (!httpPatchBearerJson(claimUrl, payload, claimResponse, claimStatus) ||
      claimStatus < 200 || claimStatus >= 300) {
    setHttpStatusError(error, "job claim", claimStatus, claimResponse);
    return false;
  }
  error = String();
  return true;
}

bool FirebaseManager::fetchPendingSmsJobs(FirestoreJob *outJobs, int maxJobs, int &outCount) {
  return queryJobsByStatus(kSmsDocPath, "sms_jobs", "pending", maxJobs, outJobs, maxJobs, outCount);
}

bool FirebaseManager::fetchPendingOtpJobs(FirestoreJob *outJobs, int maxJobs, int &outCount) {
  outCount = 0;
  if (!ensureAuthenticated()) {
    return false;
  }

  // Composite equality filter (status==pending AND kind==otp) — equality-only,
  // so Firestore serves it without a manual composite index.
  String payload =
      "{\"structuredQuery\":{\"from\":[{\"collectionId\":\"sms_jobs\"}],"
      "\"where\":{\"compositeFilter\":{\"op\":\"AND\",\"filters\":["
      "{\"fieldFilter\":{\"field\":{\"fieldPath\":\"status\"},\"op\":\"EQUAL\",\"value\":{\"stringValue\":\"pending\"}}},"
      "{\"fieldFilter\":{\"field\":{\"fieldPath\":\"kind\"},\"op\":\"EQUAL\",\"value\":{\"stringValue\":\"otp\"}}}"
      "]}},\"limit\":" + String(maxJobs) + "}}";

  String url = buildFirestoreUrl(kSmsDocPath) + ":runQuery";
  String response;
  int statusCode = 0;
  if (!httpPostBearerJson(url, payload, response, statusCode)) {
    return false;
  }
  if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "otp jobs query", statusCode, response);
    return false;
  }

  DynamicJsonDocument doc(8192);
  if (deserializeJson(doc, response)) {
    error = String("otp jobs parse failed body=") + response;
    return false;
  }

  JsonArray results = doc.as<JsonArray>();
  for (JsonVariant element : results) {
    if (outCount >= maxJobs) {
      break;
    }
    if (!element.containsKey("document")) {
      continue;
    }
    FirestoreJob job;
    parseFirestoreJob(element["document"].as<JsonObjectConst>(), job);
    if (job.status != "pending" || job.kind != "otp") {
      continue;
    }
    outJobs[outCount++] = job;
  }

  error = String();
  return true;
}

bool FirebaseManager::claimSmsJob(const FirestoreJob &job) {
  return claimJob(kSmsJobsPath, job);
}

bool FirebaseManager::fetchNextCallJob(FirestoreJob &outJob) {
  int count = 0;
  if (!queryJobsByStatus(kCallsDocPath, "call_jobs", "pending", 1, &outJob, 1, count) || count == 0) {
    return false;
  }
  if (!claimJob(kCallJobsPath, outJob)) {
    return false;
  }
  outJob.status = "in_progress";
  return true;
}

bool FirebaseManager::updateSmsJobStatus(const FirestoreJob &job, const String &status, const String &errorReason) {
  if (!ensureAuthenticated()) {
    return false;
  }

  DynamicJsonDocument doc(1024);
  JsonObject fields = doc.createNestedObject("fields");
  setStringField(fields, "status", status);
  unsigned long now = currentFirestoreEpoch();
  setTimestampField(fields, "completed_at", now);
  setIntField(fields, "completed_epoch", (int)now);
  setStringField(fields, "error", errorReason);

  String payload;
  serializeJson(doc, payload);

  String response;
  int statusCode = 0;
  const String precondition = status == "timeout" && job.status == "pending"
      ? "?currentDocument.updateTime=" + urlEncodeDocId(job.updateTime)
      : String("?currentDocument.exists=true");
  String url = buildFirestoreUrl(String(kSmsJobsPath) + "/" + urlEncodeDocId(job.id)) + precondition +
               "&updateMask.fieldPaths=status"
               "&updateMask.fieldPaths=completed_at"
               "&updateMask.fieldPaths=completed_epoch"
               "&updateMask.fieldPaths=error";
  if (!httpPatchBearerJson(url, payload, response, statusCode)) {
    return false;
  }
  if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "sms job status", statusCode, response);
    return false;
  }

  error = String();
  return true;
}

bool FirebaseManager::updateCallJobStatus(const FirestoreJob &job,
                                          const String &status,
                                          bool userPicked,
                                          int durationSeconds,
                                          const String &errorReason) {
  if (!ensureAuthenticated()) {
    return false;
  }

  DynamicJsonDocument doc(1280);
  JsonObject fields = doc.createNestedObject("fields");
  setStringField(fields, "status", status);
  unsigned long now = currentFirestoreEpoch();
  setTimestampField(fields, "completed_at", now);
  setIntField(fields, "completed_epoch", (int)now);
  setBoolField(fields, "user_picked", userPicked);
  setIntField(fields, "duration_seconds", durationSeconds);
  setStringField(fields, "error", errorReason);

  String payload;
  serializeJson(doc, payload);

  String response;
  int statusCode = 0;
  String url = buildFirestoreUrl(String(kCallJobsPath) + "/" + urlEncodeDocId(job.id)) +
               "?currentDocument.exists=true"
               "&updateMask.fieldPaths=status"
               "&updateMask.fieldPaths=completed_at"
               "&updateMask.fieldPaths=completed_epoch"
               "&updateMask.fieldPaths=user_picked"
               "&updateMask.fieldPaths=duration_seconds"
               "&updateMask.fieldPaths=error";
  if (!httpPatchBearerJson(url, payload, response, statusCode)) {
    return false;
  }
  if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "call job status", statusCode, response);
    return false;
  }

  error = String();
  return true;
}

bool FirebaseManager::pushSmsReceived(const String &number,
                                      const String &originalMessage,
                                      const String &normalizedMessage,
                                      bool wasDecoded,
                                      bool notified,
                                      bool blocked,
                                      const String &pakistanTimestamp,
                                      int simIndex) {
  if (!ensureAuthenticated()) {
    return false;
  }

  String documentId = safeFirestoreDocumentId(number);
  String documentPath = String(kSmsReceivedPath) + "/" + urlEncodeDocId(documentId);

  DynamicJsonDocument doc(1792);
  JsonObject fields = doc.createNestedObject("fields");
  setStringField(fields, "number", number);
  setStringField(fields, "original_message", originalMessage);
  setStringField(fields, "normalized_message", normalizedMessage);
  setBoolField(fields, "was_decoded", wasDecoded);
  setBoolField(fields, "notified", notified);
  setBoolField(fields, "blocked", blocked);
  setStringField(fields, "last_received_at", pakistanTimestamp);
  setStringField(fields, "source", "ttgo_tcall_v8");
  if (simIndex > 0) {
    setIntField(fields, "sim_index", simIndex);
  }

  String payload;
  serializeJson(doc, payload);

  String response;
  int statusCode = 0;
  if (!httpPatchBearerJson(buildFirestoreUrl(documentPath), payload, response, statusCode)) {
    return false;
  }
  if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "sms received push", statusCode, response);
    return false;
  }

  error = String();
  return true;
}

bool FirebaseManager::pushCallReceived(const String &number,
                                       bool notified,
                                       bool blocked,
                                       const String &pakistanTimestamp) {
  if (!ensureAuthenticated()) {
    return false;
  }

  String documentId = safeFirestoreDocumentId(number);
  String documentPath = String(kCallReceivedPath) + "/" + urlEncodeDocId(documentId);

  DynamicJsonDocument doc(1024);
  JsonObject fields = doc.createNestedObject("fields");
  setStringField(fields, "number", number);
  setBoolField(fields, "notified", notified);
  setBoolField(fields, "blocked", blocked);
  setStringField(fields, "last_received_at", pakistanTimestamp);
  setStringField(fields, "source", "ttgo_tcall_v8");

  String payload;
  serializeJson(doc, payload);

  String response;
  int statusCode = 0;
  if (!httpPatchBearerJson(buildFirestoreUrl(documentPath), payload, response, statusCode)) {
    return false;
  }
  if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "call received push", statusCode, response);
    return false;
  }

  error = String();
  return true;
}

// Atomically +1 an integer field on sim_module/device using a Firestore commit
// transform, so there is no read-modify-write race and a missing field is
// treated as 0.
bool FirebaseManager::incrementDeviceCounter(const char *field) {
  if (!ensureAuthenticated()) {
    return false;
  }

  DynamicJsonDocument doc(1024);
  JsonArray writes = doc.createNestedArray("writes");
  JsonObject transform = writes.createNestedObject().createNestedObject("transform");
  transform["document"] = firestoreDocumentName(kDevicePath);
  JsonObject ft = transform["fieldTransforms"].createNestedArray().createNestedObject();
  ft["fieldPath"] = field;
  ft["increment"]["integerValue"] = "1";

  String payload;
  serializeJson(doc, payload);

  String url = String("https://firestore.googleapis.com/v1/projects/") +
               config.firebaseProjectId + String("/databases/(default)/documents:commit");
  String response;
  int statusCode = 0;
  if (!httpPostBearerJson(url, payload, response, statusCode)) {
    return false;
  }
  if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "device counter increment", statusCode, response);
    return false;
  }
  error = String();
  return true;
}

bool FirebaseManager::pushDeviceHeartbeat(int batteryPercent,
                                          int signalStrength,
                                          const String &networkOperator,
                                          unsigned long epochSeconds) {
  if (!ensureAuthenticated()) {
    return false;
  }

  DynamicJsonDocument doc(768);
  JsonObject fields = doc.createNestedObject("fields");
  setTimestampField(fields, "last_seen_at", epochSeconds);
  setIntField(fields, "last_seen_epoch", (int)epochSeconds);
  setIntField(fields, "battery_percent", batteryPercent);
  setIntField(fields, "signal_strength", signalStrength);
  setStringField(fields, "network_operator", networkOperator);

  String payload;
  serializeJson(doc, payload);

  String response;
  int statusCode = 0;
  String url = buildFirestoreUrl(kDevicePath) +
               "?updateMask.fieldPaths=last_seen_at"
               "&updateMask.fieldPaths=last_seen_epoch"
               "&updateMask.fieldPaths=battery_percent"
               "&updateMask.fieldPaths=signal_strength"
               "&updateMask.fieldPaths=network_operator";
  if (!httpPatchBearerJson(url, payload, response, statusCode)) {
    return false;
  }
  if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "device heartbeat", statusCode, response);
    return false;
  }

  error = String();
  return true;
}

bool FirebaseManager::recoverStuckJobs(unsigned long cutoffEpochSeconds, bool includeSms) {
  if (!ensureAuthenticated()) {
    return false;
  }

  // Server-side query for in_progress jobs only — the old full-collection GET
  // parsed into a fixed 16 KB buffer and silently failed once the collection
  // grew, which disabled recovery exactly when it mattered.
  struct QueryTarget {
    const char *parentPath;
    const char *collectionId;
    const char *jobsPath;
  };
  const QueryTarget targets[] = {
      {kSmsDocPath, "sms_jobs", kSmsJobsPath},
      {kCallsDocPath, "call_jobs", kCallJobsPath},
  };

  const int kMaxStuck = 10;
  FirestoreJob stuck[kMaxStuck];
  for (size_t i = includeSms ? 0 : 1; i < sizeof(targets) / sizeof(targets[0]); ++i) {
    int count = 0;
    if (!queryJobsByStatus(targets[i].parentPath, targets[i].collectionId, "in_progress",
                           kMaxStuck, stuck, kMaxStuck, count)) {
      return false;
    }

    for (int j = 0; j < count; ++j) {
      unsigned long started = stuck[j].processingStartedEpoch;
      if (started == 0 || started >= cutoffEpochSeconds) {
        continue;  // fresh claim still being worked — leave it alone
      }

      DynamicJsonDocument writeDoc(512);
      JsonObject writeFields = writeDoc.createNestedObject("fields");
      setStringField(writeFields, "status", "pending");
      setStringField(writeFields, "error", "recovered_from_stale_processing");
      String payload;
      serializeJson(writeDoc, payload);

      String writeResponse;
      int writeStatus = 0;
      String url = buildFirestoreUrl(String(targets[i].jobsPath) + "/" + urlEncodeDocId(stuck[j].id)) +
                   "?currentDocument.exists=true"
                   "&updateMask.fieldPaths=status"
                   "&updateMask.fieldPaths=error";
      if (!httpPatchBearerJson(url, payload, writeResponse, writeStatus)) {
        return false;
      }
      if (writeStatus < 200 || writeStatus >= 300) {
        setHttpStatusError(error, "stuck job reset", writeStatus, writeResponse);
        return false;
      }
    }
  }

  error = String();
  return true;
}


bool FirebaseManager::fetchBlockLists(BlockLists &out, bool &outActive) {
  if (!ensureAuthenticated()) {
    return false;
  }

  out = BlockLists();
  outActive = true;

  String response;
  int statusCode = 0;
  if (!httpGetBearer(buildFirestoreUrl(kDevicePath), response, statusCode)) {
    return false;
  }
  if (statusCode == 404) {
    error = String();
    return true;
  }
  if (statusCode < 200 || statusCode >= 300) {
    setHttpStatusError(error, "block lists fetch", statusCode, response);
    return false;
  }

  DynamicJsonDocument doc(4096);
  if (deserializeJson(doc, response)) {
    error = String("block lists parse failed body=") + response;
    return false;
  }

  JsonObjectConst fields = doc["fields"].as<JsonObjectConst>();
  outActive = firestoreBoolField(fields, "active", true);
  appendFirestoreArrayStrings(fields["blockedIncomingCallers"], out.incomingCallers, BlockLists::kMax, out.incomingCallerCount);
  appendFirestoreArrayStrings(fields["blockedIncomingSms"], out.incomingSms, BlockLists::kMax, out.incomingSmsCount);
  appendFirestoreArrayStrings(fields["blockedOutgoingCallers"], out.outgoingCallers, BlockLists::kMax, out.outgoingCallerCount);
  appendFirestoreArrayStrings(fields["blockedOutgoingSms"], out.outgoingSms, BlockLists::kMax, out.outgoingSmsCount);

  error = String();
  return true;
}

// Create sim_module/device with default block lists if missing, seeding any
// empty block-list array with ["JAZZ","000"] as an editable template.
bool FirebaseManager::ensureDeviceDocument() {
  String url = buildFirestoreUrl(kDevicePath);
  String response;
  int statusCode = 0;
  if (!httpGetBearer(url, response, statusCode)) {
    return false;
  }

  bool exists = (statusCode >= 200 && statusCode < 300);
  if (!exists && statusCode != 404) {
    setHttpStatusError(error, "device doc check", statusCode, response);
    return false;
  }

  bool seedIncomingCallers = true, seedIncomingSms = true, seedOutgoingCallers = true, seedOutgoingSms = true;
  if (exists) {
    DynamicJsonDocument readDoc(4096);
    if (!deserializeJson(readDoc, response)) {
      JsonObjectConst fields = readDoc["fields"].as<JsonObjectConst>();
      auto hasItems = [&](const char *f) {
        return fields[f]["arrayValue"]["values"].as<JsonArrayConst>().size() > 0;
      };
      seedIncomingCallers = !hasItems("blockedIncomingCallers");
      seedIncomingSms = !hasItems("blockedIncomingSms");
      seedOutgoingCallers = !hasItems("blockedOutgoingCallers");
      seedOutgoingSms = !hasItems("blockedOutgoingSms");
    }
  }

  if (exists && !seedIncomingCallers && !seedIncomingSms && !seedOutgoingCallers && !seedOutgoingSms) {
    return true;  // already present with populated lists
  }

  Serial.println("[FIRESTORE] seeding sim_module/device defaults (JAZZ, 000)");

  DynamicJsonDocument doc(2048);
  JsonObject fields = doc.createNestedObject("fields");
  String mask;
  if (!exists) {
    fields["active"]["booleanValue"] = true;
    fields["name"]["stringValue"] = "TTGO T-Call";
    fields["source"]["stringValue"] = "ttgo_tcall_v8";
    mask += "&updateMask.fieldPaths=active&updateMask.fieldPaths=name&updateMask.fieldPaths=source";
  }
  const char *arrayFields[] = {"blockedIncomingCallers", "blockedIncomingSms", "blockedOutgoingCallers", "blockedOutgoingSms"};
  bool seed[] = {seedIncomingCallers, seedIncomingSms, seedOutgoingCallers, seedOutgoingSms};
  for (size_t i = 0; i < 4; ++i) {
    if (!seed[i]) {
      continue;
    }
    JsonArray values = fields[arrayFields[i]]["arrayValue"].createNestedArray("values");
    values.createNestedObject()["stringValue"] = "JAZZ";
    values.createNestedObject()["stringValue"] = "000";
    mask += String("&updateMask.fieldPaths=") + arrayFields[i];
  }

  String payload;
  serializeJson(doc, payload);
  String writeResponse;
  int writeStatus = 0;
  String patchUrl = url + "?" + (mask.length() ? mask.substring(1) : String());
  if (!httpPatchBearerJson(patchUrl, payload, writeResponse, writeStatus)) {
    return false;
  }
  if (writeStatus < 200 || writeStatus >= 300) {
    setHttpStatusError(error, "device doc seed", writeStatus, writeResponse);
    return false;
  }
  error = String();
  return true;
}

bool FirebaseManager::bootstrapPaths() {
  if (!ensureAuthenticated()) {
    return false;
  }

  // Container documents so the subcollections render cleanly in the console.
  if (!ensureFirestoreDocument(kSmsDocPath) || !ensureFirestoreDocument(kCallsDocPath)) {
    return false;
  }
  if (!ensureDeviceDocument()) {
    return false;
  }

  error = String();
  return true;
}

String FirebaseManager::firestoreDocumentName(const String &path) const {
  String normalizedPath = path;
  if (normalizedPath.startsWith("/")) {
    normalizedPath.remove(0, 1);
  }
  return String("projects/") + config.firebaseProjectId +
         String("/databases/(default)/documents/") + normalizedPath;
}

String FirebaseManager::rootPathFromConfig() const {
  String commandPath = String(config.firebaseCommandPath);
  if (!commandPath.startsWith("/")) {
    commandPath = String("/") + commandPath;
  }

  int firstSlashAfterRoot = commandPath.indexOf('/', 1);
  if (firstSlashAfterRoot <= 0) {
    return String("/ttgo_tcall");
  }

  return commandPath.substring(0, firstSlashAfterRoot);
}

String FirebaseManager::buildPathUrl(const String &path) const {
  String base = String(config.firebaseDatabaseUrl);
  if (base.endsWith("/")) {
    base.remove(base.length() - 1);
  }

  String normalizedPath = path;
  if (!normalizedPath.startsWith("/")) {
    normalizedPath = String("/") + normalizedPath;
  }

  return base + normalizedPath + ".json?auth=" + idToken;
}

String FirebaseManager::buildFirestoreUrl(const String &path) const {
  String normalizedPath = path;
  if (normalizedPath.startsWith("/")) {
    normalizedPath.remove(0, 1);
  }
  return String("https://firestore.googleapis.com/v1/projects/") +
         config.firebaseProjectId +
         String("/databases/(default)/documents/") +
         normalizedPath;
}

bool FirebaseManager::httpGetJson(const String &url, String &responseBody, int &statusCode) {
  String requestUrl = url;
  for (int attempt = 0; attempt < 2; ++attempt) {
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    if (!http.begin(client, requestUrl)) {
      error = String("http get begin failed url=") + requestUrl;
      return false;
    }

    statusCode = http.GET();
    responseBody = http.getString();
    http.end();

    if (statusCode == 404 && attempt == 0 && tryUpdateDatabaseUrlFromBody(responseBody)) {
      requestUrl = rebuildUrlWithCurrentBase(requestUrl);
      continue;
    }
    break;
  }

  return true;
}

bool FirebaseManager::httpPatchJson(const String &url, const String &payload, String &responseBody, int &statusCode) {
  String requestUrl = url;
  for (int attempt = 0; attempt < 2; ++attempt) {
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    if (!http.begin(client, requestUrl)) {
      error = String("http patch begin failed url=") + requestUrl;
      return false;
    }

    http.addHeader("Content-Type", "application/json");
    statusCode = http.PATCH(payload);
    responseBody = http.getString();
    http.end();

    if (statusCode == 404 && attempt == 0 && tryUpdateDatabaseUrlFromBody(responseBody)) {
      requestUrl = rebuildUrlWithCurrentBase(requestUrl);
      continue;
    }
    break;
  }

  return true;
}

bool FirebaseManager::httpGetBearer(const String &url, String &responseBody, int &statusCode) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  if (!http.begin(client, url)) {
    error = String("http bearer get begin failed url=") + url;
    return false;
  }

  http.addHeader("Authorization", String("Bearer ") + idToken);
  statusCode = http.GET();
  responseBody = http.getString();
  http.end();
  return true;
}

bool FirebaseManager::httpPostBearerJson(const String &url, const String &payload, String &responseBody, int &statusCode) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  if (!http.begin(client, url)) {
    error = String("http bearer post begin failed url=") + url;
    return false;
  }

  http.addHeader("Authorization", String("Bearer ") + idToken);
  http.addHeader("Content-Type", "application/json");
  statusCode = http.POST(payload);
  responseBody = http.getString();
  http.end();
  return true;
}

bool FirebaseManager::httpPatchBearerJson(const String &url, const String &payload, String &responseBody, int &statusCode) {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  if (!http.begin(client, url)) {
    error = String("http bearer patch begin failed url=") + url;
    return false;
  }

  http.addHeader("Authorization", String("Bearer ") + idToken);
  http.addHeader("Content-Type", "application/json");
  statusCode = http.PATCH(payload);
  responseBody = http.getString();
  http.end();
  return true;
}

bool FirebaseManager::ensureFirestoreDocument(const String &documentPath) {
  String url = buildFirestoreUrl(documentPath);
  String response;
  int statusCode = 0;
  if (!httpGetBearer(url, response, statusCode)) {
    return false;
  }

  if (statusCode >= 200 && statusCode < 300) {
    return true;
  }

  if (statusCode != 404) {
    setHttpStatusError(error, "firestore folder check", statusCode, response);
    return false;
  }

  Serial.print("[FIRESTORE] ");
  Serial.print(documentPath);
  Serial.println(" not found; creating now");

  DynamicJsonDocument doc(768);
  JsonObject fields = doc.createNestedObject("fields");
  fields["kind"]["stringValue"] = "sim_module_folder";
  fields["path"]["stringValue"] = documentPath;
  fields["source"]["stringValue"] = "ttgo_tcall_v8";
  fields["createdBy"]["stringValue"] = "ttgo_tcall_v8";

  String payload;
  serializeJson(doc, payload);

  String writeResponse;
  int writeStatusCode = 0;
  if (!httpPatchBearerJson(url, payload, writeResponse, writeStatusCode)) {
    return false;
  }

  if (writeStatusCode < 200 || writeStatusCode >= 300) {
    setHttpStatusError(error, "firestore folder create", writeStatusCode, writeResponse);
    return false;
  }

  Serial.print("[FIRESTORE] ");
  Serial.print(documentPath);
  Serial.println(" created");
  return true;
}

bool FirebaseManager::tryUpdateDatabaseUrlFromBody(const String &responseBody) {
  if (responseBody.length() == 0) {
    return false;
  }

  DynamicJsonDocument doc(768);
  if (deserializeJson(doc, responseBody)) {
    return false;
  }

  String correctUrl = doc["correctUrl"] | "";
  if (correctUrl.length() == 0 || !correctUrl.startsWith("http")) {
    return false;
  }

  if (correctUrl.endsWith("/")) {
    correctUrl.remove(correctUrl.length() - 1);
  }

  String current = String(config.firebaseDatabaseUrl);
  if (current == correctUrl) {
    return false;
  }

  strlcpy(config.firebaseDatabaseUrl, correctUrl.c_str(), sizeof(config.firebaseDatabaseUrl));
  error = String("database url auto-corrected to ") + correctUrl;
  return true;
}

String FirebaseManager::rebuildUrlWithCurrentBase(const String &originalUrl) const {
  String base = String(config.firebaseDatabaseUrl);
  if (base.endsWith("/")) {
    base.remove(base.length() - 1);
  }

  int schemePos = originalUrl.indexOf("://");
  if (schemePos < 0) {
    return originalUrl;
  }

  int pathStart = originalUrl.indexOf('/', schemePos + 3);
  if (pathStart < 0) {
    return base;
  }

  return base + originalUrl.substring(pathStart);
}
