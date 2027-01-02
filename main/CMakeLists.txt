set(app_sources "")

if(NOT CONFIG_CLOCK_ENGINE_BUILD)
    # ---- P4 application ----
    list(APPEND app_sources
        app_main.c
        clock_app.c
        alarm_engine.c
        power_modes.c
        sensor_history.c
        ui_clock_face.c
        ui_settings.c
        ui_calendar.c
        ui_history.c
        ui_theme.c
        wake_word.c
        status_display.c
        status_font.c
        display.c
        gt911_touch.c
        pps_time.c
        audio_alarm.c
        row_json.c
        bus_client.c
        bus_proto.c
        setup_channel.c
        alarm_state.c
        gltf_wallpaper.c
        ota_update.c
        )
    # v5.4 OTA Ed25519: vendored ref10 verify-only subset (zlib license,
    # third_party/ed25519/license.txt) — app builds only, the C61 engine
    # never verifies OTA signatures (§18.4: the app owns the key).
    list(APPEND app_sources
        third_party/ed25519/src/fe.c
        third_party/ed25519/src/ge.c
        third_party/ed25519/src/sc.c
        third_party/ed25519/src/sha512.c
        third_party/ed25519/src/verify.c
        )
    list(APPEND app_sources inmp441.c)
    if(CONFIG_CLOCK_SENSOR_SIM)
        # sensors_sim.c exercises the REAL ld6003 codec
        # (ld6003_build_vital_frame / ld6003_feed_byte) — the codec
        # source must compile in sim builds too (it was previously
        # only in the hw branch, which broke the p4q QEMU profile's
        # link: undefined refs from sensors_sim.c). gps_nmea likewise
        # (the sim feeds NMEA sentences through the real parser).
        list(APPEND app_sources
            sensors_sim.c
            sim_hw.c
            ld6003_frame.c
            gps_nmea.c
            )
    else()
        list(APPEND app_sources
            sensors_hw.c
            scd30.c
            ld2450.c
            ld6003.c
            ld6003_frame.c
            veml7700.c
            gps_nmea.c
            audio_hw.c
            ws2812_hw.c
            ssd1306_hw.c
            )
    endif()
else()
    # ---- C61 network + crypto engine ----
    list(APPEND app_sources
        engine_main.c
        net_client.c
        net_rows.c
        crypto_engine.c
        bus_server.c
        ws_frame.c
        ota_engine.c
        setup_channel.c
        ws_client.c
        bus_proto.c
        )
endif()

if("$ENV{IDF_TARGET}" STREQUAL "esp32c61")
    # ---- C61 engine personality ----
    idf_component_register(
        SRCS ${app_sources}
        INCLUDE_DIRS "include" "private"
        REQUIRES nvs_flash esp_timer
        PRIV_REQUIRES nvs_flash esp_netif esp_event esp_timer
            esp_driver_uart esp_rom esp_wifi mbedtls lwip
            esp_http_client esp-tls esp_websocket_client
    )
else()
    # ---- P4 app personality ----
    # glTF wallpaper: cgltf is header-only (INCLUDE_DIRS) and room.glb is
    # embedded as _binary_room_glb_start/_end. App-only — never the C61
    # engine branch above (no LVGL there).
    # v5.5 §18.4: esp_https_ota dropped — the app no longer downloads
    # (the engine streams; ota_update.c uses raw esp_ota_ops + the
    # vendored Ed25519 verify only). app_update provides the OTA APIs.
    # glTF wallpaper textures: gltf_tex.c is the ONE compilation unit
    # defining STB_IMAGE_IMPLEMENTATION for third_party/stb/stb_image.h,
    # vendored VERBATIM (public domain / MIT — provenance, exact upstream
    # commit 21866938dc8288aec83f31bb02e655a0d3847cd7 and sha256 in
    # third_party/stb/license.txt). It decodes the GLB's embedded PNGs
    # into the PSRAM RGB565 texture cache at bake time; the host render
    # harness (scripts/wp_render/Makefile) compiles the same .c so both
    # builds exercise the identical decoder. App-only, like the rest of
    # the wallpaper.
    list(APPEND app_sources gltf_tex.c)
    # glTF wallpaper: cgltf is header-only (INCLUDE_DIRS) and the selected
    # GLB (Kconfig CLOCK_GLT_ASSET) is embedded as
    # _binary_<name>_glb_start/_end. App-only — never the C61 engine
    # branch above (no LVGL there). scfeff.glb 1,175,648 B (default) vs
    # su0303.glb 902,224 B vs room.glb 8,344 B (app image deltas
    # ~+1.13 MB and ~+894 KB over room: verified build with scfeff —
    # p4 clock.bin 2,402,624 B, 43% free in the 4 MB factory
    # partition).
    if(CONFIG_CLOCK_GLT_ASSET_SCFEFF)
        set(WP_GLB "assets/scfeff.glb")
    elseif(CONFIG_CLOCK_GLT_ASSET_SU0303)
        set(WP_GLB "assets/su0303.glb")
    else()
        set(WP_GLB "assets/room.glb")
    endif()
    idf_component_register(
        SRCS ${app_sources}
        INCLUDE_DIRS "include" "private" "third_party/cgltf"
                    "third_party/ed25519/src" "third_party/stb"
        REQUIRES nvs_flash esp_timer
        PRIV_REQUIRES nvs_flash esp_netif esp_event driver esp_driver_mcpwm
            esp_driver_uart esp_driver_i2c esp_driver_i2s esp_driver_gpio
            esp_driver_ledc esp_driver_rmt esp_lcd esp_rom esp_wifi mbedtls lwip
            esp_lvgl_port esp_lcd_st7701 esp_lcd_touch_gt911 led_strip
            app_update fatfs sdmmc esp_driver_sdmmc wear_levelling
        EMBED_FILES ${WP_GLB}
    )
endif()
