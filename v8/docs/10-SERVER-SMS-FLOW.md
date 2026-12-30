# v8 Server / App Enqueue Guide

## Oracle delivery in V8

New applications submit outgoing SMS to the Oracle HTTPS API. Oracle owns scheduling, limits and retry decisions. The module subscribes to its own job topic over verified TLS, records a send attempt before contacting the modem and reports the outcome to Oracle. See the [device protocol](https://github.com/mhamidjamil/sms-gateway/blob/main/docs/device-protocol.md).

With Oracle selected, the board also checks pending Firebase messages at the [configured interval](11-RUNTIME-SETTINGS-SYNC.md), initially every ten minutes. Both sources share a single modem loop. A producer must never copy a job already accepted by Oracle. Calls, incoming records and settings still use Firebase. With no valid broker configuration, V8 uses the legacy queue. Select one outgoing route at a time using [the setup guide](16-SETUP.md). A broker outage does not move outstanding jobs into Firebase.

Oracle receives a confirmed modem acknowledgment or a definite rejection. A timeout after handing the message to the modem is unconfirmed. Replaying that attempt or rebooting cannot trigger another modem submission. The physical module can acknowledge simulation jobs without touching the modem.

The rest of this guide describes the legacy Firebase contract.


How a backend (Rails, etc.) or the dashboard enqueues SMS and calls, and reads results. The device polls Firestore on the selected schedule, claims pending work, enforces block lists + global SMS limits, performs the GSM action, and writes the result back.

## How the device drains the queue

- Pending TextGate texts expire after **one hour**. The device reads the Firestore creation timestamp in UTC, falling back to the server creation time when needed. It checks age before processing, again while draining a batch and at the final modem prompt. A missing clock defers the send. A lost acknowledgment after submitting to the modem is never evidence of a queue timeout.
- A full page containing expired messages triggers another scan after five seconds to clear the backlog without waiting a full polling interval for every five rows. A timed out message consumes no modem allowance.
- At each regular check the device runs a server-side query (`runQuery`) for `status == "pending"` only, so finished (`sent`/`failed`/`blocked`) jobs are never downloaded — the queue scales to any size and completed jobs are simply ignored (cleanup, if any, is a separate backend concern, not the device's).
- It grabs up to **5 pending SMS jobs** per batch and sends them **one at a time** with a random **5–30 s gap** between actual sends (anti-SIM-ban pacing). The next batch of 5 is not fetched until the current batch is fully drained.
- Each send is gated by the global rate limit and the SIM package validity; when the daily/weekly/monthly limit is hit, the remaining jobs are left `pending` (for the next window) and an ntfy alert is sent.
- If a batch cannot finish within **5 minutes** (e.g. a wedged send), it is abandoned ("rescue") with an ntfy alert and the unprocessed jobs stay `pending` for re-fetch — the device never gets stuck on one batch.
- Calls are processed one per poll (no anti-ban delay needed for low-volume missed calls).
- **OTP priority**: a job written with `kind: "otp"` is processed BEFORE calls and the
  regular batch on every poll, is sent immediately (no 5–30 s gap), and **bypasses the
  package-expired gate** (verification must never silently break because the tracked
  package lapsed; a truly unable SIM just fails the job). Rate limits and block lists
  still apply. OTP jobs are excluded from the regular batch so they can't be queued
  behind paced sends. The mobile app writes `kind: "otp"` when enqueueing verification
  codes.

## Firestore layout (single device)

```
sim_module/
  device                                 (doc)  config + health + block lists + counters
  sms/sms_jobs/{number}                   outgoing SMS queue   (doc id = phone number)
  sms/sms_received/{number}               incoming SMS archive (doc id = sender)
  calls/call_jobs/{number}                outgoing call queue  (doc id = phone number)
  calls/call_received/{number}            incoming call archive
```

There is **one job document per number** (the document id *is* the number). Queueing a new job to a number that already has one overwrites it. There is no allow-list and no per-number quota — any number is allowed unless it is in an outgoing block list.

## Queue an SMS

Create/overwrite `sim_module/sms/sms_jobs/{number}`:

```json
{
  "phone_number": "+923001234567",
  "message": "hello from the app",
  "status": "pending",
  "enque_by": "app:orders",
  "created_at": "<server timestamp>"
}
```

- `phone_number` should be canonical `+<countrycode><number>`. The device normalizes anyway, but the **document id must match** what the device looks up, so use the canonical number as the id.
- **Canonical format is E.164 WITH the leading `+`** (`+923001234567`) for both the doc id and `phone_number` — the app and the device must agree on this. The device percent-encodes the `+` (`%2B`) in every REST URL; an unencoded `+` is decoded as a *space* by Google's front-end, which used to route status updates to a ghost document and left the real job `pending` forever (endless resend loop — fixed).
- Device write-safety: job claims require the exact pending document version. Status updates require an existing document (the device can never accidentally *create* a job doc), and a device-side loop guard marks a job `failed`/`duplicate_guard` if the exact same id+message was already sent within the last 15 minutes but reappears as pending.
- `enque_by` is free-form and preserved untouched — use it to link a future reply back to the originating app/user.
- Required: `message`, `status: "pending"`.

## Queue a missed call

Create/overwrite `sim_module/calls/call_jobs/{number}`:

```json
{
  "phone_number": "+923001234567",
  "status": "pending",
  "enque_by": "app:otp",
  "created_at": "<server timestamp>"
}
```

## Status lifecycle (device-managed)

`pending → in_progress → sent` (SMS) or `→ called` (call), or `→ blocked` / `→ failed`.

| status | meaning |
|---|---|
| `pending` | created by the app, waiting to be claimed |
| `in_progress` | claimed by the device, action in progress |
| `sent` | SMS handed to the modem |
| `called` | missed call placed (see `user_picked`, `duration_seconds`) |
| `blocked` | number is in the outgoing block list (`error: "blocked_outgoing"`) or device inactive (`error: "device_inactive"`) |
| `timeout` | expired while waiting for the modem, never submitted or retried |
| `failed` | invalid number, send error, package expired (`error: "package_expired"`), or global SMS rate limit reached (`error` explains) |

Only the Firebase-only route resets jobs stuck in `in_progress` for more than five minutes. The original deadline still applies. Rate-limited jobs are left `pending` (not failed) so they retry once the window resets.

## Weekly operator report

Starting with the installation week, the board counts confirmed TextGate outcomes and Oracle attempts reported by the modem, including failures, timeouts, blocked texts and uncertain submissions. Weeks start on Monday in Pakistan. Each Monday from 09:00 Pakistan time the configured notification channel receives the preceding week's counts without phone numbers or text. The first week covers only the time after installation. Simulations and replayed Oracle receipts do not count.

A reboot preserves the counters and the oldest unreported week. If delivery fails, the board retries hourly while online and keeps later weeks separate. The serial command `report` previews this week's counts without sending a notification.

## Read incoming

```json
// sim_module/sms/sms_received/{number}
{
  "number": "+923001234567",
  "original_message": "00310020...",        // raw, as received
  "normalized_message": "1 Paise mai 8GB",   // decoded if it was UCS2
  "was_decoded": true,
  "notified": true,    // false when muted by an incoming block list
  "blocked": false,
  "last_received_at": "2026-06-17 23:09:27 PKT"
}

// sim_module/calls/call_received/{number}
{ "number": "...", "notified": true, "blocked": false, "last_received_at": "..." }
```

Incoming SMS bodies are normalized before storage/notification — see [SMS normalization](#sms-normalization).

## Incoming SMS: two paths in

1. **Live.** The modem raises `+CMTI`/`+CMT` for a message that lands while the device is listening, and it is handled immediately.
2. **Drain.** Everything else. A message delivered while the device was powered off, rebooting, or busy inside a blocking AT exchange just sits in SIM storage; nothing in the modem replays it. Once a minute the device lists the SIM, takes the oldest entry, runs it through the same handler, and deletes it. The next tick takes the next one until the inbox is empty. `drain sms` forces a pass immediately.

Without the drain, backlogged messages accumulate unread and a package subscription confirmation that arrived at the wrong moment is never seen. A message that cannot be cleared (Firestore write or SIM delete failed) stays put and the drain backs off to 5 minutes so it is not re-notified every tick.

## Block lists (on `sim_module/device`)

Four string arrays, editable from the dashboard or directly in Firestore:

- `blockedIncomingCallers` / `blockedIncomingSms` — incoming events from these are still archived to `*_received` (and the SMS is still deleted from the SIM once archived) but do **not** trigger the user-facing `ntfyUrl` notification (`notified: false`). A blocked sender's SMS is routed to the operational `ntfyLogUrl` channel instead (see [11-RUNTIME-SETTINGS-SYNC](11-RUNTIME-SETTINGS-SYNC.md)), so muted senders stay visible without mixing into the main channel. Being on the ignore list never skips processing: the message is still decoded and parsed for a package subscription.
- `blockedOutgoingCallers` / `blockedOutgoingSms` — jobs to these are marked `blocked` and never sent/dialed.

Entries may be phone numbers or alphanumeric sender ids (e.g. `JAZZ`). On first boot each empty list is seeded with `["JAZZ","000"]` as an editable template. The device refreshes these about once a minute and instantly when **Sync** is pressed.

## SMS normalization

Incoming SMS that arrive as UCS2/UTF-16BE hex are decoded before storing/notifying. Detection: all hex, starts `00xx`, and decodes to mostly-printable text. A trailing partial code unit (a body truncated in transit) is dropped rather than failing the whole message, so a readable prefix still reaches the operator instead of raw hex. On success the decoded text becomes `normalized_message` (`was_decoded: true`) and is what Firebase + ntfy receive; the raw payload is kept in `original_message`. On failure the original is kept unchanged. Example: `00310020005000610069007300650020006D006100690020003800470042` → `1 Paise mai 8GB`.

Every notification for a decoded body carries a trailing `(converted-to-english)` line, on any channel, so the operator can tell reconstructed text from text that arrived readable.

## What lives where (no duplication)

- **Firestore `sim_module/device`** — identity (`name`, `active`), `poll_interval_seconds`, `missed_call_mode`, the 4 block-list arrays, lifetime counters (`totalSmsSent`, `totalSmsReceived`, `totalSmsBlockedOutgoing`, `totalSmsMutedIncoming`, `totalCallsMade`, `totalCallsReceived`, `totalCallsBlockedOutgoing`, `totalCallsMutedIncoming`), and health (`battery_percent`, `signal_strength`, `network_operator`, `last_seen_epoch`).
- **RTDB `/ttgo_tcall/settings/runtime`** — operational toggles and the **SMS rate limits** (`dailySmsLimit`, `weeklySmsLimit`, `monthlySmsLimit`), DHT interval, log flags, ntfy URL, WiFi pairs. SMS limits live **only** here — never duplicated in Firestore.
- **RTDB `/ttgo_tcall/counters`** — rolling daily/weekly/monthly *rate-limit windows* (reset on rollover). Distinct from the Firestore lifetime totals above.
