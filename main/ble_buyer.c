#include "ble_buyer.h"

#ifdef CONFIG_BT_NIMBLE_ROLE_CENTRAL

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "boat_crypto.h"
#include "boat_nano.h"
#include "boat_mpp.h"
#include "boat_pay.h"
#include "boat_pal.h"
#include "boat_solana.h"        /* Solana x402: boat_sol_x402_field_verify + _fields_t,
                                 * boat_sol_address, boat_base58_{encode,decode},
                                 * boat_sol_derive_ata, BOAT_SOL_X402_OFF_* (boat-mwr
                                 * feat/solana-x402-buyer). boat_ed25519_sign /
                                 * boat_crypto_init are in boat_crypto.h (above). */
#include "mbedtls/base64.h"     /* mbedtls_base64_decode — decode canonical message M */
#include "mbedtls/sha256.h"     /* mbedtls_sha256 — msg_ref = SHA256(M)[:8] */
#include "hashanchor.h"
#include "display.h"
#include "nvs_config.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"

static const char *TAG = "ble_buyer";

/* ---- eCandle GATT UUIDs (0xEE00 service) ---- */
#define ECANDLE_SVC          0xEE00
#define CHR_STREAM_REQUEST   0xEE01  /* Write: initiate purchase */
#define CHR_STREAM_OFFER     0xEE02  /* Notify: seller price offer */
#define CHR_SLICE_REQUEST    0xEE03  /* Notify: per-slice payment request */
#define CHR_SLICE_PAYMENT    0xEE04  /* Write: signed EIP-3009 */
#define CHR_STREAM_STATUS    0xEE05  /* Notify: session status */
#define CHR_DEVICE_INFO      0xEE06  /* Read: seller info + wallet */

/* Arc Testnet USDC contract (for reference in paymentRequirements) */
static const uint8_t USDC_ARC[20] __attribute__((unused)) = {
    0x36, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};
/* Circle Gateway contract (used by hashanchor attestation settle, not BLE energy) */
static const uint8_t GATEWAY_ARC[20] __attribute__((unused)) = {
    0x00, 0x77, 0x77, 0x7d, 0x7E, 0xBA, 0x46, 0x88, 0xBD, 0xeF,
    0x3E, 0x31, 0x1b, 0x84, 0x6F, 0x25, 0x87, 0x0A, 0x19, 0xB9
};
#define CHAIN_ID        5042002
/* Circle Gateway batch settle (Arc USDC doesn't support EIP-3009 directly) */
#define DOMAIN_NAME     "GatewayWalletBatched"
#define DOMAIN_VERSION  "1"

/* ---- Config ---- */
#define DEFAULT_THRESHOLD       60   /* $0.000060/slice = ~$0.06/kWh */
#define SCAN_DURATION_MS      5000   /* 5s per scan cycle */
#define RESCAN_DELAY_MS       5000   /* wait 5s between scans when waiting */

/* ---- State ---- */
static const boat_keypair_t *s_kp = NULL;
static ble_buyer_result_t s_result;
static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static char s_target_name[32] = {0};
static int s_target_found = 0;
static uint32_t s_max_slices = 24;
static uint32_t s_slice_seconds = 10;
static uint16_t s_adv_price = 0;    /* price from advertising data */
static uint8_t  s_adv_avail = 0;    /* available Wh from advertising */
static uint8_t  s_adv_state = 0xFF; /* seller state from advertising */
static TimerHandle_t s_auto_timer = NULL; /* auto mode watchdog timer */

/* Discovered characteristic value handles */
static uint16_t h_stream_request = 0;
static uint16_t h_stream_offer = 0;
static uint16_t h_slice_request = 0;
static uint16_t h_slice_payment = 0;
static uint16_t h_stream_status = 0;
static uint16_t h_device_info = 0;

/* CCCD descriptor handles (discovered dynamically) */
static uint16_t h_cccd_offer = 0;
static uint16_t h_cccd_slice_req = 0;
static uint16_t h_cccd_status = 0;

/* Service handle range for descriptor discovery */
static uint16_t s_svc_end_handle = 0;

/* Seller address in binary */
static uint8_t s_seller_addr[20] = {0};

/* ---- MPP / Tempo rail (TIP-1034 streaming voucher) ----
 * Additive: selected per-offer by `rail=="mpp-tempo"`. When inactive the
 * legacy Circle EIP-3009 path is used unchanged. */
static int      s_rail_mpp = 0;             /* 1 if current offer is mpp-tempo */
static uint8_t  s_channel_id[32] = {0};     /* StreamChannel id (from offer.extra) */
static char     s_channel_id_hex[67] = {0}; /* "0x"+64 hex, for change-detect + wrapper */
static int      s_have_channel = 0;         /* 1 once a channelId has been received */
static uint64_t s_cumulative = 0;           /* running cumulative µUSDC for current channel */
static int      s_buy_paused = 0;           /* path B: connected but skipping (price > threshold) */
static uint64_t s_last_slice_price = 0;     /* µUSDC actually paid for the last signed slice (OLED MINING price, fixed per slice) */

/* ---- Solana x402 rail (per-slice SPL TransferChecked, no channel) ----
 * Additive: selected by rail=="solana-x402". Architecture (1a, wire-contract
 * §2 + cloud/solana-canonical-m-spec.md): cloud builds the canonical 3-ix
 * message M ([ComputeBudget, TransferChecked, Memo-nonce]) and forwards it
 * opaque over 0xEE03. The device field-verifies the payment fields (amount /
 * mint / payTo-ATA / owner) against the offer, ed25519-signs M, and returns
 * ONLY the 64-byte signature (base58) over 0xEE04 — the full tx never crosses
 * BLE (it would overflow MTU 512). cloud inserts the sig + submits to PayAI.
 *
 * The buyer's ed25519 pubkey (= owner account in M) cannot be recovered from a
 * signature, so it is sent explicitly: the first 0xEE01 START of each
 * connection carries it (byte[0]=cmd, byte[1..]=base58 pubkey); 003 relays it
 * to cloud so M can be built. Because that pubkey must reach cloud BEFORE the
 * params-offer (cloud gates M-build on it), the device must know rail=solana
 * at connect time — so the rail is configured at start (s_rail_solana_cfg),
 * not discovered from the offer. The per-offer parse re-affirms it. */
static int      s_rail_solana_cfg = 0;      /* 1 if started in solana-x402 mode (config) */
static int      s_rail_solana = 0;          /* 1 if current offer is solana-x402 */
static uint8_t  s_sol_mint[32] = {0};       /* USDC mint (offer.asset/mint, base58-decoded) */
static uint8_t  s_sol_pay_to[32] = {0};     /* seller owner pubkey (offer.payTo, base58-decoded) */
static int      s_sol_have_params = 0;      /* 1 once mint+payTo decoded for this session */
static int      s_sol_pubkey_sent = 0;      /* per-connection: buyer pubkey sent on first START */
/* Remote diagnostics (exposed via /api/boat/buy) — pin where the solana slice
 * path stops without serial access. sol_step: 1=entered 2=past-pause 3=parsed
 * msg_b64 4=decoded-M 5=past-verify 6=signed 7=written; negatives = failed at:
 * -1 no-params -2 paused -3 msg_b64-parse -4 base64-decode -5 amount>thr
 * -6 field-verify-REJECT -7 ed25519-sign -8 BLE-write. sol_ee03 = count of
 * 0xEE03 SliceRequests that reached the solana handler. */
static uint32_t s_sol_ee03 = 0;
static int      s_sol_step = 0;
static int      s_sol_verify_ret = 0;       /* last boat_sol_x402_field_verify return code */
static int      s_sol_last_len = 0;         /* byte length of the last 0xEE03 slice_json received */
static int      s_sol_pat_found = -1;       /* 1 if "msg_b64":" pattern found in last 0xEE03, else 0 */

/* Forward decls */
static int gap_event(struct ble_gap_event *event, void *arg);
static void oled_update(void);

/*
 * Auto mode watchdog: fires every 10 seconds.
 * If auto_mode is on but state is stuck (COMPLETE/ERROR/IDLE), restart scan.
 * This makes the auto loop bulletproof against missed BLE events / race conditions.
 */
static void auto_timer_cb(TimerHandle_t t)
{
    if (!s_result.auto_mode) {
        xTimerStop(s_auto_timer, 0);
        return;
    }

    /* Demo stability: NimBLE Central reconnect leaks ~800B internal SRAM per
     * session. When free internal heap drops below 5 KB, do a controlled
     * reboot — NVS-persisted auto params let demo resume automatically after
     * ~8s. Without this, the device hard-crashes after ~12 minutes of demo. */
    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    if (free_internal < 5000) {
        ESP_LOGW("ble_buyer", "Heap low (%u B internal), restarting for demo continuity",
                 (unsigned)free_internal);
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
    }

    if (s_result.state == BLE_BUYER_COMPLETE ||
        s_result.state == BLE_BUYER_ERROR ||
        s_result.state == BLE_BUYER_IDLE) {
        ESP_LOGI("ble_buyer", "Auto watchdog: state=%d, restarting scan", (int)s_result.state);
        s_result.error[0] = '\0';
        s_target_found = 0;
        s_result.slices_paid = 0;
        s_result.state = BLE_BUYER_SCANNING;
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        oled_update();
        ble_gap_disc_cancel();
        ble_gap_adv_stop();
        uint8_t at;
        ble_hs_id_infer_auto(0, &at);
        struct ble_gap_disc_params p = { .filter_duplicates = 0, .passive = 0 };
        int rc = ble_gap_disc(at, 15000, &p, gap_event, NULL);
        if (rc != 0) {
            ESP_LOGW("ble_buyer", "Auto watchdog: ble_gap_disc failed: %d", rc);
        }
    }
}

/* ---- OLED display helper ---- */
static void oled_update(void)
{
    char l1[48], l2[48], l3[48];

    /* $/kWh = (price_uslice / 1e6) / 0.0000417 — same constant as the demo page
     * (which uses the voucher delta_micro), so OLED and page agree byte-for-byte. */
    double price_kwh = (double)s_result.price_per_slice / 1000000.0 / 0.0000417;
    /* MPP channel cumulative (USDC) — the core MPP story line; falls back to the
     * session total for the legacy/Circle rail. */
    double cum_usd = (double)(s_rail_mpp ? s_cumulative : s_result.total_paid) / 1000000.0;
    /* MINING price = the price actually paid for the last slice (fixed until the
     * next slice), NOT the 2s live quote — so a given Slice #N never shows a
     * shifting price. Falls back to the live quote before the window's 1st slice. */
    double slice_kwh = (double)(s_last_slice_price ? s_last_slice_price
                                : s_result.price_per_slice) / 1000000.0 / 0.0000417;
    l3[0] = '\0';

    switch (s_result.state) {
    case BLE_BUYER_SCANNING:
        snprintf(l1, 48, "Scanning...");
        snprintf(l2, 48, "Max $%.2f/kWh", (double)s_result.threshold * 24.0 / 1000.0);
        break;
    case BLE_BUYER_WAITING:
        snprintf(l1, 48, "%s", s_result.seller_name[0] ? s_result.seller_name : "ECandle");
        if (s_adv_price > 0 && s_adv_price <= s_result.threshold)
            snprintf(l2, 48, "Seller busy");
        else
            snprintf(l2, 48, "$%.2f/kWh TOO HIGH", price_kwh);
        break;
    case BLE_BUYER_CONNECTING:
    case BLE_BUYER_DISCOVERING:
    case BLE_BUYER_READING_INFO:
    case BLE_BUYER_NEGOTIATING:
        snprintf(l1, 48, "Connecting...");
        snprintf(l2, 48, "$%.2f/kWh", price_kwh);
        break;
    case BLE_BUYER_STREAMING:
        if (s_buy_paused) {
            /* Path B: connected but skipping (price too high) — no reconnect,
             * just the text flips. slice# is 0 this window until price drops. */
            snprintf(l1, 48, "%s", s_result.seller_name[0] ? s_result.seller_name : "ECandle");
            snprintf(l2, 48, "$%.2f/kWh TOO HIGH", price_kwh);
            snprintf(l3, 48, "Cum $%.6f", cum_usd);
        } else {
            snprintf(l1, 48, "MINING $%.2f/kWh", slice_kwh);
            /* slices_paid is 0 for the first ~5s of a buying window (resumed, no
             * slice signed yet) — show "Buying..." instead of a "Slice #0" that
             * has no matching voucher on the page. First voucher → "Slice #1". */
            if (s_result.slices_paid > 0)
                snprintf(l2, 48, "Slice #%lu", (unsigned long)s_result.slices_paid);
            else
                snprintf(l2, 48, "Buying...");
            snprintf(l3, 48, "Cum $%.6f", cum_usd);
        }
        break;
    case BLE_BUYER_DECIDING:
        snprintf(l1, 48, "Cum $%.6f", cum_usd);
        snprintf(l2, 48, "Checking price...");
        break;
    case BLE_BUYER_COMPLETE:
        snprintf(l1, 48, "Stopped");
        snprintf(l2, 48, "Cum $%.6f", cum_usd);
        break;
    default:
        snprintf(l1, 48, "BLE Energy Buy");
        snprintf(l2, 48, "Idle");
    }

    screen_ble_buy_update(l1, l2, l3[0] ? l3 : NULL);
}

/* ---- JSON helpers ---- */

static int jget(const char *json, const char *key, char *out, size_t max)
{
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(json, pat);
    if (p) {
        p += strlen(pat);
        const char *e = strchr(p, '"');
        if (!e) return -1;
        size_t len = (size_t)(e - p) < max - 1 ? (size_t)(e - p) : max - 1;
        memcpy(out, p, len);
        out[len] = '\0';
        return 0;
    }
    /* Try numeric */
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    p = strstr(json, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ') p++;
    size_t i = 0;
    while (*p && *p != ',' && *p != '}' && i < max - 1)
        out[i++] = *p++;
    out[i] = '\0';
    return 0;
}

static uint64_t jget_u64(const char *json, const char *key)
{
    char buf[32] = {0};
    if (jget(json, key, buf, sizeof(buf)) < 0) return 0;
    uint64_t v = 0;
    /* Handle both "42" (string) and 42 (number), also "0.000042" */
    const char *p = buf;
    if (*p == '"') p++;
    /* Check for decimal format like "0.000042" */
    const char *dot = strchr(p, '.');
    if (dot) {
        /* Parse as float * 10^6 (USDC 6 decimals) */
        double fv = strtod(p, NULL);
        v = (uint64_t)(fv * 1000000.0 + 0.5);
    } else {
        while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
    }
    return v;
}

/* ---- Build auth JSON for SlicePayment ---- */

static int auth_to_json(const boat_nano_auth_t *a, char *out, size_t max)
{
    char from_h[43], to_h[43], nonce_h[67], r_h[67], s_h[67];
    snprintf(from_h, 43, "0x"); boat_bytes_to_hex(a->from, 20, from_h + 2);
    snprintf(to_h, 43, "0x");   boat_bytes_to_hex(a->to, 20, to_h + 2);
    snprintf(nonce_h, 67, "0x"); boat_bytes_to_hex(a->nonce, 32, nonce_h + 2);
    snprintf(r_h, 67, "0x");    boat_bytes_to_hex(a->r, 32, r_h + 2);
    snprintf(s_h, 67, "0x");    boat_bytes_to_hex(a->s, 32, s_h + 2);

    /* Compact signature: 0x + r(64) + s(64) + v(2) = 132 hex chars */
    char sig_h[135];
    memcpy(sig_h, "0x", 2);
    boat_bytes_to_hex(a->r, 32, sig_h + 2);
    boat_bytes_to_hex(a->s, 32, sig_h + 66);
    snprintf(sig_h + 130, 5, "%02x", (unsigned)a->v);

    /* Decimal value */
    uint64_t val_dec = 0;
    for (int i = 24; i < 32; i++)
        val_dec = (val_dec << 8) | a->value[i];

    /* Minimal JSON: omit from/to (eCandle knows both from session).
     * `va` = value (amount, μUSDC), `vaft` = validAfter (used in EIP-712 hash).
     * Hits ~260 bytes — close to MTU 256 limit; if write truncates, MTU needs
     * to be re-negotiated higher between buyer and seller. */
    return snprintf(out, max,
        "{\"va\":\"%" PRIu64 "\",\"vaft\":%" PRIu32 ",\"vb\":%" PRIu32 ","
        "\"n\":\"%s\",\"sig\":\"%s\"}",
        val_dec, a->valid_after, a->valid_before, nonce_h, sig_h);
}

/* ---- Forward declarations ---- */
static void sign_and_send_slice(const char *slice_json);
static void start_mining(void);
static void stop_mining(void);
static void deferred_first_payment(void *arg1, uint32_t arg2);
static int on_info_read(uint16_t conn, const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr, void *arg);
static int on_verify_debug_read(uint16_t conn, const struct ble_gatt_error *error,
                                 struct ble_gatt_attr *attr, void *arg);
static void send_stream_request(void);

/* ---- BM1370 control via localhost HTTP PATCH ---- */

static void axeos_patch(const char *body)
{
    esp_http_client_config_t cfg = {
        .url = "http://localhost/api/system",
        .method = HTTP_METHOD_PATCH,
        .timeout_ms = 5000,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return;
    esp_http_client_set_header(c, "Content-Type", "application/json");
    esp_http_client_set_post_field(c, body, strlen(body));
    esp_err_t err = esp_http_client_perform(c);
    int status = esp_http_client_get_status_code(c);
    ESP_LOGI(TAG, "AxeOS PATCH: %d (err=%d)", status, err);
    esp_http_client_cleanup(c);
}

static void start_mining(void)
{
    if (s_result.mining_active) return;
    s_result.mining_active = 1;
    ESP_LOGI(TAG, "BM1370: START mining + fan ON");

    nvs_config_set_u16(NVS_CONFIG_ASIC_FREQUENCY, 490);
    nvs_config_set_bool(NVS_CONFIG_AUTO_FAN_SPEED, true);
    axeos_patch("{\"frequency\":490,\"autofanspeed\":1,\"fanspeed\":100}");
}

static void stop_mining(void)
{
    if (!s_result.mining_active) return;
    s_result.mining_active = 0;
    ESP_LOGI(TAG, "BM1370: STOP mining + fan OFF");

    nvs_config_set_u16(NVS_CONFIG_ASIC_FREQUENCY, 0);
    nvs_config_set_bool(NVS_CONFIG_AUTO_FAN_SPEED, false);
    nvs_config_set_u16(NVS_CONFIG_MANUAL_FAN_SPEED, 0);
    axeos_patch("{\"frequency\":0,\"autofanspeed\":0,\"fanspeed\":0}");
}

/* ---- Path B: pause/resume the stream in place (no BLE disconnect) ----
 * When the live price rises above threshold we send a 1-byte STOP (0x00) on
 * 0xEE01 — 003 stops billing (no more 0xEE03) but keeps the BLE link up — and
 * stop the miner. When the price drops back we send a RESUME (byte != 0x00;
 * 0x02) — 003 resumes 5s SliceRequests — and restart the miner. Staying on one
 * connection removes the scan/connect churn (OLED never falls back to SCANNING,
 * fan toggles cleanly) and makes the per-buying-window slice# meaningful. The
 * channel cumulative is untouched across pauses. */
static void mpp_pause(void)
{
    if (s_buy_paused) return;
    uint8_t stop = 0x00;
    if (s_conn != BLE_HS_CONN_HANDLE_NONE && h_stream_request)
        ble_gattc_write_no_rsp_flat(s_conn, h_stream_request, &stop, 1);
    s_buy_paused = 1;
    s_result.slices_paid = 0;        /* buying window ended; next window restarts at 1 */
    stop_mining();
    oled_update();
    ESP_LOGI(TAG, "Path B PAUSE: price %" PRIu64 " > thr %" PRIu64,
             s_result.price_per_slice, s_result.threshold);
}

static void mpp_resume(void)
{
    if (!s_buy_paused) return;
    uint8_t go = 0x02;               /* any non-zero byte = RESUME (003 streaming_start) */
    if (s_conn != BLE_HS_CONN_HANDLE_NONE && h_stream_request)
        ble_gattc_write_no_rsp_flat(s_conn, h_stream_request, &go, 1);
    s_buy_paused = 0;
    s_result.slices_paid = 0;        /* new buying window: slice# counts from 1 */
    start_mining();
    oled_update();
    ESP_LOGI(TAG, "Path B RESUME: price %" PRIu64 " <= thr %" PRIu64,
             s_result.price_per_slice, s_result.threshold);
}

/* Resume hashanchor when BLE session ends (any reason) */
static void session_ended(void)
{
    hashanchor_set_paused(0);
    ESP_LOGI(TAG, "Hashanchor resumed");
    oled_update();
}

/* ---- MPP cumulative persistence (survives controlled reboots) ----
 * This firmware does a controlled reboot when internal heap drops below 5 KB
 * (see auto_timer_cb). The StreamChannel is long-lived across sessions/reboots,
 * so cumulativeAmount must NOT reset to 0 on boot — a voucher below the
 * facilitator's per-channel monotonic high-water would be rejected. We persist
 * {channelId, cumulative} in NVS ("boat" namespace) after each slice and restore
 * it when the next offer carries the same channelId. */
static void mpp_cum_save(void)
{
    nvs_handle_t h;
    if (nvs_open("boat", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "mpp_ch", s_channel_id_hex);
    nvs_set_u64(h, "mpp_cum", s_cumulative);
    nvs_commit(h);
    nvs_close(h);
}

/* Return persisted cumulative for `ch_hex`, or 0 if none / different channel. */
static uint64_t mpp_cum_load(const char *ch_hex)
{
    nvs_handle_t h;
    if (nvs_open("boat", NVS_READONLY, &h) != ESP_OK) return 0;
    char saved[67] = {0};
    size_t sl = sizeof(saved);
    uint64_t cum = 0;
    if (nvs_get_str(h, "mpp_ch", saved, &sl) == ESP_OK &&
        strcmp(saved, ch_hex) == 0) {
        nvs_get_u64(h, "mpp_cum", &cum);
    }
    nvs_close(h);
    return cum;
}

/* ---- MPP/Tempo: sign cumulative StreamVoucher and write wrapper ----
 * Wire wrapper (wire-contract §3): the seller forwards this byte-for-byte to
 * MQTT, so field names/shape must match exactly. */
static void sign_and_send_slice_mpp(const char *slice_json)
{
    if (!s_have_channel) {
        ESP_LOGW(TAG, "MPP slice without channelId — offer missing extra.channelId");
        snprintf(s_result.error, sizeof(s_result.error), "mpp: no channelId");
        return;
    }

    /* Single price source = offer.amount (mirrored into price_per_slice). The
     * MPP 0xEE03 SliceRequest carries no independent price (pure trigger). */
    uint64_t delta_micro = s_result.price_per_slice;

    /* Path B mid-stream guard: price too high → pause in place (no disconnect),
     * don't sign. The offer handler normally pauses first, but the price can
     * rise between the last offer and this 0xEE03 trigger — guard here too. */
    if (s_result.auto_mode && delta_micro > s_result.threshold) {
        mpp_pause();
        return;
    }
    if (s_buy_paused) return;   /* paused: ignore any stray 0xEE03 */

    /* Per-buying-window slice#: 1-based, restarts at 1 on each RESUME
     * (slices_paid is zeroed on pause/resume). cum stays monotonic per channel. */
    uint32_t slice_id = s_result.slices_paid + 1;
    (void)slice_json;           /* 003's 0xEE03 carries no independent slice_id */

    /* Accumulate: cumulativeAmount is monotonic per channel. */
    s_cumulative += delta_micro;

    /* EIP-712 uint96 encoding: 12-byte big-endian. uint64 cumulative is ample
     * for the demo (uint96 max ~7.9e28 µUSDC); high 4 bytes stay zero. */
    uint8_t cum12[12] = {0};
    for (int i = 0; i < 8; i++)
        cum12[11 - i] = (uint8_t)(s_cumulative >> (i * 8));

    uint8_t sig[65];
    boat_err_t err = boat_mpp_sign(s_kp, s_channel_id, cum12, sig);
    if (err != BOAT_OK) {
        ESP_LOGE(TAG, "boat_mpp_sign failed: %d", err);
        snprintf(s_result.error, sizeof(s_result.error), "mpp sign: %d", err);
        s_result.state = BLE_BUYER_ERROR;
        s_cumulative -= delta_micro; /* roll back: voucher not emitted */
        return;
    }

    /* Compact signature hex: 0x + r(64) + s(64) + v(2) */
    char sig_h[135];
    memcpy(sig_h, "0x", 2);
    boat_bytes_to_hex(sig, 64, sig_h + 2);
    snprintf(sig_h + 130, 5, "%02x", (unsigned)sig[64]);

    static char pay_json[400];
    int len = snprintf(pay_json, sizeof(pay_json),
        "{\"rail\":\"mpp-tempo\",\"channelId\":\"%s\","
        "\"cumulativeAmount\":\"%" PRIu64 "\",\"sig\":\"%s\","
        "\"slice_id\":%" PRIu32 ",\"delta_micro\":%" PRIu64 "}",
        s_channel_id_hex, s_cumulative, sig_h, slice_id, delta_micro);

    ESP_LOGI(TAG, "MPP voucher slice #%" PRIu32 " cum=%" PRIu64 " (%d bytes)",
             s_result.slices_paid + 1, s_cumulative, len);

    s_result.last_write_len = len;
    int rc = ble_gattc_write_flat(s_conn, h_slice_payment,
                                   pay_json, (uint16_t)len, NULL, NULL);
    s_result.last_write_rc = rc;
    if (rc != 0) {
        ESP_LOGE(TAG, "MPP BLE write failed: %d (len=%d)", rc, len);
        snprintf(s_result.error, sizeof(s_result.error), "write:%d len=%d", rc, len);
        s_result.state = BLE_BUYER_ERROR;
        s_cumulative -= delta_micro; /* roll back: voucher not delivered */
        return;
    }

    /* Persist after a successful write so a reboot resumes at-or-above the
     * facilitator high-water (accumulative vouchers are idempotent). */
    mpp_cum_save();

    s_result.slices_paid++;
    s_result.total_paid += delta_micro;
    s_last_slice_price = delta_micro;  /* OLED MINING shows this slice's paid price,
                                        * fixed until the next slice (not the 2s live quote). */
    oled_update();
    ESP_LOGI(TAG, "MPP window slice #%" PRIu32 " paid, cum=%" PRIu64,
             s_result.slices_paid, s_cumulative);
    /* Path B: continuous buy — no max_slices cap, no energy-reserve early-stop.
     * Buying only stops when the price rises above threshold (mpp_pause). */
}

/* ---- Solana x402: field-verify the cloud-built message M, ed25519-sign it,
 * and return only the signature (wire-contract §2, spec §6). 0xEE03 carries
 * M opaque as {"slice_id":N,"msg_b64":"<base64 canonical 3-ix M>"}; 0xEE04
 * returns {rail,slice_id,amount,sig(base58),msg_ref}. The device NEVER builds
 * the tx and NEVER transmits it (it would overflow MTU 512) — cloud assembles
 * the tx from M + this sig and submits to PayAI. */
static void sign_and_send_slice_solana(const char *slice_json)
{
    s_sol_ee03++;                   /* a 0xEE03 reached the solana handler */
    s_sol_step = 1;
    s_sol_last_len = slice_json ? (int)strlen(slice_json) : -1;
    s_sol_pat_found = slice_json && strstr(slice_json, "\"msg_b64\":\"") ? 1 : 0;
    if (!s_sol_have_params) {
        ESP_LOGW(TAG, "solana slice without params (mint/payTo) — offer incomplete");
        snprintf(s_result.error, sizeof(s_result.error), "sol: no params");
        s_sol_step = -1;
        return;
    }

    /* Path B mid-stream visual/fan guard: if the LIVE offer price (003's 2s
     * tariff) rose above threshold between the offer and this 0xEE03, pause in
     * place (stop mining, TOO HIGH). NOTE: the actual SIGNED amount = M.amount
     * (read after decode below), NOT this async offer tariff — the offer price
     * only drives the buy/stop visual + fan, not the signed value. (Comparing
     * M.amount == a 2s-stale offer tick caused silent field-verify rejects.) */
    if (s_result.auto_mode && s_result.price_per_slice > s_result.threshold) {
        s_sol_step = -2;
        mpp_pause();                /* path B is rail-neutral: 1-byte STOP on 0xEE01 */
        return;
    }
    if (s_buy_paused) { s_sol_step = -2; return; }  /* paused: ignore stray 0xEE03 */
    s_sol_step = 2;

    /* 003's per-slice counter — echoed back so cloud reconciles accounting.
     * (The OLED keeps its own per-window slices_paid; these are decoupled.) */
    uint32_t slice_id = 0;
    {
        char idbuf[20] = {0};
        jget(slice_json, "slice_id", idbuf, sizeof(idbuf));
        slice_id = (uint32_t)strtoul(idbuf, NULL, 10);
    }

    /* Extract + base64-decode the canonical message M (cloud-built, opaque). */
    static char m_b64[640];
    /* jget returns 0 on success (NOT non-zero) — check != 0 for failure.
     * (The earlier `!jget(...)` was inverted: it treated success(0) as failure,
     * so every slice silently returned here at step -3. Same 0=success gotcha
     * as boat_base58_encode.) */
    if (jget(slice_json, "msg_b64", m_b64, sizeof(m_b64)) != 0 || !m_b64[0]) {
        ESP_LOGW(TAG, "solana 0xEE03 missing msg_b64");
        s_sol_step = -3;
        return;
    }
    s_sol_step = 3;
    static uint8_t M[400];          /* canonical 3-ix M is 339B; headroom for layout */
    size_t m_len = 0;
    if (mbedtls_base64_decode(M, sizeof(M), &m_len,
                              (const unsigned char *)m_b64, strlen(m_b64)) != 0 ||
        m_len == 0) {
        ESP_LOGE(TAG, "solana M base64 decode failed");
        snprintf(s_result.error, sizeof(s_result.error), "sol b64");
        s_sol_step = -4;
        return;
    }
    s_sol_step = 4;

    /* Price single-truth: the SIGNED amount = M.amount (the value cloud baked
     * into the canonical message), NOT the async offer tariff. Read it from M
     * (OFF_AMOUNT, u64 LE) and self-custody-gate it ≤ buyer threshold (don't
     * overpay beyond my max — the real protection; an exact-match to a 2s-stale
     * offer tick was causing silent field-verify rejects). All downstream uses
     * (field-verify .amount, 0xEE04, OLED, accounting) are this M.amount. */
    uint64_t amount = 0;
    for (int i = 0; i < 8; i++)
        amount |= (uint64_t)M[BOAT_SOL_X402_OFF_AMOUNT + i] << (8 * i);
    if (s_result.auto_mode && amount > s_result.threshold) {
        ESP_LOGW(TAG, "solana M.amount %" PRIu64 " > threshold %" PRIu64 " — skip slice (no overpay)",
                 amount, s_result.threshold);
        s_sol_step = -5;
        return;                     /* don't overpay beyond threshold (skip, no pause) */
    }

    /* msg_ref = SHA256(M)[:8] as hex (16 chars) — cloud's cache key, computed
     * independently from the exact bytes the device signs. */
    uint8_t digest[32];
    mbedtls_sha256(M, m_len, digest, 0);
    char msg_ref[17];
    boat_bytes_to_hex(digest, 8, msg_ref);

    /* Self-custody field-verify (spec §6): confirm M authorizes exactly
     * `amount` USDC to payTo's ATA with THIS device as the signing authority,
     * BEFORE signing. boat derives ATA(payTo, mint) on-device (never trusts a
     * cloud-supplied dstATA) and memcmps the canonical-layout offsets. */
    boat_sol_x402_fields_t f = {
        .amount      = amount,
        .mint        = s_sol_mint,
        .pay_to      = s_sol_pay_to,
        .owner       = s_kp->ed25519_pk,
        .off_amount  = BOAT_SOL_X402_OFF_AMOUNT,
        .off_mint    = BOAT_SOL_X402_OFF_MINT,
        .off_dst_ata = BOAT_SOL_X402_OFF_DST_ATA,
        .off_owner   = BOAT_SOL_X402_OFF_OWNER,
    };
    s_sol_verify_ret = boat_sol_x402_field_verify(M, m_len, &f);
    if (s_sol_verify_ret != BOAT_OK) {
        ESP_LOGE(TAG, "solana field-verify REJECTED ret=%d (amount/mint/payTo/owner)", s_sol_verify_ret);
        snprintf(s_result.error, sizeof(s_result.error), "sol verify rej %d", s_sol_verify_ret);
        s_sol_step = -6;
        return;                     /* never sign a message we couldn't verify */
    }
    s_sol_step = 5;

    /* ed25519-sign the exact M bytes (no SHA-256 pre-hash — ed25519 hashes
     * internally; this is the same byte string cloud will re-use). */
    uint8_t sig[64];
    boat_err_t err = boat_ed25519_sign(s_kp, M, m_len, sig);
    if (err != BOAT_OK) {
        ESP_LOGE(TAG, "boat_ed25519_sign failed: %d", err);
        snprintf(s_result.error, sizeof(s_result.error), "sol sign: %d", err);
        s_result.state = BLE_BUYER_ERROR;
        s_sol_step = -7;
        return;
    }
    s_sol_step = 6;
    char sig_b58[96];
    boat_base58_encode(sig, 64, sig_b58, sizeof(sig_b58));

    static char pay_json[256];
    int len = snprintf(pay_json, sizeof(pay_json),
        "{\"rail\":\"solana-x402\",\"slice_id\":%" PRIu32 ","
        "\"amount\":%" PRIu64 ",\"sig\":\"%s\",\"msg_ref\":\"%s\"}",
        slice_id, amount, sig_b58, msg_ref);

    s_result.last_write_len = len;
    int rc = ble_gattc_write_flat(s_conn, h_slice_payment,
                                   pay_json, (uint16_t)len, NULL, NULL);
    s_result.last_write_rc = rc;
    if (rc != 0) {
        ESP_LOGE(TAG, "solana BLE write failed: %d (len=%d)", rc, len);
        snprintf(s_result.error, sizeof(s_result.error), "write:%d len=%d", rc, len);
        s_result.state = BLE_BUYER_ERROR;
        s_sol_step = -8;
        return;
    }
    s_sol_step = 7;

    s_result.slices_paid++;
    s_result.total_paid += amount;
    s_last_slice_price = amount;    /* OLED MINING price, fixed until next slice */
    oled_update();
    ESP_LOGI(TAG, "solana slice #%" PRIu32 " (003 id=%" PRIu32 ") amount=%" PRIu64
             " ref=%s (%d B)", s_result.slices_paid, slice_id, amount, msg_ref, len);
    /* Path B: continuous buy; only a price rise above threshold stops it. */
}

/* ---- Sign a slice payment and write to eCandle ---- */

static void sign_and_send_slice(const char *slice_json)
{
    if (!s_kp || s_conn == BLE_HS_CONN_HANDLE_NONE || !h_slice_payment) {
        ESP_LOGE(TAG, "Cannot send slice: not connected");
        return;
    }

    /* MPP/Tempo rail: cumulative voucher path (selected by the current offer). */
    if (s_rail_mpp) {
        sign_and_send_slice_mpp(slice_json);
        return;
    }

    /* Solana x402 rail: per-slice SPL TransferChecked, sign cloud's M (0xEE03). */
    if (s_rail_solana) {
        sign_and_send_slice_solana(slice_json);
        return;
    }

    /* Parse slice request for nonce/timing */
    boat_nano_slice_t slice = {0};
    char nonce_str[67] = {0};

    uint64_t slice_price = s_result.price_per_slice; /* default: session price */

    if (slice_json) {
        char buf[20] = {0};
        jget(slice_json, "slice_id", buf, sizeof(buf));
        slice.slice_id = (uint32_t)atoi(buf);

        jget(slice_json, "nonce", nonce_str, sizeof(nonce_str));
        if (nonce_str[0]) boat_hex_to_bytes(nonce_str, slice.nonce, 32);
        else boat_pal_random(slice.nonce, 32);

        buf[0] = 0;
        jget(slice_json, "valid_after", buf, sizeof(buf));
        slice.valid_after = (uint32_t)atoi(buf);

        /* Use realtime price from SliceRequest if available */
        buf[0] = 0;
        jget(slice_json, "price", buf, sizeof(buf));
        if (buf[0]) {
            uint64_t rt = (uint64_t)atoi(buf);
            if (rt > 0) {
                /* Mid-stream threshold re-check: SliceRequest may revise price
                 * upward after scan-time gating (line 924). Without this, the
                 * buyer would happily sign a slice at the new price even if it
                 * exceeds the user-set ceiling. */
                if (s_result.auto_mode && rt > s_result.threshold) {
                    ESP_LOGW(TAG, "Mid-stream price %" PRIu64 " > threshold %" PRIu64
                             ", aborting session", rt, s_result.threshold);
                    snprintf(s_result.error, sizeof(s_result.error),
                             "mid-stream price %" PRIu64 " > thr %" PRIu64,
                             rt, s_result.threshold);
                    s_result.price_per_slice = rt; /* update OLED to show why */
                    s_result.state = BLE_BUYER_DECIDING;
                    ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
                    return;
                }
                slice_price = rt;
                s_result.price_per_slice = rt; /* update for OLED display */
            }
        }
    } else {
        /* First slice: no slice_request yet */
        boat_pal_random(slice.nonce, 32);
        slice.valid_after = 0;
    }
    /* Circle Gateway @circle-fin/x402-batching v3.x requires
     * `validBefore - validAfter ≥ 604800 seconds (7 days)`. That's the actual
     * threshold behind the misleading `authorization_validity_too_short` error.
     * Window: vA=now-60 .. vB=now+604900 (7d+100s+60s clock-skew buffer). */
    uint32_t now = boat_pal_time();
    slice.valid_after  = now - 60;
    slice.valid_before = now + 604900;

    /* Set EIP-712 domain: GatewayWalletBatched (Arc USDC doesn't support EIP-3009 directly) */
    boat_pay_set_domain_ext(CHAIN_ID, GATEWAY_ARC, DOMAIN_NAME, DOMAIN_VERSION);

    /* Build payment struct */
    boat_payment_t pay;
    memset(&pay, 0, sizeof(pay));
    memcpy(pay.to, s_seller_addr, 20);
    /* value: uint256 big-endian — use realtime price */
    {
        uint64_t v = slice_price;
        for (int i = 7; i >= 0; i--) pay.value[31-i] = (uint8_t)(v >> (i*8));
    }
    pay.valid_after  = slice.valid_after;
    pay.valid_before = slice.valid_before;
    memcpy(pay.nonce, slice.nonce, 32);

    /* Sign EIP-3009 with Gateway domain */
    uint8_t sig65[65];
    boat_err_t err = boat_pay_authorize(s_kp, &pay, sig65);
    if (err != BOAT_OK) {
        ESP_LOGE(TAG, "pay_authorize failed: %d", err);
        snprintf(s_result.error, sizeof(s_result.error), "sign: %d", err);
        s_result.state = BLE_BUYER_ERROR;
        return;
    }

    /* Build boat_nano_auth_t from pay + signature */
    boat_nano_auth_t auth;
    memset(&auth, 0, sizeof(auth));
    memcpy(auth.from, s_kp->eth_address, 20);
    memcpy(auth.to, pay.to, 20);
    memcpy(auth.value, pay.value, 32);
    auth.valid_after  = pay.valid_after;
    auth.valid_before = pay.valid_before;
    memcpy(auth.nonce, pay.nonce, 32);
    memcpy(auth.r, sig65, 32);
    memcpy(auth.s, sig65 + 32, 32);
    auth.v = sig65[64];

    /* Build JSON — static buffer to avoid per-slice malloc/free fragmenting
     * internal SRAM over long auto-mode runs. */
    static char pay_json[600];
    int len = auth_to_json(&auth, pay_json, sizeof(pay_json));

    ESP_LOGI(TAG, "Slice #%" PRIu32 " signed (v=%d), writing %d bytes...",
             s_result.slices_paid + 1, auth.v, len);

    /* Write to SlicePayment characteristic */
    s_result.last_write_len = len;
    int rc = ble_gattc_write_flat(s_conn, h_slice_payment,
                                   pay_json, (uint16_t)len,
                                   NULL, NULL);
    s_result.last_write_rc = rc;

    ESP_LOGI(TAG, "write_flat rc=%d len=%d handle=%d", rc, len, h_slice_payment);

    if (rc != 0) {
        ESP_LOGE(TAG, "BLE write failed: %d (len=%d, handle=%d)", rc, len, h_slice_payment);
        snprintf(s_result.error, sizeof(s_result.error), "write:%d len=%d h=%d", rc, len, h_slice_payment);
        s_result.state = BLE_BUYER_ERROR;
        return;
    }

    s_result.slices_paid++;
    s_result.total_paid += s_result.price_per_slice;
    oled_update();
    ESP_LOGI(TAG, "Slice #%" PRIu32 "/%" PRIu32 " paid, total=%" PRIu64,
             s_result.slices_paid, s_result.max_slices, s_result.total_paid);

    /* Energy management: stop BM1370 early to reserve power for ESP32.
     * BM1370 ~15W, ESP32 ~2W. Reserve last 2 slices for ESP32 standby
     * so it can complete BLE negotiation for next purchase. */
    if (s_result.slices_paid >= s_result.max_slices - 2 && s_result.mining_active) {
        ESP_LOGW(TAG, "Approaching max slices — stopping BM1370 to reserve ESP32 power");
        stop_mining();
    }

    /* Read DeviceInfo after payment to get verify debug (last_verify field) */
    if (h_device_info && s_conn != BLE_HS_CONN_HANDLE_NONE) {
        ble_gattc_read(s_conn, h_device_info, on_verify_debug_read, NULL);
    }
}

/* Deferred first payment: runs from timer service task after 2s delay */
static void deferred_first_payment(void *arg1, uint32_t arg2)
{
    vTaskDelay(pdMS_TO_TICKS(2000));
    if (s_result.state == BLE_BUYER_STREAMING && s_conn != BLE_HS_CONN_HANDLE_NONE) {
        ESP_LOGI(TAG, "Sending deferred first SlicePayment...");
        sign_and_send_slice(NULL);
    }
}

static int on_verify_debug_read(uint16_t conn, const struct ble_gatt_error *error,
                                 struct ble_gatt_attr *attr, void *arg)
{
    if (error->status == 0 && attr) {
        uint16_t len = OS_MBUF_PKTLEN(attr->om);
        /* Static buffer: avoids per-read malloc/free that fragments heap over
         * long auto-mode runs. 512 covers MTU 512 payload. */
        static char json[512];
        if (len < sizeof(json)) {
            ble_hs_mbuf_to_flat(attr->om, json, len, NULL);
            json[len] = '\0';

            /* Update realtime price from DeviceInfo for next slice.
             * MPP rail ignores this: its single price source is offer.amount
             * (0xEE02 re-notify), so DeviceInfo must not override it. */
            uint64_t rt_price = jget_u64(json, "price_uslice");
            if (!s_rail_mpp && rt_price > 0) {
                s_result.price_per_slice = rt_price;
                oled_update();
                /* Same threshold re-check as SliceRequest path: post-payment
                 * DeviceInfo read can also report a revised price. */
                if (s_result.auto_mode && rt_price > s_result.threshold) {
                    ESP_LOGW(TAG, "DeviceInfo price %" PRIu64 " > threshold %" PRIu64
                             ", aborting session", rt_price, s_result.threshold);
                    snprintf(s_result.error, sizeof(s_result.error),
                             "info price %" PRIu64 " > thr %" PRIu64,
                             rt_price, s_result.threshold);
                    s_result.state = BLE_BUYER_DECIDING;
                    if (s_conn != BLE_HS_CONN_HANDLE_NONE) {
                        ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
                    }
                }
            }

            /* Store verify debug info */
            char last_verify[128] = {0};
            jget(json, "last_verify", last_verify, sizeof(last_verify));
            if (last_verify[0]) {
                snprintf(s_result.error, sizeof(s_result.error), "verify_dbg: %.100s", last_verify);
            }
        }
    }
    return 0;
}

/* ---- Descriptor discovery (find CCCD handles) ---- */

static int on_dsc_disc(uint16_t conn, const struct ble_gatt_error *error,
                        uint16_t chr_val_handle, const struct ble_gatt_dsc *dsc, void *arg)
{
    if (error->status == 0 && dsc) {
        uint16_t uuid = ble_uuid_u16(&dsc->uuid.u);
        if (uuid == 0x2902) { /* Client Characteristic Configuration Descriptor */
            ESP_LOGI(TAG, "  CCCD found: handle=%d for chr_val=%d", dsc->handle, chr_val_handle);
            /* NOTE: ble_gattc_disc_all_dscs reports the discovery RANGE-START as
             * chr_val_handle for every descriptor (not the owning char), so we
             * must associate each CCCD by its own handle, not chr_val_handle.
             * A CCCD sits immediately after its characteristic value handle. */
            if (dsc->handle == h_stream_offer + 1) h_cccd_offer = dsc->handle;
            else if (dsc->handle == h_slice_request + 1) h_cccd_slice_req = dsc->handle;
            else if (dsc->handle == h_stream_status + 1) h_cccd_status = dsc->handle;
        }
    } else if (error->status == BLE_HS_EDONE) {
        /* Deterministic CCCD = value-handle + 1 for this GATT layout. Forced
         * (not just a 0-fallback) because the old chr_val_handle matching could
         * mis-assign the offer CCCD to the LAST descriptor found (0xEE06's),
         * leaving 0xEE02 StreamOffer unsubscribed → buyer never got the offer. */
        if (h_stream_offer)  h_cccd_offer    = h_stream_offer + 1;
        if (h_slice_request) h_cccd_slice_req = h_slice_request + 1;
        if (h_stream_status) h_cccd_status   = h_stream_status + 1;

        ESP_LOGI(TAG, "CCCD handles: offer=%d sliceReq=%d status=%d",
                 h_cccd_offer, h_cccd_slice_req, h_cccd_status);

        /* Now read DeviceInfo → subscribe → StreamRequest */
        s_result.state = BLE_BUYER_READING_INFO;
        if (h_device_info) {
            ble_gattc_read(s_conn, h_device_info, on_info_read, NULL);
        } else {
            send_stream_request();
        }
    }
    return 0;
}

/* ---- Characteristic discovery ---- */

static int on_chr_disc(uint16_t conn, const struct ble_gatt_error *error,
                        const struct ble_gatt_chr *chr, void *arg)
{
    if (error->status == 0 && chr) {
        uint16_t uuid = ble_uuid_u16(&chr->uuid.u);
        ESP_LOGI(TAG, "  chr 0x%04X def=%d val=%d", uuid, chr->def_handle, chr->val_handle);
        switch (uuid) {
            case CHR_STREAM_REQUEST: h_stream_request = chr->val_handle; s_result.h_request = chr->val_handle; break;
            case CHR_STREAM_OFFER:   h_stream_offer = chr->val_handle; break;
            case CHR_SLICE_REQUEST:  h_slice_request = chr->val_handle; break;
            case CHR_SLICE_PAYMENT:  h_slice_payment = chr->val_handle; s_result.h_payment = chr->val_handle; break;
            case CHR_STREAM_STATUS:  h_stream_status = chr->val_handle; break;
            case CHR_DEVICE_INFO:    h_device_info = chr->val_handle; break;
        }
    } else if (error->status == BLE_HS_EDONE) {
        ESP_LOGI(TAG, "Chr discovery done: req=%d offer=%d sliceReq=%d pay=%d status=%d info=%d",
                 h_stream_request, h_stream_offer, h_slice_request,
                 h_slice_payment, h_stream_status, h_device_info);

        if (!h_slice_payment || !h_stream_request) {
            snprintf(s_result.error, sizeof(s_result.error), "missing chr");
            s_result.state = BLE_BUYER_ERROR;
            ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }

        /* Discover descriptors to find CCCD handles */
        uint16_t start = h_stream_offer ? h_stream_offer : 1;
        ble_gattc_disc_all_dscs(s_conn, start, s_svc_end_handle,
                                 on_dsc_disc, NULL);
    }
    return 0;
}

/* ---- Service discovery ---- */

static int on_svc_disc(uint16_t conn, const struct ble_gatt_error *error,
                        const struct ble_gatt_svc *svc, void *arg)
{
    if (error->status == 0 && svc) {
        ESP_LOGI(TAG, "Found 0xEE00 service: %d-%d",
                 svc->start_handle, svc->end_handle);
        s_svc_end_handle = svc->end_handle;
        s_result.svc_start = svc->start_handle;
        s_result.svc_end = svc->end_handle;
        ble_gattc_disc_all_chrs(conn, svc->start_handle, svc->end_handle,
                                 on_chr_disc, NULL);
    } else if (error->status == BLE_HS_EDONE) {
        if (!h_stream_request) {
            ESP_LOGW(TAG, "0xEE00 service not found");
            snprintf(s_result.error, sizeof(s_result.error), "no 0xEE00");
            s_result.state = BLE_BUYER_ERROR;
            ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
        }
    }
    return 0;
}

/* ---- Send StreamRequest ---- */

static int s_cccd_pending = 0;
static int s_start_sent = 0; /* guard: StreamRequest (START) sent once per session */
static void do_write_stream_request(void); /* forward decl */

/* Safety net: 003 only sends the StreamOffer after it receives the 0xEE01 START.
 * The CCCD subscription chain (offer→sliceReq→status→START) can stall after the
 * offer CCCD write (a later CCCD write's callback may never fire), leaving START
 * unsent → no offer → churn. This forces START shortly after subscription begins;
 * by then the offer (0xEE02) CCCD is already subscribed, so it's safe. */
static void force_start_pended(void *arg1, uint32_t arg2)
{
    vTaskDelay(pdMS_TO_TICKS(2000));
    if (!s_start_sent && s_conn != BLE_HS_CONN_HANDLE_NONE &&
        s_result.state != BLE_BUYER_STREAMING &&
        s_result.state != BLE_BUYER_ERROR) {
        ESP_LOGW(TAG, "CCCD chain stalled before START — forcing StreamRequest");
        do_write_stream_request();
    }
}

static int on_cccd_written(uint16_t conn, const struct ble_gatt_error *error,
                            struct ble_gatt_attr *attr, void *arg)
{
    if (error->status == 0) {
        ESP_LOGI(TAG, "CCCD subscribed OK (handle=%d)", attr ? attr->handle : 0);
    } else {
        ESP_LOGW(TAG, "CCCD write failed: status=%d", error->status);
    }
    /* IMPORTANT: do NOT issue another GATT write from this completion callback.
     * On the eCandle peer, a 2nd write issued from within the 1st write's
     * callback never reaches the server (diagnostic: only the offer CCCD write
     * at handle 19 lands; sliceReq/status/START issued next never arrive), and
     * the stalled procedure blocks all later writes. So we subscribe ONLY the
     * offer (0xEE02) here, and START is sent from the deferred safety timer
     * (force_start_pended), where no GATT procedure is pending. sliceReq/status
     * are deferred to after the first offer for the single-slice milestone. */
    (void)arg;
    return 0;
}

static void subscribe_notifications(void)
{
    uint8_t cccd[2] = {0x01, 0x00};
    s_start_sent = 0; /* new session: arm START guard + safety timer */
    s_sol_pubkey_sent = 0; /* new connection: re-send buyer pubkey on first solana START */
    /* Arm safety timer: forces START if the CCCD chain stalls after offer. */
    xTimerPendFunctionCall((PendedFunction_t)force_start_pended, NULL, 0,
                           pdMS_TO_TICKS(100));
    /* Chain CCCD writes one at a time to avoid BLE_HS_EBUSY */
    uint16_t cccd_h = h_cccd_offer ? h_cccd_offer : (h_stream_offer ? h_stream_offer + 1 : 0);
    if (cccd_h) {
        ESP_LOGI(TAG, "Subscribe offer CCCD at handle %d", cccd_h);
        ble_gattc_write_flat(s_conn, cccd_h, cccd, 2, on_cccd_written,
                              (void *)(uintptr_t)1);
    } else {
        /* No offer to subscribe, try slice_request */
        uint16_t sr_h = h_cccd_slice_req ? h_cccd_slice_req : (h_slice_request ? h_slice_request + 1 : 0);
        if (sr_h) {
            ESP_LOGI(TAG, "Subscribe sliceReq CCCD at handle %d", sr_h);
            ble_gattc_write_flat(s_conn, sr_h, cccd, 2, on_cccd_written,
                                  (void *)(uintptr_t)2);
        } else {
            /* Nothing to subscribe */
            do_write_stream_request();
        }
    }
}

static void send_stream_request(void)
{
    if (!h_stream_request) return;

    /* Subscribe to notifications — StreamRequest will be sent from CCCD callback */
    s_cccd_pending = 0;
    subscribe_notifications();
    if (s_cccd_pending == 0) {
        /* No notifications to subscribe — send immediately */
        do_write_stream_request();
    }
}

static int on_fallback_info_read(uint16_t conn, const struct ble_gatt_error *error,
                                  struct ble_gatt_attr *attr, void *arg);

static int on_stream_req_written(uint16_t conn, const struct ble_gatt_error *error,
                                  struct ble_gatt_attr *attr, void *arg)
{
    if (error->status == 0) {
        ESP_LOGI(TAG, "StreamRequest written OK, waiting for StreamOffer...");
        /*
         * Workaround: if CCCD subscription failed silently, we won't get the
         * StreamOffer notify. After 2 seconds, fallback to reading DeviceInfo
         * to check if eCandle entered NEGOTIATING and proceed with known price.
         */
        /* Use a timer or just read DeviceInfo after a short delay.
         * Since we can't do async timers easily here, we'll poll DeviceInfo
         * immediately — by the time the write response arrives, eCandle
         * should already be in NEGOTIATING state. */
        if (h_device_info) {
            ble_gattc_read(conn, h_device_info, on_fallback_info_read, NULL);
        }
    } else {
        ESP_LOGW(TAG, "StreamRequest write error: %d (trying fallback)", error->status);
        /* Write may have timed out but eCandle might still have processed it.
         * Try fallback: read DeviceInfo to check state */
        if (h_device_info && s_conn != BLE_HS_CONN_HANDLE_NONE) {
            ble_gattc_read(conn, h_device_info, on_fallback_info_read, NULL);
        } else {
            snprintf(s_result.error, sizeof(s_result.error), "stream_req_cb: %d", error->status);
            s_result.state = BLE_BUYER_ERROR;
        }
    }
    return 0;
}

/* Fallback: if StreamOffer notify not received, read DeviceInfo to check state */
static int on_fallback_info_read(uint16_t conn, const struct ble_gatt_error *error,
                                  struct ble_gatt_attr *attr, void *arg)
{
    if (s_result.state != BLE_BUYER_NEGOTIATING) {
        /* StreamOffer already arrived via notify — no need for fallback */
        return 0;
    }

    if (error->status == 0 && attr) {
        char json[256] = {0};
        uint16_t len = OS_MBUF_PKTLEN(attr->om);
        if (len < sizeof(json) - 1) {
            ble_hs_mbuf_to_flat(attr->om, json, len, NULL);
            ESP_LOGI(TAG, "Fallback DeviceInfo: %s", json);

            char state_str[20] = {0};
            jget(json, "state", state_str, sizeof(state_str));

            if (strcmp(state_str, "NEGOTIATING") == 0 ||
                strcmp(state_str, "IDLE") == 0) {
                /* eCandle processed StreamRequest — use known price as fallback.
                 * Defer SlicePayment by 2s to let eCandle finish processing.
                 * Can't vTaskDelay in BLE callback — use timer. */
                ESP_LOGW(TAG, "StreamOffer not received, deferring payment 2s...");

                if (s_result.price_per_slice == 0)
                    s_result.price_per_slice = 42;

                s_result.state = BLE_BUYER_STREAMING;
                /* Use xTimerPendFunctionCall for deferred execution */
                oled_update();
                xTimerPendFunctionCall(
                    (PendedFunction_t)deferred_first_payment,
                    NULL, 0, pdMS_TO_TICKS(100));
                start_mining();
            }
        }
    }
    return 0;
}

static void do_write_stream_request(void)
{
    if (s_start_sent) return;        /* idempotent: chain + safety-timer may both call */
    s_start_sent = 1;

    /* Solana x402: the START is not the legacy JSON. It is a 1-byte cmd
     * (0x02 = START) optionally followed by the buyer's base58 ed25519 pubkey,
     * sent on the FIRST START of each connection. 003 relays byte[1..] to cloud
     * (owner account for M); ed25519 pubkeys can't be recovered from a sig, so
     * this explicit hand-off must precede the params-offer (cloud gates M-build
     * on it). Path-B RESUME/STOP afterwards are plain 1-byte writes (mpp_pause/
     * mpp_resume) — the pubkey is sent once per connection. */
    if (s_rail_solana_cfg) {
        uint8_t sb[64];
        sb[0] = 0x02;                                  /* START */
        int plen = 1;
        if (!s_sol_pubkey_sent) {
            char addr[48] = {0};
            boat_sol_address(s_kp, addr, sizeof(addr));   /* base58(ed25519_pk) */
            size_t al = strlen(addr);
            if (al > 0 && al < sizeof(sb) - 1) {
                memcpy(sb + 1, addr, al);
                plen = 1 + (int)al;
                s_sol_pubkey_sent = 1;
            }
        }
        s_result.state = BLE_BUYER_NEGOTIATING;
        s_result.dbg_start_attempts++;
        s_result.dbg_start_handle = h_stream_request;
        int rc = ble_gattc_write_no_rsp_flat(s_conn, h_stream_request, sb, (uint16_t)plen);
        s_result.dbg_start_rc = rc;
        ESP_LOGI(TAG, "solana START (%d B, pubkey=%s)", plen,
                 (plen > 1) ? "carried" : "already-sent");
        if (rc != 0) {
            ESP_LOGE(TAG, "solana START write failed: %d", rc);
            snprintf(s_result.error, sizeof(s_result.error), "sol start: %d", rc);
            s_result.state = BLE_BUYER_ERROR;
        }
        return;
    }

    char req[256];
    int len = snprintf(req, sizeof(req),
        "{\"action\":\"stream_request\","
        "\"slice_seconds\":%" PRIu32 ","
        "\"max_slices\":%" PRIu32 ","
        "\"payer\":\"%s\"}",
        s_slice_seconds, s_max_slices, s_kp->eth_addr_hex);

    s_result.state = BLE_BUYER_NEGOTIATING;
    ESP_LOGI(TAG, "StreamRequest (%d bytes): %s", len, req);

    s_result.dbg_start_attempts++;
    s_result.dbg_start_handle = h_stream_request;
    /* Use a NO-RESPONSE write (ATT Write Command) for START. A normal
     * write-with-response (ble_gattc_write_flat) allocates a GATT procedure;
     * on this peer the 2nd+ procedure per connection never transmits (queued,
     * rc=0, but no data sent → ATT/supervision timeout 520, 003 never sees it).
     * write_no_rsp queues a plain Write Command with no procedure, sidestepping
     * that. 0xEE01 supports WRITE_NO_RSP, and 003's chr_stream_request_cb fires
     * for it. The offer notify (0xEE02, already subscribed) is the response. */
    int rc = ble_gattc_write_no_rsp_flat(s_conn, h_stream_request,
                                          req, (uint16_t)len);
    s_result.dbg_start_rc = rc;
    if (rc != 0) {
        ESP_LOGE(TAG, "StreamRequest write failed: %d", rc);
        snprintf(s_result.error, sizeof(s_result.error), "stream_req: %d", rc);
        s_result.state = BLE_BUYER_ERROR;
    }
}

/* ---- Handle notifications from eCandle ---- */

static void handle_notify(uint16_t attr_handle, const uint8_t *data, uint16_t len)
{
    char json[512] = {0};
    if (len >= sizeof(json)) len = sizeof(json) - 1;
    memcpy(json, data, len);

    if (attr_handle == h_stream_offer) {
        /* StreamOffer: parse price and confirm */
        ESP_LOGI(TAG, "StreamOffer: %s", json);

        /* Rail detection: a JSON offer with rail=="mpp-tempo" selects the MPP
         * path; otherwise the legacy Circle path runs unchanged (additive). */
        char rail[24] = {0};
        jget(json, "rail", rail, sizeof(rail));
        s_rail_mpp    = (strstr(rail, "mpp-tempo") != NULL);
        /* Solana mode is configured at start (s_rail_solana_cfg) because the
         * rail must be known before the offer; an offer's rail field only
         * re-affirms it (never flips a configured solana session back to legacy). */
        s_rail_solana = s_rail_solana_cfg || (strstr(rail, "solana-x402") != NULL);

        if (s_rail_mpp || s_rail_solana) {
            /* MPP + Solana single price source = offer.amount (re-notified on change). */
            s_result.price_per_slice = jget_u64(json, "amount");
        } else {
            s_result.price_per_slice = jget_u64(json, "price_per_slice");
            if (s_result.price_per_slice == 0)
                s_result.price_per_slice = jget_u64(json, "price_uslice");
            if (s_result.price_per_slice == 0)
                s_result.price_per_slice = jget_u64(json, "amount");
        }

        if (s_rail_solana) {
            /* Solana: payTo + mint are base58 ed25519/SPL-mint pubkeys (not ETH
             * hex). Decode both to 32B for the field-verify; cache for the
             * session (they don't change). asset==mint per the x402 offer. */
            char pay_to[64] = {0}, mint_b58[64] = {0};
            jget(json, "payTo", pay_to, sizeof(pay_to));
            if (!jget(json, "asset", mint_b58, sizeof(mint_b58)) || !mint_b58[0])
                jget(json, "mint", mint_b58, sizeof(mint_b58));
            s_sol_have_params = (pay_to[0] && mint_b58[0] &&
                                 boat_base58_decode(pay_to,   s_sol_pay_to, 32) == 32 &&
                                 boat_base58_decode(mint_b58, s_sol_mint,   32) == 32);
            if (s_sol_have_params)
                strncpy(s_result.seller_addr, pay_to, sizeof(s_result.seller_addr) - 1);
            else
                ESP_LOGW(TAG, "solana offer: bad/missing payTo or mint base58");
            ESP_LOGI(TAG, "solana offer: amount=%" PRIu64 " payTo=%s",
                     s_result.price_per_slice, pay_to);
        } else {
            char pay_to[43] = {0};
            jget(json, "payTo", pay_to, sizeof(pay_to));
            if (pay_to[0]) {
                strncpy(s_result.seller_addr, pay_to, sizeof(s_result.seller_addr) - 1);
                boat_hex_to_bytes(pay_to, s_seller_addr, 20);
            }
        }

        if (s_rail_mpp) {
            /* channelId from offer.extra — authoritative value from cloud open();
             * the device never derives it. A new channelId restarts cumulative
             * (restoring any NVS-persisted value for the same channel so the
             * cumulative survives controlled reboots). Domain fields in
             * offer.extra are cross-check only — boat_mpp_sign hardcodes the
             * domainSeparator (model X). */
            char ch_hex[67] = {0};
            jget(json, "channelId", ch_hex, sizeof(ch_hex));
            if (ch_hex[0]) {
                if (strcmp(ch_hex, s_channel_id_hex) != 0) {
                    s_cumulative = mpp_cum_load(ch_hex); /* resume same channel, else 0 */
                    strncpy(s_channel_id_hex, ch_hex, sizeof(s_channel_id_hex) - 1);
                    boat_hex_to_bytes(ch_hex, s_channel_id, 32);
                    s_have_channel = 1;
                    ESP_LOGI(TAG, "MPP channel %s (resume cum=%" PRIu64 ")",
                             ch_hex, s_cumulative);
                }
            } else {
                ESP_LOGW(TAG, "MPP offer missing extra.channelId — cannot sign");
                s_have_channel = 0;
            }
            ESP_LOGI(TAG, "MPP offer: amount=%" PRIu64 " channel=%s",
                     s_result.price_per_slice, s_channel_id_hex);
        } else {
            ESP_LOGI(TAG, "Price: %" PRIu64 " USDC/slice, payTo: %s",
                     s_result.price_per_slice, s_result.seller_addr);
        }

        /* Don't start a session we can't pay for: MPP requires a channelId
         * (D's escrow gate guarantees one, this is defensive); Solana requires
         * decoded payTo+mint to field-verify the cloud-built message. */
        if (s_rail_mpp && !s_have_channel) {
            ESP_LOGW(TAG, "MPP offer without channelId — not starting session");
            oled_update();
            return;
        }
        if (s_rail_solana && !s_sol_have_params) {
            ESP_LOGW(TAG, "solana offer without payTo/mint — not starting session");
            oled_update();
            return;
        }

        s_result.state = BLE_BUYER_STREAMING;
        if (s_rail_mpp || s_rail_solana) {
            /* Path B: the offer is the price source + buy/pause control; the 5s
             * 0xEE03 SliceRequest drives signing. Decide buy vs skip by the live
             * price, staying on one connection (no disconnect churn). */
            if (s_result.price_per_slice > s_result.threshold) {
                mpp_pause();                 /* too expensive → STOP / stay paused */
                oled_update();               /* refresh each offer so the TOO HIGH
                                              * price tracks the live price curve */
            } else if (s_buy_paused) {
                mpp_resume();                /* price dropped → RESUME buying */
            } else {
                start_mining();              /* first offer, price OK → buy */
                s_result.error[0] = '\0';
                oled_update();
            }
        } else {
            /* Circle/legacy: sign the first slice immediately, then mine. */
            sign_and_send_slice(NULL);
            oled_update();
            start_mining();
        }

    } else if (attr_handle == h_slice_request) {
        /* SliceRequest: sign and pay within 3 seconds */
        ESP_LOGI(TAG, "SliceRequest: %s", json);

        if (s_result.state != BLE_BUYER_STREAMING) {
            ESP_LOGW(TAG, "SliceRequest while not streaming, ignoring");
            return;
        }

        /* MPP + Solana (path B): continuous buy, no per-session cap — only price
         * gates (mpp_pause/resume). Circle/legacy: keep the max_slices cap. */
        if (!s_rail_mpp && !s_rail_solana && s_result.slices_paid >= s_result.max_slices) {
            ESP_LOGI(TAG, "Max slices reached, not paying");
            return;
        }

        sign_and_send_slice(json);

    } else if (attr_handle == h_stream_status) {
        /* StreamStatus: sync mining state */
        ESP_LOGI(TAG, "StreamStatus: %s", json);

        char status[20] = {0};
        jget(json, "status", status, sizeof(status));

        char wh_str[16] = {0};
        jget(json, "total_wh", wh_str, sizeof(wh_str));
        if (wh_str[0]) s_result.total_wh = strtof(wh_str, NULL);

        if (strcmp(status, "STREAMING") == 0) {
            start_mining();
        } else if (strcmp(status, "COMPLETE") == 0) {
            ESP_LOGI(TAG, "Session COMPLETE: %" PRIu32 " slices, %.4f Wh, %" PRIu64 " USDC",
                     s_result.slices_paid, s_result.total_wh, s_result.total_paid);
            stop_mining();
            s_result.total_sessions++;
            s_result.slices_paid = 0; /* reset for next session */

            if (s_result.auto_mode) {
                /* DECIDING: disconnect, rescan to check price */
                ESP_LOGI(TAG, "Auto mode: disconnecting, will rescan for price");
                s_result.state = BLE_BUYER_DECIDING;
                ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
                /* Rescan will be triggered from disconnect handler */
            } else {
                s_result.state = BLE_BUYER_COMPLETE;
                session_ended();
            }
        } else if (strcmp(status, "ERROR") == 0) {
            ESP_LOGW(TAG, "Session ERROR from seller");
            stop_mining();
            snprintf(s_result.error, sizeof(s_result.error), "seller error");
            s_result.state = BLE_BUYER_ERROR;
        }
    }
}

/* ---- GAP event handler ---- */

static int gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_DISC: {
        struct ble_hs_adv_fields fields;
        if (ble_hs_adv_parse_fields(&fields, event->disc.data,
                                     event->disc.length_data) != 0)
            break;
        if (!fields.name || fields.name_len == 0) break;

        char name[32] = {0};
        size_t nlen = fields.name_len < 31 ? fields.name_len : 31;
        memcpy(name, fields.name, nlen);

        int match = 0;
        if (s_target_name[0])
            match = (strstr(name, s_target_name) != NULL);
        else
            match = (strstr(name, "ECandle") || strstr(name, "eCandle") ||
                     strstr(name, "ecandle"));

        if (match && !s_target_found) {
            strncpy(s_result.seller_name, name, sizeof(s_result.seller_name) - 1);

            /* Parse manufacturer specific data for price */
            if (fields.mfg_data && fields.mfg_data_len >= 6) {
                const uint8_t *mfg = fields.mfg_data;
                /* [0-1]=company, [2-3]=price_per_slice LE, [4]=avail_wh, [5]=state */
                s_adv_price = (uint16_t)mfg[2] | ((uint16_t)mfg[3] << 8);
                s_adv_avail = mfg[4];
                s_adv_state = mfg[5];
                s_result.price_per_slice = s_adv_price;
                s_result.seller_available_wh = s_adv_avail;
                s_result.seller_state = s_adv_state;
                ESP_LOGI(TAG, "Found: %s price=%" PRIu16 " avail=%d state=%d",
                         name, s_adv_price, s_adv_avail, s_adv_state);
            } else {
                ESP_LOGI(TAG, "Found: %s (no mfg data, will read DeviceInfo)", name);
                s_adv_price = 0;
                s_adv_state = 0; /* assume IDLE */
            }

            /* Auto mode: check profitability before connecting */
            if (s_result.auto_mode && s_adv_price > 0) {
                if (s_adv_price > s_result.threshold) {
                    ESP_LOGI(TAG, "Price %" PRIu16 " > threshold %" PRIu64 ", waiting",
                             s_adv_price, s_result.threshold);
                    s_result.state = BLE_BUYER_WAITING;
                    /* Don't connect, let scan complete, will rescan */
                    oled_update();
                    break;
                }
                if (s_adv_state != 0) { /* 0 = IDLE */
                    ESP_LOGI(TAG, "Seller state %d != IDLE, waiting", s_adv_state);
                    s_result.state = BLE_BUYER_WAITING;
                    oled_update();
                    break;
                }
            }

            /* Profitable or single-shot mode → connect */
            s_target_found = 1;
            ble_gap_disc_cancel();
            s_result.state = BLE_BUYER_CONNECTING;
            ESP_LOGI(TAG, "Connecting to %s (price=%" PRIu64 ")", name, s_result.price_per_slice);
            int rc = ble_gap_connect(BLE_OWN_ADDR_PUBLIC, &event->disc.addr,
                                      10000, NULL, gap_event, NULL);
            if (rc != 0) {
                ESP_LOGW(TAG, "ble_gap_connect failed: %d", rc);
                if (s_result.auto_mode) {
                    /* Auto mode: retry scan instead of stopping */
                    ESP_LOGI(TAG, "Auto mode: connect failed, rescanning...");
                    s_target_found = 0;
                    s_result.state = BLE_BUYER_SCANNING;
                    oled_update();
                    struct ble_gap_disc_params rp = { .filter_duplicates = 0, .passive = 0 };
                    ble_gap_adv_stop();
                    uint8_t at2;
                    ble_hs_id_infer_auto(0, &at2);
                    ble_gap_disc(at2, 15000, &rp, gap_event, NULL);
                } else {
                    snprintf(s_result.error, sizeof(s_result.error), "connect: %d", rc);
                    s_result.state = BLE_BUYER_ERROR;
                }
            }
        }
        break;
    }

    case BLE_GAP_EVENT_DISC_COMPLETE:
        if (!s_target_found) {
            if (s_result.auto_mode) {
                /* Auto mode: rescan immediately (no vTaskDelay in NimBLE callback!) */
                if (s_result.state == BLE_BUYER_WAITING) {
                    ESP_LOGI(TAG, "Price too high, rescanning...");
                } else {
                    ESP_LOGI(TAG, "No ECandle found, rescanning...");
                    s_result.state = BLE_BUYER_SCANNING;
                }
                oled_update();
                s_target_found = 0;
                struct ble_gap_disc_params params = { .filter_duplicates = 0, .passive = 0 };
                ble_gap_adv_stop();
                uint8_t addr_type;
                ble_hs_id_infer_auto(0, &addr_type);
                ble_gap_disc(addr_type, 15000, &params, gap_event, NULL);
            } else {
                ESP_LOGW(TAG, "Scan done, no ECandle found");
                snprintf(s_result.error, sizeof(s_result.error), "no ECandle found");
                s_result.state = BLE_BUYER_ERROR;
                session_ended();
            }
        }
        break;

    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn = event->connect.conn_handle;
            ESP_LOGI(TAG, "Connected (handle=%d)", s_conn);
            s_buy_paused = 0;        /* path B: fresh connection starts un-paused */

            /* MTU 512: SlicePayment JSON is ~480 bytes, needs MTU > 480 */
            ble_att_set_preferred_mtu(512);
            ble_gattc_exchange_mtu(s_conn, NULL, NULL);

            s_result.state = BLE_BUYER_DISCOVERING;
            h_stream_request = h_stream_offer = h_slice_request = 0;
            h_slice_payment = h_stream_status = h_device_info = 0;

            ble_uuid16_t svc = BLE_UUID16_INIT(ECANDLE_SVC);
            ble_gattc_disc_svc_by_uuid(s_conn, &svc.u, on_svc_disc, NULL);
        } else {
            snprintf(s_result.error, sizeof(s_result.error),
                     "conn: %d", event->connect.status);
            s_result.state = BLE_BUYER_ERROR;
        }
        break;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "Disconnected (reason=%d)", event->disconnect.reason);
        s_result.dbg_disc_reason = event->disconnect.reason;
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        stop_mining();

        if (s_result.state == BLE_BUYER_DECIDING) {
            /* Session complete, rescan (no vTaskDelay in NimBLE callback!) */
            ESP_LOGI(TAG, "Session done (total=%d), rescanning...",
                     (int)s_result.total_sessions);
            s_target_found = 0;
            s_result.state = BLE_BUYER_SCANNING;
            oled_update();
            struct ble_gap_disc_params params = { .filter_duplicates = 0, .passive = 0 };
            ble_gap_adv_stop();
            uint8_t addr_type;
            ble_hs_id_infer_auto(0, &addr_type);
            ble_gap_disc(addr_type, 15000, &params, gap_event, NULL);
        } else if (s_result.state == BLE_BUYER_STREAMING ||
                   s_result.state == BLE_BUYER_NEGOTIATING) {
            /* Unexpected disconnect during session — auto reconnect */
            ESP_LOGW(TAG, "Session interrupted, reconnecting...");
            s_target_found = 0;
            s_result.state = BLE_BUYER_SCANNING;
            struct ble_gap_disc_params params = { .filter_duplicates = 1, .passive = 0 };
    oled_update();
            ble_gap_disc(BLE_OWN_ADDR_PUBLIC, SCAN_DURATION_MS, &params, gap_event, NULL);
        } else if (s_result.auto_mode) {
            /* Auto mode: any disconnect → rescan (handles race with COMPLETE notify) */
            ESP_LOGI(TAG, "Auto mode: disconnect in state %d, rescanning...",
                     (int)s_result.state);
            stop_mining();
            s_result.total_sessions++;
            s_result.slices_paid = 0;
            s_target_found = 0;
            s_result.state = BLE_BUYER_SCANNING;
            oled_update();
            struct ble_gap_disc_params p = { .filter_duplicates = 0, .passive = 0 };
            ble_gap_adv_stop();
            uint8_t at;
            ble_hs_id_infer_auto(0, &at);
            ble_gap_disc(at, 15000, &p, gap_event, NULL);
        } else if (s_result.state != BLE_BUYER_COMPLETE &&
                   s_result.state != BLE_BUYER_ERROR) {
            s_result.state = BLE_BUYER_COMPLETE;
            session_ended();
        }
        break;

    case BLE_GAP_EVENT_MTU:
        s_result.last_mtu = event->mtu.value;
        ESP_LOGI(TAG, "MTU: %d", event->mtu.value);
        break;

    case BLE_GAP_EVENT_NOTIFY_RX: {
        uint16_t len = OS_MBUF_PKTLEN(event->notify_rx.om);
        /* Static buffer: per-notify malloc/free was fragmenting heap badly
         * during long auto runs (Bitaxe would crash after ~10 min). */
        static uint8_t buf[512];
        if (len < sizeof(buf)) {
            ble_hs_mbuf_to_flat(event->notify_rx.om, buf, len, NULL);
            buf[len] = '\0';
            handle_notify(event->notify_rx.attr_handle, (uint8_t *)buf, len);
        }
        break;
    }

    default:
        break;
    }
    return 0;
}

/* ---- DeviceInfo read callback ---- */

static int on_info_read(uint16_t conn, const struct ble_gatt_error *error,
                         struct ble_gatt_attr *attr, void *arg)
{
    if (error->status == 0 && attr) {
        uint16_t len = OS_MBUF_PKTLEN(attr->om);
        char json[256] = {0};
        if (len < sizeof(json) - 1) {
            ble_hs_mbuf_to_flat(attr->om, json, len, NULL);
            ESP_LOGI(TAG, "DeviceInfo: %s", json);

            char pay_to[43] = {0};
            jget(json, "payTo", pay_to, sizeof(pay_to));
            if (pay_to[0]) {
                strncpy(s_result.seller_addr, pay_to, sizeof(s_result.seller_addr) - 1);
                boat_hex_to_bytes(pay_to, s_seller_addr, 20);
                ESP_LOGI(TAG, "Seller wallet: %s", pay_to);
            }
        }

        /* Now send StreamRequest */
        send_stream_request();
    } else {
        ESP_LOGW(TAG, "DeviceInfo read err: %d, sending StreamRequest anyway", error->status);
        send_stream_request();
    }
    return 0;
}

/* ---- Public API ---- */

esp_err_t ble_buyer_init(const boat_keypair_t *kp)
{
    if (!kp) return ESP_ERR_INVALID_ARG;
    s_kp = kp;
    memset(&s_result, 0, sizeof(s_result));
    ESP_LOGI(TAG, "BLE buyer init (ETH: %s)", kp->eth_addr_hex);
    /* MPP/Tempo step-0: this address must be pre-provisioned in cloud as the
     * channel authorizedSigner (== ecrecover(voucher)). Logged distinctly so the
     * demo operator can copy it byte-exact before cloud opens the channel. */
    ESP_LOGW(TAG, "MPP authorizedSigner = %s  (pre-provision in cloud before open())",
             kp->eth_addr_hex);
    return ESP_OK;
}

/* Pending auto-mode params: set before ble_buyer_start() so they survive memset
 * and are applied before scan begins (avoids race with NimBLE host task). */
static int      s_pending_auto = 0;
static uint64_t s_pending_threshold = 0;

/* Persist auto params so post-restart boot can resume demo without manual POST.
 * Namespace "boat" / keys: name, thresh, max, secs, on. */
static void boat_auto_save(const char *device_name, uint64_t threshold,
                            uint32_t max_slices, uint32_t slice_seconds)
{
    nvs_handle_t h;
    if (nvs_open("boat", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "name", device_name ? device_name : "ECandle");
    nvs_set_u64(h, "thresh", threshold);
    nvs_set_u32(h, "max", max_slices);
    nvs_set_u32(h, "secs", slice_seconds);
    nvs_set_u8(h, "on", 1);
    nvs_commit(h);
    nvs_close(h);
}

void boat_auto_clear(void)
{
    nvs_handle_t h;
    if (nvs_open("boat", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "on", 0);
    nvs_commit(h);
    nvs_close(h);
}

/* Called at boot after s_kp is ready, to auto-resume after low-heap restart. */
esp_err_t ble_buyer_resume_if_persisted(void)
{
    nvs_handle_t h;
    if (nvs_open("boat", NVS_READONLY, &h) != ESP_OK) return ESP_ERR_NOT_FOUND;
    uint8_t on = 0;
    nvs_get_u8(h, "on", &on);
    if (!on) { nvs_close(h); return ESP_ERR_NOT_FOUND; }
    char name[32] = "ECandle";
    size_t nlen = sizeof(name);
    nvs_get_str(h, "name", name, &nlen);
    uint64_t thresh = 60;
    uint32_t max_s = 2, secs = 6;
    nvs_get_u64(h, "thresh", &thresh);
    nvs_get_u32(h, "max", &max_s);
    nvs_get_u32(h, "secs", &secs);
    nvs_close(h);
    ESP_LOGI(TAG, "Auto-resume from NVS: %s thresh=%" PRIu64 " max=%" PRIu32 " secs=%" PRIu32,
             name, thresh, max_s, secs);
    return ble_buyer_start_auto(name, thresh, max_s, secs);
}

esp_err_t ble_buyer_start_auto(const char *device_name,
                                uint64_t threshold,
                                uint32_t max_slices,
                                uint32_t slice_seconds)
{
    if (!s_kp) return ESP_ERR_INVALID_STATE;
    /* Persist for post-restart resume — survives low-heap auto-reboot. */
    boat_auto_save(device_name, threshold, max_slices, slice_seconds);
    /* Stash auto params BEFORE start — start() applies them after memset */
    s_pending_auto = 1;
    s_pending_threshold = threshold > 0 ? threshold : DEFAULT_THRESHOLD;
    esp_err_t err = ble_buyer_start(device_name, max_slices, slice_seconds);
    s_pending_auto = 0; /* consumed */
    return err;
}

/* Select the Solana x402 rail for this run. Must be called BEFORE start so the
 * connect-time START carries the buyer's base58 pubkey (cloud needs it before
 * building M; rail can't be discovered from the offer, which arrives later). */
void ble_buyer_set_rail_solana(int on)
{
    s_rail_solana_cfg = on ? 1 : 0;
    s_rail_solana     = on ? 1 : 0;   /* re-affirmed by each offer's rail field */
    ESP_LOGI(TAG, "rail config: solana-x402 %s", on ? "ON" : "off");
}

esp_err_t ble_buyer_start(const char *device_name,
                           uint32_t max_slices,
                           uint32_t slice_seconds)
{
    if (!s_kp) return ESP_ERR_INVALID_STATE;
    /* Override an active session (e.g. to switch rail) instead of rejecting:
     * cancel the running auto-loop/connection, then fall through to restart.
     * (The demo POSTs {rail:"solana-x402"} to override the NVS-auto-resumed MPP
     * session — without this it returned 409 and couldn't switch rails.) */
    if (s_result.state >= BLE_BUYER_SCANNING &&
        s_result.state <= BLE_BUYER_STREAMING) {
        ESP_LOGI(TAG, "ble_buyer_start: overriding active session (state=%d)", (int)s_result.state);
        ble_buyer_cancel();
    }

    /* Clean up any stale BLE state from prior session */
    ble_gap_disc_cancel();
    if (s_conn != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
        s_conn = BLE_HS_CONN_HANDLE_NONE;
    }

    memset(&s_result, 0, sizeof(s_result));
    s_target_found = 0;
    s_conn = BLE_HS_CONN_HANDLE_NONE;
    s_max_slices = max_slices > 0 ? max_slices : 24;
    s_slice_seconds = slice_seconds > 0 ? slice_seconds : 10;
    s_result.max_slices = s_max_slices;
    s_result.slice_seconds = s_slice_seconds;

    if (device_name)
        strncpy(s_target_name, device_name, sizeof(s_target_name) - 1);
    else
        s_target_name[0] = '\0';

    /* Apply pending auto-mode params BEFORE scan begins (race-free) */
    if (s_pending_auto) {
        s_result.auto_mode = 1;
        s_result.threshold = s_pending_threshold;
        ESP_LOGI(TAG, "Auto mode: threshold=%" PRIu64 " USDC/slice", s_result.threshold);
        /* Start watchdog timer: recovers from stuck states every 10s */
        if (!s_auto_timer) {
            s_auto_timer = xTimerCreate("auto_wd", pdMS_TO_TICKS(10000),
                                         pdTRUE, NULL, auto_timer_cb);
        }
        xTimerStart(s_auto_timer, 0);
    }

    s_result.state = BLE_BUYER_SCANNING;
    ESP_LOGI(TAG, "Scanning for: %s (%" PRIu32 " slices × %" PRIu32 "s)",
             s_target_name[0] ? s_target_name : "ECandle",
             s_max_slices, s_slice_seconds);
    oled_update();

    /* Pause hashanchor HTTPS to free internal SRAM for BLE */
    hashanchor_set_paused(1);
    ESP_LOGI(TAG, "Hashanchor paused for BLE session");

    /* Active scan: eCandle BLE name is in the SCAN RESPONSE (main adv has only
     * mfg_data), so SCAN_REQ is required to receive the name and match it. */
    struct ble_gap_disc_params params = {
        .filter_duplicates = 1,
        .passive = 0,    /* active: need scan response for the "ECandle" name */
        .itvl = 0,       /* default */
        .window = 0,     /* default */
    };

    /* Stop advertising to free radio + memory for central scan */
    ble_gap_adv_stop();

    uint8_t own_addr_type;
    int rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_id_infer_auto failed: %d", rc);
        own_addr_type = BLE_OWN_ADDR_PUBLIC;
    }

    rc = ble_gap_disc(own_addr_type, 15000, &params, gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_disc failed: %d", rc);
        snprintf(s_result.error, sizeof(s_result.error), "scan: %d", rc);
        s_result.state = BLE_BUYER_ERROR;
        return ESP_FAIL;
    }
    return ESP_OK;
}

const ble_buyer_result_t *ble_buyer_get_result(void)
{
    return &s_result;
}

const char *ble_buyer_signer_address(void)
{
    return s_kp ? s_kp->eth_addr_hex : "";
}

/* Device's Solana address = base58(ed25519_pk), the owner/authority account in
 * the Solana x402 message M. Exposed via /api/boat so the cloud worker can use
 * THIS device's real pubkey as M's owner (replacing the devnet placeholder for
 * the mainnet/real-machine demo). Cached after first call (keypair is fixed). */
const char *ble_buyer_solana_address(void)
{
    static char s_sol_addr[48] = {0};
    if (!s_sol_addr[0] && s_kp)
        boat_sol_address(s_kp, s_sol_addr, sizeof(s_sol_addr));
    return s_sol_addr;
}

/* Solana slice-path diagnostics for /api/boat/buy: where the per-slice path
 * stops (see s_sol_step legend) + how many 0xEE03 reached the solana handler. */
const char *ble_buyer_solana_diag(void)
{
    static char buf[80];
    snprintf(buf, sizeof(buf), "ee03=%lu,step=%d,vret=%d,len=%d,pat=%d",
             (unsigned long)s_sol_ee03, s_sol_step, s_sol_verify_ret,
             s_sol_last_len, s_sol_pat_found);
    return buf;
}

void ble_buyer_cancel(void)
{
    if (s_auto_timer) xTimerStop(s_auto_timer, 0);
    if (s_result.state == BLE_BUYER_SCANNING) ble_gap_disc_cancel();
    if (s_conn != BLE_HS_CONN_HANDLE_NONE)
        ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
    stop_mining();
    s_result.auto_mode = 0;
    s_result.state = BLE_BUYER_IDLE;
    /* Explicit cancel = user wants to stop; do not auto-resume after reboot. */
    boat_auto_clear();
    session_ended();
}

#endif /* CONFIG_BT_NIMBLE_ROLE_CENTRAL */
