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
12. **I2C Bus Lockup Recovery** *(Implemented)*
    - Add a 9-clock SCL recovery sequence in `i2c_bus` on consecutive read failures before `SENSOR_LOSS_S` cuts power.
13. **RX Frame CRC5 Verification (`bm13xx::receive`)** *(Implemented)*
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
26. **Indoor Room-Thermostat Heater Mode**
    - Read an indoor room-temperature sensor over LAN JSON (`json_walk`) or MQTT (Shelly H&T, Tasmota, Home Assistant) to hold a target room setpoint + deadband instead of relying only on outdoor weather.
27. **Offline Golden-Nonce ASIC Verification in Self-Test**
    - Dispatch a deterministic synthetic ~50 B header with known valid nonces per chip partition at low difficulty during `selftest` to verify TX, SHA-256 cores, and RX end-to-end without Wi-Fi or a pool.
28. **Stale Chain-Tip & Empty-Block Pool Watchdog**
    - Cross-check each pool's `tmpl.height` against `mempool.mined[0].height` (and sibling pools) plus sustained empty templates (`branches == 0`), temporarily demoting pools stuck on an old block height.
29. **Interactive Home Assistant MQTT Controls & Generic `ntfy`/Webhook Alerts**
    - Publish HA discovery for `number` (`power_cap_w`), `select` (tuning goal), and `button` (`identify`, `retune`) entities for EVCC/HA Energy automation, plus a LAN-friendly `ntfy` / generic webhook alert target in `notify.cpp`.
30. **Acoustic Fan PWM→RPM Calibration, Slew-Rate Limiting & Resonance-Skip Band**
    - One-click 20 s PWM sweep to measure real stall floors and PWM→RPM curves, plus asymmetric fan slew limiting (`+5% / -2%` per s) and configurable resonant-PWM skip bands.
31. **On-Demand I2C Bus Scanner & Live PMBus Fault Decoder (`GET /api/hw/diag`)**
    - Scan the I2C bus, label every ACKed board IC, and decode live PMBus `STATUS_*` registers into plain English in `System` and `/api/support`.
32. **Core-Voltage Load-Line Droop Telemetry & Optional Trim**
    - Track steady-state `core_mv - measured_vout_mv` on high-current PMBus boards to warn of degrading connectors/MOSFETs, with optional bounded load-line trim clamped to `gates::max_mv()`.
33. **Log₂ Share-Difficulty Distribution Histogram**
    - Maintain a compact 16-bucket log₂ histogram of verified ASIC shares on the Pools tab and LCD to visualize solo-mining distribution and catch silent high-difficulty share drops.
34. **Stratum V1 `client.reconnect` & Self-Signed TLS Fingerprint Pinning**
    - Handle pool-initiated `client.reconnect` gracefully and allow per-pool SHA-256 cert pinning for self-signed LAN Stratum-TLS proxies (Datum, local Public-Pool/CKPool).
35. **Pre-Hashed Coinbase Midstate (`work.cpp`)** *(Implemented)*
    - Precompute the SHA-256 midstate of all full 64-byte blocks of `coinb1 + en1` once per template and stream only `(tail, en2, coinb2)` to slash per-job CPU hashing overhead on large OCEAN/multi-output coinbases.
36. **PSU Idle-Voltage & DC Cable-Resistance (`mOhm`) Sensing on TPS546 Boards**
    - Sample `tps546::read_vin()` while `!s_powered` on Bitaxe Gamma/Supra/Hex so `psu::tick()` computes real input cable/connector resistance (`mOhm`) and warns on loose barrel/XT30 connectors before they heat up.
37. **Effective-Hashrate Pool Ranking & Reject-Reason Breakdown (`pools.cpp`)**
    - Classify Stratum V1/V2 rejects (`stale`, `low_diff`, `duplicate`, `job_not_found`, `other`), measure `clean_job -> first_asic_job` dispatch latency, and rank auto-selected pools by effective accepted hashrate (`accepted_work * (1 - stale_rate)`).
38. **Power-Neutral Per-Chip Thermal Balancing (`tuner.cpp`)**
    - On multi-chip boards with per-chip die sensors, shift `+12 MHz` to cool chips and `-12 MHz` from the hottest chip during watch mode to equalize die temperatures across the heatsink and unlock higher total TH/s before hitting the thermal ceiling.
39. **Swarm Subnet-Aware Discovery & Consolidated Rollout UI (`swarm.cpp`, `index.html`)**
    - Read the active netif's actual netmask instead of hardcoding `/24` during Swarm scans, and merge the overlapping Swarm `Miners` and `Bulk actions` cards into one streamlined control panel.
40. **Partitioned Proxy Extranonce Namespace (`work.cpp`, `proxy.cpp`)**
    - Reserve the high nibble of `extranonce2` (`0x00..0x7f` local miner, `0x80..0x83` LAN proxy clients) to guarantee zero nonce overlap even on 2-byte `en2_len` pools, with per-client idle disconnect timeouts.
41. **Hardware ESP32-S3 SHA-256 Accelerator for Job Dispatch & Share Verification**
    - Use `esp_sha_acquire_hardware()` + `esp_sha_dma()` / `mbedtls_sha256` HW acceleration in `work.cpp` to verify shares and build double-SHA256 merkle roots in microseconds off the CPU.
42. **Live Power/Thermal Efficiency Auto-Trim & Hardware Fault Telemetry**
    - Add TPS546 `VOUT_TRIM` load-line compensation, per-ASIC thermal drift tracking, and an on-demand hardware diagnostics view (`GET /api/hw/diag`) with PMBus fault decoding and I2C bus scan.
43. **Web UI Modularization & Build-Time Asset Optimization** *(Partially Implemented: `settings_schema.h` + `cfg_v2` & `netpoller` done in v1.8.0)*
    - Split `main/web/index.html` into source modules (`web/src/*.{html,css,js}`) assembled and safely minified at CMake build time.
44. **Power-Normalized Thermal Resistance (`R_th`, °C/W) & Paste-vs-Dust Diagnostics** *(Implemented: live `rthCw`)*
    - Track live `°C/W` thermal impedance across any wattage to separate thermal-paste pump-out from heatsink dust buildup.
45. **On-Board DC-DC VRM Conversion Efficiency (`pout / pin`) & Phase-Loss Monitor** *(Implemented: `vrmEff`, `vrmLossW`)*
    - Compute real buck efficiency and VRM heat dissipation (`pin - pout`) on PMBus boards to catch a dropped power phase or detached VRM pad early.
46. **Live Nonce-Space Core-Cluster Health Audit & Silicon Binning Card** *(Implemented: 16-bucket `coreMask`)*
    - Track a 16-bucket per-chip nonce-domain bitmap (`nonce >> 28`) to catch silent dead BM13xx core clusters that don't trip HW error counters, and combine with `vfprof` into a shareable Silicon Binning Card.
47. **Thermal-Shock Soft-Start Ramp & Post-Pause Heat-Soak Fan Purge** *(Implemented: 45 s post-pause fan purge)*
    - Opt-in gentle clock ramp (`°C/min` or `W/s`) on Solar/Price/Schedule wake-ups, plus a 45 s post-shutdown fan after-run to prevent PCB heat-soak.
48. **Solo Coinbase Consensus Audit & Tamper-Evident Block-Win Proof Vault (`/api/proofs`)** *(Implemented: Proof Vault)*
    - Persist the last 3 block/all-time-best share proofs (80-byte header hex, difficulty, pool, height, timestamp) in NVS and expose `GET /api/proofs`, plus BIP-34/SegWit commitment consensus checks.
49. **Native Local Bitcoin Core RPC & DATUM Gateway Integration ("Zero-Third-Party Solo Mode")**
    - Poll LAN Bitcoin Core/Knots JSON-RPC and DATUM Gateway directly to verify `prev_hash`/`height`/`nbits` against your own node with zero internet dependency.
50. **Warm Failover Heartbeat Shares & Reward-Spike Auto-Boost**
    - Optional tiny keep-alive job drip (~0.5% hash) to standby failover pools so vardiff stays warm, plus optional auto-`boost` when block rewards or mempool fees spike.
51. **Day-Ahead Look-Ahead Tariff Planner & Home-Battery SOC-Aware Solar Mining**
    - Use cached 24–48 h Energy-Charts slots for "Run Cheapest N Hours/Day", daily cost caps, and 3-tier price scaling (negative price → Auto-Boost), plus battery SOC floor/hysteresis in `solar.cpp`.
52. **Active Smart-Plug Emergency Mains Cutoff & Autonomous Cold-Reboot**
    - Opt-in Shelly/Tasmota relay cutoff if `plug::watts()` stays >15 W after `board::shutdown()` (shorted buck FET breaker) and delayed-on remote cold-reboots.
53. **Swarm Dead-Man Watchdog ("Fleet Sentinel") & Consolidated Daily Fleet Digest**
    - Alert via Discord/Telegram if any Swarm peer goes offline or drops >30% hashrate, and send one unified daily fleet summary.
54. **Zero-Touch Fleet Provisioning: `{host}`/`{board}`/`{mac4}` Worker Templating & Leader-Pull Convergence** *(Implemented: worker templating)*
    - Expand `{host}`, `{board}`, and `{mac4}` in pool usernames so one synced Swarm config yields unique per-miner workers, plus optional `fleet_leader_ip` pull-convergence.
55. **Payout-Hijack Protection: Un-Suppressible Pool-Change Alert & Physical-Button Lock** *(Implemented: pool-change alert)*
    - Always log & alert old→new pool/payout changes with client IP, with an optional physical BOOT-button press confirmation window for pool edits, OTP disable, or unsigned OTA uploads.
