# Implementation Plan: `stratum-zmq-proxy`

## 1. Scope & Role in Ecosystem

`stratum-zmq-proxy` is a multi-tenant hashrate proxy, vardiff controller, and protocol gateway for mining fleets.

It acts as an intermediate middleware layer between downstream miners and upstream Stratum-ZMQ block/job providers.

### Migration Model
The operational migration path is top-down:
1. **Node Layer:** Bitcoin Core is upgraded to Stratum-ZMQ (native `-zmqpubminingjob` / `-zmqsubmitsolution` or via `stratum-zmq-bridge`).
2. **Middleware Layer:** Deploy `stratum-zmq-proxy`, which connects exclusively via Stratum-ZMQ upstream.
3. **Miner Layer:** Miners are upgraded to native Stratum-ZMQ or continue using legacy Stratum V1 via the proxy's downstream gateway.

```
                      ┌───────────────────────────────────────────────┐
                      │ UPSTREAM BLOCK PROVIDERS / POOLS              │
                      │ • Native Bitcoin Core (-zmqpubminingjob)      │
                      │ • bitcoind + stratum-zmq-bridge               │
                      │ • Stratum-ZMQ Pool / Proxy Endpoints          │
                      └───────────────────────┬───────────────────────┘
                                              │ Stratum-ZMQ (DEALER / SUB)
                      ┌───────────────────────▼───────────────────────┐
                      │ stratum-zmq-proxy                             │
                      │ • Upstream Multi-Session & Failover           │
                      │ • Multi-Tenant Routing (Hashrate Allocation)  │
                      │ • Downstream Vardiff & Share Filtering        │
                      │ • Hierarchical Extranonce Management          │
                      │ • Downstream Dual Protocol Engine:            │
                      │   - Stratum-ZMQ (Multicast EPGM / ROUTER)     │
                      │   - Stratum V1 (JSON-RPC over TCP)            │
                      │ • Prometheus Metrics & Hot-Reload Config      │
                      └──────────────┬─────────────────┬──────────────┘
                                     │                 │
                  Stratum-ZMQ Stream │                 │ Legacy Stratum V1
                 (Multicast / Unicast│                 │ (JSON-RPC over TCP)
                                     ▼                 ▼
                         ┌─────────────────┐     ┌─────────────────┐
                         │ Modern ASICs &  │     │ Stock ASICs     │
                         │ ESP32 Miners    │     │ (Antminer,      │
                         │ (Stratum-ZMQ)   │     │  Whatsminer)    │
                         └─────────────────┘     └─────────────────┘
```

---

## 2. Core Functional Requirements

### 2.1 Difficulty Decoupling & Share Filtering
* **Downstream Vardiff Engine:** Assigns individual low-difficulty targets to connected ASICs (e.g. diff 16k–64k), adjusting targets every 30–60 seconds based on an exponential moving average (EMA) of share arrival times (aiming for 4–6 shares/minute per miner).
* **In-Band Retargeting:** Emits target adjustments via `next_diff` in Message 0x06 (`ZMQ_TOPIC_ACK`) for ZMQ miners, and `mining.set_difficulty` for Stratum V1 miners.
* **Upstream Filtering:** 
  - Shares satisfying local difficulty but below upstream difficulty are recorded locally (for telemetry/accounting) and **discarded**.
  - Shares satisfying upstream target are forwarded upstream.
  - Shares satisfying network target are immediately forwarded as winning candidate blocks.

### 2.2 Multi-Tenancy & Rented Hashrate Routing
* **Multiple Concurrent Upstream Sessions:** Maintains simultaneous active sessions to different upstream endpoints (e.g. Pool 1 for Client A, Pool 2 for Client B, local node for house hashrate).
* **Downstream Worker Dispatching:**
  - **Port-Based Routing:** e.g., `:5551` routes to Client A, `:5552` routes to Client B.
  - **Prefix-Based Routing:** e.g., worker `clientA.rack1_01` dynamically binds to Client A's upstream session.
  - **Subnet/VLAN-Based Routing:** Source IP ranges map to specific client profiles.
* **Auto-Failover:** If an upstream pool socket disconnects or packet loss exceeds a threshold, the proxy redirects all mapped miners to a configured backup pool in $< 500\ \text{ms}$.

### 2.3 Legacy Stratum V1 Downstream Gateway
* **Full Stratum V1 JSON-RPC Server:** Listens on standard ports (e.g. `:3333`) to accept legacy stock firmware (Whatsminer, Antminer, Avalon).
* **Binary-to-JSON Translation:** Translates upstream Message 0x03 (`zmq_job_packet_t`) into line-delimited `mining.notify` messages without full block deserialization.
* **Coinbase Synthesis:** Pre-calculates `coinb1` and `coinb2` from `coinbase_prefix` and `coinbase_suffix`; reconstructs the complete `coinbase_tx` from the miner's `extranonce2` upon `mining.submit`.

### 2.4 Hierarchical Extranonce Allocation
* **Zero Collision Across Fleets:** Allocates non-overlapping search spaces to downstream miners using prefix masks:
  $$\underbrace{\text{Proxy Prefix}}_{\text{assigned by upstream}} \ \parallel\ \underbrace{\text{Tenant / Rack ID}}_{\text{assigned by proxy}} \ \parallel\ \underbrace{\text{Miner ID}}_{\text{assigned to ASIC}}$$
* **BIP Conformant Extranonce Delegation:** Leverages `extranonce1_mask` (from Message 0x02) when connecting to Stratum-ZMQ upstreams to dynamically receive the proxy prefix, setting `extranonce1_mask = 0xFFFFFFFF` when sub-allocating to downstream leaf miners.

### 2.5 Hardware Line-Rate Job Multicast
* **Elimination of Fan-Out Stagger:** Publishes Message 0x03 jobs and Message 0x04 stale interrupts over Pragmatic General Multicast (`epgm://`) or UDP Multicast (`239.255.x.x`). Switch fabrics duplicate packets in hardware ($< 100\ \mu\text{s}$ farm-wide).
* **Multicast Difficulty Semantics (`share_diff = 0.0`):** Broadcast Message 0x03 jobs emit `share_diff = 0.0` (Stream Retain Mode) so downstream ASICs retain their negotiated in-band vardiff targets (`next_diff`) across template flushes without resetting to a global baseline.

### 2.6 Observability & Hot-Reload Management
* **Prometheus Exporter (`/metrics`):** Emits real-time metrics per worker, per tenant, and per pool (hashrate, accepted/rejected/stale shares, latency, chip errors).
* **Zero-Downtime Hot Reload:** Modifying the TOML configuration profile re-routes hashrate or adds backup pools on-the-fly without disconnecting TCP sockets or triggering miner reboots.

### 2.7 Upstream Policy & Governance: Faithful Inheritance (BIP Section 4.5.6)
* **Architectural Separation:** As an intermediary forwarder and aggregator, the proxy is not a consensus policy authority. Manual dials (such as proxy-level `tx0_policy` or `delegate_bip9_bits`) are excluded to prevent policy mismatch or block rejection with upstream pools.
* **Faithful Inheritance Principles:**
  - **Economic Plane (Local Validation):** The proxy caches `tmpl.coinbase_suffix`. Upon receiving Message 0x05, it executes:
    `memcmp(sub->coinbase_tx + prefix_len + 4 + en2_len, tmpl.coinbase_suffix, tmpl.coinbase_suffix_len) == 0`.
    Tampered shares are dropped locally with 0 overhead on upstream. If upstream provided an empty suffix (solo node template), open miner customization is permitted.
  - **Governance Plane (Transparent Relay):** The proxy distributes `tmpl.version_mask` to downstream miners untouched. Soft-fork voting bits permitted by upstream are inherited directly by hashers without proxy intervention.
  - **Solution Relay:** Solved blocks meeting the upstream target are forwarded directly upstream with `sub->version` and `sub->coinbase_tx` intact.

---

## 3. Modular Software Architecture

```
stratum-zmq-proxy/
├── src/
│   ├── main.c                    # Daemon initialization, CLI flags, signal handling
│   │
│   ├── core/                     # Internal Data Models & Event Bus
│   │   ├── config.c/h            # TOML parser, active profile, hot-reload watcher
│   │   ├── session.c/h           # Worker session state table & extranonce allocator
│   │   ├── template_cache.c/h    # Ring buffer of active candidate jobs & Merkle paths
│   │   └── vardiff.c/h           # EMA-based dynamic difficulty retargeting engine
│   │
│   ├── upstream/                 # Upstream Block / Pool Providers
│   │   ├── upstream_manager.c/h  # Session pool, failover controller, latency tracker
│   │   └── driver_zmq.c/h        # Stratum-ZMQ upstream client (DEALER / SUB)
│   │
│   ├── downstream/               # Downstream Miner Servers
│   │   ├── server_zmq.c/h        # Stratum-ZMQ server (ROUTER / PUB / EPGM Multicast)
│   │   ├── server_sv1.c/h        # Non-blocking epoll Stratum V1 JSON-RPC server
│   │   └── sv1_codec.c/h         # Fast hex-to-binary & coinbase splicing routines
│   │
│   └── telemetry/                # Observability & Management
│       ├── metrics.c/h           # Prometheus metrics exporter (HTTP /metrics)
│       └── logger.c/h            # High-performance structured logging
│
├── config/
│   └── proxy.toml                # Canonical configuration profile template
│
└── tests/
    ├── test_vardiff.c            # Simulation of hashrate fluctuations & convergence
    ├── test_sv1_translation.c    # Verification of ZMQ 0x03 <-> SV1 mining.notify
    ├── test_extranonce.c         # Collision testing across 100k simulated workers
    └── test_proxy_e2e.c          # Proxy end-to-end integration test
```

---

## 4. Key Subsystem Specifications

### 4.1 Upstream Connection Manager (`upstream/`)
* **State Machine:** Tracks upstream status: `DISCONNECTED`, `CONNECTING`, `AUTHENTICATING`, `ACTIVE`, `DEGRADED`, `FAILOVER`.
* **Health Prober:** Monitors round-trip latency (heartbeat PING/PONG) and stale template age. If an upstream target fails to produce a job or acknowledge a share within a configurable timeout (e.g. 5,000 ms), the session enters `FAILOVER` and reroutes downstream work queues.

### 4.2 Downstream Stratum V1 Server (`downstream/server_sv1.c`)
* **Concurrency Model:** Single-process, non-blocking I/O driven by Linux `epoll(7)` (or `kqueue` on BSD). A thread pool handles SHA256 validation of submitted shares, ensuring the network event loop is never blocked by hashing.
* **Zero-Allocation Splicing:** Pre-formats the constant portions of `coinb1` and `coinb2` into static buffers. Splicing an incoming `mining.submit` requires only copying the 4-byte `extranonce2` into the fixed slot, running double-SHA256, and folding the Merkle branch.

### 4.3 Configuration Schema (`proxy.toml`)

```toml
[server]
listen_zmq_unicast   = "tcp://0.0.0.0:5555"
listen_zmq_multicast = "epgm://eth0;239.255.0.1:5556"
listen_stratum_v1    = "0.0.0.0:3333"
metrics_port         = 9100

[vardiff]
target_share_time_sec = 15.0
min_difficulty        = 16384.0
max_difficulty        = 16777216.0
retarget_interval_sec = 30

# Upstream Policy & Governance (Faithful Inheritance - BIP Section 4.5.6)
# Proxies transparently relay version_mask and locally validate tmpl.coinbase_suffix

# Tenant 1: Direct mining against local node
[[tenants]]
name                 = "local_node"
routing_port_zmq     = 5555
routing_port_sv1     = 3333
upstream_primary     = "zmq://127.0.0.1:28334"

# Tenant 2: Hashrate allocated to remote Stratum-ZMQ pool
[[tenants]]
name                 = "tenant_remote_pool"
routing_port_zmq     = 5557
routing_port_sv1     = 3334
worker_prefix_match  = "clientA.*"
upstream_primary     = "zmq://pool-a.mining.internal:28334"
upstream_backup      = "zmq://pool-b.mining.internal:28334"
```

---

## 5. Phased Implementation Roadmap

| Phase | Milestone | Deliverables | Target Timeline |
| :--- | :--- | :--- | :--- |
| **Phase 1** | **Core Vardiff & Share Filtering Engine** | • In-memory template ring buffer<br>• Local vardiff controller (EMA)<br>• Upstream ZMQ DEALER $\leftrightarrow$ Downstream ZMQ ROUTER/PUB<br>• Share filtering (drop low-diff, forward high-diff) | Weeks 1–3 |
| **Phase 2** | **Stratum V1 Legacy Translation Gateway** | • Non-blocking `epoll` JSON-RPC server on port 3333<br>• 0x03 $\rightarrow$ `mining.notify` encoder<br>• `mining.submit` $\rightarrow$ completed coinbase reconstruction $\rightarrow$ 0x05 submitter | Weeks 4–6 |
| **Phase 3** | **Multi-Tenancy & Rented Hashrate Routing** | • Multi-target upstream manager with auto-failover<br>• Virtual port mapping & worker prefix router<br>• Hierarchical extranonce sub-allocator | Weeks 7–9 |
| **Phase 4** | **Industrial Multicast & Observability** | • Pragmatic General Multicast (`epgm://`) and UDP multicast driver<br>• Prometheus HTTP `/metrics` exporter<br>• Official Grafana dashboard template<br>• Dynamic config hot-reload | Weeks 10–12 |
| **Phase 5** | **Field Testing & Production Hardening** | • Load testing against 20,000 simulated workers<br>• Switch-fabric line-rate failover validation<br>• Production release v1.0.0 | Weeks 13–14 |

---

## 6. Success Metrics & Validation Targets

1. **Throughput & Capacity:** Sustained handling of 50,000 connected ASICs on a standard 4-core, 8 GB RAM Linux edge server.
2. **WAN Bandwidth Reduction:** $\ge 98\%$ reduction in share traffic to upstream pools compared to unproxied connections.
3. **Tip Change Latency:** Stale work aborted in $< 100\ \mu\text{s}$ farm-wide via multicast Message 0x04.
4. **Memory Footprint:** $< 120\ \text{MB}$ RSS under full load with 50,000 active worker sessions.
