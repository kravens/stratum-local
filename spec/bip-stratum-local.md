```
  BIP: ?
  Layer: API/RPC
  Title: Stratum Local: Transport-Agnostic Binary Mining Protocol with Cap'n Proto Serialization, Open Templates, and Multi-Transport Bindings
  Author: mutatrum <mutatrum@gmail.com>
  Comments-Summary: No comments yet.
  Comments-URI: https://github.com/bitcoin/bips/wiki/Comments:BIP-????
  Status: Draft
  Type: Standards Track
  Created: 2026-10-01
  License: BSD-2-Clause OR CC0-1.0
  Requires: 34, 141, 320
```

## Copyright

This BIP is dual-licensed under the Open Source Initiative BSD 2-Clause License and Creative Commons CC0 1.0 Universal Public Domain Dedication.

---

## Abstract

This specification defines **Stratum Local**, a transport-agnostic binary mining protocol designed for autonomous local network miners, microcontrollers (such as ESP32 and ASIC control boards), local mining fleets, and companion daemons bridging to Bitcoin Core's Mining IPC.

Stratum Local strictly decouples application-layer message serialization and state-machine semantics from underlying network transport framing:
* **Normative Message Layer:** All messages are serialized using unpacked Cap'n Proto binary serialization (`stratum.capnp`). The message schema is frozen and structurally independent of Bitcoin Core's internal `mining.capnp` IPC definitions, guaranteeing that mining hardware firmwares remain immune to upstream node IPC refactoring.
* **Recommended Transport Binding:** Binary WebSockets (`stratum+ws://`, `stratum+wss://`) over a single port, providing bidirectional framing ([RFC 6455](https://datatracker.ietf.org/doc/html/rfc6455)), subprotocol negotiation (`stratum-local.capnp.v1`), keepalives, and native browser/dashboard observability.
* **Constrained Device Binding:** Direct Framed TCP (`stratum+tcp://`) using a 4-byte big-endian length prefix and unpacked serialization, eliminating HTTP/WebSocket handshake and frame overhead for embedded firmware.
* **High-Density Farm Profile:** Optional UDP Multicast (`stratum+mcast://`) for zero-copy job distribution across large ASIC facilities.

Stratum Local natively supports:
1. **Open Candidate Block Templates with Mathematical Sovereignty:** Autonomous miners directly specify payout addresses, split rewards, insert custom graffiti via the extranonce search space, and participate in soft fork voting. Alternatively, miners or operators can delegate payout construction and soft fork signaling to the local companion daemon, enabling zero-configuration plug-and-play fleets.
2. **Minimal Client Profile for Microcontrollers:** Deeply constrained IoT microcontrollers and ASIC controllers can operate with full payout delegation (`unallocatedRewardSats = 0`), requiring only fixed header fields, simple byte-concatenation coinbase assembly, and a zero-allocation hand-rolled C parser (~150 LOC) without dynamic memory allocations or the Cap'n Proto C++ runtime library.
3. **Consensus Pre-Validation with Normative Rate-Limiting:** Intermediary companion daemons leverage Bitcoin Core's `Mining.checkBlock(checkPow = false)` IPC method to validate custom coinbase constructions on lower-difficulty shares before candidate blocks are solved. Normative caching guarantees that `checkBlock` is executed strictly on the first share per template update, completely shielding the full node from IPC saturation and lock contention.
4. **Non-Custodial Fee & Output Injection:** Intermediary proxies and pools can inject mandatory fee payouts and SegWit commitments into candidate jobs with cryptographic enforcement via Merkle proofs, guaranteeing that miners cannot omit pool fees and pools cannot redirect miner payouts.
5. **Deterministic Search Space Partitioning:** Hierarchical extranonce prefix delegation (`extranoncePrefix`) prevents proof-of-work search collisions across local area network (LAN) mining fleets without stateful range reservation.
6. **Zero-Copy Embedded Parsing:** Cap'n Proto unpacked message layouts eliminate dynamic heap allocations, ASCII parsing, and hexadecimal decoding overhead on resource-constrained microcontrollers.

---

## Motivation

### The Limitations of Existing Mining Protocols

For over a decade, Bitcoin mining communication has relied predominantly on **Stratum V1 (SV1)**. While functional, SV1 has severe structural limitations:
* **Text-Based JSON Overhead:** Line-delimited ASCII JSON with hexadecimal string encoding doubles the wire volume and requires CPU-intensive string searching and dynamic memory allocations, causing heap fragmentation and latency spikes on embedded microcontrollers.
* **Closed Custodial Templates:** SV1 pools construct the coinbase transaction and Merkle tree entirely upstream. Autonomous home miners have no ability to specify custom payout outputs, audit transactions, or embed custom graffiti without running complex custom proxy scripts.
* **No In-Band Consensus Validation:** Mining hardware and pool software have no native mechanism to verify that an assembled coinbase conforms to consensus rules prior to finding a block.

### The Complexity of Stratum V2 (SV2) on Embedded Devices

**Stratum V2 (SV2)** introduced binary framing, Noise encryption, and the Job Declaration Protocol (JDP). However, the architecture of SV2 imposes heavy operational burdens on low-power and embedded mining devices:
* **Locked Outputs in Standard and Extended Channels:** Standard and Extended SV2 channels mandate that the pool control the coinbase transaction suffix. While miners can append an extranonce prefix in the scriptSig, they cannot modify the coinbase outputs (such as payout addresses or reward distribution).
* **Multi-Port, Multi-Role Architecture for Open Templates:** To mine an autonomous template in SV2, a device cannot simply use a single mining channel. It must implement the full Job Declaration Protocol (JDP) and Template Distribution Protocol (TDP). This requires running **three concurrent TCP connections** across three distinct ports (e.g., standard mining on port `3336`, Job Declaration Client on port `8442`, and Template Provider on port `8443`), negotiating **three independent Noise cryptographic handshakes**, and transmitting **full 96 KB transaction `wtxid` lists** over the local network.
* **Microcontroller Resource Exhaustion:** Running three concurrent encrypted sessions and buffering full transaction lists requires more RAM and FreeRTOS task coordination than microcontrollers (such as the ESP32 powering open-source Bitaxe miners) can reliably sustain, leading to out-of-memory (OOM) watchdog resets.

### The Node Integration Gap & IPC Evolution

In Bitcoin Core v29 through v32+, internal node architecture transitioned to multiprocess Cap'n Proto IPC domain sockets (`interfaces::Mining` via `mining.capnp`). Upstream Bitcoin Core maintainers have explicitly established that full nodes should not host multi-client network mining servers or transport protocols in-tree. Instead, the full node exposes a high-performance local IPC interface (`waitNext`, `submitSolution`, `checkBlock`), leaving network distribution to dedicated companion daemons and proxies.

A direct network protocol is needed that:
1. Operates over **standard network transports** (direct TCP, WebSockets, or local multicast) with the message layer strictly decoupled from transport.
2. Uses **zero-copy binary serialization** suitable for microcontrollers.
3. Decouples wire protocol evolution from internal Bitcoin Core node schemas while maintaining zero-overhead translation to `mining.capnp`.
4. Enables autonomous open templates, non-custodial pool fee injection, share pre-validation, and flexible template delegation (for fleet management) through a unified, simple message cycle.

Stratum Local addresses these requirements.

---

## Definitions and Conventions

* **Server / Companion Daemon:** The upstream endpoint providing block templates and ingesting proof-of-work shares. This is typically a local companion daemon (`stratum-locald`, aliased as `stratum-wsd` / `stratumd`) connected to Bitcoin Core via `mining.capnp`, a mining pool, or an intermediary proxy.
* **Client / Miner:** The downstream endpoint hashing candidate block headers (e.g., an ASIC control board, an ESP32 microcontroller, or mining software).
* **Open Template:** A candidate block template where the candidate header parameters and Merkle branch are fixed, but the miner is granted full authority to assemble the coinbase scriptSig and payout outputs.
* **Template Delegation:** The operational paradigm whereby the companion daemon manages coinbase payout construction (`unallocatedRewardSats = 0`) or soft fork signaling on behalf of a fleet, avoiding per-device configuration across numerous IoT miners.
* **Assigned Prefix:** A deterministic byte sequence assigned by the server to a client session during registration, ensuring globally disjoint extranonce search spaces across all devices on a LAN.
* **Consensus Pre-Validation:** The process of assembling a candidate block from a lower-difficulty proof-of-work share and submitting it to Bitcoin Core's `Mining.checkBlock(checkPow = false)` IPC interface to verify absolute consensus validity prior to finding a network-difficulty block.

The key words "MUST", "MUST NOT", "REQUIRED", "SHALL", "SHALL NOT", "SHOULD", "SHOULD NOT", "RECOMMENDED", "MAY", and "OPTIONAL" in this document are to be interpreted as described in RFC 2119.

---

## Specification

### 1. Transport Layer & Framing Profiles

Stratum Local strictly decouples message semantics from transport framing. The **Cap'n Proto message schema (`stratum.capnp`) and application state machine are normative**. Endpoints MUST support at least one of the following transport profiles:

#### 1.1 Profile A: Direct Framed TCP (`stratum+tcp://`)
For embedded microcontrollers (ESP32, Bitaxe, bare-metal ASIC control boards) where minimum footprint and zero HTTP/WebSocket parsing are paramount:
* **Default Port:** `8336`.
* **Framing:** Every message is framed with a standard **4-byte big-endian length prefix** denoting the byte length $L$ of the payload:
  ```
  [4 bytes: Message Length L (Big-Endian UInt32)] [L bytes: Unpacked Cap'n Proto StratumMessage]
  ```
* **Serialization:** The payload MUST be serialized as an **unpacked** Cap'n Proto message stream (standard Cap'n Proto segment table followed by 64-bit aligned segment words). Unpacked serialization allows microcontrollers to parse fields directly in-place from the socket receive buffer without decompression.
* **Packing:** Cap'n Proto packed compression (`capnp::PackedMessageReader`) is OPTIONAL and MUST NOT be used unless explicitly negotiated out-of-band.
* **Keepalives:** Implementations SHOULD configure standard TCP keepalives (`SO_KEEPALIVE`).

#### 1.2 Profile B: Binary WebSockets (`stratum+ws://`, `stratum+wss://`) (RECOMMENDED)
For web monitoring dashboards, browser mining, proxy gateways, and cloud/CDN traversal:
* **Cleartext Transport (`stratum+ws://`):** Default TCP port `8336`.
* **TLS Transport (`stratum+wss://`):** Default TCP port `8337`.
* **Subprotocol Negotiation:** Clients MUST initiate an HTTP/1.1 Upgrade handshake requesting subprotocol `stratum-local.capnp.v1`. Servers MUST verify and echo this subprotocol token:
  ```http
  Sec-WebSocket-Protocol: stratum-local.capnp.v1
  ```
* **Framing:** All messages MUST be transmitted as **Binary Data Frames** (WebSocket opcode `0x2`). Each binary frame encapsulates exactly one **unpacked** Cap'n Proto `StratumMessage`. Length demarcations are provided natively by WebSocket frame headers; no additional 4-byte length prefix is included inside the WebSocket frame. Text frames (opcode `0x1`) MUST NOT be used and MUST be rejected with close code `1003` (Unsupported Data).
* **Keepalives:** WebSocket control frames Ping (`0x9`) and Pong (`0xA`) MUST be supported.

#### 1.3 Profile C: Multicast Template Distribution (`stratum+mcast://`) (Optional)
For dense industrial mining farms with thousands of ASIC hashing boards:
* **Job Broadcast:** The pool or local companion daemon broadcasts `MiningJob` messages over a designated UDP multicast group (e.g., `239.255.83.36:8336`), achieving $O(1)$ network broadcast latency across the entire facility regardless of miner count.
* **Registration & Share Submission:** Individual miners register and submit `SubmitShare` messages upstream over direct TCP unicast (`stratum+tcp://`).

---

### 2. Message Encoding & Cap'n Proto Wire Schema

All Stratum Local messages are serialized using the Cap'n Proto binary encoding specification. Structs are serialized in unpacked Cap'n Proto segment form using little-endian byte ordering for all numerical values. Unpacked serialization ensures zero-copy pointer arithmetic in memory on embedded systems.

The canonical schema is defined in [`bip-stratum-local/stratum.capnp`](file:///home/mutatrum/workspace-mut/bips/bip-stratum-local/stratum.capnp):

```capnp
# Copyright (c) 2026 The Stratum Local Authors
# Distributed under the MIT software license

@0xbf812c39e2a4a701;

using Cxx = import "/capnp/c++.capnp";
$Cxx.namespace("stratum::capnp");

# Top-Level Multiplexing Envelope
struct StratumMessage {
    union {
        registerRequest  @0 :RegisterRequest;
        registerResponse @1 :RegisterResponse;
        miningJob        @2 :MiningJob;
        submitShare      @3 :SubmitShare;
        shareResponse    @4 :ShareResponse;
        setTarget        @5 :SetTarget;
    }
}

# 1. Registration (Worker Handshake & Extranonce Prefix Negotiation)
struct RegisterRequest {
    userIdentity      @0 :Text;     # Application-defined worker or account identifier (e.g. "axe01")
                                    # (SV2: user_identity)
    nominalHashRate   @1 :Float32;  # Estimated device hashrate in Hashes/sec (for initial vardiff)
                                    # (SV2: nominal_hash_rate)
    vendor            @2 :Text;     # Hardware model identifier (e.g. "Bitaxe Ultra", "BM1366")
                                    # (SV2: vendor)
}

struct RegisterResponse {
    status            @0 :RegisterStatus;
    reason            @1 :Text;     # Server banner on success or error explanation on failure
    sessionId         @2 :UInt32;   # Monotonic connection session identifier (valid if status == accepted)
    extranoncePrefix  @3 :Data;     # Unique session extranonce prefix assigned to device (valid if status == accepted)
                                    # (Opaque binary; guarantees zero work collision across fleet)
                                    # (SV1: extranonce1, SV2: extranonce_prefix)
    initialTarget     @4 :Data;     # 32-byte initial difficulty target (LE) (valid if status == accepted)
                                    # (SV2: target)
    maxScriptSigLen   @5 :UInt8 = 100; # Total scriptSig budget ceiling (BIP 34 standardness)
}

enum RegisterStatus {
    accepted          @0;           # Registration accepted; session active
    rejected          @1;           # Generic registration rejection
    unauthorized      @2;           # Invalid worker credentials or unrecognized user
    capacityExceeded  @3;           # Prefix space or maximum worker capacity exhausted
    otherError        @4;
}

# 2. Candidate Job Distribution
struct MiningJob {
    jobId                 @0 :UInt64;   # Monotonic job sequence ID (SV1: job_id, SV2: job_id)
    cleanJobs             @1 :Bool;     # True = New chain tip, flush work immediately (SV1: clean_jobs)
    versionRollingMask    @2 :UInt32;   # Allowed rollable version bits (BIP 320 Overt AsicBoost + voting)
                                        # (SV2: version_rolling_allowed_bits)

    # Header Consensus Fields
    version               @3 :UInt32;   # Base block version (little-endian) (SV1/SV2: version)
    prevHash              @4 :Data;     # 32-byte previous block hash (SV1: prevhash, SV2: prev_hash)
    nbits                 @5 :UInt32;   # Network difficulty target in compact format (SV1/SV2: nbits)
    minNtime              @6 :UInt32;   # Minimum allowable block timestamp (unix seconds) (SV2: min_ntime)
    height                @7 :UInt32;   # Block height being mined

    # Merkle Root Construction
    merklePath            @8 :List(Data);
                                        # Ordered intermediate Merkle branch hashes (deepest to root)
                                        # (SV1: merkle_branch, SV2: merkle_path)

    # Decomposed Consensus Coinbase Constraints
    unallocatedRewardSats @9 :UInt64;   # Remaining unallocated satoshis available for miner's payoutOutputs
                                        # (Total block subsidy + fees minus sum of values in requiredOutputs)
                                        # If 0: server manages payouts; miner submits empty payoutOutputs
                                        # If > 0: miner specifies payoutOutputs up to this budget
    scriptSigPrefix       @10 :Data;    # Mandatory BIP 34 block height push + optional server/fleet graffiti
    witnessReserved       @11 :Data;    # Mandatory BIP 141 32-byte witness commitment reserved value
    requiredOutputs       @12 :List(Data);
                                        # Mandatory serialized TxOuts (SegWit commitment, pool fees, server payouts)
}

# 3. Share Submission
struct SubmitShare {
    shareId           @0 :UInt32;   # Client sequence ID for ACK correlation (SV1: id, SV2: sequence_number)
    jobId             @1 :UInt64;   # References MiningJob.jobId this solve was built upon (SV1/SV2: job_id)
    
    # Solved Block Header Fields
    nonce             @2 :UInt32;   # Solved 32-bit nonce (SV1/SV2: nonce)
    ntime             @3 :UInt32;   # Block timestamp used (>= minNtime) (SV1/SV2: ntime)
    version           @4 :UInt32;   # Rolled version bits (conforming to versionRollingMask)

    # Miner Coinbase Solution
    extranonce        @5 :Data;     # Miner's rolled extranonce bytes + optional local graffiti (SV1: extranonce2, SV2: extranonce)
    payoutOutputs     @6 :List(Data);
                                    # Serialized Bitcoin TxOuts paying the miner
                                    # (Sum of values must be <= unallocatedRewardSats; empty if unallocatedRewardSats == 0)
}

# 4. Share Feedback & Telemetry
struct ShareResponse {
    shareId           @0 :UInt32;   # Echoes SubmitShare.shareId (SV1: id, SV2: sequence_number)
    jobId             @1 :UInt64;   # Echoes SubmitShare.jobId
    status            @2 :ShareStatus;
    reason            @3 :Text;     # Diagnostic string (e.g. "stale-prevhash", "invalid-merkle")
    blockFound        @4 :Bool;     # True if share met network nbits and was submitted to node
}

enum ShareStatus {
    accepted          @0;           # Valid share accepted for accounting
    staleShare        @1;           # Job replaced by new clean template (SV1: 21, SV2: stale-share)
    duplicateShare    @2;           # Nonce already submitted (SV1: 22, SV2: duplicate-share)
    lowDifficulty     @3;           # Share does not meet worker share target (SV1: 23, SV2: difficulty-too-low)
    invalidCoinbase   @4;           # Coinbase violates reward, scriptSig, or consensus rules
    invalidVersion    @5;           # Version roll exceeds versionRollingMask (SV2: invalid-version)
    invalidTime       @6;           # Header ntime violates minNtime or exceeds timestamp forward skew
    otherError        @7;
}

# 5. Difficulty Management (Vardiff)
struct SetTarget {
    target            @0 :Data;     # 32-byte difficulty boundary (LE) (SV2: SetTarget.max_target)
}
```

---

### 3. Protocol Operations & Lifecycle

```mermaid
sequenceDiagram
    autonumber
    participant M as Miner (Client)
    participant S as Companion Daemon (Server)
    participant N as Bitcoin Core (Node)

    Note over M,S: WebSocket Handshake (Single Port 8336)
    M->>S: WS Connect (Sec-WebSocket-Protocol: stratum-local.capnp.v1)
    S-->>M: WS 101 Switching Protocols

    Note over M,S: 1. Registration & Extranonce Negotiation
    M->>S: RegisterRequest(userIdentity, nominalHashRate, vendor)
    S-->>M: RegisterResponse(status=accepted, sessionId, extranoncePrefix, initialTarget)

    Note over S,N: 2. Template Ingestion via mining.capnp
    N->>S: IPC waitNext() -> New Block Template

    Note over M,S: 3. Candidate Work Distribution
    S->>M: MiningJob(jobId, cleanJobs=true, prevHash, merklePath, unallocatedRewardSats, requiredOutputs, ...)

    Note over M: 4. Mining Execution
    Note over M: Miner constructs custom coinbase with payoutOutputs & rolls extranonce
    Note over M: ASIC discovers share meeting target

    Note over M,S: 5. Share Submission
    M->>S: SubmitShare(shareId, jobId, nonce, ntime, version, extranonce, payoutOutputs)

    Note over S,N: 6. Consensus Pre-Validation (Lower-Diff Share)
    rect rgb(235, 245, 255)
        Note over S: Daemon reconstructs full Block
        S->>N: IPC Mining.checkBlock(block, BlockCheckOptions{checkPow: false})
        N-->>S: BlockValidationResult{isValid: true}
    end

    S-->>M: ShareResponse(shareId, jobId, status=accepted, blockFound=false)

    opt Dynamic Vardiff Adjustment
        S->>M: SetTarget(newTarget)
    end

    opt Network Block Discovered (hash <= nbits)
        Note over S: Share meets network target!
        S->>N: IPC Mining.submitSolution(block)
        N-->>S: BlockSubmittedResult{isSuccess: true}
        S-->>M: ShareResponse(shareId, jobId, status=accepted, blockFound=true)
    end
```

#### 3.1 Session Registration & Extranonce Negotiation
1. Upon establishing the transport connection, the client MUST transmit a `RegisterRequest`:
   * `userIdentity`: Application-defined identifier string (e.g. worker name, rig ID, or pool account username for dashboard telemetry and logging). The wire protocol attaches no internal semantic parsing to this field.
   * `nominalHashRate`: Expected device hashrate in Hashes/sec to seed the server's vardiff engine.
   * `vendor`: Hardware model identifier (e.g. "Bitaxe Ultra", "BM1366").
2. The server responds with `RegisterResponse`:
   * `status`: `RegisterStatus.accepted` if registration is successful, or a specific failure code (`rejected`, `unauthorized`, `capacityExceeded`, `otherError`).
   * `reason`: Server banner on success (e.g., `"stratum-locald/0.2.0"`), or human-readable failure diagnosis when rejected.
   * When `status == accepted`, the response establishes:
     * `sessionId`: A monotonic connection session identifier.
     * `extranoncePrefix`: Unique session prefix allocated by the server (opaque binary). Guarantees disjoint search spaces across all concurrent workers on the template stream.
     * `initialTarget`: The initial 32-byte difficulty boundary in little-endian format.
     * `maxScriptSigLen`: Total scriptSig ceiling (default 100 bytes per BIP 34).
   * When `status != accepted`, the downstream miner MUST terminate or back off before attempting reconnection.

Template sovereignty is not negotiated via artificial policy enums. Instead, operational boundaries are governed directly and mathematically by the consensus fields of each `MiningJob`: `unallocatedRewardSats` (payout allocation) and `versionRollingMask` (permitted version rolling bits).

#### 3.2 Candidate Job Distribution
When the blockchain tip advances or mempool transaction fees update, the server transmits `MiningJob`:
* `cleanJobs`: When set to `true`, the miner MUST immediately drop its active hashing queue and restart search on this new template (typically indicating a new block has been accepted by the network). When set to `false`, the miner MAY finish its current nonce roll before switching templates.
* `versionRollingMask`: Specifies allowable rollable version bits (BIP 320 Overt AsicBoost mask bits + permitted voting bits). The miner MUST NOT roll version bits outside this mask.
* `unallocatedRewardSats`: The remaining unallocated satoshi budget (total block subsidy + mempool fees minus values of `requiredOutputs`) available for the miner's payout outputs. When set to `0`, all payouts are managed by the daemon in `requiredOutputs`, and the miner MUST submit `payoutOutputs = []`. When greater than `0`, the miner may allocate up to this satoshi budget in `payoutOutputs`.
* `scriptSigPrefix`: Mandatory scriptSig bytes (BIP 34 height push + optional daemon/fleet graffiti banner).
* `witnessReserved`: The 32-byte reserved value for BIP 141 witness commitment.
* `requiredOutputs`: Serialized Bitcoin transaction outputs (`TxOut`) that the miner MUST include in its constructed coinbase transaction (contains SegWit commitment, pool fees, and server-managed payouts).

#### 3.3 Share Submission & Verification Lifecycle
1. When a miner discovers a nonce satisfying its assigned difficulty target ($\text{SHA256d}(\text{header}) \le \text{target}$):
   * The miner packages the winning header parameters into `SubmitShare` (`nonce`, `ntime`, `version`, `extranonce`).
   * If `unallocatedRewardSats > 0`, the miner supplies its custom outputs in `payoutOutputs` (with $\sum \text{payoutOutputs}[j].nValue \le \text{unallocatedRewardSats}$).
   * If `unallocatedRewardSats == 0`, the miner leaves `payoutOutputs` empty (`[]`).
2. The companion daemon receives `SubmitShare` and returns `ShareResponse`:
   * If valid, `status = accepted`.
   * If the share satisfies the global network target ($\text{hash} \le \text{nbits}$), `blockFound = true`, and the daemon immediately submits the block to Bitcoin Core via `Mining.submitSolution()`.

#### 3.4 Minimal Client Profile (Resource-Constrained Embedded Profile)

For deeply resource-constrained microcontrollers (e.g., ESP32, RP2040, or bare-metal ASIC hashboard controllers with $\le 64\text{ KiB}$ available SRAM), Stratum Local defines a normative **Minimal Client Profile**.

##### 1. Session Initialization
A minimal client operates against a companion daemon configured in fleet mode (`unallocatedRewardSats = 0`), receiving pre-serialized payout outputs inside `requiredOutputs`. If a minimal client lacking wallet functionality receives a job with `unallocatedRewardSats > 0`, it MUST NOT hash the job.

##### 2. Client Extraction & Field Bypass
Under the Minimal Client Profile, the client firmware:
1. **Parses strictly 9 fields from `MiningJob`:**
   * `jobId` (UInt64)
   * `cleanJobs` (Bool)
   * `versionRollingMask` (UInt32)
   * `version` (UInt32)
   * `prevHash` (32 bytes Data)
   * `nbits` (UInt32)
   * `minNtime` (UInt32)
   * `merklePath` (List of 32-byte hashes)
   * `scriptSigPrefix` (Data)
2. **Ignores and bypasses:**
   * `unallocatedRewardSats` (Not read; miner creates no custom payouts)
   * `witnessReserved` (Not read; witness commitment is already inside `requiredOutputs`)
   * `requiredOutputs` (Treated as an opaque concatenated byte block; the client does NOT parse individual `TxOut` elements)

##### 3. Minimal Coinbase Assembly
The minimal client constructs the candidate coinbase by simple byte concatenation:
```
[4B nVersion=2] || [1B vinCount=1] || [36B prevout] ||
[VarInt scriptSigLen] || [scriptSigPrefix] || [extranoncePrefix] || [extranonce] ||
[4B nSequence=0xFFFFFFFF] ||
[VarInt voutCount = len(requiredOutputs)] || [requiredOutputs (verbatim)] ||
[1B witnessCount=1] || [1B stackItems=1] || [32B witnessReserved] ||
[4B nLockTime=0]
```
The client computes $\text{hash}_0 = \text{SHA256d}(\text{coinbaseTx})$ and folds it up `merklePath` to obtain the candidate block header Merkle root.

##### 4. Ultra-Compact Share Submission
Because payouts are server-managed, the client transmits an empty list for `payoutOutputs`:
```
SubmitShare {
    shareId:       101,
    jobId:         42,
    nonce:         0x12345678,
    ntime:         1743510000,
    version:       0x20000000,
    extranonce:    [0xaa, 0xbb, 0xcc, 0xd4],
    payoutOutputs: []
}
```
The serialized `SubmitShare` payload is **under 40 bytes**, fitting effortlessly into a single network frame.

##### 5. Hand-Rolled C Micro-Decoder (No Cap'n Proto Library Dependency)
Minimal clients do not require the standard Cap'n Proto C++ library or dynamic memory allocation (`malloc`). Because Cap'n Proto uses fixed struct offsets in 64-bit words, a micro-decoder can read `MiningJob` directly using static pointer offsets:

```c
// Direct static offset extraction for Minimal Client Profile (Unpacked Cap'n Proto)
typedef struct {
    uint64_t job_id;
    uint32_t version_mask;
    uint32_t version;
    const uint8_t *prev_hash;       // 32 bytes
    uint32_t nbits;
    uint32_t min_ntime;
    const uint8_t *merkle_branches; // count * 32 bytes
    uint32_t merkle_branch_count;
    const uint8_t *script_prefix;
    uint32_t script_prefix_len;
} MinimalJob;
```
This reduces the entire client-side parsing code to under 150 lines of C with **0 bytes of heap allocation**, perfectly suited for FreeRTOS and bare-metal hashboards.

---

### 4. Coinbase Transaction & Block Assembly

#### 4.1 Coinbase Construction Rules
The miner constructs the candidate coinbase transaction as follows:

```
[4 bytes: nVersion = 2]
[1 byte:  vin count = 1]
  [32 bytes: prevout hash = 0x00...00]
  [4 bytes:  prevout index = 0xFFFFFFFF]
  [VarInt:   scriptSig length]
    [Data:   scriptSigPrefix (BIP 34 height + optional server graffiti)]
    [Data:   extranoncePrefix (unique session prefix)]
    [Data:   extranonce (miner rolled counter + optional local graffiti)]
  [4 bytes:  nSequence = 0xFFFFFFFF]
[VarInt:  vout count = len(payoutOutputs) + len(requiredOutputs)]
  [TxOuts:   payoutOutputs... (Miner's payout addresses; empty if unallocatedRewardSats == 0)]
  [TxOuts:   requiredOutputs... (SegWit commitment, pool fees, server payouts)]
[1 byte:  witness count = 1]
  [VarInt:   witness stack items = 1]
    [32 bytes: witnessReserved (BIP 141)]
[4 bytes: nLockTime = 0]
```

The outputs of the candidate coinbase transaction MUST be constructed with all elements of `payoutOutputs` followed by all elements of `requiredOutputs` in their exact array order:
$$\text{TxOut}_{\text{total}} = \text{payoutOutputs} \,||\, \text{requiredOutputs}$$
This deterministic concatenation order guarantees that the server and client arrive at the identical serialized coinbase transaction byte stream without ambiguity.

#### 4.2 SegWit Witness Commitment Verification
In conformance with BIP 141, the coinbase transaction MUST contain a script output containing the witness commitment:
$$\text{witnessCommitment} = \text{SHA256d}(\text{witnessRoot} \,||\, \text{witnessReserved})$$

In Stratum Local, the server computes the witness commitment from the candidate mempool block and places the fully serialized `TxOut` into `requiredOutputs`:
```
scriptPubKey: OP_RETURN 0xaa21a9ed <32-byte witnessCommitment>
```
The miner does NOT need to parse transaction witness hashes; it merely includes `requiredOutputs` verbatim in the coinbase outputs.

#### 4.3 Merkle Root Derivation
The miner calculates the candidate block Merkle root by hashing the assembled coinbase transaction and folding it with `merklePath`:

$$\text{hash}_0 = \text{SHA256d}(\text{coinbaseTx})$$
$$\text{hash}_{i+1} = \text{SHA256d}(\text{hash}_i \,||\, \text{merklePath}[i])$$
$$\text{merkleRoot} = \text{hash}_N$$

---

### 5. Non-Custodial Pool Fee & Output Injection

Stratum Local enables mining pools and intermediary proxies to inject fee outputs while preserving the miner's sovereign control over remaining reward distributions and graffiti.

#### 5.1 Protocol Mechanics
1. **Fee Calculation:** If a pool or proxy charges a $1\%$ coordination fee on a block reward with total value $R_{\text{total}}$, the server calculates:
   $$V_{\text{fee}} = \lfloor R_{\text{total}} \times 0.01 \rfloor$$
   $$R_{\text{miner}} = R_{\text{total}} - V_{\text{fee}}$$
2. **Template Construction:**
   * The server appends a `TxOut` paying $V_{\text{fee}}$ to the pool's payout address into `requiredOutputs`.
   * The server sets `unallocatedRewardSats = R_miner` in `MiningJob`.
3. **Miner Output Construction:**
   * The miner specifies one or more `payoutOutputs` paying its own address(es).
   * The miner validates that:
     $$\sum_{j} \text{payoutOutputs}[j].nValue \le \text{unallocatedRewardSats}$$
4. **Cryptographic Invariance:**
   * If the miner attempts to remove or tamper with the pool's fee output, the coinbase transaction hash changes, the resulting Merkle root does not match `merklePath`, and the block header proof-of-work is rejected.
   * If the pool attempts to withhold or modify the miner's payout, the miner detects the discrepancy because `unallocatedRewardSats` does not equal expected totals, and the miner refuses to hash the job.

#### 5.2 Computational Complexity of Proxy Modification: $\mathcal{O}(1)$ Invariance
An essential property of Stratum Local is that intermediary proxies can inject fee outputs, rewrite payouts, or combine output streams with negligible computational cost ($\approx 1\text{--}2\,\mu\text{s}$ per template) without calculating any SHA-256 hashes or reconstructing transaction Merkle trees.

This follows from two Bitcoin consensus architectural invariants:
1. **Witness Commitment Invariance (BIP 141):**
   Under BIP 141, the coinbase transaction's `wtxid` is explicitly defined to be 32 zero bytes (`0x0000...0000`). Consequently, modifying, appending, or removing outputs from the coinbase transaction has **zero effect** on the witness transaction Merkle root (`witnessRoot`). The witness commitment output already present in `requiredOutputs`:
   $$\text{witnessCommitment} = \text{SHA256d}(\text{witnessRoot} \,||\, \text{witnessReserved})$$
   remains 100% valid and invariant. The proxy does not need to recompute or alter the SegWit commitment.
2. **Merkle Path Leaf 0 Independence:**
   The coinbase transaction is always Leaf 0 of the block's transaction Merkle tree. In Stratum Local, `MiningJob.merklePath` provides only the sibling branches needed to compute the Merkle root from Leaf 0 up to the root. Modifying coinbase outputs alters $\text{hash}_0 = \text{SHA256d}(\text{coinbaseTx})$, but does **not alter any hash in `merklePath`**.

Therefore, when a proxy injects a fee output into `requiredOutputs`, its processing workload is strictly:
* Appending the serialized `TxOut` bytes ($\approx 34$ bytes) to `requiredOutputs`.
* Decrementing `unallocatedRewardSats` by the fee satoshi amount.
* Re-emitting the `MiningJob` Cap'n Proto message.

This requires **0 SHA-256 hash operations and 0 Merkle tree traversals**, allowing an intermediary proxy running on low-power hardware (such as a Raspberry Pi or OpenWrt router) to serve thousands of miners with unnoticeable CPU load.

---

### 6. Consensus Pre-Validation via Bitcoin Core IPC

A critical vulnerability of legacy mining setups is that a misconfigured miner (e.g., bad BIP 34 height encoding, invalid SegWit commitment output, or exceeding block subsidy) may spend days or months hashing an invalid template without detecting the error until a block is solved and rejected by the network.

Stratum Local eliminates this risk by using Bitcoin Core's native Cap'n Proto IPC interface: `Mining.checkBlock(checkPow = false)`.

```
+----------------+                       +-------------------+                       +------------------+
| Stratum Local  |  SubmitShare (diff=1k)| Stratum Local Daemon| Mining.checkBlock   | Bitcoin Core     |
| Miner (Bitaxe) | --------------------> | (stratum-locald)    | (checkPow = false)  | (bitcoind)       |
|                |                       |                   | --------------------> |                  |
|                |                       | Reconstructs      |                       | Validates:       |
|                |                       | candidate block   |                       | - BIP 34 Height  |
|                |                       |                   |                       | - BIP 141 SegWit |
|                |                       |                   |                       | - Max Subsidy    |
|                |                       |                   | <-------------------- | - Script Legality|
|                |                       |                   | BlockValidationResult |                  |
|                | <-------------------- |                   | (isValid = true)      |                  |
|                | ShareResponse(accept) |                   |                       |                  |
+----------------+                       +-------------------+                       +------------------+
```

#### 6.1 Verification Flow & Normative Rate-Limiting

A naive proxy calling Bitcoin Core's consensus validation engine on every vardiff share would saturate node IPC bandwidth and trigger severe lock contention on `cs_main`. To prevent full node denial-of-service while preserving consensus guarantees, companion daemons MUST adhere to the following normative verification rules:

1. **Validation Caching Key:**
   The companion daemon maintains an in-memory cache of validated coinbase structures, keyed by:
   $$\text{ValidationKey} = \text{SHA256}(\text{jobId} \,||\, \text{sessionId} \,||\, \text{payoutOutputs})$$

2. **First-Share Pre-Validation (Mandatory Node Check):**
   Upon receiving the **first share** for a given `ValidationKey`, the daemon MUST reconstruct the full candidate `CBlock` and submit it to Bitcoin Core via the `mining.capnp` domain socket:
   ```cpp
   kj::AsyncIoContext ctx = kj::setupAsyncIo();
   capnp::EzRpcClient client("unix:/path/to/bitcoind.mining.sock");
   interfaces::Mining::Client mining = client.getMain<interfaces::Mining>();

   auto req = mining.checkBlockRequest();
   req.setBlock(serializedBlock);
   req.getOptions().setCheckPow(false); // Bypasses network PoW requirement!

   auto promise = req.send();
   auto resp = promise.wait(ctx.waitScope);
   if (!resp.getStatus().getIsValid()) {
       // Consensus rule violated! Reject share and flag diagnostic error
   }
   ```
   Bitcoin Core executes full consensus validation on the candidate block:
   * Verifies BIP 34 block height scriptSig encoding.
   * Verifies SegWit witness commitment root calculations.
   * Verifies total transaction fees and block subsidy math ($\sum \text{outputs} \le \text{subsidy} + \text{fees}$).
   * Verifies script legality and transaction structure.

   If Bitcoin Core confirms the block is valid, the daemon marks `ValidationKey` as **Validated**. If invalid, the daemon marks `ValidationKey` as **Rejected**, responds with `ShareStatus.invalidCoinbase`, and conveys the diagnostic string in `ShareResponse.reason`.

3. **Subsequent Share Verification (Local Fast-Path):**
   For all subsequent shares matching an already-validated `ValidationKey`, the companion daemon **MUST NOT call `Mining.checkBlock()`**. Instead, the daemon MUST validate the share locally:
   * **Header PoW Check:** $\text{SHA256d}(\text{header}) \le \text{workerTarget}$ (failures rejected with `ShareStatus.lowDifficulty`)
   * **Extranonce Bounds Check:** $\text{len}(\text{extranoncePrefix}) + \text{len}(\text{extranonce}) \le \text{maxScriptSigLen}$ (failures rejected with `ShareStatus.invalidCoinbase`)
   * **Version Roll Check:** $(\text{version} \oplus \text{job.version}) \ \& \ \sim\text{versionRollingMask} == 0$ (failures rejected with `ShareStatus.invalidVersion`)
   * **Timestamp Check:** $\text{job.minNtime} \le \text{ntime} \le (\text{systemTime} + 7200)$ (failures rejected with `ShareStatus.invalidTime`)

   This local arithmetic verification executes in $< 1\,\mu\text{s}$ per share, allowing a single companion daemon to service thousands of shares per second while generating strictly $1$ IPC pre-validation call per template update per miner.

#### 6.2 Node Shielding & Reactive Solution Relay
Stratum Local leverages the asynchronous event model of Bitcoin Core's `interfaces::Mining` while actively shielding the full node from IPC boundary hazards:

1. **Defensive Coinbase Validation (Full Node Crash Shield):**
   In multiprocess Bitcoin Core architectures, passing malformed or invalidly serialized coinbase transactions directly into `submitSolution()` across IPC can trigger internal deserialization exceptions in legacy node subsystems. 
   To protect full node stability, the Stratum Local companion daemon MUST perform local structural validation of the candidate coinbase transaction prior to calling `submitSolution()`:
   * Validates that `payoutOutputs` and `requiredOutputs` parse cleanly as standard Bitcoin `TxOut`s.
   * Validates satoshi arithmetic: $\sum \text{payoutOutputs}[j].nValue \le \text{unallocatedRewardSats}$.
   * Validates that the reconstructed coinbase hash $\text{hash}_0$ and `merklePath` derive the exact candidate block `merkleRoot`.
   Malformed submissions are rejected locally with `ShareStatus.invalidCoinbase`, ensuring that Bitcoin Core never encounters unhandled deserialization faults across IPC.

2. **Autonomous P2P Solution Relay:**
   When a winning share is submitted via `BlockTemplate.submitSolution()`, Bitcoin Core's `BlockTemplateImpl` automatically attaches the solved coinbase, computes the block header, and passes the candidate block to `chainman().ProcessNewBlock(force_processing = true, min_pow_checked = true)`.
   `ProcessNewBlock()` validates consensus, connects the block to the active chainstate tip, and **automatically broadcasts and relays the solved block across the global Bitcoin P2P network**. The Stratum Local companion daemon does not manage raw P2P connections or transaction reassembly.

3. **Reactive Tip Tracking & `interruptWait()` Cancellation:**
   * The daemon maintains an active `BlockTemplate.waitNext(BlockWaitOptions)` promise.
   * When a new block connects (either mined locally or received from the network), Bitcoin Core's internal condition variable (`m_tip_block_cv`) fires immediately, causing `waitNext()` to unblock with a fresh `BlockTemplate` for height $H+1$.
   * When switching to a newly arrived template, the daemon invokes `template.interruptWait()` on the retired template to cleanly cancel any pending wait requests.
   * If mempool transaction fees rise by more than `feeThreshold`, `waitNext()` resolves with a template update (`cleanJobs = false`), enabling downstream miners to switch to higher-fee candidate work without periodic polling.

4. **Multi-Version Upstream Compatibility (Bitcoin Core v31.0 vs v31.1/v32):**
   * In Bitcoin Core v31.1 and v32, upstream dropped legacy dummy transaction methods (`getCoinbaseRawTx`, `getCoinbaseCommitment`) and renumbered `BlockTemplate` methods, bumping `Init.makeMining` from `@2` to `@3`.
   * Stratum Local companion daemons SHOULD support both schemas by probing `makeMining @3` and falling back to `makeMining @2` (splicing raw coinbase transactions), ensuring seamless operation across both node generations while downstream mining devices remain isolated on the standard `stratum.capnp` wire protocol.

---

### 7. Template Sovereignty & Fleet Administration (The Two Consensus Boundaries)

#### 7.1 The Multi-Miner Fleet Challenge ("The 20-Miner Farm")
In practical home mining and small-scale farm deployments, an operator may run dozens of independent hashing units (e.g., 20 Bitaxe or BM1366 miners) connected to a single local Bitcoin Core node via a Stratum Local companion daemon (`stratum-locald`). 

Under a purely client-mandated open template model, the operator would be required to configure the Bitcoin payout address and soft fork voting policy on 20 individual device web interfaces. This introduces administrative friction, increased risk of address misconfiguration, and unnecessary exposure of cold storage addresses across numerous IoT devices.

Conversely, a rigidly closed model (such as SV1 or standard SV2 channels) prevents autonomous miners from directing their block rewards or participating in consensus upgrades.

Stratum Local resolves this without artificial delegation policy enumerations or fragile wire negotiations. Instead, operational boundaries are governed directly and mathematically by the consensus fields of each `MiningJob`.

#### 7.2 The Two Consensus Boundaries

| Consensus Dimension | Client-Managed (Autonomous) | Server-Managed (Delegated / Fleet-Wide) | Governing Consensus Field |
| :--- | :--- | :--- | :--- |
| **1. Coinbase Payout Allocation** | Miner constructs custom `TxOut`s in `SubmitShare.payoutOutputs` within the available satoshi budget. | Daemon injects cold storage `TxOut` in `MiningJob.requiredOutputs`. Miner submits empty `payoutOutputs`. | `unallocatedRewardSats` (Satoshi budget) |
| **2. Soft Fork Signaling** | Downstream miners roll permitted BIP 8/9 voting bits in `SubmitShare.version`. | Server locks voting bits to operator's choice; miners restricted to BIP 320 Overt AsicBoost. | `versionRollingMask` (Permitted bitmask) |

#### 7.3 Detailed Operational Mechanics

##### 1. Centralized Payout Management vs. Autonomous Payouts
Payout sovereignty is self-enforcing from the satoshi arithmetic of `unallocatedRewardSats`:
* **Zero-Configuration IoT Fleet (Server-Managed):**
  * The farm operator defines their cold storage payout address once in the companion daemon configuration (`stratum-local.conf`):
    ```toml
    [payout]
    address = "bc1q9xxxxxyyyyyzzzzz"
    ```
  * In each `MiningJob`, the daemon creates a `TxOut` paying the total block reward (subsidy + mempool fees minus any pool fee) to the configured cold address, appends it to `requiredOutputs`, and sets `unallocatedRewardSats = 0`.
  * Constrained miners embed `requiredOutputs` directly into the candidate coinbase. The miner's firmware requires **zero Bitcoin address formatting, Script encoding, or TxOut serialization code**.
  * In `SubmitShare`, the miner transmits an empty `payoutOutputs` list (`[]`), reducing the share payload to ~32 bytes.
* **Autonomous Miner (Client-Managed):**
  * The companion daemon is configured for sovereign mining, leaving the block reward unallocated by setting `unallocatedRewardSats` equal to the total reward (or total reward minus mandatory pool fee in `requiredOutputs`).
  * In `SubmitShare`, the miner specifies its own custom `payoutOutputs` (e.g., solo wallet, reward split, or Lightning payout), provided $\sum \text{payoutOutputs}[j].nValue \le \text{unallocatedRewardSats}$.

##### 2. Soft Fork Signaling & BIP 320 Overt AsicBoost
In Bitcoin consensus, block header version bits (BIP 8 / BIP 9) enable miners to signal readiness for protocol upgrades, while BIP 320 reserves a 16-bit range (`0x1fffe000`) for ASIC nonce expansion (Overt AsicBoost).
* **Locked / Server-Managed Signaling:**
  The daemon sets the base `version` with the operator's soft fork vote and restricts `versionRollingMask = 0x1fffe000`. Connected ASICs are restricted to rolling strictly the 16 AsicBoost bits. Any share modifying other version bits is rejected locally by the daemon.
* **Autonomous / Client-Elected Signaling:**
  If the operator chooses to delegate soft fork signaling to downstream miners, the daemon expands `versionRollingMask` to include active soft fork signaling bits (e.g. `0x1fffe000 | (1 << 2)`), allowing downstream miners to vote autonomously without daemon intervention.

##### 3. Graffiti Mechanics: Fleet Identity vs. Worker Tagging
Unlike protocols that introduce synthetic graffiti fields or rigid permission checks, Stratum Local recognizes that miners control their proof-of-work search entropy:
* **Fleet / Pool Identity:** The daemon bakes the fleet or pool identifier (e.g., `stratum-locald/0.1.0/MutatrumFarm`) into `MiningJob.scriptSigPrefix` immediately following the BIP 34 block height.
* **Device / Worker Tagging:** The miner chooses the bytes for `SubmitShare.extranonce`. Because `extranonce` is treated as an arbitrary binary slice with headroom up to `maxScriptSigLen - len(scriptSigPrefix) - len(extranoncePrefix)`, an individual miner (e.g., `Axe-07`) MAY embed custom ASCII graffiti or ASIC tags directly within its `extranonce` alongside rolling entropy without requiring dedicated protocol fields or server permission.

### 8. Extranonce Search Space & Prefix Allocation

#### 8.1 Normative Wire Invariants
1. **Opaque Prefix Assignment:** `RegisterResponse.extranoncePrefix` is an opaque byte sequence (`Data`) assigned by the server to the client.
2. **Uniqueness Invariant:** The server MUST guarantee that `extranoncePrefix` is unique among all concurrent active registrations sharing the current block template stream.
3. **Coinbase ScriptSig Assembly:** The client MUST construct the coinbase `scriptSig` as:
   $$\text{scriptSig} = \text{scriptSigPrefix} \,||\, \text{extranoncePrefix} \,||\, \text{extranonce}$$
4. **No Range Reservation:** The wire protocol explicitly eliminates static range reservation and size negotiation fields (`minExtranonceSize`, `extranonceSize`). The miner is free to roll any number of `extranonce` bytes provided the total scriptSig does not exceed `maxScriptSigLen` (default 100 bytes):
   $$\text{headroom} = \text{maxScriptSigLen} - \text{len}(\text{scriptSigPrefix}) - \text{len}(\text{extranoncePrefix})$$

#### 8.2 Reference Bridge Implementation: Stateless Rolling Counter (7-Bit Varints)
While the Stratum Local wire protocol treats `extranoncePrefix` and `extranonce` as opaque binary slices, server and bridge implementations require a scalable mechanism to allocate unique prefixes without database lookups, stateful range recycling, or search space fragmentation.

The **reference Stratum Local companion daemon (`stratum-locald`) and proxy implementation** implements prefix allocation using a stateless **atomic rolling counter** serialized as a **7-bit continuation varint (LEB128)**:

* **Atomic Monotonic Counter:**
  ```cpp
  std::atomic<uint64_t> m_next_client_id{0};
  uint64_t client_id = m_next_client_id.fetch_add(1);
  ```
* **7-Bit Continuation Encoding:**
  - Counter `0 .. 127`: Encoded in **1 byte** (`0xxxxxxx`).
  - Counter `128 .. 16,383`: Encoded in **2 bytes** (`1xxxxxxx 0xxxxxxx`).
  - Counter `16,384 .. 2,097,151`: Encoded in **3 bytes** (`1xxxxxxx 1xxxxxxx 0xxxxxxx`).

For small fleets and home LANs (up to 128 devices), the assigned prefix consumes **only 1 byte** on the wire and inside the Bitcoin coinbase transaction, preserving 94+ bytes of headroom for miner extranonce rolling and custom graffiti.

```c
// Reference helper for 7-bit continuation varint (LEB128) encoding
static inline size_t encode_varint7(uint64_t val, uint8_t *out)
{
    size_t len = 0;
    while (val >= 0x80) {
        out[len++] = (uint8_t)((val & 0x7f) | 0x80);
        val >>= 7;
    }
    out[len++] = (uint8_t)(val & 0x7f);
    return len;
}

static inline uint64_t decode_varint7(const uint8_t *in, size_t len, size_t *consumed)
{
    uint64_t val = 0;
    size_t shift = 0;
    for (size_t i = 0; i < len; ++i) {
        uint8_t b = in[i];
        val |= ((uint64_t)(b & 0x7f)) << shift;
        if (!(b & 0x80)) {
            if (consumed) *consumed = i + 1;
            return val;
        }
        shift += 7;
        if (shift >= 64) break;
    }
    if (consumed) *consumed = 0;
    return 0;
}
```

##### Hierarchical Multi-Tier Proxy Nesting
In the reference proxy architecture, intermediary proxies aggregate downstream miners hierarchically by appending their own local LEB128 varint counter to the upstream prefix:
$$\text{extranoncePrefix}_{\text{worker}} = \text{extranoncePrefix}_{\text{proxy}} \,||\, \text{varint7}(\text{localCounter})$$

Because 7-bit continuation varints are self-delimiting, proxies can nest arbitrarily without range tables or parent capacity clamping.

---

### 9. Share Difficulty Management (Vardiff)

Stratum Local uses an exact 32-byte difficulty boundary `target` (little-endian byte order) rather than a floating-point multiplier:
$$\text{SHA256d}(\text{header}) \le \text{target}$$

1. The initial target is communicated in `RegisterResponse.initialTarget`.
2. The server adjusts worker targets dynamically to maintain an optimal submission frequency (typically 5 to 15 seconds per share) using `SetTarget`:
   * High-hashrate ASICs receive smaller numerical targets (higher difficulty).
   * Low-power microcontrollers receive larger numerical targets (lower difficulty).
3. The client MUST immediately update its comparison target upon receipt of `SetTarget`. Shares generated under an old target during the propagation window SHOULD be evaluated gracefully under the previous target for up to 30 seconds.

---

## Protocol Comparison

| Metric / Feature | Stratum V1 (BIP draft) | Stratum V2 (SV2) | Stratum Local (This BIP) |
| :--- | :--- | :--- | :--- |
| **Transport Protocol** | Raw TCP Stream | Raw TCP Stream (Noise) | **Transport-Agnostic (WebSocket RECOMMENDED; 4-byte BE TCP for MCUs)** |
| **Ports Required for Open Templates** | 1 port (unsupported) | **3 ports** (Mining, JDP, TDP) | **1 single port** (Default `8336`) |
| **Wire Serialization** | ASCII JSON-RPC (Hex strings) | Custom binary frames | **Cap'n Proto (Unpacked zero-copy default)** |
| **Cryptographic Handshakes** | None | 3 Noise handshakes | Standard TLS optional (No Noise overhead) |
| **Transaction List Overhead** | None (Closed) | Full `wtxid` list (~96 KB) | **Merkle Path only (~384 bytes)** |
| **Coinbase Output Autonomy** | Closed (Pool only) | Closed in Standard/Extended; Open in JDP | **Native Open Template** |
| **Negotiated Sovereignty Delegation** | No (Rigidly closed) | Rigid split (Channel types) | **Self-enforcing boundaries (Open by default; delegate payouts or voting)** |
| **Minimal Client Profile** | Unsupported | Unsupported | **Native (payout delegation via `requiredOutputs`, ~40B shares, zero-alloc C micro-decoder)** |
| **Extranonce Allocation** | Static range reservation (`extranonce1/2`) | Channel slice allocation | **Opaque prefix delegation (No wire range reservation)** |
| **Fleet Zero-Config (20-Miner Farm)** | Must set address on 20 devices | Must set keys/tokens on 20 devices | **Zero device setup (Define payout once on companion daemon)** |
| **Consensus Pre-Validation** | No | No | **Yes (`Mining.checkBlock(checkPow=false)` with normative rate-limiting)** |
| **Non-Custodial Fee Injection** | No | Proprietary proxy logic | **Native via `requiredOutputs`** |
| **Microcontroller Suitability** | Poor (JSON heap fragmentation) | Extremely Poor for JDP (OOM risk) | **Excellent (Direct pointer offsets, 0 heap allocs)** |
| **Browser / Dashboard Mining** | Requires TCP bridge | Requires TCP bridge | **Native WebSocket in any browser** |

---

## Rationale

### 1. Why Binary WebSockets as the Recommended Binding?
* **Single-Port Multiplexing:** WebSockets provide structured message framing, length demarcations, and native Ping/Pong keepalives within a single standard TCP port.
* **Broad Ecosystem & Embedded Support:** Unlike complex framing protocols, WebSockets have mature, battle-tested, zero-allocation C implementations on embedded devices (e.g., `esp_websocket_client` in ESP-IDF), as well as native support in Node.js, Go, Rust, Python, and web browsers.
* **Operational Simplicity:** Avoids the multi-port firewall and routing configuration required by SV2's JDC architecture.

### 2. Why Cap'n Proto?
* **Zero-Copy Performance:** In-memory struct representation matches the wire format. Microcontrollers read fields directly by offset pointer arithmetic without parsing tokens or creating intermediary object trees.
* **Schema Evolution:** Field numbers (`@0`, `@1`, etc.) provide strict forward and backward compatibility, enabling future extensions without protocol breakage.
* **Alignment with Bitcoin Core IPC:** Bitcoin Core's `interfaces::Mining` interface uses Cap'n Proto over UNIX domain sockets. Using Cap'n Proto for Stratum Local creates seamless structural translation within companion daemons.

### 3. Deliberate Decoupling from Bitcoin Core's `mining.capnp`
Directly exposing Bitcoin Core's internal `mining.capnp` schema over the network was evaluated and explicitly rejected:
1. **Node Internal Churn vs. Embedded Firmware Stability:** Bitcoin Core's internal IPC interfaces are engineered for in-process or local domain socket IPC between Core daemons. They evolve across releases (e.g., dropping `getCoinbaseRawTx`, renumbering `Init.makeMining` from `@2` to `@3`, and modifying mempool weight structures between Core v31 and v32). Tightly coupling mining hardware firmware to Core's internal IPC would result in firmware breakage upon node software updates.
2. **Mempool Weight & Memory Protection:** `mining.capnp` contains full candidate block transaction vectors and mempool options (`BlockCreateOptions`, `BlockWaitOptions`), exceeding the memory capacity of embedded microcontrollers by orders of magnitude.
3. **The Semantic Bridge Architecture:** Stratum Local establishes `stratum.capnp` as an independent, frozen application layer protocol. The companion daemon (`stratum-locald`) acts as a bidirectional semantic bridge:
   * Upstream: Translates `interfaces::Mining` events (`waitNext()`, `submitSolution()`, `checkBlock()`) from `bitcoind`.
   * Downstream: Translates and broadcasts lightweight `stratum.capnp` messages to local miners.
This architecture keeps downstream mining devices 100% insulated from node-internal IPC evolution while providing full access to modern mining features.

### 4. Single-Packet Network Frame Efficiency (64-Bit Alignment & MTU Proof)
While Cap'n Proto is 64-bit aligned, Stratum Local is engineered so that candidate work distributions fit cleanly within a single unfragmented TCP packet under standard network Maximum Transmission Units (MTU).

* **Standard Ethernet / Wi-Fi MTU:** 1,500 bytes.
* **IPv4 + TCP Headers:** 40 bytes (minimum) to 52 bytes (with timestamps).
* **Maximum Segment Size (MSS):** Typically 1,448 bytes (IPv4) or 1,428 bytes (IPv6).
* **WebSocket Framing Overhead:** 2 to 4 bytes for unmasked server-to-client frames (RFC 6455).

A typical `MiningJob` with 12 to 14 Merkle branches (supporting $2^{12} = 4,096$ to $2^{14} = 16,384$ mempool transactions), a SegWit commitment output, and decomposed headers serializes to **~804 to 844 bytes**.

$$\text{Frame Utilization} = \frac{844\text{ bytes}}{1,448\text{ bytes}} \approx 58.3\%$$

This yields significant physical network advantages:
1. **Zero TCP Segmentation:** Every `MiningJob` transmits across the local Wi-Fi or Ethernet network in a **single unfragmented IP packet**.
2. **Zero Head-of-Line Reassembly:** Embedded microcontrollers (such as the ESP32) receive the entire job in a single network buffer, bypassing multi-packet TCP reassembly queues and reducing template propagation jitter.
3. **Headroom for Output Injection:** An intermediary proxy or pool can inject up to 15 additional `requiredOutputs` (at ~34 to 43 bytes per P2WPKH / P2TR output) before the message crosses the 1,448-byte single-packet boundary.

### 5. Why Unpacked Serialization as Default?
Cap'n Proto supports both unpacked stream framing and packed byte compression. Stratum Local designates **unpacked** serialization as the normative default because:
* Unpacked Cap'n Proto data words align directly with native memory words. An embedded microcontroller can map a struct directly over its network receive buffer and read fields with single-cycle pointer offsets.
* Packed encoding requires an active unpacking pass, copying data into an auxiliary scratch buffer and consuming valuable CPU cycles on low-frequency IoT cores.
* Because `MiningJob` messages already fit within a single 1,448-byte TCP MSS frame, the minor byte reduction from packing provides zero real-world network packet savings on local area networks.

### 6. Why a Minimal Client Profile for Microcontrollers?
Standard Cap'n Proto libraries rely heavily on C++ templates, exception handling, and dynamic memory allocations (`malloc`), which can cause heap fragmentation and out-of-memory crashes on RTOS-driven microcontrollers like the ESP32. 
The Minimal Client Profile allows hardware vendors to deploy a zero-allocation C parser in ~150 lines of code that accesses struct fields at static byte offsets, requiring less than 2 KiB of static buffer space.

---

## Backwards Compatibility

Stratum Local is an application-layer mining protocol and does not introduce consensus changes. It operates independently of existing Stratum V1 and Stratum V2 deployments.

Intermediary translation shims can easily bridge Stratum Local to legacy infrastructure:
* A `stratum-local-proxy` can ingest work from a legacy Stratum V1 pool or Stratum V2 pool and serve Stratum Local to downstream Bitaxe or local miners.
* A companion daemon (`stratum-locald`) connects locally to Bitcoin Core's `interfaces::Mining` domain socket and serves Stratum Local directly to LAN miners.

---

## Reference Implementation

* **Wire Schema:** The canonical Cap'n Proto schema is available in [bip-stratum-local/stratum.capnp](file:///home/mutatrum/workspace-mut/bips/bip-stratum-local/stratum.capnp).
* **Reference Companion Daemon:** A reference companion daemon implementation (`stratum-locald`) interfacing Bitcoin Core v32.x with Bitaxe hardware is maintained at `https://github.com/mutatrum/stratum-local`.
* **Embedded Micro-Decoder:** A reference zero-allocation C decoder (~150 LOC) implementing the Minimal Client Profile for ESP32 / FreeRTOS is provided alongside the reference daemon.

---

## Security Considerations

1. **Local Area Network Scope & TLS:** Cleartext WebSocket (`ws://`) and framed TCP (`stratum+tcp://`) transports are intended strictly for trusted local area networks or host-local loops. When communicating across untrusted networks or wide-area connections, TLS encryption (`wss://` or TLS-encapsulated TCP) MUST be enforced.
2. **Denial-of-Service & Frame Limits:** Companion daemons SHOULD enforce a maximum frame size of 64 KiB to prevent malicious clients from exhausting server memory.
3. **Coinbase Reward Overflows:** Servers MUST verify that $\sum \text{payoutOutputs} \le \text{unallocatedRewardSats}$. Any submission exceeding available reward satoshis MUST be rejected immediately with `ShareStatus.invalidCoinbase`.
4. **BIP 320 Version Rolling:** Daemons MUST verify that the rolled version bits in `SubmitShare.version` only modify bits permitted by `MiningJob.versionRollingMask`. Submissions altering non-standard consensus version bits MUST be rejected with `ShareStatus.invalidVersion`.
5. **Extranonce Collision Protection:** Daemons MUST ensure that `extranoncePrefix` values are unique among all active connected workers. If a server restarts, it MUST regenerate or increment session identifiers to prevent duplicate share collisions.

---
