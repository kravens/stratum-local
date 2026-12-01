# Stratum Local: Deployment Topologies & Network Architectures

This document shows how to deploy **Stratum Local** and its companion suite (`sl-server`, `sl-router`, `sl-pool`, `sl-tag`, `sl-observer`, `sl-sv1-listener`, `sl-sv1-upstream`, and `sld`). For the complete INI/CLI option reference, see [Comprehensive Configuration Guide](configuration.md).

> [!TIP]
> **Absolute Minimal Setup:** You only need `bitcoin-node -ipcbind=unix` and `sl-server --socket ~/.bitcoin/node.sock` (port `3332`, Open Mode, zero config file required; see [Topology 1](#topology-1-sovereign-solo-mining-bitaxe--esp32--asic)). Every other daemon (`sl-router`, `sl-pool`, `sl-tag`, `sl-observer`, `sl-sv1-listener`, `sl-sv1-upstream`, `sld`) and transport (TLS, multicast, Unix sockets, WebSockets) is strictly optional.

The topologies are grouped by audience:

* **Home / Solo Miners ([Part A, Topologies 1–5](#part-a--home--small-scale-setups)):** Start with **Topology 1** (`sl-server` straight to your personal Bitcoin Core node), add **Topology 2** if you have a stock SV1 space-heater/ASIC, and add **Topologies 3–5** only if you want backup-node failover or public-pool rotation. You can skip everything else.
* **Micro-Pool / Community Pool Operators ([Topology 6](#topology-6-accountless-on-chain-pplns-micro-pool)):** Non-custodial, accountless on-chain PPLNS pooling (`sl-pool`) for friends, family, or co-ops.
* **Farm / Warehouse / Hosting Operators ([Topologies 3–5](#topology-3-multi-node-high-availability-failover) & [Part B, Topologies 7–8](#part-b--scale-out--advanced-architectures)):** Mixed SV1 + Stratum Local fleets, multi-node HA, proportional job-stream rotation, non-custodial facility/hosting fee splits, and auxiliary coinbase commitments.
* **Firmware / Hardware Developers:** Miner wire behavior is identical across every topology below—intermediaries compose transparently. See [Minimal Embedded Profile](embedded-profile.md) and [Translation Reference](translation-reference.md) instead.

---

## Table of Contents
1. [Core Design Principles](#1-core-design-principles)

**Part A — Home & Small-Scale Setups**

2. [Topology 1: Sovereign Solo Mining (Bitaxe / ESP32 / ASIC)](#topology-1-sovereign-solo-mining-bitaxe--esp32--asic) — miners straight to your node.
3. [Topology 2: Stock SV1 ASICs on Your Node](#topology-2-stock-sv1-asics-on-your-node) — add a stock SV1 ASIC (e.g. a space heater).
4. [Topology 3: Multi-Node High-Availability Failover](#topology-3-multi-node-high-availability-failover) — keep mining while your node restarts or reindexes.
5. [Topology 4: Hybrid Failover (Local Node → External SV1 Mining Pools)](#topology-4-hybrid-failover-local-node--external-sv1-mining-pools) — fall back to a public pool.
6. [Topology 5: Proportional Job-Stream Rotation](#topology-5-proportional-job-stream-rotation) — split time between solo and a pool.
7. [Topology 6: Accountless On-Chain PPLNS Micro-Pool](#topology-6-accountless-on-chain-pplns-micro-pool) — mine together with friends and family.

**Part B — Scale-Out & Advanced Architectures**

8. [Topology 7: Enterprise Farm Architecture (Full Suite Integration)](#topology-7-enterprise-farm-architecture-full-suite-integration)
9. [Topology 8: Auxiliary Commitments & Non-Custodial Output Injection (RSK, OTS, BMM, Facility Fees)](#topology-8-auxiliary-commitments--non-custodial-output-injection-rsk-ots-bmm-facility-fees)

---

## 1. Core Design Principles

Stratum Local's companion suite is designed around modularity, zero-copy wire efficiency, and UNIX composition:
* **Separation of Concerns**: The core mining loop (`sl-server`) is decoupled from WebSocket translation, dashboard traffic, failover logic, and multi-upstream routing.
* **Low-Latency UNIX Sockets**: Co-located companion daemons communicate over local UNIX domain sockets (`unix:///run/sl/sl.sock`) with zero loopback TCP network stack overhead.
* **Single-Process Topology Option (`sld`)**: Any multi-component topology below can be deployed either as standalone `sl-*` daemons (for OS process isolation and multi-core `SO_REUSEPORT` scaling) or inside a single `sld` process (`sld --config sld.conf`, see [sld.conf.example](../config/sld.conf.example)) where symbolic upstream references (`upstream = server.node1`) are auto-wired over zero-socket KJ in-memory pipes (`inproc://`).
* **Associative Concatenation**: Coinbase outputs compose deterministically across intermediaries (`V_miner || V_pool || T_up`), allowing leaf miners to hash candidate coinbases that upstream nodes reconstruct without post-PoW modification.
* **Identical Broadcasts**: Search space partitioning occurs via `PrefixSlicer` during registration (`RegisterResponse.sessionExtranonce`), ensuring every miner receives the same byte-identical `MiningJob`, even behind a router or micro-pool.

---

# Part A — Home & Small-Scale Setups

## Topology 1: Sovereign Solo Mining (Bitaxe / ESP32 / ASIC)

The canonical home solo setup. Local miners connect directly to `sl-server`, which interfaces with Bitcoin Core's multiprocess IPC (`interfaces::Mining`). `sl-observer` provides browser dashboards and Prometheus metrics without touching the mining port.

```
 ┌─────────────────────┐             ┌─────────────────────┐             ┌─────────────────────┐
 │  Bitcoin Core Node  │  Cap'n IPC  │  sl-server          │ Framed TCP  │ Autonomous Miners   │
 │  (bitcoin-node)     │ ──────────> │  (Mining Reactor)   │ ──────────> │ (Bitaxe, ESP32,     │
 │  interfaces::Mining │ <────────── │  Port 3332          │ <────────── │  ASIC Controllers)  │
 └─────────────────────┘             └──────────┬──────────┘             └─────────────────────┘
                                                │
                                                │ unix:///run/sl/sl.sock
                                                ▼
                                     ┌─────────────────────┐             ┌─────────────────────┐
                                     │  sl-observer        │   HTTP/WS   │ Web Dashboards /    │
                                     │  Telemetry Gateway  │ ──────────> │ Prometheus Grafana  │
                                     │  Port 8080          │ <────────── │ Scrapers            │
                                     └─────────────────────┘             └─────────────────────┘
```

`payout=...:100%` selects **server-managed payouts** (`unallocatedSats = 0`): the whole block reward goes to your cold-storage address, and the miners need no wallet configuration. Omit `payout` to let each miner set its own payout address instead (miner-managed payouts).

### Configuration (`sl.conf`):
```ini
[server]
listen=tcp://0.0.0.0:3332
listen=unix:///run/sl/sl.sock
ipcsocket=/run/bitcoind/mining.sock
payout=bc1qxxxxxxmycoldstorageaddress...:100%
allowunallocated=0
graffiti=/SovereignSolo/
templateinterval=25.0
feethreshold=50000

[observer]
upstream=unix:///run/sl/sl.sock
listen=tcp://0.0.0.0:8080
```

---

## Topology 2: Stock SV1 ASICs on Your Node

Run stock Stratum V1 ASIC hardware (Antminer S19/S21, Whatsminer, Avalon, or a home space-heater miner) against your self-hosted Bitcoin Core node. `sl-sv1-listener` converts line-delimited JSON-RPC from ASICs into high-efficiency Stratum Local binary streams over a local UNIX socket.

```
 ┌─────────────────────┐             ┌─────────────────────────┐             ┌────────────────────┐
 │  sl-server          │  Cap'n IPC  │ sl-sv1-listener         │  SV1 TCP    │ Stock SV1 ASICs    │
 │  (Core Mining Node) │ ──────────> │ (SV1 Listener)          │ ──────────> │ (Antminer, Avalon, │
 │  UNIX Socket        │ <────────── │ Port 3333               │ <────────── │  Whatsminer)       │
 └─────────────────────┘             └─────────────────────────┘             └────────────────────┘
```

### Configuration (`sl.conf`):
```ini
[server]
listen=unix:///run/sl/sl.sock
ipcsocket=/run/bitcoind/mining.sock
payout=bc1qxxxxxx...:100%

[sv1-listener]
upstream=unix:///run/sl/sl.sock
listen=tcp://0.0.0.0:3333
extranonce2size=4
initial_diff=2048.0
loglevel=info
```

---

## Topology 3: Multi-Node High-Availability Failover

Ensure continuous mining even during node maintenance, reindexing, or network outages. Miners connect to `sl-router` on port `3332`. The router prioritizes a local Bitcoin Core node, failing over seamlessly to a LAN secondary node, and finally to an off-site remote node over native TLS (`stratum-local+tls://` on port `4332`).

```
 ┌──────────────────────┐             ┌────────────────────┐             ┌─────────────────────┐
 │  Downstream Miners   │  Framed TCP │  sl-router         │   Cap'n     │  Primary Node       │
 │  (Bitaxe, ASICs)     │ ──────────> │  (:3332)           │ ──────────> │  (Local UNIX Socket)│
 └──────────────────────┘             └─────────┬──────────┘             └─────────────────────┘
                                                │
                                                │ Priority 2: Secondary LAN Node (TCP)
                                                ├──────────────────────> ┌─────────────────────┐
                                                │                        │  node2.lan:3332     │
                                                │                        └─────────────────────┘
                                                │
                                                │ Priority 3: Offsite Disaster Recovery (TLS)
                                                └──────────────────────> ┌─────────────────────┐
                                                                         │  backup.site:4332   │
                                                                         └─────────────────────┘
```

### Configuration (`sl.conf`):
```ini
[server]
listen=unix:///run/sl/sl.sock
ipcsocket=/run/bitcoind/mining.sock
payout=bc1qxxxxxx...:100%

[router]
# Miners on TCP, local companions (sl-observer) on the UNIX socket
listen=tcp://0.0.0.0:3332
listen=unix:///run/sl/router.sock

# Priority order
upstream=unix:///run/sl/sl.sock
upstream=tcp://node2.lan:3332
upstream=stratum-local+tls://backup.site:4332
```

> [!NOTE]
> Native outbound TLS requires a build with `-DENABLE_TLS=ON` and the `kj-tls` package. Builds without it accept `tls://` endpoints at configuration parse time and fail connection with an explicit `"TLS disabled in this build"` error.

---

## Topology 4: Hybrid Failover (Local Node → External SV1 Mining Pools)

Maintain self-sovereign solo mining as primary, but automatically fail over to external legacy Stratum V1 mining pools (e.g. Braiins Pool, Ocean, CKPool) if the local Bitcoin Core node loses peer connectivity or falls behind on sync.

`sl-sv1-upstream` acts as an upstream client connecting to external SV1 pools and exposes a local Stratum Local endpoint consumed by `sl-router`:

```
 ┌─────────────────────┐             ┌─────────────────────┐             ┌───────────────────────────┐
 │  Downstream Miners  │  Framed TCP │  sl-router          │   Cap'n     │  Local sl-server          │
 │  (Bitaxe, ASICs)    │ ──────────> │  (:3332)            │ ──────────> │  (unix:///run/sl/sl.sock) │
 └─────────────────────┘             └──────────┬──────────┘             └───────────────────────────┘
                                                │
                                                │ Cap'n (Priority 2: Backup Pool)
                                                ▼
                                      ┌────────────────────────┐     SV1     ┌─────────────────────┐
                                      │ sl-sv1-upstream        │ ──────────> │ Braiins Pool        │
                                      │ (Braiins Instance)     │   JSON-RPC  │ (pool.braiins.com)  │
                                      └────────────────────────┘             └─────────────────────┘
                                                │
                                                │ Cap'n (Priority 3: Fallback Pool)
                                                ▼
                                      ┌────────────────────────┐     SV1     ┌─────────────────────┐
                                      │ sl-sv1-upstream        │ ──────────> │ Solo CKPool         │
                                      │ (CKPool Instance)      │   JSON-RPC  │ (solo.ckpool.org)   │
                                      └────────────────────────┘             └─────────────────────┘
```

### Configuration (`sl.conf`):
```ini
# 1. Local Bitcoin Core companion daemon
[server]
listen=unix:///run/sl/sl.sock
ipcsocket=/run/bitcoind/mining.sock
payout=bc1qxxxxxx...:100%

# 2. Upstream Proxy to Primary SV1 Pool
[sv1-upstream]
upstream=stratum+tcp://pool.braiins.com:3333
listen=unix:///run/sl/bridge-braiins.sock
user=myuser.worker1
pass=x

# 3. High-Availability Failover Arbiter
[router]
listen=tcp://0.0.0.0:3332
listen=unix:///run/sl/router.sock

# Priority 1: Local Bitcoin Core solo daemon (0% fee, full sovereignty)
upstream=unix:///run/sl/sl.sock

# Priority 2: Primary SV1 Pool via local bridge socket
upstream=unix:///run/sl/bridge-braiins.sock

# Priority 3: Fallback SV1 Pool (separate bridge instance)
upstream=unix:///run/sl/bridge-ckpool.sock
```

---

## Topology 5: Proportional Job-Stream Rotation

Split your miners' time across multiple targets (for example, solo on your node and a public pool) without reconfiguring any device.

### Proportional Weighted Rotation (e.g. 70% Solo, 30% Pool)
`sl-router` connects to every upstream but makes only one active at a time. A deficit ledger tracks how far each upstream is behind its weighted share of delivered work. The router switches right after an owed upstream delivers a new job, or when a share lands while an owed upstream holds a fresh job; there is no rotation timer. The long-run share of delivered work matches the configured weights exactly, and every client receives the same job at any instant, keeping job delivery multicast-identical:

```ini
[router]
listen=tcp://0.0.0.0:3332
listen=unix:///run/sl/router.sock
upstream=unix:///run/sl/sl.sock weight=70
upstream=unix:///run/sl/bridge-braiins.sock weight=30
```

Shares submitted against a job from the previous upstream still resolve correctly through the virtual job ID, so rotation does not discard work in flight.

### Per-Worker Targets
Miners that need a specific target connect directly to it. A miner pointed at `sl-server` or a pool bridge avoids the router; the router remains useful for shared failover or proportional rotation across all miners.

---

## Topology 6: Accountless On-Chain PPLNS Micro-Pool

*Audience: Community / micro-pool operators pooling hashrate with friends, family, or co-op members. Solo home miners do not need `sl-pool`.*

Coordinate a non-custodial local micro-pool with friends, family, or hosting clients using native Stratum Local primitives. Payouts are calculated on a sliding difficulty window (`window_diff`) and settled directly inside candidate block coinbase outputs.

```
 ┌──────────────────────┐             ┌─────────────────────┐             ┌─────────────────────┐
 │  Local Bitcoin Core  │  Cap'n IPC  │  sl-pool            │ Framed TCP  │ Contributing Miners │
 │  Node (sl-server)    │ ──────────> │  (PPLNS Coordinator)│ ──────────> │ (SubmitShare with   │
 │  UNIX Socket         │ <────────── │  Port 3333          │ <────────── │  minerVouts)        │
 └──────────────────────┘             └─────────────────────┘             └─────────────────────┘
```

### Features:
* **Accountless**: Contributors do not register accounts. Payout `scriptPubKey`s are discovered automatically from `SubmitShare.minerVouts` starting at share #1.
* **Coinbase Output Sorting**: Outputs are arranged deterministically: contributor outputs (sorted descending by reward), pool fee output, upstream node outputs, and BIP 141 SegWit commitment.
* **Dust Conservation**: Contributor slices below 546 satoshis are retained in the window until they cross the dust threshold, and remainders are strictly conserved.

### Configuration (`sl.conf`):
```ini
[server]
listen=unix:///run/sl/sl.sock
ipcsocket=/run/bitcoind/mining.sock
# Omitting payout leaves 100% of the block reward in unallocatedSats for sl-pool

[pool]
upstream=unix:///run/sl/sl.sock
listen=tcp://0.0.0.0:3333
fee=1.0
fee_address=bc1qfeerewardaddressxxxx...
fallback_address=bc1qoperatorcoldstoragexxxx...
accounting=fifo
window_diff=100000.0

[common]
min_diff=16.0
target_interval=10.0
```

---

# Part B — Scale-Out & Advanced Architectures

> [!NOTE]
> **Audience:** Multi-rack farm/warehouse operators, colocation hosts, and pool/bridge developers. Home setups do not need Part B, and miner firmware requires zero changes when placed behind these topologies.

## Topology 7: Enterprise Farm Architecture (Full Suite Integration)

A comprehensive enterprise deployment combining legacy SV1 ASICs, modern Stratum Local miners, multi-node failover, proportional job-stream rotation, and observability:

```
                                  Downstream Mining Fleet
                    ┌──────────────────────────┬────────────────────────┐
                    │ Stock SV1 Miners         │ Stratum Local Miners   │
                    │ (Antminer, Whatsminer)   │ (Bitaxe, ESP32, etc.)  │
                    └────────────┬─────────────┘────────────┬───────────┘
                                 │ JSON-RPC                 │ Framed TCP (:3332)
                                 ▼                          ▼
                    ┌──────────────────────────┐            │
                    │ sl-sv1-listener          │            │
                    │ Port 3333                │            │
                    └────────────┬─────────────┘            │
                                 │ Cap'n                    │
                                 └─────────────┬────────────┘
                                               ▼
                                 ┌────────────────────────┐
                                 │ sl-router              │ (70% Solo / 30% Pool)
                                 └──────┬──────────┬──────┘
                                        │          │
                  70% Job Time         │          │ 30% Job Time
                                        ▼          ▼
             ┌─────────────────────────────┐    ┌─────────────────────────────┐
             │ sl-router                   │    │ sl-sv1-upstream             │
             │ (Mode: Priority)            │    │ (Braiins Pool Upstream)     │
             └──────┬───────────────┬──────┘    └─────────────────────────────┘
                    │               │
       Primary Link │               │ Secondary Backup Link
                    ▼               ▼
       ┌─────────────────────┐   ┌─────────────────────┐
       │  Local Bitcoin Node │   │  Remote Backup Node │
       │  (sl-server)        │   │  (sl-server)        │
       └──────────┬──────────┘   └─────────────────────┘
                  │
                  │ Telemetry Feed
                  ▼
       ┌─────────────────────┐
       │  sl-observer        │
       │  Port 8080          │ ───> Dashboards, REST, & Prometheus
       └─────────────────────┘
```

### Combined Configuration

Shared services use `/etc/sl/sl.conf`. Because both routers use the `[router]` section, each router instance reads a dedicated file.

**Shared services (`/etc/sl/sl.conf`):**

```ini
# --- 1. Shared Tuning ---
[common]
target_interval=10.0
min_diff=4.0
timeout=180
loglevel=info

# --- 2. Core Solo Mining Daemon ---
[server]
listen=unix:///run/sl/sl.sock
ipcsocket=/run/bitcoind/mining.sock
payout=bc1qcoldstorage...:100%
templateinterval=25.0
feethreshold=50000

# --- 3. SV1 Listener ---
[sv1-listener]
upstream=tcp://127.0.0.1:3332
listen=tcp://0.0.0.0:3333
extranonce2size=4
initial_diff=2048.0

# --- 4. SV1 Upstream ---
[sv1-upstream]
upstream=stratum+tcp://pool.braiins.com:3333
listen=unix:///run/sl/bridge-braiins.sock
user=farm_worker.shared
pass=x

# --- 5. Farm Observability Gateway ---
[observer]
upstream=tcp://127.0.0.1:3332
listen=tcp://0.0.0.0:8080
```

**Front-facing weighted router (`/etc/sl/sl-router-front.conf`):**

```ini
[router]
listen=tcp://0.0.0.0:3332
listen=unix:///run/sl/router.sock
upstream=tcp://127.0.0.1:3334 weight=70
upstream=unix:///run/sl/bridge-braiins.sock weight=30
```

**Back-end priority router (`/etc/sl/sl-router-back.conf`):**

```ini
[router]
listen=tcp://127.0.0.1:3334
upstream=unix:///run/sl/sl.sock
upstream=stratum-local+tls://backup-node.example.com:4332
```

---

## Topology 8: Auxiliary Commitments & Non-Custodial Output Injection (RSK, OTS, BMM, Facility Fees)

Because Stratum Local frames coinbase outputs associatively (`TxOut_total = minerVouts || templateVouts`) and the coinbase transaction is Leaf 0 of the block Merkle tree (with `wtxid` fixed to 32 zero bytes under BIP 141), intermediary companion proxies can inject `TxOut`s (such as `OP_RETURN` commitments or non-custodial fee outputs) without recalculating the mempool Merkle tree or executing a single SHA-256 hash.

```
┌──────────────────────┐             ┌─────────────────────┐             ┌────────────────────────┐             ┌─────────────────────┐
│  Bitcoin Core Node   │  Cap'n IPC  │  sl-server          │ Framed TCP  │   Auxiliary Companion  │ Framed TCP  │ Autonomous Miners   │
│  (interfaces::Mining)│ ──────────> │  (Root Daemon)      │ ──────────> │   Proxy (RSK/OTS/Fee)  │ ──────────> │ (Bitaxe/ASIC/SV1)   │
└──────────────────────┘             └─────────────────────┘             └───────────┬────────────┘             └─────────────────────┘
                                                                                     │
                                                                                     │ (e.g. mn_submitWork)
                                                                                     ▼
                                                                        ┌─────────────────────────┐
                                                                        │  Sidechain / Aux Node   │
                                                                        │  (RSK rskj / OTS Node)  │
                                                                        └─────────────────────────┘
```

### Key Operational Invariants
1. **Downstream Job Synthesis (Zero Merkle Recalculation)**:
   The proxy queries the external service (e.g. RSK daemon `rskj` or OpenTimestamps server) for the candidate commitment payload (e.g. 52-byte RSK `OP_RETURN "RSKBLOCK:" <hash>`).
   It prepends the output to `templateVouts`:
   $$\text{templateVouts}_{\text{down}} = V_{\text{aux}} \parallel T_{\text{up}}$$
   $$\text{templateVoutCount}_{\text{down}} = \text{templateVoutCount}_{\text{up}} + 1$$
   $$\text{coinbaseWeightBudget}_{\text{down}} = \text{coinbaseWeightBudget}_{\text{up}} - \text{len}(V_{\text{aux}}) \times 4$$
   `merklePath`, `prevHash`, `unallocatedSats`, and all other fields pass through 100% byte-for-byte unchanged.

2. **Dual-Target Share Routing**:
   * **Sidechain/Aux Target Met**: If a share meets the lower auxiliary target (e.g. RSK block difficulty), the proxy constructs the sidechain block packaging (Bitcoin header + coinbase + `merklePath`) and submits it to the auxiliary daemon (`mn_submitWork`).
   * **Bitcoin Target Met**: If a share meets the Bitcoin network target, the proxy appends $V_{\text{aux}}$ to `minerVouts` when forwarding upstream:
     $$\text{minerVouts}_{\text{up}} = V_{\text{miner}} \parallel V_{\text{aux}}$$
     Because $(V_{\text{miner}} \parallel V_{\text{aux}}) \parallel T_{\text{up}} = V_{\text{miner}} \parallel (V_{\text{aux}} \parallel T_{\text{up}})$, Bitcoin Core verifies and commits the block instantly.

3. **Categorized Application Classes**:
   * **Cryptographic Commitment Proxies (`OP_RETURN` Generators)**: Inject zero-value state commitments into `templateVouts` (governed by `coinbaseWeightBudget` at 0 satoshi cost). This repository includes **`sl-tag`** ([`src/tag/README.md`](../src/tag/README.md)) as a minimal reference injector for static or file-watched `OP_RETURN` payloads; specialized proxies follow the same pattern for **`stratum-rsk-proxy`** (AuxPoW merge mining Rootstock or Syscoin for dual-income without additional electricity), **`stratum-ots-proxy`** (anchoring OpenTimestamps calendar Merkle roots directly in block coinbases with zero mempool fees), **`stratum-bmm-proxy`** (capturing BIP 300/301 Drivechain proposal bids), and **`stratum-da-proxy`** (anchoring L2/ZK-rollup batch state roots).
   * **Monetary Distribution Proxies (Value-Bearing `TxOut` Generators)**: Slice and distribute satoshis directly on-chain within `minerVouts` or `templateVouts` (governed by `unallocatedSats` and dust thresholds). Examples include **`sl-pool`** (autonomous PPLNS micro-pooling directly in candidate templates), **`stratum-fee-proxy`** (atomically deducting hosting or electricity co-op fees upon block solve without custodial accounting), **`stratum-coop-proxy`** (distributing rewards across community co-owners directly in the coinbase), and **`stratum-tax-proxy`** (automatically withholding fiat tax and power reserves on-chain).
   * **Header Governance Proxies (`versionRollingMask` Modulators)**: Soft-fork signaling proxies (**`stratum-voting-proxy`**) that dynamically unmask BIP 8 / BIP 9 version bits, delegating consensus voting to individual ASICs rather than centralized pools.

