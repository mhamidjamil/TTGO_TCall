#include "WebDashboard.h"
#include "FirmwareVersion.h"

#include <ArduinoJson.h>
#include <LittleFS.h>
#include <WebServer.h>
#include "FirebaseManager.h"
#include "NtfyManager.h"
#include "WiFiManager.h"

namespace {
WebServer *server = nullptr;
}

bool WebDashboard::begin(const V8Config &incomingConfig, WiFiManager &incomingWiFiManager, FirebaseManager &incomingFirebaseManager, NtfyManager &incomingNtfyManager, ConfigManager &incomingConfigManager) {
  config = &incomingConfig;
  wifiManager = &incomingWiFiManager;
  firebaseManager = &incomingFirebaseManager;
  ntfyManager = &incomingNtfyManager;
  configManager = &incomingConfigManager;

  if (server != nullptr) {
    delete server;
    server = nullptr;
  }

  server = new WebServer(config->webServerPort);

  server->on("/", [this]() {
    server->sendHeader("Location", "/dashboard.html");
    server->send(302, "text/plain", "dashboard");
  });

  server->serveStatic("/dashboard.html", LittleFS, "/dashboard.html");
  server->serveStatic("/dashboard.css", LittleFS, "/dashboard.css");
  server->serveStatic("/dashboard.js", LittleFS, "/dashboard.js");
  server->serveStatic("/version.txt", LittleFS, "/version.txt");
  server->serveStatic("/wifi.html", LittleFS, "/wifi.html");

  server->on("/api/status", [this]() {
    String payload = String("{\"mode\":\"") + wifiManager->modeName() +
                     String("\",\"ip\":\"") + wifiManager->localIp().toString() +
                     String("\",\"firebase\":") + (firebaseManager->isReady() ? "true" : "false") +
                     String(",\"firmware\":\"" TTGO_FIRMWARE_VERSION "\"}");
    server->send(200, "application/json", payload);
  });

  server->on("/api/firebase-web-config", [this]() {
    String authDomain = String(config->firebaseProjectId) + ".firebaseapp.com";
    // The dashboard writes the same Firestore documents the firmware does, so it
    // signs in as the same gateway account. The rules trust that one uid and
    // reject anonymous sign-in, which used to be how this page got in. Handing
    // the password out here is a local-network exposure; the anonymous route it
    // replaces was open to anyone on the internet holding the (public) API key
    // this endpoint already serves.
    String authEmail = String(config->firebaseUserEmail);
    String authPassword = String(config->firebaseUserPassword);
    authEmail.replace("\"", "\\\"");
    authPassword.replace("\"", "\\\"");
    String payload = String("{\"projectId\":\"") + config->firebaseProjectId +
                     String("\",\"apiKey\":\"") + config->firebaseApiKey +
                     String("\",\"authDomain\":\"") + authDomain +
                     String("\",\"databaseURL\":\"") + config->firebaseDatabaseUrl +
                     String("\",\"deviceId\":\"") + config->deviceId +
                     String("\",\"defaultCountryCode\":\"") + config->defaultCountryCode +
                     String("\",\"useAnonymous\":") + (config->firebaseUseAnonymous ? "true" : "false") +
                     String(",\"authEmail\":\"") + authEmail +
                     String("\",\"authPassword\":\"") + authPassword +
                     String("\"}");
    server->send(200, "application/json", payload);
  });

  server->on("/api/notify-test", HTTP_POST, [this]() {
    bool ok = ntfyManager != nullptr && ntfyManager->test();
    String message = ok ? String("notification sent") : (ntfyManager != nullptr ? ntfyManager->lastError() : String("ntfy manager missing"));
    message.replace("\"", "\\\"");
    String payload = String("{\"ok\":") + (ok ? "true" : "false") +
                     String(",\"message\":\"") + message +
                     String("\"}");
    server->send(ok ? 200 : 500, "application/json", payload);
  });

  server->on("/api/wifi/list", HTTP_GET, [this]() {
    String connected = wifiManager != nullptr ? wifiManager->getConnectedSsid() : String();
    String nets = configManager != nullptr ? configManager->getWifiNetworksJson() : String("[]");
    String payload = String("{\"connected\":\"") + connected +
                     String("\",\"networks\":") + nets +
                     String(",\"max\":") + String(kMaxWifiNetworks) + String("}");
    server->send(200, "application/json", payload);
  });

  server->on("/api/wifi/add", HTTP_POST, [this]() {
    if (configManager == nullptr) {
      server->send(500, "application/json", "{\"ok\":false,\"message\":\"config manager unavailable\"}");
      return;
    }
    String body = server->arg("plain");
    DynamicJsonDocument doc(256);
    if (deserializeJson(doc, body)) {
      server->send(400, "application/json", "{\"ok\":false,\"message\":\"invalid JSON\"}");
      return;
    }
    String ssid = doc["ssid"] | "";
    String pass = doc["pass"] | "";
    ssid.trim();
    if (ssid.length() == 0) {
      server->send(400, "application/json", "{\"ok\":false,\"message\":\"ssid required\"}");
      return;
    }
    if (configManager->addWifiNetwork(ssid, pass)) {
      server->send(200, "application/json", "{\"ok\":true}");
    } else {
      server->send(500, "application/json", "{\"ok\":false,\"message\":\"save failed (list full — max 8 networks)\"}");
    }
  });

  server->on("/api/wifi/delete", HTTP_POST, [this]() {
    if (configManager == nullptr) {
      server->send(500, "application/json", "{\"ok\":false,\"message\":\"config manager unavailable\"}");
      return;
    }
    String body = server->arg("plain");
    DynamicJsonDocument doc(256);
    if (deserializeJson(doc, body)) {
      server->send(400, "application/json", "{\"ok\":false,\"message\":\"invalid JSON\"}");
      return;
    }
    String ssid = doc["ssid"] | "";
    if (ssid.length() == 0) {
      server->send(400, "application/json", "{\"ok\":false,\"message\":\"ssid required\"}");
      return;
    }
    if (configManager->removeWifiNetwork(ssid)) {
      server->send(200, "application/json", "{\"ok\":true}");
    } else {
      server->send(404, "application/json", "{\"ok\":false,\"message\":\"network not found\"}");
    }
  });

  server->on("/api/sync-runtime", HTTP_POST, [this]() {
    runtimeSyncRequested = true;
    server->send(202, "application/json", "{\"ok\":true,\"message\":\"runtime sync queued\"}");
  });

  server->on("/api/reboot", HTTP_POST, [this]() {
    server->send(202, "application/json", "{\"ok\":true,\"message\":\"rebooting\"}");
    delay(250);
    ESP.restart();
  });

  server->on("/help", []() {
    server->sendHeader("Location", "/docs#wifi-help");
    server->send(302);
  });

  server->on("/docs", [this]() {
    String html = R"rawliteral(
<html><head><meta charset="utf-8"><title>TTGO T-Call v8 Docs</title>
<style>
body{font-family:Arial,sans-serif;line-height:1.5;max-width:900px;margin:20px auto;padding:0 16px;color:#111}
code,pre{background:#f4f4f4;padding:2px 4px;border-radius:4px}
pre{padding:12px;overflow:auto}
h1,h2{margin-top:24px}
.ok{color:#0a7a0a}.warn{color:#b26a00}.box{border:1px solid #ddd;border-radius:8px;padding:12px;margin:12px 0;background:#fafafa}
</style></head><body>
<h1>TTGO T-Call v8</h1>
<div class="box">
<p><b>Mode:</b> )rawliteral" + wifiManager->modeName() + R"rawliteral(</p>
<p><b>Firebase:</b> )rawliteral" + String(firebaseManager->isReady() ? "<span class='ok'>ready</span>" : "<span class='warn'>not ready</span>") + R"rawliteral(</p>
<p><b>Docs URL:</b> this page</p>
</div>

<h2>How this ESP32 connects to Firebase</h2>
<ul>
<li>The ESP32 connects to WiFi in <b>STA</b> mode first. STA means it joins your router as a client.</li>
<li>If STA fails, the board can fall back to AP mode and host its own hotspot.</li>
<li>The device uses <b>Firebase Authentication</b> to get an ID token, then uses the Realtime Database REST API with that token.</li>
<li><b>Service account JSON is server-side only</b>. It is not used on the ESP32.</li>
</ul>

<h2 id="wifi-help">Set up Wi-Fi</h2>
<p>From a phone configured as an authorized sender, text <code>HELP</code> for instructions.</p>
<pre>WIFI ADD Network Name|Password
WIFI REBOOT Network Name|Password</pre>
<p>Use the first command to save a backup network. The second saves it and restarts the device. Names and passwords are case-sensitive. Leave the password blank after the pipe for an open network.</p>
<p>The device tries its saved networks in order at boot and when it reconnects. You can also <a href="/wifi.html">add a network from this dashboard</a>.</p>

<h2>Firebase setup</h2>
<ol>
<li>Enable Realtime Database.</li>
<li>Enable Authentication.</li>
<li>Set the device email and password in <code>secrets.h</code>.</li>
<li>Use the exact RTDB URL from the same Firebase project as the API key.</li>
<li>Allow the device to read/write the <code>ttgo_tcall</code> subtree during development.</li>
</ol>

<h2>Realtime Database path layout</h2>
<ul>
<li><code>/ttgo_tcall/settings/runtime</code> - runtime flags such as <code>jobLogs</code>, push logs, DHT interval, and SMS limits</li>
<li><code>/ttgo_tcall/counters</code> - daily/weekly/monthly SMS counters with their window keys, written on each send and on rollover</li>
<li><code>/ttgo_tcall/status</code> - device status, written on boot and whenever wifi mode or IP changes</li>
<li><code>/ttgo_tcall/telemetry</code> - temperature/humidity with timestamp, written only while <code>pushDhtToFirebase</code> is true (default false)</li>
</ul>

<h2>Firestore gateway path layout</h2>
<ul>
<li><code>sim_module/device</code> - config, health, block lists, lifetime counters</li>
<li><code>sim_module/sms/sms_jobs/{number}</code> - outgoing SMS queue (one doc per number)</li>
<li><code>sim_module/sms/sms_received/{number}</code> - incoming SMS archive</li>
<li><code>sim_module/calls/call_jobs/{number}</code> - outgoing missed-call queue</li>
<li><code>sim_module/calls/call_received/{number}</code> - incoming call archive</li>
</ul>

<h2>SMS job format (doc id = phone number)</h2>
<pre>{
  "phone_number": "+923001234567",
  "message": "hello",
  "status": "pending",
  "enque_by": "app:orders",
  "created_at": "server timestamp"
}</pre>

<h2>Call job format (doc id = phone number)</h2>
<pre>{
  "phone_number": "+923001234567",
  "status": "pending",
  "enque_by": "app:otp",
  "created_at": "server timestamp"
}</pre>

<h2>Outgoing policy</h2>
<ul>
<li>No allow-list: any number is sent/dialed unless it is in <code>device.blockedOutgoingSms</code> / <code>device.blockedOutgoingCallers</code> (then the job ends <code>blocked</code>, <code>error = blocked_outgoing</code>).</li>
<li>Status flow: <code>pending &rarr; in_progress &rarr; sent</code> (SMS) or <code>called</code> (call), or <code>blocked</code> / <code>failed</code>.</li>
<li>The global SMS rate limit lives in RTDB <code>ttgo_tcall/settings/runtime</code>.</li>
<li>Set <code>ttgo_tcall/settings/runtime/jobLogs</code> to <code>true</code> for serial <code>[JOB]</code> lines.</li>
</ul>

<h2>Recommended dev rules</h2>
<pre>{
  "rules": {
    ".read": "auth != null",
    ".write": "auth != null"
  }
}</pre>

<h2>On boot</h2>
<ul>
<li>The device first restores counters from Firebase.</li>
<li>The dashboard can request a runtime settings sync with the Sync Device Settings button.</li>
<li>A provisioned Oracle queue pushes outgoing SMS over an encrypted connection. Firebase continues to supply legacy calls and settings. Unprovisioned firmware uses the Firebase SMS queue.</li>
<li>The DHT reading always goes to the OLED, this dashboard and ThingSpeak. Set <code>pushDhtToFirebase</code> to <code>true</code> to mirror it into the Realtime Database as well.</li>
</ul>
</body></html>
)rawliteral";
    server->send(200, "text/html", html);
  });

  server->begin();

  // Serve HTTP from a dedicated task on core 0 so the dashboard stays instant
  // while the main loop (core 1) is deep in TLS or modem AT waits. 12 KB stack:
  // handlers build JSON Strings and /api/notify-test runs a full TLS request.
  if (taskHandle == nullptr) {
    xTaskCreatePinnedToCore(WebDashboard::serverTask, "websrv", 12288, this, 2,
                            reinterpret_cast<TaskHandle_t *>(&taskHandle), 0);
  }
  return true;
}

void WebDashboard::serverTask(void *param) {
  (void)param;
  for (;;) {
    if (server != nullptr) {
      server->handleClient();
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

bool WebDashboard::consumeRuntimeSyncRequest() {
  if (!runtimeSyncRequested) {
    return false;
  }
  runtimeSyncRequested = false;
  return true;
}

String WebDashboard::docsUrl() const {
  if (config == nullptr) {
    return String();
  }
  return String("http://") + wifiManager->localIp().toString() + ":" + String(config->webServerPort) + "/docs";
}
