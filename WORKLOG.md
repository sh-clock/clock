# WORKLOG — SH-CLOCK (ESP32-P4 + C61 split clock, S3 tester)

Repos:
- `sh-clock/clock`      — this monorepo (P4 app + C61 engine + S3 tester, single VSCode ESP-IDF project)
- `sh-clock/clock-c61`  — (reserved) standalone C61 engine export
- `sh-clock/clock-s3`   — (reserved) standalone S3 tester export
- `sh-clock/harnesses`  — test harnesses (QEMU runners, fake sensors, protocol conformance)
- `sh-clock/clock-app`  — phone app fork (BlackyHawky Clock, GPL-3.0)

## THE COMMANDMENTS (embedded verbatim per user order — DO NOT DELETE)

- PRIORITISE ACCURACY ABOVE ALL ELSE
- PRIORITISE ACCURACY ABOVE ALL ELSE
- PRIORITISE ACCURACY ABOVE ALL ELSE

- TEST ALL WORK PRIOR TO SHIPPING
- UILISE VLM and PIXEL PEEPING capabilities to ENSURE the OUTPUT IS CORRECT
- DO NOT ONLY PERFORM A SMOKE TEST - A FULL AUDIT MUST BE CONDUCTED
- USE MULTIPLE PARALLEL AGENTS TO PERFORM CONSTANT CODE CHECKS
- Once an error is identified, pause, check to the offending lines and surrounding context to ensure it is NOT a FALSE POSTIVE
- If a seperate platform is being used (i.e ESP32-S3 AND ESP32-P4, EMULATE IT AS BEST AS POSSIBLE)
    - You do not have root. Download a reputable toolchain from a reputable source.
    - IF POSSIBLE, use well ESTABLISHED EMULATORS to achieve this purpose.
    IF THIS IS NOT POSSIBLE (i.e certain hardware components):
    - ATTEMPT TO EMULATE ALL HARDWARE COMPONENTS (i.e ILI9488 based screen) using a HOMEMADE EMULATOR built VIA reputable DOCUMENTATION!
- PIRORITISE COPYING VERBATIM CODE FROM Open Source Projects that allow this (i.e Have GPL or similar licences) (to reduce chance of LLM induced error)
    - PORT LOGIC where required, ensuring the functionality remains VERBATIM.
- Once a SIGNIFICANT portion is written, launch 3+ parallel agents to AUDIT the new sections of code - IT IS BETTER TO PREVENT BUGS DURING THE WRITING OF CODE rather than HUNT them down in the future!
- If ANY ERRORS are found, Continue launching audit agents until NO MORE ERRORS ARE FOUND
- ENSURE ALL agents do not have a corrupted context - I.e ENSURE the AGENTS DO NOT ASSUME ANY CODE IS CORRECT - THEY MUST be CRITICAL and HARSH on their inspections
- Perfom CONSISTENT Pushes To an EXTERNAL REPO (if possible) to ENSURE PROGRESS IS NOT LOST should a hang or crash occur
- VISUAL audits are just as important as code audits - DO NOT ASSUME THAT code translates to the correct visuals
- YOU ARE NOT TO stop AUDITING until ALL ERRORS have been removed
- AUDITING MUST be conducted like a REAL HUMAN DEVELOPER.
    - This means ACTUALLY COMMUNICATING with the UI and ENSURING it works AS INTENDED.
    - You are ALLOWED and ENCOURAGED to use harnesses AND debugging code - as long as it is on a seperate branch.
- PARALLEL agents MUST utilise the shared WORKLOG.MD to COORDINATE audits - I.e they are to combine all found errors and cross check them.
- ACCURACY IS VALUED OVER EVERYTHING
- Efficiency is the SECOND most valued thing - CODE MUST BE EFFICIENT!
    An example of what NOT to do is to write a full FIPS js implementation of AES when the native crypto libaries exist!
- Do NOT use shortcuts. Do not use MANUAL PATCHES/HACKS - ALL CODE MUST BE FULLY UNDERSTOOD - Do **NOT** implement patches/hacks to 'fix' the OUTPUT!!
- If CONTEXT is running out: STOP and report what has been done. The ORDER to CONTINUE will be given!
- READ RELEVANT CODE FULLY - DO NOT SKIM READ
- DO NOT HALLUCINATE OR 'overthink' REFERENCES UNTIL HARD EVIDENCE can be EXTRACTED from REAL REPOS OR relevant DOCUMENTATION
- DO NOT ASSUME ANYTHING WITHOUT EVIDENCE
- The KEY AIM is for PRODUCTION READY, BUG FREE CODE. If there are BUGS unearthed by normal usage, you HAVE FAILED.

- Once the code is written and audited, STRESS TEST with multiple parallel agents with Common AND niche cases.
    THIS must COVER A significant proportion of use cases.
    If errors are unearthed, YOU MUST FIX THEM using the method PINNED ABOVE.
    DO NOT apply a FIX, NOT TEST AND SHIP. YOU MUST CONTINUE FIXING AND TESTING UNTIL NO ERRORS ARE FOUND.
    DO NOT BE LAZY. You MUST ACT AS IF YOU ARE A REAL DEVELOPER, but EVEN MORE METICULOUS.

- If a GITHUB PAT is given, (you should be) allowed to utilise github codespaces. ...
- ... (codespace budget rules acknowledged: 120 core-hours/month, 15GB storage; turn off when done)
- Another benefit is you have root and SSH and decent compute power plus larger storage PLUS (free) permeanant repo storage for code - use these to your advantage.
- The same goes for github actions - you are allowed and encouraged to use it if it is a faster alternative. ...
- Your inbuilt summary is almost always outdated or wrong, do not rely on it during thinking time.
- Note: your sandbox is very unreliable and will clear periodically (assume every new prompt). Do NOT rely on it for long term storage!
- If Crashes occur, READ the worklog AND check sandbox state. If Sandbox is wiped, reclone repos (that is exactly why I want consistent remote pushes)

- DO NOT BE LAZY. DO NOT FAIL.

- IF IT IS NOT POSSIBLE TO MEET THESE COMMANDMENTS, STOP AND REPORT WHY.

- RESPOND IN ENGLISH ONLY.
- RESPOND IN ENGLISH ONLY.

## HARDWARE (verified facts)

Board: wireless-tag **WT99P461_S1_1V1** (user calls it "ESP32P4C61-TINY"; Waveshare does NOT sell a board with
that exact name — verified against waveshare.com product category listing 2026-12-11; the wireless-tag board is
the P4+C61 tiny board. On-module C61 talks to P4 over SPI full-duplex via ESP-Hosted on the WT99 sample:
MOSI=GPIO14, MISO=GPIO15, CLK=GPIO18, CS=GPIO19, handshake=GPIO16, data-ready=GPIO17, slave-reset=GPIO13.
The wireless tag board has NO headers on it yet; the S3 devkit does.)

- P4: ESP32-P4NRW32X-S1: dual-core RISC-V @400MHz, 32MB PSRAM on-module, 16MB flash (WT99 sdkconfig).
- C61: ESP32-C61-M,
single core RISC-V + WiFi/BLE. Chip revision min 0x0014 (v6.1.1 Kconfig).
- Screen: Waveshare 4.3inch-DSI-Touch-A: ST7701S MIPI-DSI 2-lane, 480x800 (RGB888), GT911 touch over I2C routed
  through the DSI FPC, 500cd/m2. DSI lane rate per Waveshare sample code (verified against Waveshare esp-idf port
  below).
- I2C bus: SSD1306 0x3C, SCD30 0x61, VEML7700 0x10, GT911 0x5D/0x14 (GT911 0x5D chosen).
- S3: devkit with headers — used as the TESTER (sensor simulation + protocol conformance host).

## User pin map (verbatim from the plan; board pins not connected yet, so pin map is authoritative)

| Pin | Signal | Notes |
|---|---|---|
| IO4 | I2S_BCLK | MAX98357A |
| IO5 | I2S_LRC | MAX98357A |
| IO6 | I2S_DIN | MAX98357A |
| IO7 | LD6003_EN | TPS62827 EN (LP-domain pin, radar gating) |
| IO8 | VEML7700_INT | threshold interrupt (LP pin, wake-on-light) |
| IO9 | AMP_SD | MAX98357A shutdown |
| IO10 | WS_DIN | WS2812B (RMT) |
| IO16 | I2C0_SDA | SDA |
| IO17 | I2C0_SCL | 100 kHz (SCD30 max) |
| IO18 | UART3_RX | LD6003 @115200 |
| IO19 | UART3_TX | LD6003 |
| IO20 | PPS_CAP | GPS 1PPS → MCPWM capture |
| IO21 | RADAR_EN | LD2450 MOSFET gate |
| IO32 | UART1_RX | LD2450 @256000 |
| IO33 | UART1_TX | LD2450 |
| IO45 | UART2_RX | GPS AN3126 NMEA/UBX |
| IO46 | UART2_TX | GPS |

## Architecture decisions (verified against protocol v5.0 upload)

- Monorepo, ONE VSCode ESP-IDF v6.1.1 project: targets `esp32p4` (app), `esp32c61` (engine), `esp32s3` (tester).
- P4 = display/alarm app: NO keys, NO network. C61 = network+crypto engine: AES1+AUTH_CLOCK in NVS,
  AES-GCM software (mbedTLS), esp_websocket / esp_http_client, SNTP. NOT esp_hosted (protocol §18.2) —
  the C61 is a standalone protocol client over its own WiFi; the P4 talks to it via UART RPC
  (protocol §18.4 sketch: CONFIG_VER, ROWS_BATCH, EVENT, PRESENCE, TIME, NET_STATE, OTA_BLOCK, SAS_SHOW /
  ROWS_ACK, TELEMETRY, EXIT_PROOF, OTA_BEGIN/COMMIT, SAS_CONFIRM).
- Sensor simulation: ONE compiler flag `CONFIG_CLOCK_SENSOR_SIM` (Kconfig bool) — when set, all sensor drivers
  (SCD30, LD2450, LD6003, VEML7700, GPS, GT911, SSD1306, WS2812) are replaced by simulated data feeds. Also
  honored identically on S3 tester.
- S3 tester = same clock app built for esp32s3 with ILI9488 SPI display emulator harness + sensor sim; used to
  exercise the full state machine, alarm engine, protocol client (against a local fake Worker), and render the UI.

## Log

YYYY-MM-DD HH:MM — event — author

## Session log 2027-01-02 (wave 10, audit-fix wave)

Hostile-audit wave-10 findings, each re-verified in code before fixing:

- **P1-1 seqlock two writers** (`clock_app.c`): the sensor snapshot had TWO
  writers (sensor task `sensors_hw.c:89`, GPS task `gps_nmea.c:114/189`)
  sharing one bare seqlock — two unsynchronized `seq++` pairs can read even
  mid-write, so readers accepted torn structs. Writers now serialize on
  `sensors_write_lock` (created in `clock_app_init`); `signal_fence` upgraded
  to `thread_fence`; new `clock_sensors_write_begin/_commit` RMW pair (GPS
  path) so GPS updates also stop losing sensor-poll fields. Readers stay
  lock-free. Test: net_selftest T32 (two pthread writers + reader hammer, 137
  checks).
- **P1-2 NIGHT_SLEEP dead-LD6003 trap** (`power_modes.c`): exit rule b needs
  LD6003 presence; with the radar disconnected (no wake button, wake word
  opt-in) the clock sat screen-off until morning. New exit c: bright room
  (lux>threshold) sustained 120 s with `ld6003_connected==false` (the honest
  absent-sensor tri-state, NOT presence==false) → NIGHT_STANDBY — the night
  twin of the DAY_IDLE dead-radar lockout. Header now documents the EN-pin
  deviation honestly (the plan's HR-shutdown rule is deliberately not applied:
  presence is the wake source). Test: stress `nightescape` (incl. the
  connected-but-absent control that must NOT escape).
- **P2-1 escalation cap MISSED never untracked** (`alarm_engine.c`):
  `alarm_is_active()` stuck true forever (banner stuck, spurious later
  SILENCED). Cap branch now `ring_untrack()`s BEFORE emit. Test: p4_selftest
  S7 (ring → +366 min wall jump → MISSED → not active, no SILENCED).
- **P2-2 snooze re-ring ignored disabled/gated rows** (`alarm_engine.c`
  snooze_tick): a snoozed alarm disabled (or switch-gated) mid-snooze still
  re-rang. Now cancelled, last_fired NOT consumed. Test: p4_selftest S8.
- **P2-3 ring order** (`audio_alarm.c`): `power_modes_alarm_set(true)` (drops
  LD6003 EN) now precedes the WS2812 flash + audio ramp (plan brownout order).
  Pinned by stress `dualalarm` (ld6003 down while ramp audible).
- **P2-4 end events killed a co-ring's audio** (`audio_alarm.c`): SILENCED/
  MISSED/SNOOZED stopped flash+ramp unconditionally; now only when
  `alarm_is_active()` is false. `end_one()` untracks BEFORE emit so the audio
  task's check is race-free. Test: stress `dualalarm` (two require_exit rings
  1 min apart; exit-proof the first; second's audio+LED continue, last end
  stops all).
- **P2-5 degraded boot was silent** (`app_main.c`): the degraded path never
  started audio_alarm/ws2812 — alarms muted whenever boot degraded. Now
  attempted (guarded, honest failure logs, idempotent `audio_alarm_start`);
  comment states the display/banner limitation plainly.
- **P2-6 wake_word reentrancy + mic chunk drop** (`wake_word.c`):
  `ww_dtw_distance`'s shared static cost matrix was called from BOTH the
  sensor task and the LVGL task — app-half `s_ww_lock` now serializes
  feed/test (stack matrix rejected: 3844 B vs 4 KB sensor stack; documented
  on the function). Mic buffer-full case now slides (drop oldest half, append
  chunk head) instead of discarding the chunk AND the buffer; the all-silent
  flush compares against the retained half so a stale utterance cannot pin
  the window (caught by the stress wakeword gate during this session).
  wakeword_host_test.c was stale at HEAD (8800-sample buffers vs the
  16000-sample synthesizer → d=1e9, 4/6 FAIL) — buffers fixed, 6/6 PASS.
- **P3s**: minute-crossing fire detection in schedule_tick (a GPS-jump or
  stalled tick no longer misses the hh:mm; normal sec-0 behavior identical);
  `alarm_engine_silence` dead API deleted; statusbar wifi rssi cleared to
  INT8_MIN when the bus NET_STATE goes down (+ `WIFI:--` render);
  sensor_history_query hours underflow guard; alarm_state.c false "rechecked
  on load" comment fixed; audio_hw.c torn int64 ramp stamp → wrap-safe u32
  micros. NOT fixed (documented in code): NVS opts read amplification in
  alarm_switch_gates/hardsw_tick (needs cross-task cache invalidation; cost
  measured acceptable at 1 Hz).

Gates: net 137/137 (T32 added), sas 45/45, pps_cap 135/135, stress 13/13
scenarios (nightescape + dualalarm added; run_all.sh + CI counts updated),
goldens 19/19 byte-identical, wakeword host 6/6, ws+p4 selftests plain+ASan
green, history selftest green, hw+ld6003 syntax green. p4/c61/p4q idf.py
builds: not runnable locally (no ESP-IDF in sandbox) — CI matrix builds all
three on push.

## Session log 2026-12-29 (wave 4, agent I) — LIVE E2E: C61 protocol stack vs production worker

### DONE (all live, against https://api.sh-clock.workers.dev, proto v5.1)
- scripts/live_e2e/ — NEW host harness: the REAL main/ sources (ws_frame.c, ws_client.c, crypto_engine.c, bus_proto.c, net_rows.c, net_client.c single-TU like net_selftest) compiled against the ws_selftest fake_idf core + NEW live transport shims: real TLS (OpenSSL, SNI + hostname verify + system CAs) with a real RFC 6455 websocket client (masked client frames, fragmentation, ping/pong, Sec-WebSocket-Accept verified) and a real HTTPS client. NO product source changed; the only shared-shim change is an additive `fs_rand_seed()` (real entropy for live nonces — the fixed 0xC0FFEE seed would repeat GCM nonces across runs under the same key).
- Credentials: §8.6 invite + test password read at RUNTIME from the owner's download dir / env (nothing secret committed; harness dir grepped clean). Keys derived the phone way in C (argon2id via system libargon2 -> GCM unwrap AAD "boot" -> HKDF subkeys), AUTH_UI cross-checked against invite.auth_ui, then installed through the PRODUCT entry point crypto_engine_setup_install (the §8.5 path) — engine derives its own subkeys via the PSA shim.
- Scenario verified LIVE, 45/45 checks PASS, plain + ASan/UBSan, zero sanitizer findings: no-auth /version silent 404; /config via product net_get (AUTH_CLOCK class, ep=1, kdf+salt match invite, CONFIG_VER on the bus); UI-class PUT (harness GCM, §6 AAD, AUTH_UI bearer); product sync_rows manifest walk -> GET -> crypto_engine_row_decrypt -> ROWS_BATCH decoded by the product bus_proto codec, payload match; §9a R1 bandwidth skip on the second sync (no re-GET, cache re-emit); product ws_client over real wss (Authorization bearer, engine class) vs a Node UI counterparty running the deployed client repo's crypto: engine status + ring frames decrypt under K_c2u JS-side, ring occ engine-HMAC == JS deriveOcc, ui status(away) -> PRESENCE(0) bus relay, ui exit_proof -> validated (occ + outstanding) -> EXIT_PROOF_SEALED, stale-ts frame rejected (DO window first, engine's own §10 window proven directly with ws_frame_build + ws_replay_ok); UI-class DELETE + idempotent re-DELETE + engine GET -> silent 404.
- Server behavior learned (not a bug, §9 semantics): DELETE leaves a per-id tombstone VER FLOOR — a later PUT at the same ver is a silent rebase that STAYS deleted ("deleted":true in the response). The harness therefore uses a unique row id per run (LIVE_E2E_ALM passed to the Node side).
- Product bugs found: NONE. One harness-side red herring during bring-up: CF rejects SNI-less TLS handshakes (alert 40) — fixed by SSL_set_tlsext_host_name alongside SSL_set1_host in the shims.
- Regressions after the shim change: ws_selftest PASSED (engine + P4 hop, plain + ASan/UBSan), net_selftest 116/116 PASSED.
- Note: worked in a private clone (repos/clock-live) — a sibling agent was concurrently in repos/clock on branch dsi-timing-alt; no file mixing occurred (their modified files were main/Kconfig.projbuild, main/gt911_touch.c, main/include/gt911.h, main/private/display_p4.inc — untouched here).


## Session log 2026-12-11 (build session 1)

### DONE (verified by real compiles with the official ESP-IDF v6.1.1 toolchain)
- Toolchain: ESP-IDF v6.1.1 (git clone, install.sh, riscv32+xtensa GCC 15.2) — WORKING.
- QEMU: espressif qemu esp-develop-9.2.2-20261109 (riscv32: esp32p4/esp32c61 machines; xtensa: esp32s3) installed at /home/z/qemu/qemu/bin with LD_LIBRARY_PATH=/home/z/qemu/lib (libslirp extracted from Ubuntu jammy deb, no root).
- Monorepo /home/z/my-project/clock = ONE VSCode ESP-IDF project, 3 targets:
  * esp32p4 — clock app (LVGL9 + esp_lvgl_port + esp_lcd_st7701 DSI + GT911 + led_strip v3): BUILDS.
  * esp32c61 — engine (net_client, crypto via mbedTLS v4 PSA API, bus_server, ws_frame, ota, setup_channel): BUILDS.
  * esp32s3 — tester with CONFIG_CLOCK_SENSOR_SIM=y: BUILDS (after moving the 1.15MB sim framebuffer to SPIRAM).
- Sensor simulation behind ONE flag: CONFIG_CLOCK_SENSOR_SIM (Kconfig; sensors_sim.c+sim_hw.c vs sensors_hw.c+drivers). Same flag honored on P4/S3.
- Bus protocol v5.0 §18.4 frames: bus_proto.c (CRC-32, magic, ver, resync parse) with encode/parse used by both P4 bus_client and C61 bus_server.
- Alarm engine: weekly/once, 05:00 floor, last_fired NVS suppression (alarm_state.c), require_exit escalation 5min re-ring + 360min cap -> MISSED, snooze/silence.
- Power modes state machine per plan: NIGHT_STANDBY/NIGHT_SLEEP/DAY_IDLE/ACTIVE/ALARM with lux+time window+presence rules.
- pps_time: MCPWM capture (IDF 6.1.1 real API: mcpwm_capture_*, 1MHz resolution) + second pump with CLOCK_1PPS_TICK_LEAD_MS.
- Crypto (C61, PSA): HKDF "clock-v5/<domain>" subkeys, GCM row decrypt AAD u8(len(id))||id||u32be(ver)||u32be(ep), WS AAD "ws"||kind||u32be(ts), occ HMAC hex16. Tag fail => DROP (T2).
- CI: .github/workflows/ci.yml builds all 3 targets on push.
- License: GPL-3.0 (inherited from repo LICENSE).

### BLOCKERS (report per commandments)
- PAT has READ ONLY access (no Contents:write) — every push/API-write returns 403.
  Need Contents:Read+write (+Workflows:Read+write for CI file) on a fine-grained PAT for sh-clock/* repos to push.
  Meanwhile everything is committed locally in /home/z/my-project/clock and snapshotted to download/.

### NOT DONE YET (next session, in order)
1. Audit pass (3+ parallel agents): alarm engine edge cases, power-mode transitions, row_json strictness, bus framing fuzz, PSA crypto vs protocol spec.
2. QEMU boot test of the three images (qemu-system-riscv32 -M esp32p4 etc.), serial log audit, fix boot panics.
3. Visual audit: render UI via sim framebuffer -> PPM snapshot -> VLM/pixel peeping (sim_hw_screen_snapshot exists).
4. Stress tests: parallel agents with common+niche cases; fix until clean.
5. glTF wallpaper renderer (ACTIVE mode) — not started (deferred by design to after core audit).
6. X25519 setup channel full implementation (setup_channel.c is stage-1 stub).
7. OTA Ed25519 verify + esp_serial_flasher reflash of engine (ota_engine.c is stub).

### Facts verified this session (for future agents, do NOT re-derive)
- "ESP32P4C61-TINY" does not exist on Waveshare (checked waveshare.com category listing + wiki). The wireless-tag WT99P461_S1_1V1 is the P4+C61 tiny board; esp_hosted SPI pins from its sdkconfig: MOSI=14, MISO=15, CLK=18, CS=19, handshake=16, data-ready=17, slave-reset=13. User's pin map (IO16/17 I2C etc.) takes precedence as the board has no headers yet.
- ESP-IDF v6.1.1 tag exists; supports esp32p4/esp32c61/esp32s3 (Kconfig + toolchains verified).
- esp_lcd_st7701 v2.0.3 (targets s3/s31/p4), esp_lvgl_port 2.8.0, lvgl 9.2, led_strip v3 (v2.5.5 breaks on IDF6).
- mbedTLS v4 in IDF6: classic gcm/hkdf headers moved; use PSA crypto API (psa/crypto.h).
- i2c_device_config_t uses .device_address (not .dev_addr); i2s_std uses .gpio_cfg; MCPWM capture uses mcpwm_capture_* types.
- The S3 sdkconfig needs CONFIG_LV_FONT_MONTSERRAT_48=y (p4 got it appended too).


## Session log 2026-12-11 (session 2 — audit + fix wave)

### Audits (4 parallel agents, ~90 findings total)
All four ran with instructions to assume nothing is correct and verify against real code/spec:
1. alarm engine + row_json: 6 CRITICAL / 8 MAJOR / 3 MINOR
2. power modes + sensors + sim + pps_time: 9 CRITICAL / 9 MAJOR / 7 MINOR
3. bus framing + net client: 6 CRITICAL / 9 MAJOR / 6 MINOR (proved bus CRC/body overlap with a host-compiled round-trip test)
4. crypto + engine vs protocol v5.0 spec: 4 CRITICAL / 6 MAJOR / 8 MINOR (verified HKDF-no-salt PSA semantics correct; found occ HMAC usage-flag bug)

### Fixes applied this session (ALL verified by rebuilding all 3 targets clean)
- bus_proto.c: body now starts at offset 6, CRC after body — proven by scripts/bus_roundtrip_test.c (host gcc test PASSES: payload round-trip, corruption detect, stream framing, truncation).
- bus_client.c: moved to UART4 IO14/15 on P4 (UART1 belongs to LD2450 per pin map; IO34/35 are PSRAM pads — avoided); RX buffer 1104 bytes (OTA_BLOCK fits), chunk reads, magic resync instead of drop-all, per-type len validation before struct reads; sim loopback corrected.
- bus_server.c (C61): full RX task now handles TELEMETRY (radios suspend), EXIT_PROOF (computes occ via crypto engine + queues for WS), OTA/SAS/ROWS_ACK frames; added net_state/config_ver/time/rows_batch/event senders.
- alarm_engine.c: NVS keys now hashed "f%08x" (15-char limit OK); suppression is date<=last_fired per §11; snooze = absolute re-ring timestamp (survives midnight + row refreshes); escalation uses guarded arithmetic for backward time steps; 12 escalation slots (== max alarms); queue depth 16 with loud drop logging; alarm_engine_next_ts() for statusbar.
- alarm_state.c: hashed-key NVS (NVS 15-char key limit was a real defect).
- clock_app.c: clock_row_cache_set_last_fired (targeted update, no stale-snapshot replaces); NVS row-cache mirror save/restore (§18.3 — alarms survive reboot with engine dead).
- power_modes.c: NIGHT_SLEEP now escapes at day-start regardless of lux (was a trap state); NIGHT_STANDBY demotes when dark again; last_presence_us reset on walk-in (no ACTIVE/DAY_IDLE flapping); LD6003 kept in NIGHT_SLEEP only while HR detectable (user rule); radios suspend actually signalled over bus (TELEMETRY); ld2450_connected guard so a dead radar can't fabricate absence.
- ld2450.c: REWRITTEN from the real ESPHome driver (frame AA FF 03 00 + 3x8B targets + 55 CC footer, NO checksum, sign-magnitude coords, presence = any target distance != 0, light 2-frame gate). Old checksum math made every real frame invalid.
- ld6003.c: strict key:value scanner (old atoi(p+8) always parsed 0); 3s silent-gap disconnect detection.
- veml7700.c: lux/count 0.0036 (gain x1 IT 100ms datasheet).
- gps_nmea.c: RMC no longer clobbers GGA sats/uncertainty.
- pps_time.c: thread-safe waiter slots (portMUX); sim no longer double-increments epoch (pps_sim_mark_edge mirrors the ISR only); no busy spin; s_pps flags actually used by API.
- crypto_engine.c: occ HMAC now PSA_KEY_USAGE_SIGN_MESSAGE + return checked (was always zeros); set_epoch persists to NVS; HKDF failures logged distinctly.
- net_client.c: full read loop (no body truncation); 5-min sync cadence (no 30s storm); weekly SNTP; net_client_set_radios() for night suspend; exit proof path.
- net_rows.c: decrypted rows now FORWARDED to the P4 (ROWS_BATCH — was a TODO); NULL-safe b64 extraction; ct cap 8192 (spec ROW_CT_MAX); /config ep ingested -> CONFIG_VER to P4; cached bearer.
- ws_client.c (new): real WebSocket client (esp_websocket_client managed component), 300s ping keepalive, exit-proof queue, event relay.
- app_main.c: NVS row-cache restore before alarm engine; UI tick task (1 Hz clock face refresh — face was never updated before!); alarm override setting honored; idempotent degraded boot (no double alarm task).
- audio_hw.c: ramp task now actually started (alarm was silent on real HW); AMP_SD polarity fixed (active-high shutdown, HIGH at boot).
- display/sensors init order fixed; C61 per-target component rules in idf_component.yml (display deps skip on c61) + CMake per-personality PRIV_REQUIRES.

### State at end of session 2
- ALL THREE TARGETS BUILD CLEAN on ESP-IDF v6.1.1 (p4 app, c61 engine, s3 tester).
- Host round-trip test passes: scripts/bus_roundtrip_test.c.
- NEXT (session 3): QEMU boot test of the P4 image + visual audit (render via sim framebuffer -> PPM -> VLM), re-audit pass on the fixed code (esp. row_json forward-compat skip + settings persistence + ui_calendar refresh wiring), stress tests.
- Known deferred: glTF wallpaper renderer, X25519 setup channel full flow, OTA Ed25519 verify, settings NVS persistence, ui_calendar_refresh caller, row_json string-with-braces edge in unknown-field skip.


## Session log 2026-12-11 (session 3 — QEMU boots + visual audit + deferred fixes)

### Sandbox was wiped again — full recovery executed per commandments
Recloned from sh-clock/clock (HEAD 18440ab), reinstalled ESP-IDF v6.1.1 + QEMU
(esp-develop-9.2.2-20261109 riscv32+xtensa; libslirp from Debian trixie .deb
extracted to /home/z/qemu/lib, LD_LIBRARY_PATH), all 3 targets rebuilt clean.

### QEMU boot tests (real emulator runs, full-system)
- **S3 tester: PASS.** Merged 16MB image booted in qemu-system-xtensa -M esp32s3.
  Serial log shows the FULL boot: row-cache NVS restore -> PPS init (MCPWM cap IO20)
  -> sim banner -> sim display up (160x240) -> alarm engine (queue=16 esc=12) ->
  bus client up (uart4 @2Mbaud) -> GPS epoch set -> power-mode automaton:
  ACTIVE -> DAY_IDLE -> NIGHT_SLEEP (midnight local, dark) -> NIGHT_STANDBY at
  t+30s when the scripted timeline turns light on with presence -> LD6003 EN
  re-enabled. Exactly per the user's power-mode spec.
- S3 config fixes made by these runs: CONFIG_SPIRAM off for the tester (QEMU has
  no PSRAM and real no-PSRAM S3 boards would abort too); sim screen canvas now
  Kconfig-able (CONFIG_CLOCK_SIM_SCREEN_SMALL=160x240, fits internal heap);
  NULL-guards in sim_hw blit/snapshot (a 460KB alloc failure crashed blit).
- **P4: blocked by QEMU's PSRAM model, honestly documented.** qemu esp32p4
  provides the 64MB cached PSRAM window (esp32p4_psram_mem.c, identity MMU) but
  does NOT emulate the MSPI hex-PSRAM chip-probe transaction IDF performs
  (write+readback via FIFO); probe reads 0 => "PSRAM chip is not connected" =>
  app aborts (its .rodata XIPs into 0x48000000). A PSRAM-ignore variant boots
  further but cannot execute the app. Conclusion: full-system P4 emulation is
  not possible with this QEMU build; S3 covers all shared logic (same code
  path), and the P4's DSI/display path is covered by the host LVGL harness.

### Visual audit (host harness, real code, real LVGL, full 480x800)
scripts/host_harness: the REAL ui_clock_face/ui_theme/ui_calendar/ui_settings/
status_display/status_font compiled on host with real LVGL (managed component),
fake IDF headers, model fakes. 5 PPM snapshots -> pixel-peeping analysis:
- FOUND+FIXED a REAL color bug: LVGL RGB888 in-memory byte order is B,G,R
  (proven empirically: 0xFF0000 renders as 00 00 ff). Both sim flush
  (display.c) and harness wrote LVGL bytes as RGB => every color channel-
  swapped. Fixed with a BGR->RGB swap in both flush paths.
- FOUND+FIXED: on-target sim display ran LVGL at RGB565 (IDF default) while
  the framebuffer/blit assumed RGB888 (stride+channel corruption). Now forces
  LV_COLOR_FORMAT_RGB888 before set_buffers.
- VERIFIED after fixes: night face = PURE BLACK bg + exact #FFB56B (255,181,107)
  orange text; ACTIVE face layout = 4 sensor chips top-right (x=340..466,
  y=8..200), big time label centered (x=140..340 = 200px wide, y=344..376);
  time label ink 38.9%; statusbar: 3 text lines in bands 0-32/32-64/64-96 with
  ink, band 3 empty (128x32 = 4 pages, correct).
- GDDRAM target reworked: status_display_target_gddram_set() registered by
  real driver (ssd1306_hw.c), sim (sim_hw.c), and harness.

### row_json forward-compat fixed (host-tested)
String-aware unknown-value skip (braces inside quoted strings no longer corrupt
the depth count), true/false/null literal skip, unknown non-literals rejected,
date validation (y 2000-2127, m 1-12, d 1-31). Host test /tmp/rj_test.c:
T1 string-braces PASS, T2 null PASS, T3 invalid date rejected PASS,
T4 numeric skip PASS, T5 array-with-braces PASS.

### Other fixes this session
- Settings NVS persistence (blob "settings" in ns "clock": save on store,
  restore at init) — user options now survive reboot.
- ui_calendar_refresh() now actually called when a ROWS_BATCH lands
  (bus_client handle_frame).
- sensors_sim: LD6003 EN log only on state change (no 1/s spam).
- audio polarity etc from earlier verified; ssd1306_hw gddram unified.

### State at end of session 3
- All 3 targets build clean (p4, c61, s3 + p4q QEMU variant).
- S3 QEMU full-system boot PASS with correct power-mode automaton.
- Host visual harness passes with verified colors/layout.
- NEXT: parallel re-audit agents on session-2/3 changes (esp. the new
  display color-format path, settings persistence, bus_server RX, ws_client),
  stress tests, then the deferred big features (glTF wallpaper, X25519 setup
  channel, OTA Ed25519 verify).

## Session log 2026-12-12 (session 4 — crash recovery + re-audit + critical fixes)

Sandbox wiped again mid-session-4; full recovery executed (reclone 436f07a,
IDF v6.1.1 + QEMU reinstalled, session-4 fixes re-applied via the persisted
scripts/patch_session4.py — the crash-recovery-safe idempotent patcher).

### Parallel re-audit (3 agents: display/sim, C61 engine, alarm/settings/pps) — found:

CRITICAL (fixed this session, verified by rebuild + QEMU boot):
1) display.c: lv_tick_set_cb returning constant 10 froze lv_tick_elaps at 0
   => NO LVGL timer (incl. refresh) ever fired in ESP32 sim builds — screen
   would never draw on-device. Fixed: tick owned inline in lv_pump_task.
2) sim_hw.c: s_fb never allocated (sim_hw_screen_fb() had zero callers) =>
   every blit silently dropped, PPM snapshot wrote nothing. Fixed: display_init
   allocates it up front.
3) net_rows.c: send_row_to_p4 stack overflow (frame[1102] with pt up to 8192)
   => crash on any large calendar row. Fixed: pt_len/id length guard.
4) ws_client.c: exit-proof flush wrote a ~109-byte sealed frame into a 42-byte
   stack array => crash on first proof; also https:// scheme rejected by
   esp_websocket_client (only ws/wss). Fixed: static buffer + wss:// build.
5) net_client.c: esp_wifi_connect() never called (STA_START ignored) => the
   station NEVER connected to WiFi, ever. Fixed: connect on STA_START.
6) app_main.c: clock_app_init (settings/row-cache NVS restore) ran BEFORE
   nvs_flash_init => user settings reset to defaults on every reboot. Fixed:
   NVS init moved first.

MAJOR (found, partially fixed):
7) alarm_engine.c next_ts: ONCE candidates mixed epoch spaces (UTC vs
   wall-shifted) => wrong "time to next alarm" for once-alarms. Fixed: both
   spaces now wall-value.

KNOWN REMAINING (honest status, top of next session):
- No local UI input surface yet: alarm silence/snooze handlers + GT911 touch
  indev + LD2450-exit -> exit-proof bridge are unwired (an ALARM rings until
  power-cycle; require_exit alarms end via MISSED after escalation cap).
  This is the TOP priority for session 5.
- ws TLS: no CA cert / Authorization on the WS upgrade yet.
- bus_server.c frame-guard hardening applied in the pre-crash session
  (verify in next audit round).
- glTF wallpaper renderer, X25519 setup channel, OTA Ed25519 verify remain
  stubs/deferred (documented in the session-3 entry).

### Verification this session
- All 3 targets build clean with fixes (p4/c61/s3).
- S3 QEMU full-system boot PASS: sim display up, alarm engine, bus client,
  GPS epoch, power automaton transitions all present in serial log.

THE COMMANDMENTS (user's standing orders — see original plan): ACCURACY
ABOVE ALL; TEST ALL WORK PRIOR TO SHIPPING; FULL AUDITS + MULTIPLE PARALLEL
AGENTS; VISUAL AUDITS VIA VLM/PIXEL PEEPING; CONSISTENT PUSHES TO REMOTE;
IF CONTEXT RUNS OUT: STOP AND REPORT; RECOVER VIA WORKLOG + RECLONE.

### Session 4 continuation — two more QEMU-uncovered critical bugs (root-caused + fixed)
8) ui_calendar/ui_settings panels were parented to the clock-face screen,
   which build_face() deletes+recreates on every mode change => dangling
   pointers => layout_update_core use-after-free (seen as the QEMU crash).
   Fixed: each view owns its own hidden screen + ui_calendar_show()/
   ui_settings_show() entry points.
9) **LVGL thread-safety (root cause of both observed crashes)**: ui_tick_task
   called LVGL APIs concurrently with lv_timer_handler in the pump task.
   LVGL9 is NOT thread-safe => use-after-free in layout_update_core.
   Fixed: display_lock()/display_unlock() mutex (display.c); pump task,
   ui_tick_task and the bus-RX calendar refresh all hold it.
   QEMU re-run: 0 crashes over 85 s including the NIGHT transitions that
   reliably crashed before. All 3 targets rebuild clean.

## Session log 2026-12-12 (session 5 — GT911 touch indev)

### Agent: gt911 touch
- COORDINATE TRANSFORM DERIVATION (the load-bearing decision):
  * Panel: Waveshare 4.3-DSI-TOUCH-A, 480x800 PORTRAIT-native; clock mounted
    horizontally => app logical canvas 800x480 LANDSCAPE (sim_hw.h
    SIM_HW_SCREEN_W/H; real-hw P4 path).
  * display_p4.inc declares rotation flags swap_xy=true, mirror_y=true (the
    esp_lcd/MADCTL MV+MY bit pair == 90-deg rotation) with flags.sw_rotate=1.
    CRITICAL FINDING (verified against esp_lvgl_port 2.9.3 source): with
    sw_rotate=1 those flags are NOT consumed — lvgl_port_disp_rotation_update
    returns early for sw_rotate and NOTHING calls lv_display_set_rotation, so
    the LVGL display stayed 480x800 portrait and the "landscape canvas" only
    existed in the sim. The landscape intent was never actually rendered on
    real hw. FIXED this session: display_p4.inc now calls
    lv_display_set_rotation(d, LV_DISPLAY_ROTATION_90) after
    lvgl_port_add_disp_dsi — LVGL swaps hres/vres (800x480 logical) and the
    flush path software-rotates into the native 480x800 DPI scan.
  * With ROTATION_90 the flush mapping (esp_lvgl_port lvgl_port_rotate_area,
    identical to LVGL lv_display_rotate_area ROTATION_90 case) is
        native (X,Y) = (logical_y, 800-1-logical_x)
    Corner checks: logical (0,0)->native(0,799); logical (799,0)->native(0,0).
  * GT911 reports NATIVE-portrait points (raw_x 0..479, raw_y 0..799).
    Inverting the display mapping so a touch hits the logical pixel the user
    SEES at that physical spot:
        from X = y        =>  logical_y = raw_x
        from Y = 799 - x  =>  logical_x = 799 - raw_y
    i.e. logical_x = 799 - raw_y, logical_y = raw_x  (ONE mapping,
    gt911_touch_map(), shared by hw indev + sim indev + host tests).
    Verified by scripts/gt911_transform_check.py: 4-corner pairing PASS,
    full-grid round-trip (display_map then touch_map) PASS.
    Runtime self-check in gt911_init() aborts init if the 4 corners do not
    land in this exact pairing, so a mis-mapping can never ship silently.
- DRIVER (main/gt911_touch.c + main/include/gt911.h):
  * I2C on the existing shared bus (IO16/IO17, 100 kHz, SENSOR_HAL_I2C_FREQ)
    via sensors_i2c_bus(); addr probe 0x5D then 0x14 (both documented).
  * 20 Hz polling task reads status reg 0x814E (bit7=ready, bit0..2=count),
    point data from 0x814F (8 B/point big-endian: track,X_hi,X_lo,Y_hi,Y_lo,
    area_hi,area_lo), acks each frame by writing 0 to 0x814E (datasheet).
    Point 0 only (LVGL pointer indev is single-touch); coordinates clamped.
  * Indev: LV_INDEV_TYPE_POINTER + read cb setting point.x/y + state, bound
    to lv_display_get_default(), created under display_lock().
  * gt911_init() is wired from display_p4_init() (non-fatal on missing chip:
    logs "gt911 touch unavailable" and the clock continues).
- SIM TOUCH SOURCE (strictly behind CONFIG_CLOCK_SENSOR_SIM):
  sim_hw.c: sim_hw_touch_init() starts a task reading /tmp/touch_events
  ("x y state" lines, LOGICAL coords; press auto-released after ~150 ms so a
  harness tap is a full press/release and a swipe is a series of press lines;
  file re-opened every pass so harnesses can rewrite it between passes) and
  feeds gt911_inject_sample(); display.c (sim path) registers the same-style
  pointer indev whose read cb pulls gt911_get_sample() — same pipeline as hw.
  sim_hw_touch_post(x,y,pressed) is the programmatic hook for in-harness tests.
- TOUCH USABLE: ui_view_next() in ui_clock_face.c cycles
  clock face -> ui_calendar_show() (with ui_calendar_refresh()) ->
  ui_settings_show() -> back to the clock face (restored via lv_scr_load of
  its own screen, or rebuilt by build_face() if torn down by a mode change).
  LV_EVENT_GESTURE handler (left/right swipe) attached to all three screens
  via ui_view_attach_gesture(); event cbs run inside the LVGL pump context
  (esp_lvgl_port / sim lv_pump_task), so no extra locking on that path.
- FILES: main/gt911_touch.c, main/include/gt911.h (new); main/private/
  display_p4.inc, main/display.c, main/sim_hw.c, main/include/sim_hw.h,
  main/ui_clock_face.c, main/include/ui_clock_face.h, main/ui_calendar.c,
  main/ui_settings.c, main/CMakeLists.txt (changed);
  scripts/gt911_transform_check.py (host verification).
- BUILDS: all 3 targets clean on ESP-IDF v6.1.1 (p4 app, c61 engine,
  s3 tester) with the official commands from CI (sdkconfig + sdkconfig.sim
  defaults). P4 app 0xeb8a0 bytes (77% free), S3 0xa7850, C61 0x1163e0.
- REMAINING GAPS (honest): (1) no on-device validation yet — QEMU P4
  full-system boot is blocked by the PSRAM probe issue (session-3 log), so
  the rotation fix + transform are verified by code-reading the exact
  component sources (esp_lvgl_port 2.9.3, lvgl 9.6.0, esp_lcd_touch_gt911
  1.2.2) and the host transform test, not by a real panel; the first real
  panel boot should confirm the ROTATION_90 direction (if the image is upside
  down, switch to ROTATION_270 and the transform to logical_x=raw_y,
  logical_y=479-raw_x in ONE place each). (2) Sim touch injection was not
  exercised in a QEMU S3 boot this session (scripted tap file written but
  not booted). (3) alarm silence/snooze touch buttons remain unwired
  (separate task).

## Session 6 (2026-12-12) — 3-agent parallel audit + fix batch

Landscape confirmed 800x480 everywhere (harness, sim, GT911 transform).

### Fixed this session (all verified by code-read before patch; 3 targets rebuild; QEMU S3 0 crashes):
1. ui_clock_face tick ordering: mode-rebuild now BEFORE banner-visibility —
   fresh banner no longer left HIDDEN after mode change (harness-verified:
   alarm banner renders: 672x140, SILENCE red + SNOOZE purple + labels).
2. alarm_engine MISSED path: ring_untrack added (ring-slot leak → stuck
   banner → after 12 leaks an alarm with NO termination surface).
3. alarm_engine_ring_seen: now under s_lock (was mutated lock-free from
   audio AND bus RX tasks).
4. bus_client send_frame: TX mutex (was shared static buffer across
   alarm/sensor/audio tasks).
5. bus_server RX: resync-to-magic when buffer pinned full by a corrupted
   length byte (server could wedge forever; client already guarded).
6. ssd1306 init: page addressing 0x20,0x02 + 0xDA,0x02 COM pins (128x32
   classic modules need it; init contradicted the page-loop writes).
7. scd30: I2C error now honestly sets connected=false (was true).
8. net_rows: row caps now match actual bus capacity (1018/62 vs 1024/63
   which overflowed BUS_RX_MAX by 4 bytes).
9. gt911: point-count mask 0x07 (bit3 = key event); self-check want-table
   now matches the actual map (was: touch init ALWAYS failed on hw).
10. power_modes NIGHT_SLEEP: LD6003 EN gate no longer self-deadlocks the
    wake decision (radar stays powered while presence is the wake source).
11. host harness: fake_idf QueueHandle_t + sdkconfig.h CONFIG values +
    alarm banner snapshot step + landscape 800x480 all views.
12. CI root cause CONFIRMED: commit 2ac04e8 (matrix sdkconfig.<p4/c61/s3>
    fix) was NEVER PUSHED — origin/main f604074 still passes
    sdkconfig.<idf-target> names that don't exist → all 6 runs die at
    CMake configure. Pushing this session's commits fixes CI.

### Open findings NOT yet fixed (next session, from the 3 audits):
- LD2450 64-byte poll buffer overruns in ~3s at 256000 baud (enlarge+drain
  properly); LD2450/GPS/GT911 never clear *_connected mid-run (no timeouts).
- DAY_IDLE lockout trap if LD2450 dead; SSD1306 statusbar runs in NIGHT_SLEEP
  (spec says off); alarm volume/ramp settings are dead (audio_hw uses
  CONFIG_ constants only); override_schedule setting dead; next_ts wall/epoch
  mix (statusbar shows wrong countdown); audio ramp starts 0% not 5%.
- PPS PI discipline documented but unimplemented (stats zero on hw);
  heartbeat missing on C61 (c61_up always false on hw); engine-echo RING
  lacks require_exit flag; ramp torn 64-bit read; P4 PSRAM-QEMU still
  blocked (documented session-3).
- glTF wallpaper, X25519 setup channel, OTA Ed25519: still deferred.

## Session 7 (2026-12-13) — open-defect fix batch (6 parallel agents, all verified)

Sandbox was wiped (expected): repos re-cloned; CI verified GREEN at
895ecf9 (the session-6 "all runs failing" note was about pre-2ac04e8
commits; 2ac04e8+fixed the matrix and 895ecf9 passes all 3 targets —
confirmed via GitHub API before starting).

Fixed this session (each fix verified against the source first; agents
ran behavioral host A/B harnesses; all 3 targets rebuilt clean rc=0):
1. LD2450 64-byte poll buffer overrun (main/ld2450.c): 512-byte
   accumulation buffer + <=128-byte chunk drains + resync-drop-oldest;
   UART ring 1024 absorbed. Host A/B: old code dropped 5534 ring bytes
   over 20 s and lost sync permanently; new code 0 drops, exact
   newest-frame tracking. Dead-radar watchdog added: no valid frame
   5 s => ld2450_connected=false, present=false (honest reporting).
   NOTE: watchdog only fires when the radar was seen once
   (s_last_frame_us != 0); a never-seen radar stays connected=false
   from boot (snapshot default) — correct.
2. DAY_IDLE lockout trap (main/power_modes.c): dead LD2450 in DAY_IDLE
   now warns once and escapes to ACTIVE after a 120 s lockout timer
   (idle_since_us stamped in apply_mode). LD6003 documented as not a
   wake source (it is powered down in DAY_IDLE).
3. statusbar in NIGHT_SLEEP (main/app_main.c, sensor_hal.h,
   ssd1306_hw.c, sensors_sim.c): statusbar_task now powers the SSD1306
   off (0xAE) on entering NIGHT_SLEEP and back on (0xAF) on exit,
   transition-gated (no 500 ms I2C spam). Sim: empty stubs.
4. alarm volume/ramp settings were dead (audio_alarm.c, audio_hw.c,
   sensors_sim.c, sim_hw.c, sensor_hal.h): sensor_hal_alarm_ramp_start
   now takes (target_pct, ramp_seconds); RING loads
   clock_settings_t and passes the USER settings (NVS) instead of
   CONFIG_ compile-time constants (Kconfig remains the default).
   Ramp starts at 5% per spec ("Alarm starts at ... 5% volume"),
   identical curve in hw + sim envelope (target<5 or ramp==0 =>
   immediate target).
5. next_ts wall/epoch mix (alarm_engine.c, status_display.c):
   candidates now converted to true UTC (wall value minus tz offset)
   before the `> now` guard; statusbar countdown = next - UTC now.
   FALSE-POSITIVE partial: the old countdown canceled tz on both
   sides numerically; the REAL bug was the wall-vs-UTC guard letting a
   passed alarm (up to |tz| h ago) break out as "next". Fixed + host
   numeric replica 8/8 pass (was off by exactly tz for stale alarms).
6. PPS PI discipline IMPLEMENTED (main/pps_time.c/h): second_pump_task
   chains the virtual second boundary and PI-slews it toward the PPS
   edge (Kp=0.1, Ki=0.02, drift clamp ±200 us/s, slew cap ±5 ms/s,
   never steps — NMEA owns absolute steps). ISR now stamps
   s_last_edge_us (esp_timer) + increments s_pps_count (was dead on
   hw). Holdover: no edge 10 s => drift decays ×0.99/s. Sim edge path
   feeds the same estimator. pps_drift_usps() accessor added. Host
   convergence sim: ±10/±50/+100 us/s quartz walks in and locks.
7. C61 heartbeat (bus_proto.h, bus_server.c, bus_client.c):
   BUS_T_HEARTBEAT 0x09 (u8 flags: bit0 provisioned, bit1 radios
   suspended) sent every 2 s by a new heartbeat task in
   bus_server_start — c61_up stays true on real hw (was: engine idle
   => >5 s RX gap => C61:DOWN). Sim loopback TIME task now 2 s too.
   TX mutex added to bus_server send_frame (was: concurrent callers
   net/ws/ESP-event tasks shared one static buffer). ALSO FIXED (found
   during review): bus_client send_frame NEVER RELEASED its TX mutex
   (xSemaphoreGive missing => second TX deadlocked) — fixed.

Not yet done this session (honest, next session): GPS/GT911 connected
timeouts (LD2450 done, GPS 60 s + GT911 i2c-err backoff still to do);
per-alarm override_schedule field (setting exists but is structural
only — alarm mode always wins while ringing); engine-echo RING
require_exit flag over the bus; MSP3520/ILI9488 SPI @40 MHz S3 display
path + glTF wallpaper renderer (agents being dispatched now); QEMU
re-run + screenshots for this batch.

## Session 8 (2026-12-14) — S3 SPI display + glTF wallpaper + last open defects

Sandbox wiped again overnight (expected): repos re-cloned at 270bd9d, CI
verified GREEN via API (270bd9d/895ecf9/2ac04e8 all success — the "all
actions failing" note was stale). IDF v6.1.1 + toolchains + QEMU
(esp-develop-9.2.2) re-installed. The uncommitted session-7-end work
(S3 display + glTF) was lost with the wipe and was REDONE by a fresh
4-agent wave, plus the remaining tracked defects. All findings verified
against source first; agent host-harness A/B where applicable.

1. S3 MSP3520/ILI9488 SPI @40 MHz (main/private/display_s3.inc, new):
   generic esp_lcd_panel_io command API (espressif/esp_lcd_ili9488 does
   NOT exist — registry 404, verified); SPI2_HOST, 40 MHz from Kconfig
   CLOCK_S3_LCD_SPI_HZ (user-pinned); SLPOUT/COLMOD 0x55 RGB565/MADCTL
   0x48/INVON/DISPON + CASET/RASET/RAMWR windowing; native 320x480
   panel + LVGL ROTATION_90 (480x320 logical landscape, matches P4
   decision); manual pump (NOT esp_lvgl_port) with software rotate in
   flush (LVGL partial mode does not rotate buffers — verified against
   LVGL 9.2 source); on_color_trans_done -> flush_ready; LEDC
   backlight. display.c gating: P4&&!SIM -> p4.inc; S3&&!SIM -> s3.inc;
   else sim. Pins Kconfig: MOSI 11/SCLK 12/CS 10/DC 13/RST 14/BL 15.
   sdkconfig.s3hw = sdkconfig.s3 with SENSOR_SIM=n, SCREEN_SMALL=n.
   CI matrix gained cfg s3hw (esp32s3, defaults sdkconfig.s3hw only).
   ld6003.c UART_NUM_3 target-gated (S3 has no UART3; S3 hw UART
   allocation provisional: LD6003=UART1, GPS=UART2, bus unchanged).
2. glTF wallpaper renderer (STARTED per user):
   main/third_party/cgltf/cgltf.h v1.15 (MIT, verbatim) +
   scripts/make_room_gltf.py (pure-python GLB 2.0 generator,
   228/228 self-checks) -> main/assets/room.glb (8.3 KB: floor, 2
   walls, rug, table, chair, lamp + emissive shade; 72 v / 108 tri).
   main/gltf_wallpaper.c: cgltf parse -> PSRAM arrays, per-face
   normals + flat lambert resolved at parse time, integer fixed-point
   rasterizer (edge stepping; painter's sort; backface cull; 512-tri
   cap), 200x120 RGB565 lv_image scaled to fill (scale_x/y from
   display res), 2 fps task, renders ONLY in ACTIVE
   (gltf_wallpaper_attach(NULL) otherwise — pure black per spec).
   Host-compiled + RUN: frame output matches an independent python
   port of the same math exactly (0/180 deg, 64.9% coverage, 157
   emissive pixels). One real bug found+fixed on host: edge-step
   delta was not <<16 (frame all black).
3. GPS + GT911 connected-timeouts (LD2450 done in session 7):
   gps_nmea.c 60 s no-NMEA watchdog -> gps_connected=false (sats/unc
   pass through stale; epoch untouched — PPS still valid); gt911 10
   consecutive i2c errors -> release sample (LVGL sees RELEASED);
   >=200 errors -> rate-limited re-probe 0x5D/0x14 every 10 s (never
   re-creates indev). Also fixed dead-code branch: failed reads used
   to release the sample every tick (the "keep last state" debounce
   never existed). P4 build verified rc=0 by the agent.
4. alarm_override_schedule LIVE + require_exit over the bus:
   audio_alarm RING enters ALARM mode only if settings.alarm_override
   || !in_night_window (new public power_modes_in_night_window(),
   ONE definition); night ring without override still rings
   (audio/LED/banner are not power-gated) but the automaton keeps its
   NIGHT state; release helper only releases if we set it AND mode
   is still ALARM. bus_proto v5.1: bus_event_t.flags bit0
   BUS_EVENT_F_REQUIRE_EXIT (trailing field = old frames still
   parse); WS payload carries only alm id so the P4 falls back to its
   row-cache lookup by id (same authority the engine uses for
   escalation); v5.1 flag takes precedence when the server grows it.
   Known wart (deferred): relayed events have empty date/occ
   (escalation dedup keys on it) — §10 payload revisit.

Builds: p4/c61/s3 (sim) rc=0 on the full tree. s3hw: cmake generate
error in the bootloader subbuild (Labels.txt) — root-causing now; the
display code itself compiled in the s3hw pass until that point (will
confirm; if it is an sdkconfig-defaults artifact the fix is one line).
QEMU re-run + screenshots pending; will attach before push if budget
allows — otherwise next session.

Commandments reminder (user standing orders): ACCURACY ABOVE ALL;
TEST ALL WORK; FULL AUDITS + PARALLEL AGENTS; VISUAL AUDITS; CONSISTENT
PUSHES; RECOVER VIA WORKLOG + RECLONE.

### Session 8 addendum
- s3hw build root cause: DISK FULL (ENOSPC -> cmake Labels.txt write
  failure, masquerading as a generate race). Freed ~5 GB (old build
  dirs), all 4 targets now rc=0 (p4/c61/s3 sim + s3hw real-hw SPI).
  build-s3 sim image saved to ~/s3sim/ for QEMU (rebuildable).
- Visual audit: host UI harness rebuilt with CONFIG_CLOCK_GLT_WALLPAPER=0
  (fake-IDF harness has no cgltf — wallpaper is verified on host
  separately by the renderer e2e test) + ENGINE_BUILD=0 added to
  scripts/host_harness/fake_idf/sdkconfig.h. Fresh snaps of all 5
  views + statusbar written; PNGs in download/.
- QEMU S3 full-system boot: first attempt produced an empty serial log
  (drive/mtd mapping for the esp32s3 machine image needs the proper
  flash args) — DEFERRED to next session, not silently dropped.
- glTF host e2e (renderer vs python reference): PASS (matches exactly).

## Session 9 (2026-12-14) — X25519 setup channel audited + hardened, all green

Sandbox: home wiped (toolchain + QEMU + component cache), project dir
kept; untracked-but-essential main/include/setup_channel.h survived.
An earlier in-turn session had implemented the X25519 setup channel
(v5.2, 447 LOC) but died before verification. CI verified GREEN via
API (572d5a7/5f10f74/270bd9d all success — "actions failing" stale).

THE UNCOMMITTED WORK (now verified): protocol v5.2 X25519 bootstrap —
SETUP_ANNOUNCE (engine, unpaired: static X25519 pub + n1 + base32
password) / SETUP_REQUEST (app, ephemeral X25519 + n2 + HMAC key
confirmation); K_aes/K_auth = HKDF-SHA256(X25519 shared, n1||n2)
native PSA (mbedTLS 4.1.1, zero custom math); keys derived on-device,
never transmitted; wrong-MAC requests dropped unacknowledged; QR =
"shclock1|<pass32>|<pub64hex>" (106 B); P4/S3 tester degrades
gracefully (no announce -> log + existing key source); HEARTBEAT bit0
re-arms pairing. Plus: app_main display_lock wrap for face init,
gt911 re-probe/rebind, ld6003 S3 UART fix (stubs — UART1 conflict),
gltf near-plane Sutherland-Hodgman clip + GLB bounds check, settings
pairing panel + QR (LV_USE_QRCODE on all app configs).

3 PARALLEL AUDIT AGENTS (harsh, evidence-based) + my own verification
of the crypto core found 10 real defects, ALL FIXED + rebuilt:
1. CRITICAL display.c: shared s_port_lock_held flag — one task's
   1000 ms timeout cleared another's held state -> unlock skipped ->
   recursive port mutex stranded -> esp_lvgl_port pump froze FOREVER.
   Fix: lvgl_port_lock(0) unbounded + always-unlock (per-caller
   balanced give; flag deleted).
2. HIGH app_main: ui_settings_init/ui_calendar_init built LVGL
   screens unlocked while pump live — now under display_lock too.
3. MEDIUM gt911_rebind assumed s_dev != NULL (failed add_device ->
   recovery wedged till reboot). Guarded.
4. s3hw: setup watcher ran after the no-bus early return (panel
   silent forever). Moved to top of bus_client_start.
5. bus_client lazy s_tx_lock race (two first-TX tasks -> two mutexes
   -> interleaved static encode buffer). Created in bus_client_start.
6. S3 GPIO10 collision: WS2812 DIN vs ILI9488 CS. WS2812 -> GPIO 48
   on S3 (provisional tester wiring).
7. setup_channel: malformed short-pass announce guard + explicit
   s_qr NUL + ui_settings.h include (was local extern).
8. net_client: stale SoftAP comment + nvs_close on unopened handle
   (pre-existing) + idempotency guards net/ws start (hardening).
9. ui_settings: QR hidden on paired state.
10. bus_client.h used bus_setup_request_t without including
    bus_proto.h — broke app_main/alarm_engine on p4/s3/s3hw (c61
    passed by include-order luck). Fixed.

BUILDS: p4/c61/s3/s3hw ALL rc=0 (sdkconfig.sim layers for the first
three). Host UI harness rebuilt fresh (LVGL component re-fetched) —
all 6 screenshots regenerated + non-blank verified (PIL).
AUDIT EVIDENCE: psa_key_algorithm_permits raw-key-agreement rule
quoted from local mbedTLS 4.1.1 source (PSA_ALG_ECDH policy DOES
permit KEY_AGREEMENT(ECDH,HKDF)) — no code change needed.

OPEN (top of queue): (1) WiFi credentials have no provisioning
transport — pairing delivers sync keys but NOT wifi_ssid/pass; the
replaced SoftAP stage must be re-designed (§10 payload growth or a
BLE/SoftAP path) — fresh engine pairs but stays offline (honest log).
(2) QEMU S3 full-system boot still needs the proper flash args
(esp32s3 if=mtd mapping) — deferred, not dropped. (3) glTF renderer
rejects non-indexed primitives (our asset is indexed; documented).
(4) relayed events date/occ empty (§10 payload revisit).
(5) OTA Ed25519 still deferred.

Commandments: ACCURACY ABOVE ALL; TEST ALL WORK; FULL AUDITS +
PARALLEL AGENTS; VISUAL AUDITS; CONSISTENT PUSHES; RECOVER VIA
WORKLOG + RECLONE.

## Session 10 (2026-12-15) — full recovery + OTA module + 8 UI defects fixed + VLM-audited

Sandbox recycled AGAIN mid-work: repos/clock restored to a stale
mid-session-8 snapshot (HEAD 572d5a7) while origin had 2c91298 — the
entire last session's 4-agent work (OTA module + WiFi TLVs + date
back-fill) was uncommitted and LOST. Partial rescue: the OTA agent had
saved download/ota_session/ota_changes.diff (all TRACKED-file changes
of all 3 code agents) — re-applied cleanly (excluded 2 binary hunks).
Untracked files (ota_update.c/h, third_party/ed25519) recreated.

1. RE-APPLIED v5.3+v5.4+date/occ diff (20 files, markers verified:
   BUS_T_OTA_KEY x2, tlv_encode, date_packed x4).
2. OTA Ed25519 module RECREATED by agent (contract taken from the
   applied wiring): orlp/ed25519 verify-only subset vendored verbatim
   (zlib; 5 .c + headers; CMakeLists manifest matches), ota_update.c
   ~590 LOC (Kconfig NVS seed "otakey"/"pub", sticky HMAC install/
   rotate rule under K_ota_bus, downgrade guard, begin->perform->mmap
   verify->finish, abort on any failure, own task so bus rx never
   blocks), enrollment wired BOTH sides (setup_channel_on_announce ->
   ota_update_enroll_bus_mac; engine stores NVS clock/ota_bus;
   INFO_OTA "clock-v5/ota/bus"). Host selftest PASS x2 (RFC 8032
   §7.1 vectors 1-3 + tampered + python-cryptography 256KiB image).
   Fixed ota_engine.c:107 sscanf scanset escape lost in the diff
   (engine-only syntax error, p4 build never saw it).
3. Audit agent (read-only, harsh) verified the re-assembled tree:
   TLV math, frame ids, crypto nonces/AAD, NVS keys, cross-file
   symbols, partitions arithmetic, CMake branch split — all OK;
   round-trip host test PASS. Found: D1 K_ota_bus never derived (fixed
   by the OTA agent per contract), D2 net_client.c sizeof-1 NVS
   capacity (32-char SSID / 64-char pass silently offline), D4
   ws_frame_build ignored cap -> 67-byte stack overflow in the C61
   exit-proof flush (out[42] receives 109). D2+D4 FIXED (scripts/
   fix_d2d4.py) + stale net_client comment refreshed. D3 resolved by
   design (idempotent lazy init on every ota_update entry point).
4. All 8 VLM-audit UI defects FIXED by agent + PIL-verified:
   settings flex layout (8 rows now visible), calendar 720x420 +
   legible title + 3 seeded events, chip/banner borders 0 (2160 ->
   0 gray px), stale 00:00:00 on rebuild (time_label_set_now helper),
   ui_theme_apply on calendar+settings screens, alarm banner seam
   (5682 white px -> 0), statusbar red bg -> gray, harness gaps G1-G3
   closed (calendar rows seeded, unpaired pairing panel renders,
   ALARM:07:00). LVGL 9.6.0 re-vendored to managed_components
   (sandbox had wiped it). QR in harness: NOT possible (lv_qrcode
   depends on libs/qrcodegen which the harness excludes — documented
   graceful no-QR path verified).
5. VLM RE-AUDIT (independent agent, z-ai vision + PIL adjudication):
   ALL 6 screenshots PASS, all 8 defects pixel-verified GONE, no new
   defects; 12 VLM false positives discarded with evidence.
6. BUILDS: p4/c61/s3/s3hw ALL rc=0 on the final tree (incl. D2/D4
   fixes). Host selftests: bus round-trip PASS, ota ed25519 PASS.

Commandments: ACCURACY ABOVE ALL; TEST ALL WORK; FULL AUDITS +
PARALLEL AGENTS; VISUAL AUDITS; CONSISTENT PUSHES; RECOVER VIA
WORKLOG + RECLONE.

### Session 10 addendum — QEMU S3 boot (item 2 of open queue)
Root-caused ALL prior empty-serial failures: (a) -nographic overrides
-serial file:; (b) sandbox lacks libslirp (deb extracted to ~/qemu/libs);
(c) merge-bin output must be padded to exactly 16MB (QEMU rejects
1.2MB drive); (d) session-8 image lacked the bootloader at 0x0. With all
fixed, the S3 2nd-stage bootloader EXECUTES in QEMU (ESP-IDF v6.1.1,
compile time matches today's build) but then loops on "Failed to
verify partition table" — while the image layout is byte-verified
correct (AA 50 @0x8000, E9 @0x10000, 16MB pad). Suspect a
QEMU-9.2.2/esp32s3 flash-config or MMU quirk; next session: bisect with
a stock hello_world image on the same QEMU. Repro + artifacts:
download/qemu_s3/ (README, flash.bin, serial log).

## Session 11 (2026-12-15) — QEMU S3 BOOTS, s3hw cal knobs, QR in harness + clipped-on-device fix, OTA v5.5 security hardening

1. QEMU S3 FULL-SYSTEM BOOT: ROOT CAUSE of the "Failed to verify
   partition table" loop was OUR merge command, not QEMU: the project
   uses CONFIG_PARTITION_TABLE_OFFSET=0x10000 (partitions.csv: nvs
   @0x11000, otadata @0x1a000, factory @0x20000) but the merge used
   IDF defaults (PT @0x8000, app @0x10000) — the bootloader found the
   APP header where it expected the PT ("magic 0x6e9" = LE of E9 06).
   Stock hello_world control on the same QEMU booted fine, proving the
   emulator. Correct merge (offsets from build-s3/flasher_args.json +
   ota_data_initial + truncate to 16MB) => BOOT PROOF: "Loaded app from
   partition at offset 0x20000", "main_task: Calling app_main()",
   "display: sim display up", "alarm engine started". Remaining (not a
   blocker): boot stalls in bus_client_start() UART2 init under QEMU
   (esp32s3 UART2 register model incomplete for the v6.1 driver) +
   gltf "no mem" (no PSRAM in QEMU, degrades gracefully). Artifacts:
   download/qemu_s3/ (flash.bin, qemu_serial.log, run_qemu.sh, README).
2. s3hw bring-up calibration knobs (private/display_s3.inc + Kconfig):
   CLOCK_ILI_MADCTL (hex, def 0x48), _BGR (y), _INVON (y), _XOFF/_YOFF
   (0), _SWAP_XY (n), _BOOT_TESTPATTERN (n, corner-marker pattern).
   Defaults reproduce prior behavior; effective values logged at init.
3. QR IN HOST HARNESS: qrcodegen un-excluded from the harness build;
   LV_USE_QRCODE=1; fake announce seeds the REAL 106-char payload; cv2
   decodes the rendered QR back to the exact string. DEFECT FOUND+FIXED:
   the 446px 32-char pass label pushed the QR past the 460px panel edge
   (LVGL-clipped = QR invisible ON DEVICE). Fix: pass label WRAP @300px
   — QR now at x337 inside the panel. snap_settings_qr.png captured.
4. OTA harsh audit: D2 key-rollback replay, D3 non-hex otapub installs
   all-zero key, D4 OTA_AVAIL unauthenticated, D5 announce stranding.
   ALL FIXED (bus v5.5): epoch u32 appended to bus_ota_key_t (96->100B,
   monotonic NVS counter MAC-bound into both domains, P4 refuses epoch
   <= installed); strict isxdigit gate; bus_ota_avail_t = ver+hmac[32];
   announce-nonce latch. Host test ota_epoch_host_test.c 22/22 PASS.
   D1 DOCUMENTED as known gap: app-side OTA download has no network
   (C61 owns radio; §18.4 BUS_T_OTA_BLOCK bus-streaming not built) —
   on real P4/S3hw HW offers fail closed at manifest fetch until then.
5. Vendored ed25519 re-verified BYTE-IDENTICAL to orlp/ed25519 master.
   LVGL 9.6.0 tarball in managed_components breaks IDF's integrity
   check (.component_hash) — harness uses the component-manager cache;
   IDF builds must delete managed_components/lvgl__lvgl + dependencies.lock.
6. BUILDS: all 4 targets rc=0 on the final tree; harness PNG set
   refreshed in download/.

Commandments: ACCURACY ABOVE ALL; TEST ALL WORK; FULL AUDITS +
PARALLEL AGENTS; VISUAL AUDITS; CONSISTENT PUSHES; RECOVER VIA
WORKLOG + RECLONE.

## Session 13 (2026-12-16) — QEMU S3 FULL BOOT (gt911 spinlock root cause), OTA D1-a/b/c + display D1/D2/D3 fixes, PSRAM octal

1. ROOT CAUSE of the QEMU S3 sim deadlock (stalking since S12): NOT
   UART2, NOT heap. GDB on the frozen image (QEMU -s + xtensa gdb)
   backtrace: lv_pump_task -> lv_indev_read_timer_cb ->
   sim_touch_indev_read -> gt911_get_sample -> portENTER_CRITICAL
   spins forever. main/gt911_touch.c's sim/non-P4 branch declared
   `static portMUX_TYPE s_lock;` WITHOUT portMUX_INITIALIZER_UNLOCKED
   (the P4 branch had it) — on IDF v6.1.1 a zeroed spinlock is neither
   free (0xB33FFFFF) nor a valid owner, so the first touch read wedged
   the LVGL pump (holding the display mutex) and starved app_main.
   Present since session 6. ONE-LINE FIX => FULL BOOT in QEMU:
   "bus client up (uart4 @ 2000000 baud, pins 21/20)",
   "clock: SH-clock up (sim=1)", "Returned from app_main()", 0
   partition-table failures, no watchdog. Controls: wallpaper-off
   build still froze (heap theory refuted); minimal UART2 app booted
   (UART exonerated). Agent B's UART1 experiment reverted to UART2.
   GDB evidence + heap math: download/qemu_s3/heap_test/; boot proof
   artifacts refreshed in download/qemu_s3/.
2. D1 bus-streaming OTA harsh audit found 3 defects, ALL FIXED:
   (a) CRITICAL: esp_ota_set_boot_partition was NEVER called —
   esp_ota_end only validates/frees in IDF v6.1.1, so committed
   updates never activated AND the NVS ver write then blocked the
   same ver forever. Fix: set_boot after successful end; NVS ver only
   after set_boot OK (same ver re-offerable on failure).
   (b) .bss overflow before MAC check: BEGIN/COMMIT/ABORT were
   lower-bound-only; a forged 1094B CRC-valid BEGIN memcpy'd 64 bytes
   past the 1030B mailbox. Fix: bus_ota_frame_len_ok shared inline
   (exact sizes: 104/36/1; BLOCK 7..1030 + len==body-6), gate runs
   before any copy; host test compiles the SAME inline (no drift).
   (c) BEGIN-erase (typ 2.4s, worst 32s) vs 15s ack budget: engine
   now uses per-step budgets (BEGIN 60s x2; BLOCK/COMMIT 5s x3) and
   the P4 mailbox latches ABORT with priority over a stale pending
   frame (race-free latch + drain-first).
   Host selftest: 73/73 PASS (+18 gate checks). p4/c61 rc=0.
3. s3hw display fixes (audit D1/D2/D3): boot-test-pattern DMA race
   fixed (zero-length tx_param NOP barrier drains in-flight DMA each
   strip; same drain on s3_flush error path before flush_ready);
   XOFF/YOFF now clip correctly (window clamp moved to caller, payload
   from clipped cw*ch, leading pixels/rows skipped, row compaction) —
   pixel-exact vs reference model incl. 3000/3000 fuzz cases (old
   code: up to 6400/6400 wrong pixels per strip); N16R8 octal PSRAM
   enabled on s3hw (SPIRAM_MODE_OCT, 80M, malloc<16KB stays internal,
   display buffers stay internal DMA RAM) — gltf bake (~37KB arrays +
   48KB fb) now lands in PSRAM; stale "no PSRAM" Kconfig text fixed.
4. BUILDS: all 4 targets rc=0 (p4, c61, s3, s3hw). Host harness
   re-run: 7 snaps non-blank, no regressions.
5. Open nits (non-blocking): engine ota_stream task stack 8KB is
   IDF-example-sized (measure high-water on hw); key rotation
   mid-stream wastes the stream (fails closed); manifest url fetched
   verbatim (SSRF note, integrity held by Ed25519); OTA_AUTO_CHECK
   still default-n; CLOCK_OTA docs updated in bus_proto.h §18.4.

Commandments: ACCURACY ABOVE ALL; TEST ALL WORK; FULL AUDITS +
PARALLEL AGENTS; VISUAL AUDITS; CONSISTENT PUSHES; RECOVER VIA
WORKLOG + RECLONE.

## Session 15 (2026-12-16) — SU0303.glb test asset rendered; QEMU P4 FULL BOOT; S14 work re-applied after recycle

1. RECOVERY: sandbox recycled with a twist — working tree restored to the
   S13-start snapshot (HEAD 5aa0b4a + uncommitted S12 work) while S14
   artifact dirs survived. a8adf79 was remote-only (CI green) → fetch +
   reset --hard a8adf79 (all S13 fixes verified in-tree), then re-applied
   the lost S14 code work per the S14 agent reports (spec'd precisely):
2. OTA nits re-applied: s_pub[32] session verify-key snapshot (BEGIN
   snapshots, COMMIT verifies snapshot — rotation kills only the NEXT
   stream); §18.4 forward-compat doc (exact-size admission is a
   deliberate T2 deviation); engine heap/stack high-water rate-limited
   log at every stream exit; AUTO_CHECK help honesty (no manual trigger
   exists — stock build updates only via option+cable). Host selftest
   76/76 PASS (3 new rotation assertions).
3. Sensor honesty: edge-triggered disconnect ESP_LOGW for LD2450
   (5 s silent) and LD6003 (3 s silent), same idiom as the GPS driver;
   s3_flush DMA-drain barrier return now checked+logged; ci.yml artifact
   glob fixed — partition_table/partition-table.bin was omitted from
   every fw-* artifact (bash glob simulation proof).
4. glTF: wp_render harness rebuilt from scratch (fake-IDF, ld -r -b
   binary asset link, task-loop mirror); room.glb regression byte-exact
   vs prior run (134/134 checks). NEW TEST ASSET upload/SU0303.glb
   (902 KB): analyzed — 47 meshes NESTED (bake only walked roots),
   1356 tris > 512 cap, NO COLOR_0, 4 texture-only materials, bounds
   190 m off-frame. Adaptations (room.glb behavior unchanged, regression
   green): DFS node flattening; material-baseColor fallback chain;
   deterministic largest-area tri selection to cap (72.5% world-area
   coverage); bake-time scene fit. Renders: 42 frames, 3-5 grays
   (textureless flat-lambert = documented limitation, textures NOT
   implemented by design), night 100% black, 133/133 checks. Wired as
   main/assets/su0303.glb + Kconfig CLOCK_GLT_ASSET (room default /
   su0303) + conditional EMBED. Deliverables:
   download/gltf_wallpaper/ + download/gltf_wallpaper_su0303/.
5. QEMU P4 FULL BOOT (deferred since session 3): P4 is RISC-V — matching
   qemu-riscv32 build reinstalled (sha256 vs release checksum). Three
   sequential blockers beyond the S14 recipe: (1) OCTAL IS IMPOSSIBLE
   on P4 (IDF 6.1 SPIRAM_MODE has HEX only — the S14 recipe could never
   work); (2) IGNORE_NOTFOUND alone hangs: SPIRAM_XIP_FROM_PSRAM links
   flash code into the dead 0x48 PSRAM window (GDB: mepc =
   console_start_select fetch-fault) → XIP/FETCH/RODATA/FLASH_LOAD all
   OFF; (3) QEMU flash is ISSI → enable ISSI chip driver. Result:
   "clock: SH-clock up (sim=1)" @ I(405), full power-mode cycle to
   NIGHT_STANDBY, "baked 108 tris" (P4 internal SRAM fits the bake —
   no PSRAM needed, unlike S3). Artifacts: download/qemu_p4/.
6. BUILDS: 5/5 green — p4, c61, s3, s3hw rc=0 + the su0303-asset p4
   build rc=0 (clock.bin 2,103,744 B, fits 4 MB factory). One build
   hiccup was self-inflicted (cleanup rm raced the 5th build; clean
   rerun green). Host selftest 76/76; wp harness 134/134 + 133/133.

Commandments: ACCURACY ABOVE ALL; TEST ALL WORK; FULL AUDITS +
PARALLEL AGENTS; VISUAL AUDITS; CONSISTENT PUSHES; RECOVER VIA
WORKLOG + RECLONE.

## Session 16 (2026-12-16) — SU0303 IS THE DEFAULT WALLPAPER + TEXTURE SUPPORT + first VLM visual audit

1. USER'S TEST ASSET IS NOW THE WALLPAPER: Kconfig default flipped to
   CLOCK_GLT_ASSET_SU0303 + the sdkconfig.s3/s3hw pins updated (explicit
   pins would have silently kept room on s3). All 3 app targets rebuilt:
   p4 2,103,744 B (50% headroom), s3hw 1,786,944 B, s3 1,815,664 B —
   all embed su0303.glb.S, all fit the 4 MB factory. BRINGUP.md expected
   serial block updated with the real bake/texture log lines.
2. TEXTURE SUPPORT (the S15 gap — su0303 rendered 3-5 flat grays):
   stb_image.h v2.34 VERBATIM (upstream commit 2186693, sha256 verified,
   public domain/MIT, third_party/stb/), STB_IMAGE_IMPLEMENTATION in the
   new gltf_tex.c compiled for BOTH target and host harness. Bake decodes
   the 4 embedded PNGs (256x256 x3, 128x256) into a 458,752 B RGB565
   PSRAM-first cache (~587 KB total of 8 MB PSRAM); rasterizer samples
   TEXCOORD_0 nearest-neighbor with REPEAT/CLAMP/MIRROR wrap, exact
   int64 barycentric UVs, lambert x baseColorFactor shade. Result: 18-31
   distinct colors/frame (was 3-5), 0 leaked fallback pixels in 40 frames,
   room.glb byte-identical regression PASS, textured CPU ~2-5 ms/frame
   (2 fps budget = 500 ms). Frames: download/gltf_wallpaper_su0303/.
3. FIRST VLM VISUAL AUDIT (download/visual_audit_s16/): 20 VLM calls on
   4x upscales, every claim pixel-cross-checked (7 VLM claims refuted by
   pixels). room.glb wallpaper PASS (0 enclosed holes — "missing walls"
   was the VLM hallucinating; 2-wall corner set by design); UI snaps
   current-code-correct (calendar/statusbar PNGs were stale artifacts —
   all 6 regenerated from current PPMs this session); QR machine-decodes
   to the exact 106-char payload; 4 composites (ACTIVE/ALARM/DAY_IDLE
   wake/NIGHT_STANDBY) at real ui_clock_face.c positions. Note: the
   textured su0303 room renders VERY DARK (PSX asset, max channel 57/255,
   tex2 87.7% transparent-black) — cosmetic follow-up: brightness/boost
   option if the real screen looks too dim.
4. S15 AUDIT (fresh eyes on ccf5f0e): s_pub snapshot, sensor edge logs,
   s3 barrier, ci.yml glob, Kconfig 4-combination linkage, 72.5%
   coverage arithmetic — ALL VERIFIED-OK. One CONFIRMED defect FIXED this
   session: wp_collect_nodes had NO cycle guard (malformed GLB = infinite
   recursion = boot crash loop; cgltf rejects multi-parent but not
   A->B->A) — added wp_seen() visited guard + per-bake reset; both
   regressions still green (room 135/135, su0303 134/134). Hygiene:
   committed .pyc removed, __pycache__ ignored.
5. OPEN ITEMS (next session): su0303 has never executed ON-TARGET (the
   QEMU P4 boot used the room asset — one QEMU run with the su0303
   selection closes audit finding 4); bake-mirror in verify_render.py
   ignores node transforms (both shipped assets are identity — latent);
   stale duplicated comment in CMakeLists (cosmetic); alarm ramp-seconds
   has no UI slider (S14 finding); su0303 brightness cosmetic follow-up.
Commandments: ACCURACY ABOVE ALL; TEST ALL WORK; FULL AUDITS + PARALLEL
AGENTS; VISUAL AUDITS; CONSISTENT PUSHES; RECOVER VIA WORKLOG + RECLONE.

## Session 17 (2026-12-17) — settings audit: ALL plan options now settable (recovered from a lost mid-flight session)

1. AUDIT OF THE LOST SESSION'S UNCOMMITTED WORK (all verified from
   scratch): new settings sections (SCHEDULE night/day sliders + value
   labels, ALARM ramp-duration slider = S16 open item closed, PER-ALARM
   OVERRIDES picker/Customize/5 controls), device-side alarm_opts NVS
   record (ns "alarmopt" key o%08x, same hashed scheme as last_fired),
   executor consumption in audio_alarm.c RING (globals + armed record:
   vol/ramp/override/light/sound), bus ROWS_BATCH hook
   ui_settings_alarms_refresh, harness page-walk/almpick/almcustom/nav
   proofs. Defects found: none remaining (nav gesture attached at
   ui_settings.c end; NVS capacity ~3.4 KB of 36 KB partition; no
   CONFIG_* constants left in any executor path; host fake in sync).
2. MISSING PLAN OPTIONS IMPLEMENTED (user's "add sections which you
   haven't added"): DISPLAY section — Wallpaper on/off (wallpaper_on;
   ui_clock_face build_face gates the whole glTF pipeline incl. init/
   bake/2fps task; <=1 s live apply via tick, deferred to next show
   while another view is up) and Brightness 10..100% (display_brightness;
   slider -> display_set_backlight LEDC duty; display.c power paths
   re-apply the saved percent instead of hardcoded 100; boot applies it
   after settings restore in app_main).
3. HOST VERIFICATION: harness rebuilt + run; all proofs green
   (picker/record round-trips, QR unclipped, nav cycle, wallpaper
   ON->OFF, brightness setting=40 executor=40). 13 PNGs in
   download/settings_s17/. 6-call VLM audit: all text read back
   exactly; its defect claims pixel-cross-checked (thumb-clip and
   switch-state claims REFUTED; "lavender headers" is the by-design M3
   primary #ACB3F2).
4. NOTE: clock_settings_t grew (wallpaper_on, display_brightness) — the
   NVS blob len check means a first boot after upgrade restores
   defaults (documented). Target builds p4/s3hw: see session report.

## Session 17 (2026-12-17) — rigorous GLB stress suite (43/43), missing settings sections (wallpaper/brightness), SNAPSHOT deliverable, QEMU P4 su0303 on-target proof

1. RECOVERY: recycle destroyed the unpushed S17 commits + artifacts; the
   in-flight SOURCE survived uncommitted (this wave audited every line of
   it — verdict: complete and correct, zero dangling edits).
2. GLB STRESS SUITE (user demand: rigorous stress test): 43-case hostile
   corpus (cyclic nodes, NaN/Inf positions, 1e30 UVs, zero-dim textures,
   truncated bufferViews, huge node counts, degenerate cameras) run
   through the REAL renderer under ASan+UBSan with canary framebuffer:
   43/43 PASS, no crash/hang/OOB, deterministic x2, every refusal has an
   ESP_LOGE proof. Stress 8/8: 1000x attach/detach + mode flapping, 5x40
   timeline byte-identical with flat PSRAM, 21,600-frame long run.
   Six hardening fixes verified in context (incl. wp_seen cap overflow
   TRUE, bufferView gate BEFORE cgltf_validate, negative-shift UB).
   Regressions: room 135/135, su0303 134/134. Artifacts:
   download/gltf_wallpaper_stress_*.{json,log,md}.
3. MISSING SETTINGS SECTIONS added: wallpaper on/off + brightness
   (display section, LEDC); spec inventory now COMPLETE (night/day
   thresholds, lux, absence timeout, override-schedule, per-alarm
   light/sound, volume, ramp) — all consumed by real executor code
   (audio_alarm.c clock_settings_load + alarm_opts_load; ramp now 5%->
   target per spec). 13 honest screenshots: download/settings_s17/.
   P4 + S3HW builds rc=0 (49%/57% free).
4. SNAPSHOT DELIVERABLE (user: "so I can identify if you have
   succeeded"): download/snapshot_s17/ — 20 files, verdict PASS. Before
   (ccf5f0e textureless) vs after (4a5488d textured) via pinned
   worktrees: 3-5 flat grays -> 18-31 texel-sampled colors, 0 leaked
   fallback pixels, master_snapshot.png composite (before/after + orbit
   strip + 4 UI composites), 6 VLM verdicts (all confirm; 1 claim
   pixel-refuted), pixel_checks.json with SUCCESS CRITERIA all met.
5. QEMU P4 SU0303 ON-TARGET (audit finding 4 closed): boots to banner
   "SH-clock up (sim=1)" with su0303 verifiably embedded (cgltf_parse
   902224-byte line — impossible with room asset). QEMU P4 has no PSRAM
   so the wallpaper DEGRADES GRACEFULLY (parse needs 2.34 MB vs 440 KB
   heap — documented; room asset fits internal SRAM, su0303 needs real
   PSRAM: exactly why the s3hw N16R8 target exists). Artifacts:
   download/qemu_p4_su0303/.
6. Hygiene: host harness binary untracked (policy: sources only).
Commandments: ACCURACY ABOVE ALL; TEST ALL WORK; FULL AUDITS + PARALLEL
AGENTS; VISUAL AUDITS; CONSISTENT PUSHES; RECOVER VIA WORKLOG + RECLONE.

## Session 18 (2026-12-17) — SCFEFF.glb (brighter test asset) IS THE DEFAULT WALLPAPER; P4 N32R32 config corrected; snapshot_s18 PASS

1. NEW TEST ASSET (user: "brighter, easier to see if written properly"):
   upload/SCFEFF.glb (1,175,648 B; ipd2gltf Silent-Hill converter like
   su0303) — 5 meshes/14 prims/570 tris (cap 512 → keeps 512, 97.7%
   world-area coverage vs su0303's 72.5%, ALL 9 materials survive),
   9 embedded PNG textures (7x256x256 + 2x128x256), LINEAR samplers
   (rasterizer samples nearest — documented), no COLOR_0, identity
   transforms, 58.5 m off-frame → scene-fit scale 0.26947.
2. WIRED AS DEFAULT: Kconfig 3-way choice (room/su0303/scfeff, default
   SCFEFF), CMake EMBED conditional, gltf_wallpaper.c symbol chain,
   sdkconfig.s3/s3hw/p4 pins. Builds rc=0: p4 2,402,624 B (43% factory
   headroom), s3hw 2,066,032 B (51%), s3 2,092,848 B (50%) — scfeff.glb.S
   embed proven via map file symbol span = exactly 1,175,648 B.
3. BRIGHTNESS QUANTIFIED (the user's claim, proven): texture palette luma
   40.47 vs su0303's 17.27 (2.34x); rendered frames mean luma 14.21 vs
   0.84 (16.83x = coverage 4.42x x texel brightness 3.81x); 56-68
   distinct colors/frame; 50.7% non-black. Honest caveat (VLM agrees):
   brighter by every measure but not daylight-bright (p95 42.8/255) —
   asset content under the fixed lighting model, 0 leaked pixels.
4. STRESS: fuzz 43/43 (x2), stress now 12/12 (8 prior + 4 scfeff cases:
   1000x lifecycle ASan leak-free, 3000x flap, 5x40 timeline
   byte-identical, 21,600-frame longrun), determinism 42/42 PPMs
   byte-identical across independent runs (two agents, same result).
   Regressions: room 135/135, su0303 134/134, scfeff 134/134 — all
   independently rerun by the lead this session.
5. SNAPSHOT (user: "so I can identify if you have succeeded"):
   download/snapshot_s18/ — VERDICT PASS 13/13 criteria. master_snapshot
   (before/after identical-exposure pair, no normalization), luma
   histogram, 5 VLM verdicts all pixel-cross-checked (0 refuted; VLM
   describes paneled walls, checkered floor, stairs), 4 UI composites.
6. P4 N32R32 CORRECTED: flash was pinned 16MB (half the 32MB chip) — now
   CONFIG_ESPTOOLPY_FLASHSIZE_32MB + kconfgen-derived 32-bit flash
   addressing. PSRAM verified correct: HEX is the only+default P4 mode,
   200M, size auto-detected at boot (no size symbol exists in IDF
   6.1.1), ECC off, no IGNORE_NOTFOUND. Partition table unchanged:
   15.12 MiB used of 32 MB (47.3%).
7. Hygiene: stale header doc line fixed; verify_render.py latent bug
   fixed (old su0303 README had f-string garbage); fuzz/stress JSONs +
   brightness evidence in download/gltf_wallpaper_scfeff/.
Commandments: ACCURACY ABOVE ALL; TEST ALL WORK; FULL AUDITS + PARALLEL
AGENTS; VISUAL AUDITS; CONSISTENT PUSHES; RECOVER VIA WORKLOG + RECLONE.

## Session 19 (2026-12-18) — testing-chain audit wave (harness fidelity / QEMU / mutation) + findings register

Read-only testing-chain audit wave (three parallel agents at a6fbe81),
recorded verbatim. Live per-finding status tracking lives in
download/audit_findings_s20/README.md (the S20 findings register).

### [S19-A] Host harness audit (agent B)

CONFIRMED:
- host lv_conf LV_COLOR_DEPTH 24 vs target 16
  (sdkconfig.s3hw:4101/p4:4498)
- host unbounded malloc vs target 64 KB TLSF (LV_MEM_SIZE 65536,
  s3hw:3987/4015)
- psram_peak computed but never reported/asserted
  (wp_render_harness.c:124)
- no golden UI snapshot gate; ui_visual_harness performs no comparison
  (ui_visual_harness.c:98-109)

CONCERNS:
- wp_task_tick is a hand-copied replica of gltf_wp_task's loop (already
  drifted once — stale comment citing gltf_wallpaper.c:604-622 vs real
  1288-1310)
- fake heap_caps MALLOC_CAP values differ from real IDF (SPIRAM 1<<10,
  DEFAULT 8BIT|INTERNAL)
- bake_mirror reads local-space positions (all 3 shipped assets
  identity-transform, 0 fuzz cases have transforms — latent)
- PSRAM accounting counts failed allocs (wp_render_harness.c:126-134)

VERIFIED-OK: real sources compiled unmodified in both harnesses; LVGL
9.6.0 parity; canaries both sides; rasterizer in-bounds by
construction; seeds realistic/unit-correct; host 800x480 matches
sim/P4 canvas.

### [S19-B] QEMU emulator audit (agent C)

- recipes provenance verified (espressif official, sha256)
- fresh 160 s boots of a6fbe81 on both emulators: clean single boot,
  scfeff executes on-target via graceful no-PSRAM degrade
  (cgltf_parse failed (1175648 bytes) = exact scfeff size), full mode
  cycle to NIGHT_STANDBY, no panics
- s3 flash fidelity 16MB = N16R8
- CONFIRMED QEMU esp32p4 cannot emulate 32MB flash (unsupported size,
  source-verified 2/4/8/16MB only) so N32R32 flash geometry is
  un-emulatable
- s3 QEMU PSRAM octal probe fails against its SSI device (IDF 6.1.1
  log: "PSRAM chip is not connected, or wrong PSRAM line mode")
- capability matrix + on-target-instead list published in
  download/qemu_audit_s19 (WIPED by recycle — mark as lost-with-recycle,
  findings live here)
- QEMU binaries were restored to /home/z/qemu + /home/z/qemu_p4 then
  wiped by the next recycle

### [S19-C] Mutation/coverage audit (agent D)

- CONFIRMED D1 crash: extreme-aspect >2MB-RGBA texture (524289x1) →
  gltf_tex.c:127-139 f = max(ceil(w/256), ceil(h/256)) integer division
  → oh==0 → 0-byte cache → gltf_wallpaper.c:304-306 i=n-1=-1 for n==0
  → OOB read at :1254 (ASan-proven both variants)
- Fuzz corpus coverage matrix built (15/43 textured); gaps: >2MB
  downsample path (D1 hides there), wrapT/mixed-wrap, PNG palette/gray/
  16-bit variants, >16-texture cap, near-plane textured clip, cap ties
- Mutation battery: m1 lambert CAUGHT, m2 wrap-swap MISSED by both
  regressions (fuzz-only), m3 painter-sort room-only (scfeff 134/134
  PASSED with inverted sort — no occlusion sensitivity), m4 cull CAUGHT,
  m5 near-plane-drop MISSED BY EVERYTHING (black-holes bug invisible to
  the whole chain)
- CI runs only idf.py build — all mutations pass CI
- Baselines: no committed golden reference; anchors are run-vs-run
- Probes p1-p9b all reproduced in /tmp (lost with recycle except D1
  evidence quoted here)

## Session 20 (2026-12-18)

The fixes for D1 (gltf_tex extreme-aspect OOB), the extended fuzz cases, the 16-bit host harness, the golden gates, and the stress-screenshot wave are in flight this session.
D1 fixed+proven (fuzz 51/51 x2, regressions 136/135/135 x2, 3x42 PPMs
sha256-identical to published, mutation battery: D1-revert -> p1/p2
ASan-detect, m5 drop-triangle -> n3_near_straddle CLIP-FAIL);
harness 16-bit/64KB TLSF (no OOM, 12KB headroom, 13 golden snapshots
gated); CI host-test job (fuzz+stress+3 regressions+golden gate);
STRESS WAVE download/stress_s20: 95/95 asserts (timeline 40, ramp 16 -
125/125 volume samples match 5+(60-5)*t/120 exactly, dropouts 18,
longrun 21 - 64 transitions/24h in 10.3s ASan clean), 6 VLM calls
(2 misreads refuted by measurement). TWO REAL DEFECTS FOUND, OPEN:
(1) static LD2450 target defeats the absence timeout (DAY_IDLE
re-wakes 1 s later - no moving-target gate); (2) night alarms
self-silence: radar-off feeds presence=false, absence age accrues from
sleep entry, first ring tick latches SILENCED for ALL alarms (see
alarm_engine.c:432-491) - defeats require_exit + override_schedule.

## Session 21 (2026-12-18) — BOTH stress-wave defects FIXED + proven; S20 committed 4cc1387

1. Static-target wake (defect 1): LD2450 speed (mm/s, offset 8) now exposed
   as ld2450_moving (>= 30 mm/s, 1-frame hold) in the snapshot; DAY_IDLE
   wake gate requires motion. Staticwake proof: DAY_IDLE held 180/180 s
   with a stationary tracked target (pre-fix: woke in 1 s), moving target
   wakes <= 2 s.
2. Night-alarm self-silence (defect 2): presence tri-state at the source
   (s_presence_known; alarm_engine_presence_unknown() when radar
   off/disconnected per the honest-sensor principle); callers gated on
   power_modes_ld2450_powered() && ld2450_connected; absence re-stamps
   on the first verdict after a no-data gap. Nightalarm proof: 06:30 ring
   inside NIGHT_SLEEP keeps RINGING (no auto-SILENCED) until manual
   silence; empty-room ring ends via S11 only after 31 s of REAL radar-on
   absence. Longrun: 67 transitions == schedule, honest DAY_IDLE morning.
3. Originals stay 95/95 (plain + ASan/UBSan); golden gate 13/13
   byte-identical (UI untouched); new proofs in download/stress_s20/
   (fix_master.png, fix_staticwake.png, fix_nightalarm.png + logs).
4. S20 pushed as 4cc1387 (fuzz 51/51 x2, stress 12/12 x2, regressions
   136/135/135 x2, mutation battery both-detected, 16-bit harness,
   CI host-test job, stress wave 95/95 + 6 VLM).
Commandments: ACCURACY ABOVE ALL; TEST ALL WORK; FULL AUDITS + PARALLEL
AGENTS; VISUAL AUDITS; CONSISTENT PUSHES; RECOVER VIA WORKLOG + RECLONE.

## Session 21b — CI host-test gate root cause + fix

4cc1387 host-test failed: build_host_harness.sh's LVGL tarball fallback
extracted only src/* + include/* — missing the ROOT lvgl.h + lv_version.h
shims LVGL's internal ../../lvgl.h includes resolve to (local runs used
the ComponentManager cache glob, masking it; CI has no cache). Fix: add
both root headers to the --wildcards set. Proven: fresh extraction has
both files; the exact CI-failing file (src/image/lv_bmp.c) passes
gcc -fsyntax-only from the extracted tarball. 43252af's host-test job
has the same bug (fix not in that commit) — next commit green expected.

## Session 22+23 (2026-12-18/19) — sensor history: SD store + graph UI + audits + fixes

1. NEW FEATURE (user request): historical sensor graph persisted to SD.
   Store main/sensor_history.c/h — RAM rings (5 kinds x 48 h, static, no
   per-sample malloc) + daily CSV (batched 64-line/5-min flush + fsync,
   midnight rollover, 30-day prune, boot backfill). Hardware EVIDENCE:
   vendor WT9932P4-TINY user guide (res.8ms.xyz PDF, URL in file header)
   — microSD on SDMMC slot 0: D0=39 D1=40 D2=41 D3=42 CMD=44 CLK=43,
   power LDO VO4, internal pullups. P4=SDMMC/FATFS /sdcard; S3=wear-levelled
   FAT on existing 'storage' partition; host=file backend. Honest no-card
   degradation (RAM window only). Selftest 6 modes green incl ASan/UBSan
   (download/history_selftest_report.txt).
2. UI main/ui_history.c — 4-widget M3 page (merged chip matrix, readouts,
   custom-draw polyline w/ gap breaks), fits real 64 KB pool (peak 85.4%,
   worst page 56,000 B). 33/33 pixel cross-checks; VLM found + fixed 2 real
   defects (recolor glyphs, negative LUX axis); goldens 19/19 byte-identical
   (download/history_ui_s22/).
3. OPEN ITEMS: wp_task_tick replica drift FIXED (shared wp_task_body, both
   harness replicas deleted, 126/126 PPMs byte-identical); bake_mirror
   transforms implemented + fuzz case 52 q1_node_transform PASS (independent
   affine prediction within 1.25 px, blind prediction off 7-26 px —
   non-vacuous). verify_render walk tuple bug found+fixed (su0303/scfeff
   aborted at 91 checks — now 135/135; room 136/136).
4. AUDIT (download/audit_s22_history/ + audit_s22/): all 10 quoted defects
   verified FIXED/stale with file:line (incl X25519 + OTA Ed25519 exist);
   one-flag rule PASS; build separation PASS. History audit found D1/D2
   (fixed in UI rewrite), D3 cold-boot backfill (epoch 0 -> 1970 files,
   warm start dead — FIXED: HIST_EPOCH_VALID_MIN guard + deferred backfill
   on first valid-time push), D4 torn-line O_APPEND fusion (FIXED: O_RDWR +
   pread last-byte + newline terminator), D6 s_desc tear (LOW, init-time
   write only, documented). Selftest + regressions + gate all rerun GREEN.
5. S22 battery: fuzz 52/52 x2 identical, stress 12/12, room 136/136,
   byte-identity 3x42 vs HEAD (download/gltf_openitems_s22/final/).
Commandments: ACCURACY ABOVE ALL; TEST ALL WORK; FULL AUDITS + PARALLEL
AGENTS; VISUAL AUDITS; CONSISTENT PUSHES; RECOVER VIA WORKLOG + RECLONE.

## Session 23b — CI on 1e1c3d4: S3 link failure (OPEN, top priority next session)
host-test PASS, p4+c61 PASS, BOTH S3 targets FAIL at the final link
(collect2: ld returned 1). Full job log saved: download/s3_ci_failure
_1e1c3d4.log (the undefined-symbol lines were not in the fetched job-log
tail — likely symbols from the SDMMC-only or P4-LDO-only branches leaking
into the S3 link, or a section/orphan issue from -Wl,--orphan-handling
=error). Backend selection in sensor_history.c:80-87 LOOKS right (S3->WL).
Next session: fetch the COMPLETE s3hw job log (the step log around the
link, not the tail), identify the symbol, fix, push, verify CI green.
All S22/S23 feature work is committed+pushed at 1e1c3d4.

## Session 24c–28 (compact catch-up — WORKLOG was stale since 23b; full detail in commit messages e77951a, 4ed54d0 + download/* evidence)
- 24c/25/26 (pushed main 47bb0af, s24-wip e77951a): P0 net manifest infinite-loop + Kconfig RAM_HOURS 12..168 → CI GREEN all 5 jobs (S3 dram0 closed via PSRAM rings). WS/net/SAS/P1 suites brought green (61/61, 55/55, 34/34 ×2 each).
- 27: audits saved: download/audit_dataplane_s27 (P0 cache eviction, P1 skip_value numbers + net_task bit), download/audit_crypto_s27 (§8.5 conformant — no P0), download/audit_chain_s27 (F1 pool, F2 fault chips, F3 battery rc, F4 renderer).
- 28 (uncommitted→committing now): POOL agent — LVGL 64KB pool exhaustion P0 fixed via lazy SAS surface (free 48B→4712B, teardown exact) + INVERTED MATCH/NO MATCH BUTTONS P0 caught (user_data=index); F2 root cause was a vacuous ink-mask pixel check (product honest, 985 RGB px change) — check rewritten to true RGB; visual chain ALL GREEN (goldens 19/19 ASan too, s3hw 11/11, faults 14/14, history+ws green); evidence download/p1_fixes_s24. CACHE agent — §7 live-set session marker + §12 slide + §13 roll-off eviction, skip_value full JSON numbers, net_task level-bit 300s cadence, done_at u32 fidelity, ws future-ts wrap-safe; net_selftest 55→104 checks GREEN ×2; regressions green; evidence download/cache_fixes_s28. BATT agent — battery RC aggregation (subshell bug: RCs were set inside the tee pipeline — could never be checked), bytecheck sha256 rc bug, LOG_DIR staging out of /tmp, renderer hardened (missing PPM hard-fail, actual HEAD, blank-PPM check); mock-proven 31/31; scripts copied to scripts/battery/; evidence download/battery_fixes_s28.

## Session 30b (2026-12-22, branch s30-hist) — history-graph audit/verify + P0 build-chain repair
1. AUDIT (mission: "does the page render a graph / persisted / gaps?"): ALL of the
   user's requirement already implemented since S22/23 — real polyline graph from
   STATIC arrays (no per-draw lv_malloc, <=1pt/6px decimation, gap sentinels),
   multi-sensor chips CO2/HR/TMP/HUM/LUX, 24h/48h windows, honest empty/"----"/
   "RAM window only" states, CSV persistence + boot backfill (P4 TF SDMMC,
   S3 WL-FAT, host dir). NO history gaps to fill.
2. P0 FIXED: 58881df committed gltf_wallpaper.c including
   src/draw/sw/lv_draw_sw_transform.h — a header that DOES NOT EXIST in LVGL
   9.6.0 (declared in lv_draw_sw.h). Product CI (P4, LVGL component root on the
   public include path => WP_PRESCALE=1) and the stress build were BOTH
   unbuildable as committed; only fake-LVGL harnesses (GLT off) built, which is
   why S30's own gate missed it. Fixed include => lv_draw_sw.h (inside the
   guard: zero harness pixel change; goldens 19/19 byte-identical re-run).
3. build.sh fixed: WT now worktree-relative (was hardcoded to the MAIN checkout
   — compiled s24-wip sources while auditing s30-hist) + -I "$LVGL" root so the
   stress build mirrors the product include set (WP_PRESCALE active).
4. VERIFIED on s30-hist: history selftest PASS (7 modes + none, plain+ASan);
   golden gate 19/19 (before AND after fixes); s3hw 11/11; faults 14/14;
   stress 8/9 green — historyday 30/30, historywarm 8/8, historysparse 6/6
   (real store + real page). OPEN (non-history): dropouts gt911 swipe asserts
   2/18 fail once WP_PRESCALE compiles in the stress build (never buildable
   before; pre-58881df binary SEGVs on the same scenario). Repro'd with both
   LVGL sources; suspect the pre-scaled image widget vs screen gesture layer.
   Evidence: download/history_graph_s30/. Goldens NOT re-pinned (no pixel change).
## Session 30 (2026-12-22) — §10 WS remote control: exit_proof HALF-DEAD fixed, ui-status PRESENCE relay wired

1. TRACE (§10 v5.0): clock->ui status/ring/silenced/snoozed ALL WIRED
   (P4 alarm engine -> ws sink alarm_ws_relay -> BUS_T_ALARM_EVENT ->
   C61 ws_client -> WS frames; status from TELEMETRY -> ws_client_set_
   presence + missed latch). ui->clock: (a) exit_proof HALF-DEAD — the
   chain reached the P4 (EXIT_PROOF_SEALED -> notify_exit_proof) but
   only closed the escalation slot: the ringing alarm never ended
   (audio ramp/LED kept playing, banner stayed, ALARM mode never
   released; the local LD2450-absence proof ended alarms properly).
   (b) ui status state DEAD at the C61 log line — BUS_T_PRESENCE was
   an unhandled §18.4 sketch slot on both sides.
2. FIXED (a): alarm_engine.c notify_exit_proof_locked ENDS the ringing
   alarm (slot match alm+date -> end_one SILENCED); public wrapper
   takes s_lock (bus-RX caller); presence_tick uses the locked variant
   with the RING's occurrence date (midnight edge) and no double-emit.
3. FIXED (b): ws_pt_parse_status (ws_frame.c) + ws_client.c RX relay
   (present/night -> PRESENCE(1), away -> 0, null/absent/unknown/
   clock-src -> nothing) -> bus_server_presence (BUS_T_PRESENCE u8,
   sketch slot live, doc rev v5.9) -> bus_client.c case ->
   alarm_engine_phone_presence. Two-source presence model (radar wins
   when it has data; phone covers radar-dark windows; else unknown —
   no accrual): the session-21 night-alarm regression is preserved
   (proven). No wire format changed.
4. TESTS: ws_selftest extended (status codec + PRESENCE roundtrip + RX
   relay matrix) + NEW p4_selftest.c (REAL bus_client/alarm_engine/
   alarm_state/clock_app/row_json on a fake UART, virtual-time 1 Hz
   scheduler): S1 remote proof ends ringing alarm + no re-ring; S5
   dark-radar regression; S2 phone-away absence proof (+EXIT_PROOF
   frame to the C61); S3 phone-present cancel; S4 radar shadows phone;
   S6 no-ops. Fake nvs blob 256->2048B (row-cache mirror overflowed),
   + nvs_set_str/get_str/erase_key + vSemaphoreDelete shims.
5. GREEN x4 suites plain+ASan: ws_selftest (engine+P4), net_selftest,
   sas_s24_selftest, bus_roundtrip. Evidence: download/ws_remote_s30/.

## Session 31 (2026-12-22, branch s31-drop) — dropouts GT911 swipe fix (2/18 -> 18/18) + S29 history-swipe finding closed
1. ROOT CAUSE (measured with an instrumented scratch harness, /tmp/diag, not
   committed): ui_clock_face.c's wallpaper layer is a plain lv_obj that gets the
   default theme's card pad_all=20 (lv_theme_default.c:263). The WP_PRESCALE
   image is 797x477 (the exact transformed area of the 200x120 bake), centered
   in the padded 800x480 container -> 19x19 px scrollable overflow. A horizontal
   drag sets scroll_obj on the container (image measured scrolled to
   [-238,2..558,478]); indev_gesture returns early while scroll_obj is set ->
   LV_EVENT_GESTURE never reaches view_gesture_cb -> swipe never cycles
   (drop_gt911_alive_swipes + drop_gt911_history_reached failed). Legacy
   200x120-scaled image left the container unscrollable, hence pre-prescale green.
2. FIX (root, widget flags): lv_obj_clear_flag(wallpaper, LV_OBJ_FLAG_SCROLLABLE)
   in build_face — the backdrop must never scroll. PLUS S29 finding closed: a
   swipe on the history page pressed the BARE screen (press_lock=0), so after the
   first gesture's own view change LVGL re-targeted the still-pressed pointer on
   the new screen and RESET the gesture latch (lv_indev.c re-target block:
   gesture_sent=0, gesture_sum=0) -> the same swipe fired a SECOND gesture
   (measured on the 7c617d6 tree: TWO ui_view_next calls 3->0 and 0->1 —
   double-cycle; the S29 "stays on history" and this are one defect: one swipe
   must equal one view cycle). ui_view_attach_gesture now sets
   lv_obj_set_press_lock(screen, true). Stale S29 comment in scenario_dropouts
   updated (no expectation changed).
3. GATE REPAIR (pre-existing at f5993a3, verified via git stash): s30-ws merge
   added freertos/queue.h to alarm_engine.h but host_harness/fake_idf lacked it
   -> golden gate did not build. Minimal shim added (FreeRTOS.h already
   typedefs QueueHandle_t).
4. VERIFIED at product config: dropouts 18/18 plain+ASan; run_all 9/9 158/158
   plain+ASan; goldens 19/19 byte-identical (NO re-pin); s3hw 11/11; faults
   14/14. Evidence: download/dropouts_fix_s31/.
## Session 31 (2026-12-22, branch s31-chain) — test-chain audit + CI coverage for net/ws/p4/sas/history/ota selftests

Mission: "audit your testing chain (your emulators)" + close the session-30
verbatim-P1 gap ("none of the sas/net/ws/ota/stress_s20 suites are in CI —
host-test covers only the wp/UI chains"). Scope: scripts/** +
.github/workflows/** only. Full evidence: download/test_chain_audit_s31/.

1. AUDIT (all harnesses/selftests): every suite compiles the REAL product
   files from the invoking worktree (all worktree-relative); fake-IDF
   surface drift check (product #includes + CONFIG_ refs vs fake headers
   vs target sdkconfig.p4) found NO active-path drift — but see 5.
2. CLOSED THE CI GAP: new `host-protocol` job in ci.yml (parallel to
   host-test, same style, no check weakened — any suite failure fails the
   job): bus_roundtrip, net_selftest, ws_selftest (engine+P4), sas, history,
   ota_selftest, ota_stream_selftest — all plain+ASan/UBSan, all measured
   green exactly as CI invokes them (runtimes 1-41 s each; job budget 15 min).
   Also wired all seven into the s24 battery as steps [13]-[19].
3. FINDINGS FIXED (scripts/-owned):
   - F1 P1: ota_stream+epoch host tests pinned BUS_PROTO_VER 0x0508 after
     session-30's v5.9 bump — ota_stream_selftest was RED at f5993a3
     because nothing ever ran it (the exact gap this session closes).
   - F2 P1: s24_battery.sh REPO default hardcoded to the MAIN checkout
     (same class as the S30 stress build.sh bug) — now worktree-relative.
   - F3 P2: stress_s20 build.sh had no CI-safe LVGL fallback — added the
     pinned sha256-verified v9.6.0 tarball chain (same as host_harness).
   - F4 P2: ota selftests had no sanitizer run — added ASan/UBSan variants
     (-fno-sanitize=shift-base only for the vendored ref10 negative-shift
     idiom, documented).
   - F5 P2: bus_roundtrip_test.c had no runner/sanitizer/wiring — new
     scripts/bus_roundtrip_run.sh.
   - F10 P0: host_harness fake_idf lacked freertos/queue.h after S30's
     250bd94 added it to alarm_engine.h (ws/stress fakes got it, host
     harness did not) — the CI host-test golden gate could NOT BUILD at
     HEAD. Fixed with a pure include shim (no API added; fake FreeRTOS.h
     already had the stub); gate re-proven 19/19 byte-identical, 42 s.
4. stress_s20 CI DECISION (measured): build 66 s + 9-scenario run 41 s
   (fits any budget) but RED at HEAD — dropouts gt911 swipe 2/18 asserts
   (S30b open product defect, main/, product-fix agent's). NOT wired:
   a known-red suite would redden every push; excluding the scenario
   would weaken it. Wire it when the product fix lands (LVGL blocker F3
   already removed). Documented in the workflow comment.
5. BATTERY: full end-to-end run from the worktree (REPO fix proven:
   repo=/tmp/s31_chain): first run 18/19 — golden_gate rc=2 (the F10
   queue.h drift, found by this audit); after the shim fix the FULL
   battery PASSes 19/19 (exit 0), goldens 19/19 byte-identical.
   Evidence: download/test_chain_audit_s31/ (README + logs/).

## Session 34 (2026-12-23, branch s34-code) — LD6003 protocol truth-pass: invented JSON parser -> REAL binary 55 AA 0x30 frames
1. GROUND TRUTH: the owner's WORKING LD6003 example (upload/main.c,
   identical copy left in the worktree as ld6003_user_example.c, untracked)
   proves the module runs the BASE heart-rate firmware and speaks BINARY,
   not the JSON "present":1/"hr":62 text stream main/ld6003.c imagined:
   frame = [55 AA] header · [type at frame[2], 0x30 = vital] ·
   [payload_len at frame[3]] · payload · 16-bit ADDITIVE checksum
   (sum of ALL bytes header..payload, big-endian in the last 2 bytes;
   total_len = 4 + payload_len + 2). Vital payload (len>=32):
   payload[0..5] device id, [6] HR bpm, [7] breath rpm, [8]!=0 presence,
   [10..11] BE distance cm. Resync rule: idx==1 and byte!=0xAA =>
   idx=(byte==0x55)?1:0.
2. main/ld6003.c REWRITTEN (P4 path, structure verbatim from the owner's
   loop, fitted to the nonblocking 1 Hz poll): static 128-byte frame
   accumulator + static idx survive across polls (a frame spanning polls
   is legal); ld6003_feed() implements the exact owner state machine —
   0x55 gate, 0xAA gate with the resync rule, type at [2], len at [3],
   additive checksum, total_len>sizeof(buf) resets sync (hostile
   payload_len=255 -> 261 total can never overflow). COMPLETE VALID
   frames (checksum OK, any type) feed the 3 s watchdog + set
   connected; type 0x30 vital frames additionally update
   presence/hr/hr_valid + the two NEW fields. Disconnect edge log
   unchanged; scan_key_int and the whole JSON text path deleted.
3. clock_sensors_t: added `uint8_t breath_rpm` + `uint16_t
   ld6003_dist_cm` right after heart_rate_bpm/hr_valid (same comment
   style). Init audit: hw/sim poll paths both zero-init the struct
   (`= {}`); the S3 stub, the watchdog disconnect path and the sim
   absent/ALARM-power-down paths explicitly zero both; clock_sensors_
   store/load are whole-struct copies (seqlock) so the new fields ride
   along automatically; all other initializers are memset(0)/designated
   (harness fakes use designated init -> new fields = 0, safe).
4. sensors_sim.c: sim fills breath_rpm 10-18 (12+t%7) and
   ld6003_dist_cm 60..150 (600-1500 mm in the payload's cm unit) while
   present, 0 when absent/disconnected/in-ALARM — mirrors hw semantics.
5. SYNTAX GATE (the gap: ld6003.c is in NO host build — grep verified
   stress_s20 build.sh SRCS and every CI selftest link sensors_sim/
   sim_hw instead): new scripts/ld6003_syntax_check.sh — gcc
   -fsyntax-only -Wall -Wextra -Werror against a fresh
   scripts/ld6003_gate/fake_idf (esp_log/esp_err/esp_timer/freertos/
   driver+uart shim following the stress_s20 fake pattern; stress_s20's
   fake_idf has NO driver/uart.h, hence the separate tree) for BOTH
   real-hw profiles: P4 (CONFIG_IDF_TARGET_ESP32P4) and the S3
   not-wired stub (ESP32S3, SIM undefined). Both paths PASS.
6. FUNCTIONAL PROOF (scratch, /tmp/ld6t, not committed): compiled the
   real ld6003.c with a fake UART ring + virtual clock; 10/10 cases
   green — valid frame in one drain; frame split across two polls;
   bad checksum rejected; non-0x30 type = link-only; resync after
   garbage (incl. the 0x55-as-second-byte corner); over-length reset
   + recovery; 3 s watchdog disconnect zeroes every field; absent
   person zeroes breath/dist; len<32 ignored. (Learned en route: one
   mid-frame desync swallows the next frame too — the OWNER's exact
   semantics, kept verbatim; a 0x55-gated stream recovers on the next
   clean header.)
7. NOT touched: alarm engine, power modes, all other parsers (grep:
   zero remaining scan_key_int users; nothing else parses ld6003
   text). Stress battery deliberately not run per owner's instruction.

6. HARD ALARM SWITCH (this session's second feature, owner's request;
   separate agent — files touched: alarm_engine.c/h, ui_settings.c,
   sensors_hw.c, sensors_sim.c/h, sensor_hal.h, clock_model.h (ONE
   added settings field), clock_app.c, stress_model_fake.c):
   - New hard switch API bool sensor_hal_alarm_switch_on() in
     sensor_hal.h; three implementations: sensors_hw.c (GPIO input +
     internal pull-up configured in sensors_hw_init, active LOW =
     closed-to-GND = ON), sensors_sim.c (sim-controllable static,
     default OFF + setter sensor_hal_sim_alarm_switch_set in
     sensors_sim.h), stress_model_fake.c (same setter pattern for
     scenario scripting).
   - PIN EVIDENCE: P4 = GPIO1 (IO1 — clean spare per p4_v17 budget
     line 1454, LP-GPIO/VDD_LP domain GPIO0-15 class same as BTN_WAKE
     on IO3; doc LP note line 1705 says IO0/IO1 live on the camera FPC
     connector, NOT the J3/J4 headers — so the physical wire lands on
     the camera FPC or the pin is jumpered; firmware never touches IO1
     today, grep-verified). S3 tester = GPIO38 (IO38 = the doc's "JOY_MID
     — input OK, LED idles dark" row, exactly the input+pull-up idiom;
     NOT IO19: the doc calls IO19 the "last clean spare" but the s3hw
     firmware CLAIMS it — UART3 TX=19 via ld6003.c's uart_set_pin +
     USB-Serial-JTAG secondary console (sdkconfig.s3hw USJ lines) — and
     NOT IO5: that is I2S LRC (SENSOR_HAL_I2S_LRC, the alarm audio
     path) in every non-sim profile).
   - Engine: alarm_opts flag bit ALARM_OPT_HARDSW 0x10 (per-alarm,
     chosen in the settings picker); hardsw_tick() after snooze_tick()
     in the 1 Hz alarm task; dedicated static {alm[48], next_ts} (NOT
     the snooze slots — a user snooze must not re-arm the re-fires);
     edge rules: OFF edge kills the schedule and the next ON edge
     recomputes next fire one full period out; settings cached and
     reloaded ONLY on a state-change edge (no per-tick NVS reads);
     double-fire guard skips a periodic ring if the alarm rang within
     the last 60 s (schedule ring / snooze re-ring); last_fired
     suppression deliberately NOT applied (periodic re-fire is the
     feature); periodic rings go through ring() so per-alarm opts
     (volume/ramp/light/sound) + ring_track/escalation + the WS RING
     event (the phone's remote view) behave identically.
   - Settings: hardsw_period_min (uint16_t, default 20, range 5..120
     step 5) in clock_settings_t + clock_settings_defaults; new
     global slider row "Switch re-fire period" in the ALARM section
     (5-min units 1..24, fmt_min5, slider registry tag 9 — tag 8 is
     display brightness); per-alarm picker gained the 4th switch row
     "Hard switch controls this alarm" (s_alm_switch[3] extended 3->4,
     alm_switch_cb tag 3, alm_reload refreshes it from the record
     flags; uncustomized preview shows it OFF).
   - Stress introspection exported for the future scenario battery:
     alarm_engine_hardsw_linked() + alarm_engine_hardsw_next_ts()
     (alarm_engine.h); stress_model_fake.c gains the switch static +
     setter and mirrors the new settings default (hardsw_period_min=20).
   - Gates: scripts/stress_s20/build.sh COMPILES GREEN (no run, per
     owner's instruction — nm shows alarm_engine_hardsw_* +
     hardsw_tick symbols in the binary); scripts/hw_syntax_check.sh
     (new, uncommitted scratch-style gate) gcc -fsyntax-only's
     sensors_hw.c (the one hw-path file the stress harness does not
     compile) against driver/gpio.h + driver/i2c_master.h stubs — OK.

## Session 39 (2026-12-25) — S3 retire + example-parity audit wave
- main == s35-inmp fast-forwarded; stray --help_*.ppm + s3_v8/v9.html purged (history on s3-legacy-archived). CI 4/4 green on cleanup + fix commits (51712752181, 51721774687).
- LD6003 audited against the owner's uploaded working example; 5 fixes (EN-GPIO-before-init, intentional-OFF honesty, breath/dist fields, uart_flush_input, codec parity verified byte-for-byte).
- WS remote-control audit: engine fully wired (RING/SILENCED/SNOOZED events, exit_proof end-to-end, P4 hop compiles REAL main/ files, C61 fw = this repo's c61 target). ws_selftest PASSED incl ASan/UBSan.
- PPS: MCPWM capture + PI PLL were ALREADY implemented (old deferred list was stale); tick lead 0->15ms engaged (sdkconfig.p4/p4q); offset accessor fixed to esp_timer phase.
- Sim-chain honesty: GPS unc 150-200m -> 2-10m, CO2 floor >=430ppm + 1200+ coverage, LD6003 sim routes through the shared codec (builder had zero callers).
- CI red b6f831f root cause: visual harness didn't link ld6003_frame.c (sim codec call) — fixed, golden 19/19 + faults + pixel checks green.
- VERDICT: code-ready to flash; hardware bring-up is the remaining risk. Details: download/CONTINUE_s39.md.

## Session 40 (2026-12-25) — web-research audit wave (vendor-parity fixes)
- 3 parallel research agents vs Sensirion/Vishay/Goodix/HLK/TDK/ADI docs + SparkFun/Adafruit/Linux/ESPHome/IDF sources.
- FIXED: SCD30 word-CRC framing (hw could never publish), 0xD304 reset, no-repeated-start reads; VEML 0.0672 LSB (Vishay); INMP441 >>16 + LEFT slot + drain task (was 97% audio loss); MAX98357 enable (mute); GT911 0x0F mask; GPS CEP->DRMS label.
- VERIFIED CORRECT no-change: LD2450 (V1.02 + ESPHome exact), GPS NMEA fields (Trimble/u-blox), VEML polynomial/byte order, INMP441/amp electrical config, GT911 data path.
- Stress 11/11, golden 19/19 green after fixes. Verdict: vendor-verified sensor layer, ready to flash; zero on-hw time remains the risk. See download/CONTINUE_s40.md.

## Session 41 (2026-12-25) — S40 tail items closed
- CI verified GREEN on cf12f0d (both S40 commits).
- pps discipline 'D' flag now rendered on statusbar line 1 (pps_count accessor was advertised-but-dead; gate = pps_count()>0, NOT INT64_MIN — offset stores a real value at boot).
- >1000lx VEML path covered in sim (was max 360lx — AN84323 quartic branch never exercised). Stress asserts updated to expect the D suffix; 11/11 green.
- Golden regen for statusbar; delta proof: changed region = exactly the D glyph bbox (336..356 x 0..28), 256 px — intentional, nothing else moved. Golden gate 19/19, faults 14/14, pixel checks green.
- Pushed 9ac07cb to origin/main.

## Session 42 (2026-12-25) — pps math verified + doc truth-check
- CORRECTION to S41 CONTINUE: glTF wallpaper was NOT deferred — real since S18 (cgltf, SCFEFF.glb default, fuzz-tested; S30 prescale fix). Stale note propagated from an old audit list.
- pps PI-loop host numeric test (scripts/stress_s20/pps_pi_test.c): Ki=0.02/Kp=0.1/clamps verbatim; 7/7 (drift learns ±40/-80 us/s truth exactly, phase bounded, clamp saturates under +1s/s abuse, perfect quartz parked). 2 initial FAILs were the TEST's fake 1 s initial offset — product loop math correct, zero product changes.
- Stress re-verified 11/11 after /tmp wipe (sandbox recycled tmp — the "11/11 failed" was a missing binary, not a regression; rebuild fixed).
- Wiring doc: repo already carries complete p4_v19.html (S37: INMP441 IO11/12/13 I2S1, S3 tester retired, budget 21 used). Synced to download/. Verified chip/pins/JS syntax/HTML balance.
- Pushed f3e37f1.

## Session 43 (2026-12-25) — wiring truth-audit + ALM_SW P0 fix + flash prep
- Owner asked: confirm wiring + flash steps. Ran the fw-vs-doc pin crosscheck (firmware sensor_hal.h vs p4_v19.html pin rows).
- RESULT: 21/21 pins agree EXCEPT one real P0 — ALM_SW: doc (v18 chip, pin row, GPIO budget, comment = 4 places) says SPST-to-GND on IO1, pull-up, closed=ON (active-LOW); firmware had IO22 + pull-down + active-HIGH. Origin: S34 parallel-agent merge — the doc-side agent landed IO1, the code-side agent's message ALSO said IO1, but the merged header kept 22. With the doc's physical wiring the switch could NEVER read ON.
- FIXED: sensor_hal.h IO22->IO1; sensors_hw.c pull-up + ==0 (active-LOW). Sim/stress model the logical state (polarity-agnostic) — stress 11/11 unchanged green; sensors_hw.c syntax gate OK.
- Repaired scripts/hw_syntax_check.sh: was hardcoded to /tmp/s34 (wiped every session) — now repo-relative with regenerated stub headers (i2c_master bus config, gpio enums, ESP_ERROR_CHECK).
- Flash facts verified from repo: IDF v6.1.1 (CI clones tag v6.1.1), target esp32p4 (sdkconfig.p4), 32MB flash (N32R32), custom partitions.csv (nvs@0x11000, factory 4M, ota_0/1, storage 3M, ends 0xF20000 — fits), QIO flashmode, TICK_LEAD 15ms engaged.
- Pushed c54bbe3.

## Session 45 (2026-12-26) — S44 audit fix wave (GPS P0s + IO8 truth)
- GPS 4 bugs fixed in gps_nmea.c/pps_time.c: (1) NMEA checksum now mandatory (XOR-8 between $ and *; gpsd/TinyGPSPlus semantics — one glitched byte could step the epoch arbitrarily), (2) digits_only() before timegm (garbage -> wild epoch), (3) epoch-set boundary re-phase (set_epoch bumps s_boundary_seq; pump adopts reset once — was up to ±500ms misphase converging at 5ms/s), (4) PPS pin pull-down via gpio_config (MCPWM capture API has NO pull field — verified vs v6.1.1 header; floating pin fed phantom edges, faked 'D').
- New host gate scripts/stress_s20/gps_nmea_test.c: checksum (good/corrupt/lowercase/short/non-hex), digits_only, boundary math — ALL PASS.
- IO8 VEML7700_INT truth-fix: the part has NO INT pin (4 pads VDD/GND/SDA/SCL; only VEML6030/6035 have INT). Wiring doc p4_v19.html swept (all live sites now 'IO8 NOT WIRED'; storyboard splice repaired; node --check JS OK; HTML parser clean). Dead SENSOR_HAL_VEML7700_INT define dropped. veml7700.c stale 0.0576 header comment fixed (code = current-Vishay 0.0672).
- Comment fixes: gt911_touch.c BE->LE + status-bit layout (bit3..0 count, bit4 key — matches espressif esp_lcd_touch_gt911 + Linux goodix.c), gt911.h same, inmp441.h decl inside extern-C, inmp441.c >>16, status_display.c ssd1306_hw.c.
- SCD30: data-ready word CRC now verified; init tx timeouts 100->200ms (datasheet 150ms once-a-day clock stretch).
- Gates: stress 11/11, gps_nmea_test PASS, pps_pi 7/7, goldens 19/19, faults 14/14, hw syntax OK, ld6003 gate OK (stub gained uart_flush_input — S38 addition had missed it), history/ws/net/sas selftests PASS. Pushed 270e8dd.
- LD6003 recheck: owner's working example was integrated S34 (protocol truth-pass) + audited S38/39; today's upload contained only the protocol spec v5.0 (no LD6003 code) — nothing new to compare.

## Session 46 (2026-12-27) — UBX-M10050-KB research wave (chip identified!)
- Agent opened REAL u-blox M10 SPG 5.10/5.20/5.30 Interface Descriptions + MIA-M10Q IM/DS (same die) + QUESCAN listings. 4 CONFIRMED bugs fixed:
  1. GPS UART2 9600->38400 (M10 CFG-UART1-BAUDRATE default 38400; MAX-M10S's 9600 is a module-level compat override — AN3126 is NOT that). 9600 = pure garbage on the wire.
  2. SDMMC host.slot 1->0: WT9932P4-TINY TF = P4 fixed slot-0 pins (IO39-44, LDO_VO4); SDMMC_HOST_DEFAULT() = slot 1 (GPIO-matrix) — card would NEVER mount; history would silently live in RAM.
  3. led_model = LED_MODEL_WS2812 explicit (was accidental 0-enum).
  4. sensor_hal_ws2812_power hw impl (was sim-only — link/dead API on hw build).
- VERIFIED-TRUE against official M10 docs: RMC/GGA field indices (time1/status2/date9; fix6/sats7/hdop8), 1Hz default, PPS = 1Hz rising edge at top of UTC second / 100ms locked pulse / UTC timegrid, NMEA-after-PPS ordering (S45 boundary re-phase sign CORRECT), checksum mandatory, RMC=UTC with receiver-side leap-second handling (235960 normalizes through timegm).
- CANNOT-VERIFY (honest): UBX-M10050-KB chip datasheet itself (NDA-gated; UBX-22014825), QUESCAN company docs (no website), full manuals.plus pages (Cloudflare-walled — facts from indexed snippets), M10 prose statement of NMEA-after-PPS (figure-only in 3 manuals, OCR'd), TP1_ENA default flip-flop across SPG versions (5.20 says off, 5.10/5.30 say on), PPS shared w/ SAFEBOOT_N via 1kΩ (u-blox warns about loads pulling TP low at startup — our ~45kΩ pulldown is weak but flagged for hw review), pread in fatfs VFS, FAT power-loss atomicity (no canonical source exists).
- Gates after fixes: stress 11/11, gps_nmea PASS, pps_pi 7/7, goldens 19/19, faults 14/14, hw+ld6003 syntax OK, history selftest PASS. Pushed + WORKLOG.

## Session 49 wave 2 (2026-12-29) — protocol v5.1 §9a conformance fixes (F1/F3/F4/F6/F7/F8)
Source of truth: clock-server docs/PROTOCOL_v5.0.txt (v5.1, §0a + §9a). All defects re-verified against the code before fixing.

- F1 (P1, §9a R1) VER FLOOR ON INGEST — net_rows.c/net_client.c/row_json.c/net_client.h:
  * Engine delivered-row cache (id -> {ver, plaintext}, 112-entry index + 24 KiB pool, rows > 1 KiB uncached): the ver is the FLOOR, the plaintext powers the bandwidth skip.
  * net_rows_ingest: ver floor checked BEFORE decrypt (envelope ver <= delivered ver = §9a R1 replay -> drop); returns APPLIED/STALE/BAD so the walk can re-fetch ONCE (R1) and then keep the cache + log the server inconsistency. On stale-final and on GET-failure the engine RE-EMITS its cached copy so the P4's session-cleared §12/§13 caches always get the best-known content (never nothing).
  * sync_rows walk: manifest ver now parsed per row (manifest_row_id -> manifest_row_parse; fixed a latent closing-quote fall-through the id-continue exposed). ver match -> re-emit from cache, NO GET (bandwidth win, self-healing: a lost bus frame re-emits next session); ver < cached -> log + fetch once (R1 detection); ver > cached/unknown -> fetch.
  * P4-side floor (defense in depth): rows_batch_apply now carries each row's hdr ver into a per-id floor (row_json.c, 128-entry table, cleared at the session marker) — a bus row at ver <= applied is dropped, cache kept. Host hook row_json_floor_reset().
- F3 (P1, §9a R2) ALARM DELETES — clock_app.c/row_json.c/clock_app.h:
  * session_begin now SWEEPS the alarm cache instead of leaving it untouched: only ids re-delivered since the previous marker survive (a full manifest walk sat between the markers — anything not re-delivered was absent from the live set). A phone-evicted alarm now stops ringing on the sync after its disappearance instead of forever.
  * Deferred-sweep rather than clear-at-marker is deliberate (L4): a clear-then-repopulate cycle leaves the alarm cache empty for the walk's duration and empty-forever on a mid-walk network death; the sweep never removes a row a complete walk did not first prove absent. Deletion latency = one sync (§9a R2's "NEXT successful full-sync").
  * last_fired survives by construction (alarm_state.c NVS is row-presence-independent, §9a R2); swept rows keep their NVS entries (harmless). Boot pre-seeds the seen-set from the NVS-restored cache (they survived the previous sweep) so the first marker after boot does not sweep everything.
- F4 (P1, §8.5/§18.5) OTA TRUST GATE UN-ENROLLABLE — bus_proto.h/bus_server.c+h/setup_channel.c/bus_client.c/ota_update.c:
  * History check: repo history is squashed (6 commits, one per file) — the pre-v5.8 design is only documented in bus_proto.h's own v5.8 note (K_ota_bus was derived on both sides at pairing; the §8.5 rewrite removed the P4 derivation, leaving OTA_KEY/OTA_AVAIL MACs un-enrollable -> Ed25519 key could never be provisioned).
  * Fix per the spec's engine=crypto-owner split: the ENGINE generates K_ota_bus at pairing completion (sealed_install), persists it to its own NVS "clock"/"ota_bus" (exactly where ota_engine.c load_k_ota_bus reads), and exports the raw 32 bytes to the P4 as new frame BUS_T_OTA_BUS_KEY 0x8C (appended, no renumbering) over the trusted on-board bus (§18.5). The P4 enrolls via the existing ota_update_enroll_bus_mac (NVS otakey/busmac). Bus-scoped secret the P4 itself needs — NOT a content key; AES1/AUTH_CLOCK/K_setup still never cross. Persist-before-export; re-pairing rotates both sides. bus_proto.h v5.8 "un-enrollable" notes superseded; BUS_PROTO_VER 0x050A.
- F6 (P2, §6) ROW ID LENGTH — the whole chain widened 63 -> 64: manifest_id_ok + manifest_row_parse (id_out 65) + row_id_ok + net_rows_ingest id[65] + send_row_to_p4 (old ">62" drop was budgeted against a 1024-byte blob the plain branch cannot take — real worst case 2+8+64+1018 = 1092 <= 1094 body budget) + BUS_ROW_ID_MAX 64 (P4 id buffers auto-grow). P4 namespace gate: ids longer than the §11/§13 formats ("alm:{uuid4}"=40, "todo:{uuid4}"=41) are DROPPED WITH A LOG — never silently truncated (the old truncation aliased distinct ids onto one cache entry). T23 tripwire flipped accordingly.
- F7 (P2) CONFIG_VER ep u16->u32 — clock_model.h/bus_client.c: the bus frame already carried the full §2 u32 (bus_server_config_ver sends 4 bytes); the P4 status field engine_ep was uint16_t and truncated ep > 65535 at the assignment. Field widened (no consumers besides the assignment — no UI/golden impact). No wire change.
- F8 (P2, §9a R4) /config ep VALIDATION — net_rows.c/crypto_engine.c:
  * net_config_ingest: strict u32 shape via the hardened extract_u32_field (digits-only — strtoul's '+', '-', whitespace and platform-dependent overflow coercion refused); ep == 0 REFUSED (§2 "first value 1").
  * extract_u32_field hardened for ver/ep too (manual u32 accumulate, overflow rejected — on 32-bit-ulong "-1" used to wrap to a legal 0xFFFFFFFF).
  * crypto_engine: set_epoch(0) refused; a provisioned device with no NVS ep defaults to 1 and persists it.
  * S-CONFIG note (verified): the C61 consumes ONLY "ep" from /config — "salt"/"wrapped" are phone-unwrap material this chip never opens (AES1 arrives via §8.5); "otapub"/"ota_ver" are GCM-unrelated but strictly hex-validated in ota_engine.c before relaying.
- Tests: net_selftest T3 flipped to the skip semantics (unchanged rows re-emit, 0 GETs, only over-cap buckets re-fetch) + T7 cold-engine reset + new T24 (R1 stale replay, incl. P4-side floor), T25 (R2 alarm sweep, 3-sync choreography), T26 (manifest rollback); rows_reset/caches_reset reset the engine cache / P4 floor (scenario isolation); row_path assert 63->64. sas_selftest: bus_server_ota_bus_key capture + T9 assertions (exported once, NVS == exported bytes, non-zero) — T10 AES1/AUTH leak audit untouched and still green. ws_selftest p4 stub gained ota_update_enroll_bus_mac.
- Gates: net 116/116 (plain + ASan/UBSan), sas 36/36 (plain + ASan), ws/history/ota-ed25519/ota-stream PASS, stress 11/11, goldens 19/19, hw + ld6003 syntax OK.

## Session 50 (2026-12-30) — PPS hardware timestamping (wave 5): cap_value-delta measurement
Source of truth: wave-1 GPSDO audit (dniminenn/esp32-ntp measures periods from MCPWM cap_value at 80 MHz; espressif mcpwm_cap docs). Defect: pps_cap_isr timestamped every edge with esp_timer_get_time() AT ISR ENTRY, so ISR latency (µs..ms under load) polluted every phase sample fed to the PI PLL.

- main/pps_time.c — the ISR now derives period/phase from wrap-safe DELTAS of consecutive edata->cap_value readings (hardware-latched at the edge; origin cancels):
  * delta_k = (cap_k - cap_{k-1}) mod 2^32 (plain u32 subtraction — the 1 MHz counter wraps every ~71.6 min); edge_est_k = edge_est_{k-1} + delta_k (esp_timer-space chain). The PI's phase input is the FRACTIONAL part of the accumulated chain (pump wraps (edge_est - boundary) into ±500 ms; whole-second parts cancel against the chained boundary) — hardware-latched end to end.
  * Validity window: a real 1PPS delta sits within ±50 ms of k seconds (k ≤ 60, so a short GPS dropout still measures exactly) — genuine GPS jitter is ns..µs and the quartz error is PI-clamped at ±200 us/s, so the window is ~4 orders generous while rejecting EMI / fix-search squarwave / partial glitches. Rejected sub-half-second deltas KEEP the frame (the next real edge still measures a whole second from the last VALID one — the 200 ms glitch case); anything else (long dropout, glitch-anchored frame, u32 wrap ambiguity) drops it and the next edge re-anchors.
  * esp_timer_get_time() survives ONLY as (a) the chain's one-time anchor and (b) a coarse cross-check: if the reconstruction disagrees with wall time by > 250 ms (far above worst-case ISR latency, below the pump's ±500 ms wrap window) the capture clock is distrusted and that edge falls back to the legacy esp_timer timestamp; the pump logs each distrust event (never from the ISR). The cross-check is load-bearing: it disambiguates u32 wrap aliasing for gaps > 71.6 min that land inside a k-window.
  * Preserved verbatim: PI math (Ki 0.02 / Kp 0.1 / clamps — pps_pi_test still pins it), TICK_LEAD, epoch/boundary re-phase interplay with gps_nmea.c, pull-down config, all public APIs (pps_count now counts VALID edges only — glitches no longer fake it; pps_last_offset_us is the jitter-free edge phase). pps_sim_mark_edge (sim builds have no MCPWM) now also invalidates the capture frame so a stray hardware capture can't mix frames.
- Host shim (fake_idf): NEW driver/mcpwm_cap.h + mcpwm_cap_host.c — pps_time.c registers its real ISR exactly as on target; the shim models the free-running u32 capture counter (advance mod 2^32 = the wraparound model) and tests fire edges with synthetic cap_values. Also new: driver/gpio.h host body (records the pull config), esp_attr.h/esp_rom_sys.h (IRAM_ATTR), freertos/task.h notify-API decls, sdkconfig.h CONFIG_CLOCK_1PPS_TICK_LEAD_MS, esp_err.h ESP_ERROR_CHECK (all mirrored from real IDF v6.1.1).
- Tests: NEW scripts/stress_s20/pps_cap_test.c — compiles the REAL main/pps_time.c and drives the real ISR: 83/83 checks (plain + ASan/UBSan): config pins (1 MHz, prescale 1, pos-edge, IO20, pull-down, secpump spawned); nominal 1 Hz with ISR latencies 0..60 ms → phase pinned to the TRUE edge (unchanged) while the ISR-entry phase moves (the entire point); anchor latency = one-time constant; u32 wrap mid-stream; 200 ms glitch + EMI burst rejected with exact recovery; jittered-but-hardware-consistent deltas (1 s + 40 us) → phase advances by exactly 40 us/edge (the drift signature the PI integrates), latency never shows; 3-s dropout measured exactly (k=3); capture clock inconsistent with wall time → distrust fallback to esp_timer; >71.6-min gap aliasing into the k=30 window caught by the cross-check; 5000-s gap rejected + re-anchored; ±50 ms window edges (+30 ms/-50 ms exact, 820 ms anomaly drops the frame).
- Gates: pps_cap 83/83 (plain + ASan/UBSan), pps_pi 7/7, gps_nmea PASS, stress 11/11 (0 red asserts), goldens 19/19, net 116/116, ws PASS (plain + ASan/UBSan). Pushed + CI watched.
## Session 51 (2026-12-30) — wave 6 docs: p4_v20.html + docs/BRINGUP.md (full pin re-verify)
Doc-only. p4_v19.html copied to p4_v20.html; version markers bumped (HTML header comment, chip line, JS data-model header, verdict H2, THE BUILD leadnote).

- PIN RE-VERIFY (firmware = truth): all 21 firmware-mapped signal rows re-checked vs main/include/sensor_hal.h + bus_client.c (IO1 ALM_SW · IO4/5/6 I2S · IO7 LD6003_EN · IO9 AMP_SD · IO10 WS_DIN · IO11/12/13 INMP · IO14/15 C61 UART4 · IO16/17 I2C0 · IO18/19 UART3 · IO20 PPS · IO21 RADAR_EN · IO26 BL · IO32/33 UART1 · IO45/46 UART2) — pins ALL AGREE, no wiring changes. Found 4 STALE doc facts and fixed them in v20:
  1. GPS UART2 baud: doc said 9600 at 8 sites; firmware is 38400 since session46 (SENSOR_HAL_UART2_BAUD — M10 CFG-UART1-BAUDRATE default; 9600 reads garbage). The session47 commit message claimed this doc sweep but the file was never touched — landed for real now.
  2. IO8: doc still said "VEML7700_INT (optional)" at 13 sites; firmware truth since session45 = NOT WIRED (VEML7700 has NO INT pin — 4 pads). The session45 sweep was also never in the committed file — landed now.
  3. microSD: doc said "SDMMC Card 1 / J11"; firmware (sensor_history.c, session46 P0) = SDMMC SLOT 0, fixed pads D0=39 D1=40 D2=41 D3=42 CMD=44 CLK=43, TF slot [J5] in the vendor-UG pin table — slot-1 language removed (SDMMC_HOST_DEFAULT's slot 1 never mounts this slot).
  4. Board memory: doc said "16MB flash, 16/32MB PSRAM, N16R16/N16R32"; board is the N32R32 (32MB flash + 32MB PSRAM — sdkconfig.p4 ESPTOOLPY_FLASHSIZE_32MB, WORKLOG S18/S43) — fixed at all 3 sites + verdict.
- PPS sections (IO20 row, callout ⑥, GPS plug table, 1PPS leadnote, D3 card) rewritten for the session50 cap_value-delta discipline: group 0 capture timer @ 1 MHz (counts = µs), prescale 1, pos-edge, GPIO-layer pull-down, wrap-safe cap_value DELTAS (±50 ms validity window, glitch rejection, 60 s dropout window), esp_timer = anchor + coarse cross-check only; stale "Arduino core 3.x / IDF 5.x" firmware note corrected to ESP-IDF v6.1.1 driver/mcpwm_cap.h (what pps_time.c actually uses); M10 TP/SAFEBOOT_N shared-pin warning added (1 kΩ — never load low at startup).
- DSI screen section: brief v20 note added — Kconfig DSI panel timing profile choice (portrait_fast default / landscape_doc documented Waveshare timing) for sync artifacts; numbers NOT duplicated (they live in the Kconfig help text on branch dsi-timing-alt until merged).
- OTA text: session49/F4 K_ota_bus enrollment noted (engine generates at pairing, exports over the trusted bus via BUS_T_OTA_BUS_KEY 0x8C, proto v5.1 / BUS_PROTO_VER 0x050A; P4 enrolls via ota_update_enroll_bus_mac — the un-enrollable state is gone).
- Validation (replicating the v18→v19 pattern): embedded <script> extracted (157.5 KB) → node --check OK; HTMLParser tag-balance OK (no unclosed/stray tags); self-contained check OK (zero external src/href refs); stale-string audit (9600 / VEML7700_INT / SDMMC Card 1 / 16MB) clean — only intentional historical mentions remain. One fix during validation: an apostrophe inside a single-quoted JS string (Kconfig option's) broke node --check — rephrased.
- NEW docs/BRINGUP.md: owner's bench guide — flash procedure (IDF v6.1.1 clone, CI's exact idf.py -DSDKCONFIG=sdkconfig.p4 -DSDKCONFIG_DEFAULTS="sdkconfig.p4;sdkconfig.sim" build flash monitor, FUSB port, unplug-brick-during-flash rule, partitions map), honest first-boot expectations (DSI timing-profile escape hatch with the dsi-timing-alt checkout-or-wait-for-merge paths stated, sensors honest-absent, 'D' flag needs GPS lock, fallback epoch until first fix, TF slot/CSV history), pairing status (SoftAP clock-setup-<hex> + §8.5 X25519/6-digit SAS is firmware-ready; the CLI counterpart is NOT built — live_e2e harness path or manual AES1 install today), wake-word template recording at the clock, ALM_SW hard-switch wiring (IO1, closed-to-GND=ON, re-fire slider 5-120 min default 20), L4 offline truth.
- README.md: was a stub — now lists the docs (docs/BRINGUP.md + p4_v20.html current + v15-v19 history).
## Session 52 (2027-01-01) — wave 7: K_ota_bus export ACK + off-hot-path enroll (F4 P2); delivered-row cache churn fix (P2)
Both from the wave-6 hostile audit, orchestrator-verified real.

- FIX 1 — K_ota_bus export had no P4 ack and enrolled on the bus-rx hot path:
  * bus_proto.h: NEW BUS_T_OTA_BUS_KEY_ACK 0x8D (app->engine, appended, no renumbering) — body = first 8 bytes of HMAC-SHA256(K_ota_bus, "ota-bus-ack") (shared inline bus_ota_bus_ack_mac_msg + BUS_OTA_BUS_ACK_LEN, host-testable like the other MAC builders); BUS_PROTO_VER 0x050A -> 0x050B (logical revision only — BUS_VERSION stays 1, additive frame id, no layout change; same convention as 0x8C).
  * Engine (setup_channel.c): the export is now a verified dance. sealed_install (persist-first, unchanged) arms s_kbus {key, expect[8]=HMAC(key,"ota-bus-ack")[0..8)} under s_lock, exports inline (unchanged first-attempt timing) and spawns ota_bus_ack_task: waits OTA_BUS_ACK_TIMEOUT_MS (2 s, 20x100 ms polls), re-exports ONCE on timeout, then settles CONFIRMED/FAILED and wipes the RAM key copy. The watcher carries its dance's GENERATION (arm counter) as the task argument: a stale watcher from an earlier dance (in-process re-pair inside the 2 x 2 s window) exits silently instead of re-exporting or clobbering the newer dance's state — the ASan run of the selftest caught exactly that double-re-export before the guard went in. setup_channel_on_ota_bus_ack (bus_server.c dispatch, feature-guarded) verifies len==8 + byte-exact HMAC; a wrong-key/wrong-size ack is logged and ignored — the timeout retry owns recovery (a stale-key P4 gets overwritten by the re-export). Public accessor setup_channel_ota_bus_export_state() {IDLE/WAITING/CONFIRMED/FAILED}. PSA-HMAC failure degrades honestly: export without arming (logged, state IDLE). The bus rx task NEVER blocks on the ack (it is the thread that would receive it) — s_lock is never held across a blocking call.
  * P4 (bus_client.c + ota_update.c): BUS_T_OTA_BUS_KEY now defers — ota_update_on_bus_key_frame does exact-32 admission + a one-slot pending copy + task notify (same lazy-spawn/no-flash contract as on_stream_frame; the stale "this task never touches flash" comment now covers this case too). The ota task drains it: ota_update_enroll_bus_mac (now returns bool — the NVS commit result) -> ack computed under the key that JUST committed (proof-of-hold, not frame-receipt) -> bus_client_ota_bus_key_ack. Enroll failure surfaces on the pairing panel via setup_channel_ota_enroll_result (setup_channel.c P4 personality derives the panel state: 1 QR / 2 paired / 3 paired-but-enroll-failed; heartbeat no longer blanket-overwrites a standing error); ui_settings_setup_update renders state 3 ("Paired - OTA key enroll failed, re-pair to update").
  * Tests: sas_selftest T9 extended (correct ack -> CONFIRMED, no re-export) + NEW T13 (re-pair: stale-key ack ignored + still WAITING, current-key ack confirms, no re-export) + NEW T14 (no ack -> exactly ONE re-export -> FAILED sticky, late ack ignored) + T12 frame round-trip extended (0x8C 32 B, 0x8D 8 B + msg-builder pin); bus_roundtrip_test section 10 (both frame shapes + builder); ws_selftest p4 stub swapped to ota_update_on_bus_key_frame; ota_stream/ota_epoch version pins -> 0x050B. 45/45 plain + ASan.
- FIX 2 — delivered-row cache dead-byte churn (net_rows.c rc_remember):
  * Defect: an in-place refresh only when the new plaintext fits the old slot; growth appends fresh bytes and the old slot stays dead forever — a row growing every version burned the 24 KiB pool in ~24 versions -> wholesale reset -> full-refetch session, repeating. Plus s_rc_full_logged was shared by the over-cap LOGD and the wrap LOGI (whichever fired first silenced the other).
  * Fix (option i, locking verified first: rc_remember's only callers are the net_task ingest path — single task, no locking needed, and compaction runs OFF the bus-rx path by construction): rc_compact() rewrites live entries to the pool start and fixes indices, invoked ONLY when the pool would otherwise wrap; the wholesale reset survives solely for a LIVE set that genuinely exceeds the pool (logged once, honest full-refetch session). Latches split (s_rc_oversize_logged / s_rc_wrap_logged); NEW monotonic diagnostics net_rows_cache_wrap_count() / net_rows_cache_compact_count() (not cleared by net_rows_cache_reset — tests read deltas).
  * Tests: net_selftest NEW T27 — 24 static rows (12,288 B) + one row growing 24 versions (100..1020 B, total appended 13,440 B > the 24,576 B pool): asserts ZERO wraps, >= 1 compact, the static set still re-emittable (a wrap would have burned it), the grown row's final version cached + ver floor rejects a v1 replay. NEGATIVE-PROVEN: with rc_compact disabled the test fails exactly on the three churn claims. 123/123 plain + ASan.
- Gates: net 123/123, sas 45/45, bus-roundtrip PASS, ws PASS, history PASS, ota-ed25519 PASS, ota-stream PASS (pin 0x050B), goldens 19/19, stress 11/11 (0 red asserts), pps_cap 83/83, pps_pi 7/7, gps_nmea PASS. Residuals: engine-side ack failure is LOGGED + state-FAILED only (no engine UI exists; the P4 panel shows state 3 only for ITS enroll failures — an ack lost twice with a healthy wire leaves both sides provisioned-but-unproven until re-pair, documented in bus_proto.h); compact stays O(pool) once per ~24 growth-versions in net_task (bounded, documented); p4_v20.html not regenerated this session (bus_proto.h + WORKLOG carry the protocol delta).
## Session 53 (2027-01-01/02) — wave-7 tail: s52-test-gaps merged to main, clock-v5 CLI shipped + D1 cron verified live (clock-server), docs freshness pass
Catch-up entry: the Session-52 wave-7 commits, the branch merge, and the clock-server deliverable all postdate the Session 52 entry (which covers only edf258f's two fixes).

- s52-test-gaps branch work (merged to main in 999d17c):
  * d6cc303 — wave-7 hostile audit of the S51 fixes: (F1.1) seen-set decoupled from the 12-alarm cache cap — ALM_SEEN_MAX 64 (§11 cap-12 is per-WRITER discipline; multi-writer manifests legally exceed 12 and the old set overflowed permanently, silently disabling alarm-delete propagation); over-cap delivered ids tracked, a swept slot admits the previously-over-cap alarm (T29); (F1.2) MANIFEST_BAD_VER tri-state — malformed manifest ver degrades to FETCH, never a miss (the old skip path counted misses and could sweep a LIVE alarm after two sessions, the exact P1 the two-miss rule exists to prevent; T28); (F1.3) exponent notation '1e5' no longer parses as ver=1. net 122/122.
  * 4fd182c — T30 compaction pin: miss->deliver->miss restarts the count (a stale missed entry would have swept after a single post-delivery miss). net 125/125.
  * 63e781c — CI fix: net_client.c comment reworded ("*ver_out/*have_ver" tripped -Wcomment under the c61 build's -Werror; both wave-7 CI runs had failed on it; no code change). net 130/130.
  * c27f1fb — test-gap closures: pps_cap 83->135 (k=60 dropout-window bounds on both sides incl. the inclusive 60,050,000 us edge, 500 ms glitch boundary on both sides, 60-250 ms ISR-latency band + new pps_cap_distrust_count() seam — the pump distrust log was dead in every prior test, two edges inside one pump tick with the REAL second_pump_task on a host thread; mutation-proven: MAX_GAP_S 60->59 fails 27 checks); net boot pre-seed test (new clock_row_cache_seen_reset() seam models a P4 reboot; mutation-proven: deleting clock_app.c's pre-seed loop moves the sweep one session earlier); fake_idf nvs_get_blob now models real IDF's NULL-out size probe (was INVALID_SIZE — the two-step restore read never restored anything under the harness); gps_nmea_test prints its real pass count. pps_cap 135/135, net 124/124 on the branch.
  * 999d17c — merged s52-test-gaps into main: net_selftest conflict resolved keeping BOTH T27 (growth churn compacts) and the boot pre-seed renumbered T31. Post-merge gates re-verified on main this session: net 136/136 (plain + ASan/UBSan), pps_cap 135/135.
- clock-server (production worker repo), wave 7: 988dc06 clock-v5 CLI — the operator deliverable, single-file zero-npm-deps scripts/cli/clock-cli.mjs (bootstrap / rewrap / tokens / rekey / snapshot / restore / dump-invite, §8.1-§8.7 §14-§15, + setup = the §8.5 CLI side over SoftAP HTTP: X25519 -> K_setup=HKDF -> pinned 6-digit SAS -> sealed {aes1, auth_clock, wifi?} — the "CLI counterpart not built" caveat from the S51 docs is closed); 557ca9a follow-up keeps a stale CLOCK_CLIENT_CRYPTO checkout graceful. The §14 03:00 UTC D1 backup cron verified LIVE on the deployed worker (the one live-suite gap — production cron triggers cannot be fired on demand).
- Docs freshness pass (this session): this entry; p4_v20.html OTA text refreshed (BUS_PROTO_VER 0x050A -> 0x050B + the 0x8D proof-of-hold ack + P4 pairing-panel state 3; no bus frame table exists in the doc, wiring rows untouched, goldens unaffected — they render the LVGL UI, not this HTML doc); docs/BRINGUP.md pairing section updated to the current setup-channel reality (K_ota_bus acked export + panel state 3 + the shipped CLI; flash commands re-verified identical to .github/workflows/ci.yml; DSI note re-verified — the timing Kconfig still lives only on dsi-timing-alt, unmerged).

## Sessions 54-56 (2027-01-02, waves 8-11) — consolidated catch-up + wave-11 spread
(covers wave-8 status audit, wave-10 repo-wide hostile audit + purge + live E2EE report, wave-11 deploy/research spread; full detail in download/WAVE10_STATE.md + download/E2EE_LIVE_REPORT.md)

- clock main: 55cdc79 p4q QEMU link fix + third CI matrix lane -> 7f77205 S55 wave-10 firmware fixes (P1 seqlock two-writer, P1 NIGHT_SLEEP dead-sensor escape, P2x6, P3x6; gates net 137/137, sas 45/45, pps_cap 135/135, stress 13/13, goldens 19/19, fuzz 53/53, wakeword 6/6).
- clock-server main -> 745490b: CLI rekey survival (invite printed BEFORE migration + rekey --resume), snapshot/restore hygiene, backup.ts pagination (OOM fix), transactional force-wipe, cron failure logging. 74/74 + CLI 24/24. DEPLOYED (d8d8f26d).
- client main -> f023e8c: equal-ver byte-exact rebase disambiguation (reference bug inherited by all writers), K_data copy vs lock() zero-fill race, WS wsGen/pongTimer state-init fix (NaN guard self-closed every socket — caught live in the post-deploy browser pass, pinned by T-app state-literal test), liveness probe + timer hygiene, trimmed UI strings, demo password removed. 170 unit + 63 integration. DEPLOYED (9a5253a8).
- Apps on default branches: clock-app c4b42d5 (429 pacing, V5WritePolicy equal-ver, strict DELETE, first 28 unit tests + CI test lane), trudido 1ab0a99 (byte-exact PUT rule, strict DELETE, typed manifest + 11 tests; 43/43 via pure-Dart port), davx 6baacad (AUTH_CLOCK derivation removed per §3/C5; slash-in-backtick-name CI break fixed), notesnook f5d34a1 (strings) with code fixes in flight.
- trudido CI: un-signable upstream release workflow dropped (9574e94); debug-build.yml is the fork gate.
- LIVE verification: clean conformance 107 PASS/0 FAIL (idle close 610.0s); post-deploy fast run 102 PASS/0 FAIL; interactive browser pass (unlock, alarm CRUD, XSS probe neutralized, localStorage clean); VLM audit 5/5 tabs pass (both nits — todos input inset, raw scroll — debunked by pixel/scroll measurement). E2EE shortfalls enumerated in E2EE_LIVE_REPORT.md.
- cdn.storage-index.workers.dev remains OWNER-ONLY (worker not in the Sh-clock account; verified with the new token via whoami + scripts list). Authoritative wiring doc v20.1 served at client.sh-clock.workers.dev/wiring.

## Session 57 (2027-01-02) — wave-11A: LD6003 owner-example parity re-verification + committed owner-vector frame gate
- Owner's WORKING example located: ld6003_user_example.c at the repo root (session 34's verbatim copy of the owner's upload/main.c; identical md5 48641b1d... in clock/, clock-tests/, clock-live/ worktrees). Re-read in full and re-compared against main/ld6003_frame.c + main/ld6003.c byte-by-byte.
- VERDICT: byte-exact parity, ZERO driver discrepancies — sync 55 AA; vital type 0x30; 1-byte payload-length at [3]; total 4+len+2; checksum big-endian sum16 over every pre-checksum byte; payload [0..5]=dev id, [6]=HR bpm, [7]=breath/min, [8]=presence!=0, [10..11]=dist cm BE; payload<32 ignored; 128-B frame cap with over-length reset; the idx==1 resync edge (0x55 keeps the header alive); mid-frame desync swallowing the next frame (owner's exact semantics, kept verbatim since S34); 115200 8N1; power-on EN low 100 ms -> high -> 1500 ms -> uart_flush_input. Our 3-s silent-gap disconnect tri-state, hr_valid = present && hr>0, and EN-gating honesty remain documented EXTENSIONS (the example has no disconnect detection; its "Presence: NO | HR: --" print is the intent our hr_valid encodes). UART/pin numbers differ only because the boards differ (example: dev-board UART1/17/18/GPIO10; ours: P4 map UART3 IO18/19, EN IO7 — pin-audited vs p4_v19).
- GAP FOUND AND CLOSED: session 34's 10-case functional proof was scratch in /tmp (never committed), and CI had NO functional ld6003 gate at all (only -fsyntax-only in scripts/ld6003_syntax_check.sh + sim-path compile via p4q/c61). NEW scripts/ld6003_gate/ld6003_frame_test.c + run.sh (bus_roundtrip_run.sh shape, plain + ASan/UBSan): 12 case groups transcribing the owner's REAL capture bytes as vectors — dev id B8 5B 07 40 07 78, HR 0x49 (73 BPM), breath 0x0C (12/min), hand-computed checksum constants (03 E2 / 03 E1 / 03 D3 — independent of ld6003_sum16, so an arithmetic regression cannot hide behind a tautology). Pins: offsets/units, absent-person branch, bad-checksum drop, non-0x30-with-valid-checksum consumed silently, payload 31<32 ignored, 0x55-as-second-byte resync, leading-garbage skip, over-length reset + recovery, mid-frame desync swallow + recovery, and builder parity — ld6003_build_vital_frame output memcmp-equal to the owner's capture frame byte-for-byte.
- CI: host-protocol job gains "LD6003 frame codec selftest (real ld6003_frame.c, owner-example vectors)" -> scripts/ld6003_gate/run.sh.
- Gates: ld6003 frame selftest PASS (plain + ASan/UBSan), ld6003 syntax gate PASS (P4 + S3 paths), ci.yml YAML-validated. No product code changed (stress/wakeword/goldens untouched by construction — the only edited files are the new test, its runner, ci.yml, this WORKLOG).

## Session 58 (2027-01-02, wave-11B) — online-research verification: DSI vendor config + GLTF spec fix + doc honesty
Agent researched online repos/docs for MCPWM 1PPS, the Waveshare panel, cgltf/GLTF, u-blox M10 (artifacts: download/wave11_secA/); every finding re-verified against our code before acting.

- MCPWM 1PPS capture: MATCHES (prescale 1, 1 MHz resolution = the official doc example's own choice; our wrap-safe u32 cap-delta chain is stricter than anything found online — dniminenn 11 ns RMS uses the same hardware-latch philosophy).
- display_p4.inc: adopted the Waveshare vendor config VERBATIM from their esp32_p4_platform BSP (CONFIG_BSP_LCD_TYPE_480_800_4_3_INCH_A): 30 MHz DPI clock (~59.9 Hz, was 24 MHz ~57.8 Hz), porches 12/42/42 h + 8/2/60 v (was all-8), 500 Mbps lanes (was 480), and the 39-command ST7701S vendor init array (was empty -> generic espressif fallback with different gamma/power). Their optional I2C power regs (0x95/0x96, warning-tolerated on THEIR board) documented not replicated. GT911 already matched byte-for-byte. CI p4/c61/p4q builds are the compile gate (no local ESP-IDF).
- gltf_wallpaper.c: COLOR_0 now MULTIPLIES baseColorFactor per glTF 2.0 §3.7.2.1 (was replace — documented simplification). Untextured: COLOR_0 x factor x shade; textured: texel x shade x factor x COLOR_0 (col[i0] chain). New wp_clamp01 guards the textured shade (old fac was clamp01'd at extraction; NaN/inf must not reach the fill loop's (int) cast). Dead fac array removed. Fuzz v1_vec4_color reworked: factor [1,.5,1] x COLOR_0 [0,1,.5] -> teal product (shade-invariant g==b, r==0), with pink (VEC4-dropped) and replace-green (pre-S57 semantics) as explicit absent-paint checks. wp fuzz 53/53 PASS (regenerated), goldens 19/19 byte-identical (no-op for shipped assets, as predicted — room.glb carries no COLOR_0).
- gps_nmea.c header: stale "9600 baud" -> 38400 (the M10 SPG 5.x UART1 default the code actually uses).
- docs/BRINGUP.md §2: screen bring-up note updated (vendor timing now on main; dsi-timing-alt stays the alternate-profile branch).
- CANNOT-VERIFY (honest): u-blox M10/UBX-M10050-KB official docs (u-blox site blocks fetches; only F9/M8 reachable), IDF v6.1.1 mcpwm_cap.h exact contents (v5.3 verified), MCPWM capture wrap/overflow docs (silent; our wrap-safe math is sound but uncorroborated), Waveshare RPi overlay sources (timed out; superseded by their P4 BSP).
