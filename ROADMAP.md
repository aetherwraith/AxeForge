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
