# Stratum Failover & Template Arbiter (`stratum-failover`)

A high-availability upstream failover arbiter and template multiplexer for Bitcoin mining fleets implementing the **BIP Stratum Local** protocol.

---

## Architecture Overview

```
 ┌──────────────────────┐             ┌────────────────────┐             ┌─────────────────────┐
 │  Downstream Miners   │   Cap'n     │  stratum-failover  │   Cap'n     │  Primary Node       │
 │  (Bitaxe, ASICs,     │ ──────────> │  (Arbiter Engine)  │ ──────────> │  (e.g. Local Node)  │
 │   Micro-miners)      │ <────────── │                    │ <────────── ├─────────────────────┤
 └──────────────────────┘             └────────────────────┘             │  Secondary Node     │
                                                                         │  (e.g. Remote Pool) │
                                                                         └─────────────────────┘
```

`stratum-failover` provides zero-downtime resilience for local mining hardware. Downstream miners maintain a single persistent connection to `stratum-failover`, while the arbiter monitors upstream node health, automatically switching active templates and routing shares according to user-selected failover policies.

---

## Arbitration Policies

| Policy | Flag | Description |
| :--- | :--- | :--- |
| **Hot Standby** (Default) | `-p hot` | Maintains active connections and state with all configured upstreams simultaneously. Seamlessly fails over to the next priority upstream with zero reconnection delay upon primary failure. |
| **Cold Standby** | `-p cold` | Only maintains an open connection to the primary upstream. Connects to secondary and tertiary upstreams on-demand when the active link fails. |
| **Highest Reward** | `-p highest-reward` | Monitors block template notifications from all upstreams concurrently. Immediately follows whichever node reports a new block height first, and compares candidate block rewards (`totalSats`) on the matching `prevHash` to serve the highest-paying template. |

---

## Endpoint Specifications

`stratum-failover` supports both TCP network endpoints and high-speed local Unix domain stream sockets:
- `tcp://<host>:<port>` (e.g. `tcp://127.0.0.1:3332` or `tcp://backup-pool.org:3332`)
- `unix://<path>` (e.g. `unix:///run/bitcoin/stratum-locald.sock`)

---

## Command-Line Usage

```bash
stratum-failover [options]
```

### Options:
- `-c, --config <path>`: Path to configuration file (default search: `./stratum-failover.conf`, `~/.stratum-local/stratum-failover.conf`, `/etc/stratum-local/stratum-failover.conf`, or `[failover]` in `stratum-local.conf`).
- `-u, --upstream <uri>`: Upstream endpoint (can be specified multiple times in priority order).
- `-l, --listen <uri>`: Downstream miner listening endpoint (default: `tcp://0.0.0.0:3332`).
- `-p, --policy <policy>`: Arbitration policy: `hot`, `cold`, or `highest-reward` (default: `hot`).
- `--magic <hex|dec>`: 4-byte Bitcoin network magic (default: `0xD9B4BEF9`).
- `--user-agent <string>`: Upstream client user agent string.
- `--timeout <sec>`: Client inactivity timeout in seconds (default: `180s`).
- `--loglevel <level>`: Logging verbosity (`trace`, `debug`, `info`, `warn`, `error`, default: `info`).
- `-v, --verbose`: Verbose logging (alias for `--loglevel debug`).
- `-q, --quiet`: Quiet logging (alias for `--loglevel warn`).
- `-h, --help`: Display help and options.

### Examples:

#### 1. Local Node with Public Backup (Hot Standby):
Connects to a primary local `stratum-locald` and a secondary backup server with instant failover:
```bash
./build/stratum-failover \
  -u tcp://127.0.0.1:3332 \
  -u tcp://backup.stratum.example.com:3332 \
  -l tcp://0.0.0.0:3332 \
  -p hot
```

#### 2. Highest Reward & Tip Race Across Geographically Distributed Nodes:
Routes work from whichever node receives the latest block height first, and selects the highest-fee template on the active tip:
```bash
./build/stratum-failover \
  -u tcp://us-node.internal:3332 \
  -u tcp://eu-node.internal:3332 \
  -l tcp://0.0.0.0:3332 \
  -p highest-reward
```
