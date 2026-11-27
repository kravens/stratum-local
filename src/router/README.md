# Multi-Upstream Stratum Router (`sl-router`)

A multi-upstream router implementing the **Stratum Local** protocol. Typical home uses: keep miners hashing on a backup node or pool while your own node restarts or reindexes, or split time between solo mining and a pool.

---

## Architecture Overview

```
 ┌──────────────────────┐             ┌────────────────────┐             ┌─────────────────────┐
 │  Downstream Miners   │   Cap'n     │   sl-router        │   Cap'n     │  Primary Node       │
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

Weighted mode keeps a deficit ledger per upstream. An accepted share adds its difficulty to the upstream that issued the job, and each upstream is owed work in proportion to its weight. The router switches to an owed upstream right after that upstream delivers a new job, or when a share lands while an owed upstream holds a fresh job that has not been published yet. There is no rotation timer, and a quiet set of miners does not rotate. Skipping already-published jobs means a switch never rebroadcasts work the miners have seen.

### Mid-Session Failover

All sessions share the active upstream's job. When that upstream disconnects, the router selects a healthy upstream, moves all connected miners, and broadcasts its current job without reconnecting. When an inactive upstream disconnects, the active stream is unaffected.

Each session's target difficulty is owned by the router's downstream vardiff. When the miners move between upstreams, the router does not forward the upstream target; vardiff adjusts each miner from its current difficulty.

---

## Share Handling

All routed shares go through one pipeline:

1. Resolve the downstream virtual job ID to `(upstream, real job ID, cached template)`.
2. Validate the miner's payout outputs against the template (`unallocatedSats`).
3. Reconstruct the full extranonce from the upstream prefix, router session prefix, and miner suffix.
4. Evaluate the share hash against the upstream target. Shares below the upstream target are acknowledged locally as `ACCEPTED` without being forwarded.
5. Otherwise rewrite the real job ID, prepend router graffiti (`extra_miner_graffiti`) to `SubmitShare.minerGraffiti` if configured on open templates, and forward the share upstream, tracking it for the response.

---

## Configuration & Command-Line Usage

For all `[router]` INI keys, endpoint schemes (`tcp://`, `unix://`, `stratum-local+tls://`), and CLI flags, see [Comprehensive Configuration Guide — §3.5 Multi-Upstream Router (`sl-router`)](../../docs/configuration.md#35-multi-upstream-router-sl-router).

### Examples:

#### 1. Local Node with Public Backup (Priority):
```bash
./build/sl-router \
  -u tcp://127.0.0.1:3332 \
  -u stratum-local+tls://backup.stratum.example.com:4332 \
  -l tcp://0.0.0.0:3332
```

#### 2. Highest Reward Across Geographically Distributed Nodes:
```bash
./build/sl-router \
  -u tcp://us-node.internal:3332 \
  -u tcp://eu-node.internal:3332 \
  -l tcp://0.0.0.0:3332 \
  --select reward
```

#### 3. 70/30 Weighted Job Rotation Between Solo Node and Shared Pool:
```bash
./build/sl-router \
  -u tcp://127.0.0.1:3332 --weight 70 \
  -u stratum-local+tls://pool.example.com:4332 --weight 30 \
  -l tcp://0.0.0.0:3332
```

#### 4. Centralized Egress Through One Upstream:
```bash
./build/sl-router \
  -u unix:///run/sl/sl.sock \
  -l tcp://0.0.0.0:3332
```
