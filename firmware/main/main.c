// Atom S3 Lite -> Helix V8 MK2 : hote USB CDC-ACM + controle en BLE. LECTURE SEULE pour l'instant.
// BLE "Helix-remote" : service custom avec 3 caracteristiques
//   LOG (lecture longue) : fin du journal ; CMD (ecriture) : trame brute, seules les LECTURES (42 .. F6 ..) sont acceptees ;
//   STATUS (lecture) : 2 octets [etat V8 (0 attente, 1 ouvert, 2 erreur), iPhone connecte (0/1)].
// LED : blanc = demarrage ; orange = attente V8 ; vert = V8 ouvert ; rouge = erreur ; rouge clignotant rapide = echec init ;
//       bref eclair bleu toutes les 2 s si un telephone est connecte en BLE.
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include <math.h>
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"
#include "secret.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "usb/usb_host.h"
#include "usb/cdc_acm_host.h"
#include "led_strip.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#define V8_VID 0x2E4F
#define V8_PID 0x2001
static const char *TAG = "atom-v8";

enum { ST_WAIT = 0, ST_OPEN = 1, ST_ERR = 2, ST_INITFAIL = 3 };
static volatile int v8_state = ST_WAIT;
static volatile bool ble_conn = false;

// ---- journal circulaire ----
#define LOG_SZ 4096
static char logbuf[LOG_SZ]; static size_t log_head = 0; static bool log_full = false;
static portMUX_TYPE log_mux = portMUX_INITIALIZER_UNLOCKED;
static int (*orig_vprintf)(const char *, va_list);
static int log_vprintf(const char *fmt, va_list ap) {
    char line[200]; va_list ap2; va_copy(ap2, ap);
    int n = vsnprintf(line, sizeof line, fmt, ap2); va_end(ap2);
    if (n > 0) {
        if (n >= (int)sizeof line) n = sizeof line - 1;
        portENTER_CRITICAL(&log_mux);
        for (int i = 0; i < n; i++) { char c = line[i]; if (c == '\033') continue; logbuf[log_head] = c; log_head = (log_head + 1) % LOG_SZ; if (!log_head) log_full = true; }
        portEXIT_CRITICAL(&log_mux);
    }
    return orig_vprintf ? orig_vprintf(fmt, ap) : n;
}
static size_t log_tail(char *out, size_t max) {
    portENTER_CRITICAL(&log_mux);
    size_t len = log_full ? LOG_SZ : log_head, start = log_full ? log_head : 0;
    size_t n = len < max ? len : max, from = len - n;
    for (size_t i = 0; i < n; i++) out[i] = logbuf[(start + from + i) % LOG_SZ];
    portEXIT_CRITICAL(&log_mux);
    return n;
}

// ---- LED ----
static led_strip_handle_t led;
static void set_led(int r, int g, int b) { if (led) { led_strip_set_pixel(led, 0, r, g, b); led_strip_refresh(led); } }
static volatile int ota_state_led = 0;
static void led_task(void *arg) {
    int t = 0;
    for (;;) {
        t = (t + 1) % 20;  // 20 x 100 ms = 2 s
        if (ota_state_led == 1) set_led(20, 0, 20); else
        if (v8_state == ST_INITFAIL) { if (t % 2) set_led(30, 0, 0); else set_led(0, 0, 0); }
        else if (ble_conn && t == 0) set_led(0, 0, 30);
        else if (v8_state == ST_OPEN) set_led(0, 20, 0);
        else if (v8_state == ST_ERR) set_led(25, 0, 0);
        else set_led(25, 10, 0);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

// ---- USB ----
static cdc_acm_dev_hdl_t v8 = NULL;
static SemaphoreHandle_t dev_sem;
static void hexlog(const char *tag, const uint8_t *d, size_t n) {
    char s[3 * 48 + 4]; size_t m = n > 48 ? 48 : n;
    for (size_t i = 0; i < m; i++) sprintf(s + 3 * i, "%02X ", d[i]);
    s[3 * m] = 0; ESP_LOGI(TAG, "%s (%u o) : %s%s", tag, (unsigned)n, s, n > m ? "..." : "");
}
static uint8_t last_rx[480]; static volatile size_t last_rx_len = 0;
static volatile int expect_ack = 0;
static bool rx_cb(const uint8_t *data, size_t len, void *arg) {
    if (len == 10 && data[0] == 0x43 && data[1] == 0x05 && expect_ack > 0) { expect_ack--; return true; }
    if (len > 0) {
        size_t room = sizeof last_rx - last_rx_len; size_t k = len < room ? len : room;
        memcpy(last_rx + last_rx_len, data, k); last_rx_len += k;
        hexlog("RX V8", data, len);
    }
    return true;
}
static volatile bool v8_new_open = false;
static void ev_cb(const cdc_acm_host_dev_event_data_t *ev, void *arg) {
    if (ev->type == CDC_ACM_HOST_DEVICE_DISCONNECTED) {
        ESP_LOGW(TAG, "V8 deconnecte"); cdc_acm_host_close(ev->data.cdc_hdl); v8 = NULL; v8_state = ST_WAIT; xSemaphoreGive(dev_sem);
    } else if (ev->type == CDC_ACM_HOST_ERROR) { v8_state = ST_ERR; ESP_LOGE(TAG, "erreur CDC %d", ev->data.error); }
}
static void usb_lib_task(void *arg) {
    for (;;) { uint32_t f; usb_host_lib_handle_events(portMAX_DELAY, &f);
        if (f & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) usb_host_device_free_all(); }
}
static void usb_task(void *arg) {
    const cdc_acm_host_device_config_t cfg = { .connection_timeout_ms = 1000, .out_buffer_size = 512,
        .in_buffer_size = 512, .event_cb = ev_cb, .data_cb = rx_cb, .user_arg = NULL };
    for (;;) {
        ESP_LOGI(TAG, "attente du V8 (VID %04X PID %04X)", V8_VID, V8_PID);
        esp_err_t e = cdc_acm_host_open(V8_VID, V8_PID, 0, &cfg, &v8);
        if (e != ESP_OK) { vTaskDelay(pdMS_TO_TICKS(2000)); continue; }
        v8_state = ST_OPEN; v8_new_open = true; ESP_LOGI(TAG, "V8 ouvert"); cdc_acm_host_desc_print(v8);
        cdc_acm_line_coding_t lc; if (cdc_acm_host_line_coding_get(v8, &lc) == ESP_OK)
            ESP_LOGI(TAG, "line coding %u bauds %u/%u/%u", (unsigned)lc.dwDTERate, lc.bDataBits, lc.bParityType, lc.bCharFormat);
        xSemaphoreTake(dev_sem, portMAX_DELAY);
    }
}


// ---- Controleur : etat persistant, gains, profils, OTA ----
#define MUTE0 10290
#define GAIN_CAP 0x0050F44Fu
typedef struct { int8_t vol_db; uint8_t muted; int8_t sub_db; int8_t bal_db; uint8_t setup; } st_t;
static st_t S = {0, 0, 0, 0, 0};
static uint32_t base[8]; static volatile bool base_ok = false; static volatile bool atom_busy = false;
static volatile bool dirty = false; static TickType_t dirty_at = 0;
static SemaphoreHandle_t rd_mx;
typedef struct { uint8_t d[24]; uint8_t n; } cm_t;
static QueueHandle_t ctlq;

static void nvs_save_state(void) { nvs_handle_t h; if (nvs_open("v8", NVS_READWRITE, &h) == ESP_OK) { nvs_set_blob(h, "st", &S, sizeof S); nvs_commit(h); nvs_close(h); } }
static void nvs_load_state(void) { nvs_handle_t h; size_t n = sizeof S; st_t t; if (nvs_open("v8", NVS_READONLY, &h) == ESP_OK) { if (nvs_get_blob(h, "st", &t, &n) == ESP_OK && n == sizeof t) S = t; nvs_close(h); } }
static void nvs_save_base(int idx) { nvs_handle_t h; char k[4]; snprintf(k, sizeof k, "b%d", idx); if (nvs_open("v8", NVS_READWRITE, &h) == ESP_OK) { nvs_set_blob(h, k, base, sizeof base); nvs_commit(h); nvs_close(h); } }
static bool nvs_load_base(int idx) { nvs_handle_t h; char k[4]; size_t n = sizeof base; bool ok = false; snprintf(k, sizeof k, "b%d", idx); if (nvs_open("v8", NVS_READONLY, &h) == ESP_OK) { ok = (nvs_get_blob(h, k, base, &n) == ESP_OK && n == sizeof base); nvs_close(h); } return ok; }

static size_t build_frame(uint8_t *out, const uint8_t *pl, size_t n) {
    out[0] = 0x42; out[1] = n + 1; out[2] = (uint8_t)~(n + 1); out[3] = 1; memcpy(out + 4, pl, n);
    uint8_t sum = 0; for (size_t i = 0; i < n; i++) sum += pl[i]; out[4 + n] = sum; return n + 5;
}
static esp_err_t v8_tx(const uint8_t *f, size_t n) { if (!v8) return ESP_FAIL; return cdc_acm_host_data_tx_blocking(v8, (uint8_t *)f, n, 1000); }
static esp_err_t v8_write_cell(uint16_t addr, uint32_t val) {
    if (addr < MUTE0 || addr > MUTE0 + 7 || val > GAIN_CAP) return ESP_FAIL;   // le controleur n'ecrit que les 8 gains, plafonnes
    uint8_t pl[9] = {3, 0, 0, (uint8_t)(addr >> 8), (uint8_t)addr, (uint8_t)(val >> 24), (uint8_t)(val >> 16), (uint8_t)(val >> 8), (uint8_t)val};
    uint8_t f[16]; size_t n = build_frame(f, pl, 9); expect_ack++; return v8_tx(f, n);
}
static bool v8_request(const uint8_t *pl, size_t pn, uint8_t *resp, size_t *rn, int timeout_ms) {
    bool ok = false; xSemaphoreTake(rd_mx, portMAX_DELAY);
    uint8_t f[24]; size_t n = build_frame(f, pl, pn); last_rx_len = 0;
    if (v8_tx(f, n) == ESP_OK) {
        for (int t = 0; t < timeout_ms; t += 10) {
            size_t l = last_rx_len;
            if (l >= 5 && l >= (size_t)last_rx[1] + 5) { memcpy(resp, last_rx, l); *rn = l; ok = true; break; }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    xSemaphoreGive(rd_mx); return ok;
}
static bool v8_read_cell(uint16_t addr, uint32_t *val) {
    uint8_t pl[8] = {2, 0, (uint8_t)(addr >> 8), (uint8_t)addr, 0, 0, 0, 0}, r[64]; size_t rn;
    if (!v8_request(pl, 8, r, &rn, 400) || rn < 9 || r[0] != 0x43 || r[4] != 0x02) return false;
    *val = ((uint32_t)r[rn - 5] << 24) | ((uint32_t)r[rn - 4] << 16) | ((uint32_t)r[rn - 3] << 8) | r[rn - 2]; return true;
}
static int get_setup(void) {
    uint8_t pl[2] = {0x28, 0x40}, r[32]; size_t rn;
    if (!v8_request(pl, 2, r, &rn, 400) || rn < 8 || r[4] != 0x28) return 0; return r[6];
}
static bool read_base(void) {
    uint32_t b[8]; bool any = false;
    for (int i = 0; i < 8; i++) { if (!v8_read_cell(MUTE0 + i, &b[i])) return false; if (b[i]) any = true; }
    if (!any) return false; memcpy(base, b, sizeof base); base_ok = true; return true;
}
static float bal_adj(int i) {
    if (S.bal_db > 0 && (i == 0 || i == 2 || i == 4)) return -(float)S.bal_db;   // gauche = A, C, E (a verifier a l'oreille)
    if (S.bal_db < 0 && (i == 1 || i == 3 || i == 5)) return (float)S.bal_db;    // droite = B, D, F
    return 0;
}
static void apply_now(float extra_db) {
    for (int i = 0; i < 8; i++) {
        uint32_t v = 0;
        if (!S.muted) {
            float db = (float)S.vol_db + extra_db + (i == 7 ? (float)S.sub_db : 0.f) + bal_adj(i);
            float f = (float)base[i] * powf(10.f, db / 20.f);
            v = f > (float)GAIN_CAP ? GAIN_CAP : (uint32_t)f; if (v > base[i]) v = base[i];
        }
        v8_write_cell(MUTE0 + i, v); vTaskDelay(pdMS_TO_TICKS(4));
    }
}
static void ramp_up(void) { for (int k = 0; k <= 5; k++) { apply_now(-40.f * (5 - k) / 5.f); vTaskDelay(pdMS_TO_TICKS(60)); } }
static void do_setup(int idx) {
    atom_busy = true; ESP_LOGI(TAG, "profil %d demande", idx);
    if (get_setup() == idx) {   // deja actif : le V8 ignore la reselection, on ne touche pas aux gains
        S.setup = idx;
        if (!base_ok && !nvs_load_base(idx)) { if (S.vol_db == 0 && !S.muted && read_base()) nvs_save_base(idx); } else base_ok = true;
        if (base_ok) apply_now(0); else ESP_LOGE(TAG, "gains inconnus (profil deja actif)");
        nvs_save_state(); atom_busy = false; return;
    }
    bool was_ok = base_ok;
    if (was_ok) for (int i = 0; i < 8; i++) { v8_write_cell(MUTE0 + i, 0); vTaskDelay(pdMS_TO_TICKS(5)); }
    uint8_t pl[8] = {0x1F, 0, 0, 9, 0, (uint8_t)(idx - 1), 0, 0}, f[16]; size_t n = build_frame(f, pl, 8); v8_tx(f, n);
    vTaskDelay(pdMS_TO_TICKS(300));
    int cur = 0; for (int t = 0; t < 30; t++) { cur = get_setup(); if (cur == idx) break; vTaskDelay(pdMS_TO_TICKS(150)); }
    if (cur != idx) { ESP_LOGE(TAG, "profil %d non charge (courant %d)", idx, cur); if (was_ok) apply_now(0); atom_busy = false; return; }
    S.setup = idx; base_ok = false;
    for (int t = 0; t < 4 && !base_ok; t++) { if (!read_base()) vTaskDelay(pdMS_TO_TICKS(400)); }
    if (base_ok) { nvs_save_base(idx); ramp_up(); } else ESP_LOGE(TAG, "lecture des gains impossible");
    nvs_save_state(); atom_busy = false;
}
static void boot_sequence(void) {
    atom_busy = true; vTaskDelay(pdMS_TO_TICKS(2500));
    int cur = 0; for (int t = 0; t < 6 && !cur; t++) { cur = get_setup(); if (!cur) vTaskDelay(pdMS_TO_TICKS(500)); }
    if (!cur) { ESP_LOGE(TAG, "setup courant illisible"); atom_busy = false; return; }
    if (S.setup >= 1 && S.setup != cur) { atom_busy = false; do_setup(S.setup); return; }
    S.setup = cur; base_ok = false;
    if (nvs_load_base(cur)) base_ok = true; else if (read_base()) nvs_save_base(cur);
    if (base_ok) ramp_up(); else ESP_LOGE(TAG, "gains inconnus");
    atom_busy = false;
}

// ---- EQ de sortie : ecriture securisee (v8) ----
// Cellules MOD_EQUALIZER_EQ_<o>1_ALG0_STAGE<n>_{B0,B1,B2,A1,A2} : B0 = 8732 + 75*o + 5*n, B1 = B0-1, B2 = B0-2, A1 = B0+2, A2 = B0+1.
// Securite (incident du 18/12) : sortie coupee pendant l'ecriture, ordre A2,A1,B2,B1,B0, relecture de chaque cellule,
// refus d'un biquad instable ou hors bornes, etage remis a plat si une relecture echoue, gain retabli a la fin.
static const int8_t EQ_OFF[5] = {0, -1, -2, 2, 1};   // B0,B1,B2,A1,A2
static bool v8_write_raw(uint16_t addr, uint32_t val) {
    uint8_t pl[9] = {3, 0, 0, (uint8_t)(addr >> 8), (uint8_t)addr, (uint8_t)(val >> 24), (uint8_t)(val >> 16), (uint8_t)(val >> 8), (uint8_t)val};
    uint8_t f[16]; size_t n = build_frame(f, pl, 9); expect_ack++; return v8_tx(f, n) == ESP_OK;
}
static bool eq_ok(const uint32_t *w) {
    const int32_t ONE = 0x01000000;
    for (int i = 0; i < 3; i++) { int32_t b = (int32_t)w[i]; if (b > 8 * ONE || b < -8 * ONE) return false; }
    int32_t a1 = (int32_t)w[3], a2 = (int32_t)w[4];
    if (a2 <= -ONE || a2 >= ONE) return false;
    int32_t lim = ONE - a2; return a1 < lim && a1 > -lim;
}
static bool eq_stage(int o, int n, const uint32_t *w) {
    static const int ORD[5] = {4, 3, 2, 1, 0};   // A2, A1, B2, B1, B0
    int b0 = 8732 + 75 * o + 5 * n;
    for (int k = 0; k < 5; k++) {
        int i = ORD[k]; uint16_t a = (uint16_t)(b0 + EQ_OFF[i]); uint32_t r = 0;
        v8_write_raw(a, w[i]); vTaskDelay(pdMS_TO_TICKS(5));
        if (!v8_read_cell(a, &r) || r != w[i]) { ESP_LOGE(TAG, "EQ : relecture differente cellule %u", a); return false; }
    }
    return true;
}
static void eq_run(int o, int s0, int s1, const uint32_t *w) {
    static const uint32_t FLAT[5] = {0x01000000, 0, 0, 0, 0};
    if (o < 0 || o > 7 || s0 < 0 || s1 > 14 || s0 > s1) return;
    if (w && !eq_ok(w)) { ESP_LOGE(TAG, "EQ refuse : coefficients hors bornes ou instables"); return; }
    atom_busy = true; uint32_t g = 0;
    if (!v8_read_cell(MUTE0 + o, &g)) { ESP_LOGE(TAG, "EQ : gain illisible"); atom_busy = false; return; }
    v8_write_cell(MUTE0 + o, 0); vTaskDelay(pdMS_TO_TICKS(50));
    bool ok = true;
    for (int n = s0; n <= s1 && ok; n++) ok = eq_stage(o, n, w ? w : FLAT);
    if (!ok) for (int n = s0; n <= s1; n++) eq_stage(o, n, FLAT);
    vTaskDelay(pdMS_TO_TICKS(50));
    v8_write_cell(MUTE0 + o, g > GAIN_CAP ? GAIN_CAP : g);
    ESP_LOGI(TAG, "EQ sortie %d etages %d..%d : %s", o, s0, s1, ok ? "ok" : "ECHEC (remis a plat)");
    atom_busy = false;
}
static void ctl_task(void *arg) {
    TickType_t t0 = xTaskGetTickCount(); bool marked = false;
    for (;;) {
        if (v8_new_open) { v8_new_open = false; if (v8) boot_sequence(); }
        cm_t m;
        if (xQueueReceive(ctlq, &m, pdMS_TO_TICKS(200)) == pdTRUE && v8 && !atom_busy) {
            if (m.d[0] == 1 && m.n >= 5) {
                int v = (int8_t)m.d[1], sb = (int8_t)m.d[3], bl = (int8_t)m.d[4];
                S.vol_db = v < -60 ? -60 : v > 0 ? 0 : v; S.muted = m.d[2] ? 1 : 0;
                S.sub_db = sb < -30 ? -30 : sb > 0 ? 0 : sb; S.bal_db = bl < -12 ? -12 : bl > 12 ? 12 : bl;
                if (base_ok) apply_now(0); else ESP_LOGW(TAG, "gains inconnus : reglage ignore");
                dirty = true; dirty_at = xTaskGetTickCount();
            } else if (m.d[0] == 2 && m.n >= 2 && m.d[1] >= 1 && m.d[1] <= 10) do_setup(m.d[1]);
            else if (m.d[0] == 4 && m.n == 23) {   // 04 sortie etage B0 B1 B2 A1 A2 (5 x 4 octets BE)
                uint32_t w[5]; for (int i = 0; i < 5; i++) w[i] = ((uint32_t)m.d[3 + 4*i] << 24) | ((uint32_t)m.d[4 + 4*i] << 16) | ((uint32_t)m.d[5 + 4*i] << 8) | m.d[6 + 4*i];
                eq_run(m.d[1], m.d[2], m.d[2], w);
            } else if (m.d[0] == 5 && m.n == 2) eq_run(m.d[1], 0, 14, NULL);   // 05 sortie : 15 etages a plat
            else if (m.d[0] == 3) { int c = S.setup >= 1 ? S.setup : get_setup(); if (c >= 1) do_setup(c); }
        }
        if (dirty && xTaskGetTickCount() - dirty_at > pdMS_TO_TICKS(3000)) { dirty = false; nvs_save_state(); }
        if (!marked && xTaskGetTickCount() - t0 > pdMS_TO_TICKS(20000)) { esp_ota_mark_app_valid_cancel_rollback(); marked = true; ESP_LOGI(TAG, "firmware valide"); }
    }
}
// OTA par BLE : signee (HMAC-SHA256 de taille+hash, cle dans secret.h), image controlee par SHA-256
static struct { int state; const esp_partition_t *part; esp_ota_handle_t h; uint32_t size, recv; mbedtls_sha256_context sha; uint8_t want[32]; } ota;
static void reboot_task(void *a) { vTaskDelay(pdMS_TO_TICKS(1500)); esp_restart(); }
static void ota_abort(void) { if (ota.state == 1) esp_ota_abort(ota.h); ota.state = 0; ota_state_led = 0; }

// ---- BLE ----
static uint8_t own_addr_type;
static const ble_uuid128_t svc_uuid = BLE_UUID128_INIT(0x10,0x8e,0x01,0x00,0x41,0x54,0x46,0x00,0x56,0x38,0x00,0x00,0x00,0x00,0x54,0x45);
static const ble_uuid128_t log_uuid = BLE_UUID128_INIT(0x11,0x8e,0x01,0x00,0x41,0x54,0x46,0x00,0x56,0x38,0x00,0x00,0x00,0x00,0x54,0x45);
static const ble_uuid128_t cmd_uuid = BLE_UUID128_INIT(0x12,0x8e,0x01,0x00,0x41,0x54,0x46,0x00,0x56,0x38,0x00,0x00,0x00,0x00,0x54,0x45);
static const ble_uuid128_t rx_uuid = BLE_UUID128_INIT(0x14,0x8e,0x01,0x00,0x41,0x54,0x46,0x00,0x56,0x38,0x00,0x00,0x00,0x00,0x54,0x45);
#define U128(n) BLE_UUID128_INIT(n,0x8e,0x01,0x00,0x41,0x54,0x46,0x00,0x56,0x38,0x00,0x00,0x00,0x00,0x54,0x45)
static const ble_uuid128_t ctrl_uuid = U128(0x15), state_uuid = U128(0x16), otac_uuid = U128(0x17), otad_uuid = U128(0x18);
static const ble_uuid128_t st_uuid  = BLE_UUID128_INIT(0x13,0x8e,0x01,0x00,0x41,0x54,0x46,0x00,0x56,0x38,0x00,0x00,0x00,0x00,0x54,0x45);

static int log_access(uint16_t ch, uint16_t ah, struct ble_gatt_access_ctxt *c, void *arg) {
    char buf[600]; size_t n = log_tail(buf, sizeof buf);
    return os_mbuf_append(c->om, buf, n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}
static int rx_access(uint16_t ch, uint16_t ah, struct ble_gatt_access_ctxt *c, void *arg) {
    return os_mbuf_append(c->om, last_rx, last_rx_len) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}
static int st_access(uint16_t ch, uint16_t ah, struct ble_gatt_access_ctxt *c, void *arg) {
    uint8_t s[2] = { (uint8_t)v8_state, ble_conn ? 1 : 0 };
    return os_mbuf_append(c->om, s, 2) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}
/* Ecritures autorisees (payload 03 00 00 <addr16> <data32 BE>), cadre 42 0A F5 01 ... SUM :
 *  - gains de sortie MOD_OUTPUTMUTE_ALG0_MUTE0..7 : adresses 10290..10297, valeur <= 0x0050F44F (-10 dB, plafond setup banc)
 *  - matrice digitale OPTOMIXER VOL 0000..0901 : adresses 6504..6523, valeur <= 0x01000000 (0 dB)
 * Tout le reste est refuse. Checksum recalcule. */
static int write_allowed(const uint8_t *f, uint16_t n) {
    if (n != 14 || f[0] != 0x42 || f[1] != 0x0A || f[2] != 0xF5 || f[3] != 0x01) return 0;
    if (f[4] != 0x03 || f[5] != 0x00 || f[6] != 0x00) return 0;
    uint8_t sum = 0; for (int i = 4; i < 13; i++) sum += f[i];
    if (sum != f[13]) return 0;
    uint16_t addr = ((uint16_t)f[7] << 8) | f[8];
    uint32_t val = ((uint32_t)f[9] << 24) | ((uint32_t)f[10] << 16) | ((uint32_t)f[11] << 8) | f[12];
    if (addr >= 10290 && addr <= 10297) return val <= 0x0050F44Fu;
    if (addr >= 6504 && addr <= 6523) return val <= 0x01000000u;
    return 0;
}
static int cmd_access(uint16_t ch, uint16_t ah, struct ble_gatt_access_ctxt *c, void *arg) {
    uint8_t fr[128]; uint16_t n = 0;
    if (ble_hs_mbuf_to_flat(c->om, fr, sizeof fr, &n) != 0) return BLE_ATT_ERR_UNLIKELY;
    if (!v8) { ESP_LOGW(TAG, "CMD refusee : V8 non connecte"); return BLE_ATT_ERR_UNLIKELY; }
    if (atom_busy) return BLE_ATT_ERR_UNLIKELY;   // l'Atom parle deja au V8 (profil en cours)
    static const uint8_t IDENT[7] = {0x42,0x03,0xFC,0x01,0x08,0x01,0x09};
    int is_ident = (n == 7 && memcmp(fr, IDENT, 7) == 0);
    static const uint8_t GET40[6] = {0x42,0x03,0xFC,0x01,0x28,0x40};
    static const uint8_t GET50[6] = {0x42,0x03,0xFC,0x01,0x28,0x50};
    int is_get = (n == 7 && ((memcmp(fr, GET40, 6) == 0 && fr[6] == 0x68) || (memcmp(fr, GET50, 6) == 0 && fr[6] == 0x78)));
    int is_read = (n == 13 && fr[0] == 0x42 && fr[1] == 0x09 && fr[2] == 0xF6 && fr[3] == 0x01 && fr[4] == 0x02);
    is_ident = is_ident || is_get;
    int is_write = write_allowed(fr, n);
    /* selection de setup : 1F 00 00 09 00 <idx> 00 00, idx 0 ou 1 (slots 1 et 2) */
    int is_setup = (n == 13 && fr[0] == 0x42 && fr[1] == 0x09 && fr[2] == 0xF6 && fr[3] == 0x01 && fr[4] == 0x1F && fr[5] == 0 && fr[6] == 0 && fr[7] == 0x09 && fr[8] == 0 && fr[9] <= 9 && fr[10] == 0 && fr[11] == 0 && fr[12] == (uint8_t)(0x1F + 0x09 + fr[9]));
    if (is_write || is_setup) is_ident = 1;
    if (!is_ident && !is_read) { ESP_LOGW(TAG, "CMD REFUSEE : seuls identify, GET 40/50, lectures F6 et ecritures gain/matrice plafonnees sont autorises"); return BLE_ATT_ERR_WRITE_NOT_PERMITTED; }
    last_rx_len = 0; hexlog("TX V8", fr, n);
    return cdc_acm_host_data_tx_blocking(v8, fr, n, 1000) == ESP_OK ? 0 : BLE_ATT_ERR_UNLIKELY;
}
static int ctrl_access(uint16_t ch, uint16_t ah, struct ble_gatt_access_ctxt *c, void *arg) {
    cm_t m; memset(&m, 0, sizeof m); uint8_t b[24]; uint16_t n = 0;
    if (ble_hs_mbuf_to_flat(c->om, b, sizeof b, &n) != 0 || n < 1) return BLE_ATT_ERR_UNLIKELY;
    m.n = n > 24 ? 24 : n; memcpy(m.d, b, m.n); xQueueSend(ctlq, &m, 0); return 0;
}
static int state_access(uint16_t ch, uint16_t ah, struct ble_gatt_access_ctxt *c, void *arg) {
    uint8_t s[8] = { (uint8_t)S.vol_db, S.muted, (uint8_t)S.sub_db, (uint8_t)S.bal_db, S.setup, atom_busy ? 1 : 0, (uint8_t)v8_state, base_ok ? 1 : 0 };
    return os_mbuf_append(c->om, s, sizeof s) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}
static int otac_access(uint16_t ch, uint16_t ah, struct ble_gatt_access_ctxt *c, void *arg) {
    if (c->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        uint8_t s[5] = { (uint8_t)ota.state, (uint8_t)ota.recv, (uint8_t)(ota.recv >> 8), (uint8_t)(ota.recv >> 16), (uint8_t)(ota.recv >> 24) };
        return os_mbuf_append(c->om, s, 5) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    uint8_t b[80]; uint16_t n = 0;
    if (ble_hs_mbuf_to_flat(c->om, b, sizeof b, &n) != 0 || n < 1) return BLE_ATT_ERR_UNLIKELY;
    if (b[0] == 'S' && n == 69) {
        uint8_t in[40], mac[32]; memcpy(in, "OTA1", 4); memcpy(in + 4, b + 1, 4); memcpy(in + 8, b + 5, 32);
        mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), OTA_KEY, 32, in, 40, mac);
        uint8_t diff = 0; for (int i = 0; i < 32; i++) diff |= mac[i] ^ b[37 + i];
        if (diff) { ESP_LOGE(TAG, "OTA refusee : signature invalide"); ota.state = 3; return BLE_ATT_ERR_WRITE_NOT_PERMITTED; }
        ota_abort();
        ota.size = (uint32_t)b[1] | ((uint32_t)b[2] << 8) | ((uint32_t)b[3] << 16) | ((uint32_t)b[4] << 24); memcpy(ota.want, b + 5, 32);
        ota.part = esp_ota_get_next_update_partition(NULL);
        if (!ota.part || ota.size == 0 || ota.size > ota.part->size || esp_ota_begin(ota.part, OTA_WITH_SEQUENTIAL_WRITES, &ota.h) != ESP_OK) { ota.state = 3; return BLE_ATT_ERR_UNLIKELY; }
        mbedtls_sha256_init(&ota.sha); mbedtls_sha256_starts(&ota.sha, 0); ota.recv = 0; ota.state = 1; ota_state_led = 1;
        ESP_LOGI(TAG, "OTA demarree : %u octets", (unsigned)ota.size); return 0;
    }
    if (b[0] == 'E') {
        if (ota.state != 1 || ota.recv != ota.size) { ESP_LOGE(TAG, "OTA incomplete"); ota_abort(); ota.state = 3; return BLE_ATT_ERR_UNLIKELY; }
        uint8_t h[32]; mbedtls_sha256_finish(&ota.sha, h);
        if (memcmp(h, ota.want, 32) != 0) { ESP_LOGE(TAG, "OTA : hash different"); esp_ota_abort(ota.h); ota.state = 3; ota_state_led = 0; return BLE_ATT_ERR_UNLIKELY; }
        if (esp_ota_end(ota.h) != ESP_OK || esp_ota_set_boot_partition(ota.part) != ESP_OK) { ota.state = 3; ota_state_led = 0; return BLE_ATT_ERR_UNLIKELY; }
        ota.state = 2; ESP_LOGI(TAG, "OTA ok : redemarrage"); xTaskCreate(reboot_task, "reboot", 2048, NULL, 5, NULL); return 0;
    }
    if (b[0] == 'A') { ota_abort(); return 0; }
    return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
}
static int otad_access(uint16_t ch, uint16_t ah, struct ble_gatt_access_ctxt *c, void *arg) {
    uint8_t b[256]; uint16_t n = 0;
    if (ota.state != 1) return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    if (ble_hs_mbuf_to_flat(c->om, b, sizeof b, &n) != 0 || n < 1 || ota.recv + n > ota.size) { ota_abort(); ota.state = 3; return BLE_ATT_ERR_UNLIKELY; }
    if (esp_ota_write(ota.h, b, n) != ESP_OK) { ota_abort(); ota.state = 3; return BLE_ATT_ERR_UNLIKELY; }
    mbedtls_sha256_update(&ota.sha, b, n); ota.recv += n; return 0;
}
static const struct ble_gatt_svc_def gatt_svcs[] = {
    { .type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &svc_uuid.u, .characteristics = (struct ble_gatt_chr_def[]) {
        { .uuid = &log_uuid.u, .access_cb = log_access, .flags = BLE_GATT_CHR_F_READ },
        { .uuid = &cmd_uuid.u, .access_cb = cmd_access, .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP },
        { .uuid = &st_uuid.u,  .access_cb = st_access,  .flags = BLE_GATT_CHR_F_READ },
        { .uuid = &rx_uuid.u,  .access_cb = rx_access,  .flags = BLE_GATT_CHR_F_READ },
        { .uuid = &ctrl_uuid.u, .access_cb = ctrl_access, .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP },
        { .uuid = &state_uuid.u, .access_cb = state_access, .flags = BLE_GATT_CHR_F_READ },
        { .uuid = &otac_uuid.u, .access_cb = otac_access, .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_READ },
        { .uuid = &otad_uuid.u, .access_cb = otad_access, .flags = BLE_GATT_CHR_F_WRITE },
        { 0 } } },
    { 0 }
};
static void advertise(void);
static int gap_event(struct ble_gap_event *ev, void *arg) {
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT: ble_conn = (ev->connect.status == 0); ESP_LOGI(TAG, "BLE %s", ble_conn ? "connecte" : "echec connexion"); if (!ble_conn) advertise(); break;
    case BLE_GAP_EVENT_DISCONNECT: ble_conn = false; ESP_LOGI(TAG, "BLE deconnecte"); advertise(); break;
    case BLE_GAP_EVENT_ADV_COMPLETE: advertise(); break;
    default: break;
    }
    return 0;
}
static void advertise(void) {
    struct ble_hs_adv_fields f; memset(&f, 0, sizeof f);
    const char *name = ble_svc_gap_device_name();
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    f.name = (uint8_t *)name; f.name_len = strlen(name); f.name_is_complete = 1;
    ble_gap_adv_set_fields(&f);
    struct ble_gap_adv_params p; memset(&p, 0, sizeof p); p.conn_mode = BLE_GAP_CONN_MODE_UND; p.disc_mode = BLE_GAP_DISC_MODE_GEN;
    int rc = ble_gap_adv_start(own_addr_type, NULL, BLE_HS_FOREVER, &p, gap_event, NULL);
    if (rc != 0) ESP_LOGE(TAG, "adv_start rc=%d", rc);
}
static void on_sync(void) { ble_hs_util_ensure_addr(0); ble_hs_id_infer_auto(0, &own_addr_type); advertise(); ESP_LOGI(TAG, "BLE pret : Helix-remote"); }
static void host_task(void *p) { nimble_port_run(); nimble_port_freertos_deinit(); }

void app_main(void) {
    orig_vprintf = esp_log_set_vprintf(log_vprintf);
    led_strip_config_t lc = { .strip_gpio_num = 35, .max_leds = 1 }; led_strip_rmt_config_t rc = { .resolution_hz = 10 * 1000 * 1000 };
    if (led_strip_new_rmt_device(&lc, &rc, &led) == ESP_OK) set_led(30, 30, 30);
    xTaskCreate(led_task, "led", 3072, NULL, 3, NULL);
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) { nvs_flash_erase(); e = nvs_flash_init(); }
    nvs_load_state();
    dev_sem = xSemaphoreCreateBinary(); rd_mx = xSemaphoreCreateMutex(); ctlq = xQueueCreate(8, sizeof(cm_t));
    if (e != ESP_OK || nimble_port_init() != ESP_OK) { v8_state = ST_INITFAIL; return; }
    ble_hs_cfg.sync_cb = on_sync;
    ble_svc_gap_init(); ble_svc_gatt_init();
    if (ble_gatts_count_cfg(gatt_svcs) != 0 || ble_gatts_add_svcs(gatt_svcs) != 0) { v8_state = ST_INITFAIL; return; }
    ble_svc_gap_device_name_set("Helix-remote");
    nimble_port_freertos_init(host_task);
    const usb_host_config_t uc = { .skip_phy_setup = false, .intr_flags = ESP_INTR_FLAG_LEVEL1 };
    if (usb_host_install(&uc) != ESP_OK) { v8_state = ST_INITFAIL; return; }
    xTaskCreate(usb_lib_task, "usb_lib", 4096, NULL, 10, NULL);
    if (cdc_acm_host_install(NULL) != ESP_OK) { v8_state = ST_INITFAIL; return; }
    xTaskCreate(usb_task, "usb_v8", 6144, NULL, 5, NULL);
    xTaskCreate(ctl_task, "ctl", 6144, NULL, 4, NULL);
}
