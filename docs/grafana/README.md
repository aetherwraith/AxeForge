# Grafana dashboard

`axeforge.json` shows every AxeForge miner Prometheus reads: hashrate, power (at the wall where a smart plug is set up), temperatures, fans, per-chip hashrate, errors, shares, pool answer times and supply voltage.

1. Let Prometheus read the miners. In `prometheus.yml`:

   ```yaml
   scrape_configs:
     - job_name: axeforge
       metrics_path: /api/metrics
       scrape_interval: 30s
       static_configs:
         - targets: ['192.168.1.20', '192.168.1.21']
   ```

2. In Grafana: **Dashboards → New → Import**, upload `axeforge.json` and pick your Prometheus data source.

The *Miner* list at the top picks one miner or several. `/api/metrics` needs AxeForge 1.7.0 for the wall power and free memory panels; the others work with older versions too.
