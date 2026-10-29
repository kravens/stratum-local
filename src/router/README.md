# Multi-Upstream Stratum Router (`stratum-router`)

A unified upstream router for Bitcoin mining fleets implementing the **BIP Stratum Local** protocol. `stratum-router` replaces the former `stratum-failover` and `stratum-splitter` daemons: both handled multiple upstreams, and only their routing policies differed.

---

## Architecture Overview

```
 ┌──────────────────────┐             ┌────────────────────┐             ┌─────────────────────┐
 │  Downstream Miners   │   Cap'n     │   stratum-router   │   Cap'n     │  Primary Node       │
 │  (Bitaxe, ASICs,     │ ──────────> │  (Routing Engine)  │ ──────────> ├─────────────────────┤
 │   Micro-miners)      │ <────────── │                    │ <────────── │  Backup Node        │
 └──────────────────────┘             └────────────────────┘             ├─────────────────────┤
                                                                         │  Pool Upstream      │
                                                                         └─────────────────────┘
```

Miners keep a single persistent downstream connection while the router maintains connections to every upstream. Every downstream job carries a router-local virtual job ID, so shares are always reconstructed against the template they were mined on, including after a mid-session upstream change.

---

## Routing Modes

| Mode | Flag | Description |
| :--- | :--- | :--- |
| **Priority** (default) | `--select priority` | Connects to all upstreams and routes sessions to the highest-priority connected upstream. Switches instantly on disconnect or when a higher-priority upstream reconnects. |
| **Highest Reward** | `--select reward` | Connects to all upstreams and follows the newest block height. On the same tip (`prevHash`), serves the template with the highest `totalSats`. |
| **Weighted** | `upstream=... weight=<n>` | Connects to all upstreams and rotates the active upstream as share work is delivered, in proportion to the configured weights (for example `weight=70` and `weight=30`). Every client receives the same job at any instant, so job delivery stays multicast-identical. Selected automatically when any upstream carries a weight. |

`--select reward` and weights cannot be combined.

Weighted mode uses Bresenham credits over work quanta. Each accepted share contributes its difficulty to a pending work counter. When the counter reaches one quantum, the upstream with the largest credit receives the active job stream and one full round of credit is deducted from it. The long-run ratio of delivered work matches the configured weights exactly. `--rotation-interval <sec>` sets the target duration of one quantum at the fleet's measured hashrate (default: 30s); the schedule itself is driven by delivered work, so a quiet fleet does not rotate.

### Mid-Session Failover

All sessions share the active upstream's job. When that upstream disconnects, the router selects a healthy upstream, moves the whole fleet, and broadcasts its current job without reconnecting. When an inactive upstream disconnects, the active stream is unaffected.

Each session's target difficulty is owned by the router's downstream vardiff. When the fleet moves between upstreams, the router does not forward the upstream target; vardiff adjusts each miner from its current difficulty.

---

## Share Handling

All routed shares go through one pipeline:

1. Resolve the downstream virtual job ID to `(upstream, real job ID, cached template)`.
2. Validate the miner's payout outputs against the template (`unallocatedSats`).
3. Reconstruct the full extranonce from the upstream prefix, router session prefix, and miner suffix.
4. Evaluate the share hash against the upstream target. Shares below the upstream target are acknowledged locally as `ACCEPTED` without being forwarded.
5. Otherwise rewrite the real job ID, prepend router graffiti (`extra_miner_graffiti`) to `SubmitShare.minerGraffiti` if configured on open templates, and forward the share upstream, tracking it for the response.

---

## Endpoint Specifications

`stratum-router` supports both TCP network endpoints and local Unix domain stream sockets:
- `tcp://<host>:<port>` (e.g. `tcp://127.0.0.1:3332`)
- `unix://<path>` (e.g. `unix:///run/bitcoin/stratum-locald.sock`)
- `stratum-local+tls://<host>:<port>` for encrypted upstreams, with optional `?ca=/path/to/ca.crt`

---

## Command-Line Usage

```bash
stratum-router [options]
```

### Options:
- `-c, --config <path>`: Path to configuration file (default search: `./stratum-router.conf`, `~/.stratum-local/stratum-router.conf`, `/etc/stratum-local/stratum-router.conf`, or `[router]` in `stratum-local.conf`).
- `-u, --upstream <uri> [weight=<n>]`: Upstream endpoint in priority order (repeatable). Adding a weight selects weighted mode; `--weight <n>` sets the weight for the preceding `-u`.
- `-l, --listen <uri>`: Downstream miner listening endpoint (default: `tcp://0.0.0.0:3332`).
- `-s, --select <priority|reward>`: Fleet selection mode (default: `priority`).
- `--rotation-interval <sec>`: Weighted-mode work quantum, expressed as seconds of fleet work at the measured hashrate (default: `30`).
- `--graffiti <text>`: Router graffiti text appended to template graffiti on open templates.
- `--magic <hex|dec>`: 4-byte Bitcoin network magic (default: `0xD9B4BEF9`).
- `--user-agent <string>`: Upstream client user agent string.
- `--timeout <sec>`: Client inactivity timeout in seconds (default: `180s`).
- `--loglevel <level>`: Logging verbosity (`trace`, `debug`, `info`, `warn`, `error`, default: `info`).
- `-v, --verbose`: Verbose logging (alias for `--loglevel debug`).
- `-q, --quiet`: Quiet logging (alias for `--loglevel warn`).
- `-h, --help`: Display help and options.

### Examples:

#### 1. Local Node with Public Backup (Priority):
```bash
./build/stratum-router \
  -u tcp://127.0.0.1:3332 \
  -u tcp://backup.stratum.example.com:3332 \
  -l tcp://0.0.0.0:3332
```

#### 2. Highest Reward Across Geographically Distributed Nodes:
```bash
./build/stratum-router \
  -u tcp://us-node.internal:3332 \
  -u tcp://eu-node.internal:3332 \
  --select reward
```

#### 3. 70/30 Weighted Job Rotation Between Solo Node and Shared Pool:
```bash
./build/stratum-router \
  -u tcp://127.0.0.1:3332 --weight 70 \
  -u tcp://pool.example.com:3332 --weight 30 \
  --rotation-interval 30
```

#### 4. Centralized Egress Through One Upstream:
```bash
./build/stratum-router \
  -u unix:///run/stratum-local/stratum.sock \
  -l tcp://0.0.0.0:3332
```
