# Stratum Local Regtest Ecosystem Integration Test Suite

This environment provides an automated, modular end-to-end regression testing framework for **Stratum Local**, proving complete interoperability between Bitcoin Core consensus (via native Cap'n Proto IPC `interfaces::Mining`), companion daemons (`sl-server`), intermediate proxies, and mining clients.

---

## Directory & File Layout

```
tests/regtest/
├── framework/                                  # Shared test primitives
│   ├── btc_node.py                             # bitcoind regtest node lifecycle & JSON-RPC client
│   ├── constants.py                            # Isolated ports, ACK status codes, loggers
│   ├── miner_sim.py                            # Simulated ASIC worker with nonce search
│   ├── sv1_upstream_proc.py                    # sv1-upstream daemon manager
│   ├── sl_server_proc.py                       # sl-server daemon manager
│   ├── tcp_client.py                           # Direct framed TCP test client
│   ├── ws_client.py                            # WebSocket test client
│   └── observer_proc.py                        # sl-observer daemon manager
│
├── 01_solo_mining_regtest.py                   # Test 1: Solo Mining Regtest Verification (Bitcoin Core IPC + sl-server)
├── 02_adversarial_and_policy_guards.py         # Test 2: Adversarial defenses, consensus pre-validation & policy boundaries
├── 03_vardiff_retargeting.py                   # Test 3: Dynamic vardiff retargeting & BIP Section 5 compliance
├── 04_sv1_bridge_regtest.py                    # Test 4: SV1 round-trip bridge (sl-sv1-upstream -> sl-sv1-listener -> sl-server)
├── 05_json_observability_regtest.py            # Test 5: Companion HTTP REST & JSON observability stream
├── 06_inconclusive_handling_regtest.py         # Test 6: Inconclusive IPC & non-blocking ACK verification
├── 07_pool_regtest.py                          # Test 7: PPLNS pool template synthesis and payout
├── 08_tag_regtest.py                           # Test 8: sl-tag static & watched-file OP_RETURN coinbase injection
├── 09_sld_regtest.py                           # Test 9: sld unified single-process topology over inproc:// KJ pipes
├── 10_router_offchain_guard_regtest.py         # Test 10: sl-router off-chain job guard (SV1 FPPS failover/recovery + regtest non-interference)
└── run_all_regtest.py                          # Master test runner
```

---

## Test Suites

### 1. Test 1: Solo Mining Regtest Verification ([`01_solo_mining_regtest.py`](01_solo_mining_regtest.py))
* **Target:** Unmodified official Bitcoin Core releases with native multiprocess IPC (`interfaces::Mining`).
* **Focus:** Zero consensus patches required on the full node.
* **Flow:**
  - Spawns isolated `bitcoind -regtest` and matures 101 blocks.
  - Launches `sl-server` connecting to Bitcoin Core over native Cap'n Proto domain socket IPC.
  - Simulated miner connects over Direct Framed TCP (`13332`).
  - Worker registers (`RegisterRequest` → `RegisterResponse`) and receives candidate template (`MiningJob`).
  - Worker searches nonce space, solves regtest block, and submits solution (`SubmitShare`).
  - Receives immediate Share ACK (`ShareResponse`, status `accepted`).
  - **On-chain consensus acceptance:** Confirms block height advances to 102 and best block hash matches solved block.
  - **Instant stale invalidation:** Verifies new `MiningJob` emitted immediately for both miner-solved blocks and external RPC blocks.

### 2. Scenario 2: Adversarial Defenses & Policy Guards ([`02_adversarial_and_policy_guards.py`](02_adversarial_and_policy_guards.py))
* **Focus:** Security enforcement, subsidy theft protection, protocol fuzzing, and reorg resilience.
* **Verifications:**
  1. **Concurrent Miners & Prefix Allocation:** Validates unique non-overlapping extranonce prefix allocation.
  2. **ScriptSig Length Ceiling Guard:** Rejects scriptSig > 100 bytes with `REJECTED` (`invalid-scriptsig-length`).
  3. **BIP 323 Version Mask Guard:** Rejects unauthorized version bits outside the rolling mask (`REJECTED` / `invalid-version-mask`).
  4. **nTime Rollback & Drift Guard:** Rejects timestamps older than template nTime or drifted > 7200s into the future (`REJECTED` / `time-too-old`, `time-too-new`).
  5. **Script {0} Prohibition:** Rejects empty output scriptPubKey (`REJECTED` / `script0-prohibited`).
  6. **Reward Overclaim Guard:** Rejects payouts exceeding unallocated sats (`REJECTED` / `reward-overclaim`).
  7. **Baseline PoW Guard:** Rejects nonces not meeting minimum difficulty (`REJECTED` / `low-difficulty`).
  8. **Stale Job Rejection:** Submissions against expired template IDs after a tip change are rejected with `STALE` (`stale-job` / `stale-prevhash`).
  9. **Positive BIP 323 version rolling Verification:** Solves block with legitimate rolled version bits within `versionRollingMask`, verifies acceptance, and confirms block accepted on-chain.
  10. **Autonomous Miner Custom Payout:** Validates autonomous miner custom coinbase construction with payout address override.

### 3. Scenario 3: Dynamic Vardiff Retargeting ([`03_vardiff_retargeting.py`](03_vardiff_retargeting.py))
* **Focus:** Dynamic share difficulty adjustments and BIP Section 5 compliance.
* **Verifications:**
  1. **Worker Registration:** Nominal hashrate hints initialize appropriate starting difficulty (e.g. Bitaxe Ultra 500 GH/s).
  2. **Dynamic Retarget Step-Up:** Rapid share submissions trigger server-side `SetTarget` frames.
  3. **Client Target Updating:** Worker updates comparison target upon receipt of `SetTarget`.
  4. **BIP Section 5 `targetId` Retention & Purging:** Verifies that in-flight shares referencing the previous `targetId` are accepted until a share with a newer `targetId` purges it, after which the old `targetId` is rejected with `stale-target`.
  5. **Solution Relay:** Winning block relayed and connected on-chain under retargeted difficulty.

### 4. Topology 5: Companion HTTP REST & JSON Observability Stream ([`05_json_observability_regtest.py`](05_json_observability_regtest.py))
* **Focus:** Web observability, telemetry endpoints, and CSWSH origin security.
* **Flow:**
  - Starts `sl-server` and `sl-observer` with companion HTTP & WebSockets enabled.
  - Verifies HTTP endpoints: `GET /` (embedded HTML dashboard), `GET /status` (status JSON), `GET /metrics` (Prometheus), `GET /job.json` (annotated template with `_meta`).
  - Validates CSWSH allowed origin policy and rejection of untrusted third-party origins.

### 5. Topology 6: Inconclusive IPC & Non-Blocking ACK Verification ([`06_inconclusive_handling_regtest.py`](06_inconclusive_handling_regtest.py))
* **Focus:** Inconclusive Bitcoin Core IPC handling and non-blocking responses.
* **Flow:**
  - Non-blocking Client ACK: Shares meeting network target immediately return `ShareResponse(status = accepted, blockFound = true)` without waiting synchronously on bitcoind.
  - Solution Relay: Solutions in the active solution queue are relayed to Bitcoin Core and mined on-chain.
  - Definitive Error Caching: Deterministic invalid coinbases (e.g. overclaim) are cached as `INVALID` and rejected immediately without poisoning subsequent templates.

### 7. Topology 7: PPLNS Pool Regtest Verification ([`07_pool_regtest.py`](07_pool_regtest.py))
* **Focus:** Pool template synthesis, share forwarding, and on-chain PPLNS payout.
* **Flow:**
  - Full deployment topology: simulated miner → `sl-pool` → `sl-router` → `sl-server` → bitcoind IPC.
  - Verifies the pool accepts the upstream template and broadcasts a synthesized job with its own outputs and an unallocated finder reserve.
  - Miner claims the reserve, submits a solving share, and the block connects on-chain.
  - Confirms the coinbase pays the pool fee address and the miner script, and that the ledger credited the share and recorded the block.

---

## Network & Port Allocation Scheme

Isolated port ranges ensure zero conflicts with live mainnet, testnet, or background regtest daemons:

| Component | Port / Path | Interface / Protocol | Usage |
| :--- | :--- | :--- | :--- |
| **Bitcoin Core RPC** | `19443` | HTTP JSON-RPC | Node management & block verification |
| **Bitcoin Core P2P** | `19444` | TCP Bitcoin P2P | Regtest peer network |
| **Bitcoin Core IPC** | `mining.sock` | UNIX Domain Socket | Native `interfaces::Mining` Cap'n Proto IPC |
| **sl-server TCP** | `13332` | Framed TCP | Primary Stratum Local client port (regtest) |
| **sl-observer HTTP/WS** | `18080` | HTTP / WebSocket | Companion observability & JSON mining stream |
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
# Test 1: Stock Bitcoin Core + sl-server Solo Mining
python3 tests/regtest/01_solo_mining_regtest.py

# Scenario 2: Adversarial Security & Policy Guards
python3 tests/regtest/02_adversarial_and_policy_guards.py

# Scenario 3: Dynamic Vardiff Retargeting
python3 tests/regtest/03_vardiff_retargeting.py

# Test 4: SV1 Bridge Round-Trip
python3 tests/regtest/04_sv1_bridge_regtest.py

# Topology 5: Companion HTTP REST & JSON Observability Stream
python3 tests/regtest/05_json_observability_regtest.py

# Topology 6: Inconclusive IPC & Non-Blocking ACK Verification
python3 tests/regtest/06_inconclusive_handling_regtest.py

# Topology 7: PPLNS Pool Regtest Verification
python3 tests/regtest/07_pool_regtest.py

# Test 8: sl-tag Coinbase OP_RETURN Injector
python3 tests/regtest/08_tag_regtest.py

# Test 9: sld Unified Topology Daemon (inproc://)
python3 tests/regtest/09_sld_regtest.py
```
