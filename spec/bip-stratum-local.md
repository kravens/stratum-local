```
  BIP: ?
  Layer: API/RPC
  Title: Stratum Local: Binary Mining Protocol for Local Networks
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

This specification defines **Stratum Local**, a transport-agnostic binary mining protocol for local network miners, microcontrollers, and companion daemons interfacing with Bitcoin Core's Mining IPC.

Stratum Local separates message serialization from transport framing:
* **Message Layer:** All messages use unpacked Cap'n Proto binary serialization (`stratum.capnp`), decoupled from Bitcoin Core's internal node IPC.
* **Transport Bindings ([Appendix A](#appendix-a-transport-bindings-network-framing)):** Direct Framed TCP (`stratum+tcp://`) on port `8336` is the default. UDP Multicast (`stratum+mcast://`) provides one-way template distribution to many receivers on local farm subnets. Binary WebSockets (`stratum+ws://`, `stratum+wss://`) are optionally supported for browser environments.
* **Companion Observability ([Appendix C](#appendix-c-companion-http-json-observability-stream-informative)):** An optional informative JSON stream and REST endpoint providing human-readable transcoding for web dashboards and monitoring tools.

Stratum Local specifies:
1. **Autonomous and Delegated Templates:** Work distribution supports custom miner payout outputs and soft-fork version signaling, or delegated payouts so devices need no wallet configuration.
2. **Disjoint ScriptSig Partitions:** Opaque per-session scriptSig middle segments assigned during registration prevent proof-of-work search collisions across workers.
3. **Consensus Pre-Validation:** Intermediary daemons validate candidate coinbases on initial shares via Bitcoin Core's non-PoW validation interface (`checkBlock`), caching results to avoid repeated validation IPC calls.
4. **Constrained Device Profile:** Fixed-offset binary fields and byte-concatenated coinbases allow operation on constrained microcontrollers without dynamic memory allocation ([Appendix B](#appendix-b-minimal-embedded-profile-buffer-sizing)).

---

## Motivation

### Limitations of Existing Protocols

* **Stratum V1 (SV1):** Relies on line-delimited ASCII JSON-RPC with hexadecimal string encoding, increasing bandwidth and requiring dynamic memory allocation on microcontrollers. SV1 templates are closed; miners cannot construct custom payouts or verify consensus validity before finding a block.
* **Stratum V2 (SV2):** Designed primarily for public wide-area networks with Noise encryption. To negotiate open templates via the Job Declaration Protocol (JDP), a miner must manage multiple concurrent encrypted connections across separate ports, which introduces significant resource overhead for embedded devices.

### Full Node Architecture Evolution

Modern Bitcoin Core releases expose local multiprocess IPC interfaces (`interfaces::Mining`) rather than hosting network mining servers in-tree, necessitating a dedicated protocol between companion daemons and mining hardware.

Stratum Local is designed primarily for local area networks and companion daemons, but MAY be used over TLS (`stratum+tcps://`, `stratum+wss://`) on public networks.

### Non-Goals

The following domains are explicitly out of scope for Stratum Local:
1. **Pool Accounting and Payout Schemes:** Stratum Local specifies candidate work distribution, fee output injection, and proof-of-work share verification; it intentionally does not specify pool accounting models (e.g., PPLNS, FPPS) or miner balance tracking.
2. **Wide-Area Noise-Encrypted Overlay Networks:** Stratum Local is optimized for local networks, on-premise farms, and companion daemons. Multi-hop encrypted routing overlays on untrusted public WANs are addressed by protocols such as Stratum V2.
3. **In-Tree Bitcoin Core Mining Servers:** Bitcoin Core transitions mining server logic outside the node process; Stratum Local does not propose re-introducing network mining servers into Bitcoin Core.
4. **Consensus Rule Changes:** Stratum Local introduces no soft forks, hard forks, or consensus rule changes.

---

## Definitions and Conventions

* **Server / Companion Daemon:** The upstream endpoint providing block templates and ingesting proof-of-work shares. Typically a local companion daemon (`stratum-locald`) interfacing with Bitcoin Core, a pool, or an intermediary proxy.
* **Client / Miner:** The downstream endpoint executing proof-of-work (e.g., an ASIC control board, microcontroller, or mining software).
* **Open Template:** A candidate block template where header parameters and the Merkle branch are fixed by the server, but the miner constructs the coinbase outputs and rolls the `scriptSigTail`.
* **Delegated Template:** An operational mode where the server defines all coinbase outputs (`unallocatedRewardSats = 0`), allowing miners to hash without configuring wallet addresses.
* **Assigned Session Partition (`scriptSigBody`):** An opaque byte sequence assigned by the server to a client session during registration to guarantee disjoint search spaces across workers.
* **Consensus Pre-Validation:** The process of validating a candidate block constructed from a lower-difficulty share via Bitcoin Core's validation interface (`checkBlock(checkPow = false)`) before a block is solved.

The key words "MUST", "MUST NOT", "REQUIRED", "SHALL", "SHALL NOT", "SHOULD", "SHOULD NOT", "RECOMMENDED", "MAY", and "OPTIONAL" in this document are to be interpreted as described in RFC 2119.

---

## Specification

### 1. Message Encoding & Wire Schema

All Stratum Local messages are serialized using the Cap'n Proto binary encoding specification. Structs are serialized in unpacked segment form using little-endian byte ordering for numerical values.

The canonical schema is defined in [`bip-stratum-local/stratum.capnp`](bip-stratum-local/stratum.capnp):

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

# 1. Registration (Worker Handshake & ScriptSig Partition Negotiation)
struct RegisterRequest {
    userIdentity      @0 :Text;     # Application-defined worker or account identifier (e.g. "axe01")
    nominalHashRate   @1 :Float32;  # Estimated device hashrate in Hashes/sec (for initial vardiff)
    userAgent         @2 :Text;     # Client firmware/hardware model identifier (e.g. "ESP-Miner/2.15.0 (Bitaxe Gamma 801; BM1370)")
}

struct RegisterResponse {
    status            @0 :RegisterStatus;
    serverAgent       @1 :Text;     # Server software/version banner (e.g. "stratum-locald/0.1.0")
    sessionId         @2 :UInt32;   # Monotonic connection session identifier (valid if status == accepted)
    scriptSigBody     @3 :Data;     # Unique session partition assigned to device (valid if status == accepted)
    initialTarget     @4 :Data;     # 32-byte initial difficulty target (LE) (valid if status == accepted)
    maxScriptSigLen   @5 :UInt8 = 100; # Total scriptSig budget ceiling (BIP 34 standardness)
    rejectReason      @6 :Text;     # Diagnostic explanation if status != accepted (empty on accept)
    networkMagic      @7 :UInt32;   # 4-byte Bitcoin P2P message start in consensus wire order (LE: 0xD9B4BEF9 = mainnet)
}

enum RegisterStatus {
    accepted          @0;           # Handshake accepted; session active
    unauthorized      @1;           # Authentication failed (miner should NOT retry with same credentials)
    rejected          @2;           # Generic or policy rejection (miner inspects rejectReason)
}

# 2. Candidate Job Distribution
struct MiningJob {
    jobId                 @0 :UInt64;   # Monotonic job sequence ID
    cleanJobs             @1 :Bool;     # True = New chain tip, flush work immediately
    versionRollingMask    @2 :UInt32;   # Allowed rollable version bits (BIP 320 Overt AsicBoost + voting)

    # Header Consensus Fields
    version               @3 :UInt32;   # Base block version (little-endian)
    prevHash              @4 :Data;     # 32-byte previous block hash (consensus wire order, LE)
    nbits                 @5 :UInt32;   # Network difficulty target in compact format (LE)
    minNtime              @6 :UInt32;   # Minimum allowable block timestamp (unix seconds)
    height                @7 :UInt32;   # Block height being mined

    # Block Template Telemetry
    txCount               @8 :UInt32;   # Total transactions included in candidate block
    feesSats              @9 :UInt64;   # Total transaction fees in satoshis

    # Merkle Root Construction
    merklePath            @10 :List(Data);
                                        # Ordered intermediate Merkle branch hashes (deepest to root, internal SHA256d order)

    # Candidate Consensus Coinbase Constraints
    totalRewardSats       @11 :UInt64;  # Total candidate block reward in satoshis (subsidy + fees = coinbasevalue)
    unallocatedRewardSats @12 :UInt64;  # Remaining unallocated satoshis available for miner's payoutOutputs
                                        # (Invariant: unallocatedRewardSats = totalRewardSats - sum(requiredOutputs[i].nValue))
                                        # If 0: server manages payouts; miner submits empty payoutOutputs
                                        # If > 0: miner specifies payoutOutputs up to this budget
    scriptSigHead         @13 :Data;    # Mandatory BIP 34 block height push + optional server/fleet graffiti
    requiredOutputs       @14 :List(Data);
                                        # Mandatory serialized TxOuts (SegWit commitment, pool fees, server payouts)
}

# 3. Share Submission
struct SubmitShare {
    shareId           @0 :UInt32;   # Client sequence ID for ACK correlation
    jobId             @1 :UInt64;   # References MiningJob.jobId this solve was built upon
    
    # Solved Block Header Fields
    nonce             @2 :UInt32;   # Solved 32-bit nonce (LE)
    ntime             @3 :UInt32;   # Block timestamp used (>= minNtime, LE)
    version           @4 :UInt32;   # Full 32-bit candidate header version (conforming to versionRollingMask, LE)

    # Miner Coinbase Solution
    scriptSigTail     @5 :Data;     # Miner's rolled counter + optional local graffiti
    payoutOutputs     @6 :List(Data);
                                    # Serialized Bitcoin TxOuts paying the miner
                                    # (Sum of values must be <= unallocatedRewardSats; empty if unallocatedRewardSats == 0)
}

# 4. Share Feedback & Telemetry
struct ShareResponse {
    shareId           @0 :UInt32;   # Echoes SubmitShare.shareId
    jobId             @1 :UInt64;   # Echoes SubmitShare.jobId
    status            @2 :ShareStatus;
    reason            @3 :Text;     # Diagnostic string (e.g. "stale-prevhash", "invalid-merkle")
    blockFound        @4 :Bool;     # True if share met network nbits and was submitted to node
}

enum ShareStatus {
    accepted          @0;           # Valid share accepted for accounting
    staleShare        @1;           # Job replaced by new clean template
    duplicateShare    @2;           # Nonce already submitted
    lowDifficulty     @3;           # Share does not meet worker share target
    invalidCoinbase   @4;           # Coinbase violates reward, scriptSig, or consensus rules
    invalidVersion    @5;           # Version roll exceeds versionRollingMask
    invalidTime       @6;           # Header ntime violates minNtime or exceeds timestamp forward skew
    otherError        @7;
}

# 5. Difficulty Management (Vardiff)
struct SetTarget {
    target            @0 :Data;     # 32-byte difficulty boundary (LE)
}
```

#### 1.1 Normative Byte Order and Cryptographic Encodings

To prevent inter-platform inconsistencies and byte-swapping errors, all numerical values, cryptographic hashes, and difficulty targets adhere to the following byte-order specifications:

* **Numerical Scalar Fields (`UInt16`, `UInt32`, `UInt64`, `Float32`):** Serialized in little-endian byte order per Cap'n Proto unpacked segment rules.
* **Block Header Consensus Fields (`version`, `nbits`, `minNtime`, `height`, `nonce`):** Serialized in standard 32-bit little-endian byte order matching the 80-byte Bitcoin block header wire serialization.
* **`prevHash` (32 bytes):** Encoded in Bitcoin consensus internal byte order (little-endian byte array, matching the raw digest output of `SHA256d` and bytes 4..35 of the 80-byte block header).
* **`target` (32 bytes):** Encoded in 256-bit little-endian byte order. A proof-of-work share satisfies difficulty if and only if:
  $$\text{SHA256d}(\text{header}) \le \text{target}$$
  where both $\text{SHA256d}(\text{header})$ and $\text{target}$ are evaluated as 256-bit little-endian unsigned integers.
* **`merklePath`:** An ordered array of 32-byte intermediate Merkle branch hashes provided in internal SHA256d byte order (little-endian, matching the direct digest output of pairwise SHA256d hashing without byte reversal).

#### 1.2 Wire Precision and Field Invariants

* **Reward Balance Invariant:** The server MUST ensure that:
  $$\text{unallocatedRewardSats} = \text{totalRewardSats} - \sum_{i} \text{requiredOutputs}[i].nValue$$
  Downstream miners MAY verify that $\text{totalRewardSats} \ge \text{unallocatedRewardSats}$. In delegated mode, $\text{unallocatedRewardSats} = 0$, meaning the server allocates the entire candidate reward across required outputs.
* **Output Serialization (`requiredOutputs`, `payoutOutputs`):** Every element in `requiredOutputs` and `payoutOutputs` MUST be serialized as a standard Bitcoin `TxOut` structure without witness data:
  $$\text{TxOut} = [8\text{ bytes: } nValue \text{ (UInt64 LE)}] \,||\, [\text{CompactSize: } scriptPubKey\text{ length}] \,||\, [scriptPubKey\text{ bytes}]$$
* **Handling of Null vs. Empty Data Fields:** Cap'n Proto differentiates between null and zero-length `Data` pointers. In Stratum Local, implementations MUST treat null `Data` fields identically to empty byte slices (`[]`). Specifically:
  - `scriptSigHead`: MUST NOT be null or empty. The BIP 34 block height serialization MUST appear at the start of the assembled `scriptSig` as supplied by the server in `scriptSigHead`. Clients MUST NOT attempt to synthesize or alter BIP 34 height pushes independently.
  - `scriptSigBody`: When `RegisterResponse.status == accepted`, MUST NOT be null or empty.
* **`RegisterResponse` on Rejection:** When `RegisterResponse.status != accepted`, the server MUST omit or set `sessionId` to `0`, and set `scriptSigBody` and `initialTarget` to null/empty. Clients MUST NOT read or assume validity of session fields if `status != accepted`.
* **Maximum Message and Job Size Bounds:** 
  - Servers MUST NOT emit a `MiningJob` whose serialized `StratumMessage` envelope exceeds **16 KiB** (16,384 bytes). This bound ensures constrained clients can statically allocate receive buffers and reject oversized messages.
  - General application message frames MUST NOT exceed the 64 KiB framing limit defined in [Security Considerations](#security-considerations).

---

### 2. Protocol Operations & Lifecycle

```mermaid
sequenceDiagram
    autonumber
    participant M as Miner (Client)
    participant S as Companion Daemon (Server)
    participant N as Bitcoin Core (Node)

    Note over M,S: 1. TCP Connection (Default Port 8336)
    M->>S: RegisterRequest(userIdentity, nominalHashRate, userAgent)
    S-->>M: RegisterResponse(status=accepted, serverAgent, sessionId, scriptSigBody, initialTarget, networkMagic)

    Note over S,N: 2. Template Streaming
    N->>S: IPC waitNext() -> New Block Template

    Note over M,S: 3. Work Distribution
    S->>M: MiningJob(jobId, cleanJobs=true, prevHash, merklePath, unallocatedRewardSats, requiredOutputs, ...)

    Note over M: 4. Proof-of-Work Search
    Note over M: Miner constructs candidate coinbase & rolls scriptSigTail/nonce

    Note over M,S: 5. Share Submission
    M->>S: SubmitShare(shareId, jobId, nonce, ntime, version, scriptSigTail, payoutOutputs)

    Note over S,N: 6. Consensus Pre-Validation (First Share per Key)
    rect rgb(235, 245, 255)
        S->>N: IPC Mining.checkBlock(block, checkPow=false)
        N-->>S: BlockValidationResult{isValid: true}
    end

    S-->>M: ShareResponse(shareId, jobId, status=accepted, blockFound=false)

    opt Share Meets Network Target
        S->>N: IPC Mining.submitSolution(block)
        N-->>S: BlockSubmittedResult{isSuccess: true}
        S-->>M: ShareResponse(shareId, jobId, status=accepted, blockFound=true)
    end
```

#### 2.1 Registration Handshake
1. Upon connecting, the client MUST transmit `RegisterRequest` with device metadata (`userIdentity`, `nominalHashRate`, `userAgent`).
2. The server responds with `RegisterResponse`:
   * `status`: `RegisterStatus.accepted` on success, or a specific rejection code (`unauthorized`, `rejected`).
   * `serverAgent`: Server software/version banner (e.g. `"stratum-locald/0.1.0"`).
   * `rejectReason`: Diagnostic explanation if `status != accepted` (empty on `accepted`).
   * If `status == accepted`: establishes `sessionId`, `scriptSigBody`, `initialTarget`, `maxScriptSigLen`, and `networkMagic` (4-byte Bitcoin P2P message start in consensus wire order: `0xD9B4BEF9` for mainnet, `0x283F161C` for testnet4, `0x40CF030A` for signet, `0xDAB5BFFA` for regtest).
   * If `status == unauthorized`: authentication failed; the miner SHOULD NOT retry with the same credentials.
   * If `status == rejected`: generic or policy rejection; the miner inspects `rejectReason` and MUST disconnect or back off before reconnecting.
3. **Registration Lifecycle:** The client MUST transmit `RegisterRequest` exactly once per transport connection immediately after establishing the link. Clients MUST NOT transmit `RegisterRequest` mid-session. If registration fails or the client needs to re-negotiate worker identity, credentials, or target capabilities, it MUST disconnect and establish a new session. (See [Test Vector 2](bip-stratum-local/test-vectors.md#2-registerresponse) for the canonical data packing of `status`, `sessionId`, `maxScriptSigLen`, and `networkMagic`).
4. **Agent Formatting (BIP 14):** In line with Bitcoin P2P's `subver` convention ([BIP 14](https://github.com/bitcoin/bips/blob/master/bip-0014.mediawiki)), implementations SHOULD format `userAgent` and `serverAgent` strings using standard slash-delimited naming (`Name/Version (Comments)`), e.g., `"ESP-Miner/2.15.0 (Bitaxe Gamma 801; BM1370)"` or `"stratum-locald/0.1.0"`. Receivers MUST NOT reject connections solely due to unstructured or non-conforming agent strings.

#### 2.2 Job Distribution
When the chain tip advances or mempool transaction fees update, the server transmits `MiningJob`:
* `cleanJobs`: If `true`, the miner MUST immediately drop its active hashing queue and restart on this new template. If `false`, the miner MAY complete its active hardware roll or switch immediately to maximize transaction fee yields.
* `versionRollingMask`: Allowed rollable version bits (BIP 320 Overt AsicBoost + voting bits).
* `minNtime`: Minimum allowable block timestamp. Miners SHOULD initialize their candidate block header timestamp as $\text{ntime}_0 = \max(\text{systemTime}, \text{minNtime})$.
* `height`: Block height being mined (enabling dashboard display and validation of BIP 34 height in `scriptSigHead`).
* `txCount`: Total number of transactions included in the candidate block template (providing screen and dashboard displays with exact transaction counts without requiring full block parsing).
* `feesSats`: Total transaction fees in satoshis included in the candidate block template.
* `totalRewardSats`: Total candidate block reward in satoshis (subsidy + transaction fees).
* `unallocatedRewardSats`: Remaining unallocated satoshi budget available for miner payouts ($\text{unallocatedRewardSats} = \text{totalRewardSats} - \sum \text{requiredOutputs}[i].nValue$). When set to `0`, all payouts are managed by the server in `requiredOutputs`.
* `scriptSigHead`: Mandatory scriptSig bytes (BIP 34 height push + optional server banner).
* `requiredOutputs`: Mandatory serialized `TxOut` outputs (SegWit commitment, pool fees, server-managed payouts).

#### 2.3 Share Submission
When a miner finds a header meeting its assigned difficulty target ($\text{SHA256d}(\text{header}) \le \text{target}$):
1. The miner submits `SubmitShare` containing header parameters (`nonce`, `ntime`, `version`), rolled `scriptSigTail`, and custom `payoutOutputs`.
   * If `unallocatedRewardSats == 0`, `payoutOutputs` MUST be empty (`[]`).
   * If `unallocatedRewardSats > 0`, $\sum \text{payoutOutputs}[j].nValue \le \text{unallocatedRewardSats}$.
2. The server acknowledges with `ShareResponse`:
   * `status`: `accepted` if valid, or an error status code.
   * `blockFound`: Set to `true` if the share satisfies the global network target ($\text{hash} \le \text{nbits}$) and was relayed to the network.
3. **Pipelining and Shares in Flight:** Clients MAY pipeline share submissions asynchronously without waiting for sequential `ShareResponse` acknowledgments. Servers MUST support at least 16 concurrent unacknowledged shares in flight per session. Clients SHOULD limit unacknowledged shares to 16 to avoid client-side correlation overflow. Servers MUST emit exactly one `ShareResponse` per `SubmitShare` and MUST NOT send multiple acknowledgments for the same `shareId`.
4. **Stale and Invalid Shares:** If a client submits a share with an unknown `jobId`, or a `jobId` that has been superseded by a clean template (`cleanJobs = true`), the server MUST reject the share with `ShareStatus.staleShare`. If a share's `ntime` is less than `job.minNtime` or exceeds `systemTime + 7200` (forward clock skew), the server MUST reject the share with `ShareStatus.invalidTime`.

#### 2.4 Delegated Template Operation
When a client connects to a server managing payouts (`unallocatedRewardSats = 0`), the client does not construct custom payout outputs:
1. **Output Pass-Through:** The client treats `requiredOutputs` as an opaque byte slice, including them verbatim in the candidate legacy coinbase transaction ([Section 3.1](#31-candidate-legacy-coinbase-miner-hashing-merkle-root-derivation)) without deserializing individual `TxOut` records.
2. **Empty Submissions:** The client submits `SubmitShare` with an empty `payoutOutputs` list (`[]`), minimizing upstream wire overhead (typically under 40 bytes).
3. **Autonomous Guard Policy:** It is **RECOMMENDED** that constrained clients configured for delegated operation refrain from hashing jobs where `unallocatedRewardSats > 0`, as the client lacks configured wallet output scripts to claim the reward.

For constrained hardware implementations (such as embedded microcontrollers and ASIC control boards), detailed buffer sizing, memory constraints, and zero-allocation parsing guidelines are provided in [Appendix B](#appendix-b-minimal-embedded-profile-buffer-sizing).

---

### 3. Coinbase Transaction & Block Assembly

#### 3.1 Candidate Legacy Coinbase (Miner Hashing & Merkle Root Derivation)
To compute the coinbase transaction ID ($\text{hash}_0 = \text{txid}$) committed to Leaf 0 of the block Merkle tree, the candidate legacy coinbase transaction is constructed as follows:

```
[4 bytes: nVersion = 2]
[1 byte:  vin count = 1]
  [32 bytes: prevout hash = 0x00...00]
  [4 bytes:  prevout index = 0xFFFFFFFF]
  [CompactSize: scriptSig length]
    [Data:   scriptSigHead (BIP 34 height + optional server graffiti)]
    [Data:   scriptSigBody (unique session partition)]
    [Data:   scriptSigTail (miner rolled counter + optional local graffiti)]
  [4 bytes:  nSequence = 0xFFFFFFFF]
[CompactSize: vout count = len(payoutOutputs) + len(requiredOutputs)]
  [TxOuts:   payoutOutputs... (Miner's payout addresses; empty if unallocatedRewardSats == 0)]
  [TxOuts:   requiredOutputs... (SegWit commitment, pool fees, server payouts)]
[4 bytes: nLockTime = 0]
```

Outputs MUST be concatenated in deterministic order:
$$\text{TxOut}_{\text{total}} = \text{payoutOutputs} \,||\, \text{requiredOutputs}$$

All transaction length demarcations (`vin count`, `scriptSig length`, `vout count`, and individual `TxOut.scriptPubKey length`) MUST be serialized using standard Bitcoin **CompactSize** encoding (1 byte for values $< 253$; 3 bytes LE for values up to $65,535$).

#### 3.2 Extended Witness Coinbase Assembly (Server Solution Relay)
When a winning share meeting the network target is submitted via `SubmitShare`, the companion daemon reconstructs the full BIP 141 extended witness transaction for submission to Bitcoin Core (`submitSolution`):

```
[4 bytes: nVersion = 2]
[1 byte:  marker = 0x00]
[1 byte:  flag = 0x01]
[1 byte:  vin count = 1]
  [32 bytes: prevout hash = 0x00...00]
  [4 bytes:  prevout index = 0xFFFFFFFF]
  [CompactSize: scriptSig length]
    [scriptSigHead || scriptSigBody || scriptSigTail]
  [4 bytes:  nSequence = 0xFFFFFFFF (or non-final sequence if BIP 54 active)]
[CompactSize: vout count = len(payoutOutputs) + len(requiredOutputs)]
  [TxOuts:   payoutOutputs || requiredOutputs]
[1 byte:  witness count = 1]
  [VarInt:   witness stack items = 1]
    [32 bytes: witness reserved value (BIP 141)]
[4 bytes: nLockTime = 0 (or height - 1 if BIP 54 active)]
```

The companion daemon populates the BIP 141 witness reserved value directly from the node's block template (retained in its local template cache). Downstream miners only transmit `scriptSigTail` and `payoutOutputs`, leaving witness assembly entirely to the companion daemon.

* **Consensus Coinbase Invariants (BIP 54 & Locktime):** Under standard Bitcoin consensus rules, the candidate coinbase specifies `nSequence = 0xFFFFFFFF` and `nLockTime = 0`. However, if consensus soft-fork rules (such as BIP 54 Timewarp grace period rules) require height-locked coinbases, the companion daemon MUST set `nLockTime = height - 1` and a non-final sequence value (e.g., `0xFFFFFFFE`) when constructing the extended witness coinbase for `submitSolution`. This ensures that solo mining templates remain fully consensus-compliant under active soft forks without requiring firmware changes on downstream hashing hardware.

#### 3.3 SegWit Witness Commitment Verification
Under BIP 141, the coinbase transaction must commit to the witness root:
$$\text{witnessCommitment} = \text{SHA256d}(\text{witnessRoot} \,||\, \text{witnessReservedValue})$$

The server computes this commitment from candidate mempool transactions and the node's 32-byte witness reserved value, placing the fully serialized `TxOut` into `requiredOutputs`:
```
scriptPubKey: OP_RETURN 0xaa21a9ed <32-byte witnessCommitment>
```
The miner includes `requiredOutputs` verbatim without parsing transaction witness trees.

#### 3.4 Merkle Root Derivation
The miner derives the block header Merkle root by hashing the candidate legacy coinbase transaction and folding it with `merklePath`:
$$\text{hash}_0 = \text{SHA256d}(\text{legacyCoinbaseTx})$$
$$\text{hash}_{i+1} = \text{SHA256d}(\text{hash}_i \,||\, \text{merklePath}[i])$$
$$\text{merkleRoot} = \text{hash}_N$$

Each 32-byte element of `merklePath` is provided in internal SHA256d byte order (little-endian binary representation, matching the direct output of `SHA256d`). The pairwise folding operation concatenates intermediate 32-byte hashes without byte-swapping. The resulting `merkleRoot` is placed directly into bytes 36..67 of the 80-byte candidate block header in internal byte order.

---

### 4. Non-Custodial Fee & Output Injection

Stratum Local enables pools and intermediary proxies to inject coordination fee outputs while allowing miners to direct remaining block rewards:

1. **Fee Calculation:** For a fee rate $f$ on block reward $R_{\text{total}}$:
   $$V_{\text{fee}} = \lfloor R_{\text{total}} \times f \rfloor, \quad R_{\text{miner}} = R_{\text{total}} - V_{\text{fee}}$$
2. **Template Construction:** The server sets `totalRewardSats = R_total`, adds a `TxOut` paying $V_{\text{fee}}$ into `requiredOutputs`, and sets `unallocatedRewardSats = totalRewardSats - \sum \text{requiredOutputs}[i].nValue` ($= R_{\text{miner}}$).
3. **Miner Output Construction:** The miner adds custom `payoutOutputs` satisfying $\sum \text{payoutOutputs}[j].nValue \le \text{unallocatedRewardSats}$.
4. **Consensus Invariance:**
   * **Witness Commitment Invariance (BIP 141):** The coinbase `wtxid` is defined as 32 zero bytes. Modifying coinbase outputs does not alter the witness root (`witnessRoot`).
   * **Merkle Path Invariance:** The coinbase transaction is Leaf 0. Modifying coinbase outputs changes $\text{hash}_0$ but leaves all intermediate sibling hashes in `merklePath` invariant.
   Proxies can inject fee outputs by appending serialized `TxOut`s and adjusting `unallocatedRewardSats` with zero SHA-256 or Merkle tree recomputations.

---

### 5. Consensus Pre-Validation via Node IPC

To detect coinbase formatting errors before solving a block, companion daemons pre-validate candidate blocks using Bitcoin Core's `Mining.checkBlock(checkPow = false)` IPC interface.

#### 5.1 Verification Flow & Rate-Limiting
To prevent full node validation bottlenecks, companion daemons MUST enforce caching:

1. **Validation Caching Key:**
   The daemon caches validation results keyed by:
   $$\text{ValidationKey} = \text{SHA256}(\text{jobId} \,||\, \text{sessionId} \,||\, \text{payoutOutputs})$$
   In delegated fleet mode (`unallocatedRewardSats == 0`), `payoutOutputs` is empty, collapsing the key to $\text{ValidationKey} = \text{SHA256}(\text{jobId} \,||\, \text{sessionId})$. Furthermore, since all workers under delegated fleet operation share identical server-defined outputs, the companion daemon MAY cache pre-validation across the entire fleet keyed simply by $\text{SHA256}(\text{jobId})$.

2. **First-Share Validation (Synchronous Verification):**
   Upon receiving the first share for a given `ValidationKey`, the daemon reconstructs the candidate block and submits it to Bitcoin Core for consensus validation with PoW checking disabled (`checkPow = false`). Core verifies transaction structure, BIP 34 height encoding, BIP 141 commitments, and subsidy bounds (see Bitcoin Core block validation rules).

   The daemon completes this verification synchronously before transmitting `ShareResponse`. Servers MUST NOT emit multiple `ShareResponse` acknowledgments for the same `shareId`. If valid, `ValidationKey` is cached as valid and the share is accepted. If invalid, `ValidationKey` is cached as invalid and the share is rejected with `ShareStatus.invalidCoinbase`.

3. **Subsequent Share Verification (Fast Path):**
   Subsequent shares matching an already-validated `ValidationKey` MUST NOT trigger node IPC calls. The daemon verifies the share locally:
   * **PoW Check:** $\text{SHA256d}(\text{header}) \le \text{workerTarget}$ (rejection: `lowDifficulty`)
   * **ScriptSig Bounds:** $\text{len}(\text{scriptSigHead}) + \text{len}(\text{scriptSigBody}) + \text{len}(\text{scriptSigTail}) \le \text{maxScriptSigLen}$ (rejection: `invalidCoinbase`)
   * **Version Roll Check:** $(\text{version} \oplus \text{job.version}) \ \& \ \sim\text{versionRollingMask} == 0$ (rejection: `invalidVersion`)
   * **Timestamp Check:** $\text{job.minNtime} \le \text{ntime} \le (\text{systemTime} + 7200)$ (rejection: `invalidTime`)
   If `ValidationKey` is marked invalid in the cache, subsequent shares are rejected immediately on the local path with `ShareStatus.invalidCoinbase`.

4. **Local Structural Checks Before IPC:**
   Before transmitting candidate blocks across IPC via `checkBlock`, the companion daemon MUST perform local structural validation (verifying CompactSize lengths, confirming $\sum \text{payoutOutputs} \le \text{unallocatedRewardSats}$, and asserting that total scriptSig length does not exceed `maxScriptSigLen`). Client submissions that fail local structural checks MUST be rejected immediately without invoking node IPC.

5. **Verification Pipeline and IPC Resilience:**
   Share processing MUST follow a strict ordered pipeline:
   1. *Local Structural & PoW Verification:* Verify basic wire limits, target difficulty, scriptSig length, version roll mask, and timestamps.
   2. *Cache Query:* If `ValidationKey` is already cached as valid, transmit `ShareResponse(status = accepted)` immediately on the fast path. If cached as invalid, reject with `ShareStatus.invalidCoinbase`.
   3. *Synchronous Node IPC Verification:* On a cache miss, invoke Bitcoin Core's `checkBlock(checkPow = false)` before transmitting `ShareResponse`. Caching the result ensures that node IPC latency (~1–3 ms) is incurred at most once per unique template.
   4. *IPC Unavailability Fallback:* If Bitcoin Core's IPC interface is temporarily unreachable or reconnecting, the companion daemon SHOULD NOT drop or reject valid worker shares. The daemon SHOULD evaluate the share on local structural checks alone and accept it provisionally for accounting (or MAY reject with `ShareStatus.otherError` if strict node validation is mandated by server policy), while buffering any candidate solution blocks ($\text{hash} \le \text{nbits}$) for submission immediately upon IPC reconnection.

#### 5.2 Solution Submission
When a share satisfies the network target ($\text{hash} \le \text{nbits}$):
1. The daemon submits the solved block to Bitcoin Core via `submitSolution()`.
2. Bitcoin Core validates consensus and relays the block across the P2P network.
3. The daemon returns `ShareResponse` with `blockFound = true`.

---

### 6. Operational Modes: Autonomous vs. Delegated Payouts

Stratum Local accommodates both autonomous solo miners and centralized fleets within a single protocol definition:

| Operational Dimension | Autonomous Mode | Delegated Fleet Mode | Consensus Control Field |
| :--- | :--- | :--- | :--- |
| **Coinbase Payouts** | Miner defines custom `TxOut`s in `SubmitShare.payoutOutputs`. | Daemon supplies payout in `MiningJob.requiredOutputs`. Miner submits empty `payoutOutputs`. | `unallocatedRewardSats` |
| **Soft Fork Signaling** | Downstream miners roll permitted version bits in `SubmitShare.version`. | Server fixes base `version`; miners restricted to BIP 320 Overt AsicBoost. | `versionRollingMask` |

#### 6.1 Payout Configuration
* **Delegated Fleet Mode:** The operator configures a payout address on the companion daemon. In each `MiningJob`, the daemon inserts the payout `TxOut` into `requiredOutputs` and sets `unallocatedRewardSats = 0`. Miners include `requiredOutputs` verbatim and submit `payoutOutputs = []`.
* **Autonomous Mode:** The daemon leaves reward satoshis unallocated (`unallocatedRewardSats > 0`). The miner constructs its own `payoutOutputs` up to this satoshi budget.
* **Reward & Fee Accounting Triad:** Each `MiningJob` communicates the exact economic and allocation structure of the block through three scalar fields: `totalRewardSats` (total candidate block reward ceiling = subsidy + transaction fees), `feesSats` (total transaction fees in satoshis), and `unallocatedRewardSats` (the portion available for the miner). Clients derive block subsidy without hardcoded halving arithmetic ($\text{subsidy} = \text{totalRewardSats} - \text{feesSats}$) and calculate the server/pool fee retention ($\text{poolTake} = \text{totalRewardSats} - \text{unallocatedRewardSats}$).

#### 6.2 Version Rolling & Soft Fork Voting
* **Standard AsicBoost:** The daemon sets `versionRollingMask = 0x1fffe000` (BIP 320), restricting miners to rolling the 16 AsicBoost bits.
* **Delegated Voting:** To delegate soft fork signaling to miners, the daemon unmasks additional version bits (e.g., BIP 8/9 signaling bits) in `versionRollingMask`.
* **Mask Enforcement:** Downstream miners MUST NOT alter any version bits where the corresponding bit in `versionRollingMask` is 0. If a submitted share modifies version bits outside `versionRollingMask`, the daemon MUST reject the share with `ShareStatus.invalidVersion`.
* **Policy Guidance:** Exposing signaling bits in `versionRollingMask` is an optional server policy choice. Companion daemons and pools SHOULD restrict `versionRollingMask` to BIP 320 AsicBoost (`0x1fffe000`) by default, managing consensus signaling centrally via the base `version` field, unless the operator intentionally delegates hashpower-weighted voting to downstream workers (such as in sovereign solo mining setups).

#### 6.3 ScriptSig Graffiti
* **Fleet Identifier:** The daemon controls and reserves the leading scriptSig bytes in `MiningJob.scriptSigHead` (enforcing the mandatory BIP 34 block height push and optional pool banner).
* **Worker Tagging:** The miner controls the trailing bytes inside `SubmitShare.scriptSigTail` (local rolled nonce counter + optional miner graffiti), subject to `maxScriptSigLen`.
* **Graffiti Budget Control:** A companion daemon or pool wishing to restrict or forbid miner graffiti MAY constrain `maxScriptSigLen` during registration to the exact byte budget needed for the required height, partitions, and minimal 4-byte rolled counter ($\text{maxScriptSigLen} = \text{len}(\text{scriptSigHead}) + \text{len}(\text{scriptSigBody}) + 4$).

---

### 7. ScriptSig Slicing & Partition Assignment

#### 7.1 Wire Invariants
1. `RegisterResponse.scriptSigBody` is an opaque byte sequence assigned by the server.
2. The server MUST ensure that `scriptSigBody` is unique among all concurrent active sessions sharing a template stream.
3. The client MUST construct `scriptSig` as:
   $$\text{scriptSig} = \text{scriptSigHead} \,||\, \text{scriptSigBody} \,||\, \text{scriptSigTail}$$
4. Total `scriptSig` length MUST NOT exceed `maxScriptSigLen` (default 100 bytes).

#### 7.2 Session Partition Allocation Strategies
The server MUST allocate distinct, disjoint `scriptSigBody` byte sequences across all concurrent active sessions sharing a template stream to ensure disjoint proof-of-work search spaces across workers.

The specific scheme used by the server to generate unique partitions is an internal implementation detail, provided the resulting total scriptSig fits within the available scriptSig budget (`maxScriptSigLen`). For example, servers MAY allocate unique partitions using a monotonic atomic counter encoded with 7-bit continuation varints (LEB128):
* Values `0 .. 127`: Encoded in 1 byte.
* Values `128 .. 16,383`: Encoded in 2 bytes.
* Values `16,384 .. 2,097,151`: Encoded in 3 bytes.

Intermediary proxies can nest partitions hierarchically by appending their own local counter:
$$\text{scriptSigBody}_{\text{worker}} = \text{scriptSigBody}_{\text{proxy}} \,||\, \text{varint}(\text{workerId})$$

---

### 8. Share Difficulty Management (Vardiff)

Stratum Local uses an exact 32-byte difficulty boundary `target` (little-endian byte order):
$$\text{SHA256d}(\text{header}) \le \text{target}$$
Both the candidate header double-SHA256 hash and `target` are evaluated as 256-bit little-endian unsigned integers.

1. The initial target is communicated in `RegisterResponse.initialTarget`, computed from the worker's reported `nominalHashRate` to target standard share submission intervals (typically 10 to 20 seconds).
2. The server adjusts worker targets dynamically using `SetTarget`.
3. The client MUST update its comparison target upon receipt of `SetTarget`. Shares generated under a previous target during propagation SHOULD be evaluated gracefully for up to 30 seconds.
4. **Session Scope:** `SetTarget` operates on a **per-connection / per-session** basis. Once received, the target applies immediately to all subsequent shares evaluated across that transport connection until another `SetTarget` is received. It is completely decoupled from individual `MiningJob` template updates.

---

### 9. Transport Layer

Stratum Local strictly decouples application-layer message serialization from network transport framing. Direct Framed TCP (`stratum+tcp://`) on port `8336` is the normative default transport for mining hardware and companion daemons.

Full framing profiles and network bindings—including Direct Framed TCP, UDP Multicast for high-density mining farms, and Binary WebSockets for web applications—are specified in [Appendix A: Transport Bindings & Network Framing](#appendix-a-transport-bindings-network-framing).

For web dashboards, mobile applications, and local monitoring utilities, an informative JSON companion stream and REST polling endpoint are specified in [Appendix C: Companion HTTP & JSON Observability Stream](#appendix-c-companion-http-json-observability-stream-informative).

---

## Protocol Comparison

| Metric / Feature | Stratum V1 | Stratum V2 (SV2) | Stratum Local |
| :--- | :--- | :--- | :--- |
| **Transport Protocol** | Raw TCP Stream | TCP with Noise encryption | Framed TCP (Default), UDP, or WebSockets ([Appendix A](#appendix-a-transport-bindings-network-framing)) |
| **Ports for Open Templates** | N/A (Closed) | 3 ports (Mining, JDP, TDP) | 1 single port (TCP default; optional multicast on LAN) |
| **Serialization** | ASCII JSON-RPC | Binary frames | Cap'n Proto (Unpacked) |
| **Transaction List Overhead** | None (Closed) | Full `wtxid` list (~96 KB) | Merkle Path only (~384 bytes) |
| **Coinbase Output Autonomy** | Closed | Closed (Standard/Extended); Open (JDP) | Configurable via `unallocatedRewardSats` |
| **Consensus Pre-Validation** | No | No | Yes (`Mining.checkBlock`) |
| **Non-Custodial Fee Injection** | No | Custom proxy logic | Native via `requiredOutputs` |
| **Embedded Client Footprint** | Dynamic JSON parsing | Complex multi-role state machine | Zero-allocation pointer offsets |

---

## Rationale

### 1. Direct Framed TCP with Unpacked Serialization
Direct Framed TCP (`stratum+tcp://`) avoids the framing overhead of HTTP handshakes and WebSocket masks. Unpacked Cap'n Proto serialization provides fixed 64-bit word alignments, enabling static buffer reads on local networks.

### 2. Cap'n Proto Encoding and Node Decoupling
Stratum Local defines its own schema (`stratum.capnp`) rather than exposing Bitcoin Core's internal `mining.capnp` directly. This decouples hardware firmware from internal node IPC revisions across Bitcoin Core releases, while avoiding the transfer of full mempool transaction vectors over mining links.

### 3. UDP Multicast for Local Farms
Transmitting template updates sequentially over large numbers of unicast TCP connections introduces propagation delay during chain tip updates. Multicasting `MiningJob` datagrams delivers templates to farm subnets simultaneously, minimizing stale work.

### 4. Public Network Operation
While optimized for local networks and companion daemons, Stratum Local MAY be used across public networks by encapsulating connections in TLS (`stratum+tcps://`, `stratum+wss://`) on port `8337`, providing confidentiality and authentication without protocol-level changes.

---

## Backwards Compatibility

Stratum Local is an application-layer mining protocol and introduces no consensus changes. It operates independently of existing Stratum V1 and Stratum V2 deployments. Intermediary translation shims can bridge Stratum Local to legacy pools or mining software. For implementers constructing translation bridges, see the informative [Field Translation Reference](bip-stratum-local/translation-reference.md).

---

## Reference Implementation

* **Reference Companion Daemon:** Reference daemon implementation (`stratum-locald`) interfacing Bitcoin Core with local mining hardware: <https://github.com/mutatrum/stratum-local>.

### Auxiliary Files

The following auxiliary files accompany this specification in the [`bip-stratum-local/`](bip-stratum-local/) directory:
* **Canonical Wire Schema:** Cap'n Proto schema: [`bip-stratum-local/stratum.capnp`](bip-stratum-local/stratum.capnp).
* **Protocol Test Vectors:** Comprehensive normative binary and annotated JSON test vectors: [`bip-stratum-local/test-vectors.md`](bip-stratum-local/test-vectors.md).
* **Field Translation Reference:** Informative mapping guide for Stratum V1 and Stratum V2 shims: [`bip-stratum-local/translation-reference.md`](bip-stratum-local/translation-reference.md).
* **Companion JSON Specification:** Informative companion JSON stream and REST telemetry specification: [`bip-stratum-local/companion-json.md`](bip-stratum-local/companion-json.md).

---

## Test Vectors

Normative wire test vectors for all protocol messages (including 4-byte BE length prefix transport framing, Cap'n Proto single-segment stream headers, root pointers, struct data words, and annotated deconstructed byte arrays) are provided in:
* **Protocol Test Vectors:** [bip-stratum-local/test-vectors.md](bip-stratum-local/test-vectors.md).

---

## Security Considerations

1. **Local Network Scope & WAN Security:** Cleartext framed TCP (`stratum+tcp://`) and UDP Multicast (`stratum+mcast://`) are intended strictly for trusted local area networks. For wide-area or internet routing, TLS encryption (TLS-encapsulated TCP `stratum+tcps://` or Binary WebSockets `stratum+wss://` on port `8337`) MUST be enforced.
2. **Denial-of-Service Limits:** Companion daemons SHOULD enforce a maximum frame size of 64 KiB to prevent malicious clients from exhausting server memory.
3. **Reward Bounds:** Servers MUST verify that $\sum \text{payoutOutputs} \le \text{unallocatedRewardSats}$. Submissions exceeding available reward satoshis MUST be rejected with `ShareStatus.invalidCoinbase`.
4. **Version Rolling:** Daemons MUST verify that rolled version bits conform to `MiningJob.versionRollingMask`. Submissions altering disallowed consensus version bits MUST be rejected with `ShareStatus.invalidVersion`.
5. **Partition Uniqueness:** Daemons MUST ensure that `scriptSigBody` values are unique among all active connected workers. If a daemon restarts, it MUST regenerate session identifiers to prevent duplicate share collisions.

---

<a id="appendix-a"></a>
## Appendix A: Transport Bindings & Network Framing

Stratum Local supports multiple network transport bindings to accommodate bare-metal microcontrollers, high-density industrial farms, and browser-based monitoring dashboards. All bindings encapsulate identical unpacked Cap'n Proto `StratumMessage` payloads.

### A.0 URI Schemes & Transport Identification

Mining endpoints and hardware configurations MUST use the following canonical URI schemes to identify transport bindings:

| URI Scheme | Transport Protocol | Default Port | Description |
| :--- | :--- | :--- | :--- |
| `stratum+tcp://[user@]host[:port]` | Direct Framed TCP | `8336` | Cleartext framed TCP for trusted local area networks. |
| `stratum+tcps://[user@]host[:port]` | Direct Framed TCP (TLS) | `8337` | TLS-encapsulated framed TCP for wide-area routing. |
| `stratum+mcast://group_ip[:port]` | UDP Multicast | `8336` | One-way candidate job distribution across local farm subnets. |
| `stratum+ws://[user@]host[:port][/path]` | Binary WebSocket | `8336` | Cleartext WebSocket transport for local dashboards and proxies. |
| `stratum+wss://[user@]host[:port][/path]` | Binary WebSocket (TLS) | `8337` | Secure WebSocket transport for remote dashboards and WAN proxies. |
| `ws://host[:port]/ws/json` | JSON WebSocket (Informative) | `8338` / `8336` | Cleartext UTF-8 JSON telemetry stream with `_meta` helpers ([Appendix C](#appendix-c-companion-http-json-observability-stream-informative)). |
| `wss://host[:port]/ws/json` | JSON WebSocket (TLS, Informative) | `8337` | TLS-secured UTF-8 JSON telemetry stream with `_meta` helpers ([Appendix C](#appendix-c-companion-http-json-observability-stream-informative)). |

If the port is omitted from the URI, the client MUST assume the default port specified in the table above.

### A.1 Direct Framed TCP (`stratum+tcp://`, `stratum+tcps://`) (Normative Default)

Direct Framed TCP is the primary transport for Stratum Local, optimized for resource-constrained microcontrollers, ASIC control boards, and local companion daemons:

* **Default Ports:** `8336` (cleartext on local area networks); `8337` (TLS-encapsulated TCP).
* **Framing:** Every message is framed with a **4-byte big-endian length prefix** (standard network byte order) denoting the byte length $L$ of the payload:
  ```
  [4 bytes: Message Length L (Big-Endian UInt32)] [L bytes: Unpacked Cap'n Proto StratumMessage]
  ```
* **Serialization:** The payload MUST be serialized as an **unpacked** Cap'n Proto message stream (segment table followed by 64-bit aligned segment words). Unpacked serialization allows microcontrollers to parse fields directly from the receive buffer without decompression or dynamic heap allocations.
* **Keepalives:** Implementations SHOULD enable TCP keepalives (`SO_KEEPALIVE`). On embedded platforms using lwIP (e.g., ESP32), socket options for idle intervals (`TCP_KEEPIDLE = 60`, `TCP_KEEPINTVL = 10`, `TCP_KEEPCNT = 3`) SHOULD be configured to maintain connections through NAT gateways.
* **Connection Lifecycle:** 
  1. The client establishes a TCP socket connection to the server on port `8336` (or `8337` with TLS).
  2. The client transmits a framed `RegisterRequest`.
  3. The server responds with a framed `RegisterResponse`.
  4. Work distribution (`MiningJob`), share submission (`SubmitShare`), feedback (`ShareResponse`), and difficulty adjustments (`SetTarget`) are multiplexed over the established bidirectional TCP connection using length-prefixed frames.

### A.2 Optional Farm Distribution: UDP Multicast (`stratum+mcast://`)

On local networks with many workers, servers MAY broadcast `MiningJob` messages over UDP multicast as a single transmission to all receivers on the subnet:

* **Multicast Group:** Administratively scoped IPv4 multicast (RFC 2365, e.g., `239.255.83.36:8336`) or IPv6 site-local multicast (e.g., `ff05::8336`).
* **Datagram Framing:** Each UDP datagram encapsulates exactly one **unpacked** Cap'n Proto `StratumMessage` envelope containing a `MiningJob`. The message MUST fit within a single unfragmented Ethernet MTU (1,500 bytes). No length prefix is required as UDP preserves datagram boundaries natively.
* **Unicast Operations:** Handshake registration (`RegisterRequest` / `RegisterResponse`), share submissions (`SubmitShare`), feedback (`ShareResponse`), and difficulty adjustments (`SetTarget`) remain on the bidirectional unicast TCP connection (`stratum+tcp://`).
* **Dual Unicast Stream & Loss Resilience:** Because UDP multicast is unacknowledged and subject to packet loss, companion daemons broadcasting jobs over UDP multicast MUST concurrently transmit candidate `MiningJob` messages over each connected worker's unicast TCP stream. The unicast TCP stream serves as an authoritative, reliable fallback.
* **Normative Deduplication:** Workers listening on both the multicast group and unicast TCP stream MUST deduplicate incoming jobs by `jobId`. If a worker receives a `MiningJob` whose `jobId` is less than or equal to its currently active `jobId`, it MUST discard the message immediately without resetting or disrupting hardware hashing state.
* **Multicast Trust Model & Security:** UDP multicast distribution operates without transport-level authentication or encryption. Any host attached to the local broadcast domain or VLAN can inject forged `MiningJob` datagrams. Multicast distribution MUST be restricted to physically isolated or VLAN-segmented mining networks.

### A.3 Optional Web Transport: Binary WebSockets (`stratum+ws://`, `stratum+wss://`)

For web browsers, monitoring dashboards, proxy gateways, and environments where raw TCP sockets cannot be opened directly, implementations MAY optionally support a Binary WebSocket transport binding:

* **Cleartext Transport (`stratum+ws://`):** Default TCP port `8336`. Cleartext WebSocket connections MAY share port `8336` with Direct Framed TCP via HTTP Upgrade detection (sniffing initial incoming stream bytes for `GET / HTTP/1.1`), or MAY bind to an independent dedicated cleartext port (e.g., `8338`).
* **TLS Transport (`stratum+wss://`):** Default TCP port `8337`. TLS WebSocket connections share port `8337` with TLS-encapsulated TCP or bind to an independent TLS port.
* **Subprotocol Negotiation:** Clients MUST initiate an HTTP/1.1 Upgrade handshake requesting subprotocol `stratum-local.capnp.v1`. Servers MUST verify and echo this subprotocol token:
  ```http
  Sec-WebSocket-Protocol: stratum-local.capnp.v1
  ```
* **Framing:** Unpacked Cap'n Proto binary messages MUST be transmitted as **Binary Data Frames** (WebSocket opcode `0x2`). Each binary frame encapsulates exactly one **unpacked** Cap'n Proto `StratumMessage`. Frame length demarcations are provided natively by WebSocket frame headers; the 4-byte length prefix used in Direct Framed TCP MUST NOT be included inside WebSocket frames. Binary miner sessions negotiated with `stratum-local.capnp.v1` SHOULD reject Text frames (opcode `0x1`) with close code `1003` (Unsupported Data), unless the server supports dual-opcode auto-detection ([`companion-json.md#32-dual-opcode-policy-auto-detection`](bip-stratum-local/companion-json.md#32-dual-opcode-policy-auto-detection)).
* **Keepalives:** Standard WebSocket Ping (`0x9`) and Pong (`0xA`) control frames MUST be supported.
* **Security:** WebSocket connections routed across untrusted networks or the public internet MUST use TLS (`stratum+wss://`) on port `8337`.

---

<a id="appendix-b"></a>
## Appendix B: Minimal Embedded Profile & Buffer Sizing

This appendix provides non-normative implementation guidance for deeply constrained microcontrollers (such as ESP32, ARM Cortex-M, and bare-metal ASIC control boards) with limited SRAM ($\le 64\text{ KiB}$) and no dynamic heap allocator.

### B.1 Static Buffer Sizing Guidelines

Because Stratum Local frames are self-delimiting and bounded in size, embedded firmware can eliminate dynamic memory allocation (`malloc`) entirely in favor of static, compile-time buffers:

| Buffer | Recommended Size | Worst-Case Ceiling | Description |
| :--- | :--- | :--- | :--- |
| **Receive (RX)** | **2 KiB** (`2,048 bytes`) | **4 KiB** (`4,096 bytes`) | Accommodates all production `MiningJob` messages, including SegWit commitments, pool fee outputs, and up to 14–15 Merkle branches. |
| **Transmit (TX)** | **256 bytes** | **512 bytes** | Holds serialized `RegisterRequest` and `SubmitShare` payloads. |

#### Message Size Breakdown (`MiningJob`)
A canonical `MiningJob` with 12 to 14 Merkle branches and 1 to 3 required outputs serializes to approximately 780 to 830 bytes:
* **Cap'n Proto Framing & Envelope:** ~88 bytes
* **Scalar Header Fields & Job Metadata:** 64 bytes (8 words)
* **PrevHash:** 32 bytes
* **ScriptSigHead:** ~8 to 40 bytes (BIP 34 height push + optional banner)
* **MerklePath (12–14 branches $\times$ 32 bytes + list pointers):** ~450 to 560 bytes
* **RequiredOutputs (SegWit commitment + fee outputs):** ~100 to 200 bytes

A 2,048-byte receive buffer provides over 1.5$\times$ headroom above typical production block templates. A 4,096-byte buffer provides a conservative ceiling for templates with dozens of auxiliary outputs.

### B.2 Minimal Field Set for Delegated Operation

When operating in delegated fleet mode (`unallocatedRewardSats == 0`), an embedded microcontroller only needs to parse a small subset of fields from `MiningJob` to construct candidate headers, roll nonces, and fold Merkle branches. The remaining fields can be verified or bypassed without deserialization:

| Field | Type | Action | Purpose & Verification Invariant |
| :--- | :--- | :--- | :--- |
| `jobId` | `UInt64` | Parse | Identifies active template; echoed in `SubmitShare.jobId`; used to deduplicate multicast/unicast streams. |
| `cleanJobs` | `Bool` | Parse | If `true`, immediately abort active ASIC search pipeline and restart on new template. |
| `versionRollingMask` | `UInt32` | Parse | Bitmask of rollable version bits; limits ASIC version rolling (BIP 320). |
| `version` | `UInt32` | Parse | Base block header version; copied to bytes 0..3 of the 80-byte candidate header. |
| `prevHash` | `Data` (32B) | Parse | Previous block hash; copied to bytes 4..35 of the 80-byte candidate header. |
| `nbits` | `UInt32` | Parse | Network difficulty target in compact format; copied to bytes 72..75 of candidate header. |
| `minNtime` | `UInt32` | Parse | Minimum allowable block timestamp; candidate header timestamp initialized as $\max(\text{systemTime}, \text{minNtime})$. |
| `height` | `UInt32` | Ignore / Display | Informational display only; BIP 34 block height is already committed inside `scriptSigHead`. |
| `txCount` | `UInt32` | Ignore / Display | Candidate block transaction count for OLED/dashboard displays. |
| `feesSats` | `UInt64` | Ignore / Display | Total candidate transaction fees in satoshis; enables fee breakdown display. |
| `totalRewardSats` | `UInt64` | Parse / Display | Total block reward in satoshis (subsidy + fees = coinbasevalue). Enables percentage splits, fee auditing, and UI display without TxOut parsing. |
| `unallocatedRewardSats` | `UInt64` | Verify | MUST be `0`. If `> 0`, delegated client lacks configured wallet output scripts and SHOULD NOT hash. |
| `scriptSigHead` | `Data` | Parse | Serialized scriptSig head (BIP 34 height push + optional banner); injected into coinbase vin 0 before `scriptSigBody`. |
| `requiredOutputs` | `List(Data)` | Pass-Through | Opaque byte slice. Concatenated directly into coinbase `vout` array without parsing individual `TxOut`s. |
| `merklePath` | `List(Data)` | Parse | Array of 32-byte intermediate branch hashes; folded with Leaf 0 (`hash0`) to compute `merkleRoot`. |

### B.3 Cap'n Proto Micro-Reader Outline (Informative)

> [!NOTE]
> This section is non-normative and provides an informative implementation outline for firmware developers reading unpacked messages without dynamic libraries. The authoritative wire layout is defined exclusively by the compiled schema (`stratum.capnp`) and the official Cap'n Proto binary encoding specification.

On resource-constrained microcontrollers, an embedded client can decode unpacked `StratumMessage` frames using direct 64-bit word pointer arithmetic:

#### 1. Frame Header and Stream Layout
A Direct Framed TCP packet begins with a 4-byte big-endian length prefix, followed by the Cap'n Proto unpacked segment table:
```
[4 bytes: Message Length L (Big-Endian UInt32)]
[4 bytes: Segment Count - 1 (UInt32 LE, 0x00000000 = 1 segment)]
[4 bytes: Segment 0 Word Count W (UInt32 LE)]
```
For single-segment messages (count = 1, odd), Segment 0 starts immediately at byte offset 8 relative to the Cap'n Proto stream payload.

#### 2. Root Pointer Dereferencing
Word 0 of Segment 0 (byte offset 8) is the 64-bit root struct pointer:
* **Struct Pointer Format:**
  - Bits 0..1: `00b` (Struct pointer type)
  - Bits 2..31: Signed word offset $A$. For the root pointer, $A = 0$, pointing directly to Word 1.
  - Bits 32..47: Data section size $D$ in 64-bit words.
  - Bits 48..63: Pointer section size $P$ in 64-bit words.

#### 3. Top-Level Multiplexing Envelope (`StratumMessage`)
The `StratumMessage` struct body begins at Word 1:
* **Union Tag:** The union discriminant tag is stored as a 16-bit unsigned integer at Word 1, bytes 0..1:
  - Tag `2`: `miningJob`
* **Payload Pointer:** Pointer 0 of `StratumMessage` is located at Word $1 + D$ (Word 2) and references the `MiningJob` struct body.

#### 4. Field Access and Struct Traversal
Exact word and bit offsets are determined by the compiled schema (`stratum.capnp`) and the official Cap'n Proto binary encoding specification; the outline below is illustrative only. Implementers SHOULD consult the normative test vectors ([Test Vectors](#test-vectors)) as the golden reference for wire packing—specifically [Test Vector 2](bip-stratum-local/test-vectors.md#2-registerresponse) for `RegisterResponse` scalar packing (`status`, `sessionId`, `maxScriptSigLen`, and `networkMagic`) and [Test Vector 3](bip-stratum-local/test-vectors.md#3-miningjob) for `MiningJob` (`dataWordCount = 8`).

* **Scalar Fields:** Scalar values reside in the struct's data section and are read directly as little-endian words (for example, `jobId` at Word 0 of the `MiningJob` data section).
* **Pointer Fields:** References to variable-length elements (e.g., `prevHash`, `scriptSigHead`, `merklePath`, `requiredOutputs`) reside in the struct's pointer section. A pointer at word index $W$ targeting offset $A$ resolves to:
  $$\text{target\_word} = W + 1 + A$$
* **Blob Data Length:** For 1-byte element list pointers (`Data`), bits 35..63 indicate the byte length $N$, allowing verification without deserialization (e.g., asserting $N == 32$ for `prevHash`).

### B.4 Simplified Legacy Coinbase Concatenation

In delegated mode (`unallocatedRewardSats = 0`), the client constructs the candidate legacy coinbase transaction to derive the Leaf 0 hash ($\text{hash}_0 = \text{txid}$) using direct byte concatenation:

```
[4B nVersion=2] || [1B vinCount=1] || [36B prevout (0x00...00, 0xFFFFFFFF)] ||
[CompactSize scriptSigLen] || [scriptSigHead] || [scriptSigBody] || [scriptSigTail] ||
[4B nSequence=0xFFFFFFFF] ||
[CompactSize voutCount = count(requiredOutputs)] || [requiredOutputs (concatenated TxOuts)] ||
[4B nLockTime=0]
```

Under BIP 141, the coinbase transaction ID (`txid`) committed to Leaf 0 of the block Merkle tree is computed from the legacy transaction serialization (which strictly omits the witness marker, flag, and witness stack). Microcontrollers do not parse, assemble, or hash witness stacks.

---

<a id="appendix-c"></a>
## Appendix C: Companion HTTP & JSON Observability Stream (Informative)

This appendix specifies an optional JSON companion interface for web dashboards, monitoring collectors, and development scripts.

### C.1 Motivation & Scope Boundary

Hardware miners strictly use unpacked binary Cap'n Proto ([Appendix A](#appendix-a-transport-bindings-network-framing)). To eliminate client-side Cap'n Proto decoding dependencies for web dashboards (such as Umbrel, Start9, Bitaxe WebUI) and monitoring tools, companion daemons optionally expose a companion JSON streaming and polling interface.

### C.2 Transcoding & Hex Data Rule

Messages follow official Cap'n Proto JSON codec rules (`libcapnp-json.so`), with one protocol-level rule for byte slices (`Data`):
* **Hexadecimal `Data` Encoding:** Rather than default decimal integer arrays (`[0..255]`), `Data` fields are serialized and deserialized as lowercase hexadecimal strings without a `0x` prefix in **consensus wire order** (e.g., `"prevHash": "ab948491071265ad552351d0ad625745668da54b017201000000000000000000"`).

### C.3 Summary of Endpoints & Derived Annotations

* **JSON WebSocket (`ws://host:8336/ws/json` / `wss://host:8337/ws/json`):** Streams real-time UTF-8 JSON templates and telemetry using subprotocol `stratum-local.json.v1` (Text frames, opcode `0x1`).
* **REST Polling (`GET /job.json`):** Returns the current template as a single JSON object for health checks, CLI scraping (`curl`), and polling monitors.
* **Derived Annotations (`_meta`):** Downstream messages MAY include an optional, non-normative `_meta` object containing human-readable conversions (e.g., byte-reversed `blockHash`, human-formatted `networkDifficulty`, ISO-8601 `minNtimeIso`, and decimal `totalRewardBtc`).

The full `_meta` dictionary, routing multiplexing, and dual-opcode negotiation policy are documented in [`bip-stratum-local/companion-json.md`](bip-stratum-local/companion-json.md). Complete annotated JSON test vectors are provided in [`bip-stratum-local/test-vectors.md#8-json-companion-test-vectors-informative`](bip-stratum-local/test-vectors.md#8-json-companion-test-vectors-informative).

### C.4 Web Security & Cross-Site WebSocket Hijacking (CSWSH) Mitigation

Because WebSockets bypass browser Same-Origin Policy, daemons implementing `/ws/json` MUST inspect the HTTP `Origin` header during handshake:
* Missing `Origin` headers (CLI tools, `curl`, native scripts) and requests from `localhost`, `127.0.0.1`, `[::1]`, or whitelisted local domains (e.g., `*.local`, `umbrel.local`) MUST be permitted.
* Unrecognized third-party web domains (e.g., `https://malicious-site.example`) MUST be rejected immediately with HTTP `403 Forbidden`.
* Daemons SHOULD enforce a maximum frame size of 64 KiB and rate-limit connection handshakes on JSON routes.

