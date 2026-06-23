#ifndef BLE_BUYER_H_
#define BLE_BUYER_H_

#include "esp_err.h"
#include "boat_crypto.h"
#include "boat_nano.h"

#ifdef CONFIG_BT_NIMBLE_ROLE_CENTRAL

/* BLE buyer state machine (Demo: auto price + buy loop) */
typedef enum {
    BLE_BUYER_IDLE = 0,
    BLE_BUYER_SCANNING,          /* scanning for ECandle, reading price */
    BLE_BUYER_WAITING,           /* price too high, waiting for drop */
    BLE_BUYER_CONNECTING,
    BLE_BUYER_DISCOVERING,
    BLE_BUYER_READING_INFO,
    BLE_BUYER_NEGOTIATING,
    BLE_BUYER_STREAMING,         /* actively paying per slice + mining */
    BLE_BUYER_DECIDING,          /* session done, checking price */
    BLE_BUYER_COMPLETE,
    BLE_BUYER_ERROR,
} ble_buyer_state_t;

/* Session result + pricing info */
typedef struct {
    ble_buyer_state_t state;
    char seller_addr[43];        /* seller ETH address (payTo) */
    char seller_name[32];        /* BLE device name */
    uint64_t price_per_slice;    /* USDC base units from advertising/offer */
    uint64_t threshold;          /* profitability threshold (USDC base units/slice) */
    uint32_t slice_seconds;
    uint32_t max_slices;
    uint32_t slices_paid;        /* slices in current session */
    uint32_t total_sessions;     /* completed buy sessions */
    uint64_t total_paid;         /* total USDC paid (all sessions) */
    float total_wh;              /* total Wh received (all sessions) */
    int mining_active;           /* 1 if BM1370 is running */
    int auto_mode;               /* 1 if autonomous loop is running */
    int last_write_rc;           /* rc from last ble_gattc_write_flat */
    int last_write_len;          /* bytes written in last SlicePayment */
    int last_mtu;                /* negotiated MTU */
    uint16_t h_payment;          /* discovered SlicePayment handle */
    uint16_t h_request;          /* discovered StreamRequest handle */
    uint16_t svc_start;          /* 0xEE00 service start handle */
    uint16_t svc_end;            /* 0xEE00 service end handle */
    uint8_t seller_available_wh; /* from advertising */
    uint8_t seller_state;        /* from advertising (0=IDLE) */
    /* ---- BLE diagnostics (visible via /api/boat/buy, no serial needed) ---- */
    int      dbg_disc_reason;    /* last BLE disconnect reason */
    int      dbg_start_attempts; /* times do_write_stream_request() ran */
    int      dbg_start_rc;       /* rc of the last START ble_gattc_write_flat */
    uint16_t dbg_start_handle;   /* handle the START write targeted */
    char error[128];
} ble_buyer_result_t;

/* Initialize the BLE buyer module */
esp_err_t ble_buyer_init(const boat_keypair_t *kp);

/*
 * Start autonomous buy loop (Demo mode):
 * Continuously scan → check price → buy if profitable → repeat.
 * Stops only when cancelled or error.
 */
esp_err_t ble_buyer_start_auto(const char *device_name,
                                uint64_t threshold,
                                uint32_t max_slices,
                                uint32_t slice_seconds);

/* Start a single buy session (original behavior) */
esp_err_t ble_buyer_start(const char *device_name,
                           uint32_t max_slices,
                           uint32_t slice_seconds);

/* Select the Solana x402 rail for the next start (per-slice SPL TransferChecked,
 * device field-verifies + ed25519-signs the cloud-built message). Call BEFORE
 * ble_buyer_start_auto/start so the connect-time START carries the buyer pubkey.
 * on=0 restores the default (legacy Circle / MPP rail, selected per-offer). */
void ble_buyer_set_rail_solana(int on);

/* Get current session result */
const ble_buyer_result_t *ble_buyer_get_result(void);

/* Device signer address ("0x..."), == MPP channel authorizedSigner.
 * Pre-provision this in cloud before opening the StreamChannel (step 0). */
const char *ble_buyer_signer_address(void);

/* Device's Solana address (base58 of the ed25519 pubkey) = owner account in the
 * Solana x402 message. Exposed via /api/boat for the cloud worker (real owner
 * for mainnet, replacing the devnet placeholder). */
const char *ble_buyer_solana_address(void);

/* Solana slice-path diagnostics (string for /api/boat/buy): "ee03=N,step=N,vret=N".
 * step: 1=entered 2=past-pause 3=parsed 4=decoded 5=verified 6=signed 7=written;
 * negatives = failed there (-2 paused -3 parse -4 decode -5 overpay -6 verify-rej
 * -7 sign -8 write). ee03 = 0xEE03s that reached the solana handler. */
const char *ble_buyer_solana_diag(void);

/* Cancel ongoing session / auto loop */
void ble_buyer_cancel(void);

/* Resume auto loop from NVS-persisted params (call at boot after keypair init).
 * Returns ESP_ERR_NOT_FOUND if no persisted auto session. */
esp_err_t ble_buyer_resume_if_persisted(void);

/* Clear NVS persistence so next boot does NOT auto-resume. */
void boat_auto_clear(void);

#else

static inline esp_err_t ble_buyer_init(const boat_keypair_t *kp) { return ESP_OK; }
static inline esp_err_t ble_buyer_start_auto(const char *n, uint64_t t, uint32_t m, uint32_t s) { return ESP_OK; }
static inline esp_err_t ble_buyer_start(const char *n, uint32_t m, uint32_t s) { return ESP_OK; }
static inline void ble_buyer_set_rail_solana(int on) {}
static inline const void *ble_buyer_get_result(void) { return NULL; }
static inline const char *ble_buyer_signer_address(void) { return ""; }
static inline const char *ble_buyer_solana_address(void) { return ""; }
static inline const char *ble_buyer_solana_diag(void) { return ""; }
static inline void ble_buyer_cancel(void) {}
static inline esp_err_t ble_buyer_resume_if_persisted(void) { return ESP_OK; }
static inline void boat_auto_clear(void) {}

#endif
#endif
