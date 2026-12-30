# v8 Config Precedence

## Order of Truth
1. Compile-time defaults.
2. LittleFS persisted config.
3. Runtime cloud settings from Firebase (`/ttgo_tcall/settings/runtime`).
4. Firestore gateway data under `sim_module/device` (active switch + block lists) for control-plane decisions.
5. Runtime changes from dashboard or cloud sync.
6. Persist the last known good configuration.

## Oracle SMS provisioning

- Set the broker URI, module name, password and trusted certificate in the ignored `secrets.h`. These settings are never loaded from Firebase or copied to the device dashboard.
- A provisioned firmware image subscribes to Oracle for new outgoing SMS. A disconnected broker leaves jobs waiting on Oracle. An unprovisioned build uses the Firebase SMS queue. With Oracle selected, the board also checks pending TextGate messages. Each producer must submit each message to only one queue. The runtime setting `firebaseSyncDelaySeconds` overrides the 600 second fallback interval independently of the normal Firebase-only polling interval.
- Firebase still provides the legacy calls queue, incoming archives, device controls and settings. Oracle owns its queue and segment allowances.

## WiFi credentials

- The [WiFi guide](13-WIFI-MANAGEMENT.md) covers dashboard, SMS and serial setup. Saved networks are tried in order, then legacy Firebase pairs, then the compile-time primary and backup networks.
- A new network joins the saved list without replacing existing entries. Saving the same name updates its password. Changes are available at the next boot or reconnection.
- Credentials sent by SMS are kept out of incoming archives and notification bodies. The local dashboard and serial help also show the command format.

## ThingSpeak Credentials
- ThingSpeak upload credentials are treated as device configuration, not runtime cloud state.
- The channel ID and write API key should be supplied from local secrets or persisted config.
- Missing ThingSpeak credentials disable the upload path and should be reported clearly at startup.

## Runtime Cloud Settings (v8.1)
- `intervalOfDhtSeconds` controls telemetry push interval.
- `showFirebasePushLogs` controls periodic success-log visibility.
- `jobLogs` controls serial logs for queued SMS/call jobs.
- On startup, firmware reads Firebase values first and keeps them when they already exist.
- If a key is missing or invalid, firmware creates/heals it with default and logs that event on serial.
- Runtime settings sync runs at startup, every 10 minutes, and on manual `sync` serial command.

## LittleFS Dashboard Metadata
- The LittleFS asset folder contains `dashboard.html`, `dashboard.css`, `dashboard.js`, and `version.txt`.
- Any change to those files should bump the version/date in `version.txt`.
- The dashboard reads `version.txt` and displays it in the header and About tab so operators can verify the deployed asset set.

## Acceptance Criteria
- Every runtime feature has a default.
- Every important setting can be persisted.
- Fallback behavior is defined when cloud access is unavailable.
- Missing runtime cloud keys are auto-created and operator-notified.
