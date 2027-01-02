# Hardware Bring-Up Guide — WT9932P4-TINY bedside clock (P4 app, N32R32)

Bench guide for the owner's first flash and first power-up. The wiring
truth lives in **`p4_v20.html`** (pin map = firmware map, `main/include/sensor_hal.h`).
Board: **WT9932P4-TINY** (sold as WT9932P4C61-TINY — ESP32-P4 **N32R32**:
32 MB flash + 32 MB PSRAM — plus the ESP32-C61 WiFi 6/BLE 5 link chip).
This guide is honest about what works today and what does not.

---

## 1. Flash procedure

Toolchain: **ESP-IDF v6.1.1** (the exact tag CI uses — clone with submodules):

```bash
git clone --depth 1 --branch v6.1.1 --recurse-submodules --shallow-submodules \
    https://github.com/espressif/esp-idf.git ~/esp/idf
~/esp/idf/install.sh esp32p4
. ~/esp/idf/export.sh
```

Build + flash + monitor from the repo root (this is CI's exact build
invocation from `.github/workflows/ci.yml`, plus `flash monitor`):

```bash
idf.py -B build -DSDKCONFIG=sdkconfig.p4 \
       -DSDKCONFIG_DEFAULTS="sdkconfig.p4;sdkconfig.sim" build flash monitor
```

- Target `esp32p4`, sdkconfig `sdkconfig.p4` — pins the **32 MB flash
  (N32R32), QIO mode**, and the **custom `partitions.csv`**:
  nvs @ 0x11000 · otadata · phy_init · factory 4M @ 0x20000 ·
  ota_0 4M · ota_1 4M · storage 3M (ends 0xF20000 — fits with room to spare).
- The console/flash port is the board's **FUSB (USB-Serial/JTAG)** — plug
  that one into the PC.
- Power discipline during flash sessions: the default rule from the wiring
  doc is **unplug the 5 V brick's RED feed while the PC is attached**
  (backfeed isolation on the J4-1 path is not documented by the vendor).
  In production the clock is never on USB: power enters at J4-1 only.
- The C61 side (the protocol client) is a separate image built from the
  same tree: `idf.py -B build -DSDKCONFIG=sdkconfig.c61
  -DSDKCONFIG_DEFAULTS="sdkconfig.c61;sdkconfig.sim" build` — it flashes
  over the C61's HUSB port with the USB2UART bridge loaded. You do not
  need it for P4 bring-up; the P4 runs fully standalone.

## 2. First-boot expectations (honest)

- **Screen**: the UI needs the Waveshare 4.3-DSI-TOUCH-A panel on the J1
  FFC (contacts down, short un-folded cable). **Since S58 main ships the
  Waveshare vendor timing + init sequence** (esp32_p4_platform BSP,
  480_800_4_3_INCH_A: 30 MHz DPI, porches 12/42/42 h + 8/2/60 v, 500 Mbps
  lanes, the 39-command ST7701S init array — verified against their BSP
  source), replacing the earlier conservative 24 MHz/8-porch values that
  ran ~57.8 Hz. If you see **sync artifacts — white screen, rolling
  image, or blank with the backlight on**, the alternate profiles live on
  the **`dsi-timing-alt` branch** (Kconfig `CLOCK_DSI_TIMING`:
  `portrait_fast` / `landscape_doc`; the GT911 touch transform follows
  automatically) — build from there and switch profiles; both numbers are
  in the Kconfig help text.
- **Sensors self-report missing**: with no SCD30 / LD6003 / LD2450 /
  VEML7700 / GPS attached, the statusbar says so — absent sensors are
  reported honestly, never faked. Only plug parts in per the `p4_v20.html`
  pin rows (I2C0 IO16/17, UART1 IO32/33, UART3 IO18/19, …).
- **GPS / PPS**: with the GPS module attached (UART2 IO45/46 @ **38400
  baud**, 1PPS → IO20 MCPWM capture), the statusbar's **`D` discipline
  flag appears only once the GPS has a fix and valid 1PPS edges** are being
  captured — no GPS, no `D`. Until the first GPS fix (or NTP over WiFi)
  the clock runs on the build-time fallback epoch, i.e. **the displayed
  time is wrong by design until then** — that is the honest behaviour.
- **microSD**: push a card into the internal TF slot (J11 in the UG
  tables; [J5] in the vendor pin table — SDMMC slot 0, fixed pads
  IO39-44). Sensor history lands as daily CSVs on FATFS at `/sdcard`.
  **No card = RAM window only**, reported honestly — nothing blocks.
- **Wake words**: record your own templates at the clock — Settings UI →
  wake-word recording for **"clock on" / "clock off"** (INMP441 mic on
  IO11/12/13). Night voice control needs those templates recorded first.

## 3. Pairing / provisioning (read this before expecting the app flow)

The clock's setup channel (§8.5) is **firmware-ready**: the C61 brings up
a SoftAP **`clock-setup-<hex>`**, the pairing dance is ephemeral X25519 →
HKDF → a **6-digit SAS shown on the clock's screen** for you to compare,
and the sealed AES1 key material is relayed opaquely through the P4 (the
P4 holds no keys in the pairing path). Pairing also provisions OTA: the
engine exports the **K_ota_bus** key to the P4 over the trusted bus
(`BUS_T_OTA_BUS_KEY 0x8C`) and expects a proof-of-hold ack
(`BUS_T_OTA_BUS_KEY_ACK 0x8D`, protocol v5.11) — if the P4-side enroll
fails, the pairing panel shows **state 3, "Paired - OTA key enroll
failed"**: re-pair to restore OTA updates.

**The CLI counterpart has landed** (clock-server repo, `scripts/cli/clock-cli.mjs`,
commit 988dc06): `clock-cli.mjs setup` walks the §8.5 dance over the
SoftAP (X25519 → on-screen SAS compare → sealed install, optionally
carrying WiFi credentials). The operator subcommands around it
(bootstrap / rewrap / tokens / rekey / snapshot / restore) manage the
server side. The older provisioning paths still work:

- the **live-e2e harness path** — `scripts/live_e2e/run.sh` walks the
  real protocol stack against the production worker (S1 invite unlock →
  AES1, S2 provisioning through the product `crypto_engine_setup_install`
  entry), or
- a **manual AES1 install** on the engine side.

The on-clock SoftAP + on-screen SAS flow is implemented and tested at the
firmware level; the CLI above is the working counterpart today, the
phone-app side remains future work.

## 4. Alarm hard switch (ALM_SW)

- Wire a **SPST toggle: one leg to IO1, other leg to GND** —
  **closed to GND = ON** (active-low, internal pull-up; open = OFF).
- While ON, the alarm you linked in settings (**"Hard switch controls
  this alarm"**) re-fires every **hardsw re-fire period** in addition to
  its hh:mm schedule — the slider lives next to it in the settings UI
  (5–120 min, default 20). Flipping the switch OFF stops and resets the
  cycle. A 60-s double-fire guard prevents flapping.

## 5. Offline truth (L4)

The clock is **fully usable with no WiFi at all**: alarms, display,
cached rows, sensors and history all work offline (that is the L4
guarantee — pairing/refresh only needs the network). In night modes the
radios are off by design; the wake word and the WAKE button (IO3) bring
it back.

---

Wiring questions → `p4_v20.html` (J3/J4 pin rows, power budget, callouts).
Anything described there as "NOT WIRED" (e.g. IO8 — the VEML7700 has no
INT pin) means exactly that: leave the pad alone.
