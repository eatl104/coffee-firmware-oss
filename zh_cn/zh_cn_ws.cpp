// Lightweight WebSocket telemetry server for Oliware v0.23.0 (port 8080)
// Default build (ENABLE_LAN_OTA=0): read-only telemetry/backup endpoints + BLE scale tare (/api/tare).
// Optional debug build (ENABLE_LAN_OTA=1): adds token-gated POST /api/ota using esp_ota_ops
// with full esp_image_verify (segment + checksum + SHA-256) before switching boot partition.
// Automatically yields when machine enters SoftAP firmware-update mode.

#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <ESPAsyncWebServer.h>
#ifndef ENABLE_MDNS
#define ENABLE_MDNS 0
#endif
#if ENABLE_MDNS
#include <mdns.h>
#endif
#include <esp_heap_caps.h>
#include <esp_partition.h>
#include <esp_flash.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <time.h>
#if defined(ENABLE_LAN_OTA) && ENABLE_LAN_OTA
#ifndef LAN_OTA_TOKEN
#error "LAN_OTA_TOKEN must be explicitly defined when ENABLE_LAN_OTA=1"
#endif
#endif
#if defined(ENABLE_FULL_FLASH_DUMP) && ENABLE_FULL_FLASH_DUMP
#ifndef FLASH_DUMP_TOKEN
#error "FLASH_DUMP_TOKEN must be explicitly defined when ENABLE_FULL_FLASH_DUMP=1"
#endif
#endif
#ifndef ENABLE_SNTP
#define ENABLE_SNTP 1
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "zh_cn_mon_gz.h"
#include "oli_symbols.h"

#ifndef OLI_BUILD_TIME
#define OLI_BUILD_TIME __DATE__ " " __TIME__
#endif

extern "C" {
    // 1. Live pressure & live target getters (float: bar or ml/s depending on control mode)
    extern float OLI_SYM_LIVE_PRESSURE(void);
    extern float OLI_SYM_LIVE_TARGET(void);

    // 2. Live temperatures & flow struct getter
    // +4: boiler_c (u8), +5: group_c (u8), +6: steam_c (u8), +8: flow_ml_s (float), +20: flags (u8)
    extern const volatile uint8_t *OLI_SYM_TEMP_FLOW_STATE(void);

    // 2b. Brew temperature setpoint getter (u8, clamped [50..98] C, offset +156)
    extern uint8_t OLI_SYM_BREW_TEMP_SETPOINT(void);

    // 3. Machine / brew state getter (0 = idle, 1 = pre-infusion, 2 = brew, 3 = post-brew, 4 = hot water, 5 = flush)
    extern int32_t OLI_SYM_MACHINE_STATE(void);

    // 4. Bluetooth scale state getter: [0] == 3 means connected, [16..19] = float weight_g
    extern volatile uint8_t *OLI_SYM_BLE_SCALE_STATE(void);

    // 5. Bluetooth scale tare command (enqueues BLE tare cmd=0 when scale is connected)
    extern bool OLI_SYM_BLE_SCALE_TARE(volatile void *scale_obj);

    // 6. Extraction profile getters & switcher (o1y.Profiles in RAM/NVS)
    extern int32_t OLI_SYM_PROFILE_COUNT(void);              // profile count (0..25)
    extern const char *OLI_SYM_PROFILE_META(int32_t idx);    // profile struct by index (+0: name[24], +24: mode 0=P/1=F, +28: preEn, +31: preS, +33: tempC, +34: targetW)
    extern int32_t OLI_SYM_PROFILE_ACTIVE_IDX(void);         // active profile index
    extern const char *OLI_SYM_PROFILE_ACTIVE_NAME(void);    // active profile name ("Manual" fallback)
    extern const uint8_t *OLI_SYM_PROFILE_CURVE(int32_t idx);// 32-byte curve struct (+0: nSteps 0..5, +2+k*6: u16 target_x10, u8 dur_s, u8 ramp_s, u8 cond, u8 cval)
    extern bool OLI_SYM_PROFILE_SELECT(int32_t idx);         // switch active profile (saves NVS + applies params & curve)
    extern void OLI_SYM_PROFILES_RELOAD(void);               // reload /o1y/profiles.bin into RAM & apply active profile
    extern bool OLI_SYM_PROFILE_UPDATE(int32_t idx, const uint8_t *prof35); // sanitize, persist & apply 35B profile
    extern bool OLI_SYM_PROFILE_SET_CURVE(int32_t idx, const uint8_t *curve32); // sanitize, persist & apply 32B curve
    extern void OLI_SYM_UI_SET_PROFILE_NAME(const char *nm); // update main-screen LVGL profile name label (null/hidden safe)
    extern void OLI_SYM_UI_REFRESH_PROFILE(void);            // refresh main-screen LVGL profile summary/preview (idle & null safe)

    // 7. Fault, paddle, curve progress, stop reason, boiler refill & machine settings getters
    extern uint8_t OLI_SYM_FAULT_CODE(void);                 // fault code 0..9 (0=none, 1=tank_empty, 2..4=not_heating, 5..7=sensor, 8=power, 9=overheat)
    extern uint8_t OLI_SYM_PADDLE_PCT(void);                 // live paddle opening % (0..100)
    extern uint8_t OLI_SYM_CURVE_STEP_IDX(void);             // 0-based active curve step index
    extern uint8_t OLI_SYM_CURVE_TOTAL_STEPS(void);          // total curve steps (0..5)
    extern uint8_t OLI_SYM_CURVE_ACTIVE(void);               // curve runner active flag (!=0 while running)
    extern uint8_t OLI_SYM_BREW_STOP_REASON(void);           // last brew stop reason (0=none, 1=paddle, 2=scale, 3=tap, 4=volume_limit, 5=tank_empty, 6=curve_finished)
    extern uint8_t OLI_SYM_BOILER_REFILLING(void);           // boiler refilling flag (!=0 when refilling)
    extern uint8_t OLI_SYM_POWER_MODE_A(void);               // active power mode (10 or 13 A)
    extern void OLI_SYM_STEAM_SET_ENABLED(uint8_t en);       // set runtime steam heater enabled (0/1)
    extern uint8_t OLI_SYM_STEAM_ENABLED(void);              // steam heater enabled (0/1)
    extern void OLI_SYM_STEAM_SET_LEVEL_RT(uint8_t lvl);     // set runtime steam power level (1..7)
    extern uint8_t OLI_SYM_STEAM_SAVE_LEVEL(uint8_t lvl);    // persist steam power level (0..7) to NVS & settings[2]
    extern const uint8_t *OLI_SYM_MACHINE_SETTINGS(void);    // machine settings struct (+2: steamLvl, +3: steamSec, +17: eco_min, +18: powerMode)

    // Original Arduino loop()
    extern void __real__Z4loopv(void);

    // Bypass __wrap_snprintf on our own JSON hot path
    extern int __real_snprintf(char *buf, size_t size, const char *fmt, ...);

    // Original WiFiSTAClass::disconnect & WiFiGenericClass::mode
    extern bool __real__ZN12WiFiSTAClass10disconnectEbb(void *self, bool wifioff, bool eraseap);
    extern bool __real__ZN16WiFiGenericClass4modeE11wifi_mode_t(wifi_mode_t m);

    // Refresh Settings "About this firmware" subtitle label when STA IP changes
    extern void zh_refresh_about_ip_label(void) __attribute__((weak));
}

static AsyncWebServer *s_srv = nullptr;
static AsyncWebSocket *s_ws = nullptr;
static bool s_srv_started = false;
static char s_ssid[33] = {0};
static char s_psk[65] = {0};
static uint32_t s_last_wifi_try_ms = 0;
static uint32_t s_last_push_ms = 0;
static uint32_t s_last_cache_ms = 0;
static uint32_t s_last_ha_ms = 0;
static uint32_t s_last_clean_ms = 0;
static uint32_t s_last_ws_ping_ms = 0;
static int32_t s_prev_state = 0;
static uint32_t s_active_start_ms = 0;
static uint32_t s_brew_end_ms = 0;
static volatile bool s_tare_pending = false;
static uint32_t s_last_tare_ms = 0;
static volatile int32_t s_pending_profile_idx = -1;
static uint32_t s_last_profile_set_ms = 0;
static volatile int8_t s_pending_steam_lvl = -1; // -1 = none, 0..7 = pending target steam level
static uint32_t s_last_steam_set_ms = 0;
static bool s_zh_cfg_loaded = false;
static bool s_steam_weekend_auto = false;
static uint8_t s_steam_default_lvl = 3;
static bool s_weekend_policy_applied = false;
static bool s_steam_manual_override = false;
static bool s_wifi_ps_modem = false;
static uint32_t s_wifi_ps_idle_since_ms = 0;
static bool s_ota_verified = false;
#if ENABLE_MDNS
static bool s_mdns_active = false;
static uint32_t s_last_mdns_try_ms = 0;
#endif
static volatile bool s_shots_cache_dirty = true;
static uint32_t s_loop_stack_hwm = 0;
static SemaphoreHandle_t s_cache_mtx = nullptr;
static SemaphoreHandle_t s_ops_mtx = nullptr; // Protects both Flash dump session and OTA session
static bool s_dump_active = false;
static uint32_t s_dump_gen = 0;
static uint32_t s_dump_last_rx_ms = 0;
static bool s_was_wifi_connected = false;
static uint32_t s_wifi_drops = 0;
static uint32_t s_wifi_reconnects = 0;
static uint32_t s_last_about_ip = 0;
#if ENABLE_SNTP
static bool s_sntp_started = false;
#endif

static bool s_was_scale_connected = false;
static uint32_t s_ble_drops = 0;
static uint32_t s_ble_reconnects = 0;
static float s_prev_idle_weight = 0.0f;
static bool s_has_prev_idle_weight = false;
static uint32_t s_scale_fast_until_ms = 0;
static uint32_t s_stock_total_shots = 0;
static uint32_t s_maint_bf_base = 0;
static uint32_t s_maint_ds_base = 0;
static uint32_t s_maint_flt_base = 0;
static volatile bool s_zh_cfg_dirty = false;
static portMUX_TYPE s_cfg_mux = portMUX_INITIALIZER_UNLOCKED;

struct PendingProfileEdit {
    volatile bool pending;
    int32_t idx;
    bool has_tc;
    uint8_t tc;
    bool has_tw;
    uint8_t tw;
    bool has_pre;
    uint8_t pre;
    bool has_mode;
    uint8_t mode;
    bool has_curve;
    uint8_t curve[32];
};
static PendingProfileEdit s_pending_prof_edit = {};
static uint32_t s_last_prof_edit_ms = 0;
static uint8_t s_pending_restore_buf[1680];
static size_t s_pending_restore_len = 0;
static volatile bool s_pending_restore_ready = false;
static volatile bool s_restore_in_progress = false;
static volatile uint8_t s_restore_status = 0; // 0=none, 1=ok, 2=open_err, 3=write_err, 4=rename_err, 5=busy

static portMUX_TYPE s_json_mux = portMUX_INITIALIZER_UNLOCKED;
#define INIT_TELEMETRY_JSON "{\"s\":0,\"b\":0,\"g\":0,\"st\":0,\"bt\":0,\"p\":0.00,\"f\":0.00,\"sc\":0,\"w\":0.0,\"t\":0,\"pi\":-1,\"pf\":\"\",\"tm\":0,\"tp\":0.00,\"fl\":0,\"rf\":0,\"pad\":0,\"cs\":0,\"ts\":0,\"se\":0,\"sl\":0,\"sw\":0}"
static char s_last_json[384] = INIT_TELEMETRY_JSON;
static size_t s_last_json_len = sizeof(INIT_TELEMETRY_JSON) - 1;
static char s_cached_shots_buf[4096] = "[]";
static size_t s_cached_shots_len = 2;
static unsigned s_cached_profiles_sz = 0;

// Home Assistant friendly cached snapshot & last-shot summary (updated on loop() thread)
struct ShotSummary {
    uint32_t seq;
    uint32_t dur_ms;
    uint32_t preinf_ms;
    float peak_p;
    float peak_f;
    float weight_g;
    uint8_t group_c;
    uint8_t stop_reason;
};
static ShotSummary s_cur_shot = {};
static ShotSummary s_last_shot = {};
static float s_shot_start_w = 0.0f;
static bool s_shot_has_scale = false;
static char s_last_ha_json[1280] =
    "{\"state\":0,\"state_name\":\"idle\",\"ready\":false,\"fault\":0,\"fault_name\":\"none\",\"refilling\":false,"
    "\"paddle_pct\":0,\"step\":0,\"steps\":0,\"boiler_c\":0,\"group_c\":0,\"steam_c\":0,\"brew_target_c\":0,"
    "\"steam_enabled\":false,\"steam_level\":0,\"steam_sec\":0,\"steam_weekend_auto\":false,\"steam_default_level\":3,"
    "\"power_mode_a\":0,\"eco_min\":0,"
    "\"profile_idx\":-1,\"profile\":\"\",\"target_mode\":\"pressure\",\"target_val\":0.00,"
    "\"pressure_bar\":0.00,\"flow_ml_s\":0.00,\"scale_connected\":false,\"weight_g\":0.0,\"elapsed_s\":0.0,"
    "\"ip\":\"\",\"rssi\":0,\"free_heap\":0,\"min_free_heap\":0,\"loop_stack_hwm\":0,\"uptime_s\":0,\"last_shot\":null}";
static size_t s_last_ha_len = 0;

static bool const_time_token_eq(const String &got, const char *want) {
    size_t wlen = strlen(want);
    if (got.length() != wlen || wlen == 0) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < wlen; i++) {
        diff |= (uint8_t)(got[i] ^ want[i]);
    }
    return diff == 0;
}

#if defined(ENABLE_LAN_OTA) && ENABLE_LAN_OTA
static volatile uint32_t s_ota_reboot_ms = 0;
static bool s_ota_committed = false;
static AsyncWebServerRequest *s_ota_owner = nullptr;
static const esp_partition_t *s_ota_part = nullptr;
static esp_ota_handle_t s_ota_handle = 0;
static size_t s_ota_expected = 0;
static size_t s_ota_written = 0;
static uint32_t s_ota_last_rx_ms = 0;

// Heap-allocated per-request state so ~AsyncWebServerRequest() safely calls free(_tempObject).
struct OtaReqState {
    uint16_t status; // 1 = owns active OTA session, >=400 = HTTP error code
};

static OtaReqState *get_or_alloc_ota_state(AsyncWebServerRequest *req) {
    if (req->_tempObject == nullptr) {
        req->_tempObject = calloc(1, sizeof(OtaReqState));
    }
    return (OtaReqState *)req->_tempObject;
}

static bool check_ota_token(const String &got) {
    return const_time_token_eq(got, LAN_OTA_TOKEN);
}

static void abort_active_ota_locked() {
    if (s_ota_handle != 0) {
        esp_ota_abort(s_ota_handle);
        s_ota_handle = 0;
    }
    s_ota_part = nullptr;
    s_ota_owner = nullptr;
    s_ota_expected = 0;
    s_ota_written = 0;
}

// Custom AsyncWebHandler with isRequestHandlerTrivial() == true so ESPAsyncWebServer
// discards mis-typed application/x-www-form-urlencoded POST bodies instead of parsing
// multi-MB binary payloads into String _temp (prevents unauthenticated OOM DoS).
// Uses esp_ota_begin/write/end so esp_ota_end() performs full esp_image_verify (header,
// segments, checksum, and SHA-256 hash) before setting the new boot partition.
class OliOtaHandler : public AsyncWebHandler {
public:
    bool canHandle(AsyncWebServerRequest *req) const override {
        return req->method() == HTTP_POST && req->url() == "/api/ota";
    }
    bool isRequestHandlerTrivial() const override {
        return true;
    }
    void handleBody(AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t index, size_t total) override {
        OtaReqState *st = get_or_alloc_ota_state(req);
        if (!st || !s_ops_mtx) return;

        if (index == 0) {
            if ((WiFi.getMode() & WIFI_AP) != 0) {
                st->status = 503;
                return;
            }
            if (req->contentType() != "application/octet-stream") {
                st->status = 415;
                return;
            }
            if (!req->hasHeader("X-Ota-Token") || !check_ota_token(req->getHeader("X-Ota-Token")->value())) {
                st->status = 403;
                return;
            }
            if (len < 1 || data[0] != 0xE9 || total < 65536) {
                st->status = 400;
                return;
            }
            if (xSemaphoreTake(s_ops_mtx, pdMS_TO_TICKS(200)) != pdTRUE) {
                st->status = 409;
                return;
            }
            if (s_ota_committed || s_ota_reboot_ms != 0 || s_ota_owner != nullptr || s_ota_handle != 0 || s_dump_active) {
                xSemaphoreGive(s_ops_mtx);
                st->status = 409;
                return;
            }
            if (OLI_SYM_MACHINE_STATE() != 0) {
                xSemaphoreGive(s_ops_mtx);
                st->status = 423;
                return;
            }
            const esp_partition_t *part = esp_ota_get_next_update_partition(nullptr);
            if (!part || total > part->size) {
                xSemaphoreGive(s_ops_mtx);
                st->status = 413;
                return;
            }
            esp_ota_handle_t h = 0;
            if (esp_ota_begin(part, total, &h) != ESP_OK) {
                xSemaphoreGive(s_ops_mtx);
                st->status = 500;
                return;
            }
            s_ota_owner = req;
            s_ota_part = part;
            s_ota_handle = h;
            s_ota_expected = total;
            s_ota_written = 0;
            s_ota_last_rx_ms = millis();
            st->status = 1;
            xSemaphoreGive(s_ops_mtx);
        }

        if (st->status != 1 || len == 0) return;

        if (xSemaphoreTake(s_ops_mtx, pdMS_TO_TICKS(500)) != pdTRUE) {
            st->status = 500;
            return;
        }
        if (s_ota_owner != req || s_ota_handle == 0) {
            xSemaphoreGive(s_ops_mtx);
            st->status = 409;
            return;
        }
        s_ota_last_rx_ms = millis();
        if (esp_ota_write(s_ota_handle, data, len) != ESP_OK) {
            abort_active_ota_locked();
            st->status = 502;
        } else {
            s_ota_written += len;
        }
        xSemaphoreGive(s_ops_mtx);
    }

    void handleRequest(AsyncWebServerRequest *req) override {
        OtaReqState *st = (OtaReqState *)req->_tempObject;
        uint16_t code = st ? st->status : 0;
        if (code == 0) {
            if ((WiFi.getMode() & WIFI_AP) != 0) {
                req->send(503, "application/json", "{\"ok\":false,\"error\":\"ap update mode\"}");
            } else if (req->contentType() != "application/octet-stream") {
                req->send(415, "application/json", "{\"ok\":false,\"error\":\"require Content-Type: application/octet-stream\"}");
            } else {
                req->send(400, "application/json", "{\"ok\":false,\"error\":\"empty body\"}");
            }
            return;
        }
        if (code != 1) {
            if (code == 503) req->send(503, "application/json", "{\"ok\":false,\"error\":\"ap update mode\"}");
            else if (code == 415) req->send(415, "application/json", "{\"ok\":false,\"error\":\"require Content-Type: application/octet-stream\"}");
            else if (code == 403) req->send(403, "application/json", "{\"ok\":false,\"error\":\"forbidden\"}");
            else if (code == 409) req->send(409, "application/json", "{\"ok\":false,\"error\":\"ota or dump already running\"}");
            else if (code == 423) req->send(409, "application/json", "{\"ok\":false,\"error\":\"machine busy\"}");
            else if (code == 413) req->send(413, "application/json", "{\"ok\":false,\"error\":\"image exceeds partition\"}");
            else if (code == 400) req->send(400, "application/json", "{\"ok\":false,\"error\":\"invalid esp32 image\"}");
            else req->send(500, "application/json", "{\"ok\":false,\"error\":\"update write failed\"}");
            return;
        }

        if (!s_ops_mtx || xSemaphoreTake(s_ops_mtx, pdMS_TO_TICKS(500)) != pdTRUE) {
            req->send(500, "application/json", "{\"ok\":false,\"error\":\"ota lock timeout\"}");
            return;
        }
        if (s_ota_owner != req || s_ota_handle == 0 || !s_ota_part) {
            xSemaphoreGive(s_ops_mtx);
            req->send(409, "application/json", "{\"ok\":false,\"error\":\"ota session expired\"}");
            return;
        }
        // Re-check idle state before verifying & committing boot partition
        if ((WiFi.getMode() & WIFI_AP) != 0) {
            abort_active_ota_locked();
            xSemaphoreGive(s_ops_mtx);
            req->send(503, "application/json", "{\"ok\":false,\"error\":\"ap update mode\"}");
            return;
        }
        if (OLI_SYM_MACHINE_STATE() != 0) {
            abort_active_ota_locked();
            xSemaphoreGive(s_ops_mtx);
            req->send(409, "application/json", "{\"ok\":false,\"error\":\"machine became busy\"}");
            return;
        }
        if (s_ota_written != s_ota_expected) {
            abort_active_ota_locked();
            xSemaphoreGive(s_ops_mtx);
            req->send(400, "application/json", "{\"ok\":false,\"error\":\"incomplete image\"}");
            return;
        }
        // esp_ota_end() runs full esp_image_verify() (segments + checksum + SHA-256 validation)
        esp_ota_handle_t h = s_ota_handle;
        const esp_partition_t *part = s_ota_part;
        s_ota_handle = 0;
        s_ota_part = nullptr;
        s_ota_owner = nullptr;
        s_ota_expected = 0;
        s_ota_written = 0;
        esp_err_t err = esp_ota_end(h);
        if (err != ESP_OK) {
            xSemaphoreGive(s_ops_mtx);
            req->send(400, "application/json", "{\"ok\":false,\"error\":\"image verification failed\"}");
            return;
        }
        // Re-verify idle & non-AP right after lengthy esp_ota_end() before switching boot partition
        if ((WiFi.getMode() & WIFI_AP) != 0) {
            xSemaphoreGive(s_ops_mtx);
            req->send(503, "application/json", "{\"ok\":false,\"error\":\"ap update mode\"}");
            return;
        }
        if (OLI_SYM_MACHINE_STATE() != 0) {
            xSemaphoreGive(s_ops_mtx);
            req->send(409, "application/json", "{\"ok\":false,\"error\":\"machine became busy\"}");
            return;
        }
        err = esp_ota_set_boot_partition(part);
        if (err != ESP_OK) {
            xSemaphoreGive(s_ops_mtx);
            req->send(500, "application/json", "{\"ok\":false,\"error\":\"set boot partition failed\"}");
            return;
        }
        // Lock out any new OTA or Flash dump while reboot is pending (prevents overwriting newly committed slot)
        s_ota_committed = true;
        s_ota_reboot_ms = millis() + 1200;
        xSemaphoreGive(s_ops_mtx);
        AsyncWebServerResponse *res = req->beginResponse(200, "application/json", "{\"ok\":true,\"rebooting\":true}");
        res->addHeader("Connection", "close");
        req->send(res);
    }
};
#endif

// Weak hook called by zh_cn_patch.c when rendering "About this firmware" subtitle in Settings
extern "C" bool zh_format_about_ip(char *buf, size_t cap) {
    if (!buf || cap < 36) return false;
    if ((WiFi.getMode() & WIFI_STA) != 0 && WiFi.status() == WL_CONNECTED) {
        IPAddress ip = WiFi.localIP();
        if (ip[0] != 0) {
            int n = __real_snprintf(buf, cap, "\xe5\x85\xb3\xe4\xba\x8e\xe6\x9c\xac\xe5\x9b\xba\xe4\xbb\xb6 \xc2\xb7 %u.%u.%u.%u",
                (unsigned)ip[0], (unsigned)ip[1], (unsigned)ip[2], (unsigned)ip[3]);
            return (n > 0 && (size_t)n < cap);
        }
    }
    return false;
}

// Keep LAN STA alive: ignore stock firmware's idle-timeout WiFi.disconnect(true, false) / WiFi.mode(WIFI_OFF)
// while STA is connected and NOT in AP update mode. Allow disconnect(false, false) (network switch) and eraseap==true (Forget Network).
extern "C" bool __wrap__ZN12WiFiSTAClass10disconnectEbb(void *self, bool wifioff, bool eraseap) {
    if (eraseap) {
        s_ssid[0] = '\0';
        s_psk[0] = '\0';
        return __real__ZN12WiFiSTAClass10disconnectEbb(self, wifioff, eraseap);
    }
    if (wifioff && WiFi.getMode() == WIFI_STA && WiFi.status() == WL_CONNECTED) {
        return true;
    }
    return __real__ZN12WiFiSTAClass10disconnectEbb(self, wifioff, eraseap);
}

static void set_wifi_ps_modem(bool enable) {
    if (s_wifi_ps_modem == enable) return;
    if (esp_wifi_set_ps(enable ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE) == ESP_OK) {
        s_wifi_ps_modem = enable;
    }
}

static void load_zh_cfg_once() {
    if (s_zh_cfg_loaded) return;
    s_zh_cfg_loaded = true;
    Preferences prefs;
    if (prefs.begin("o1y.ZhCfg", true)) {
        bool wknd = prefs.getUChar("stm_wknd", 0) != 0;
        uint8_t dl = prefs.getUChar("stm_lvl", 3);
        uint32_t bf = prefs.getUInt("bf_base", 0);
        uint32_t ds = prefs.getUInt("ds_base", 0);
        uint32_t flt = prefs.getUInt("flt_base", 0);
        prefs.end();
        portENTER_CRITICAL(&s_cfg_mux);
        s_steam_weekend_auto = wknd;
        if (dl >= 1 && dl <= 7) s_steam_default_lvl = dl;
        s_maint_bf_base = bf;
        s_maint_ds_base = ds;
        s_maint_flt_base = flt;
        portEXIT_CRITICAL(&s_cfg_mux);
    }
}

// Must ONLY be called on loopTask (serialized NVS writer)
static void save_zh_cfg() {
    bool wknd;
    uint8_t dl;
    uint32_t bf, ds, flt;
    portENTER_CRITICAL(&s_cfg_mux);
    wknd = s_steam_weekend_auto;
    dl = (s_steam_default_lvl >= 1 && s_steam_default_lvl <= 7) ? s_steam_default_lvl : 3;
    bf = s_maint_bf_base;
    ds = s_maint_ds_base;
    flt = s_maint_flt_base;
    portEXIT_CRITICAL(&s_cfg_mux);
    Preferences prefs;
    if (prefs.begin("o1y.ZhCfg", false)) {
        prefs.putUChar("stm_wknd", wknd ? 1 : 0);
        prefs.putUChar("stm_lvl", dl);
        prefs.putUInt("bf_base", bf);
        prefs.putUInt("ds_base", ds);
        prefs.putUInt("flt_base", flt);
        prefs.end();
    }
}

// Read stock Oliware cumulative shot counter from /o1y/shot_next.bin (3B: [0]=1, u16 LE next_shot_no)
static uint32_t read_stock_shot_counter() {
    if (!LittleFS.exists("/o1y/shot_next.bin")) return 0;
    File f = LittleFS.open("/o1y/shot_next.bin", "r");
    if (!f) return 0;
    uint8_t b[3] = {0, 0, 0};
    size_t n = f.read(b, 3);
    f.close();
    if (n == 3 && b[0] == 1) {
        uint16_t next_no = (uint16_t)b[1] | ((uint16_t)b[2] << 8);
        return (next_no > 0) ? (uint32_t)(next_no - 1u) : 0u;
    }
    return 0;
}

struct RestoreReqState {
    uint16_t status; // 1 = receiving, >=400 = error
    size_t written;
    uint8_t buf[1680];
};

class OliProfilesRestoreHandler : public AsyncWebHandler {
public:
    bool canHandle(AsyncWebServerRequest *req) const override {
        return req->method() == HTTP_POST && req->url() == "/api/backup/profiles";
    }
    bool isRequestHandlerTrivial() const override { return true; }
    void handleBody(AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t index, size_t total) override {
        if (req->_tempObject == nullptr) {
            req->_tempObject = calloc(1, sizeof(RestoreReqState));
        }
        RestoreReqState *st = (RestoreReqState *)req->_tempObject;
        if (!st) return;
        if (index == 0) {
            if ((WiFi.getMode() & WIFI_AP) != 0) { st->status = 503; return; }
            if (!req->hasHeader("X-Oliware-Client")) { st->status = 403; return; }
            bool busy = (OLI_SYM_MACHINE_STATE() != 0);
            if (!busy) {
                if (!s_ops_mtx || xSemaphoreTake(s_ops_mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
                    busy = true;
                } else {
                    busy = (s_pending_restore_ready || s_restore_in_progress || s_dump_active);
                    xSemaphoreGive(s_ops_mtx);
                }
            }
            if (busy) { st->status = 409; return; }
            if (total < 69 || total > 1677) { st->status = 400; return; }
            st->status = 1;
            st->written = 0;
        }
        if (st->status != 1 || len == 0) return;
        if (index + len > sizeof(st->buf) || index + len > total) { st->status = 400; return; }
        memcpy(st->buf + index, data, len);
        st->written = index + len;
    }
    void handleRequest(AsyncWebServerRequest *req) override {
        RestoreReqState *st = (RestoreReqState *)req->_tempObject;
        uint16_t code = st ? st->status : 400;
        if (code != 1) {
            if (code == 503) req->send(503, "application/json", "{\"ok\":false,\"error\":\"ap update mode\"}");
            else if (code == 403) req->send(403, "application/json", "{\"ok\":false,\"error\":\"missing client header\"}");
            else if (code == 409) req->send(409, "application/json", "{\"ok\":false,\"error\":\"machine busy\"}");
            else req->send(400, "application/json", "{\"ok\":false,\"error\":\"invalid profiles.bin size\"}");
            return;
        }
        // Strict binary header check: [0]=version(1), [1]=count(1..25), exact size = 2 + count * 67
        if (st->written < 69 || st->buf[0] != 1) {
            req->send(400, "application/json", "{\"ok\":false,\"error\":\"invalid profiles.bin header\"}");
            return;
        }
        uint8_t cnt = st->buf[1];
        size_t expect = 2u + (size_t)cnt * 67u;
        if (cnt < 1 || cnt > 25 || st->written != expect) {
            req->send(400, "application/json", "{\"ok\":false,\"error\":\"profiles.bin length mismatch\"}");
            return;
        }
        if (!s_ops_mtx || xSemaphoreTake(s_ops_mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
            req->send(409, "application/json", "{\"ok\":false,\"error\":\"machine busy\"}");
            return;
        }
        if (OLI_SYM_MACHINE_STATE() != 0 || s_pending_restore_ready || s_restore_in_progress || s_dump_active) {
            xSemaphoreGive(s_ops_mtx);
            req->send(409, "application/json", "{\"ok\":false,\"error\":\"machine busy\"}");
            return;
        }
        memcpy(s_pending_restore_buf, st->buf, st->written);
        s_pending_restore_len = st->written;
        s_pending_restore_ready = true;
        xSemaphoreGive(s_ops_mtx);
        char resp[96];
        __real_snprintf(resp, sizeof(resp), "{\"ok\":true,\"queued\":true,\"count\":%u,\"size\":%u}", (unsigned)cnt, (unsigned)st->written);
        AsyncWebServerResponse *res = req->beginResponse(202, "application/json", resp);
        res->addHeader("Cache-Control", "no-store");
        req->send(res);
    }
};

static void apply_steam_level_on_loop(uint8_t lvl) {
    if (lvl > 7) lvl = 7;
    const uint8_t *cfg = OLI_SYM_MACHINE_SETTINGS();
    if (lvl == 0) {
        if (cfg && cfg[2] >= 1 && cfg[2] <= 7) {
            portENTER_CRITICAL(&s_cfg_mux);
            s_steam_default_lvl = cfg[2];
            portEXIT_CRITICAL(&s_cfg_mux);
            s_zh_cfg_dirty = true;
        }
        OLI_SYM_STEAM_SET_ENABLED(0);
        OLI_SYM_STEAM_SAVE_LEVEL(0);
    } else {
        portENTER_CRITICAL(&s_cfg_mux);
        s_steam_default_lvl = lvl;
        portEXIT_CRITICAL(&s_cfg_mux);
        s_zh_cfg_dirty = true;
        OLI_SYM_STEAM_SET_ENABLED(1);
        OLI_SYM_STEAM_SET_LEVEL_RT(lvl);
        OLI_SYM_STEAM_SAVE_LEVEL(lvl);
    }
    s_last_cache_ms = 0;
    s_last_push_ms = 0;
    s_last_ha_ms = 0;
}

extern "C" bool __wrap__ZN16WiFiGenericClass4modeE11wifi_mode_t(wifi_mode_t m) {
    if (m == WIFI_MODE_NULL && WiFi.getMode() == WIFI_STA && WiFi.status() == WL_CONNECTED) {
        return true;
    }
    // Yield STA cleanly when stock firmware enters SoftAP update mode to avoid AP+STA radio contention
    if (m == WIFI_MODE_AP || m == WIFI_MODE_APSTA) {
        set_wifi_ps_modem(false);
        if ((WiFi.getMode() & WIFI_STA) != 0) {
            __real__ZN12WiFiSTAClass10disconnectEbb(&WiFi, false, false);
        }
        return __real__ZN16WiFiGenericClass4modeE11wifi_mode_t(WIFI_MODE_AP);
    }
    return __real__ZN16WiFiGenericClass4modeE11wifi_mode_t(m);
}

// /mon SPA is stored gzipped in Flash DROM via zh_cn_mon_gz.h (zero heap RAM cost)

static const char *reset_reason_str(esp_reset_reason_t r) {
    switch (r) {
        case ESP_RST_POWERON:   return "poweron";
        case ESP_RST_EXT:       return "ext";
        case ESP_RST_SW:        return "sw";
        case ESP_RST_PANIC:     return "panic";
        case ESP_RST_INT_WDT:   return "int_wdt";
        case ESP_RST_TASK_WDT:  return "task_wdt";
        case ESP_RST_WDT:       return "wdt";
        case ESP_RST_DEEPSLEEP: return "deepsleep";
        case ESP_RST_BROWNOUT:  return "brownout";
        case ESP_RST_SDIO:      return "sdio";
        default:                return "unknown";
    }
}

static const char *ota_state_str(const esp_partition_t *p) {
    if (!p) return "none";
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(p, &st) != ESP_OK) return "unknown";
    switch (st) {
        case ESP_OTA_IMG_NEW:            return "new";
        case ESP_OTA_IMG_PENDING_VERIFY: return "pending_verify";
        case ESP_OTA_IMG_VALID:          return "valid";
        case ESP_OTA_IMG_INVALID:        return "invalid";
        case ESP_OTA_IMG_ABORTED:        return "aborted";
        default:                         return "undefined";
    }
}

static const char *restore_status_str(uint8_t st) {
    switch (st) {
        case 1: return "ok";
        case 2: return "open_err";
        case 3: return "write_err";
        case 4: return "rename_err";
        case 5: return "busy";
        default: return "none";
    }
}

static bool parse_strict_long(const String &s, long *out) {
    if (s.length() == 0 || !out) return false;
    char *endp = nullptr;
    long v = strtol(s.c_str(), &endp, 10);
    if (!endp || *endp != '\0') return false;
    *out = v;
    return true;
}

static uint32_t current_unix_ts() {
    time_t now_t = time(nullptr);
    return (now_t >= 1700000000) ? (uint32_t)now_t : 0u;
}

static const char *state_name_en(int32_t st) {
    switch (st) {
        case 0: return "idle";
        case 1: return "preinfusion";
        case 2: return "brewing";
        case 3: return "post_brew";
        case 4: return "hot_water";
        case 5: return "flush";
        default: return "active";
    }
}

static const char *fault_name_en(uint8_t fl) {
    switch (fl) {
        case 0: return "none";
        case 1: return "tank_empty";
        case 2: return "boiler_not_heating";
        case 3: return "group_not_heating";
        case 4: return "steam_not_heating";
        case 5: return "sensor_boiler";
        case 6: return "sensor_group";
        case 7: return "sensor_steam";
        case 8: return "power_fault";
        case 9: return "boiler_overheat";
        default: return "unknown";
    }
}

static const char *stop_reason_en(uint8_t r) {
    switch (r) {
        case 1: return "paddle";
        case 2: return "scale";
        case 3: return "tap";
        case 4: return "volume_limit";
        case 5: return "tank_empty";
        case 6: return "curve_finished";
        default: return "none";
    }
}

static size_t copy_cached_ha_json(char *out, size_t cap) {
    portENTER_CRITICAL(&s_json_mux);
    size_t len = s_last_ha_len ? s_last_ha_len : strlen(s_last_ha_json);
    size_t n = len < (cap - 1) ? len : (cap - 1);
    memcpy(out, s_last_ha_json, n);
    out[n] = '\0';
    portEXIT_CRITICAL(&s_json_mux);
    return n;
}

static void copy_json_escaped(char *dst, size_t cap, const char *src, size_t max_in) {
    if (!dst || cap == 0) return;
    size_t w = 0;
    if (src) {
        for (size_t i = 0; i < max_in && src[i] != '\0' && w + 2 < cap; i++) {
            unsigned char c = (unsigned char)src[i];
            if (c == '"' || c == '\\') {
                if (w + 3 >= cap) break;
                dst[w++] = '\\';
                dst[w++] = (char)c;
            } else if (c < 0x20) {
                dst[w++] = ' ';
            } else {
                dst[w++] = (char)c;
            }
        }
    }
    dst[w] = '\0';
}

static int format_ha_json(char *buf, size_t cap, int32_t st, uint8_t boiler, uint8_t group, uint8_t steam, uint8_t brew_target,
                          uint8_t fault, uint8_t refilling, uint8_t paddle_pct, uint8_t step, uint8_t steps,
                          uint8_t steam_en, uint8_t steam_lvl, uint8_t steam_sec, uint8_t power_a, uint8_t eco_min,
                          int32_t prof_idx, const char *prof_esc, uint8_t target_mode, float target_val,
                          float bar, float flow, unsigned scale_ok, float weight_g, uint32_t elapsed_ms, uint32_t now_ms) {
    bool ready = (boiler >= 85 && group >= 85 && fault == 0 && refilling == 0);
    IPAddress ip = WiFi.localIP();
    char ip_str[20];
    __real_snprintf(ip_str, sizeof(ip_str), "%u.%u.%u.%u",
        (unsigned)ip[0], (unsigned)ip[1], (unsigned)ip[2], (unsigned)ip[3]);

    char shot_buf[168];
    if (s_last_shot.seq > 0) {
        __real_snprintf(shot_buf, sizeof(shot_buf),
            "{\"seq\":%lu,\"dur_s\":%.1f,\"preinf_s\":%.1f,\"peak_p\":%.2f,\"peak_f\":%.2f,\"weight_g\":%.1f,\"group_c\":%u,\"stop_reason\":\"%s\"}",
            (unsigned long)s_last_shot.seq,
            (double)s_last_shot.dur_ms / 1000.0,
            (double)s_last_shot.preinf_ms / 1000.0,
            (double)s_last_shot.peak_p,
            (double)s_last_shot.peak_f,
            (double)s_last_shot.weight_g,
            (unsigned)s_last_shot.group_c,
            stop_reason_en(s_last_shot.stop_reason));
    } else {
        memcpy(shot_buf, "null", 5);
    }

    bool wknd_auto;
    uint8_t def_lvl;
    uint32_t bf_base, ds_base, flt_base;
    portENTER_CRITICAL(&s_cfg_mux);
    wknd_auto = s_steam_weekend_auto;
    def_lvl = s_steam_default_lvl;
    bf_base = s_maint_bf_base;
    ds_base = s_maint_ds_base;
    flt_base = s_maint_flt_base;
    portEXIT_CRITICAL(&s_cfg_mux);
    uint32_t total = s_stock_total_shots;
    uint32_t s_bf = (total >= bf_base) ? (total - bf_base) : 0u;
    uint32_t s_ds = (total >= ds_base) ? (total - ds_base) : 0u;
    uint32_t s_fl = (total >= flt_base) ? (total - flt_base) : 0u;

    return __real_snprintf(buf, cap,
        "{\"state\":%ld,\"state_name\":\"%s\",\"ready\":%s,\"fault\":%u,\"fault_name\":\"%s\",\"refilling\":%s,"
        "\"paddle_pct\":%u,\"step\":%u,\"steps\":%u,\"boiler_c\":%u,\"group_c\":%u,\"steam_c\":%u,\"brew_target_c\":%u,"
        "\"steam_enabled\":%s,\"steam_level\":%u,\"steam_sec\":%u,\"steam_weekend_auto\":%s,\"steam_default_level\":%u,"
        "\"power_mode_a\":%u,\"eco_min\":%u,"
        "\"profile_idx\":%ld,\"profile\":\"%s\",\"target_mode\":\"%s\",\"target_val\":%.2f,"
        "\"pressure_bar\":%.2f,\"flow_ml_s\":%.2f,\"scale_connected\":%s,\"weight_g\":%.1f,\"elapsed_s\":%.1f,"
        "\"total_shots\":%lu,\"since_backflush\":%lu,\"since_descale\":%lu,\"since_filter\":%lu,"
        "\"ip\":\"%s\",\"rssi\":%d,\"free_heap\":%lu,\"min_free_heap\":%lu,\"loop_stack_hwm\":%lu,\"uptime_s\":%lu,\"ts\":%lu,\"last_shot\":%s}",
        (long)st, state_name_en(st), ready ? "true" : "false",
        (unsigned)fault, fault_name_en(fault), refilling ? "true" : "false",
        (unsigned)paddle_pct, (unsigned)step, (unsigned)steps,
        (unsigned)boiler, (unsigned)group, (unsigned)steam, (unsigned)brew_target,
        steam_en ? "true" : "false", (unsigned)steam_lvl, (unsigned)steam_sec,
        wknd_auto ? "true" : "false", (unsigned)def_lvl,
        (unsigned)power_a, (unsigned)eco_min,
        (long)prof_idx, prof_esc ? prof_esc : "", target_mode ? "flow" : "pressure", (double)target_val,
        (double)bar, (double)flow, scale_ok ? "true" : "false", (double)weight_g,
        (double)elapsed_ms / 1000.0,
        (unsigned long)total, (unsigned long)s_bf, (unsigned long)s_ds, (unsigned long)s_fl,
        ip_str, (int)WiFi.RSSI(), (unsigned long)ESP.getFreeHeap(),
        (unsigned long)ESP.getMinFreeHeap(), (unsigned long)s_loop_stack_hwm,
        (unsigned long)(now_ms / 1000u), (unsigned long)current_unix_ts(), shot_buf);
}

static size_t copy_cached_json(char *out, size_t cap) {
    portENTER_CRITICAL(&s_json_mux);
    size_t n = s_last_json_len < (cap - 1) ? s_last_json_len : (cap - 1);
    memcpy(out, s_last_json, n);
    out[n] = '\0';
    portEXIT_CRITICAL(&s_json_mux);
    return n;
}

static void on_ws_event(AsyncWebSocket *server, AsyncWebSocketClient *client,
                        AwsEventType type, void *arg, uint8_t *data, size_t len) {
    (void)arg; (void)data; (void)len;
    if (type == WS_EVT_CONNECT) {
        set_wifi_ps_modem(false);
        s_wifi_ps_idle_since_ms = 0;
        server->cleanupClients(4);
        char buf[384];
        size_t n = copy_cached_json(buf, sizeof(buf));
        if (n > 0 && client->canSend()) client->text(buf, n);
    }
}

static bool is_safe_shot_filename_c(const char *name) {
    if (!name) return false;
    size_t len = strlen(name);
    if (len < 5 || len > 32) return false;
    if (strcmp(name + len - 4, ".bin") != 0) return false;
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') || c == '.' || c == '_' || c == '-';
        if (!ok) return false;
        if (c == '.' && i + 1 < len && name[i + 1] == '.') return false;
    }
    return true;
}

static bool is_safe_shot_filename(const String &name) {
    return is_safe_shot_filename_c(name.c_str());
}

static bool is_dumpable_partition(const esp_partition_t *p) {
    if (!p) return false;
    // Allow APP partitions (app0/app1/factory), otadata (0x00), and spiffs/littlefs (0x82).
    // Strictly block NVS / nvs_keys / phy_init so Wi-Fi PSK and device activation keys are never exposed.
    if (p->type == ESP_PARTITION_TYPE_APP) return true;
    if (p->type == ESP_PARTITION_TYPE_DATA &&
        (p->subtype == ESP_PARTITION_SUBTYPE_DATA_OTA || p->subtype == ESP_PARTITION_SUBTYPE_DATA_SPIFFS)) {
        return true;
    }
    return false;
}

static bool is_allowed_local_origin(const String &orig) {
    return orig == "null";
}

static void add_local_cors(AsyncWebServerRequest *req, AsyncWebServerResponse *res) {
    if (!req || !res || !req->hasHeader("Origin")) return;
    const String &orig = req->getHeader("Origin")->value();
    if (is_allowed_local_origin(orig)) {
        res->addHeader("Access-Control-Allow-Origin", orig);
        res->addHeader("Vary", "Origin");
    }
}

static void send_json_cors(AsyncWebServerRequest *req, int code, const char *body) {
    AsyncWebServerResponse *res = req->beginResponse(code, "application/json", body);
    res->addHeader("Cache-Control", "no-store");
    add_local_cors(req, res);
    req->send(res);
}

static bool reject_if_ap_mode(AsyncWebServerRequest *req) {
    if ((WiFi.getMode() & WIFI_AP) != 0) {
        send_json_cors(req, 503, "{\"error\":\"ap update mode\"}");
        return true;
    }
    return false;
}

// Zero-String fixed-buffer LittleFS scan, called only on loopTask when s_shots_cache_dirty is set
static void refresh_shots_cache() {
    if (!s_cache_mtx || xSemaphoreTake(s_cache_mtx, pdMS_TO_TICKS(500)) != pdTRUE) return;
    s_stock_total_shots = read_stock_shot_counter();
    unsigned prof_sz = 0;
    if (LittleFS.exists("/o1y/profiles.bin")) {
        File pf = LittleFS.open("/o1y/profiles.bin", "r");
        if (pf) {
            prof_sz = (unsigned)pf.size();
            pf.close();
        }
    }
    size_t pos = 0;
    s_cached_shots_buf[pos++] = '[';
    File dir = LittleFS.open("/o1y/shots");
    if (dir && dir.isDirectory()) {
        bool first = true;
        int count = 0;
        File f = dir.openNextFile();
        while (f && count < 64) {
            if (!f.isDirectory()) {
                const char *full = f.name();
                const char *base = strrchr(full, '/');
                base = base ? (base + 1) : full;
                if (is_safe_shot_filename_c(base)) {
                    unsigned fsz = (unsigned)f.size();
                    uint8_t hdr[64];
                    size_t r = (fsz >= 64) ? f.read(hdr, 64) : 0;
                    uint32_t ts = (uint32_t)f.getLastWrite();
                    if (ts < 1700000000u) ts = 0u;
                    char item[160];
                    int n = 0;
                    if (r == 64 && hdr[0] == 4) {
                        unsigned shot_no = (unsigned)hdr[2] | ((unsigned)hdr[3] << 8);
                        uint32_t dur_ms = (uint32_t)hdr[8] | ((uint32_t)hdr[9] << 8) |
                                          ((uint32_t)hdr[10] << 16) | ((uint32_t)hdr[11] << 24);
                        unsigned dur_s = (unsigned)((dur_ms + 500u) / 1000u);
                        int16_t w_dg = (int16_t)((uint16_t)hdr[18] | ((uint16_t)hdr[19] << 8));
                        double w_g = (w_dg > 0) ? ((double)w_dg / 10.0) : 0.0;
                        unsigned tc = (unsigned)hdr[30];
                        char pf_esc[52];
                        copy_json_escaped(pf_esc, sizeof(pf_esc), (const char *)&hdr[40], 24);
                        n = __real_snprintf(item, sizeof(item),
                            "%s{\"f\":\"%s\",\"sz\":%u,\"no\":%u,\"pf\":\"%s\",\"dur\":%u,\"w\":%.1f,\"tc\":%u,\"ts\":%lu}",
                            first ? "" : ",", base, fsz, shot_no, pf_esc, dur_s, w_g, tc, (unsigned long)ts);
                    } else {
                        n = __real_snprintf(item, sizeof(item), "%s{\"f\":\"%s\",\"sz\":%u}",
                            first ? "" : ",", base, fsz);
                    }
                    if (n > 0 && (size_t)n < sizeof(item) && (pos + (size_t)n + 2) < sizeof(s_cached_shots_buf)) {
                        memcpy(s_cached_shots_buf + pos, item, (size_t)n);
                        pos += (size_t)n;
                        first = false;
                        count++;
                    }
                }
            }
            f.close();
            f = dir.openNextFile();
        }
        if (f) f.close();
        dir.close();
    }
    s_cached_shots_buf[pos++] = ']';
    s_cached_shots_buf[pos] = '\0';
    s_cached_shots_len = pos;
    s_cached_profiles_sz = prof_sz;
    xSemaphoreGive(s_cache_mtx);
    s_shots_cache_dirty = false;
}

#if ENABLE_MDNS
static void ensure_mdns_started() {
    if (s_mdns_active) return;
    uint32_t now = millis();
    if (s_last_mdns_try_ms != 0 && (now - s_last_mdns_try_ms) < 30000) return;
    s_last_mdns_try_ms = now;
    if (mdns_init() != ESP_OK) return;
    mdns_txt_item_t txt[] = { { "path", "/mon" } };
    if (mdns_hostname_set("oliware") == ESP_OK &&
        mdns_instance_name_set("Oliware Espresso") == ESP_OK &&
        mdns_service_add("Oliware Live", "_http", "_tcp", 8080, txt, 1) == ESP_OK) {
        s_mdns_active = true;
    } else {
        mdns_free();
    }
}
#endif

static void start_telemetry_server() {
    if (s_srv_started) return;

    if (!s_cache_mtx) s_cache_mtx = xSemaphoreCreateMutex();
    if (!s_ops_mtx) s_ops_mtx = xSemaphoreCreateMutex();

#if ENABLE_MDNS
    // Register mDNS: http://oliware.local:8080/mon & ws://oliware.local:8080/ws
    ensure_mdns_started();
#endif

    s_srv = new AsyncWebServer(8080);
    s_ws = new AsyncWebSocket("/ws");
    s_ws->onEvent(on_ws_event);
    s_srv->addHandler(s_ws);

    s_srv->on("/api/version", HTTP_GET, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        char buf[360];
        __real_snprintf(buf, sizeof(buf),
            "{\"firmware\":\"v0.23.0-zhCN-ws\",\"build_time\":\"%s\",\"ota\":%s,"
            "\"features\":[\"ws\",\"ha\",\"diag\",\"tare\",\"steam\",\"profile_edit\",\"maint\",\"shots\",\"backup\",\"flash_dump\"%s%s%s%s]}",
            OLI_BUILD_TIME,
#if defined(ENABLE_LAN_OTA) && ENABLE_LAN_OTA
            "true", ",\"ota\"",
#else
            "false", "",
#endif
#if ENABLE_MDNS
            ",\"mdns\"",
#else
            "",
#endif
#if defined(ENABLE_FULL_FLASH_DUMP) && ENABLE_FULL_FLASH_DUMP
            ",\"full_dump\"",
#else
            "",
#endif
#if ENABLE_SNTP
            ",\"sntp\""
#else
            ""
#endif
        );
        send_json_cors(req, 200, buf);
    });

    // Read-only boot health & self-healing diagnostics (on-demand, zero hot-path overhead)
    s_srv->on("/api/diag", HTTP_GET, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        const esp_partition_t *run_p = esp_ota_get_running_partition();
        const esp_partition_t *next_p = esp_ota_get_next_update_partition(nullptr);
        long fs_total = -1;
        long fs_free = -1;
        // Skip LittleFS block scan during active brew to avoid lock contention with stock shot recorder
        if (OLI_SYM_MACHINE_STATE() == 0) {
            size_t tot = LittleFS.totalBytes();
            size_t used = LittleFS.usedBytes();
            fs_total = (long)tot;
            fs_free = (tot >= used) ? (long)(tot - used) : 0;
        }
        // Exact internal 8-bit DRAM metrics checked by stock wifi_svc gate (_kb70: >65535 free, >16383 largest)
        uint32_t int_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        uint32_t int_largest = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        unsigned frag_pct = (int_free > 0 && int_free >= int_largest)
            ? (unsigned)(((uint64_t)(int_free - int_largest) * 100u) / int_free)
            : 0u;
        const volatile uint8_t *sc = OLI_SYM_BLE_SCALE_STATE();
        bool ble_ok = (sc && sc[0] == 3);
        char buf[576];
        __real_snprintf(buf, sizeof(buf),
            "{\"reset_reason\":\"%s\",\"uptime_s\":%lu,\"ts\":%lu,"
            "\"running_slot\":\"%s\",\"running_state\":\"%s\","
            "\"other_slot\":\"%s\",\"other_state\":\"%s\","
            "\"wifi_drops\":%lu,\"wifi_reconnects\":%lu,\"rssi\":%d,\"wifi_ps\":\"%s\","
            "\"ble_connected\":%s,\"ble_drops\":%lu,\"ble_reconnects\":%lu,"
            "\"free_heap\":%lu,\"min_free_heap\":%lu,"
            "\"int_free\":%lu,\"int_largest\":%lu,\"frag_pct\":%u,"
            "\"loop_stack_hwm\":%lu,\"fs_total\":%ld,\"fs_free\":%ld,\"restore_status\":\"%s\"}",
            reset_reason_str(esp_reset_reason()),
            (unsigned long)(millis() / 1000u),
            (unsigned long)current_unix_ts(),
            run_p ? run_p->label : "", ota_state_str(run_p),
            next_p ? next_p->label : "", ota_state_str(next_p),
            (unsigned long)s_wifi_drops, (unsigned long)s_wifi_reconnects, (int)WiFi.RSSI(),
            s_wifi_ps_modem ? "min_modem" : "none",
            ble_ok ? "true" : "false", (unsigned long)s_ble_drops, (unsigned long)s_ble_reconnects,
            (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMinFreeHeap(),
            (unsigned long)int_free, (unsigned long)int_largest, frag_pct,
            (unsigned long)s_loop_stack_hwm,
            fs_total, fs_free, restore_status_str(s_restore_status));
        send_json_cors(req, 200, buf);
    });

    // Read-only Flash partition table listing (JSON) using physical Flash size
    s_srv->on("/api/flash/partitions", HTTP_GET, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        uint32_t phys_sz = 0;
        if (esp_flash_get_physical_size(nullptr, &phys_sz) != ESP_OK || phys_sz == 0) {
            phys_sz = (uint32_t)ESP.getFlashChipSize();
        }
        const esp_partition_t *running = esp_ota_get_running_partition();
        char head[128];
        __real_snprintf(head, sizeof(head), "{\"flash_size\":%lu,\"full_dump_enabled\":%s,\"running\":\"%s\",\"partitions\":[",
            (unsigned long)phys_sz,
#if defined(ENABLE_FULL_FLASH_DUMP) && ENABLE_FULL_FLASH_DUMP
            "true",
#else
            "false",
#endif
            running ? running->label : "");
        String json(head);
        esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr);
        bool first = true;
        while (it != nullptr) {
            const esp_partition_t *p = esp_partition_get(it);
            if (p) {
                char item[160];
                int n = __real_snprintf(item, sizeof(item),
                    "%s{\"label\":\"%s\",\"type\":%u,\"subtype\":%u,\"addr\":\"0x%06lx\",\"size\":%lu,\"enc\":%s,\"running\":%s,\"dumpable\":%s}",
                    first ? "" : ",", p->label, (unsigned)p->type, (unsigned)p->subtype,
                    (unsigned long)p->address, (unsigned long)p->size,
                    p->encrypted ? "true" : "false",
                    (running && p == running) ? "true" : "false",
                    is_dumpable_partition(p) ? "true" : "false");
                if (n > 0 && (size_t)n < sizeof(item)) {
                    json += item;
                    first = false;
                }
            }
            it = esp_partition_next(it);
        }
        esp_partition_iterator_release(it);
        json += "]}";
        AsyncWebServerResponse *res = req->beginResponse(200, "application/json", json);
        res->addHeader("Cache-Control", "no-store");
        req->send(res);
    });

    // Read-only streaming Flash/partition dump (fixed Content-Length, idle-only, single-flight w/ generation & 30s timeout)
    // When ENABLE_LAN_OTA=1 or ENABLE_FULL_FLASH_DUMP=1, dumping APP partitions also requires valid token to prevent token extraction!
    s_srv->on("/api/flash/dump", HTTP_GET, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        if (OLI_SYM_MACHINE_STATE() != 0) {
            req->send(409, "application/json", "{\"error\":\"machine busy\"}");
            return;
        }
        String target = req->hasParam("part") ? req->getParam("part")->value() : String("parttable");
        if (target.length() == 0 || target.length() > 15) {
            req->send(400, "application/json", "{\"error\":\"invalid part\"}");
            return;
        }
        for (size_t i = 0; i < target.length(); i++) {
            char c = target[i];
            bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                      (c >= 'A' && c <= 'Z') || c == '_' || c == '-';
            if (!ok) {
                req->send(400, "application/json", "{\"error\":\"invalid part chars\"}");
                return;
            }
        }

        uint32_t phys_sz = 0;
        if (esp_flash_get_physical_size(nullptr, &phys_sz) != ESP_OK || phys_sz == 0) {
            phys_sz = (uint32_t)ESP.getFlashChipSize();
        }

        const esp_partition_t *part = nullptr;
        uint32_t raw_addr = 0;
        size_t total_size = 0;
        String fname;
        bool is_app_dump = false;

        if (target == "parttable") {
            uint8_t magic[2] = {0, 0};
            if (esp_flash_read(nullptr, magic, 0x8000, 2) != ESP_OK || magic[0] != 0xAA || magic[1] != 0x50) {
                req->send(500, "application/json", "{\"error\":\"partition table magic mismatch at 0x8000\"}");
                return;
            }
            raw_addr = 0x8000;
            total_size = 0x1000;
            fname = "partition-table.bin";
        } else if (target == "bootloader") {
            raw_addr = 0x0000;
            total_size = 0x8000;
            fname = "bootloader.bin";
        } else if (target == "full") {
#if defined(ENABLE_FULL_FLASH_DUMP) && ENABLE_FULL_FLASH_DUMP
            if (!req->hasHeader("X-Dump-Token") || !const_time_token_eq(req->getHeader("X-Dump-Token")->value(), FLASH_DUMP_TOKEN)) {
                req->send(403, "application/json", "{\"error\":\"missing or invalid X-Dump-Token\"}");
                return;
            }
            raw_addr = 0x0000;
            total_size = phys_sz;
            fname = "full-flash.bin";
#else
            req->send(403, "application/json", "{\"error\":\"full flash dump disabled in this build\"}");
            return;
#endif
        } else if (target == "running") {
            part = esp_ota_get_running_partition();
            if (!part) {
                req->send(500, "application/json", "{\"error\":\"running partition unknown\"}");
                return;
            }
            is_app_dump = true;
            total_size = part->size;
            fname = String("firmware-") + part->label + ".bin";
        } else {
            part = esp_partition_find_first(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, target.c_str());
            if (!part) {
                req->send(404, "application/json", "{\"error\":\"partition not found\"}");
                return;
            }
            is_app_dump = (part->type == ESP_PARTITION_TYPE_APP);
            if (!is_dumpable_partition(part)) {
#if defined(ENABLE_FULL_FLASH_DUMP) && ENABLE_FULL_FLASH_DUMP
                if (!req->hasHeader("X-Dump-Token") || !const_time_token_eq(req->getHeader("X-Dump-Token")->value(), FLASH_DUMP_TOKEN)) {
                    req->send(403, "application/json", "{\"error\":\"sensitive partition requires X-Dump-Token\"}");
                    return;
                }
#else
                req->send(403, "application/json", "{\"error\":\"sensitive partition dump forbidden\"}");
                return;
#endif
            }
            total_size = part->size;
            fname = String("part-") + part->label + ".bin";
        }

        // Prevent unauthenticated APP firmware dump from leaking compiled-in OTA/Dump tokens
        if (is_app_dump) {
#if (defined(ENABLE_FULL_FLASH_DUMP) && ENABLE_FULL_FLASH_DUMP)
            if (!req->hasHeader("X-Dump-Token") || !const_time_token_eq(req->getHeader("X-Dump-Token")->value(), FLASH_DUMP_TOKEN)) {
                req->send(403, "application/json", "{\"error\":\"app dump requires X-Dump-Token in privileged build\"}");
                return;
            }
#elif (defined(ENABLE_LAN_OTA) && ENABLE_LAN_OTA)
            if (!req->hasHeader("X-Ota-Token") || !check_ota_token(req->getHeader("X-Ota-Token")->value())) {
                req->send(403, "application/json", "{\"error\":\"app dump requires X-Ota-Token in OTA build\"}");
                return;
            }
#endif
        }

        if (!part && (raw_addr + total_size > phys_sz)) {
            req->send(400, "application/json", "{\"error\":\"range exceeds physical flash\"}");
            return;
        }

        if (!s_ops_mtx || xSemaphoreTake(s_ops_mtx, pdMS_TO_TICKS(200)) != pdTRUE) {
            req->send(409, "application/json", "{\"error\":\"ops lock busy\"}");
            return;
        }
#if defined(ENABLE_LAN_OTA) && ENABLE_LAN_OTA
        if (s_ota_committed || s_ota_reboot_ms != 0 || s_ota_owner != nullptr || s_ota_handle != 0) {
            xSemaphoreGive(s_ops_mtx);
            req->send(409, "application/json", "{\"error\":\"ota in progress or reboot pending\"}");
            return;
        }
#endif
        if (s_dump_active) {
            xSemaphoreGive(s_ops_mtx);
            req->send(409, "application/json", "{\"error\":\"dump already in progress\"}");
            return;
        }
        s_dump_active = true;
        uint32_t my_gen = ++s_dump_gen;
        s_dump_last_rx_ms = millis();
        xSemaphoreGive(s_ops_mtx);

        req->onDisconnect([my_gen]() {
            if (s_ops_mtx && xSemaphoreTake(s_ops_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
                if (s_dump_active && s_dump_gen == my_gen) {
                    s_dump_active = false;
                }
                xSemaphoreGive(s_ops_mtx);
            }
        });

        AsyncWebServerResponse *res = req->beginResponse(
            "application/octet-stream",
            total_size,
            [part, raw_addr, total_size, my_gen](uint8_t *buffer, size_t maxLen, size_t index) -> size_t {
                bool valid = false;
                if (s_ops_mtx && xSemaphoreTake(s_ops_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
                    valid = (s_dump_active && s_dump_gen == my_gen);
                    if (valid) s_dump_last_rx_ms = millis();
                    xSemaphoreGive(s_ops_mtx);
                }
                if (!valid || index >= total_size || OLI_SYM_MACHINE_STATE() != 0 || (WiFi.getMode() & WIFI_AP) != 0) {
                    if (s_ops_mtx && xSemaphoreTake(s_ops_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
                        if (s_dump_active && s_dump_gen == my_gen) s_dump_active = false;
                        xSemaphoreGive(s_ops_mtx);
                    }
                    return 0;
                }
                size_t remain = total_size - index;
                size_t chunk = maxLen < remain ? maxLen : remain;
                if (chunk > 2048) chunk = 2048;
                esp_err_t err = part
                    ? esp_partition_read_raw(part, index, buffer, chunk)
                    : esp_flash_read(nullptr, buffer, raw_addr + index, chunk);
                if (err != ESP_OK || index + chunk >= total_size) {
                    if (s_ops_mtx && xSemaphoreTake(s_ops_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
                        if (s_dump_active && s_dump_gen == my_gen) s_dump_active = false;
                        xSemaphoreGive(s_ops_mtx);
                    }
                    if (err != ESP_OK) return 0;
                }
                return chunk;
            }
        );
        res->addHeader("Content-Disposition", String("attachment; filename=\"") + fname + "\"");
        res->addHeader("Cache-Control", "no-store");
        req->send(res);
    });

    s_srv->on("/api/live", HTTP_GET, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        char buf[384];
        copy_cached_json(buf, sizeof(buf));
        send_json_cors(req, 200, buf);
    });

    // Home Assistant friendly read-only JSON endpoint (includes ready flag, fault/refill/step/settings, heap/stack, rssi, and last_shot summary)
    s_srv->on("/api/ha", HTTP_GET, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        char buf[1280];
        copy_cached_ha_json(buf, sizeof(buf));
        send_json_cors(req, 200, buf);
    });

    // Read steam boiler state & weekend auto-steam policy
    s_srv->on("/api/steam", HTTP_GET, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        if (req->url() != "/api/steam") {
            send_json_cors(req, 404, "{\"error\":\"not found\"}");
            return;
        }
        const uint8_t *cfg = OLI_SYM_MACHINE_SETTINGS();
        uint8_t en = OLI_SYM_STEAM_ENABLED() ? 1u : 0u;
        uint8_t lvl = cfg ? cfg[2] : 0u;
        uint8_t def_lvl;
        bool wknd_auto;
        portENTER_CRITICAL(&s_cfg_mux);
        def_lvl = s_steam_default_lvl;
        wknd_auto = s_steam_weekend_auto;
        portEXIT_CRITICAL(&s_cfg_mux);
        int wday = -1;
        if (current_unix_ts() > 0) {
            time_t now_t = time(nullptr);
            struct tm tm_now;
            if (localtime_r(&now_t, &tm_now)) wday = tm_now.tm_wday;
        }
        char buf[192];
        __real_snprintf(buf, sizeof(buf),
            "{\"enabled\":%s,\"level\":%u,\"default_level\":%u,\"weekend_auto\":%s,\"weekday\":%d}",
            en ? "true" : "false", (unsigned)lvl, (unsigned)def_lvl,
            wknd_auto ? "true" : "false", wday);
        send_json_cors(req, 200, buf);
    });

    // POST /api/steam?enabled=0|1&level=0..7&weekend_auto=0|1
    // One-click steam boiler toggle & weekend auto-steam policy (requires X-Oliware-Client header)
    s_srv->on("/api/steam", HTTP_POST, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        if (req->url() != "/api/steam") {
            send_json_cors(req, 404, "{\"ok\":false,\"error\":\"not found\"}");
            return;
        }
        if (!req->hasHeader("X-Oliware-Client")) {
            send_json_cors(req, 403, "{\"ok\":false,\"error\":\"missing client header\"}");
            return;
        }
        uint32_t now = millis();
        if (s_last_steam_set_ms != 0 && (now - s_last_steam_set_ms) < 400) {
            send_json_cors(req, 429, "{\"ok\":false,\"error\":\"rate limited\"}");
            return;
        }
        bool has_wknd = req->hasParam("weekend_auto");
        bool has_en = req->hasParam("enabled");
        bool has_lvl = req->hasParam("level");
        if (!has_wknd && !has_en && !has_lvl) {
            send_json_cors(req, 400, "{\"ok\":false,\"error\":\"missing enabled, level, or weekend_auto\"}");
            return;
        }
        bool queued = false;
        int target_lvl = -1;
        if (has_en || has_lvl) {
            if (OLI_SYM_MACHINE_STATE() != 0) {
                send_json_cors(req, 409, "{\"ok\":false,\"error\":\"machine busy\"}");
                return;
            }
            if (has_lvl) {
                long v = 0;
                if (!parse_strict_long(req->getParam("level")->value(), &v) || v < 0 || v > 7) {
                    send_json_cors(req, 400, "{\"ok\":false,\"error\":\"invalid level (0..7)\"}");
                    return;
                }
                target_lvl = (int)v;
            } else {
                String raw = req->getParam("enabled")->value();
                bool want_on = (raw == "1" || raw == "true" || raw == "on");
                bool want_off = (raw == "0" || raw == "false" || raw == "off");
                if (!want_on && !want_off) {
                    send_json_cors(req, 400, "{\"ok\":false,\"error\":\"invalid enabled (0|1)\"}");
                    return;
                }
                if (want_off) {
                    target_lvl = 0;
                } else {
                    uint8_t dl;
                    portENTER_CRITICAL(&s_cfg_mux);
                    dl = (s_steam_default_lvl >= 1 && s_steam_default_lvl <= 7) ? s_steam_default_lvl : 3;
                    portEXIT_CRITICAL(&s_cfg_mux);
                    target_lvl = (int)dl;
                }
            }
        }
        if (has_wknd) {
            String raw = req->getParam("weekend_auto")->value();
            bool want_on = (raw == "1" || raw == "true" || raw == "on");
            bool want_off = (raw == "0" || raw == "false" || raw == "off");
            if (!want_on && !want_off) {
                send_json_cors(req, 400, "{\"ok\":false,\"error\":\"invalid weekend_auto (0|1)\"}");
                return;
            }
            portENTER_CRITICAL(&s_cfg_mux);
            s_steam_weekend_auto = want_on;
            portEXIT_CRITICAL(&s_cfg_mux);
            s_zh_cfg_dirty = true;
            s_last_cache_ms = 0;
            s_last_ha_ms = 0;
        }
        s_last_steam_set_ms = now;
        if (target_lvl >= 0) {
            s_steam_manual_override = true;
            s_pending_steam_lvl = (int8_t)target_lvl;
            queued = true;
        }
        const uint8_t *cfg = OLI_SYM_MACHINE_SETTINGS();
        uint8_t cur_en = (target_lvl >= 0) ? (target_lvl > 0 ? 1u : 0u) : (OLI_SYM_STEAM_ENABLED() ? 1u : 0u);
        uint8_t cur_lvl = (target_lvl >= 0) ? (uint8_t)target_lvl : (cfg ? cfg[2] : 0u);
        uint8_t def_lvl;
        bool wknd_auto;
        portENTER_CRITICAL(&s_cfg_mux);
        def_lvl = s_steam_default_lvl;
        wknd_auto = s_steam_weekend_auto;
        portEXIT_CRITICAL(&s_cfg_mux);
        char buf[192];
        __real_snprintf(buf, sizeof(buf),
            "{\"ok\":true,\"queued\":%s,\"enabled\":%s,\"level\":%u,\"default_level\":%u,\"weekend_auto\":%s}",
            queued ? "true" : "false", cur_en ? "true" : "false", (unsigned)cur_lvl,
            (unsigned)def_lvl, wknd_auto ? "true" : "false");
        send_json_cors(req, queued ? 202 : 200, buf);
    });

    // Read-only list of machine extraction profiles + curve steps in RAM (registered BEFORE /api/profile)
    s_srv->on("/api/profiles", HTTP_GET, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        if (req->url() != "/api/profiles") {
            req->send(404, "application/json", "{\"error\":\"not found\"}");
            return;
        }
        int32_t cnt = OLI_SYM_PROFILE_COUNT();
        if (cnt < 0) cnt = 0;
        if (cnt > 25) cnt = 25;
        int32_t active = OLI_SYM_PROFILE_ACTIVE_IDX();
        String json;
        json.reserve(128 + (size_t)cnt * 128);
        char head[48];
        __real_snprintf(head, sizeof(head), "{\"active\":%ld,\"profiles\":[", (long)active);
        json += head;
        for (int32_t i = 0; i < cnt; i++) {
            const uint8_t *pm = (const uint8_t *)OLI_SYM_PROFILE_META(i);
            const uint8_t *cv = OLI_SYM_PROFILE_CURVE(i);
            char esc_name[52];
            copy_json_escaped(esc_name, sizeof(esc_name), (const char *)pm, 23);
            unsigned mode = (pm && pm[24]) ? 1u : 0u;
            unsigned pre_s = (pm && pm[28]) ? (unsigned)pm[31] : 0u;
            unsigned tc = pm ? (unsigned)pm[33] : 0u;
            unsigned tw = pm ? (unsigned)pm[34] : 0u;
            char item[128];
            int n = __real_snprintf(item, sizeof(item),
                "%s{\"i\":%ld,\"n\":\"%s\",\"m\":%u,\"tc\":%u,\"tw\":%u,\"pre\":%u,\"c\":[",
                i ? "," : "", (long)i, esc_name, mode, tc, tw, pre_s);
            if (n > 0 && (size_t)n < sizeof(item)) json += item;
            unsigned nsteps = cv ? (unsigned)cv[0] : 0u;
            if (nsteps > 5u) nsteps = 5u;
            for (unsigned k = 0; k < nsteps; k++) {
                size_t o = 2u + k * 6u;
                unsigned tgt10 = (unsigned)cv[o] | ((unsigned)cv[o + 1] << 8);
                unsigned dur_s = (unsigned)cv[o + 2];
                unsigned ramp_s = (unsigned)cv[o + 3];
                char stp[32];
                int sn = __real_snprintf(stp, sizeof(stp), "%s[%u,%u,%u]", k ? "," : "", tgt10, dur_s, ramp_s);
                if (sn > 0 && (size_t)sn < sizeof(stp)) json += stp;
            }
            json += "]}";
        }
        json += "]}";
        AsyncWebServerResponse *res = req->beginResponse(200, "application/json", json);
        res->addHeader("Cache-Control", "no-store");
        add_local_cors(req, res);
        req->send(res);
    });

    // Read-only consumable & maintenance counters (grounded in stock /o1y/shot_next.bin)
    s_srv->on("/api/maintenance", HTTP_GET, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        if (req->url() != "/api/maintenance") {
            send_json_cors(req, 404, "{\"error\":\"not found\"}");
            return;
        }
        uint32_t bf_base, ds_base, flt_base;
        portENTER_CRITICAL(&s_cfg_mux);
        bf_base = s_maint_bf_base;
        ds_base = s_maint_ds_base;
        flt_base = s_maint_flt_base;
        portEXIT_CRITICAL(&s_cfg_mux);
        uint32_t total = s_stock_total_shots;
        uint32_t s_bf = (total >= bf_base) ? (total - bf_base) : 0u;
        uint32_t s_ds = (total >= ds_base) ? (total - ds_base) : 0u;
        uint32_t s_fl = (total >= flt_base) ? (total - flt_base) : 0u;
        char buf[224];
        __real_snprintf(buf, sizeof(buf),
            "{\"total_shots\":%lu,\"since_backflush\":%lu,\"since_descale\":%lu,\"since_filter\":%lu,"
            "\"bf_base\":%lu,\"ds_base\":%lu,\"flt_base\":%lu}",
            (unsigned long)total, (unsigned long)s_bf, (unsigned long)s_ds, (unsigned long)s_fl,
            (unsigned long)bf_base, (unsigned long)ds_base, (unsigned long)flt_base);
        send_json_cors(req, 200, buf);
    });

    // POST /api/maintenance?reset=backflush|descale|filter|all
    s_srv->on("/api/maintenance", HTTP_POST, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        if (req->url() != "/api/maintenance") {
            send_json_cors(req, 404, "{\"ok\":false,\"error\":\"not found\"}");
            return;
        }
        if (!req->hasHeader("X-Oliware-Client")) {
            send_json_cors(req, 403, "{\"ok\":false,\"error\":\"missing client header\"}");
            return;
        }
        if (!req->hasParam("reset")) {
            send_json_cors(req, 400, "{\"ok\":false,\"error\":\"missing reset param\"}");
            return;
        }
        String r = req->getParam("reset")->value();
        bool do_bf = (r == "backflush" || r == "all");
        bool do_ds = (r == "descale" || r == "all");
        bool do_fl = (r == "filter" || r == "all");
        if (!do_bf && !do_ds && !do_fl) {
            send_json_cors(req, 400, "{\"ok\":false,\"error\":\"invalid reset target\"}");
            return;
        }
        uint32_t total = s_stock_total_shots;
        uint32_t bf_base, ds_base, flt_base;
        portENTER_CRITICAL(&s_cfg_mux);
        if (do_bf) s_maint_bf_base = total;
        if (do_ds) s_maint_ds_base = total;
        if (do_fl) s_maint_flt_base = total;
        bf_base = s_maint_bf_base;
        ds_base = s_maint_ds_base;
        flt_base = s_maint_flt_base;
        portEXIT_CRITICAL(&s_cfg_mux);
        s_zh_cfg_dirty = true;
        s_last_ha_ms = 0;
        uint32_t s_bf = (total >= bf_base) ? (total - bf_base) : 0u;
        uint32_t s_ds = (total >= ds_base) ? (total - ds_base) : 0u;
        uint32_t s_fl = (total >= flt_base) ? (total - flt_base) : 0u;
        char buf[240];
        __real_snprintf(buf, sizeof(buf),
            "{\"ok\":true,\"total_shots\":%lu,\"since_backflush\":%lu,\"since_descale\":%lu,\"since_filter\":%lu,"
            "\"bf_base\":%lu,\"ds_base\":%lu,\"flt_base\":%lu}",
            (unsigned long)total, (unsigned long)s_bf, (unsigned long)s_ds, (unsigned long)s_fl,
            (unsigned long)bf_base, (unsigned long)ds_base, (unsigned long)flt_base);
        send_json_cors(req, 200, buf);
    });

    // POST /api/profile/edit?idx=&tc=&tw=&pre=&m=&steps=tgt10,dur,ramp;... (registered BEFORE /api/profile)
    s_srv->on("/api/profile/edit", HTTP_POST, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        if (req->url() != "/api/profile/edit") {
            send_json_cors(req, 404, "{\"ok\":false,\"error\":\"not found\"}");
            return;
        }
        if (!req->hasHeader("X-Oliware-Client")) {
            send_json_cors(req, 403, "{\"ok\":false,\"error\":\"missing client header\"}");
            return;
        }
        if (OLI_SYM_MACHINE_STATE() != 0) {
            send_json_cors(req, 409, "{\"ok\":false,\"error\":\"machine busy\"}");
            return;
        }
        if (s_pending_prof_edit.pending) {
            send_json_cors(req, 409, "{\"ok\":false,\"error\":\"profile edit pending\"}");
            return;
        }
        uint32_t now = millis();
        if (s_last_prof_edit_ms != 0 && (now - s_last_prof_edit_ms) < 400) {
            send_json_cors(req, 429, "{\"ok\":false,\"error\":\"rate limited\"}");
            return;
        }
        int32_t cnt = OLI_SYM_PROFILE_COUNT();
        int32_t idx = OLI_SYM_PROFILE_ACTIVE_IDX();
        if (req->hasParam("idx")) {
            long v = 0;
            if (!parse_strict_long(req->getParam("idx")->value(), &v)) {
                send_json_cors(req, 400, "{\"ok\":false,\"error\":\"invalid idx\"}");
                return;
            }
            idx = (int32_t)v;
        }
        if (idx < 0 || idx >= cnt) {
            send_json_cors(req, 400, "{\"ok\":false,\"error\":\"idx out of range\"}");
            return;
        }
        PendingProfileEdit ed = {};
        ed.idx = idx;
        bool any = false;
        if (req->hasParam("tc")) {
            long v = 0;
            if (!parse_strict_long(req->getParam("tc")->value(), &v) || v < 50 || v > 98) { send_json_cors(req, 400, "{\"ok\":false,\"error\":\"tc must be 50..98\"}"); return; }
            ed.has_tc = true; ed.tc = (uint8_t)v; any = true;
        }
        if (req->hasParam("tw")) {
            long v = 0;
            if (!parse_strict_long(req->getParam("tw")->value(), &v) || v < 0 || v > 250) { send_json_cors(req, 400, "{\"ok\":false,\"error\":\"tw must be 0..250\"}"); return; }
            ed.has_tw = true; ed.tw = (uint8_t)v; any = true;
        }
        if (req->hasParam("pre")) {
            long v = 0;
            if (!parse_strict_long(req->getParam("pre")->value(), &v) || v < 0 || v > 30) { send_json_cors(req, 400, "{\"ok\":false,\"error\":\"pre must be 0..30\"}"); return; }
            ed.has_pre = true; ed.pre = (uint8_t)v; any = true;
        }
        if (req->hasParam("m")) {
            long v = 0;
            if (!parse_strict_long(req->getParam("m")->value(), &v) || (v != 0 && v != 1)) { send_json_cors(req, 400, "{\"ok\":false,\"error\":\"m must be 0 or 1\"}"); return; }
            ed.has_mode = true; ed.mode = (uint8_t)v; any = true;
        }
        if (req->hasParam("steps")) {
            String raw = req->getParam("steps")->value();
            memset(ed.curve, 0, sizeof(ed.curve));
            unsigned nsteps = 0;
            int start = 0;
            while (raw.length() > 0 && start <= (int)raw.length()) {
                int sep = raw.indexOf(';', start);
                String seg = (sep < 0) ? raw.substring(start) : raw.substring(start, sep);
                seg.trim();
                if (seg.length() > 0) {
                    if (nsteps >= 5) {
                        send_json_cors(req, 400, "{\"ok\":false,\"error\":\"max 5 steps\"}");
                        return;
                    }
                    int c1 = seg.indexOf(',');
                    int c2 = (c1 >= 0) ? seg.indexOf(',', c1 + 1) : -1;
                    if (c1 < 0) { send_json_cors(req, 400, "{\"ok\":false,\"error\":\"bad steps format\"}"); return; }
                    String s0 = seg.substring(0, c1); s0.trim();
                    String s1 = (c2 < 0 ? seg.substring(c1 + 1) : seg.substring(c1 + 1, c2)); s1.trim();
                    long tgt10 = 0, dur_s = 0, ramp_s = 0;
                    bool ok = parse_strict_long(s0, &tgt10) && parse_strict_long(s1, &dur_s);
                    if (ok && c2 >= 0) {
                        String s2 = seg.substring(c2 + 1); s2.trim();
                        ok = parse_strict_long(s2, &ramp_s);
                    }
                    if (!ok || tgt10 < 0 || tgt10 > 150 || dur_s < 0 || dur_s > 255 || ramp_s < 0 || ramp_s > 60) {
                        send_json_cors(req, 400, "{\"ok\":false,\"error\":\"step value out of range\"}");
                        return;
                    }
                    size_t o = 2u + nsteps * 6u;
                    ed.curve[o] = (uint8_t)(tgt10 & 0xFF);
                    ed.curve[o + 1] = (uint8_t)((tgt10 >> 8) & 0xFF);
                    ed.curve[o + 2] = (uint8_t)dur_s;
                    ed.curve[o + 3] = (uint8_t)ramp_s;
                    nsteps++;
                }
                if (sep < 0) break;
                start = sep + 1;
            }
            ed.curve[0] = (uint8_t)nsteps;
            ed.has_curve = true;
            any = true;
        }
        if (!any) {
            send_json_cors(req, 400, "{\"ok\":false,\"error\":\"no fields to update\"}");
            return;
        }
        bool queued_ok = false;
        portENTER_CRITICAL(&s_cfg_mux);
        if (!s_pending_prof_edit.pending) {
            s_last_prof_edit_ms = now;
            s_pending_prof_edit = ed;
            s_pending_prof_edit.pending = true;
            queued_ok = true;
        }
        portEXIT_CRITICAL(&s_cfg_mux);
        if (!queued_ok) {
            send_json_cors(req, 409, "{\"ok\":false,\"error\":\"profile edit pending\"}");
            return;
        }
        char buf[96];
        __real_snprintf(buf, sizeof(buf), "{\"ok\":true,\"queued\":true,\"idx\":%ld}", (long)idx);
        send_json_cors(req, 202, buf);
    });

    // POST-only active profile switcher: queued on loopTask, returns 202 and confirms via WS pi
    s_srv->on("/api/profile", HTTP_POST, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        if (req->url() != "/api/profile") {
            send_json_cors(req, 404, "{\"ok\":false,\"error\":\"not found\"}");
            return;
        }
        if (!req->hasHeader("X-Oliware-Client")) {
            send_json_cors(req, 403, "{\"ok\":false,\"error\":\"missing client header\"}");
            return;
        }
        if (OLI_SYM_MACHINE_STATE() != 0) {
            send_json_cors(req, 409, "{\"ok\":false,\"error\":\"machine busy\"}");
            return;
        }
        if (s_pending_profile_idx >= 0) {
            send_json_cors(req, 409, "{\"ok\":false,\"error\":\"profile switch pending\"}");
            return;
        }
        uint32_t now = millis();
        if (s_last_profile_set_ms != 0 && (now - s_last_profile_set_ms) < 500) {
            send_json_cors(req, 429, "{\"ok\":false,\"error\":\"rate limited\"}");
            return;
        }
        if (!req->hasParam("idx")) {
            send_json_cors(req, 400, "{\"ok\":false,\"error\":\"missing idx\"}");
            return;
        }
        String raw = req->getParam("idx")->value();
        char *endp = nullptr;
        long idx = strtol(raw.c_str(), &endp, 10);
        int32_t cnt = OLI_SYM_PROFILE_COUNT();
        if (raw.length() == 0 || !endp || *endp != '\0' || idx < 0 || idx >= cnt) {
            send_json_cors(req, 400, "{\"ok\":false,\"error\":\"invalid idx\"}");
            return;
        }
        s_last_profile_set_ms = now;
        s_pending_profile_idx = (int32_t)idx;
        char esc_name[52];
        copy_json_escaped(esc_name, sizeof(esc_name), OLI_SYM_PROFILE_META((int32_t)idx), 23);
        char buf[128];
        __real_snprintf(buf, sizeof(buf), "{\"ok\":true,\"queued\":true,\"idx\":%ld,\"name\":\"%s\"}", idx, esc_name);
        send_json_cors(req, 202, buf);
    });

    // Read-only streaming download of a single raw shot .bin (registered BEFORE /api/shots to prevent prefix shadowing)
    s_srv->on("/api/shots/raw", HTTP_GET, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        if (OLI_SYM_MACHINE_STATE() != 0) {
            send_json_cors(req, 409, "{\"error\":\"machine busy\"}");
            return;
        }
        if (!req->hasParam("f")) {
            send_json_cors(req, 400, "{\"error\":\"missing f\"}");
            return;
        }
        String fname = req->getParam("f")->value();
        if (!is_safe_shot_filename(fname)) {
            send_json_cors(req, 400, "{\"error\":\"invalid f\"}");
            return;
        }
        String path = String("/o1y/shots/") + fname;
        if (!LittleFS.exists(path)) {
            send_json_cors(req, 404, "{\"error\":\"not found\"}");
            return;
        }
        AsyncWebServerResponse *res = req->beginResponse(LittleFS, path, "application/octet-stream");
        res->addHeader("Content-Disposition", String("attachment; filename=\"") + fname + "\"");
        add_local_cors(req, res);
        req->send(res);
    });

    // Cached read-only list of local shot history files in LittleFS (/o1y/shots/)
    s_srv->on("/api/shots", HTTP_GET, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        if (req->hasParam("refresh")) s_shots_cache_dirty = true;
        AsyncWebServerResponse *res = nullptr;
        if (s_cache_mtx && xSemaphoreTake(s_cache_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
            res = req->beginResponse(200, "application/json", s_cached_shots_buf);
            xSemaphoreGive(s_cache_mtx);
        } else {
            res = req->beginResponse(200, "application/json", "[]");
        }
        res->addHeader("Cache-Control", "no-store");
        add_local_cors(req, res);
        req->send(res);
    });

    // Read-only streaming download of machine profile library (/o1y/profiles.bin), idle-only
    s_srv->on("/api/backup/profiles", HTTP_GET, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        if (OLI_SYM_MACHINE_STATE() != 0) {
            send_json_cors(req, 409, "{\"error\":\"machine busy\"}");
            return;
        }
        if (!LittleFS.exists("/o1y/profiles.bin")) {
            send_json_cors(req, 404, "{\"error\":\"profiles.bin not found\"}");
            return;
        }
        AsyncWebServerResponse *res = req->beginResponse(LittleFS, "/o1y/profiles.bin", "application/octet-stream");
        res->addHeader("Content-Disposition", "attachment; filename=\"profiles.bin\"");
        res->addHeader("Cache-Control", "no-store");
        add_local_cors(req, res);
        req->send(res);
    });

    // Cached read-only manifest of machine backup files (profiles.bin + shots/*.bin)
    s_srv->on("/api/backup/manifest", HTTP_GET, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        if (req->hasParam("refresh")) s_shots_cache_dirty = true;
        String json;
        if (s_cache_mtx && xSemaphoreTake(s_cache_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
            char head[48];
            __real_snprintf(head, sizeof(head), "{\"profiles_sz\":%u,\"shots\":", s_cached_profiles_sz);
            json.reserve(strlen(head) + s_cached_shots_len + 2);
            json = head;
            json += s_cached_shots_buf;
            json += '}';
            xSemaphoreGive(s_cache_mtx);
        } else {
            json = "{\"profiles_sz\":0,\"shots\":[]}";
        }
        AsyncWebServerResponse *res = req->beginResponse(200, "application/json", json);
        res->addHeader("Cache-Control", "no-store");
        add_local_cors(req, res);
        req->send(res);
    });

    // POST-only BLE scale tare: requires custom header (blocks cross-origin simple POST), idle state, and 1 req/s rate limit
    s_srv->on("/api/tare", HTTP_POST, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        if (!req->hasHeader("X-Oliware-Client")) {
            send_json_cors(req, 403, "{\"ok\":false,\"error\":\"missing client header\"}");
            return;
        }
        if (OLI_SYM_MACHINE_STATE() != 0) {
            send_json_cors(req, 409, "{\"ok\":false,\"error\":\"machine busy\"}");
            return;
        }
        uint32_t now = millis();
        if (s_last_tare_ms != 0 && (now - s_last_tare_ms) < 1000) {
            send_json_cors(req, 429, "{\"ok\":false,\"error\":\"rate limited\"}");
            return;
        }
        const volatile uint8_t *sc = OLI_SYM_BLE_SCALE_STATE();
        bool ok = (sc && sc[0] == 3);
        if (ok) {
            s_last_tare_ms = now;
            s_tare_pending = true;
        }
        send_json_cors(req, 200, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    });

    s_srv->on("/", HTTP_GET, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        req->redirect("/mon");
    });

    s_srv->on("/mon", HTTP_GET, [](AsyncWebServerRequest *req) {
        if (reject_if_ap_mode(req)) return;
        if (req->hasHeader("If-None-Match") && req->getHeader("If-None-Match")->value().indexOf(k_mon_html_etag) >= 0) {
            AsyncWebServerResponse *res304 = req->beginResponse(304);
            res304->addHeader("ETag", k_mon_html_etag);
            res304->addHeader("Cache-Control", "no-cache");
            req->send(res304);
            return;
        }
        AsyncWebServerResponse *res = req->beginResponse(
            200, "text/html; charset=utf-8", k_mon_html_gz, k_mon_html_gz_len);
        res->addHeader("Content-Encoding", "gzip");
        res->addHeader("Cache-Control", "no-cache");
        res->addHeader("ETag", k_mon_html_etag);
        req->send(res);
    });

    s_srv->addHandler(new OliProfilesRestoreHandler());
#if defined(ENABLE_LAN_OTA) && ENABLE_LAN_OTA
    s_srv->addHandler(new OliOtaHandler());
#endif

    s_srv->onNotFound([](AsyncWebServerRequest *req) {
        if (req->method() == HTTP_OPTIONS) {
            AsyncWebServerResponse *res = req->beginResponse(204);
            if (req->hasHeader("Origin")) {
                const String &orig = req->getHeader("Origin")->value();
                if (is_allowed_local_origin(orig)) {
                    res->addHeader("Access-Control-Allow-Origin", orig);
                    res->addHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
                    res->addHeader("Access-Control-Allow-Headers", "X-Oliware-Client, Content-Type");
                    res->addHeader("Access-Control-Max-Age", "600");
                    res->addHeader("Vary", "Origin");
                }
            }
            req->send(res);
            return;
        }
        send_json_cors(req, 404, "{\"error\":\"not found\"}");
    });

    s_srv->begin();
    s_srv_started = true;
}

static void zh_ws_tick() {
    uint32_t now = millis();
    load_zh_cfg_once();

    // Delayed OTA rollback verification: confirm running slot after 15s of stable loop() execution
    if (!s_ota_verified && now >= 15000) {
        s_ota_verified = true;
        const esp_partition_t *run_p = esp_ota_get_running_partition();
        esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
        if (run_p && esp_ota_get_state_partition(run_p, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
            esp_ota_mark_app_valid_cancel_rollback();
        }
    }

    // Watchdog for stalled Flash dump (30s) or stalled OTA upload (15s) under shared s_ops_mtx
    if (s_ops_mtx && xSemaphoreTake(s_ops_mtx, 0) == pdTRUE) {
        if (s_dump_active && (now - s_dump_last_rx_ms) > 30000) {
            s_dump_active = false;
            s_dump_gen++;
        }
#if defined(ENABLE_LAN_OTA) && ENABLE_LAN_OTA
        if (s_ota_owner != nullptr && (now - s_ota_last_rx_ms) > 15000) {
            abort_active_ota_locked();
        }
#endif
        xSemaphoreGive(s_ops_mtx);
    }
#if defined(ENABLE_LAN_OTA) && ENABLE_LAN_OTA
    if (s_ota_reboot_ms != 0 && (int32_t)(now - s_ota_reboot_ms) >= 0) {
        s_ota_reboot_ms = 0;
        ESP.restart();
    }
#endif

    // Execute pending BLE scale tare on the main loop() thread (re-verify idle + scale connected)
    if (s_tare_pending) {
        s_tare_pending = false;
        volatile uint8_t *sc = OLI_SYM_BLE_SCALE_STATE();
        if (OLI_SYM_MACHINE_STATE() == 0 && sc && sc[0] == 3) {
            OLI_SYM_BLE_SCALE_TARE(sc);
        }
    }

    // Execute pending profile switch on the main loop() thread (re-verify idle, refresh LVGL main screen & push WS immediately)
    if (s_pending_profile_idx >= 0) {
        int32_t pidx = s_pending_profile_idx;
        s_pending_profile_idx = -1;
        if (OLI_SYM_MACHINE_STATE() == 0 && pidx < OLI_SYM_PROFILE_COUNT()) {
            if (OLI_SYM_PROFILE_SELECT(pidx)) {
                OLI_SYM_UI_SET_PROFILE_NAME(OLI_SYM_PROFILE_ACTIVE_NAME());
                OLI_SYM_UI_REFRESH_PROFILE();
                s_last_cache_ms = 0;
                s_last_push_ms = 0;
                s_last_ha_ms = 0;
            }
        }
    }

    // Execute pending steam boiler toggle/level change on the main loop() thread (idle-only)
    if (s_pending_steam_lvl >= 0) {
        int8_t lvl = s_pending_steam_lvl;
        s_pending_steam_lvl = -1;
        if (OLI_SYM_MACHINE_STATE() == 0) {
            apply_steam_level_on_loop((uint8_t)lvl);
        }
    }

    // Flush queued NVS config writes solely on loopTask (prevents AsyncTCP/loopTask concurrent NVS writes)
    if (s_zh_cfg_dirty) {
        s_zh_cfg_dirty = false;
        save_zh_cfg();
    }

    // Execute pending profile parameter/curve edit on the main loop() thread (idle-only)
    PendingProfileEdit ed = {};
    bool have_prof_edit = false;
    portENTER_CRITICAL(&s_cfg_mux);
    if (s_pending_prof_edit.pending) {
        ed = s_pending_prof_edit;
        s_pending_prof_edit.pending = false;
        have_prof_edit = true;
    }
    portEXIT_CRITICAL(&s_cfg_mux);
    if (have_prof_edit) {
        if (OLI_SYM_MACHINE_STATE() == 0 && ed.idx >= 0 && ed.idx < OLI_SYM_PROFILE_COUNT()) {
            bool has_meta = ed.has_tc || ed.has_tw || ed.has_pre || ed.has_mode;
            bool updated = false;
            if (has_meta) {
                const uint8_t *orig = (const uint8_t *)OLI_SYM_PROFILE_META(ed.idx);
                if (orig) {
                    uint8_t prof35[35];
                    memcpy(prof35, orig, 35);
                    if (ed.has_tc) prof35[33] = ed.tc;
                    if (ed.has_tw) prof35[34] = ed.tw;
                    if (ed.has_pre) { prof35[28] = (ed.pre > 0) ? 1u : 0u; prof35[31] = ed.pre; }
                    if (ed.has_mode) prof35[24] = ed.mode;
                    OLI_SYM_PROFILE_UPDATE(ed.idx, prof35);
                    updated = true;
                }
            }
            if (ed.has_curve) {
                OLI_SYM_PROFILE_SET_CURVE(ed.idx, ed.curve);
                updated = true;
            }
            if (updated) {
                if (ed.idx == OLI_SYM_PROFILE_ACTIVE_IDX()) {
                    OLI_SYM_UI_SET_PROFILE_NAME(OLI_SYM_PROFILE_ACTIVE_NAME());
                    OLI_SYM_UI_REFRESH_PROFILE();
                }
                s_last_cache_ms = 0;
                s_last_push_ms = 0;
                s_last_ha_ms = 0;
            }
        }
    }

    // Execute pending /o1y/profiles.bin atomic restore on the main loop() thread (idle-only)
    // LittleFS lfs_rename() atomically replaces existing destination without removing /o1y/profiles.bin first
    size_t rlen = 0;
    bool have_restore = false;
    if (s_ops_mtx && xSemaphoreTake(s_ops_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (s_pending_restore_ready) {
            s_pending_restore_ready = false;
            s_restore_in_progress = true;
            rlen = s_pending_restore_len;
            have_restore = true;
        }
        xSemaphoreGive(s_ops_mtx);
    }
    if (have_restore) {
        if (OLI_SYM_MACHINE_STATE() != 0) {
            s_restore_status = 5;
        } else if (rlen >= 69 && rlen <= 1677) {
            File tf = LittleFS.open("/o1y/profiles.tmp", "w");
            if (!tf) {
                s_restore_status = 2;
            } else {
                size_t w = tf.write(s_pending_restore_buf, rlen);
                tf.flush();
                tf.close();
                if (w != rlen) {
                    LittleFS.remove("/o1y/profiles.tmp");
                    s_restore_status = 3;
                } else if (LittleFS.rename("/o1y/profiles.tmp", "/o1y/profiles.bin")) {
                    s_restore_status = 1;
                    OLI_SYM_PROFILES_RELOAD();
                    OLI_SYM_UI_SET_PROFILE_NAME(OLI_SYM_PROFILE_ACTIVE_NAME());
                    OLI_SYM_UI_REFRESH_PROFILE();
                    s_shots_cache_dirty = true;
                    s_last_cache_ms = 0;
                    s_last_push_ms = 0;
                    s_last_ha_ms = 0;
                } else {
                    LittleFS.remove("/o1y/profiles.tmp");
                    s_restore_status = 4;
                }
            }
        }
        if (s_ops_mtx && xSemaphoreTake(s_ops_mtx, pdMS_TO_TICKS(500)) == pdTRUE) {
            s_restore_in_progress = false;
            xSemaphoreGive(s_ops_mtx);
        } else {
            s_restore_in_progress = false;
        }
    }

    // Track brew elapsed timer & single-shot summary for pre-infusion (1) and brewing (2);
    // latch s_brew_end_ms when entering post-brew (3) so t stops incrementing during cooldown!
    int32_t cur_state = OLI_SYM_MACHINE_STATE();
    bool is_brew = (cur_state == 1 || cur_state == 2);
    bool was_brew = (s_prev_state == 1 || s_prev_state == 2);
    if (is_brew && !was_brew) {
        s_active_start_ms = now;
        s_brew_end_ms = 0;
        s_cur_shot = {};
        const volatile uint8_t *sc = OLI_SYM_BLE_SCALE_STATE();
        s_shot_has_scale = (sc && sc[0] == 3);
        s_shot_start_w = 0.0f;
        if (s_shot_has_scale) {
            float w = 0.0f;
            memcpy(&w, (const void *)&sc[16], sizeof(float));
            if (isfinite(w) && w >= -500.0f && w <= 3000.0f) s_shot_start_w = w;
        }
    } else if (is_brew) {
        float bar = OLI_SYM_LIVE_PRESSURE();
        if (isfinite(bar) && bar >= 0.0f && bar <= 25.0f && bar > s_cur_shot.peak_p) {
            s_cur_shot.peak_p = bar;
        }
        const volatile uint8_t *t = OLI_SYM_TEMP_FLOW_STATE();
        if (t) {
            s_cur_shot.group_c = t[5];
            float fl = 0.0f;
            memcpy(&fl, (const void *)&t[8], sizeof(float));
            if (isfinite(fl) && fl >= 0.0f && fl <= 50.0f && fl > s_cur_shot.peak_f) {
                s_cur_shot.peak_f = fl;
            }
        }
        if (cur_state == 1) {
            s_cur_shot.preinf_ms = now - s_active_start_ms;
        }
        const volatile uint8_t *sc = OLI_SYM_BLE_SCALE_STATE();
        if (sc && sc[0] == 3) {
            float w = 0.0f;
            memcpy(&w, (const void *)&sc[16], sizeof(float));
            if (isfinite(w) && w >= -500.0f && w <= 3000.0f) {
                float net = s_shot_has_scale ? (w - s_shot_start_w) : w;
                if (net > s_cur_shot.weight_g) s_cur_shot.weight_g = net;
            }
        }
    } else if (!is_brew && was_brew) {
        s_brew_end_ms = now;
        s_cur_shot.dur_ms = (s_brew_end_ms >= s_active_start_ms) ? (s_brew_end_ms - s_active_start_ms) : 0;
        s_cur_shot.stop_reason = OLI_SYM_BREW_STOP_REASON();
        if (s_cur_shot.dur_ms >= 3000) {
            s_cur_shot.seq = s_last_shot.seq + 1;
            s_last_shot = s_cur_shot;
            s_shots_cache_dirty = true;
        }
    } else if (!is_brew && cur_state != 3) {
        s_active_start_ms = 0;
        s_brew_end_ms = 0;
    }
    s_prev_state = cur_state;

    // Never interfere if machine is in SoftAP firmware-update mode; yield STA to prevent AP+STA radio stalls
    wifi_mode_t mode = WiFi.getMode();
    if ((mode & WIFI_AP) != 0) {
        set_wifi_ps_modem(false);
        s_wifi_ps_idle_since_ms = 0;
        if (mode == WIFI_AP_STA) {
            __real__ZN12WiFiSTAClass10disconnectEbb(&WiFi, false, false);
            __real__ZN16WiFiGenericClass4modeE11wifi_mode_t(WIFI_MODE_AP);
        }
#if ENABLE_MDNS
        if (s_mdns_active) {
            mdns_free();
            s_mdns_active = false;
        }
#endif
        return;
    }

    // Background STA Wi-Fi keep-alive: re-read NVS o1y.WifiCfg on each 30s retry so Wi-Fi/password changes take effect
    bool wifi_ok = (WiFi.status() == WL_CONNECTED);
    if (!wifi_ok) {
        set_wifi_ps_modem(false);
        s_wifi_ps_idle_since_ms = 0;
        if (s_was_wifi_connected) {
            s_was_wifi_connected = false;
            s_wifi_drops++;
        }
        if (s_last_about_ip != 0) {
            s_last_about_ip = 0;
            if (zh_refresh_about_ip_label) zh_refresh_about_ip_label();
        }
        if (now > 6000 && (s_last_wifi_try_ms == 0 || (now - s_last_wifi_try_ms) >= 30000)) {
            s_last_wifi_try_ms = now;
            s_ssid[0] = '\0';
            s_psk[0] = '\0';
            Preferences prefs;
            if (prefs.begin("o1y.WifiCfg", true)) {
                // Stock firmware stores ssid/psk as NVS blobs (32 B / 64 B, zero-padded)
                size_t n = prefs.getBytes("ssid", s_ssid, sizeof(s_ssid) - 1);
                if (n > 0) {
                    s_ssid[n] = '\0';
                    n = prefs.getBytes("psk", s_psk, sizeof(s_psk) - 1);
                    s_psk[n] = '\0';
                }
                prefs.end();
            }
            if (s_ssid[0] != '\0') {
                s_wifi_reconnects++;
                __real__ZN16WiFiGenericClass4modeE11wifi_mode_t(WIFI_STA);
                WiFi.begin(s_ssid, s_psk);
            }
        }
        return;
    }
    s_was_wifi_connected = true;
    {
        uint32_t cur_ip = (uint32_t)WiFi.localIP();
        if (cur_ip != 0 && cur_ip != s_last_about_ip) {
            s_last_about_ip = cur_ip;
            if (zh_refresh_about_ip_label) zh_refresh_about_ip_label();
        }
    }

#if ENABLE_SNTP
    if (!s_sntp_started && current_unix_ts() == 0) {
        s_sntp_started = true;
        configTime(8 * 3600, 0, "ntp.aliyun.com", "pool.ntp.org");
    }
#endif

    // Apply weekend auto-steam policy once per boot after SNTP syncs wall-clock time
    bool wknd_auto_tick;
    uint8_t def_lvl_tick;
    portENTER_CRITICAL(&s_cfg_mux);
    wknd_auto_tick = s_steam_weekend_auto;
    def_lvl_tick = s_steam_default_lvl;
    portEXIT_CRITICAL(&s_cfg_mux);
    if (wknd_auto_tick && !s_weekend_policy_applied && !s_steam_manual_override && cur_state == 0) {
        if (current_unix_ts() > 0) {
            time_t now_t = time(nullptr);
            struct tm tm_now;
            if (localtime_r(&now_t, &tm_now)) {
                s_weekend_policy_applied = true;
                bool is_weekend = (tm_now.tm_wday == 0 || tm_now.tm_wday == 6);
                uint8_t target_lvl = is_weekend ? def_lvl_tick : 0u;
                const uint8_t *cfg = OLI_SYM_MACHINE_SETTINGS();
                uint8_t cur_en = OLI_SYM_STEAM_ENABLED() ? 1u : 0u;
                uint8_t cur_lvl = cfg ? cfg[2] : 0u;
                if ((target_lvl == 0 && (cur_en != 0 || cur_lvl != 0)) ||
                    (target_lvl > 0 && (cur_en == 0 || cur_lvl != target_lvl))) {
                    apply_steam_level_on_loop(target_lvl);
                }
            }
        }
    }

    // Wi-Fi is connected: start port 8080 server once
    if (!s_srv_started) {
        start_telemetry_server();
        return;
    }
#if ENABLE_MDNS
    if (!s_mdns_active) {
        ensure_mdns_started();
    }
#endif

    // Idle Wi-Fi power save: enable WIFI_PS_MIN_MODEM when idle with no WS clients/dump/OTA for 5s
    {
        bool busy_net = (cur_state != 0) || !s_ws || (s_ws->count() > 0) || s_dump_active;
#if defined(ENABLE_LAN_OTA) && ENABLE_LAN_OTA
        if (s_ota_owner != nullptr || s_ota_handle != 0 || s_ota_committed) busy_net = true;
#endif
        if (busy_net) {
            s_wifi_ps_idle_since_ms = 0;
            set_wifi_ps_modem(false);
        } else {
            if (s_wifi_ps_idle_since_ms == 0) {
                s_wifi_ps_idle_since_ms = now;
            } else if (!s_wifi_ps_modem && (now - s_wifi_ps_idle_since_ms) >= 5000) {
                set_wifi_ps_modem(true);
            }
        }
    }

    // Refresh cached LittleFS shot/backup index on loopTask ONLY when idle & dirty (boot / post-brew / ?refresh=1)
    if (cur_state == 0 && s_shots_cache_dirty) {
        refresh_shots_cache();
    }

    // Periodic cleanup every 2s (allow up to 4 concurrent clients) + 10s ping to prune half-open TCP sockets
    if (now - s_last_clean_ms >= 2000) {
        s_last_clean_ms = now;
        s_ws->cleanupClients(4);
    }
    if (s_ws->count() > 0 && (now - s_last_ws_ping_ms >= 10000)) {
        s_last_ws_ping_ms = now;
        s_ws->pingAll();
    }

    // Track BLE scale connection drops/reconnects & idle fast-weighing (>=0.2g change -> 5Hz for 3.5s)
    const volatile uint8_t *sc_tick = OLI_SYM_BLE_SCALE_STATE();
    bool scale_now = (sc_tick && sc_tick[0] == 3);
    if (scale_now && !s_was_scale_connected) {
        s_was_scale_connected = true;
        s_ble_reconnects++;
        s_has_prev_idle_weight = false;
    } else if (!scale_now && s_was_scale_connected) {
        s_was_scale_connected = false;
        s_ble_drops++;
        s_has_prev_idle_weight = false;
    }
    if (cur_state == 0 && scale_now) {
        float w_now = 0.0f;
        memcpy(&w_now, (const void *)&sc_tick[16], sizeof(float));
        if (isfinite(w_now) && w_now >= -500.0f && w_now <= 3000.0f) {
            if (s_has_prev_idle_weight && fabsf(w_now - s_prev_idle_weight) >= 0.2f) {
                s_scale_fast_until_ms = now + 3500u;
            }
            s_prev_idle_weight = w_now;
            s_has_prev_idle_weight = true;
        }
    }
    bool fast_weigh = (cur_state == 0 && scale_now && (int32_t)(s_scale_fast_until_ms - now) > 0);

    // Update thread-safe cached JSON snapshots (5Hz while brewing or actively weighing beans, 1Hz otherwise)
    uint32_t interval = (is_brew || fast_weigh) ? 200 : 1000;
    if (now - s_last_cache_ms >= interval) {
        s_last_cache_ms = now;
        int32_t st = OLI_SYM_MACHINE_STATE();
        const volatile uint8_t *t = OLI_SYM_TEMP_FLOW_STATE();
        uint8_t boiler = t ? t[4] : 0;
        uint8_t group  = t ? t[5] : 0;
        uint8_t steam  = t ? t[6] : 0;
        uint8_t brew_target = OLI_SYM_BREW_TEMP_SETPOINT();
        int32_t prof_idx = OLI_SYM_PROFILE_ACTIVE_IDX();
        int32_t prof_cnt = OLI_SYM_PROFILE_COUNT();
        const uint8_t *pmeta = (prof_idx >= 0 && prof_idx < prof_cnt) ? (const uint8_t *)OLI_SYM_PROFILE_META(prof_idx) : nullptr;
        uint8_t target_mode = (pmeta && pmeta[24]) ? 1u : 0u;
        char pf_esc[52];
        copy_json_escaped(pf_esc, sizeof(pf_esc), OLI_SYM_PROFILE_ACTIVE_NAME(), 23);
        float flow = 0.0f;
        if (t) {
            memcpy(&flow, (const void *)&t[8], sizeof(float));
            if (!isfinite(flow) || flow < 0.0f || flow > 50.0f) flow = 0.0f;
        }
        float bar = OLI_SYM_LIVE_PRESSURE();
        if (!isfinite(bar) || bar < 0.0f || bar > 25.0f) bar = 0.0f;
        float target_val = OLI_SYM_LIVE_TARGET();
        if (!isfinite(target_val) || target_val < 0.0f || target_val > 25.0f) target_val = 0.0f;
        const volatile uint8_t *sc = OLI_SYM_BLE_SCALE_STATE();
        unsigned scale_ok = (sc && sc[0] == 3) ? 1u : 0u;
        float weight_g = 0.0f;
        if (scale_ok) {
            memcpy(&weight_g, (const void *)&sc[16], sizeof(float));
            if (!isfinite(weight_g) || weight_g < -500.0f || weight_g > 3000.0f) weight_g = 0.0f;
        }
        uint32_t elapsed = 0;
        if (s_active_start_ms > 0) {
            if (st == 1 || st == 2) elapsed = now - s_active_start_ms;
            else if (st == 3 && s_brew_end_ms >= s_active_start_ms) elapsed = s_brew_end_ms - s_active_start_ms;
        }

        uint8_t fault = OLI_SYM_FAULT_CODE();
        uint8_t refilling = OLI_SYM_BOILER_REFILLING() ? 1u : 0u;
        uint8_t paddle_pct = OLI_SYM_PADDLE_PCT();
        if (paddle_pct > 100u) paddle_pct = 100u;
        uint8_t total_steps = OLI_SYM_CURVE_TOTAL_STEPS();
        if (total_steps > 5u) total_steps = 5u;
        uint8_t cur_step = 0u;
        if ((st == 1 || st == 2) && total_steps > 0u && OLI_SYM_CURVE_ACTIVE() != 0u) {
            uint8_t idx = OLI_SYM_CURVE_STEP_IDX();
            cur_step = (idx < total_steps) ? (uint8_t)(idx + 1u) : total_steps;
        }
        const uint8_t *cfg = OLI_SYM_MACHINE_SETTINGS();
        uint8_t steam_en = OLI_SYM_STEAM_ENABLED() ? 1u : 0u;
        uint8_t steam_lvl = cfg ? cfg[2] : 0u;

        char buf[384];
        int n = __real_snprintf(buf, sizeof(buf),
            "{\"s\":%ld,\"b\":%u,\"g\":%u,\"st\":%u,\"bt\":%u,\"p\":%.2f,\"f\":%.2f,\"sc\":%u,\"w\":%.1f,\"t\":%lu,\"pi\":%ld,\"pf\":\"%s\",\"tm\":%u,\"tp\":%.2f,\"fl\":%u,\"rf\":%u,\"pad\":%u,\"cs\":%u,\"ts\":%u,\"se\":%u,\"sl\":%u,\"sw\":%u}",
            (long)st, (unsigned)boiler, (unsigned)group, (unsigned)steam, (unsigned)brew_target,
            (double)bar, (double)flow, scale_ok, (double)weight_g, (unsigned long)elapsed,
            (long)prof_idx, pf_esc, (unsigned)target_mode, (double)target_val,
            (unsigned)fault, (unsigned)refilling, (unsigned)paddle_pct, (unsigned)cur_step, (unsigned)total_steps,
            (unsigned)steam_en, (unsigned)steam_lvl, wknd_auto_tick ? 1u : 0u);

        // Refresh /api/ha snapshot at most 1Hz (keep RSSI/localIP/stack HWM out of 5Hz brew hot path)
        char ha_buf[1280];
        int hn = 0;
        if (now - s_last_ha_ms >= 1000 || s_last_ha_len == 0) {
            s_last_ha_ms = now;
            s_loop_stack_hwm = (uint32_t)uxTaskGetStackHighWaterMark(nullptr);
            uint8_t steam_sec = cfg ? cfg[3] : 0u;
            uint8_t eco_min = cfg ? cfg[17] : 0u;
            uint8_t power_a = OLI_SYM_POWER_MODE_A();
            if (power_a == 0u && cfg) power_a = cfg[18];
            hn = format_ha_json(ha_buf, sizeof(ha_buf), st, boiler, group, steam, brew_target,
                                fault, refilling, paddle_pct, cur_step, total_steps,
                                steam_en, steam_lvl, steam_sec, power_a, eco_min,
                                prof_idx, pf_esc, target_mode, target_val,
                                bar, flow, scale_ok, weight_g, elapsed, now);
        }

        if (n > 0 && (size_t)n < sizeof(s_last_json)) {
            size_t len = (size_t)n;
            bool ha_ok = (hn > 0 && (size_t)hn < sizeof(s_last_ha_json));
            portENTER_CRITICAL(&s_json_mux);
            memcpy(s_last_json, buf, len);
            s_last_json[len] = '\0';
            s_last_json_len = len;
            if (ha_ok) {
                memcpy(s_last_ha_json, ha_buf, (size_t)hn);
                s_last_ha_json[hn] = '\0';
                s_last_ha_len = (size_t)hn;
            }
            portEXIT_CRITICAL(&s_json_mux);
            if (s_ws->count() > 0 && (now - s_last_push_ms >= interval)) {
                s_last_push_ms = now;
                if (s_ws->availableForWriteAll()) {
                    s_ws->textAll(buf, len);
                } else {
                    for (auto &c : s_ws->getClients()) {
                        if (c.status() == WS_CONNECTED) {
                            if (c.canSend()) {
                                c.text(buf, len);
                            } else if (c.queueIsFull()) {
                                c.close();
                            }
                        }
                    }
                }
            }
        }
    }
}

extern "C" void __wrap__Z4loopv(void) {
    __real__Z4loopv();
    zh_ws_tick();
}
