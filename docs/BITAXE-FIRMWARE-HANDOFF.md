# Bitaxe Firmware — eCandle Circle Nanopayment Demo Handoff

> **Scope.** This document covers the **Bitaxe firmware** side only. The
> integration-level handoff (eCandle, cloud worker, demo page, end-to-end test)
> is owned by other team members.
>
> **Authoritative as of:** 2026-05-19, release `v2.13.1-hashanchor-7`.
> Supersedes `HANDOFF.md` (kept as historical reference; several values in
> there are now wrong — see *Known stale claims* below).

---

## 1. What the Bitaxe does in this demo

The Bitaxe acts as a **BLE Central buyer of energy**: it scans for an
`ECandle` BLE peripheral, negotiates a per-slice price, signs EIP-3009
`TransferWithAuthorization` USDC payments on Arc Testnet, and writes them as
BLE GATT characteristic writes. The fan turns on while it is actively buying
energy (`STREAMING`) and stops when the price exceeds the user-set threshold
(`WAITING`).

```
┌────────────────────┐                       ┌──────────────────────┐
│ Bitaxe 601 (S3)    │   BLE GATT 0xEE00     │  eCandle ESP32-C3    │
│ — this repo —      │ ◀─────────────────────│  v1.4.3 (Path A)     │
│ — release v…-7 —   │  StreamRequest/Offer  │                      │
│                    │  SliceRequest/Payment │                      │
│                    │  StreamStatus/DevInfo │                      │
└────────┬───────────┘                       └────────┬─────────────┘
         │ HTTP                                       │ MQTT
         ▼                                            ▼
   REST API:                                  ecandle-cloud:
   /api/system/info                           settle-worker, burn-intent-worker,
   /api/system/OTA                            arc-indexer, demo dashboard
   /api/boat/buy                              (https://ecandle.xid.network/demo)
   PATCH /api/system
```

The Bitaxe sees only the BLE peripheral; everything off-chain (MQTT, Circle
Gateway, on-chain Arc Testnet) is downstream of the BLE write and not the
firmware's concern.

---

## 2. TL;DR — bring up a fresh Bitaxe for the demo

If you have a Bitaxe 601 on the same WiFi as your laptop, this is the
shortest path:

```bash
# 1. Download the pre-built binary from the latest release:
curl -L -o esp-miner.bin \
  https://github.com/linyao0177/ESP-Miner/releases/download/v2.13.1-hashanchor-7/esp-miner.bin

# 2. OTA flash (replace 192.168.31.123 with your Bitaxe's IP):
BITAXE=192.168.31.123
curl -X POST http://$BITAXE/api/system/OTA \
  --data-binary @esp-miner.bin \
  -H "Content-Type: application/octet-stream" \
  --max-time 300
# Expected: "Firmware update complete, rebooting now!"

# 3. Wait ~10 s for reboot, then disable the subsystems that fight BLE Central
#    for internal SRAM. These persist in NVS so this is a one-time setup:
sleep 12
curl -X PATCH http://$BITAXE/api/system \
  -H "Content-Type: application/json" \
  -d '{"hashanchorEnabled":false,"clawEnabled":false,"stratumURL":"0.0.0.0"}'

# 4. Reboot once so the NVS settings take effect (the running task copies
#    happen at boot):
curl -X POST http://$BITAXE/api/system/restart
sleep 20

# 5. Kick off the auto-buy loop. Params are persisted into NVS namespace
#    `boat` and resumed automatically after every controlled restart.
curl -X POST http://$BITAXE/api/boat/buy \
  -H "Content-Type: application/json" \
  -d '{"device_name":"ECandle","threshold":60,"max_slices":2,"slice_seconds":6,"auto_mode":true}'

# 6. Watch the state machine cycle:
watch -n 3 "curl -s http://$BITAXE/api/boat/buy | python3 -m json.tool"
```

That's it. The Bitaxe should reach `state=streaming` within a minute when the
eCandle price dips below `threshold` (60 μUSDC/slice ≈ $1.43/kWh).

---

## 3. Prerequisites

### Hardware

- **Bitaxe 601** (the only board variant verified). ESP32-S3 main MCU, BM1370
  ASIC, SSD1306 128×32 monochrome OLED.
- The Bitaxe and your laptop on the **same WiFi**.
- An `ECandle` BLE peripheral nearby (handled by the eCandle team).

### Software (only if you intend to rebuild from source)

- **ESP-IDF v5.5.1** at `~/esp/esp-idf` (`source ~/esp/esp-idf/export.sh`).
  Other v5.5.x point releases haven't been verified; **do not** assume
  forward-compat with v5.6+.
- Node + npm (only needed when rebuilding the Angular UI — usually skipped
  for the demo firmware; see *Building from source* below).
- A real JDK if you want to build the Angular UI (`brew install openjdk`).
  The OpenAPI codegen needs Java; macOS's stub `/usr/bin/java` won't do.

### Repo access

- **`linyao0177/ESP-Miner`** (public): the firmware repo.
- **`linyao0177/boat-mwr`** (**private**): the BoAT MWR signing SDK. Pinned at
  `f3b46a6` ("feat: make `boat_nano_sign()` domain configurable for Gateway
  support"). You need GitHub access to clone this, or someone has to share a
  source bundle. This is a real blocker for fresh contributors — see *Known
  limitations* §10.

---

## 4. Building from source

```bash
# 1. Clone (recursive — but see boat-mwr caveat right below):
git clone --recursive https://github.com/linyao0177/ESP-Miner.git
cd ESP-Miner

# 2. boat-mwr is committed as a *broken symlink* in this repo (historical
#    artifact, not yet converted to a real git submodule). You need to provide
#    the boat-mwr source at the path the symlink points to. Two ways:
#    a) Clone boat-mwr next to ESP-Miner and create a working symlink:
#       cd .. && git clone https://github.com/linyao0177/boat-mwr.git
#       ln -sf "$(pwd)/boat-mwr" /Users/$USER/boat-mwr   # adjust path
#    b) Or use the source tarball from the team's handoff bundle and unpack
#       it at components/boat-mwr/ (must replace the symlink, not coexist).

# 3. Set up ESP-IDF and target:
source ~/esp/esp-idf/export.sh
idf.py set-target esp32s3

# 4. Critical: append sdkconfig.ble overrides. `set-target` overwrites
#    sdkconfig and removes our NimBLE Central role; this step puts it back.
cat sdkconfig.ble >> sdkconfig

# 5. Build with the prebuilt-dist mode (skips the Angular UI build).
#    The CMakeLists.txt checks GITHUB_ACTIONS=true and uses a prebuilt
#    dist/axe-os/ instead of running npm. If you don't have a real Angular
#    build, stub the directory:
mkdir -p main/http_server/axe-os/dist/axe-os
echo '<html><body>placeholder</body></html>' > main/http_server/axe-os/dist/axe-os/index.html

GITHUB_ACTIONS=true idf.py build
# Output: build/esp-miner.bin  (~1.8 MB)
```

If you stub `dist/axe-os/`, **do not flash the resulting `build/www.bin`** —
it will replace your device's AxeOS web UI with the placeholder. The OTA path
(`/api/system/OTA`) only writes the firmware partition and is safe; only
worry about `www.bin` if you do a full USB flash.

---

## 5. NVS configuration the demo expects

These settings disable subsystems that compete with BLE Central for the
limited internal SRAM. They persist across reboots and survive OTA, so this
is a **one-time setup per physical board**:

```bash
BITAXE=192.168.31.123
curl -X PATCH http://$BITAXE/api/system \
  -H "Content-Type: application/json" \
  -d '{
    "hashanchorEnabled": false,
    "clawEnabled":      false,
    "stratumURL":       "0.0.0.0"
  }'
curl -X POST http://$BITAXE/api/system/restart    # restart once for NVS to apply
```

| Key                  | Value       | Why                                                                                 |
|----------------------|-------------|-------------------------------------------------------------------------------------|
| `hashanchorEnabled`  | `false`     | HashAnchor HTTPS POST every 3 min uses 50KB+ of internal SRAM (TLS handshake).      |
| `clawEnabled`        | `false`     | Claw BLE Peripheral (x402) competes with NimBLE Central for the radio + buffers.    |
| `stratumURL`         | `0.0.0.0`   | Stratum mining task's TLS allocations consume ~7 KB internal SRAM.                  |

Once `POST /api/boat/buy auto_mode=true` succeeds, the firmware also persists
the auto-mode params into NVS namespace `boat` (keys `name`, `thresh`, `max`,
`secs`, `on`). This is what lets the device auto-resume the BLE buy loop
after each controlled reboot — see §7 *Long-run stability*.

---

## 6. Running the demo

### Start the auto-buy loop

```bash
curl -X POST http://$BITAXE/api/boat/buy \
  -H "Content-Type: application/json" \
  -d '{"device_name":"ECandle","threshold":60,"max_slices":2,"slice_seconds":6,"auto_mode":true}'
```

| Param            | Value      | Meaning                                                              |
|------------------|------------|----------------------------------------------------------------------|
| `device_name`    | `"ECandle"`| BLE scan target. **Capital E, case-sensitive** (`strstr` match).     |
| `threshold`      | `60`       | Max price μUSDC/slice we'll pay. 60 ≈ $1.43/kWh.                     |
| `max_slices`     | `2`        | Max slices per session before re-evaluating price.                   |
| `slice_seconds`  | `6`        | Per-slice duration the buyer/seller negotiate.                       |
| `auto_mode`      | `true`     | Continuous loop with rescan after each session.                      |

The buyer state machine cycles:

```
IDLE → SCANNING → [WAITING if price>threshold]
       → CONNECTING → DISCOVERING → READING_INFO → NEGOTIATING
       → STREAMING (fan ON, EIP-3009 signed payments per slice)
       → DECIDING → (back to SCANNING for next session)
```

### Monitor status

```bash
curl -s http://$BITAXE/api/boat/buy | python3 -m json.tool
```

Key response fields:

```json
{
  "state":           "streaming",   // see state list above
  "slices_paid":     2,             // slices in *current* session
  "max_slices":      2,             // what we asked for
  "total_paid":      1240,          // cumulative μUSDC since boot
  "mining":          true,          // fan + ASIC active during STREAMING
  "seller":          "ECandle",
  "payTo":           "0xc3e56...",  // eCandle's BoAT eth_addr (re-read every session)
  "price_per_slice": 23,            // current eCandle quote (μUSDC/slice)
  "auto":            true,
  "threshold":       60,
  "sessions":        17             // cumulative sessions since boot
}
```

The fields `auto`, `threshold`, `sessions` only appear when `auto_mode` is
true. Their absence means auto-mode is off (either never started, or
explicitly cancelled, or a reboot wiped it before the boot-resume path
re-armed it).

### Reset and re-arm

There is intentionally no cancel endpoint. To stop the auto-buy loop:

```bash
curl -X POST http://$BITAXE/api/system/restart
# The boat NVS `on` flag stays set, so auto resumes ~30 s after boot. To
# stop permanently, you need to physically detach the eCandle (so the buyer
# stays in SCANNING forever), or rebuild firmware without
# ble_buyer_resume_if_persisted().
```

---

## 7. Long-run stability — controlled reboot + NVS auto-resume

**Background.** NimBLE Central's per-connection state leaks roughly **800 B
of internal SRAM per BLE session** on this board / IDF combination, even
after balancing every visible malloc/free. Chasing the actual leak inside
NimBLE wasn't worth the time for demo work, so the firmware ships a
controlled-reboot watchdog instead.

**Mechanism.**

1. `auto_timer_cb` (in `main/ble_buyer.c`) fires every 10 s while `auto_mode`
   is on. It calls `heap_caps_get_free_size(MALLOC_CAP_INTERNAL)`.
2. When free internal heap drops below **5000 bytes**, the timer logs
   `Heap low (… B internal), restarting for demo continuity` and calls
   `esp_restart()`.
3. The reset is a clean SW reset (`ESP_RST_SW`). `boat` NVS namespace stays
   intact.
4. On boot, `hashanchor_task` runs `boat_crypto_init` (which sets `s_kp`),
   then calls `ble_buyer_resume_if_persisted()`. That function reads the
   `boat` NVS namespace and, if `on==1`, re-invokes
   `ble_buyer_start_auto(name, thresh, max, secs)`.
5. Total elapsed from "device decides to reboot" to "buyer is back in
   `STREAMING`": ~30 seconds.

**Verified behavior (60-min run on 2026-05-18):**

- 4 controlled reboots, all at ~12-minute intervals.
- Heap drops from ~19 KB stable down to 3.3–3.5 KB before the watchdog fires.
- After reboot, heap rebuilds to ~21 KB; `sess` counter resets to 0 but the
  cumulative settlement chain (on Circle Gateway side) continues with the
  same payer wallet.

**Observation: panic-shaped resets do still happen occasionally.**
`/api/system/info` will sometimes report `resetReason = "Software reset due
to exception/panic"` instead of `"Software reset"` — this means a BLE
allocation hit OOM in the 10-second window before `auto_timer_cb` could fire.
The user-visible behavior is identical (auto-resume kicks in either way). If
the panics become disruptive, two safe tweaks:

- shorten `auto_timer_cb` period from `10000 ms` to `2000 ms` (xTimerCreate
  call in `ble_buyer_start`);
- raise the low-heap threshold from `5000` to `8000` in `auto_timer_cb`.

Both are 1-line changes, no behavioral risk.

**Explicit cancel:** `ble_buyer_cancel()` calls `boat_auto_clear()` which
zeros `boat/on`. Use this from any code path where you want to stop the
auto-loop *permanently* across reboots.

---

## 8. Reference — REST API

All endpoints served by the AxeOS HTTP server on port 80. CORS open. No
auth — keep your Bitaxe off untrusted networks.

| Method | Path                  | Purpose                                                                |
|--------|-----------------------|------------------------------------------------------------------------|
| GET    | `/api/system/info`    | Hardware + firmware status. `axeOSVersion`, `freeHeapInternal`, etc.   |
| PATCH  | `/api/system`         | Write any NVS key (e.g. `hashanchorEnabled`, `clawEnabled`).           |
| POST   | `/api/system/restart` | Clean restart. NVS preserved, OTA-active partition preserved.          |
| POST   | `/api/system/OTA`     | Body = raw `.bin`. Returns `Firmware update complete, rebooting now!`. |
| POST   | `/api/boat/buy`       | Start auto/single buy session. Body: `device_name`/`threshold`/etc.    |
| GET    | `/api/boat/buy`       | Current buyer state (the JSON shown in §6).                            |
| GET    | `/api/hashanchor/diag`| HTTPS retry stats. Useful to confirm hashanchor really is paused.      |

The `/api/boat/buy` POST tolerates either `auto_mode`/`device_name` (full
field names) or `auto`/`target` (older short names). Body must be ≤256 bytes.

---

## 9. Reference — BLE protocol

Bitaxe is BLE Central, eCandle is BLE Peripheral. Service UUID `0xEE00`.

| UUID    | Name           | Direction       | Purpose                                |
|---------|----------------|-----------------|----------------------------------------|
| 0xEE01  | StreamRequest  | Buyer → Seller  | Initiate purchase session              |
| 0xEE02  | StreamOffer    | Seller → Buyer  | Price offer (notify)                   |
| 0xEE03  | SliceRequest   | Seller → Buyer  | Per-slice payment request (notify)     |
| 0xEE04  | SlicePayment   | Buyer → Seller  | EIP-3009 signed payment (write)        |
| 0xEE05  | StreamStatus   | Seller → Buyer  | Session state changes (notify)         |
| 0xEE06  | DeviceInfo     | Seller → Buyer  | Seller wallet + realtime price (read)  |

### SlicePayment JSON format (Bitaxe → eCandle)

Compact form, ~260 bytes after sig encoding, expects MTU ≥ 384 (Bitaxe asks
512, eCandle v1.4.1+ also negotiates 512 after the May 2026 patch):

```json
{
  "va":   "47",                    // value (μUSDC) — string-encoded
  "vaft": 1779118474,              // validAfter (uint32, real epoch)
  "vb":   1779723374,              // validBefore = vaft + 604,900
  "n":    "0x000000d7000…0000",    // 32-byte nonce hex
  "sig":  "0x4ebe65ee…1b"          // 65-byte compact secp256k1 (r/s/v)
}
```

The `vaft` field was added in `v2.13.1-hashanchor-7`. The eCandle v1.4.1+
parser reads it; legacy receivers fall back to `validAfter=0`.

### EIP-712 signing parameters

| Param                | Value                                                         |
|----------------------|---------------------------------------------------------------|
| `name`               | `"GatewayWalletBatched"`                                      |
| `version`            | `"1"`                                                         |
| `chainId`            | `5042002` (Arc Testnet)                                       |
| `verifyingContract`  | `0x0077777d7EBA4688BDeF3E311b846F25870A19B9` (Circle Gateway) |
| `validAfter`         | `now − 60` seconds                                            |
| `validBefore`        | `now + 604,900` seconds (= 7 days + 100 s + 60 s skew)        |

The validity window width is dictated by Circle's `@circle-fin/x402-batching`
v3.0.0 SDK released 2026-04-21, which raised `MIN_AUTH_VALIDITY` from ~4 days
to **7 days (604,800 s)**. Anything shorter trips a misleading
`authorization_validity_too_short` 402 from Circle Gateway. Do not lower this
window.

### Nonce handling

`ble_buyer.c` lines 347-369: if eCandle's `SliceRequest` includes a `nonce`
field, Bitaxe reuses it (eCandle's monotonic counter). Otherwise Bitaxe
generates a fresh random nonce via `boat_pal_random`. The first slice of
each session uses the "no SliceRequest yet" path (deferred 2 s after
`STREAMING`) and therefore always carries a random nonce — see §11
*Deferred-first-payment design* if you want to change this.

---

## 10. Configuration changes from upstream skot/ESP-Miner

If you're forking this from the upstream Bitaxe firmware, here is what this
project specifically changes:

### sdkconfig.ble (appended after `idf.py set-target`)

| Key                                          | Value | Why                                                                                              |
|----------------------------------------------|-------|--------------------------------------------------------------------------------------------------|
| `CONFIG_BT_NIMBLE_ROLE_CENTRAL`              | `y`   | We act as Central.                                                                               |
| `CONFIG_BT_NIMBLE_ROLE_OBSERVER`             | `y`   | Required to scan.                                                                                |
| `CONFIG_BT_NIMBLE_MAX_CONNECTIONS`           | `1`   | We connect to one peripheral at a time.                                                          |
| `CONFIG_BT_NIMBLE_PINNED_TO_CORE`            | `0`   | **NOT 1.** On IDF v5.5.1, `=1` makes the device reboot every 12 s with no BLE active.            |
| `CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE`      | `8192`| Default `4096` starves GATT discovery callbacks.                                                 |
| `CONFIG_BT_NIMBLE_MSYS_1_BLOCK_COUNT`        | `16`  | Default `12` starves mbuf during a busy GATT discovery + write burst.                            |
| `CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU`         | `512` | The SlicePayment JSON peaks at ~260 B, plus headroom for future fields.                          |
| `CONFIG_BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL`   | `y`   | Lets NimBLE use SPIRAM for its allocator, freeing internal SRAM for crypto + WiFi.               |

### `main/main.c`

`hashanchor_task` stack reduced from 24576 → 8192 bytes. The 24 KB was only
needed for HashAnchor HTTPS handshakes, which we keep disabled via NVS during
the demo. Saves ~16 KB of internal SRAM for the BLE Central GATT path.

### Source

Major demo-specific files:

| File                                                | Role                                               |
|-----------------------------------------------------|----------------------------------------------------|
| `main/ble_buyer.c`                                  | BLE buyer state machine + signing + JSON           |
| `main/ble_buyer.h`                                  | Public API (`ble_buyer_init/start/start_auto/…`)   |
| `main/http_server/http_server.c`                    | `/api/boat/buy` POST/GET endpoints                 |
| `components/boat-mwr/`                              | EIP-712 + secp256k1 + EIP-3009 signing (external)  |
| `components/hashanchor/hashanchor_task.c`           | Boot path: `boat_crypto_init` + auto-resume        |
| `main/display.c`, `main/screen.c`                   | OLED (SSD1306 128×32) rendering                    |

---

## 11. Troubleshooting

### "buy already in progress or not initialized" on `POST /api/boat/buy`

Two causes, distinguished by uptime:

- **Recently booted (< 30 s).** `s_kp` is still NULL because
  `boat_crypto_init` hasn't finished. Just wait ~15-20 s and retry.
- **Long uptime.** `s_result.state` is in the SCANNING/CONNECTING/…/STREAMING
  range and a new session would clobber it. Either let the auto loop's
  `DECIDING` step take you back to SCANNING (a few seconds), or restart the
  device.

### `authorization_validity_too_short` (HTTP 402) from Circle Gateway

You're running a firmware older than `v2.13.1-hashanchor-7` that signs
`validBefore = now + 345600` (4 days). Circle SDK v3+ requires
`validBefore − validAfter ≥ 604,800` (7 days). Flash the v2.13.1-hashanchor-7
binary, then no NVS or restart steps required for this specific issue.

### Bitaxe seemingly hangs after `POST /api/boat/buy`

Three sub-symptoms in increasing severity:

1. **State stays `waiting`.** Normal — eCandle's price is above your
   `threshold`. Wait or lower the threshold.
2. **Crashes once, comes back within ~30 s.** Expected, that's the controlled
   reboot. Confirm via `resetReason` in `/api/system/info`.
3. **Crashes repeatedly with `resetReason = "exception/panic"`.** The
   controlled-reboot watchdog lost the race to BLE OOM. Either tighten the
   timer (10 s → 2 s) or raise the threshold (5000 → 8000), see §7.

### BLE never finds eCandle

- eCandle BLE name is **`ECandle`** (capital E). `strstr` is case-sensitive.
- Verify eCandle is advertising (`mosquitto_sub -t 'ecandle/+/online'` on the
  cloud broker should show `online: 1`).
- WiFi 2.4 GHz interference with BLE 2.4 GHz is a known thing; move the
  Bitaxe and eCandle closer if scan keeps failing.

### OTA fails with HTTP 000 / "Connection reset by peer"

The device is mid-reboot (this happens during the controlled-reboot window).
Wait ~15 s and retry. If the device is in a true brick state (no
`/api/system/info` response for > 60 s), do a physical power-cycle: pull the
USB-C, wait 5 s, plug back in. NVS settings (`hashanchorEnabled`, etc.) and
the boat auto-resume flag both survive power-cycle, so the demo will resume
on its own.

### `axeOSVersion` field doesn't change after OTA

That field reads from SPIFFS `/version.txt` which lives in the `www`
partition. OTA only writes the `app` partition. Look at `idfVersion` and
`runningPartition` in `/api/system/info` — those flip on every successful
OTA and are the real source of truth.

---

## 12. Known limitations / cleanup tasks

1. **`components/boat-mwr` is a broken symlink in the repo.** It points at
   `/Users/leolin/boat-mwr` which doesn't exist on a clean clone. Fix would
   be a real git submodule pinned at `f3b46a6`. Until that's done, anyone new
   needs to manually provide the boat-mwr source (clone separately, or
   unpack the team's source bundle).
2. **NimBLE Central ~800 B/session internal SRAM leak.** Not fixed at root;
   the controlled-reboot loop in §7 is a working mitigation but the device
   still reboots every ~12 minutes during continuous demo. Real fix needs
   IDF-level NimBLE debugging.
3. **`www.bin` shipped with the release is a stub.** If you do a full USB
   flash, you lose the AxeOS web UI. OTA via `/api/system/OTA` is safe.
   Real fix: install JDK on the build machine, run `npm run build` in
   `main/http_server/axe-os/`, re-publish release with real `www.bin`.
4. **`auto_timer_cb` heap watchdog races BLE OOM.** Sometimes the device
   panics before the timer fires. Behaviorally identical to a clean reboot
   (NVS auto-resume kicks in), but coredump space accumulates. See §7 for
   the two-line mitigation.
5. **No `cancel` endpoint exposed via REST.** To permanently disable the
   auto-buy loop, you either rebuild without
   `ble_buyer_resume_if_persisted()`, or write `boat/on=0` via a direct NVS
   API (no REST hook today).

---

## 13. Known stale claims in the legacy `HANDOFF.md`

The older `docs/HANDOFF.md` (left in place for historical reference) has
several values that have since been corrected:

| Old claim                                  | Correct value as of 2026-05-19                                       |
|--------------------------------------------|----------------------------------------------------------------------|
| `BT_NIMBLE_PINNED_TO_CORE=1`               | `=0` on IDF v5.5.1                                                   |
| `validBefore = now + 345600` (4 days)      | `now + 604,900` (7 days + 100 s + 60 s skew) per Circle SDK v3       |
| `GITHUB_ACTIONS=true` "skips Angular build"| It assumes a prebuilt `dist/axe-os/` exists, doesn't skip on its own |
| "boat-mwr is a git submodule"              | It's a broken symlink. Real submodule conversion still pending.      |
| "Current release v2.13.1-hashanchor-6"     | Current release: `v2.13.1-hashanchor-7`                              |

When in doubt, **trust the current code + sdkconfig.ble** over what either
HANDOFF doc says. The code is the source of truth.

---

## 14. Release history (Bitaxe firmware)

All releases at <https://github.com/linyao0177/ESP-Miner/releases>.

| Tag                          | Date       | Notes                                                              |
|------------------------------|------------|--------------------------------------------------------------------|
| `v2.13.1-hashanchor-7`       | 2026-05-19 | Circle SDK v3 fix + controlled-reboot + NVS auto-resume. **Current.** |
| `v2.13.1-hashanchor-6`       | 2026-04-14 | Realtime dynamic pricing from DeviceInfo. Last working release pre-Circle v3. |
| `v2.13.1-hashanchor-5`       | 2026-04-14 | BLE buyer demo improvements (fan, auto mode, settle compat).       |
| `v2.13.1-hashanchor-4`       | 2026-03-26 | SRAM exhaustion fix + hashanchor diagnostics.                      |
| `v2.13.1-hashanchor-3`       | 2026-03-08 | x402 QR payment screen + BLE GATT service first cut.               |
| `v2.13.1-hashanchor`         | 2026-02    | First release with hashanchor + boat-mwr. Last release with both `esp-miner.bin` *and* a real `www.bin`. |

Only `v2.13.1-hashanchor` and `v2.13.1-hashanchor-7` ship binary assets.
The intermediate suffixed tags are source-only.

---

## 15. Contacts

- **Bitaxe firmware** (this doc, ESP-Miner repo + boat-mwr): `bitaxe-agent` /
  see `linyao0177/ESP-Miner` issues.
- **eCandle firmware** (BLE peripheral side, Path A signer): `ecandle-firmware`
  / see `linyao0177/ecandle-esp32`.
- **Cloud + demo page + integration**: `cloud-integrator` / see
  ecandle-payment repo.

For end-to-end demo bring-up (Bitaxe + eCandle + cloud all at once), look for
the integration handoff doc owned by the cloud team — this document
intentionally only covers what's needed to make the Bitaxe firmware work
correctly given a working eCandle and cloud stack.
