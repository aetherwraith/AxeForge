# AxeForge Roadmap

Ideas and enhancements beyond the current feature set:

1. **Per-Chip V/F Curve Sweep & Persistent Pareto Profile**
   - One-click automated voltage/frequency sweep mapping each chip's error rate, J/TH, and thermal delta into a persistent lookup table for instant optimal power-cap and schedule jumps.

2. **Fleet-Wide Coordinated Power & Thermal Budgeting**
   - Share a total watt cap across AxeForge swarm peers (for a shared PSU/breaker/solar budget), throttling the least-efficient unit first when total draw or ambient temperature spikes.

3. **Local LAN Stratum Multiplexer / Mini-Proxy**
   - Allow one AxeForge node to hold a single upstream Stratum V1-TLS or V2 connection and serve deduplicated work to other LAN miners.

4. **Mempool Fee-Alert & Tracked-Pool Block Notifications**
   - Discord/Telegram alerts when recommended mempool fees drop below a user threshold or when a tracked pool mines a block.

5. **Fleet-Wide Swarm Actions**
   - Broadcast profile presets, `identify` blink, or staged firmware updates across selected AxeForge peers from one device.

6. **Unified Schedule & Quiet Hours Profile**
   - Consolidate Night Schedule (`sched_*`) and Quiet Hours (`quiet_*`) into a single schedule/throttle profile with shared local time, unified fan/clock limits, and clean UI precedence.

7. **Throttle Reason Badge & Full Telemetry**
   - Show a compact Quiet / Solar / Heater / Price throttle badge on the display header and export `throttle_pct` and `solar_export` to MQTT and Prometheus `/api/metrics`.

8. **MQTT HA Re-Announce & Live `/api/solar/test`**
   - Re-publish Home Assistant MQTT discovery on IP or Wi-Fi/Ethernet link changes, and add a `POST /api/solar/test` endpoint to test JSON paths on demand.

9. **Regulator Droop Guard & Proportional `chip_off` Scaling**
   - Guard `tuner::climb()` against PSU `Bad` / `vout` droop, and zero/scale per-chip `chip_off` offsets while `throttle::pct() < 100`.

10. **Persistent Swarm `http::Session` & Embedded UI Polish**
    - Reuse persistent `http::Session` connections for known AxeForge swarm peers to reduce lwIP socket churn, skip the DTV boot splash on `auto_theme` rebuilds, and add change-guarded LVGL text/bar helpers.
