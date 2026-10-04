# Stratum-Local Reference Implementation Plan (`stratum-locald`)

> **Component:** `stratum-locald` (Stratum-Local Companion Daemon)  
> **Target Specification:** [BIP: Stratum-Local (`bip-stratum-local.md`)](file:///home/mutatrum/workspace-mut/bips/bip-stratum-local.md)  
> **Schema:** [`proto/stratum.capnp`](file:///home/mutatrum/workspace-mut/stratum-local/proto/stratum.capnp)  
> **Architecture:** Modern C++20, Kenton Varda's Cap'n Proto & KJ Async I/O, RFC 6455 WebSockets  
> **Primary Upstream:** Bitcoin Core v32+ multiprocess IPC (`interfaces::Mining` via `mining.capnp`)  
> **Primary Downstream:** Bitaxe / ESP32 microcontrollers, local proxies, and sovereign home miners  

---

## 1. Executive Summary & Goals

`stratum-locald` is the official reference companion daemon for the **Stratum-Local** protocol. It serves as the sovereign bridge between a local Bitcoin Core full node (v32+) and mining hardware across the local area network.

### Key Architectural Objectives:
1. **Native IPC Zero-Copy Bridge:** Directly link Bitcoin Core's `interfaces::Mining` domain socket (`mining.capnp`) with zero FFI overhead, zero serialization translation, and single-event-loop execution.
2. **True Single-Port WebSockets:** Expose a single WebSocket port (`8336` cleartext, `8337` WSS) implementing the `stratum-local.capnp.v1` binary subprotocol.
3. **Open Template & Negotiated Sovereignty:** Support full autonomy (client-managed payouts/graffiti) while providing zero-configuration fleet administration for multi-miner farms (`serverManaged` payouts with cold storage injection).
4. **Consensus Pre-Validation:** Automatically test lower-difficulty shares against Bitcoin Core consensus rules via `Mining.checkBlock(checkPow = false)` to detect template errors before a network block is hit.
5. **Microcontroller-Optimized Wire Footprint:** Maintain all candidate jobs within a single TCP MTU frame (~804–844 bytes, $\le 58\%$ of 1,448-byte MSS).
6. **Minimal Resource Consumption:** Operate as a lightweight daemon consuming $< 15\text{ MB}$ RAM and $< 5\text{ MB}$ static binary size, making it ideal for Raspberry Pi, Umbrel, and Start9 nodes.

---

## 2. Technology Stack & Architectural Decisions

### 2.1 Language: Modern C++ (C++20)
* **Rationale:** Bitcoin Core's multiprocess IPC (`src/ipc/capnp/`, `mp::ProxyClient`) is native C++20. Kenton Varda's reference implementation of Cap'n Proto and KJ is C++. Writing `stratum-locald` in C++20 eliminates language boundary impedance, dynamic allocation wrappers, and foreign function interface (FFI) maintenance.
* **Standards:** C++20 (`-std=c++20`), strict warnings (`-Wall -Wextra -Wpedantic -Werror`), address and thread sanitizers (`ASan`, `TSan`).

### 2.2 Networking & Event Loop: `libkj-http`
* **Single Unified Event Loop:** Instead of introducing external dependencies (Boost.Beast, libuv), `stratum-locald` utilizes Cap'n Proto’s built-in **`kj-http`** library.
* **Zero Mutex Contention:** Both the upstream UNIX domain socket RPC client and the downstream WebSocket server run on the same non-blocking `kj::AsyncIoContext` event loop.

### 2.3 Cryptography & Hashing
* **OpenSSL (`libcrypto`):** For double SHA-256 (`SHA256d`) header verification, Merkle root derivation, and optional TLS termination (`wss://`).

---

## 3. System Architecture & Component Design

```
+-------------------------------------------------------------------------------------------------+
|                                         stratum-locald                                             |
|                                                                                                 |
|   +--------------------------+    kj::Promise    +------------------------------------------+   |
|   |   MiningIpcClient        |<----------------->|   TemplateManager                        |   |
|   |   (interfaces::Mining)   |                   |   - Decomposes CBlockTemplate            |   |
|   |   - waitNext() stream    |                   |   - Calculates Merkle path (Leaf 0)      |   |
|   |   - checkBlock(pow=0)    |                   |   - Builds BIP 141 SegWit commitment     |   |
|   |   - submitSolution()     |                   |   - Manages requiredOutputs & rewards    |   |
|   +--------------------------+                   +------------------------------------------+   |
|                 ^                                                     ^                         |
|                 | UNIX Socket                                         |                         |
|                 v                                                     v                         |
|   +--------------------------+                   +------------------------------------------+   |
|   |   Bitcoin Core Node      |                   |   SessionManager                         |   |
|   |   (bitcoind v32+ IPC)    |                   |   - Stateless LEB128 varint counter      |   |
|   +--------------------------+                   |   - extranoncePrefix allocation          |   |
|                                                  |   - Sovereignty profile negotiation      |   |
|                                                  |   - Vardiff retargeting state            |   |
|                                                  +------------------------------------------+   |
|                                                                       ^                         |
|                                                                       | Binary StratumMessage   |
|                                                                       v                         |
|                                                  +------------------------------------------+   |
|                                                  |   StratumWsServer (kj-http)              |   |
|                                                  |   - RFC 6455 Binary WebSocket            |   |
|                                                  |   - Subprotocol: stratum-local.capnp.v1     |   |
|                                                  |   - Port 8336 (WS) / 8337 (WSS)          |   |
|                                                  +------------------------------------------+   |
|                                                                       ^                         |
+-----------------------------------------------------------------------|-------------------------+
                                                                        | Single-Port WebSocket
                                                                        v
                                                   +------------------------------------------+
                                                   | Downstream Miners / Fleet                |
                                                   | - Bitaxe Ultra / Supra (ESP32)           |
                                                   | - Stratum-Local Translation Proxies         |
                                                   +------------------------------------------+
```

---

## 4. Subsystem Module Breakdown

### 4.1 Subsystem 1: Upstream IPC Client (`src/ipc/mining_client.cpp`)
* **Interface:** Connects to `unix:/run/bitcoind/mining.sock` (or path configured in `stratum-local.conf`).
* **Dual-Version IPC Compatibility (v31.0 and v31.1 / v32):**
  - **The Upstream Breaking Change:** In early 2026, upstream Bitcoin Core merged commit `2278f017af` and `9453c15361`, which removed deprecated raw transaction methods and renumbered `BlockTemplate` methods (e.g. `@5` changed from `getCoinbaseRawTx` to `getCoinbaseTx`), bumping `Init.makeMining` from `@2` to `@3`. Because method numbers overlap on the wire, deprecated methods cannot coexist in a single Cap'n Proto schema file.
  - **Dual Schema Architecture:** `stratum-locald` compiles **both** schema versions under isolated C++ namespaces:
    * `proto/ipc_v2/mining.capnp` (namespace `ipc::v2`): Target for Bitcoin Core v31.1 and v32 (`makeMining @3`, structured `CoinbaseTx`).
    * `proto/ipc_v1/mining.capnp` (namespace `ipc::v1`): Target for Bitcoin Core v31.0 (`makeMining @2`, raw transaction fallback).
  - **Runtime Version Negotiation:**
    * Upon connecting to `bitcoind`, the client first invokes `Init.makeMining @3` (v31.1/v32).
    * If the node rejects the call with an unrecognized method error (signaling an older v31.0 node), the client catches the exception and falls back to `Init.makeMining @2`.
    * Both adapters implement a unified internal `IMiningClient` interface, emitting the identical decomposed `MiningJobData` struct to downstream miners.
* **Streaming (`waitNext`):** 
  - Maintains an asynchronous `BlockTemplate.waitNext(BlockWaitOptions)` stream.
  - Automatically receives push-based block template updates when the blockchain tip advances or high-fee mempool transactions arrive (`m_tip_block_cv`).
  - Piggybacks on Core's auto-republish engine: zero polling loops or mempool diffing required.
* **Template Cancellation (`interruptWait`):**
  - When switching to a newly arrived template, invokes `template.interruptWait()` on the stale template to cleanly cancel in-flight wait tasks without blocking Core's I/O thread.
* **Pre-Validation Hook:** Invokes `Mining.checkBlock(block, BlockCheckOptions{checkPow: false})` to verify candidate coinbase constructions on lower-difficulty shares.
* **Autonomous Solution Relay (`submitSolution`):**
  - Passes solved `(version, timestamp, nonce, coinbase)` directly to `BlockTemplate.submitSolution()`.
  - Bitcoin Core attaches the coinbase and automatically triggers `chainman().ProcessNewBlock()`, relaying the winning block across the global Bitcoin P2P network. `stratum-locald` requires zero raw P2P broadcast code.

### 4.2 Subsystem 2: Template Manager & Coinbase Engine (`src/core/template_mgr.cpp`)
* **Job Decomposition:** Converts incoming `mining.capnp` block templates into `MiningJob` Cap'n Proto structs:
  - Extracts 32-byte `prevHash`, `version`, `nbits`, `minNtime`, `height`.
  - Serializes BIP 34 height into `scriptSigPrefix`.
  - Computes BIP 141 SegWit witness commitment output and places it into `requiredOutputs`.
  - Extracts intermediate Merkle branch hashes for transaction list into `merklePath`.
* **Output Injection & Accounting:**
  - Evaluates negotiated sovereignty policies (`clientManaged`, `serverManaged`, `hybridAllowed`).
  - When `serverManaged`: Appends configured cold storage payout `TxOut` to `requiredOutputs` and sets `unallocatedRewardSats = 0`.
  - When `clientManaged`: Injects only pool fee / SegWit outputs into `requiredOutputs` and sets `unallocatedRewardSats = subsidy + fees - poolFee`.
* **$\mathcal{O}(1)$ Invariance Guarantee:** Modifying outputs leaves the SegWit commitment and Merkle sibling path untouched.

### 4.3 Subsystem 3: Session & Prefix Manager (`src/core/session_mgr.cpp`)
* **Stateless Prefix Counter:** Implements atomic rolling counter encoded via 7-bit continuation varints (LEB128).
  - 1 byte for 0–127 active workers (`0xxxxxxx`).
  - 2 bytes for 128–16,383 workers (`1xxxxxxx 0xxxxxxx`).
  - Guarantee: Completely collision-free search spaces across all connected workers without static range reservation.
* **Session Lifecycle:** Tracks active connections, negotiated policies, current difficulty targets, and rolling extranonce allocations.

### 4.4 Subsystem 4: WebSocket Server & Framing (`src/net/ws_server.cpp`)
* **Transport:** Implements `kj::HttpService` with WebSocket upgrade handling.
* **Subprotocol Enforcement:** Validates `Sec-WebSocket-Protocol: stratum-local.capnp.v1`.
* **Framing Rules:**
  - Enforces Binary Frames (Opcode `0x2`).
  - Immediately closes text frame connections with code `1003` (Unsupported Data).
  - Enforces 64 KiB maximum frame size limit.
  - Automatically handles Ping (`0x9`) / Pong (`0xA`) keepalives.

### 4.5 Subsystem 5: Share Validator & Consensus Router (`src/mining/share_validator.cpp`)
* **Share Ingestion:** Deserializes `SubmitShare` from binary WebSocket frame.
* **Deterministic Coinbase Assembly:**
  $$\text{coinbaseTx.vouts} = \text{SubmitShare.payoutOutputs} \,||\, \text{MiningJob.requiredOutputs}$$
* **Defensive Node Shielding (Core Dev Tech 2025 Fix):**
  - Performs local structural validation of the reconstructed coinbase before calling `submitSolution()`.
  - Verifies that `payoutOutputs` and `requiredOutputs` parse cleanly as standard `TxOut`s and satoshis sum to $\le \text{unallocatedRewardSats}$.
  - Prevents passing malformed byte streams across IPC that could trigger unhandled deserialization exceptions or crashes in Bitcoin Core's internal serialization layers.
* **Merkle Root Verification:**
  - Calculates $\text{hash}_0 = \text{SHA256d}(\text{coinbaseTx})$.
  - Folds $\text{hash}_0$ through `merklePath` to derive `merkleRoot`.
* **Header Hash Verification:**
  - Checks `version` does not exceed `versionRollingMask`.
  - Hashes 80-byte header: `SHA256d(version || prevHash || merkleRoot || ntime || nbits || nonce)`.
  - Verifies $\text{hash} \le \text{target}$.
* **Pre-Validation Routing:**
  - On first share of a new template/session: Reconstructs full `CBlock` and submits to `MiningIpcClient::checkCandidateBlock()`.
  - If valid: marks session pre-validated and accepts share.
  - If invalid: rejects share with `ShareStatus.invalidCoinbase` and diagnostic reason.
* **Winning Block Relay:**
  - If $\text{hash} \le \text{nbits}$: Immediately calls `MiningIpcClient::submitWinningBlock()` (`submitSolution`), triggering automatic node broadcast across the Bitcoin P2P network!

### 4.6 Subsystem 6: Dynamic Vardiff Engine (`src/mining/vardiff.cpp`)
* **Target Management:** Adjusts worker difficulty target dynamically to achieve target share interval (nominal 10 seconds).
* **Dispatches:** Sends `SetTarget` binary frames to worker when hashrate drifts $\pm 20\%$.

---

## 5. Source Tree Layout

```
stratum-local/
├── CMakeLists.txt                  # Top-level CMake build script (C++20)
├── README.md                       # Repository overview and quickstart guide
├── IMPLEMENTATION_PLAN.md          # This implementation plan
├── .gitignore                      # Git ignore rules
│
├── proto/                          # Canonical Cap'n Proto schemas
│   ├── stratum.capnp               # Stratum-Local wire schema
│   └── mining.capnp                # Imported Bitcoin Core IPC interface
│
├── include/stratum-local/             # Public C++ header files
│   ├── common.h                    # Types, constants, and LEB128 varint utils
│   ├── mining_client.h             # Bitcoin Core IPC client interface
│   ├── template_mgr.h              # Block template & coinbase manager
│   ├── session_mgr.h               # Session & atomic prefix manager
│   ├── share_validator.h           # PoW validation & consensus pre-validation
│   ├── vardiff.h                   # Difficulty retargeting algorithm
│   └── ws_server.h                 # kj-http WebSocket server
│
├── src/                            # Implementation source files
│   ├── main.cpp                    # Daemon entry point, CLI args, config parsing
│   ├── common.cpp                  # SHA-256d, byte formatting helpers
│   ├── ipc/
│   │   └── mining_client.cpp       # kj::AsyncIo RPC client implementation
│   ├── core/
│   │   ├── template_mgr.cpp        # Template decomposition & coinbase assembly
│   │   └── session_mgr.cpp         # LEB128 rolling counter & session registry
│   ├── mining/
│   │   ├── share_validator.cpp     # Merkle folding & PoW verification
│   │   └── vardiff.cpp             # Vardiff retargeting calculations
│   └── net/
│       └── ws_server.cpp           # WebSocket connection & framing engine
│
├── config/
│   └── stratum-local.conf.example     # Reference configuration file
│
└── tests/                          # Test suite
    ├── unit/
    │   ├── test_varint.cpp         # 7-bit continuation LEB128 tests
    │   ├── test_coinbase.cpp       # Coinbase construction & SegWit tests
    │   ├── test_merkle.cpp         # Merkle root folding tests
    │   └── test_capnp_wire.cpp     # Cap'n Proto pack/unpack roundtrip tests
    ├── integration/
    │   ├── test_ws_handshake.py    # Python WebSocket subprotocol test
    │   └── test_regtest_mining.py  # Full regtest end-to-end mining test
    └── fuzz/
        └── fuzz_ws_frames.cpp      # LLVM libFuzzer target for WS frames
```

---

## 6. Phased Implementation Roadmap

```mermaid
flowchart TD
    P1["Phase 1: Project Scaffold & Cap'n Proto Build Engine"] --> P2["Phase 2: Core Domain Logic & Unit Tests"]
    P2 --> P3["Phase 3: WebSocket Transport & Framing Engine"]
    P3 --> P4["Phase 4: Bitcoin Core IPC Bridge Integration"]
    P4 --> P5["Phase 5: Vardiff & Multi-Miner Fleet Validation"]
    P5 --> P6["Phase 6: End-to-End Regtest & Physical Hardware Testing"]
```

### Phase 1: Project Scaffold & Cap'n Proto Build Engine
* **Deliverables:**
  - Root `CMakeLists.txt` configured for C++20 with `FindCapnProto`, `FindOpenSSL`, and compiler optimization flags.
  - Automated CMake rule to invoke `capnpc-c++` on `proto/stratum.capnp` generating C++ classes.
  - Setup CI skeleton and test framework (CTest).

### Phase 2: Core Domain Logic & Unit Tests
* **Deliverables:**
  - Implement `common.h` with LEB128 `encode_varint7` and `decode_varint7`.
  - Implement `template_mgr` coinbase transaction serialization:
    - BIP 34 height serialization.
    - BIP 141 witness commitment generation (`OP_RETURN 0xaa21a9ed...`).
    - Deterministic output concatenation: `payoutOutputs || requiredOutputs`.
  - Implement Merkle tree folding helper (`hash_0` folded with `merklePath`).
  - Comprehensive unit test suite with 100% test coverage on coinbase and varint logic.

### Phase 3: WebSocket Transport & Framing Engine
* **Deliverables:**
  - Implement `ws_server.cpp` using `libkj-http`.
  - Implement HTTP upgrade handler validating `Sec-WebSocket-Protocol: stratum-local.capnp.v1`.
  - Implement binary frame encoder/decoder converting `kj::WebSocket` payloads directly to/from `capnp::FlatArrayMessageReader` and `capnp::messageToFlatArray`.
  - Enforce frame boundary checks and protocol error handling.
  - Implement mock client to test registration handshake.

### Phase 4: Bitcoin Core IPC Bridge Integration
* **Deliverables:**
  - Implement `mining_client.cpp` connecting to `unix:/run/bitcoind/mining.sock`.
  - Wire `Mining.waitNext()` promise stream into `template_mgr`.
  - Wire `Mining.checkBlock(checkPow = false)` into `share_validator`.
  - Wire `Mining.submitSolution()` for valid network-difficulty blocks.
  - Verify seamless template broadcasting when a block connects in regtest.

### Phase 5: Vardiff & Multi-Miner Fleet Validation
* **Deliverables:**
  - Implement `vardiff.cpp` tracking share arrival timestamps.
  - Implement `session_mgr.cpp` supporting concurrent connected miners.
  - Test the **"20-Miner Farm"** scenario:
    - Verify `serverManaged` cold storage payout injection.
    - Verify workers send empty `payoutOutputs` without configuration.
    - Verify LEB128 varint allocates disjoint 1-byte prefixes (`0x00` through `0x13`).

### Phase 6: End-to-End Regtest & Hardware Verification
* **Deliverables:**
  - Comprehensive Python integration test suite launching `bitcoind -regtest`, `stratum-locald`, and simulated WebSocket workers.
  - Hardware validation against Bitaxe / ESP32 running Stratum-Local firmware.
  - Document performance metrics, memory benchmarks, and latency comparisons.

---

## 7. Configuration Reference (`stratum-local.conf`)

```toml
[server]
# Port for cleartext Stratum-Local (default: 8336)
listen_port = 8336
# Bind address (0.0.0.0 for LAN, 127.0.0.1 for host-local)
bind_address = "0.0.0.0"
# Maximum concurrent WebSocket client connections
max_clients = 256

[ipc]
# UNIX domain socket path to Bitcoin Core multiprocess mining interface
socket_path = "/run/bitcoind/mining.sock"
# IPC reconnect backoff in milliseconds
reconnect_interval_ms = 1000

[mining]
# Payout address for fleet / solo rewards (Bech32 / Bech32m / Base58)
payout_address = "bc1q9xxxxxyyyyyzzzzz"
# Sovereignty policies: "serverManaged", "clientManaged", or "hybridAllowed"
payouts_policy = "serverManaged"
scriptsig_policy = "serverManaged"
voting_policy = "serverManaged"

# Farm identity tag appended to scriptSig prefix
graffiti = "stratum-locald/0.1.0/SoloFarm"

[vardiff]
# Target share submission interval in seconds
target_share_interval_sec = 10
# Initial default difficulty target for new workers
initial_difficulty = 1000
```

---

## 8. Verification & Acceptance Criteria

| Stage | Verification Requirement | Passing Criteria |
| :--- | :--- | :--- |
| **Cap'n Proto Wire** | Zero-copy serialization roundtrip | Binary payload identical before and after decode; wire size $\le 844\text{ bytes}$ for typical job. |
| **LEB128 Prefix** | Atomic counter rollover | 1 byte for first 128 clients; zero collisions across 1,000,000 increments. |
| **Output Ordering** | Deterministic coinbase hash | Miner and server produce exact identical `hash_0` and `merkleRoot`. |
| **Pre-Validation** | `checkBlock(checkPow = false)` | Catches invalid BIP 34 height, excessive reward satoshis, or invalid SegWit commitments on difficulty 1 shares. |
| **Tip Transition** | `cleanJobs = true` propagation | Downstream miners receive new template in $< 1\text{ ms}$ over local Wi-Fi/Ethernet. |
| **Memory Footprint** | Resident memory under load | Server RSS memory remains $< 15\text{ MB}$ with 50 connected workers. |
