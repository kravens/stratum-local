# Stratum-ZMQ Regtest Ecosystem Integration Test Suite

This environment provides an automated, modular end-to-end regression testing framework for the **Stratum-ZMQ ecosystem**, proving complete interoperability between Bitcoin Core consensus, intermediate aggregation proxies, and Stratum-ZMQ mining infrastructure.

---

## Protocol Architecture: Decoupled Two-Channel Model

Stratum-ZMQ operates over two decoupled transport channels sharing a common binary wire format:

* **Control & Submission Channel (`ZMQ_ROUTER` <-> `ZMQ_DEALER`):** Fully asynchronous, bidirectional request-reply. Handles client registration (`0x01` $\rightarrow$ `0x02`), initial template bootstrapping (`0x03` on `ROUTER`), compact solution/share submissions (`0x04` $\rightarrow$ `0x05`), and dynamic per-worker share target updates (`0x06`).
* **Job Broadcast Channel (`ZMQ_PUB` -> `ZMQ_SUB`):** Unidirectional one-to-many broadcast. Delivers candidate block templates and instant tip invalidations (Message `0x03`) to all subscribers with zero per-client overhead or contention with share submissions.

### Binary Message Catalog (Messages 0x01–0x06)

| Topic | Macro | Message Name | Direction / Socket | Wire Size | Purpose |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `0x01` | `ZMQ_TOPIC_REGISTER` | Worker Registration | Upstream (`DEALER` $\rightarrow$ `ROUTER`) | 144 B | Protocol version negotiation, nominal hashrate hint, worker identity |
| `0x02` | `ZMQ_TOPIC_REGISTER_ACK` | Registration Response | Downstream (`ROUTER` $\rightarrow$ `DEALER`) | 172 B | Negotiated status, assigned session prefix (`assigned_prefix[100]`), server banner |
| `0x03` | `ZMQ_TOPIC_JOB` | Candidate Mining Job | Downstream (`PUB` / `ROUTER`) | $\ge 592$ B | Block header fields, 16 Merkle branches, BIP-34 height, coinbase suffix, `clean_jobs` flag (`0`=stage/refresh, `1`=flush/invalidation) |
| `0x04` | `ZMQ_TOPIC_SUBMIT` | Solution / Share Submit | Upstream (`DEALER` $\rightarrow$ `ROUTER`) | $24 + \text{cb\_len}$ B | Compact header fields (`job_id`, `nonce`, `ntime`, `version`) + completed coinbase tx |
| `0x05` | `ZMQ_TOPIC_ACK` | Share / Solution ACK | Downstream (`ROUTER` $\rightarrow$ `DEALER`) | 12 B | Authoritative status code (`0`=ACCEPTED, `1`=STALE, `2`=LOW_DIFF, `5`=BAD_POW, `6`=BAD_COINBASE, `7`=BAD_VERSION, `8`=BAD_TIME, `9`=INCONCLUSIVE) |
| `0x06` | `ZMQ_TOPIC_TARGET` | Share Target Update | Downstream (`ROUTER` $\rightarrow$ `DEALER`) | 36 B | Authoritative per-worker 256-bit share difficulty target |

---

## Directory & File Layout

```
stratum-zmq-regtest-env/
├── framework/                                  # Shared test primitives
│   ├── constants.py                            # Isolated ports, protocol topics, ACK status codes, loggers
│   ├── wire_codec.py                           # Binary codecs for 0x01–0x06, Merkle folding, Authoritative coinbase assembly
│   ├── btc_node.py                             # bitcoind regtest node lifecycle & JSON-RPC client
│   ├── bridge_proc.py                          # stratum-zmq-bridge daemon manager
│   ├── proxy_proc.py                           # stratum-zmq-proxy daemon manager
│   └── miner_sim.py                            # Simulated ASIC worker with nonce search & DEALER/SUB sockets
│
├── 01_release_bridge_solo.py                   # Topology 1: Stock Bitcoin Core + stratum-zmq-bridge (Solo Mining)
├── 02_adversarial_and_policy_guards.py         # Scenario 2: Policy enforcement, theft protection & reorg resilience
├── 03_dual_port_multicast.py                   # Topology 3: Multicast Streaming & Search Space Partitioning (ROUTER + PUB)
├── 04_periodic_template_refresh.py             # Topology 4: Periodic Template Refreshes & Mempool Updates (clean_jobs = 0)
├── 05_native_bitcoind_solo.py                  # Topology 5: Native Bitcoin Core Direct Mining (Zero-Bridge)
├── 06_proxy_tier_aggregation.py                # Topology 6: Proxy Tier Aggregation & Hierarchical Prefix Allocation
└── run_all_tests.py                            # Master test runner & summary matrix aggregator
```

---

## Test Suites

### 1. Topology 1: Stock Release `bitcoind` + `stratum-zmq-bridge` ([`01_release_bridge_solo.py`](01_release_bridge_solo.py))
* **Target:** Unmodified official Bitcoin Core releases (v26.x, v27.x, v28.x).
* **Focus:** Zero consensus patches required on the full node.
* **Flow:**
  - Spawns isolated `bitcoind -regtest` and matures 101 blocks.
  - Launches [`stratum-zmq-bridge`](../stratum-zmq-bridge/) bridging standard bitcoind JSON-RPC + ZMQ `hashblock` to Stratum-ZMQ.
  - Simulated miner connects DEALER to ROUTER and SUB to PUB.
  - Worker registers (Message `0x01` $\rightarrow$ `0x02`) and receives candidate template (Message `0x03`).
  - Worker searches nonce space, solves regtest block, and submits solution (Message `0x04`).
  - Receives immediate Share ACK (Message `0x05`, status `0` = `ZMQ_ACK_ACCEPTED`).
  - **On-chain consensus acceptance:** Confirms block height advances to 102 and best block hash matches solved block.
  - **Instant stale invalidation:** Verifies Message `0x03` with `clean_jobs = 1` emitted immediately for both miner-solved blocks and external RPC blocks.

### 2. Scenario 2: Adversarial Defenses & Policy Guards ([`02_adversarial_and_policy_guards.py`](02_adversarial_and_policy_guards.py))
* **Focus:** Security enforcement, subsidy theft protection, protocol fuzzing, and reorg resilience.
* **Verifications:**
  1. **Handshake Guard:** Unsupported protocol version (e.g. `99`) rejected with `ZMQ_REG_VERSION_MISMATCH` (status `2`).
  2. **Coinbase Suffix Tampering (Subsidy Theft Attempt):** Rogue miner mutates output scriptPubKey in `coinbase_suffix` to divert block reward. Bridge rejects with `ZMQ_ACK_BAD_COINBASE` (status `6`); block count does not advance.
  3. **Prefix Spoofing:** Rogue worker connects under identity B but submits using Worker A's `assigned_prefix`. Rejected with `ZMQ_ACK_BAD_COINBASE` (status `6`).
  4. **Stale Job Rejection:** Submissions against expired template IDs after a tip change are rejected with `ZMQ_ACK_STALE` (status `1`).
  5. **Wire Fuzzing Resilience:** Daemon handles truncated headers, garbage payloads, and oversized frames gracefully without crashing.
  6. **Chain Reorganization & Rollback:** Simulates tip invalidation via `invalidateblock` and restoration via `reconsiderblock`, verifying node and bridge health across reorgs.
  7. **Consensus Pre-Flight Guards:**
     - **Script {0} Prohibition:** Rejects empty output scriptPubKey (`ZMQ_ACK_BAD_COINBASE` = `6`).
     - **nTime Rollback Guard:** Rejects timestamps older than median time past (`ZMQ_ACK_BAD_TIME` = `8`).
     - **nTime Future Drift Guard:** Rejects timestamps $> \text{now} + 7200\text{s}$ (`ZMQ_ACK_BAD_TIME` = `8`).
     - **BIP 320 Version Mask Guard:** Rejects unauthorized version bits outside the rolling mask (`ZMQ_ACK_BAD_VERSION` = `7`).
     - **Baseline PoW Guard:** Rejects nonces not meeting minimum difficulty (`ZMQ_ACK_BAD_POW` = `5` / `ZMQ_ACK_LOW_DIFF` = `2`).
     - **BIP-34 Height Tampering Guard:** Rejects altered or corrupted height push in scriptSig (`ZMQ_ACK_BAD_COINBASE` = `6`).
     - **Scaffolding Corruption Guard:** Rejects non-zero input prevout or invalid version at offsets 0..40 (`ZMQ_ACK_BAD_COINBASE` = `6`).
     - **Coinbase Length Envelope Guard:** Rejects undersized coinbases $< 60$ bytes (`ZMQ_ACK_BAD_COINBASE` = `6`).
  8. **Positive BIP 320 Overt AsicBoost Verification:** Solves block with legitimate rolled version bits within `version_mask` (`0x20002000`), verifies acceptance (`ZMQ_ACK_ACCEPTED`), and confirms block accepted on-chain with matching header version.
  9. **Open Template Mode (Sovereign Mining):** Validates sovereign miner custom coinbase construction with payout address override, sigops ceiling enforcement ($\le 400$), and subsidy overclaim rejection.

### 3. Topology 3: Multicast Streaming & Search Space Partitioning ([`03_dual_port_multicast.py`](03_dual_port_multicast.py))
* **Target:** Mining farm LANs and high-density deployments.
* **Focus:** Line-rate template distribution and mathematical search space partitioning.
* **Flow:**
  - Bridge launches with ROUTER control (`16555`) and PUB broadcast (`16556`).
  - Multiple concurrent ASIC workers register on ROUTER; bridge assigns distinct, non-overlapping session prefixes (`assigned_prefix`).
  - All workers attach to the shared `ZMQ_PUB` stream and receive the exact same candidate template (Message `0x03`).
  - **Mathematical Disjointness Proof:** Verifies that combining the identical template with unique assigned prefixes yields 100% collision-free coinbase transactions, Merkle roots, and candidate block headers across all workers.
  - Workers mine concurrently without collision; solved block achieves on-chain acceptance.
  - Multicast invalidation (Message `0x03` with `clean_jobs = 1`) delivers simultaneously to all connected subscribers.

### 4. Topology 4: Periodic Template Refreshes & Mempool Updates ([`04_periodic_template_refresh.py`](04_periodic_template_refresh.py))
* **Target:** Continuous mining operations on unchanged tips.
* **Focus:** Non-disruptive template updates and mempool incorporation without unnecessary miner restarts.
* **Flow:**
  - Bridge periodically updates template timestamps (`ntime`) on the same tip, emitting Message `0x03` with `clean_jobs = 0` (soft staging without aborting active work).
  - Injects mempool transaction via RPC and confirms inclusion into subsequent template with `clean_jobs = 0`.
  - Tests native Bitcoin Core `CZMQPublishMiningJobNotifier` periodic refresh (`-zmqpubminingjobinterval`) verifying feature parity between bridge and full node.

### 5. Topology 5: Native Bitcoin Core Direct Mining ([`05_native_bitcoind_solo.py`](05_native_bitcoind_solo.py))
* **Target:** Zero-middleware sovereign mining directly against Bitcoin Core.
* **Focus:** End-to-end direct validation on native bitcoind ZMQ endpoints:
  - `-zmqpubminingjob=tcp://127.0.0.1:28334` (Job broadcast)
  - `-zmqsubmitsolution=tcp://127.0.0.1:28335` (Stateless solution ingestion & registration)
  - `-zmqpubminingjobinterval=5` (Periodic refresh interval)
  - `-mineraddress=<payout_address>`
* **Flow:**
  - Simulated miner registers directly on bitcoind's ROUTER socket (`0x01` $\rightarrow$ `0x02`), verified with Bitcoin Core server banner.
  - Native handshake guard validates unsupported protocol version rejection (`ZMQ_REG_VERSION_MISMATCH` = `2`).
  - Receives candidate block template (Message `0x03`) directly from bitcoind.
  - Solves regtest block and submits compact solution directly via Message `0x04`.
  - Bitcoind validates proof-of-work, reconstructs block, invokes `ProcessNewBlock()`, and replies with Message `0x05` (`ZMQ_ACK_ACCEPTED`).
  - Verifies on-chain block count and tip hash update directly in Bitcoin Core.
  - Validates full suite of native bitcoind pre-flight guards: `BAD_TIME` (8), `BAD_VERSION` (7), Suffix Tampering `BAD_COINBASE` (6), BIP-34 Height Tampering `BAD_COINBASE` (6), Scaffolding Corruption `BAD_COINBASE` (6), Undersized Envelope `BAD_COINBASE` (6), and Unknown Job `STALE` (1).
  - Positive verification: solves and commits block directly on Bitcoin Core using legitimate BIP 320 Overt AsicBoost version bits.

### 6. Topology 6: Proxy Tier Aggregation & Hierarchical Prefix Allocation ([`06_proxy_tier_aggregation.py`](06_proxy_tier_aggregation.py))
* **Target:** Multi-tier datacenter, mining pool, and proxy infrastructure.
* **Focus:** Validating [`stratum-zmq-proxy`](../stratum-zmq-proxy/) as high-performance middleware between upstream nodes/bridges and downstream ASIC fleets.
* **Flow:**
  - Upstream bridge running on ROUTER (`16555`) and PUB (`16556`).
  - `stratum-zmq-proxy` connects upstream via Stratum-ZMQ (`DEALER`/`SUB`), registers, and receives upstream session prefix (14 bytes: `/Stratum-ZMQ/\x01`).
  - Downstream miners connect to proxy's ROUTER port (`17555`).
  - **Hierarchical Prefix Allocation:** Proxy delegates partitioned prefixes:
    $$\text{assigned\_prefix}_{\text{worker}} = \text{assigned\_prefix}_{\text{proxy}} \parallel \text{encode\_varint7}(\text{worker\_id})$$
    yielding 15-byte distinct prefixes (`/Stratum-ZMQ/\x01\x01`, `/Stratum-ZMQ/\x01\x02`, `/Stratum-ZMQ/\x01\x03`).
  - **Mathematical Disjointness:** Verifies collision-free coinbase transactions, txids, and Merkle roots across all downstream workers.
  - Downstream worker solves a block against the template forwarded by the proxy.
  - Worker submits Message `0x04` to the proxy; proxy validates locally, recognizes winning block, relays upstream to the bridge, and replies with Message `0x05` (`ACCEPTED`).
  - Bridge commits block to Bitcoin Core via JSON-RPC, confirmed on-chain at height 102.

### 7. Topology 7: Bitcoin Core Native IPC + Proxy Multicaster ([`07_bitcoind_ipc_proxy_multicast.py`](07_bitcoind_ipc_proxy_multicast.py))
* **Target:** Co-located solo nodes, enterprise edge nodes, and zero-TCP mining host architectures.
* **Focus:** Validating UNIX domain socket (`ipc://`) communication between Bitcoin Core and `stratum-zmq-proxy`, paired with downstream PUB multicast streaming to the ASIC fleet.
* **Flow:**
  - `bitcoind` starts with native Stratum-ZMQ IPC endpoints **only**:
    `-zmqsubmitsolution=ipc:///path/to/submitsolution.ipc`
    `-zmqpubminingjob=ipc:///path/to/pubminingjob.ipc`
    *(Zero TCP mining ports exposed on Bitcoin Core!).*
  - `stratum-zmq-proxy` connects upstream to Bitcoin Core purely over IPC (`--upstream-submit` and `--upstream-job`).
  - Proxy serves as the downstream multicaster: binds ROUTER (`17555`) for registrations/submits, and PUB (`17556`) for 0-copy template streaming.
  - Miners connect DEALER to proxy ROUTER and SUB to proxy PUB stream.
  - Verifies hierarchical prefix delegation, receives job via downstream PUB broadcast, and validates disjoint Merkle roots.
  - Miner solves block, submits solution to proxy over ROUTER.
  - Proxy verifies share, forwards winning block upstream to Bitcoin Core over IPC.
  - Bitcoin Core validates consensus and commits block on-chain at height 102.

---

## Network & Port Allocation Scheme

Isolated port ranges ensure zero conflicts with live mainnet, testnet, or background regtest daemons:

| Component | Port / Path | Interface / Protocol | Usage |
| :--- | :--- | :--- | :--- |
| **Bitcoin Core RPC** | `19443` | HTTP JSON-RPC | Node management & block verification |
| **Bitcoin Core P2P** | `19444` | TCP Bitcoin P2P | Regtest peer network |
| **Bitcoin Core ZMQ hashblock** | `29332` | `ZMQ_PUB` | Bridge tip notification hook |
| **Bridge ROUTER Control** | `16555` | `ZMQ_ROUTER` | Worker registration & solution submission |
| **Bridge PUB Broadcast** | `16556` | `ZMQ_PUB` | Candidate template & invalidation streaming |
| **Native Bitcoin Core PUB** | `28334` | `ZMQ_PUB` | `-zmqpubminingjob` endpoint |
| **Native Bitcoin Core ROUTER**| `28335` | `ZMQ_ROUTER` | `-zmqsubmitsolution` endpoint |
| **Native Bitcoin Core IPC** | `*.ipc` | UNIX Domain Sockets | Zero-copy kernel IPC mining endpoints |
| **Proxy ROUTER Control** | `17555` | `ZMQ_ROUTER` | Downstream Stratum-ZMQ client endpoint |
| **Proxy PUB Broadcast** | `17556` | `ZMQ_PUB` | Downstream multicast/PUB streaming endpoint |
| **Proxy Stratum V1 (SV1)** | `17333` | TCP JSON-RPC | Downstream legacy ASIC client gateway |

---

## Running the Tests

### Master Runner (All 7 Suites)
```bash
python3 /home/mutatrum/workspace-mut/stratum-zmq-regtest-env/run_all_tests.py
```

### Individual Suites
```bash
# Topology 1: Stock Bitcoin Core + Bridge Solo Mining
python3 /home/mutatrum/workspace-mut/stratum-zmq-regtest-env/01_release_bridge_solo.py

# Scenario 2: Adversarial Security & Policy Guards
python3 /home/mutatrum/workspace-mut/stratum-zmq-regtest-env/02_adversarial_and_policy_guards.py

# Topology 3: Multicast Streaming & Search Space Partitioning
python3 /home/mutatrum/workspace-mut/stratum-zmq-regtest-env/03_dual_port_multicast.py

# Topology 4: Periodic Template Refreshes & Mempool Updates
python3 /home/mutatrum/workspace-mut/stratum-zmq-regtest-env/04_periodic_template_refresh.py

# Topology 5: Native Bitcoin Core Direct Mining (Zero-Bridge)
python3 /home/mutatrum/workspace-mut/stratum-zmq-regtest-env/05_native_bitcoind_solo.py

# Topology 6: Proxy Tier Aggregation (stratum-zmq-proxy)
python3 /home/mutatrum/workspace-mut/stratum-zmq-regtest-env/06_proxy_tier_aggregation.py

# Topology 7: Bitcoin Core Native IPC + Proxy Multicaster
python3 /home/mutatrum/workspace-mut/stratum-zmq-regtest-env/07_bitcoind_ipc_proxy_multicast.py
```
