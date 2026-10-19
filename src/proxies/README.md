# Stratum Local Companion Proxies

This directory contains the modular proxy and gateway components for the **Stratum Local** mining architecture specified in [BIP: Stratum Local](https://git.mutatrum.com/mutatrum/bips/src/branch/stratum-local/bip-stratum-local.md).

Each proxy is cleanly decoupled, independently buildable, and focused on a single responsibility. Because every component uses the canonical `StratumMessage` schema and framing, proxies can be chained seamlessly across complex mining network topologies without translation loss.

---

## Proxy Suite Overview

| Directory | Binary | Role | Description |
| :--- | :--- | :--- | :--- |
| [`sv1/`](sv1/README.md) | `stratum-sv1-proxy` | Translation Bridge | **Bidirectional Stratum V1 Gateway:** Bridges upstream `stratum-local` to legacy SV1 ASICs (Mode A), or upstream SV1 pools to native `stratum-local` miners (Mode B). |
| [`ws/`](ws/README.md) | `stratum-ws-proxy` | Web & Observability | **WebSocket & REST Gateway:** Exposes binary WebSockets (`/ws/capnp`), real-time JSON event streams (`/ws/json`), REST polling (`/job.json`), and Prometheus metrics (`/metrics`). |
| [`failover/`](failover/README.md) | `stratum-failover` | High Availability | **Upstream Template Arbiter:** Monitors multiple upstream daemons or pools with instant failover (Hot Standby, Cold Standby, Race-to-Tip, Highest-Reward). |
| [`splitter/`](splitter/README.md) | `stratum-splitter` | Traffic Management | **Hashrate Splitter & Fleet Router:** Divides incoming fleet hashrate across multiple upstreams by percentage weight or worker identity tags. |

---

## Composable Chaining Architecture

Per Section 2.6 of the BIP specification, Stratum Local proxies compose naturally:

```
  Downstream Mining Hardware (Antminer, Whatsminer, Bitaxe)
                           │
                           ▼ (Stratum V1 or Stratum Local)
                 ┌───────────────────┐
                 │ stratum-sv1-proxy │  (Translates legacy ASICs into Stratum Local)
                 └─────────┬─────────┘
                           │ (Stratum Local TCP)
                           ▼
                 ┌───────────────────┐
                 │ stratum-splitter  │  (Splits hashrate: 80% Solo, 20% Pool)
                 └────┬─────────┬────┘
                      │         │
           (80% Solo) │         │ (20% Pool)
                      ▼         └─────────────────────────┐
            ┌───────────────────┐                         │
            │ stratum-failover  │ (Hot standby arbiter)   │
            └────┬─────────┬────┘                         │
                 │         │                              │
       (Primary) │         │ (Backup)                     │
                 ▼         ▼                              ▼
          ┌─────────────┐ ┌─────────────┐       ┌──────────────────┐
          │ Local Node  │ │ Remote Node │       │ Public Mining    │
          │ (stratum-   │ │ (stratum-   │       │ Pool (Stratum    │
          │  locald)    │ │  locald)    │       │  Local)          │
          └─────────────┘ └─────────────┘       └──────────────────┘
```

Concurrently, `stratum-ws-proxy` can tap into any point along the chain to provide real-time browser monitoring and Prometheus telemetry without affecting mining latency.

---

## Configuration Files

All proxies support Bitcoin Core INI-style configuration files following the standard search hierarchy:
1. Explicit CLI argument: `-c`, `-conf`, `--conf`, or `--config <path>`
2. Dedicated file in current directory: `./<binary-name>.conf`
3. Dedicated file in user directory: `~/.stratum-local/<binary-name>.conf`
4. Dedicated file in system directory: `/etc/stratum-local/<binary-name>.conf`
5. Unified configuration in `stratum-local.conf` under section header `[ws-proxy]`, `[sv1-proxy]`, `[failover]`, or `[splitter]`

Command-line flags always take precedence over configuration file settings. Example configuration files are located in `config/`:
- `config/stratum-ws-proxy.conf.example`
- `config/stratum-sv1-proxy.conf.example`
- `config/stratum-failover.conf.example`
- `config/stratum-splitter.conf.example`
- `config/stratum-local.conf.example` (unified configuration example)
