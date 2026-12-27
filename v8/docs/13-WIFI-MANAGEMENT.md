# v8 WiFi Management

Full guide for configuring, adding, and removing WiFi networks on the TTGO T-Call v8 device without reflashing firmware.

---

Text **STATUS** or **URL** from an authorized phone, or enter either command over USB. Open the returned dashboard link from the same Wi-Fi network. Ask again if the router assigns a different address.

## How It Works

The device maintains a **dynamic list** of saved WiFi networks in LittleFS (`/wifi_nets.json`). On every boot (or reconnect attempt) it tries each network in this order:

1. **Dynamic list** of networks added through the dashboard, SMS, or serial, tried in insertion order.
2. **Legacy fixed slots** — `userWifiSsid1/2` from the old dashboard (backward-compat only).
3. **Compile-time secrets** — `wifiSsid/wifiPass` and `wifiSsidBackup/wifiPassBackup` from `secrets.h`.
4. **AP fallback** — starts a hotspot so you can reach the dashboard and add credentials.

If all STA attempts fail at boot, the device enters AP mode and retries every **5 minutes** automatically — no manual reboot needed once the router is reachable.

---

## Method 1 — Web Dashboard (Recommended)

Open `http://<device-ip>:<port>/wifi.html` in a browser while connected to the device (either via STA or by joining the device's AP hotspot).

**Page sections:**
- **Connection** — shows the currently connected SSID or "AP mode" chip.
- **Saved Networks** — lists all stored SSIDs with a **Delete** button per entry.
- **Add Network** — form to enter a new SSID + password; saved immediately to LittleFS.

**Typical flow for moving to a new location:**

1. Join the device's AP hotspot (`TTGO-AP` or the configured AP SSID).
2. Open `http://192.168.4.1:<port>/wifi.html`.
3. Enter the new network's SSID and password → **Add & Save**.
4. Reboot the device (via `/api/reboot` or power-cycle).
5. The device tries earlier saved networks first and gives each network up to 15 seconds.

---

## Method 2 - SMS command

From an authorized number, text `HELP` for the WiFi command formats. The device replies by SMS, so this works while WiFi is down. Normal cellular coverage and SMS balance still apply.

```text
WIFI ADD: "My Home WiFi" "my secret password"
```

Names and passwords are case-sensitive. If either value contains double quotes, send <code>WIFI ADD: My "Home" WiFi|my secret password</code>. The first pipe separates the name from the password. For an open network, send `WIFI ADD New Home|`. The device replies to confirm the save. It tries the saved list at the next boot or reconnect.

Use `WIFI REBOOT: "My Home WiFi" "my secret password"` to save and restart in one step. The system tries the earlier saved networks first when they are reachable. The existing `[newwifi: 'SSID', password: 'pass']` format still works. WiFi command contents stay out of the incoming archive and notifications.

## Method 3 - Serial commands

Connect at 115200 baud. Type `help` for the full list.

| Command | Effect |
|---------|--------|
| `wifi list` | List saved network names without passwords |
| `wifi add New Home\|MyCaseSensitivePassword` | Save or update a network, preserving case and spaces |
| `wifi delete <ssid>` | Remove a saved network by name |
| `wifi clear` | Remove the dynamic list |

## RTDB Reporting

When the runtime-settings sync runs (on startup, every 10 min, and on manual sync), the device writes the currently connected SSID to:

```
/ttgo_tcall/settings/runtime/connectedSsid
```

This field is absent when the device is in AP or OFFLINE mode.

---

## Boot Retry Behaviour

| Scenario | Behaviour |
|---|---|
| All saved networks fail at boot | AP mode started, retries all networks every 5 min |
| Network added via dashboard while in AP mode | Applied on next reboot or 5-min retry |
| Router goes away during runtime | `WiFi.status()` drops; 5-min retry reconnects automatically |
| `[newwifi: ..., reboot: true]` SMS | Saved then device restarts → connects on boot |

---

## Storage Details

Networks are stored in `/wifi_nets.json` on LittleFS as a JSON array:

```json
[
  {"ssid": "HomeRouter",   "pass": "secretpass"},
  {"ssid": "OfficeWifi",   "pass": "officepass"}
]
```

- Maximum **8** entries.
- If the same SSID is added twice, the password is updated (no duplicate entries).
- Deleting all entries removes the file entirely.
- The file survives firmware updates as long as LittleFS is not reformatted.

---

## Legacy WiFi Slots

The old two-slot system (`userWifiSsid1`, `userWifiSsid2`) still works as a fallback — entries in `/v8_config.json` are tried after the dynamic list. No migration is needed; new networks added via the dynamic list automatically take priority.

## Switch the outgoing SMS route

Open `/help` on the device and find **Outgoing SMS**. Text `PROTOCOL` from an authorized phone, or type `protocol pin` over USB. Select Oracle or TextGate Firebase and enter the single-use code within five minutes. Save and confirm the active route. Use this page only on a trusted local network.

Oracle is the default on a provisioned board. The device writes the selection to `ttgo_tcall/settings/runtime/smsProtocol` and remembers it across restarts. A failed settings write leaves the active route unchanged. Switching does not move queued messages between providers. Finish any outstanding work before switching. Calls, incoming records and device settings continue to use Firebase.
