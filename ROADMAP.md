# AxeForge Roadmap

Ideas and enhancements beyond the current feature set:

1. **Per-Chip V/F Curve Sweep & Persistent Pareto Profile** *(Implemented)*
   - One-click automated voltage/frequency sweep (`POST /api/tuner/sweep`, `GET /api/tuner/profile`) mapping `(freq, mv, ghs, watts, jth, err)` into a persistent NVS Pareto lookup table.

2. **Fleet-Wide Coordinated Power & Thermal Budgeting** *(Implemented)*
   - Share a total watt cap (`fleetw`) and thermal ceiling (`fleetc`) across AxeForge swarm peers, throttling the least-efficient unit first via `swarm::fleet_clock_pct()`.

3. **Local LAN Stratum Multiplexer / Mini-Proxy** *(Implemented)*
   - Optional LAN Stratum V1 mini-proxy on port `3334` (`sproxy`) serving the active upstream pool (V1, V1-TLS, or V2) to up to 4 LAN miners with per-client extranonce prefixing.

4. **Mempool Fee-Alert & Tracked-Pool Block Notifications** *(Implemented)*
   - Discord/Telegram alerts (`NOTIFY_MEMPOOL`, `mpfee`, `mppool`) when recommended fast mempool fees drop below a user threshold or when a tracked pool mines a block.

5. **Fleet-Wide Swarm Actions** *(Implemented)*
   - Broadcast `identify` blink, `preset_eco`/`preset_bal`/`preset_max` profiles, `quiet_on`/`quiet_off`, `restart`, `update`, `sync`, and bulk OTA across online AxeForge peers.

6. **Unified Schedule & Quiet Hours Profile** *(Implemented)*
   - Consolidated Schedule & Quiet Hours card in the web UI sharing `weather::local_time()` and clean tuner/throttle precedence.

7. **Throttle Reason Badge & Full Telemetry** *(Implemented)*
   - Display header throttle reason badge (`QUIET`, `SOLAR`, `HEATER`, `FLEET`) and `throttle_pct` / `solar_export` in MQTT & Prometheus `/api/metrics`.

8. **MQTT HA Re-Announce & Live `/api/solar/test`** *(Implemented)*
   - Re-publish Home Assistant MQTT discovery on IP or Wi-Fi/Ethernet link changes, and `POST /api/solar/test` to test JSON paths on demand.

9. **Regulator Droop Guard & Proportional `chip_off` Scaling** *(Implemented)*
   - Guard `tuner::climb()` against PSU `Bad` / `vout` droop, and zero per-chip `chip_off` offsets while `throttle::pct() < 100`.

10. **Persistent Swarm `http::Session` & Embedded UI Polish** *(Implemented)*
    - Reuse persistent `http::Session` connections for Swarm peers, skip the DTV boot splash on `auto_theme` rebuilds, and add change-guarded LVGL text/bar/chart helpers.

---

### Future Enhancements
11. **Pareto-Optimal Dynamic Throttling**
    - Use `tuner::best_for_watts()` during `Solar`, `Fleet`, and `sched_power_w` throttling to step both voltage and frequency down together for ~15–30% better J/TH under watt caps.
12. **I2C Bus Lockup Recovery**
    - Add a 9-clock SCL recovery sequence in `i2c_bus` on consecutive read failures before `SENSOR_LOSS_S` cuts power.
13. **RX Frame CRC5 Verification (`bm13xx::receive`)**
    - Verify incoming `crc5` on ASIC register/nonce frames and track `rx_crc_err` to prevent noisy UART frames from skewing telemetry or triggering false stalls.
14. **Double-Buffered NVS Blobs & Opportunistic Chip Re-Probing**
    - A/B CRC32 NVS slots for `af_energy` / `vfprof`, plus periodic re-probing of derated chips when ambient temperatures drop.
15. **Swarm Peer Auth Token & Non-Blocking Test Endpoints**
    - Optional fleet `api_token` for `sync` / `bulk OTA` / `actions` on OTP-protected fleets, and non-blocking `solar::test` / `pools::test_connect` off the `httpd` task.
16. **Interactive V/F SVG Chart & `board_*.cpp` / `settings.cpp` Refactors**
    - Plot `vfprof` as an interactive SVG curve in Tuning, consolidate shared `board_*.cpp` boilerplate into `board_common.h`, and convert `settings.cpp` NVS load/save to a descriptor table.
17. **Hardware Task Watchdog & Supply-Sag Ride-Through**
    - Enable `esp_task_wdt` on `monitor`/`jobs`/`results`, add fast 3 s `vin` sag ride-through (`-50 MHz` + hold), and add per-chip delta-T thermal runaway alerts.
18. **`_axeforge._tcp` mDNS Service & Lazy-Sleep Disabled Tasks**
    - Advertise `_axeforge._tcp` for instant Swarm discovery without probing non-miner hosts, and sleep disabled `sproxy`/`mqtt`/`solar` tasks with `ulTaskNotifyTake`.
19. **Compressed `/api/screen.bmp`, OLED Burn-In Shift & Expanded CI Checks**
    - RLE/deflate screen preview (~5–10x smaller) with click-to-navigate, ±1 px OLED burn-in pixel shift, and expanded `api_contract.py` + `check_flasher.py` manifest parity checks.
20. **Smart-Plug Wall Power Cap & Live PSU Efficiency**
    - Optionally enforce `pcap` / `fleetw` against `plug::watts()` (outlet draw) and expose live PSU conversion efficiency (`pin / plug::watts()`).
21. **Per-Client Vardiff & Client Telemetry in LAN Stratum Proxy (`proxy.cpp`)**
    - Auto-adjust difficulty per LAN proxy client (~10–15 s/share) and expose connected client IP, worker, shares, and last-seen age in `/api/status`.
22. **Automatic `voltfloor` Decay / Re-Verify & Thermal-Asymmetry Auto-Derate**
    - Allow aged `voltfloor` entries to re-test when cool so transient PSU glitches don't permanently pin voltage higher, and auto-derate hot outlier chips (`ΔT > 12–15 °C`) via `chip_off` + fan boost before hitting `chipCrit`.
23. **Timed Maintenance Mode (Alert & Tuner Snooze)**
    - One-click 15/30-minute maintenance window in the UI/API that temporarily suppresses fault/pool/dust notifications and pauses `tuner` climb while servicing hardware.
24. **Web UI Reconnecting Indicator, Swarm Drift Highlighting & CSV Export**
    - Show a `"Reconnecting…"` header state when `/api/status` fails during reboot/OTA, highlight Swarm peers on a different firmware version or pool host, and add Swarm table CSV export.
25. **Adaptive `job_ms`, NVS Write-Budget Guard & Prometheus Remote-Write**
    - Scale `job_ms` with pool RTT/stale rate, coalesce/track NVS writes (`nvs_writes_since_boot`), and support periodic Prometheus remote-write / InfluxDB push for NAT/CGNAT setups.
