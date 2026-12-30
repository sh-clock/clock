# Bedside clock — ESP32-P4 (WT9932P4-TINY, N32R32) + ESP32-C61

Generated project files. Firmware in `main/`, host harnesses in `scripts/`,
CI in `.github/workflows/ci.yml`, session history in `WORKLOG.md`.

## Documentation

- **`docs/BRINGUP.md`** — hardware bring-up guide: flash procedure
  (ESP-IDF v6.1.1, `sdkconfig.p4`), first-boot expectations, pairing
  status, alarm hard switch, offline (L4) behaviour.
- **`p4_v20.html`** — CURRENT wiring / simulation / feasibility doc
  (single self-contained HTML; v20: PPS cap_value-delta hardware
  timestamping, GPS NMEA 38400, IO8 not wired, SDMMC slot 0, N32R32
  32 MB + 32 MB, DSI timing-profile note, K_ota_bus OTA enrollment).
- Prior wiring-doc versions: `p4_v15.html` … `p4_v19.html` (history;
  `p4_v19.html` is the immediately previous release).
