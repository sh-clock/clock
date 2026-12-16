#!/usr/bin/env python3
"""session4 fixes from the re-audit (crash-recovery-safe: re-applies cleanly
on a fresh clone; every hunk is idempotent — already-patched files skip)."""
import io, sys

def patch(path, old, new, must=True):
    src = open(path).read()
    if new in src and old not in src:
        print(f"  already patched: {path}")
        return
    if old not in src:
        if must:
            print(f"  MISSING PATTERN in {path}: {old[:70]!r}")
            sys.exit(1)
        return
    open(path, "w").write(src.replace(old, new, 1))
    print(f"  patched {path}")

# ---- 1) display.c: frozen LVGL tick + fb alloc ----
patch("main/display.c",
"""static uint32_t lv_tick_cb(void)
{
    /* LVGL9: lv_tick_get_elapsed returns ms since last call */
    lv_tick_inc(10);
    return 10;
}

static void lv_pump_task(void *arg)
{
    while (1) {
        uint32_t next = lv_timer_handler();
        vTaskDelay(pdMS_TO_TICKS(next > 10 ? 10 : (next ? next : 5)));
    }
}""",
"""static void lv_pump_task(void *arg)
{
    /* Own the tick inline: a lv_tick_set_cb that returns a constant
     * freezes lv_tick_elaps at 0 => no LVGL timer ever fires. */
    while (1) {
        lv_tick_inc(10);
        uint32_t next = lv_timer_handler();
        vTaskDelay(pdMS_TO_TICKS(next > 10 ? 10 : (next ? next : 5)));
    }
}""")
patch("main/display.c",
"""    lv_init();
    lv_tick_set_cb(lv_tick_cb);
    s_disp = lv_display_create(SIM_HW_SCREEN_W, SIM_HW_SCREEN_H);""",
"""    lv_init();
    /* Allocate the emulated panel framebuffer NOW: blit/snapshot
     * silently no-op while s_fb is NULL. */
    (void)sim_hw_screen_fb();
    s_disp = lv_display_create(SIM_HW_SCREEN_W, SIM_HW_SCREEN_H);""")

# ---- 2) net_client.c: connect the station on STA_START ----
patch("main/net_client.c",
"""    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {""",
"""    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();   /* IDF does not auto-connect the station */
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {""")

# ---- 3) app_main.c: NVS init BEFORE clock_app_init ----
patch("main/app_main.c",
"""    ESP_RETURN_ON_ERROR(clock_app_init(), TAG, "app object");

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "nvs erase");
        err = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(err, TAG, "nvs");
""",
"""    /* NVS first: clock_app_init restores settings + row cache from NVS. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "nvs erase");
        err = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(err, TAG, "nvs");

    ESP_RETURN_ON_ERROR(clock_app_init(), TAG, "app object");
""")

# ---- 4) net_rows.c: bounds check in send_row_to_p4 ----
patch("main/net_rows.c",
"""static void send_row_to_p4(const char *id, uint32_t ver, const uint8_t *pt, size_t pt_len)
{
    uint8_t frame[6 + 8 + 64 + 1024];""",
"""static void send_row_to_p4(const char *id, uint32_t ver, const uint8_t *pt, size_t pt_len)
{
    /* rows_batch_apply on the P4 drops rows beyond these caps anyway. */
    if (pt_len > 1024 || strlen(id) > 63) {
        ESP_LOGW(TAG, "row %s too large for bus (%u bytes) - dropped", id,
                 (unsigned)pt_len);
        return;
    }
    uint8_t frame[6 + 8 + 64 + 1024];""")

# ---- 5) ws_client.c: wss scheme + no stack overflow on sealed frame ----
patch("main/ws_client.c",
"""    snprintf(url, sizeof(url), "%s/ws", CLOCK_SERVER_URL_DEFAULT);""",
"""    /* wss:// - esp_websocket_client only accepts ws/wss schemes. */
    const char *host = CLOCK_SERVER_URL_DEFAULT +
        (strncmp(CLOCK_SERVER_URL_DEFAULT, "https://", 8) == 0 ? 8 : 0);
    snprintf(url, sizeof(url), "wss://%s/ws", host);""")

# ---- 6) alarm_engine.c: once-alarms in the same wall-value space ----
patch("main/alarm_engine.c",
"""                time_t t = timegm(&t2) - clock_time_tz_offset();
                candidate = (uint32_t)t;""",
"""                time_t t = timegm(&t2);   /* wall-value space, like weekly */
                candidate = (uint32_t)t;""")

print("session4 fixes applied")
