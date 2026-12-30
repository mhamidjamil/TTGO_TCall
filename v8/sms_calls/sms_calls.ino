#include <Arduino.h>
#include <Wire.h>
#include <time.h>

#if __has_include("secrets.h")
#include "secrets.h"
#elif __has_include("secrets.example.h")
#include "secrets.example.h"
#endif

#include "SmsTypes.h"
#include "FirmwareVersion.h"
#include "OracleSmsManager.h"

#ifndef ORACLE_SMS_BROKER_URI
#define ORACLE_SMS_BROKER_URI ""
#define ORACLE_SMS_MODULE ""
#define ORACLE_SMS_PASSWORD ""
#define ORACLE_SMS_CA ""
#endif
#ifndef ORACLE_SMS_SIMULATION
#define ORACLE_SMS_SIMULATION false
#endif
#include <Preferences.h>
#include "ConfigManager.h"
#include "WiFiManager.h"
#include "FirebaseManager.h"
#include "RateLimitManager.h"
#include "SMSManager.h"
#include "CallManager.h"
#include "DisplayManager.h"
#include "DHTManager.h"
#include "ThingSpeakManager.h"
#include "WebDashboard.h"
#include "Logger.h"
#include "NtfyManager.h"
#include "PackageManager.h"

static ConfigManager configManager;
static WiFiManager wifiManager;
static FirebaseManager firebaseManager;
static RateLimitManager rateLimitManager;
static SMSManager smsManager;
static CallManager callManager;
static DisplayManager displayManager;
static DHTManager dhtManager;
static ThingSpeakManager thingSpeakManager;
static WebDashboard webDashboard;
static NtfyManager ntfyManager;      // user-facing notifications (ntfyUrl)
static NtfyManager logNtfy;          // operational log channel (ntfyLogUrl); also carries muted incoming SMS
static PackageManager packageManager;
static OracleSmsManager oracleSms;
static Preferences smsPreferences;
static bool oracleModemReady = false;
static unsigned long lastModemRetry = 0;

static bool legacySmsEnabled() {
  return !oracleSms.configured() || webDashboard.firebaseSms.load();
}

static unsigned long lastUiRefresh = 0;
static unsigned long lastCloudPoll = 0;
static unsigned long lastLegacySmsPoll = 0;
static unsigned long lastDelayRead = 0;
static uint32_t firebaseSyncDelaySeconds = 600;
static bool delayReadStarted = false;
static unsigned long lastTelemetryPush = 0;
static unsigned long lastThingSpeakPush = 0;
static unsigned long lastRuntimeSettingsSync = 0;
static unsigned long lastHeartbeatPush = 0;
static unsigned long lastRecoveryRun = 0;
// Retry the counter restore every minute until it lands. Without a restore the
// device will not write counters at all, so this must keep trying rather than
// give up after the one attempt made at boot.
static unsigned long lastCounterRestoreTry = 0;
static const unsigned long counterRestoreRetryMs = 60UL * 1000UL;
static unsigned long pendingPollStartMs = 0;
static unsigned long lastWifiReconnect = 0;
// Retry STA every 5 minutes when in AP/OFFLINE mode (e.g. router was slow to
// boot after a power outage). 5 min gives routers plenty of warm-up time and
// means the first retry fires ~5 min after boot, matching the user's expectation
// of "wait 5 minutes then try all saved networks again".
static const unsigned long wifiReconnectIntervalMs = 5UL * 60UL * 1000UL;
static unsigned long lastFirebaseRetry = 0;
// Retry Firebase init every 90 s when WiFi is connected but Firebase is not ready.
// Covers the "router up but uplink/DNS not ready yet at boot" case: WiFi connects,
// but firebaseManager.begin() failed for lack of internet, so the device stays
// online yet never reaches Firebase/ThingSpeak until this retry succeeds.
static const unsigned long firebaseRetryIntervalMs = 90UL * 1000UL;
static V8Config runtimeConfig;
static String startupBootTime;
static String startupIp;
static bool lastTelemetryPushOk = false;
static String lastTelemetryPushMessage = "not_attempted";
// wifi mode + IP of the last status we wrote; empty forces the next push.
static String lastStatusFingerprint;
// Minimum gap between telemetry/ThingSpeak pushes. We never push more often than
// this, no matter how low intervalOfDhtSeconds is set — avoids spamming Firebase
// and ThingSpeak every few seconds. Adjust here if a faster cadence is ever needed.
static const unsigned long kMinTelemetryIntervalMs = 60UL * 1000UL;
static unsigned long telemetryIntervalMs = kMinTelemetryIntervalMs;
static unsigned long thingSpeakIntervalMs = kMinTelemetryIntervalMs;
// Re-sync runtime settings from Firebase every 5 minutes, so dashboard/cloud
// edits (limits, intervals, ntfy, tokens) take effect within 5 min without a
// reboot. (There is no 30 s sync job; polling for SMS/call JOBS is separate and
// runs on pollingIntervalSeconds.)
static const unsigned long runtimeSettingsSyncIntervalMs = 5UL * 60UL * 1000UL;
// Heartbeat and stuck-job recovery both ran once a minute, which is 2880 Firestore
// operations a day for data that barely moves. Five minutes is still well inside
// the dashboard's online window and the 5-minute stuck-job threshold.
static const unsigned long heartbeatIntervalMs = 5UL * 60UL * 1000UL;
static const unsigned long recoveryIntervalMs = 5UL * 60UL * 1000UL;
static const unsigned long stuckJobAgeSeconds = 5UL * 60UL;
static const unsigned long missedCallRingMs = 8000UL;
static const bool missedCallMode = true;
// Mirror the DHT reading into the Realtime Database. Off unless the operator
// turns it on: the reading already reaches ThingSpeak, the OLED and the local
// dashboard, so the per-minute Firebase write bought nothing.
static bool pushDhtToFirebase = false;
static bool showFirebasePushLogs = true;
static bool showThingSpeakPushLogs = true;
static bool jobLogs = true;
static BlockLists blockLists;
// The operator's on/off switch on sim_module/device, cached from the same read
// that refreshes the block lists. Jobs are refused until it has been read once.
static bool gatewayActive = true;
static bool gatewayStatusKnown = false;
static unsigned long lastBlockListSync = 0;
static const unsigned long blockListSyncIntervalMs = 60UL * 1000UL;
// SIM inbox drain: one backlogged message per minute, so a message that arrived
// while the device was off or busy still gets reported. Backs off to 5 minutes
// while a message cannot be cleared (Firestore down), so a stuck message is not
// re-notified once a minute forever.
static unsigned long nextSimDrainAtMs = 0;
static const unsigned long simDrainIntervalMs = 60UL * 1000UL;
static const unsigned long simDrainBackoffMs = 5UL * 60UL * 1000UL;
// SMS batch processing: grab up to 5 pending jobs, then send one at a time with a
// random 5–30 s anti-SIM-ban gap. The next batch is not fetched until this one is
// drained. A stuck batch is abandoned (rescue) after smsBatchRescueMs.
static const int kSmsBatchMax = 5;
static FirestoreJob smsBatch[kSmsBatchMax];
static int smsBatchCount = 0;
static int smsBatchIndex = 0;
static bool clearingExpiredSms = false;
static unsigned long nextSmsSendAtMs = 0;
static unsigned long smsBatchStartedMs = 0;
static const unsigned long smsBatchRescueMs = 5UL * 60UL * 1000UL;
static bool rateLimitAlerted = false;
// Endless-loop guard: remember the last sends (job id + message hash). If a job
// we already sent reappears as pending with the SAME text within the window, its
// status update must have failed to land — mark it failed instead of re-sending,
// so a broken write path can never blast the same SMS in a loop again.
struct RecentSend {
  unsigned long hash;
  unsigned long sentAtMs;
};
static const int kRecentSendMax = 10;
static RecentSend recentSends[kRecentSendMax];
static int recentSendNext = 0;
static const unsigned long duplicateSendWindowMs = 15UL * 60UL * 1000UL;
static String modemLineBuffer;
static bool awaitingSmsBody = false;
static String pendingSmsNumber;
static int pendingSmsIndex = -1;
static String lastCallNumber;
static unsigned long lastCallHandledMs = 0;
static const unsigned long duplicateCallWindowMs = 30000UL;

static void initializeModemHardware() {
  Wire.begin(I2C_SDA_PIN_DEFAULT, I2C_SCL_PIN_DEFAULT);

  Wire.beginTransmission(0x75);
  Wire.write(0x00);
  Wire.write(0x37);
  Wire.endTransmission();

  pinMode(MODEM_PWKEY_PIN_DEFAULT, OUTPUT);
  pinMode(MODEM_RST_PIN_DEFAULT, OUTPUT);
  pinMode(MODEM_POWER_ON_PIN_DEFAULT, OUTPUT);
  digitalWrite(MODEM_PWKEY_PIN_DEFAULT, LOW);
  digitalWrite(MODEM_RST_PIN_DEFAULT, HIGH);
  digitalWrite(MODEM_POWER_ON_PIN_DEFAULT, HIGH);

  Serial1.begin(MODEM_SERIAL_BAUD_DEFAULT, SERIAL_8N1, MODEM_RX_PIN_DEFAULT, MODEM_TX_PIN_DEFAULT);
  delay(3000);
}

static String digitsOnly(const String &input) {
  String out;
  for (size_t i = 0; i < input.length(); ++i) {
    char c = input.charAt(i);
    if (c >= '0' && c <= '9') {
      out += c;
    }
  }
  return out;
}

static String normalizePhoneNumber(const String &raw) {
  String digits = digitsOnly(raw);
  if (digits.startsWith("00")) {
    digits = digits.substring(2);
  }
  if (digits.startsWith("0") && digits.length() == 11) {
    digits = String(runtimeConfig.defaultCountryCode) + digits.substring(1);
  }
  if (digits.length() == 10) {
    digits = String(runtimeConfig.defaultCountryCode) + digits;
  }
  if (digits.length() < 12) {
    return String();
  }
  return String("+") + digits;
}

static String displayPhoneNumber(const String &raw) {
  String normalized = normalizePhoneNumber(raw);
  return normalized.length() > 0 ? normalized : raw;
}

static bool numbersMatch(const String &left, const String &right) {
  String leftDigits = digitsOnly(left);
  String rightDigits = digitsOnly(right);
  // Alphanumeric sender IDs (e.g. "JAZZ", "Telenor") carry no digits, so the
  // numeric comparison below can never match them. Compare them as case-
  // insensitive text instead, otherwise such senders can never be blocked.
  if (leftDigits.length() == 0 || rightDigits.length() == 0) {
    String leftText = left;
    String rightText = right;
    leftText.trim();
    rightText.trim();
    leftText.toLowerCase();
    rightText.toLowerCase();
    return leftText.length() > 0 && leftText == rightText;
  }
  if (leftDigits == rightDigits) {
    return true;
  }
  String leftNormalized = normalizePhoneNumber(left);
  String rightNormalized = normalizePhoneNumber(right);
  if (leftNormalized.length() > 0 && rightNormalized.length() > 0 && leftNormalized == rightNormalized) {
    return true;
  }
  return leftDigits.length() >= 10 &&
         rightDigits.length() >= 10 &&
         leftDigits.substring(leftDigits.length() - 10) == rightDigits.substring(rightDigits.length() - 10);
}

static bool isBlockedNumber(const String &number, const String *blockedNumbers, size_t blockedCount) {
  for (size_t i = 0; i < blockedCount; ++i) {
    if (numbersMatch(number, blockedNumbers[i])) {
      return true;
    }
  }
  return false;
}

// ---- Incoming SMS UCS2/UTF-16BE normalization ----
static bool isHexString(const String &value) {
  if (value.length() == 0) {
    return false;
  }
  for (size_t i = 0; i < value.length(); ++i) {
    char c = value.charAt(i);
    bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    if (!hex) {
      return false;
    }
  }
  return true;
}

static int hexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return 0;
}

// Decode a UTF-16BE hex string to UTF-8. A trailing partial code unit (a message
// truncated in transit) is dropped rather than failing the whole body: a readable
// prefix beats dumping raw hex at the operator. Returns false if the result is not
// mostly printable, so non-text hex is left untouched. BMP only.
static bool decodeUcs2Hex(const String &hex, String &out) {
  out = "";
  size_t units = hex.length() / 4;
  if (units == 0) {
    return false;
  }
  size_t printable = 0;
  for (size_t i = 0; i < units; ++i) {
    int hi = (hexNibble(hex.charAt(i * 4)) << 4) | hexNibble(hex.charAt(i * 4 + 1));
    int lo = (hexNibble(hex.charAt(i * 4 + 2)) << 4) | hexNibble(hex.charAt(i * 4 + 3));
    uint16_t cp = (uint16_t)((hi << 8) | lo);
    if (cp >= 0xD800 && cp <= 0xDFFF) {
      return false;  // surrogate pair (non-BMP) — not handled
    }
    if (cp < 0x80) {
      out += (char)cp;
    } else if (cp < 0x800) {
      out += (char)(0xC0 | (cp >> 6));
      out += (char)(0x80 | (cp & 0x3F));
    } else {
      out += (char)(0xE0 | (cp >> 12));
      out += (char)(0x80 | ((cp >> 6) & 0x3F));
      out += (char)(0x80 | (cp & 0x3F));
    }
    if (cp == 0x09 || cp == 0x0A || cp == 0x0D || (cp >= 0x20 && cp != 0x7F)) {
      printable++;
    }
  }
  return (printable * 100) >= (units * 80);
}

// If the body looks like UCS2 (hex, starts 00xx, decodes to text), return the
// decoded text; otherwise return the original unchanged. The length no longer has
// to be an exact multiple of 4 so truncated bodies still come out readable.
// (SmsNormalization is defined in SmsTypes.h so it precedes auto-prototypes.)
static SmsNormalization normalizeSmsBody(const String &raw) {
  SmsNormalization result;
  result.original = raw;
  result.text = raw;
  result.wasDecoded = false;

  if (raw.length() >= 4 && isHexString(raw) && raw.startsWith("00")) {
    String decoded;
    if (decodeUcs2Hex(raw, decoded)) {
      result.text = decoded;
      result.wasDecoded = true;
    } else {
      Serial.println("[SMS] UCS2 decode failed or not printable; keeping original message");
    }
  }
  return result;
}

static void logJob(const String &message) {
  if (jobLogs) {
    Serial.print("[JOB] ");
    Serial.println(message);
  }
}

// Push an operational log/status/error line to the ntfyLogUrl ntfy channel (and
// always to serial). Best-effort: silently no-ops if the log URL is unset or
// WiFi is down. Use for job lifecycle (pending/processing/sent/failed) and any
// bad event the operator should see instantly.
static void pushLog(const String &title, const String &message) {
  Serial.print("[LOG] ");
  Serial.print(title);
  Serial.print(": ");
  Serial.println(message);
  logNtfy.notify(title, message);
}

static unsigned long currentEpochSeconds() {
  time_t now = time(nullptr);
  if (now > 1000) {
    return (unsigned long)now;
  }
  return millis() / 1000UL;
}

// Same clock, but 0 instead of the uptime fallback. Quota windows are calendar
// windows, and uptime seconds are not a date: feeding them in would put the
// counters in some 1970 window and reset them the moment NTP finally answered.
static unsigned long wallClockEpochSeconds() {
  time_t now = time(nullptr);
  return now > 1000 ? (unsigned long)now : 0UL;
}

static String formatEventTime(unsigned long epochSeconds) {
  if (epochSeconds > 1000) {
    time_t pakistanTime = (time_t)epochSeconds + (5 * 60 * 60);
    struct tm timeInfo;
    if (gmtime_r(&pakistanTime, &timeInfo)) {
      char buffer[24];
      strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S PKT", &timeInfo);
      return String(buffer);
    }
  }
  return String("uptime ") + String(millis() / 1000UL) + String("s");
}

static String dayKeyFromEpoch(unsigned long epochSeconds) {
  if (epochSeconds > 1000) {
    time_t raw = (time_t)epochSeconds;
    struct tm timeInfo;
    if (gmtime_r(&raw, &timeInfo)) {
      char buffer[12];
      strftime(buffer, sizeof(buffer), "%Y-%m-%d", &timeInfo);
      return String(buffer);
    }
  }
  return String("1970-01-01");
}

static String readModemResponse(unsigned long timeoutMs) {
  String buffer;
  unsigned long started = millis();
  while (millis() - started < timeoutMs) {
    while (Serial1.available()) {
      buffer += (char)Serial1.read();
      if (buffer.indexOf("\r\nOK\r\n") != -1 || buffer.indexOf("\r\nERROR\r\n") != -1) {
        return buffer;
      }
    }
    delay(10);
  }
  return buffer;
}

static int querySignalStrength() {
  Serial1.println("AT+CSQ");
  String response = readModemResponse(1500);
  int marker = response.indexOf("+CSQ:");
  if (marker < 0) {
    return -1;
  }
  int comma = response.indexOf(',', marker);
  if (comma < 0) {
    return -1;
  }
  String rssi = response.substring(marker + 5, comma);
  rssi.trim();
  return rssi.toInt();
}

static int queryBatteryPercent() {
  Serial1.println("AT+CBC");
  String response = readModemResponse(1500);
  int marker = response.indexOf("+CBC:");
  if (marker < 0) {
    return -1;
  }
  int firstComma = response.indexOf(',', marker);
  int secondComma = response.indexOf(',', firstComma + 1);
  if (firstComma < 0 || secondComma < 0) {
    return -1;
  }
  String percent = response.substring(firstComma + 1, secondComma);
  percent.trim();
  return percent.toInt();
}

static String queryNetworkOperator() {
  Serial1.println("AT+COPS?");
  String response = readModemResponse(2000);
  int firstQuote = response.indexOf('"');
  int secondQuote = response.indexOf('"', firstQuote + 1);
  if (firstQuote < 0 || secondQuote < 0) {
    return String();
  }
  return response.substring(firstQuote + 1, secondQuote);
}

static String quotedField(const String &line, int fieldIndex) {
  int searchFrom = 0;
  for (int i = 0; i <= fieldIndex; ++i) {
    int startQuote = line.indexOf('"', searchFrom);
    if (startQuote < 0) {
      return String();
    }
    int endQuote = line.indexOf('"', startQuote + 1);
    if (endQuote < 0) {
      return String();
    }
    if (i == fieldIndex) {
      return line.substring(startQuote + 1, endQuote);
    }
    searchFrom = endQuote + 1;
  }
  return String();
}

static void processIncomingCall(const String &rawNumber) {
  String number = displayPhoneNumber(rawNumber);
  unsigned long epochSeconds = currentEpochSeconds();
  String pakistanTimestamp = formatEventTime(epochSeconds);
  if (numbersMatch(number, lastCallNumber) && millis() - lastCallHandledMs < duplicateCallWindowMs) {
    Serial.print("[CALL] duplicate ignored number=");
    Serial.println(number);
    return;
  }
  lastCallNumber = number;
  lastCallHandledMs = millis();

  bool blocked = isBlockedNumber(number, blockLists.incomingCallers, blockLists.incomingCallerCount);
  bool firebaseOk = false;
  if (firebaseManager.isReady()) {
    firebaseOk = firebaseManager.pushCallReceived(number, !blocked, blocked, pakistanTimestamp);
    if (!firebaseOk) {
      Logger::warn("FIREBASE", firebaseManager.lastError().c_str());
    }
    firebaseManager.incrementDeviceCounter("totalCallsReceived");
    if (blocked) {
      firebaseManager.incrementDeviceCounter("totalCallsMutedIncoming");
    }
  }

  Serial.print("[CALL] incoming number=");
  Serial.print(number);
  Serial.print(" blocked=");
  Serial.print(blocked ? "yes" : "no");
  Serial.print(" time=");
  Serial.print(pakistanTimestamp);
  Serial.print(" firestore=");
  Serial.println(firebaseOk ? "ok" : "failed");

  if (blocked) {
    Logger::info("CALL", "Blocked caller logged without ntfy");
    return;
  }

  String message = String("Incoming call at ") + pakistanTimestamp;
  if (ntfyManager.notify(String("call from ") + number, message)) {
    Serial.print("[NTFY] call notification sent number=");
    Serial.println(number);
  } else {
    Logger::warn("NTFY", ntfyManager.lastError().c_str());
  }
}

// Returns true if `number` is in the comma-separated list (phone-aware matching).
static bool isNumberInList(const String &number, const char *commaSeparatedList) {
  if (!commaSeparatedList || strlen(commaSeparatedList) == 0) {
    return false;
  }
  String list = String(commaSeparatedList);
  int start = 0;
  while (start < (int)list.length()) {
    int comma = list.indexOf(',', start);
    String entry;
    if (comma < 0) {
      entry = list.substring(start);
      start = list.length();
    } else {
      entry = list.substring(start, comma);
      start = comma + 1;
    }
    entry.trim();
    if (entry.length() > 0 && number.length() > 0 && number == normalizePhoneNumber(entry)) {
      return true;
    }
  }
  return false;
}

static bool isAdminOrAuthentic(const String &number) {
  String normalized = normalizePhoneNumber(number);
  return isNumberInList(normalized, runtimeConfig.adminNumbers) ||
         isNumberInList(normalized, runtimeConfig.authenticNumbers);
}

// Parse [newwifi: 'ssid', password: 'pass'] or [..., reboot: true].
// Returns true and populates out-params when the pattern matches.
static bool parseWifiConfigSms(const String &text, String &outSsid, String &outPass, bool &outReboot) {
  String lower = text;
  lower.toLowerCase();

  if (lower.startsWith("wifi add ") || lower.startsWith("wifi add:") ||
      lower.startsWith("wifi reboot ") || lower.startsWith("wifi reboot:")) {
    outReboot = lower.startsWith("wifi reboot");
    int start = outReboot ? 12 : 9;
    while (text[start] == ' ') ++start;
    if (text[start] == '"') {
      int endName = text.indexOf('"', start + 1);
      int password = endName + 1;
      while (text[password] == ' ') ++password;
      if (endName > start + 1 && password > endName + 1 && text[password] == '"') {
        int endPassword = text.indexOf('"', password + 1);
        if (endPassword > password && endPassword == (int)text.length() - 1) {
          outSsid = text.substring(start + 1, endName);
          outPass = text.substring(password + 1, endPassword);
          return true;
        }
      }
    }
    int separator = text.indexOf('|', start);
    if (separator <= start) return false;
    outSsid = text.substring(start, separator);
    outPass = text.substring(separator + 1);
    return true;
  }

  int start = lower.indexOf("[newwifi:");
  if (start != 0) {
    return false;
  }

  int q1 = text.indexOf('\'', start + 9);
  if (q1 < 0) {
    return false;
  }
  int q2 = text.indexOf('\'', q1 + 1);
  if (q2 <= q1) {
    return false;
  }
  outSsid = text.substring(q1 + 1, q2);

  int passKey = lower.indexOf("password:", q2);
  if (passKey < 0) {
    return false;
  }
  int q3 = text.indexOf('\'', passKey + 9);
  if (q3 < 0) {
    return false;
  }
  int q4 = text.indexOf('\'', q3 + 1);
  if (q4 <= q3) {
    return false;
  }
  outPass = text.substring(q3 + 1, q4);

  outReboot = lower.indexOf("reboot: true", q4) >= 0 || lower.indexOf("reboot:true", q4) >= 0;
  return outSsid.length() > 0;
}

static String dashboardAddress() {
  const IPAddress ip = wifiManager.localIp();
  if (ip == IPAddress(0, 0, 0, 0)) return "offline, connect Wi-Fi first";
  return String("http://") + ip.toString() + ":" + String(runtimeConfig.webServerPort) + "/dashboard.html";
}

// Handle one incoming SMS, live from the modem or drained off the SIM. Being on
// the incoming ignore list never skips any of this — the message is still decoded,
// parsed for a subscription, archived and deleted; only the notification channel
// changes. Returns true when the SIM slot is free again (deleted, or nothing to
// delete), which is what tells the drain job it may move on to the next message.
static bool processIncomingSms(const String &rawNumber, const String &rawMessage, int smsIndex) {
  String number = displayPhoneNumber(rawNumber);
  unsigned long epochSeconds = currentEpochSeconds();
  String pakistanTimestamp = formatEventTime(epochSeconds);

  // Normalize UCS2/UTF-16BE payloads before storing or notifying.
  SmsNormalization norm = normalizeSmsBody(rawMessage);

  String commandType = norm.text;
  commandType.trim();
  commandType.toLowerCase();
  if (commandType == "status" || commandType == "url" || commandType == "protocol" || commandType == "help" || commandType.startsWith("wifi ") || commandType.startsWith("[newwifi")) {
    bool saved = false;
    bool reboot = false;
    bool authorized = isAdminOrAuthentic(number);
    const char *usage = "WIFI ADD: \"My Home WiFi\" \"my secret password\"\nQuotes inside? WIFI ADD: My \"Home\" WiFi|my password\nREBOOT saves and restarts. STATUS: URL. PROTOCOL: code.";
    const char *reply = usage;
    String commandReply;
    if (authorized && (commandType == "status" || commandType == "url")) {
      commandReply = String("Status: ") + wifiManager.modeName() + " " + wifiManager.localIp().toString() +
                     " SMS: " + (legacySmsEnabled() ? "Firebase" : (oracleSms.online() ? "Oracle online" : "Oracle waiting")) +
                     "\nURL: " + dashboardAddress();
      reply = commandReply.c_str();
    } else if (authorized && commandType == "protocol") {
      commandReply = String("SMS route code: ") + webDashboard.issueProtocolPin() + ". Valid for 5 minutes. Enter at " + webDashboard.docsUrl();
      reply = commandReply.c_str();
    } else if (authorized && commandType != "help") {
      String ssid, pass;
      String command = norm.text;
      while (command.startsWith(" ")) command.remove(0, 1);
      if (parseWifiConfigSms(command, ssid, pass, reboot)) {
        saved = configManager.addWifiNetwork(ssid, pass);
        reply = saved ? (reboot ? "Wi-Fi saved. Restarting now." : "Wi-Fi saved. It will be tried on the next boot or reconnect.")
                      : "Wi-Fi could not be saved. Check the name, password and available slots (8 maximum).";
      }
    }
    bool cleared = smsIndex <= 0 || smsManager.deleteMessage(smsIndex);
    if (!authorized) Logger::warn("WIFI", "Ignored a command from an unauthorized sender");
    else if (cleared) {
      const bool replied = smsManager.sendMessage(number, reply);
      Logger::info("WIFI", replied ? "Command reply accepted by modem" : "Command reply could not be confirmed");
    } else Logger::warn("WIFI", "Could not clear the command from the SIM");
    if (cleared && saved && reboot) ESP.restart();
    return cleared;
  }

  // Package subscription detection (content-based, ANY sender — the operator's
  // confirmation comes from a short code / alphanumeric ID, not an admin number).
  // PackageManager persists the new expiry and sends its own detailed ntfy, so we
  // suppress the generic ntfy below when it handles the message. The SMS is still
  // archived to Firestore and cleared from the SIM by the normal flow.
  bool isPackageMsg = packageManager.handleIncomingSms(norm.text, epochSeconds);

  bool blocked = isBlockedNumber(number, blockLists.incomingSms, blockLists.incomingSmsCount);

  bool firebaseOk = false;
  if (firebaseManager.isReady()) {
    firebaseOk = firebaseManager.pushSmsReceived(number, norm.original, norm.text, norm.wasDecoded, !blocked, blocked, pakistanTimestamp, smsIndex);
    if (!firebaseOk) {
      Logger::warn("FIREBASE", firebaseManager.lastError().c_str());
    }
    firebaseManager.incrementDeviceCounter("totalSmsReceived");
    if (blocked) {
      firebaseManager.incrementDeviceCounter("totalSmsMutedIncoming");
    }
  }

  Serial.print("[SMS] incoming index=");
  Serial.print(smsIndex);
  Serial.print(" number=");
  Serial.print(number);
  Serial.print(" blocked=");
  Serial.print(blocked ? "yes" : "no");
  Serial.print(" decoded=");
  Serial.print(norm.wasDecoded ? "yes" : "no");
  Serial.print(" time=");
  Serial.print(pakistanTimestamp);
  Serial.print(" firestore=");
  Serial.print(firebaseOk ? "ok" : "failed");
  Serial.print(" message=");
  Serial.println(norm.text);

  // Mark text we reconstructed from hex, so the operator can tell a decoded body
  // apart from one that arrived readable. Applies on every channel.
  String body = norm.wasDecoded ? norm.text + "\n\n(converted-to-english)" : norm.text;

  // Ignore-listed senders are routed to the operational channel rather than
  // silenced, so muted traffic stays visible without mixing into the main one.
  NtfyManager &channel = blocked ? logNtfy : ntfyManager;
  const char *channelTitle = blocked ? "muted sms from " : "sms from ";
  if (isPackageMsg && !blocked) {
    Logger::info("PACKAGE", "Subscription SMS detected; package notification sent");
  } else if (channel.notify(String(channelTitle) + number, body)) {
    Serial.print("[NTFY] ");
    Serial.print(blocked ? "muted" : "sms");
    Serial.print(" notification sent number=");
    Serial.print(number);
    Serial.print(" message=");
    Serial.println(body);
  } else {
    Logger::warn("NTFY", channel.lastError().c_str());
  }

  if (smsIndex <= 0) {
    return true;  // live +CMT delivery, never stored on the SIM
  }
  if (!firebaseOk) {
    Serial.print("[SMS] kept on SIM because Firestore upload failed index=");
    Serial.println(smsIndex);
    return false;
  }
  if (smsManager.deleteMessage(smsIndex)) {
    Serial.print("[SMS] deleted from SIM index=");
    Serial.println(smsIndex);
    return true;
  }
  Serial.print("[SMS] delete failed index=");
  Serial.println(smsIndex);
  return false;
}

// Drain the SIM inbox one message per tick.
//
// The modem only pushes +CMTI/+CMT for a message that arrives while we are
// listening. Anything delivered while the device was off, rebooting, or busy in a
// blocking AT sequence just sits in SIM storage, unread, forever — which is how an
// inbox of ~58 messages built up and how a package subscription confirmation was
// missed. This is the safety net: list what is on the SIM, take the first entry,
// run it through the normal incoming path (decode, package detection, archive,
// notify), and let that path delete it. The next tick picks up the next one until
// the inbox is empty, at which point the listing is just "OK" and this is cheap.
static void drainSimInbox() {
  nextSimDrainAtMs = millis() + simDrainIntervalMs;

  String listing = smsManager.listMessages();
  int header = listing.indexOf("+CMGL:");
  if (header < 0) {
    logJob("sim inbox empty");
    return;
  }

  int headerEnd = listing.indexOf('\n', header);
  if (headerEnd < 0) {
    return;
  }
  String headerLine = listing.substring(header, headerEnd);
  headerLine.trim();

  // +CMGL: <index>,"<status>","<sender>",...  — sender is the second quoted field.
  int colon = headerLine.indexOf(':');
  int comma = headerLine.indexOf(',');
  if (colon < 0 || comma < 0 || comma < colon) {
    return;
  }
  int smsIndex = headerLine.substring(colon + 1, comma).toInt();
  String sender = quotedField(headerLine, 1);
  if (smsIndex <= 0 || sender.length() == 0) {
    Serial.print("[SMS] drain: unparsable listing header: ");
    Serial.println(headerLine);
    return;
  }

  // Body runs to the next entry, or to the trailing OK. Keep every line: a plain
  // text SMS can wrap, and the live +CMGR path only ever captured the first line.
  int bodyEnd = listing.indexOf("+CMGL:", headerEnd);
  if (bodyEnd < 0) {
    bodyEnd = listing.length();
  }
  String body = listing.substring(headerEnd + 1, bodyEnd);
  body.replace("\r", "");
  body.trim();
  // The last entry is followed by the AT terminator on its own line. Only strip it
  // when it stands alone, so a message that genuinely ends in "OK" keeps its text.
  if (body.endsWith("\nOK")) {
    body.remove(body.length() - 3);
  } else if (body == "OK") {
    body = String();
  }
  body.trim();
  if (body.length() == 0) {
    Serial.print("[SMS] drain: empty body, deleting index=");
    Serial.println(smsIndex);
    smsManager.deleteMessage(smsIndex);
    return;
  }

  Serial.print("[SMS] drain: processing backlog index=");
  Serial.print(smsIndex);
  Serial.print(" from=");
  Serial.println(sender);
  if (!processIncomingSms(sender, body, smsIndex)) {
    // Still on the SIM (Firestore write or the delete failed). Back off instead of
    // re-notifying the same message every tick.
    nextSimDrainAtMs = millis() + simDrainBackoffMs;
    Serial.println("[SMS] drain: message kept on SIM; backing off");
  }
}

static void handleModemLine(String line) {
  line.trim();
  if (line.length() == 0) {
    return;
  }

  if (awaitingSmsBody) {
    awaitingSmsBody = false;
    processIncomingSms(pendingSmsNumber, line, pendingSmsIndex);
    pendingSmsNumber = String();
    pendingSmsIndex = -1;
    return;
  }

  if (line.startsWith("+CLIP:")) {
    String callerNumber = quotedField(line, 0);
    callManager.hangUp();
    processIncomingCall(callerNumber);
    return;
  }

  if (line.startsWith("+CMT:")) {
    pendingSmsNumber = quotedField(line, 0);
    awaitingSmsBody = pendingSmsNumber.length() > 0;
    return;
  }

  if (line.startsWith("+CMGR:")) {
    pendingSmsNumber = quotedField(line, 1);
    awaitingSmsBody = pendingSmsNumber.length() > 0;
    return;
  }

  if (line.startsWith("+CMTI:")) {
    int comma = line.lastIndexOf(',');
    if (comma > 0) {
      String index = line.substring(comma + 1);
      index.trim();
      pendingSmsIndex = index.toInt();
      Serial1.print("AT+CMGR=");
      Serial1.println(index);
    }
  }
}

static void handleModemEvents() {
  while (Serial1.available()) {
    char c = (char)Serial1.read();
    if (c == '\r') {
      continue;
    }
    if (c == '\n') {
      handleModemLine(modemLineBuffer);
      modemLineBuffer = String();
      continue;
    }
    modemLineBuffer += c;
    if (modemLineBuffer.length() > 512) {
      modemLineBuffer = String();
    }
  }
}

// Random anti-SIM-ban gap between actual GSM sends (5–30 s).
static unsigned long randomSendDelayMs() {
  return 5000UL + (unsigned long)random(0, 25001);
}

// djb2 over "id|message" — cheap fingerprint for the duplicate-send guard.
static unsigned long sendFingerprint(const String &id, const String &message) {
  unsigned long hash = 5381UL;
  for (size_t i = 0; i < id.length(); ++i) {
    hash = ((hash << 5) + hash) + (unsigned char)id.charAt(i);
  }
  hash = ((hash << 5) + hash) + (unsigned char)'|';
  for (size_t i = 0; i < message.length(); ++i) {
    hash = ((hash << 5) + hash) + (unsigned char)message.charAt(i);
  }
  return hash;
}

static bool wasRecentlySent(unsigned long fingerprint) {
  for (int i = 0; i < kRecentSendMax; ++i) {
    if (recentSends[i].hash == fingerprint && recentSends[i].sentAtMs != 0 &&
        millis() - recentSends[i].sentAtMs < duplicateSendWindowMs) {
      return true;
    }
  }
  return false;
}

static void recordSent(unsigned long fingerprint) {
  recentSends[recentSendNext].hash = fingerprint;
  recentSends[recentSendNext].sentAtMs = millis();
  recentSendNext = (recentSendNext + 1) % kRecentSendMax;
}

// Write the counters to Firebase, but never before the stored snapshot has been
// read back: pushing boot-time zeros is what used to wipe the real monthly total
// and leave the cloud showing 1 after every restart.
static void pushCounterSnapshot() {
  if (!rateLimitManager.isRestored()) {
    return;
  }
  if (!firebaseManager.updateCounterSnapshot(
          rateLimitManager.dailyCount(),
          rateLimitManager.weeklyCount(),
          rateLimitManager.monthlyCount(),
          rateLimitManager.dayKey(),
          rateLimitManager.weekKey(),
          rateLimitManager.monthKey())) {
    Logger::warn("RATE_LIMIT", firebaseManager.lastError().c_str());
  }
}

// Mirror the device status to Firebase only when it actually differs from what
// we last wrote. Nothing in this node moves between reboots and network changes,
// so the old once-a-minute rewrite was ~1400 pointless writes a day.
static void pushStatusIfChanged() {
  if (!firebaseManager.isReady()) {
    return;
  }
  String ipAddress = wifiManager.localIp().toString();
  String fingerprint = wifiManager.modeName() + String("|") + ipAddress;
  if (fingerprint == lastStatusFingerprint) {
    return;
  }
  if (firebaseManager.pushStartupStatus(startupBootTime, wifiManager.modeName(), ipAddress, true)) {
    lastStatusFingerprint = fingerprint;
    if (showFirebasePushLogs) {
      Logger::info("FIREBASE", "Status pushed");
    }
  } else {
    Logger::warn("FIREBASE", firebaseManager.lastError().c_str());
  }
}

// Fetch + process one pending CALL job per poll (calls are low volume and don't
// need the anti-ban pacing that bulk SMS does).
static bool processCallJob() {
  FirestoreJob callJob;
  if (!firebaseManager.fetchNextCallJob(callJob)) {
    return false;
  }
  pushLog("call processing", String("dialing ") + displayPhoneNumber(callJob.phoneNumber));
  String normalizedNumber = normalizePhoneNumber(callJob.phoneNumber);
  if (normalizedNumber.length() == 0) {
    pushLog("call failed", String(callJob.id) + " invalid number");
    firebaseManager.updateCallJobStatus(callJob, "failed", false, 0, "number_invalid");
  } else if (!gatewayStatusKnown) {
    pushLog("call failed", normalizedNumber + " device status unavailable");
    firebaseManager.updateCallJobStatus(callJob, "failed", false, 0, "device_status_unavailable");
  } else if (!gatewayActive) {
    pushLog("call blocked", normalizedNumber + " device inactive");
    firebaseManager.updateCallJobStatus(callJob, "blocked", false, 0, "device_inactive");
  } else if (isBlockedNumber(normalizedNumber, blockLists.outgoingCallers, blockLists.outgoingCallerCount)) {
    pushLog("call blocked", normalizedNumber + " blocked_outgoing");
    firebaseManager.updateCallJobStatus(callJob, "blocked", false, 0, "blocked_outgoing");
    firebaseManager.incrementDeviceCounter("totalCallsBlockedOutgoing");
  } else {
    bool userPicked = false;
    int durationSeconds = 0;
    bool completed = callManager.placeMissedCall(normalizedNumber, missedCallRingMs, userPicked, durationSeconds);
    firebaseManager.updateCallJobStatus(
        callJob,
        completed ? "called" : "failed",
        userPicked,
        durationSeconds,
        completed ? String() : String("call_failed"));
    if (completed) {
      firebaseManager.incrementDeviceCounter("totalCallsMade");
    }
    pushLog(completed ? "call done" : "call failed",
            normalizedNumber + (completed ? String(" called (picked=") + (userPicked ? "yes" : "no") + ")"
                                          : String(" call_failed")));
  }
  return true;
}

static const uint32_t weekSeconds = 7UL * 86400;
static const uint32_t mondayOffset = 3UL * 86400 + 5UL * 3600;

static uint32_t reportWeek() {
  const uint32_t now = wallClockEpochSeconds();
  if (now < 1600000000UL) return 0;
  const uint32_t week = (now + mondayOffset) / weekSeconds;
  if (!smsPreferences.isKey("reportWeek") && !smsPreferences.putUInt("reportWeek", week)) {
    Logger::warn("SMS", "Cannot initialize weekly report");
    return 0;
  }
  return week;
}

static WeeklySmsCounts weeklyCounts(const String &key) {
  WeeklySmsCounts counts;
  if (smsPreferences.isKey(key.c_str()) &&
      smsPreferences.getBytes(key.c_str(), &counts, sizeof(counts)) != sizeof(counts)) {
    Logger::warn("SMS", "Weekly counts unreadable");
  }
  return counts;
}

static void countSmsOutcome(const String &status) {
  const uint32_t week = reportWeek();
  if (!week) return;
  const String key = "sms" + String(week);
  WeeklySmsCounts counts = weeklyCounts(key);
  if (status == "sent") counts.sent++;
  else if (status == "timeout") counts.timedOut++;
  else if (status == "failed") counts.failed++;
  else if (status == "blocked") counts.blocked++;
  else counts.unconfirmed++;
  if (smsPreferences.putBytes(key.c_str(), &counts, sizeof(counts)) != sizeof(counts)) {
    Logger::warn("SMS", "Weekly counts were not saved");
  }
}

static String reportText(uint32_t week) {
  const WeeklySmsCounts counts = weeklyCounts("sms" + String(week));
  const String start = formatEventTime(week * weekSeconds - mondayOffset);
  return "Week from " + start + "\nSent: " + counts.sent + "\nTimed out: " + counts.timedOut +
         "\nFailed: " + counts.failed + "\nBlocked: " + counts.blocked + "\nUnconfirmed: " + counts.unconfirmed;
}

static void sendWeeklyReport() {
  static unsigned long lastAttempt = 0;
  static unsigned long interval = 60000UL;
  if (!wifiManager.isStationConnected() || millis() - lastAttempt < interval) return;
  lastAttempt = millis();
  const uint32_t week = reportWeek();
  if (!week) return;
  const uint32_t due = smsPreferences.getUInt("reportWeek", week);
  if (due >= week || wallClockEpochSeconds() + mondayOffset < (due + 1) * weekSeconds + 9UL * 3600) return;
  if (!ntfyManager.notify("Weekly text message report", reportText(due))) {
    Logger::warn("SMS", "Weekly notification failed, retrying in one hour");
    interval = 3600000UL;
    return;
  }
  interval = 60000UL;
  if (smsPreferences.putUInt("reportWeek", due + 1)) {
    smsPreferences.remove(("sms" + String(due)).c_str());
    Logger::info("SMS", "Weekly report delivered");
  } else {
    Logger::warn("SMS", "Could not record weekly report delivery");
    interval = 3600000UL;
  }
}

static bool finishTextGateJob(const FirestoreJob &job, const String &status, const String &reason) {
  if (!firebaseManager.updateSmsJobStatus(job, status, reason)) {
    Logger::warn("SMS", ("Status write failed for " + job.id + " status=" + status).c_str());
    return false;
  }
  countSmsOutcome(status);
  return true;
}

static bool expireTextGateJob(const FirestoreJob &job) {
  if (!finishTextGateJob(job, "timeout", "queue_timeout")) return false;
  Serial.println("[SMS] timeout job=" + job.id);
  return true;
}

static bool textGateJobReady(const FirestoreJob &job) {
  const unsigned long now = wallClockEpochSeconds();
  if (!job.expiresAt || now < 1600000000UL) {
    Logger::warn("SMS", "Deferring TextGate job until its age is known");
    return false;
  }
  if (now < job.expiresAt) return true;
  expireTextGateJob(job);
  return false;
}

// Highest-priority path: verification codes. Runs BEFORE calls and the regular
// batch on every poll. OTPs are sent immediately (no 5–30 s anti-ban gap — they
// are rare and time-critical) and BYPASS the package-expired gate: if the SIM
// truly cannot send, the job simply fails, but an expired *tracked* package must
// never silently break phone verification. Rate limits still apply.
static bool processOtpJob() {
  FirestoreJob otpJob;
  int count = 0;
  if (!firebaseManager.fetchPendingOtpJobs(&otpJob, 1, count) || count == 0) {
    return false;
  }

  if (!textGateJobReady(otpJob)) return false;
  String normalizedNumber = normalizePhoneNumber(otpJob.phoneNumber);
  bool active = true;
  String limitReason;
  if (normalizedNumber.length() == 0) {
    pushLog("otp failed", String(otpJob.id) + " invalid number");
    finishTextGateJob(otpJob, "failed", "number_invalid");
  } else if (isBlockedNumber(normalizedNumber, blockLists.outgoingSms, blockLists.outgoingSmsCount)) {
    pushLog("otp blocked", normalizedNumber + " blocked_outgoing");
    finishTextGateJob(otpJob, "blocked", "blocked_outgoing");
  } else if (wasRecentlySent(sendFingerprint(otpJob.id, otpJob.message))) {
    pushLog("otp loop guard", normalizedNumber + " duplicate within 15min — marked failed");
    finishTextGateJob(otpJob, "failed", "duplicate_guard");
  } else if (!rateLimitManager.canSend(limitReason)) {
    pushLog("otp failed", normalizedNumber + " rate limit (" + limitReason + ")");
    finishTextGateJob(otpJob, "failed", limitReason);
  } else {
    if (!firebaseManager.claimSmsJob(otpJob)) {
      Logger::warn("SMS", "TextGate verification claim failed, skipping send");
      return false;
    }
    pushLog("otp processing", String("sending verification code to ") + normalizedNumber);
    otpJob.status = "in_progress";
    const SmsSubmission result = smsManager.submitMessage(normalizedNumber, otpJob.message,
        uint64_t(otpJob.expiresAt) * 1000, SmsSubmission::Expired);
    if (result == SmsSubmission::Expired) return expireTextGateJob(otpJob);
    if (result == SmsSubmission::Sent) {
      recordSent(sendFingerprint(otpJob.id, otpJob.message));
      rateLimitManager.recordSend(wallClockEpochSeconds());
      pushCounterSnapshot();
      if (!finishTextGateJob(otpJob, "sent", String())) {
        pushLog("otp error", String("status write FAILED for ") + otpJob.id + ": " + firebaseManager.lastError());
      }
      firebaseManager.incrementDeviceCounter("totalSmsSent");
      pushLog("otp sent", String("verification code delivered to modem for ") + normalizedNumber);
    } else {
      finishTextGateJob(otpJob, "failed", "send_failed");
      pushLog("otp failed", normalizedNumber + " send_failed");
    }
  }
  return true;
}

static void fetchSmsBatch() {
  clearingExpiredSms = false;
  int count = 0;
  if (!firebaseManager.fetchPendingSmsJobs(smsBatch, kSmsBatchMax, count)) {
    // Usually a transient HTTPClient read timeout (code=-11): the request went
    // out but Firestore's response didn't arrive within the read window. It is
    // self-recovering — the job stays pending and is retried next loop — so log
    // to serial only and do NOT ntfy, to keep the operator channel unspammed.
    Serial.print("[LOG] sms error: pending-jobs query failed: ");
    Serial.println(firebaseManager.lastError());
    return;
  }
  // OTP jobs are handled by the priority path (processOtpJob) — drop them here
  // so they are never queued behind the 5–30 s anti-ban pacing.
  int kept = 0;
  for (int i = 0; i < count; ++i) {
    if (smsBatch[i].kind != "otp") {
      const unsigned long now = wallClockEpochSeconds();
      if (smsBatch[i].expiresAt && now >= smsBatch[i].expiresAt) {
        if (expireTextGateJob(smsBatch[i]) && count == kSmsBatchMax) clearingExpiredSms = true;
        continue;
      }
      if (kept != i) {
        smsBatch[kept] = smsBatch[i];
      }
      kept++;
    }
  }
  count = kept;
  if (count == 0) {
    static unsigned long lastIdlePollLogMs = 0;
    if (millis() - lastIdlePollLogMs >= 30000UL) {
      lastIdlePollLogMs = millis();
      logJob("poll idle: no pending sms jobs");
    }
    return;
  }
  String reason;
  if (!rateLimitManager.canSend(reason)) {
    if (!rateLimitAlerted) ntfyManager.notify("sms limit reached", "Sending paused until the limit resets.");
    rateLimitAlerted = true;
    return;
  }
  rateLimitAlerted = false;
  smsBatchCount = count;
  smsBatchIndex = 0;
  smsBatchStartedMs = millis();
  nextSmsSendAtMs = millis();  // first send fires immediately; gap applies after
  pushLog("sms pending", String("received ") + String(count) + " pending SMS job(s); processing one by one");
}

// Drive the active SMS batch: process at most ONE job per call, and only once the
// random anti-ban gap since the previous send has elapsed. Non-blocking, so the
// modem/dashboard/heartbeat keep running between sends. A batch that cannot finish
// within smsBatchRescueMs (e.g. a wedged send) is abandoned with an ntfy alert so
// the device never gets stuck on the first 5 messages.
static void driveSmsBatch() {
  if (smsBatchCount == 0) {
    return;
  }

  if (millis() - smsBatchStartedMs > smsBatchRescueMs) {
    int remaining = smsBatchCount - smsBatchIndex;
    pushLog("sms rescue job",
            String("Rescue took over: SMS batch stuck ~5 min (last error: ") +
                firebaseManager.lastError() + "). Abandoning " + String(remaining) +
                " unprocessed job(s); they stay pending for re-fetch.");
    smsBatchCount = 0;
    smsBatchIndex = 0;
    return;
  }

  if (smsBatchIndex >= smsBatchCount) {
    logJob("sms batch complete");
    smsBatchCount = 0;
    smsBatchIndex = 0;
    return;
  }

  if (millis() < nextSmsSendAtMs) {
    return;  // waiting on the anti-ban gap
  }

  FirestoreJob &job = smsBatch[smsBatchIndex];
  if (!textGateJobReady(job)) {
    smsBatchIndex++;
    return;
  }
  String normalizedNumber = normalizePhoneNumber(job.phoneNumber);
  String progress = String(smsBatchIndex + 1) + "/" + String(smsBatchCount);
  bool didSend = false;
  if (normalizedNumber.length() == 0) {
    pushLog("sms failed", String("[") + progress + "] " + job.id + " invalid number");
    finishTextGateJob(job, "failed", "number_invalid");
  } else if (!gatewayStatusKnown) {
    pushLog("sms failed", String("[") + progress + "] " + normalizedNumber + " device status unavailable");
    finishTextGateJob(job, "failed", "device_status_unavailable");
  } else if (!gatewayActive) {
    pushLog("sms blocked", String("[") + progress + "] " + normalizedNumber + " device inactive");
    finishTextGateJob(job, "blocked", "device_inactive");
  } else if (isBlockedNumber(normalizedNumber, blockLists.outgoingSms, blockLists.outgoingSmsCount)) {
    pushLog("sms blocked", String("[") + progress + "] " + normalizedNumber + " blocked_outgoing");
    finishTextGateJob(job, "blocked", "blocked_outgoing");
    firebaseManager.incrementDeviceCounter("totalSmsBlockedOutgoing");
  } else if (!packageManager.isSmsAllowed(currentEpochSeconds())) {
    pushLog("sms failed", String("[") + progress + "] " + normalizedNumber + " package expired");
    finishTextGateJob(job, "failed", "package_expired");
  } else if (wasRecentlySent(sendFingerprint(job.id, job.message))) {
    // We already sent this exact job recently, yet it is pending again — its
    // status update must have failed to land (e.g. mis-routed doc id). Fail it
    // instead of re-sending so a broken write path can never loop the same SMS.
    pushLog("sms loop guard", String("[") + progress + "] " + normalizedNumber +
                                  " already sent <15min ago but still pending — marked failed (duplicate_guard)");
    finishTextGateJob(job, "failed", "duplicate_guard");
  } else {
    String reason;
    if (!rateLimitManager.canSend(reason)) {
      // Limit reached mid-batch: alert once, stop, leave the rest PENDING (not
      // claimed) so they are retried automatically once the window resets.
      if (!rateLimitAlerted) {
        rateLimitAlerted = true;
        ntfyManager.notify("sms limit reached",
                           String("SMS rate limit hit (") + reason + "). " +
                               String(smsBatchCount - smsBatchIndex) + " job(s) left pending.");
      }
      pushLog("sms limit reached", String("rate limit (") + reason + "); " +
                                       String(smsBatchCount - smsBatchIndex) + " job(s) left pending");
      smsBatchCount = 0;
      smsBatchIndex = 0;
      return;
    }
    if (!firebaseManager.claimSmsJob(job)) {
      Logger::warn("SMS", ("TextGate claim failed for " + job.id + ", skipping send").c_str());
      smsBatchIndex++;
      return;
    }
    pushLog("sms processing", String("[") + progress + "] sending to " + normalizedNumber);
    job.status = "in_progress";
    const SmsSubmission result = smsManager.submitMessage(normalizedNumber, job.message,
        uint64_t(job.expiresAt) * 1000, SmsSubmission::Expired);
    if (result == SmsSubmission::Expired) {
      expireTextGateJob(job);
    } else if (result == SmsSubmission::Sent) {
      didSend = true;
      recordSent(sendFingerprint(job.id, job.message));
      rateLimitManager.recordSend(wallClockEpochSeconds());
      pushCounterSnapshot();
      if (!finishTextGateJob(job, "sent", String())) {
        pushLog("sms error", String("status write FAILED for ") + job.id + ": " + firebaseManager.lastError());
      }
      firebaseManager.incrementDeviceCounter("totalSmsSent");
      pushLog("sms sent", String("[") + progress + "] sent to " + normalizedNumber);
    } else {
      finishTextGateJob(job, "failed", "send_failed");
      pushLog("sms failed", String("[") + progress + "] " + normalizedNumber + " send_failed");
    }
  }

  smsBatchIndex++;
  // Only pace with the random gap after an actual GSM send; terminal outcomes
  // (invalid/blocked/expired) advance promptly.
  nextSmsSendAtMs = didSend ? millis() + randomSendDelayMs() : millis() + 500UL;
}

// Adopt the stored counters. Until this succeeds the device keeps counting
// locally and refuses to write anything back, so a boot with Firebase still down
// can no longer reset the cloud totals to the sends made since that boot.
static void syncCountersFromCloud() {
  if (rateLimitManager.isRestored()) {
    return;
  }
  lastCounterRestoreTry = millis();
  unsigned long epochSeconds = wallClockEpochSeconds();
  if (epochSeconds == 0) {
    Logger::warn("RATE_LIMIT", "Counter restore deferred: NTP time not available yet");
    return;
  }

  int daily = 0;
  int weekly = 0;
  int monthly = 0;
  String storedDayKey;
  String storedWeekKey;
  String storedMonthKey;
  if (!firebaseManager.fetchCounterSnapshot(daily, weekly, monthly, storedDayKey, storedWeekKey, storedMonthKey)) {
    Logger::warn("RATE_LIMIT", firebaseManager.lastError().c_str());
    return;
  }

  rateLimitManager.loadSnapshot(daily, weekly, monthly, storedDayKey, storedWeekKey, storedMonthKey,
                                epochSeconds);
  Serial.print("[RATE_LIMIT] counters restored today=");
  Serial.print(rateLimitManager.dailyCount());
  Serial.print(" week=");
  Serial.print(rateLimitManager.weeklyCount());
  Serial.print(" month=");
  Serial.print(rateLimitManager.monthlyCount());
  Serial.print(" window=");
  Serial.println(rateLimitManager.monthKey());
  // Seed the node (and its window keys) right away so a fresh or legacy counters
  // node is healed without waiting for the next send.
  pushCounterSnapshot();
}

static void printDhtStatus(const char *source) {
  float temperature = dhtManager.readTemperature();
  float humidity = dhtManager.readHumidity();
  Serial.print("[DHT] ");
  Serial.print(source);
  Serial.print(" temp=");
  if (temperature <= -999.0f) {
    Serial.print("NA");
  } else {
    Serial.print(temperature, 1);
  }
  Serial.print(" hum=");
  if (humidity < 0.0f) {
    Serial.println("NA");
  } else {
    Serial.println(humidity, 1);
  }
}

static void printCommandHelp() {
  Serial.println("[CMD] available commands:");
  Serial.println(" - dht    : print temperature and humidity");
  Serial.println(" - status : print Wi-Fi, IP, Firebase and SMS status with the dashboard URL");
  Serial.println(" - sync   : sync runtime settings from Firebase now");
  Serial.println(" - ntfy test | test ntfy : send ntfy test notification");
  Serial.println(" - show sms : list all SMS messages with SIM indexes");
  Serial.println(" - drain sms : process the oldest backlogged SIM message now (notify + archive + delete)");
  Serial.println(" - delete sms <index> : delete one SMS by SIM index");
  Serial.println(" - delete all sms : delete every SMS from SIM memory");
  Serial.println(" - wifi list : list saved WiFi networks");
  Serial.println(" - wifi add: \"My Home WiFi\" \"my secret password\" : save a network for the next boot or reconnect");
  Serial.println(" - url : print the current dashboard URL");
  Serial.println(" - SMS HELP : Wi-Fi instructions for authorized numbers");
  Serial.println(" - SMS WIFI REBOOT: Network Name|Password : save and restart");
  Serial.println(" - protocol pin : get a single-use code for the SMS route on /help");
  Serial.println(" - wifi delete <ssid> : remove a saved WiFi network");
  Serial.println(" - wifi clear : remove all saved WiFi networks");
  Serial.println(" - package status : show SIM package validity/expiry");
  Serial.println(" - package set <days> : manually set package validity from today");
  Serial.println(" - package clear : clear package state (sending allowed again)");
  Serial.println(" - help   : show this command list");
}

static void printRuntimeSettingChange(const char *name, const String &oldValue, const String &newValue) {
  Serial.println();
  Serial.println("============================");
  Serial.print("old value of variable (");
  Serial.print(name);
  Serial.print("): ");
  Serial.print(oldValue);
  Serial.print("    |   new value is: ");
  Serial.println(newValue);
  Serial.println("============================");
  Serial.println();
}

// Pull the four block-list arrays AND the gateway active switch from
// sim_module/device into RAM. Called on a short timer and on every settings sync
// so blocking a number (or switching the gateway off) in Firestore takes effect
// on the device within ~1 minute, and instantly via Sync. One read serves both:
// job processing used to re-read this same document once per job.
static void refreshBlockLists() {
  if (!firebaseManager.isReady()) {
    return;
  }
  size_t oldIn = blockLists.incomingCallerCount + blockLists.incomingSmsCount;
  size_t oldOut = blockLists.outgoingCallerCount + blockLists.outgoingSmsCount;
  bool active = true;
  if (firebaseManager.fetchBlockLists(blockLists, active)) {
    size_t newIn = blockLists.incomingCallerCount + blockLists.incomingSmsCount;
    size_t newOut = blockLists.outgoingCallerCount + blockLists.outgoingSmsCount;
    if (oldIn != newIn || oldOut != newOut) {
      Serial.print("[BLOCK] lists updated incomingCallers=");
      Serial.print(blockLists.incomingCallerCount);
      Serial.print(" incomingSms=");
      Serial.print(blockLists.incomingSmsCount);
      Serial.print(" outgoingCallers=");
      Serial.print(blockLists.outgoingCallerCount);
      Serial.print(" outgoingSms=");
      Serial.println(blockLists.outgoingSmsCount);
    }
    if (!gatewayStatusKnown || active != gatewayActive) {
      Serial.print("[BLOCK] gateway active=");
      Serial.println(active ? "yes" : "no");
    }
    gatewayActive = active;
    gatewayStatusKnown = true;
  } else {
    Logger::warn("FIRESTORE", firebaseManager.lastError().c_str());
  }
  lastBlockListSync = millis();
}


static void selectSmsProtocol(bool firebase) {
  if (webDashboard.firebaseSms.exchange(firebase) == firebase) return;
  if (firebase) oracleSms.disconnect();
  if (!smsPreferences.putBool("firebase", firebase)) Logger::warn("SMS", "Route cache failed");
  Logger::info("SMS", firebase ? "TextGate SMS selected" : "Oracle SMS selected");
}

static bool syncRuntimeSettingsFromCloud(const char *source) {
  if (!firebaseManager.isReady()) {
    Logger::warn("FIREBASE", "Runtime settings sync skipped: firebase not ready");
    return false;
  }

  const uint32_t defaultIntervalOfDhtSeconds = 60;
  const bool defaultShowFirebasePushLogs = true;
  const bool defaultShowThingSpeakPushLogs = true;

  FirebaseRuntimeSettings settings;
  if (!firebaseManager.fetchRuntimeSettings(settings, defaultIntervalOfDhtSeconds, defaultShowFirebasePushLogs, defaultShowThingSpeakPushLogs, String(runtimeConfig.ntfyUrl))) {
    Logger::warn("FIREBASE", firebaseManager.lastError().c_str());
    return false;
  }

  selectSmsProtocol(settings.firebaseSms || !strlen(ORACLE_SMS_BROKER_URI));
  unsigned long oldIntervalSeconds = telemetryIntervalMs / 1000UL;
  bool oldPushDhtToFirebase = pushDhtToFirebase;
  bool oldShowFirebasePushLogs = showFirebasePushLogs;
  bool oldShowThingSpeakPushLogs = showThingSpeakPushLogs;
  bool oldJobLogs = jobLogs;
  int oldDailyLimit = runtimeConfig.dailySmsLimit;
  int oldWeeklyLimit = runtimeConfig.weeklySmsLimit;
  int oldMonthlyLimit = runtimeConfig.monthlySmsLimit;
  String oldNtfyUrl = runtimeConfig.ntfyUrl;
  String oldNtfyLogUrl = runtimeConfig.ntfyLogUrl;

  telemetryIntervalMs = (unsigned long)settings.intervalOfDhtSeconds * 1000UL;
  // Enforce the 1-minute floor so we never push telemetry every few seconds.
  if (telemetryIntervalMs < kMinTelemetryIntervalMs) {
    telemetryIntervalMs = kMinTelemetryIntervalMs;
  }
  thingSpeakIntervalMs = telemetryIntervalMs;
  pushDhtToFirebase = settings.pushDhtToFirebase;
  showFirebasePushLogs = settings.showFirebasePushLogs;
  showThingSpeakPushLogs = settings.showThingSpeakPushLogs;
  jobLogs = settings.jobLogs;
  runtimeConfig.dailySmsLimit = settings.dailySmsLimit;
  runtimeConfig.weeklySmsLimit = settings.weeklySmsLimit;
  runtimeConfig.monthlySmsLimit = settings.monthlySmsLimit;
  strlcpy(runtimeConfig.ntfyUrl, settings.ntfyUrl.c_str(), sizeof(runtimeConfig.ntfyUrl));
  ntfyManager.setUrl(settings.ntfyUrl);
  strlcpy(runtimeConfig.ntfyLogUrl, settings.ntfyLogUrl.c_str(), sizeof(runtimeConfig.ntfyLogUrl));
  logNtfy.setUrl(settings.ntfyLogUrl);
  rateLimitManager.setLimits(runtimeConfig.dailySmsLimit, runtimeConfig.weeklySmsLimit, runtimeConfig.monthlySmsLimit);

  if (settings.createdIntervalOfDht) {
    Serial.println("[SYNC] created or healed Firebase variable: intervalOfDhtSeconds");
  }
  if (settings.createdPushDhtToFirebase) {
    Serial.println("[SYNC] created or healed Firebase variable: pushDhtToFirebase (default false)");
  }
  if (settings.createdShowFirebasePushLogs) {
    Serial.println("[SYNC] created or healed Firebase variable: showFirebasePushLogs");
  }
  if (settings.createdShowThingSpeakPushLogs) {
    Serial.println("[SYNC] created or healed Firebase variable: showThingSpeakPushLogs");
  }
  if (settings.createdJobLogs) {
    Serial.println("[SYNC] created or healed Firebase variable: jobLogs");
  }
  if (settings.createdDailySmsLimit) {
    Serial.println("[SYNC] created or healed Firebase variable: dailySmsLimit");
  }
  if (settings.createdWeeklySmsLimit) {
    Serial.println("[SYNC] created or healed Firebase variable: weeklySmsLimit");
  }
  if (settings.createdMonthlySmsLimit) {
    Serial.println("[SYNC] created or healed Firebase variable: monthlySmsLimit");
  }
  if (settings.createdNtfyUrl) {
    Serial.println("[SYNC] created or healed Firebase variable: ntfyUrl");
  }
  if (settings.createdNtfyLogUrl) {
    Serial.println("[SYNC] created or healed Firebase variable: ntfyLogUrl");
  }

  if (oldIntervalSeconds != settings.intervalOfDhtSeconds) {
    printRuntimeSettingChange("intervalOfDhtSeconds", String(oldIntervalSeconds), String(settings.intervalOfDhtSeconds));
  }
  if (oldPushDhtToFirebase != pushDhtToFirebase) {
    printRuntimeSettingChange("pushDhtToFirebase", oldPushDhtToFirebase ? "true" : "false", pushDhtToFirebase ? "true" : "false");
  }
  if (oldShowFirebasePushLogs != showFirebasePushLogs) {
    printRuntimeSettingChange("showFirebasePushLogs", oldShowFirebasePushLogs ? "true" : "false", showFirebasePushLogs ? "true" : "false");
  }
  if (oldShowThingSpeakPushLogs != showThingSpeakPushLogs) {
    printRuntimeSettingChange("showThingSpeakPushLogs", oldShowThingSpeakPushLogs ? "true" : "false", showThingSpeakPushLogs ? "true" : "false");
  }
  if (oldJobLogs != jobLogs) {
    printRuntimeSettingChange("jobLogs", oldJobLogs ? "true" : "false", jobLogs ? "true" : "false");
  }
  if (oldDailyLimit != runtimeConfig.dailySmsLimit) {
    printRuntimeSettingChange("dailySmsLimit", String(oldDailyLimit), String(runtimeConfig.dailySmsLimit));
  }
  if (oldWeeklyLimit != runtimeConfig.weeklySmsLimit) {
    printRuntimeSettingChange("weeklySmsLimit", String(oldWeeklyLimit), String(runtimeConfig.weeklySmsLimit));
  }
  if (oldMonthlyLimit != runtimeConfig.monthlySmsLimit) {
    printRuntimeSettingChange("monthlySmsLimit", String(oldMonthlyLimit), String(runtimeConfig.monthlySmsLimit));
  }
  if (oldNtfyUrl != String(runtimeConfig.ntfyUrl)) {
    printRuntimeSettingChange("ntfyUrl", oldNtfyUrl, String(runtimeConfig.ntfyUrl));
  }
  if (oldNtfyLogUrl != String(runtimeConfig.ntfyLogUrl)) {
    printRuntimeSettingChange("ntfyLogUrl", oldNtfyLogUrl, String(runtimeConfig.ntfyLogUrl));
  }

  refreshBlockLists();

  // Re-read the package node too, so manual RTDB edits (e.g. setting
  // expiryEpoch by hand) apply within one sync cycle instead of on reboot.
  // No-op before packageManager.begin() has run (null firebase pointer inside).
  packageManager.refreshFromCloud(currentEpochSeconds());

  // Apply dashboard-managed WiFi pairs. Treat the cloud values as the desired
  // state; persist to LittleFS only when something actually changed and at least
  // one SSID is set, so the empty default never wipes locally stored networks.
  bool anyWifiProvided = settings.wifiSsid1.length() > 0 || settings.wifiSsid2.length() > 0;
  bool wifiChanged =
      settings.wifiSsid1 != String(runtimeConfig.userWifiSsid1) ||
      settings.wifiPass1 != String(runtimeConfig.userWifiPass1) ||
      settings.wifiSsid2 != String(runtimeConfig.userWifiSsid2) ||
      settings.wifiPass2 != String(runtimeConfig.userWifiPass2);
  if (anyWifiProvided && wifiChanged) {
    if (configManager.updateUserWifi(settings.wifiSsid1, settings.wifiPass1, settings.wifiSsid2, settings.wifiPass2)) {
      strlcpy(runtimeConfig.userWifiSsid1, settings.wifiSsid1.c_str(), sizeof(runtimeConfig.userWifiSsid1));
      strlcpy(runtimeConfig.userWifiPass1, settings.wifiPass1.c_str(), sizeof(runtimeConfig.userWifiPass1));
      strlcpy(runtimeConfig.userWifiSsid2, settings.wifiSsid2.c_str(), sizeof(runtimeConfig.userWifiSsid2));
      strlcpy(runtimeConfig.userWifiPass2, settings.wifiPass2.c_str(), sizeof(runtimeConfig.userWifiPass2));
      Serial.println("[SYNC] WiFi credentials updated from cloud; reboot to connect with the new network");
    } else {
      Serial.println("[SYNC] WiFi credentials update failed to save to LittleFS");
    }
  }

  Serial.print("[SYNC] source=");
  Serial.print(source);
  Serial.print(" intervalOfDhtSeconds=");
  Serial.print(settings.intervalOfDhtSeconds);
  Serial.print(" showFirebasePushLogs=");
  Serial.print(showFirebasePushLogs ? "true" : "false");
  Serial.print(" showThingSpeakPushLogs=");
  Serial.print(showThingSpeakPushLogs ? "true" : "false");
  Serial.print(" jobLogs=");
  Serial.println(jobLogs ? "true" : "false");

  // Report the currently connected SSID to RTDB so it's visible in the dashboard.
  if (wifiManager.isStationConnected()) {
    String ssid = wifiManager.getConnectedSsid();
    if (ssid.length() > 0) {
      if (!firebaseManager.pushConnectedSsid(ssid)) {
        Serial.print("[SYNC] connectedSsid push failed: ");
        Serial.println(firebaseManager.lastError());
      } else {
        Serial.print("[SYNC] connectedSsid=");
        Serial.println(ssid);
      }
    }
  }

  lastRuntimeSettingsSync = millis();
  return true;
}

static void handleSerialCommand(String command) {
  while (command.endsWith("\r")) command.remove(command.length() - 1);
  while (command.startsWith(" ")) command.remove(0, 1);
  const String original = command;
  command.trim();
  command.toLowerCase();
  if (command == "dht") {
    printDhtStatus("serial");
    return;
  }
  if (command == "protocol pin") {
    Serial.printf("[PROTOCOL] %u\n", webDashboard.issueProtocolPin());
    return;
  }
  if (command == "url") {
    Serial.println(String("URL: ") + dashboardAddress());
    return;
  }
  if (command == "report") {
    const uint32_t week = reportWeek();
    Serial.println(week ? reportText(week) : String("Waiting for network time"));
    return;
  }
  if (command == "status") {
    Serial.print("[STATUS] wifi=");
    Serial.print(wifiManager.modeName());
    Serial.print(" ip=");
    Serial.print(wifiManager.localIp().toString());
    Serial.print(" firebase=");
    Serial.print(firebaseManager.isReady() ? "ready" : "not_ready");
    Serial.print(" sms=");
    Serial.print(legacySmsEnabled() ? "firebase" : (oracleSms.online() ? "oracle_online" : "oracle_waiting"));
    Serial.print(" firebaseSyncDelaySeconds=");
    Serial.print(legacySmsEnabled() ? runtimeConfig.pollingIntervalSeconds : firebaseSyncDelaySeconds);
    Serial.println(" firmware=" TTGO_FIRMWARE_VERSION);
    Serial.println(String("URL: ") + dashboardAddress());
    return;
  }
  if (command == "help" || command == "?") {
    printCommandHelp();
    return;
  }
  if (command == "sync") {
    if (syncRuntimeSettingsFromCloud("manual")) {
      Serial.println("[SYNC] manual sync complete");
    } else {
      Serial.println("[SYNC] manual sync failed");
    }
    return;
  }
  if (command == "ntfy test" || command == "test ntfy") {
    if (ntfyManager.test()) {
      Serial.println("[NTFY] test notification sent");
    } else {
      Serial.print("[NTFY] test failed: ");
      Serial.println(ntfyManager.lastError());
    }
    return;
  }
  if (command == "show sms") {
    Serial.println("[SMS] listing SIM messages");
    Serial.println(smsManager.listMessages());
    return;
  }
  if (command == "drain sms") {
    Serial.println("[SMS] draining SIM inbox now");
    drainSimInbox();
    return;
  }
  if (command == "delete all sms" || command == "delete sms all") {
    if (smsManager.deleteAllMessages()) {
      Serial.println("[SMS] all SIM messages deleted");
    } else {
      Serial.println("[SMS] delete all failed");
    }
    return;
  }
  if (command.startsWith("delete sms ")) {
    String indexText = command.substring(String("delete sms ").length());
    indexText.trim();
    int index = indexText.toInt();
    if (index <= 0) {
      Serial.println("[SMS] invalid delete index");
      return;
    }
    if (smsManager.deleteMessage(index)) {
      Serial.print("[SMS] deleted index=");
      Serial.println(index);
    } else {
      Serial.print("[SMS] delete failed index=");
      Serial.println(index);
    }
    return;
  }
  if (command.startsWith("wifi ")) {
    String sub = command.substring(5);
    sub.trim();
    if (sub == "list") {
      int count = configManager.getWifiNetworkCount();
      Serial.print("[WIFI] saved networks: ");
      Serial.println(count);
      for (int i = 0; i < count; i++) {
        WifiNetwork net = configManager.getWifiNetwork(i);
        Serial.print("  [");
        Serial.print(i);
        Serial.print("] ssid=");
        Serial.println(net.ssid);
      }
      return;
    }
    if (sub == "clear") {
      Serial.println(configManager.clearWifiNetworks() ? "[WIFI] all saved networks cleared"
                                                      : "[WIFI] could not clear saved networks");
      return;
    }
    if (sub.startsWith("delete ")) {
      // command was lowercased; match case-insensitively and remove by original SSID.
      String targetLower = sub.substring(7);
      targetLower.trim();
      bool removed = false;
      int count = configManager.getWifiNetworkCount();
      for (int i = 0; i < count; i++) {
        WifiNetwork net = configManager.getWifiNetwork(i);
        String netLower = String(net.ssid);
        netLower.toLowerCase();
        if (netLower == targetLower) {
          removed = configManager.removeWifiNetwork(String(net.ssid));
          break;
        }
      }
      if (removed) {
        Serial.println("[WIFI] network removed");
      } else {
        Serial.println("[WIFI] network not found");
      }
      return;
    }
    if (sub.startsWith("add ") || sub.startsWith("add:")) {
      String ssid, pass;
      bool reboot = false;
      if (sub.startsWith("add:") || original.indexOf('|') >= 0 || original[9] == '"') {
        if (!parseWifiConfigSms(original, ssid, pass, reboot)) {
          Serial.println("[WIFI] usage: wifi add: \"My Home WiFi\" \"my secret password\"");
          return;
        }
      } else {
        String rest = original.substring(9);
        int space = rest.indexOf(' ');
        if (space <= 0) {
          Serial.println("[WIFI] usage: wifi add: \"My Home WiFi\" \"my secret password\"");
          return;
        }
        ssid = rest.substring(0, space);
        pass = rest.substring(space + 1);
      }
      bool saved = configManager.addWifiNetwork(ssid, pass);
      Serial.println(saved ? "[WIFI] network saved for the next boot or reconnect"
                           : "[WIFI] save failed. Check credentials and the 8-network limit");
      return;
    }
    Serial.println("[WIFI] commands: wifi list, wifi add Name|Password, wifi delete <ssid>, wifi clear");
    return;
  }
  if (command.startsWith("package")) {
    String sub = command.substring(7);
    sub.trim();
    if (sub == "status" || sub.length() == 0) {
      Serial.print("[PACKAGE] ");
      Serial.println(packageManager.statusLine(currentEpochSeconds()));
      return;
    }
    if (sub == "clear") {
      packageManager.clear();
      Serial.println("[PACKAGE] cleared; sending allowed (unknown state)");
      return;
    }
    if (sub.startsWith("set ")) {
      int days = sub.substring(4).toInt();
      if (packageManager.setManual(days, currentEpochSeconds())) {
        Serial.print("[PACKAGE] manual set ");
        Serial.println(packageManager.statusLine(currentEpochSeconds()));
      } else {
        Serial.println("[PACKAGE] usage: package set <days> (days must be > 0)");
      }
      return;
    }
    Serial.println("[PACKAGE] commands: package status | package set <days> | package clear");
    return;
  }
  printCommandHelp();
}

void setup() {
  Serial.begin(115200);
  delay(500);

  Logger::info("BOOT", "Starting v8 runtime");
  startupBootTime = String(millis()) + String("ms");

  smsPreferences.begin("sms-route", false);
  webDashboard.firebaseSms.store(!strlen(ORACLE_SMS_BROKER_URI) || smsPreferences.getBool("firebase", false));
  configManager.begin();
  runtimeConfig = configManager.get();
  // Poll the job queue no faster than every 10 s (was 3 s). Batches of 5 SMS are
  // then paced out with a random 5–30 s gap between sends for SIM-ban safety.
  if (runtimeConfig.pollingIntervalSeconds < 10) {
    runtimeConfig.pollingIntervalSeconds = 10;
  }
  randomSeed(esp_random());
  ntfyManager.begin(runtimeConfig.ntfyUrl);
  logNtfy.begin(runtimeConfig.ntfyLogUrl);

  initializeModemHardware();
  Logger::info("MODEM", "Hardware initialized");

  wifiManager.begin(configManager);
  Logger::info("WIFI", wifiManager.modeName().c_str());
  if (wifiManager.isStationConnected()) {
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  }

  rateLimitManager.begin(runtimeConfig);
  if (thingSpeakManager.begin(runtimeConfig)) {
    Logger::info("THINGSPEAK", "ThingSpeak manager ready");
  } else {
    Logger::warn("THINGSPEAK", thingSpeakManager.lastError().c_str());
  }

  firebaseManager.begin(runtimeConfig);
  if (firebaseManager.isReady()) {
    Logger::info("FIREBASE", "Firebase manager ready");
    if (firebaseManager.bootstrapGateway(
            runtimeConfig.deviceName,
            runtimeConfig.pollingIntervalSeconds,
            missedCallMode)) {
      Logger::info("FIRESTORE", "Gateway collections bootstrapped");
    } else {
      Logger::warn("FIRESTORE", firebaseManager.lastError().c_str());
    }
    syncCountersFromCloud();
    syncRuntimeSettingsFromCloud("startup");
  } else {
    Logger::warn("FIREBASE", firebaseManager.lastError().c_str());
  }

  packageManager.begin(&firebaseManager, &ntfyManager);

  oracleModemReady = smsManager.begin();
  if (!oracleModemReady) Logger::warn("SMS", "SMS manager init failed");
  oracleSms.begin(ORACLE_SMS_BROKER_URI, ORACLE_SMS_MODULE, ORACLE_SMS_PASSWORD, ORACLE_SMS_CA,
                  ORACLE_SMS_SIMULATION);
  Logger::info("BOOT", "Firmware " TTGO_FIRMWARE_VERSION);
  callManager.begin();
  displayManager.begin();
  dhtManager.begin();
  webDashboard.begin(runtimeConfig, wifiManager, firebaseManager, ntfyManager, configManager);

  startupIp = wifiManager.localIp().toString();
  Logger::info("BOOT", startupIp.c_str());
  Logger::info("API", webDashboard.docsUrl().c_str());
  pendingPollStartMs = millis();

  pushLog("device boot", String("v8 online — wifi=") + wifiManager.modeName() +
                             " ip=" + startupIp +
                             " firebase=" + (firebaseManager.isReady() ? "ready" : "down"));

  if (firebaseManager.isReady()) {
    pushStatusIfChanged();
    firebaseManager.pushDeviceHeartbeat(
        queryBatteryPercent(),
        querySignalStrength(),
        queryNetworkOperator(),
        currentEpochSeconds());
  }
}

// Make sure Firebase AND ThingSpeak are initialized whenever WiFi is connected.
// Covers the "router up at boot but uplink/DNS not ready yet" case where begin()
// failed for lack of internet: without this the device stays online forever with
// no Firebase and (because ThingSpeak pushes are gated behind firebase-ready) no
// telemetry, even though ntfy still works. Rate-limited to firebaseRetryIntervalMs
// so we never hammer auth. Called from loop() and again right before each
// telemetry push so the cloud is guaranteed live at push time.
static void ensureCloudServices() {
  if (!wifiManager.isStationConnected()) {
    return;
  }
  if (firebaseManager.isReady() && thingSpeakManager.isReady()) {
    return;
  }
  if (millis() - lastFirebaseRetry < firebaseRetryIntervalMs) {
    return;
  }
  lastFirebaseRetry = millis();
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");

  if (!firebaseManager.isReady()) {
    Serial.println("[FIREBASE] ensure: init retry (wifi up, not ready)");
    firebaseManager.begin(runtimeConfig);
    if (firebaseManager.isReady()) {
      Logger::info("FIREBASE", "Init succeeded; gateway + telemetry now live");
      firebaseManager.bootstrapGateway(runtimeConfig.deviceName, runtimeConfig.pollingIntervalSeconds, missedCallMode);
      syncCountersFromCloud();
      syncRuntimeSettingsFromCloud("ensure_cloud");
      // Firebase is new to this status node again — force one write.
      lastStatusFingerprint = String();
      pushStatusIfChanged();
      pendingPollStartMs = millis();
    } else {
      Serial.print("[FIREBASE] ensure: still failing: ");
      Serial.println(firebaseManager.lastError());
    }
  }

  if (!thingSpeakManager.isReady()) {
    if (thingSpeakManager.begin(runtimeConfig)) {
      Logger::info("THINGSPEAK", "Init succeeded");
    } else {
      Serial.print("[THINGSPEAK] ensure: still failing: ");
      Serial.println(thingSpeakManager.lastError());
    }
  }
}

static SmsSubmission sendOracleSms(const OracleSmsJob &job) {
  if ((gatewayStatusKnown && !gatewayActive) ||
      isBlockedNumber(job.to, blockLists.outgoingSms, blockLists.outgoingSmsCount) ||
      (!job.otp && !packageManager.isSmsAllowed(currentEpochSeconds()))) {
    pushLog("sms blocked", String(job.id) + " device or package policy");
    return SmsSubmission::Failed;
  }
  String reason;
  if (rateLimitManager.isRestored() && !rateLimitManager.canSend(reason)) {
    pushLog("sms blocked", String(job.id) + " SIM allowance");
    return SmsSubmission::Failed;
  }
  pushLog("sms processing", String("Oracle job ") + job.id);
  SmsSubmission result = smsManager.submitMessage(job.to, job.message, min(job.expiresAt, job.leaseUntil));
  if (result == SmsSubmission::Sent && rateLimitManager.isRestored()) rateLimitManager.recordSend(wallClockEpochSeconds());
  return result;
}

static void reportOracleSms(const OracleSmsJob &job, SmsSubmission result) {
  const char *title = result == SmsSubmission::Sent ? "sms sent" :
                      result == SmsSubmission::Failed ? "sms failed" :
                      result == SmsSubmission::Expired ? "sms expired" : "sms unconfirmed";
  countSmsOutcome(result == SmsSubmission::Sent ? "sent" :
                  result == SmsSubmission::Failed ? "failed" :
                  result == SmsSubmission::Expired ? "timeout" : "unknown");
  pushLog(title, String("Oracle job ") + job.id);
}

void loop() {
  // ── WiFi self-healing ─────────────────────────────────────────────────────
  // If we booted before the router was up (power outage, cold start) we end up
  // in AP/OFFLINE mode. Retry STA every wifiReconnectIntervalMs so the device
  // reconnects automatically once the router is ready — no manual reboot needed.
  if (!wifiManager.isStationConnected() &&
      millis() - lastWifiReconnect >= wifiReconnectIntervalMs) {
    lastWifiReconnect = millis();
    if (wifiManager.tryReconnect(configManager)) {
      // Reconnected — force an immediate cloud (re)init on the next line.
      lastFirebaseRetry = 0;
      pendingPollStartMs = millis();
    }
  }
  if (oracleSms.configured() && !oracleModemReady && !awaitingSmsBody && millis() - lastModemRetry >= 30000UL) {
    lastModemRetry = millis();
    oracleModemReady = smsManager.begin();
    if (!oracleModemReady) Logger::warn("ORACLE", "Modem initialization retry failed");
  }
  if (!awaitingSmsBody && !legacySmsEnabled() && !smsBatchCount) {
    oracleSms.loop(wifiManager.isStationConnected(), oracleModemReady, packageManager.expiryEpoch(), sendOracleSms, reportOracleSms);
  }

  // Ensure Firebase + ThingSpeak are up whenever WiFi is connected (handles the
  // "router up but internet not ready at boot" cold start). Rate-limited inside.
  ensureCloudServices();

  const int route = webDashboard.protocolRequest.exchange(0);
  if (route) {
    if ((route == 2 || oracleSms.configured()) && firebaseManager.saveSmsProtocol(route == 2)) {
      selectSmsProtocol(route == 2);
      webDashboard.protocolResult.store(2);
    } else {
      Logger::warn("SMS", "Route change failed");
      webDashboard.protocolResult.store(-1);
    }
  }
  firebaseManager.pollCommands();
  if (!awaitingSmsBody && !smsBatchCount) sendWeeklyReport();

  if (firebaseManager.isReady() && millis() - lastRuntimeSettingsSync >= runtimeSettingsSyncIntervalMs) {
    syncRuntimeSettingsFromCloud("periodic");
  }

  // Keep the block lists fresh so changes made in Firestore apply without a
  // reboot or a full settings sync.
  if (firebaseManager.isReady() && millis() - lastBlockListSync >= blockListSyncIntervalMs) {
    refreshBlockLists();
  }

  if (firebaseManager.isReady() && millis() - lastRecoveryRun >= recoveryIntervalMs) {
    lastRecoveryRun = millis();
    unsigned long now = currentEpochSeconds();
    if (now > stuckJobAgeSeconds &&
        !firebaseManager.recoverStuckJobs(now - stuckJobAgeSeconds, legacySmsEnabled())) {
      Logger::warn("FIRESTORE", firebaseManager.lastError().c_str());
    } else if (jobLogs) {
      logJob("stuck job recovery checked");
    }
  }

  if (firebaseManager.isReady() && !rateLimitManager.isRestored() &&
      millis() - lastCounterRestoreTry >= counterRestoreRetryMs) {
    syncCountersFromCloud();
  }

  if (firebaseManager.isReady() && millis() - lastHeartbeatPush >= heartbeatIntervalMs) {
    lastHeartbeatPush = millis();
    if (!firebaseManager.pushDeviceHeartbeat(
            queryBatteryPercent(),
            querySignalStrength(),
            queryNetworkOperator(),
            currentEpochSeconds())) {
      Logger::warn("FIRESTORE", firebaseManager.lastError().c_str());
    }
  }

  if (firebaseManager.isReady() && millis() >= pendingPollStartMs) {
    const unsigned long now = millis();
    const unsigned long pollInterval = (unsigned long)runtimeConfig.pollingIntervalSeconds * 1000UL;
    const bool firebaseOnly = legacySmsEnabled();
    if (!firebaseOnly && (!delayReadStarted || now - lastDelayRead >= 30000UL)) {
      lastDelayRead = now;
      const uint32_t previous = firebaseSyncDelaySeconds;
      if (!firebaseManager.fetchFirebaseSyncDelay(firebaseSyncDelaySeconds)) {
        Logger::warn("FIREBASE", "Could not refresh firebaseSyncDelaySeconds, retaining interval");
      } else if (!delayReadStarted || previous != firebaseSyncDelaySeconds) {
        printRuntimeSettingChange("firebaseSyncDelaySeconds", String(previous), String(firebaseSyncDelaySeconds));
      }
      delayReadStarted = true;
    }
    const unsigned long smsInterval = clearingExpiredSms ? 5000UL :
                                      (firebaseOnly ? pollInterval : firebaseSyncDelaySeconds * 1000UL);
    const bool pollSms = !awaitingSmsBody && (firebaseOnly || !smsBatchCount) &&
                         now - lastLegacySmsPoll >= smsInterval;
    if (pollSms) {
      lastLegacySmsPoll = now;
      processOtpJob();
    }
    if (now - lastCloudPoll >= pollInterval) {
      lastCloudPoll = now;
      processCallJob();
    }
    if (pollSms && smsBatchCount == 0) fetchSmsBatch();
  }
  // Drive the active SMS batch every loop (non-blocking, anti-ban paced). While a
  // batch is in flight (smsBatchCount > 0) the fetch above is skipped, so the next
  // 5 are not pulled until the current batch is fully drained.
  if (smsBatchCount && firebaseManager.isReady()) {
    driveSmsBatch();
  }

  callManager.loop();
  handleModemEvents();
  // Clear the SIM backlog once the modem is idle. Skipped mid-receive and mid-batch
  // so the listing never collides with another AT exchange.
  if (millis() >= nextSimDrainAtMs && !awaitingSmsBody && smsBatchCount == 0) {
    drainSimInbox();
  }
  packageManager.loop(currentEpochSeconds());
  // Web server runs on its own FreeRTOS task (started in webDashboard.begin());
  // only the runtime-sync request flag is consumed from this loop.
  if (webDashboard.consumeRuntimeSyncRequest()) {
    syncRuntimeSettingsFromCloud("dashboard");
  }

  while (Serial.available()) {
    String command = Serial.readStringUntil('\n');
    handleSerialCommand(command);
  }

  if (millis() - lastUiRefresh > 3000) {
    lastUiRefresh = millis();
    // Midnight / Monday / 1st-of-month resets happen here, off the calendar
    // rather than off uptime, and the reset is mirrored to Firebase at once.
    if (rateLimitManager.rollover(wallClockEpochSeconds())) {
      Logger::info("RATE_LIMIT", "Quota window rolled over; counters reset");
      pushCounterSnapshot();
    }
    float temperature = dhtManager.readTemperature();
    float humidity = dhtManager.readHumidity();

    const char *cloudState = "LOCAL";
    if (firebaseManager.isReady()) {
      cloudState = (!pushDhtToFirebase || lastTelemetryPushOk) ? "ok" : "fail";
    }
    displayManager.update(
        temperature,
        humidity,
        wifiManager.modeName().c_str(),
        cloudState,
        rateLimitManager.dailyCount(),
        rateLimitManager.weeklyCount(),
        rateLimitManager.monthlyCount());

    // Before pushing, make sure both cloud services are live (inits them if the
    // uplink came up late). Rate-limited, so this is cheap when already ready.
    ensureCloudServices();
    pushStatusIfChanged();

    if (firebaseManager.isReady() && millis() - lastTelemetryPush > telemetryIntervalMs) {
      lastTelemetryPush = millis();

      // The Realtime Database copy of the reading is opt-in. ThingSpeak, the OLED
      // and the local dashboard always get it; Firebase only when asked.
      if (pushDhtToFirebase) {
        lastTelemetryPushOk = firebaseManager.pushTelemetry(temperature, humidity, currentEpochSeconds());
        lastTelemetryPushMessage = lastTelemetryPushOk ? "Telemetry pushed" : firebaseManager.lastError();
        if (lastTelemetryPushOk) {
          if (showFirebasePushLogs) {
            Logger::info("FIREBASE", lastTelemetryPushMessage.c_str());
          }
        } else {
          Logger::warn("FIREBASE", lastTelemetryPushMessage.c_str());
        }
      }

      if (thingSpeakManager.isReady() && millis() - lastThingSpeakPush > thingSpeakIntervalMs) {
        lastThingSpeakPush = millis();
        bool thingSpeakOk = thingSpeakManager.update(temperature, humidity);
        if (thingSpeakOk) {
          if (showThingSpeakPushLogs) {
            Logger::info("THINGSPEAK", "Temperature and humidity pushed");
          }
        } else {
          Logger::warn("THINGSPEAK", thingSpeakManager.lastError().c_str());
        }
      }
    }
  }
}
