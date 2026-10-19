# Stratum Local Regtest Ecosystem Integration Test Suite

This environment provides an automated, modular end-to-end regression testing framework for **Stratum Local**, proving complete interoperability between Bitcoin Core consensus (via native Cap'n Proto IPC `interfaces::Mining`), companion daemons (`stratum-locald`), intermediate proxies, and mining clients.

---

## Directory & File Layout

```
tests/regtest/
├── framework/                                  # Shared test primitives
│   ├── btc_node.py                             # bitcoind regtest node lifecycle & JSON-RPC client
│   ├── constants.py                            # Isolated ports, ACK status codes, loggers
│   ├── miner_sim.py                            # Simulated ASIC worker with nonce search
│   ├── proxy_proc.py                           # stratum-local proxy daemon manager
│   ├── stratum_locald_proc.py                  # stratum-locald daemon manager
│   ├── tcp_client.py                           # Direct framed TCP test client
│   ├── ws_client.py                            # WebSocket test client
│   └── ws_proxy_proc.py                        # stratum-ws-proxy daemon manager
│
├── 01_solo_mining_regtest.py                   # Test 1: Solo Mining Regtest Verification (Bitcoin Core IPC + stratum-locald)
├── 02_adversarial_and_policy_guards.py         # Test 2: Adversarial defenses, consensus pre-validation & policy boundaries
├── 03_vardiff_retargeting.py                   # Test 3: Dynamic vardiff retargeting & BIP Section 8 compliance
├── 04_periodic_template_refresh.py             # Test 4: Periodic template refreshes & mempool updates
├── 05_json_observability_regtest.py            # Test 5: Companion HTTP REST & JSON observability stream
├── 06_inconclusive_handling_regtest.py         # Test 6: Inconclusive IPC & non-blocking ACK verification
├── 07_multicast_partitioning.py                # Test 7: Multicast streaming & search-space partitioning
├── 08_proxy_tier_aggregation.py                # Test 8: Proxy tier aggregation & hierarchical prefix allocation
├── 09_ipc_proxy_multicast.py                   # Test 9: Bitcoin Core native IPC + proxy multicaster
└── run_all_regtest.py                          # Master test runner
```

---

## Test Suites

### 1. Test 1: Solo Mining Regtest Verification ([`01_solo_mining_regtest.py`](01_solo_mining_regtest.py))
* **Target:** Unmodified official Bitcoin Core releases with native multiprocess IPC (`interfaces::Mining`).
* **Focus:** Zero consensus patches required on the full node.
* **Flow:**
  - Spawns isolated `bitcoind -regtest` and matures 101 blocks.
  - Launches `stratum-locald` connecting to Bitcoin Core over native Cap'n Proto domain socket IPC.
  - Simulated miner connects over Direct Framed TCP (`13332`).
  - Worker registers (`RegisterRequest` $\rightarrow$ `RegisterResponse`) and receives candidate template (`MiningJob`).
  - Worker searches nonce space, solves regtest block, and submits solution (`SubmitShare`).
  - Receives immediate Share ACK (`ShareResponse`, status `accepted`).
  - **On-chain consensus acceptance:** Confirms block height advances to 102 and best block hash matches solved block.
  - **Instant stale invalidation:** Verifies new `MiningJob` emitted immediately for both miner-solved blocks and external RPC blocks.

### 2. Scenario 2: Adversarial Defenses & Policy Guards ([`02_adversarial_and_policy_guards.py`](02_adversarial_and_policy_guards.py))
* **Focus:** Security enforcement, subsidy theft protection, protocol fuzzing, and reorg resilience.
* **Verifications:**
  1. **Concurrent Miners & Prefix Allocation:** Validates unique non-overlapping extranonce prefix allocation.
  2. **ScriptSig Length Ceiling Guard:** Rejects scriptSig $> 100$ bytes with `INVALID_COINBASE`.
  3. **BIP 320 Version Mask Guard:** Rejects unauthorized version bits outside the rolling mask (`INVALID_VERSION`).
  4. **nTime Rollback & Drift Guard:** Rejects timestamps older than median time past or drifted $> 7200\text{s}$ into the future (`INVALID_TIME`).
  5. **Script {0} Prohibition:** Rejects empty output scriptPubKey (`INVALID_COINBASE`).
  6. **Reward Overclaim Guard:** Rejects payouts exceeding unallocated sats (`INVALID_COINBASE`).
  7. **Baseline PoW Guard:** Rejects nonces not meeting minimum difficulty (`LOW_DIFFICULTY`).
  8. **Stale Job Rejection:** Submissions against expired template IDs after a tip change are rejected with `STALE_SHARE`.
  9. **Positive BIP 320 Overt AsicBoost Verification:** Solves block with legitimate rolled version bits within `versionRollingMask`, verifies acceptance, and confirms block accepted on-chain.
  10. **Autonomous Miner Custom Payout:** Validates autonomous miner custom coinbase construction with payout address override.

### 3. Scenario 3: Dynamic Vardiff Retargeting ([`03_vardiff_retargeting.py`](03_vardiff_retargeting.py))
* **Focus:** Dynamic share difficulty adjustments and BIP Section 8 compliance.
* **Verifications:**
  1. **Worker Registration:** Nominal hashrate hints initialize appropriate starting difficulty (e.g. Bitaxe Ultra 500 GH/s).
  2. **Dynamic Retarget Step-Up:** Rapid share submissions trigger server-side `SetTarget` frames.
  3. **Client Target Updating:** Worker updates comparison target upon receipt of `SetTarget`.
  4. **BIP Section 8 Grace Period:** Verifies that shares meeting the old target during propagation (up to 30 seconds) are accepted.
  5. **Solution Relay:** Winning block relayed and connected on-chain under retargeted difficulty.

### 4. Topology 4: Periodic Template Refreshes & Mempool Updates ([`04_periodic_template_refresh.py`](04_periodic_template_refresh.py))
* **Focus:** Non-disruptive template updates and mempool incorporation without unnecessary miner restarts.
* **Flow:**
  - Bridge periodically updates template timestamps (`ntime`) on the same tip, emitting refreshed jobs without aborting active work.
  - Injects mempool transaction via RPC and confirms inclusion into subsequent template.

### 5. Topology 5: Companion HTTP REST & JSON Observability Stream ([`05_json_observability_regtest.py`](05_json_observability_regtest.py))
* **Focus:** Web observability, telemetry endpoints, and CSWSH origin security.
* **Flow:**
  - Starts `stratum-locald` with companion HTTP & WebSockets enabled.
  - Verifies HTTP REST endpoints: `GET /` (status JSON), `GET /metrics` (Prometheus), `GET /job.json` (annotated template with `_meta`).
  - Validates CSWSH allowed origin policy and rejection of untrusted third-party origins.

### 6. Topology 6: Inconclusive IPC & Non-Blocking ACK Verification ([`06_inconclusive_handling_regtest.py`](06_inconclusive_handling_regtest.py))
* **Focus:** Inconclusive Bitcoin Core IPC handling and non-blocking responses.
* **Flow:**
  - Non-blocking Client ACK: Shares meeting network target immediately return `ShareResponse(status = accepted, blockFound = true)` without waiting synchronously on bitcoind.
  - Solution Relay: Solutions in the active solution queue are relayed to Bitcoin Core and mined on-chain.
  - Definitive Error Caching: Deterministic invalid coinbases (e.g. overclaim) are cached as `INVALID` and rejected immediately without poisoning subsequent templates.

### 7. Topology 7: Multicast Streaming & Search Space Partitioning ([`07_multicast_partitioning.py`](07_multicast_partitioning.py))
* **Target:** Mining farm LANs and high-density deployments.
* **Focus:** Line-rate template distribution and mathematical search space partitioning.
* **Flow:**
  - Multiple concurrent ASIC workers register and receive distinct, non-overlapping session prefixes.
  - All workers attach to the shared multicast stream and receive the exact same candidate template.
  - Mathematical Disjointness Proof: Verifies that combining the identical template with unique assigned prefixes yields 100% collision-free coinbase transactions, Merkle roots, and candidate block headers across all workers.

### 8. Topology 8: Proxy Tier Aggregation & Hierarchical Prefix Allocation ([`08_proxy_tier_aggregation.py`](08_proxy_tier_aggregation.py))
* **Target:** Multi-tier datacenter, mining pool, and proxy infrastructure.
* **Focus:** Validating intermediate proxies as high-performance middleware between upstream nodes and downstream ASIC fleets.
* **Flow:**
  - Proxy connects upstream, registers, and receives upstream session prefix.
  - Downstream miners connect to proxy; proxy delegates hierarchically partitioned prefixes.
  - Downstream worker solves a block against the template forwarded by the proxy.
  - Proxy performs local validation and relays winning block upstream.
  - On-chain consensus confirmation in Bitcoin Core.

### 9. Topology 9: Bitcoin Core Native IPC + Proxy Multicaster ([`09_ipc_proxy_multicast.py`](09_ipc_proxy_multicast.py))
* **Target:** Co-located solo nodes, enterprise edge nodes, and zero-TCP mining host architectures.
* **Focus:** Validating UNIX domain socket IPC communication between Bitcoin Core and intermediate proxy, paired with downstream multicast template streaming to the ASIC fleet.

---

## Network & Port Allocation Scheme

Isolated port ranges ensure zero conflicts with live mainnet, testnet, or background regtest daemons:

| Component | Port / Path | Interface / Protocol | Usage |
| :--- | :--- | :--- | :--- |
| **Bitcoin Core RPC** | `19443` | HTTP JSON-RPC | Node management & block verification |
| **Bitcoin Core P2P** | `19444` | TCP Bitcoin P2P | Regtest peer network |
| **Bitcoin Core IPC** | `mining.sock` | UNIX Domain Socket | Native `interfaces::Mining` Cap'n Proto IPC |
| **stratum-locald TCP** | `13332` | Framed TCP | Primary Stratum Local client port (regtest) |
| **stratum-locald HTTP/WS** | `18080` | HTTP / WebSocket | Companion observability & JSON mining stream |
| **Proxy ROUTER / Control** | `17555` | TCP / Socket | Downstream client registration & submit endpoint |
| **Proxy Multicast / PUB** | `17556` | UDP / Stream | Downstream candidate template streaming endpoint |
| **Legacy SV1 Gateway** | `17333` | TCP JSON-RPC | Downstream legacy ASIC client gateway |

---

## Running the Tests

### Master Runner
```bash
python3 tests/regtest/run_all_regtest.py
```

### Individual Suites
```bash
# Test 1: Stock Bitcoin Core + stratum-locald Solo Mining
python3 tests/regtest/01_solo_mining_regtest.py

# Scenario 2: Adversarial Security & Policy Guards
python3 tests/regtest/02_adversarial_and_policy_guards.py

# Scenario 3: Dynamic Vardiff Retargeting
python3 tests/regtest/03_vardiff_retargeting.py

# Topology 4: Periodic Template Refreshes & Mempool Updates
python3 tests/regtest/04_periodic_template_refresh.py

# Topology 5: Companion HTTP REST & JSON Observability Stream
python3 tests/regtest/05_json_observability_regtest.py

# Topology 6: Inconclusive IPC & Non-Blocking ACK Verification
python3 tests/regtest/06_inconclusive_handling_regtest.py

# Topology 7: Multicast Streaming & Search Space Partitioning
python3 tests/regtest/07_multicast_partitioning.py

# Topology 8: Proxy Tier Aggregation
python3 tests/regtest/08_proxy_tier_aggregation.py

# Topology 9: Bitcoin Core Native IPC + Proxy Multicaster
python3 tests/regtest/09_ipc_proxy_multicast.py
```
