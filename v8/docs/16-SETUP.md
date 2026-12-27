# Set up a TTGO T-Call with V8

Build the [sms_calls sketch](../sms_calls/sms_calls.ino) and its sibling files. Use a powered T-Call, a SIM with active SMS service and local 2G coverage, a data cable and 2.4 GHz WiFi. For wiring see the [pin map](02-PIN-MAP.md). The archived Flask server, hardware tests, older firmware and monitoring tools are optional historical material.

## 1. Choose how messages reach the SIM

| Choose | Application writes to | Board needs | When the service is down |
| --- | --- | --- | --- |
| [Oracle](#oracle) | Gateway HTTPS endpoint | MQTT broker address, certificate and module login | Check the original job before retrying. |
| [Firebase](#firebase) | Firestore job document | Firebase device login and database settings | Pending jobs stay in Firestore. |
| [Your own server](#your-own-server) | Your application service | Same device protocol as Oracle | Your server owns recovery and retries. |

This choice controls **outgoing SMS**. Calls, archives, runtime settings, cloud status and route changes still use Firebase. V8 still initializes its Firebase client in Oracle mode. To operate without Firebase, expect those features to be unavailable and connection retries in the logs. The Firebase library is required to compile either way.

## 2. Make a private header

From the folder containing `v8`, run this once. It preserves an existing setup.

```sh
cd v8/sms_calls
test -f secrets.h || cp secrets.example.h secrets.h
chmod 600 secrets.h
cd ../..
```

Edit only [the template's](../sms_calls/secrets.example.h) local copy, `v8/sms_calls/secrets.h`. Replace placeholders before compiling. Use double-quoted strings and escape embedded quotes and backslashes.

| Header fields | What to enter |
| --- | --- |
| `WIFI_SSID_DEFAULT`, `WIFI_PASS_DEFAULT` | Primary network name and password. Fill the backup pair if available. |
| `AP_SSID_DEFAULT`, `AP_PASS_DEFAULT`, `DASHBOARD_PASSWORD_DEFAULT` | Unique fallback network name and strong, separate passwords. Keep the dashboard on a trusted network. |
| `DEVICE_ID_DEFAULT`, `DEVICE_NAME_DEFAULT`, `MY_NUMBER_DEFAULT` | Unique board identifier, display name and your number in international format. |
| `ADMIN_NUMBERS_DEFAULT`, `AUTHENTIC_NUMBERS_DEFAULT` | Comma-separated trusted phone numbers with country codes. Include your control phone in one list. Setting your own number alone does not authorize commands. |
| `BYPASS_KEY_DEFAULT`, `WEB_SERVER_PORT_DEFAULT` | Replace the placeholder with a private random value. The default dashboard port is 420. |

Leave the hardware pins unchanged for the standard board. Supply your own private ntfy destinations and ThingSpeak settings if using monitoring. Never distribute the populated header, compiled binaries, flash backups, saved networks or device logs with private data.

### Oracle

Ask the gateway operator for **device credentials**. The application HTTPS key and the administrator credential stay off the board.

| Header field | Value |
| --- | --- |
| `ORACLE_SMS_BROKER_URI` | MQTT over TLS address, for example `mqtts://broker.example.org:8883`. Use the operator's actual host and port. |
| `ORACLE_SMS_MODULE` | Provisioned broker username matching the gateway module. Use 1 to 40 lowercase letters, digits or hyphens. Each board needs a distinct identity. |
| `ORACLE_SMS_PASSWORD` | Password for that module alone. |
| `ORACLE_SMS_CA` | Trusted issuing certificate in PEM format, including the begin and end lines. Encode line breaks as `\n` inside the string. |
| `ORACLE_SMS_SIMULATION` | Use `true` with a simulation gateway and `false` with a live gateway. The modes must match. |

A fresh provisioned board defaults to Oracle. Confirm the active route after startup because saved settings can override defaults. The broker hostname must match its certificate and the board needs a valid clock.

For an application, create a separate send and read key on the gateway. Store it on your application server. Set `SMS_BASE_URL`, `SMS_API_KEY`, `RECIPIENT` and a unique `EVENT_ID` there. This example **sends a real SMS** in live mode. Use a number you control.

```sh
curl --fail-with-body "$SMS_BASE_URL/v1/sms" \
  -H "x-api-key: $SMS_API_KEY" -H 'Content-Type: application/json' \
  -d "{\"to\":\"$RECIPIENT\",\"message\":\"V8 setup check\",\"idempotency_key\":\"$EVENT_ID\"}"
# Set JOB_ID to the returned id.
curl --fail-with-body "$SMS_BASE_URL/v1/sms/$JOB_ID" -H "x-api-key: $SMS_API_KEY"
```

An accepted job can still be waiting. Check the same identifier until the modem reports a result. Reuse the event identifier for a retry. Investigate an unknown result before sending anything again.

### Firebase

1. Create a Firebase project with Firestore, Realtime Database and email/password authentication. Create a dedicated device user. Keep anonymous sign-in off.
2. Set `FIREBASE_PROJECT_ID_DEFAULT`, `FIREBASE_API_KEY_DEFAULT` and `FIREBASE_DATABASE_URL_DEFAULT` from that project. Use the exact Realtime Database URL including its region. Set `FIREBASE_USER_EMAIL_DEFAULT` and `FIREBASE_USER_PASSWORD_DEFAULT` for the device. Leave the five path defaults intact unless your database uses different paths.
3. Grant the device identity access to its [Firestore collections](05-FIREBASE-DESIGN.md) and [runtime settings](11-RUNTIME-SETTINGS-SYNC.md), counters, package and telemetry paths. Restrict producers to their required writes. Keep public reads and writes disabled. Test with the device account, since administrator access can hide missing permissions.
4. For Firebase-only builds leave the Oracle connection strings empty. On a provisioned board use the route switch below. Confirm Firebase is ready in the serial log.
5. Follow the [sample Firestore document](10-SERVER-SMS-FLOW.md#queue-an-sms). Use the same international number including the plus sign for the document identifier and phone field. Wait for completion before posting another job to that number because it shares a single document.

### Your own server

Host a TLS MQTT broker and a service that stores jobs and processes receipts. The service can be written in Python or another language. The archived Flask server uses a different protocol. Use the Oracle header fields with **your own** hostname, certificate, module and password. A compatible server needs no changes to the sketch.

| Topic under `sms/<module>/` | Device permission | Server responsibility |
| --- | --- | --- |
| `job` | Subscribe | Publish one non-retained job at a time with quality of service 1. |
| `ack` | Publish | Match the job identifier and attempt. Record sending, sent, failed, expired or unknown. |
| `status` | Publish | Track retained online state and heartbeats. Treat stale status as unavailable. |

Restrict each login to its own topics. Use MQTT 3.1.1. A job needs a canonical UUID in `id`, an integer `attempt` from 1 to 3, international `to`, `message`, `kind`, absolute Unix milliseconds for `expires_at` and `lease_until`, and a boolean `simulation`. Use a fresh lease before expiry. For a transport retry keep the same identifier and attempt. Never automatically resend after an uncertain modem submission. See [the receiver](../sms_calls/OracleSmsManager.cpp) for exact validation.

## 3. Install or patch

Use [toolchain setup](15-LAPTOP-SETUP.md#one-time-toolchain-setup) to install ESP32 core 3.3.8, ArduinoJson, Firebase client, DHT and SSD1306 libraries. Run from the repository root. Close Serial Monitor and substitute the detected port.

```sh
arduino-cli board list
PORT=/dev/ttyUSB0
OPTIONS="PartitionScheme=huge_app,FlashMode=dio,FlashFreq=80,FlashSize=4M,UploadSpeed=921600,DebugLevel=none,EraseFlash=none"
arduino-cli compile --fqbn esp32:esp32:esp32 --board-options "$OPTIONS" --upload --port "$PORT" v8/sms_calls
```

| Change | What to upload |
| --- | --- |
| Fresh board | Sketch, then [LittleFS dashboard](15-LAPTOP-SETUP.md#littlefs-dashboard-upload). |
| Firmware or private header | Recompile and upload the whole sketch with the same partition scheme. Preserve LittleFS. Saved settings can take precedence over header defaults. |
| Dashboard files under `data/` | Back up LittleFS, preserve saved configuration, networks and the same board’s receipt journals, then write the updated filesystem using the board's measured partition table. |
| Network or active provider | Use the commands below. No upload is needed if both providers are already configured. |

Do not use someone else's firmware image. The standard Huge APP layout has a single application slot. Keep the previous source revision and private settings for a wired rollback.

## 4. Verify and switch

Text `STATUS` from an authorized phone to get the current route and full dashboard URL. Connect to the same network. For a route change open `/help` on that host and port, text `PROTOCOL`, then enter the single-use code under **Outgoing SMS** within five minutes. A successful Firebase settings write is required. Confirm with `STATUS` again. Drain outstanding sends first. Switching providers does not transfer queued jobs or reconfigure applications.

```text
WIFI ADD: "My Home WiFi" "my secret password"
WIFI ADD: My "Home" WiFi|my secret password
WIFI REBOOT: "My Home WiFi" "my secret password"
```

The first two save a network for the next reconnect. The last saves and restarts. See [WiFi commands](13-WIFI-MANAGEMENT.md) for list behavior.

If the board says **Oracle waiting**, check network reachability, clock, certificate, module login and broker permissions. If the dashboard is missing after a successful firmware upload, check the separate LittleFS image. If an old network persists, check [configuration precedence](04-CONFIG-PRECEDENCE.md) before rewriting flash.
