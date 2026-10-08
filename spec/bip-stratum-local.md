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

This specification defines **Stratum Local**, a transport-agnostic binary mining protocol for local network miners, microcontrollers, and mining daemons interfacing with Bitcoin Core's Mining IPC.

Stratum Local separates message serialization from transport framing:
* **Message Layer:** All messages use unpacked Cap'n Proto binary serialization (`stratum.capnp`), decoupled from Bitcoin Core's internal node IPC.
* **Transport Bindings:** Direct Framed TCP (`stratum-local://`, `stratum-local+tls://`) on ports `8336` / `8337` is the normative default, with an optional farm multicast binding (`stratum-local+mcast://`) specified in [Appendix A](#appendix-a-transport-bindings-network-framing).

Stratum Local specifies:
1. **Autonomous and Delegated Modes:** Work distribution supports custom miner payouts, scriptSig tagging, and soft-fork version signaling, or delegated fleet operation where devices require no local payout configuration.
2. **Disjoint ScriptSig Partitions:** Opaque per-session scriptSig middle segments assigned during registration prevent proof-of-work search collisions across workers.
3. **Consensus Pre-Validation:** Intermediary daemons validate candidate coinbases on initial shares via Bitcoin Core's non-PoW validation interface (`checkBlock`), caching results to avoid repeated validation IPC calls.
4. **Constrained Device Profile:** Fixed-offset binary fields and byte-concatenated coinbases allow operation on constrained microcontrollers without dynamic memory allocation ([Appendix B](#appendix-b-minimal-embedded-profile-buffer-sizing)).

---

## Motivation

### Limitations of Existing Protocols

* **Stratum V1 (SV1):** Relies on line-delimited ASCII JSON-RPC with hexadecimal string encoding, increasing bandwidth and requiring dynamic memory allocation on microcontrollers. SV1 templates are closed; miners cannot construct custom payouts or verify consensus validity before finding a block.
* **Stratum V2 (SV2):** Designed primarily for public wide-area networks with Noise encryption. To negotiate open templates via the Job Declaration Protocol (JDP), a miner must manage multiple concurrent encrypted connections across separate ports, which introduces significant resource overhead for embedded devices.

### Full Node Architecture Evolution

Modern Bitcoin Core releases expose local multiprocess IPC interfaces (`interfaces::Mining`) rather than hosting network mining servers in-tree, necessitating a dedicated protocol between mining daemons and mining hardware.

Stratum Local is designed primarily for local area networks and mining daemons, but MAY be used over TLS (`stratum-local+tls://`) on public networks.

### Goals

1. **Direct Memory Access:** Provide in-place access to all block header, Merkle, and coinbase fields directly from receive buffers without decoding passes or dynamic memory allocation.
2. **Unified Open and Delegated Mining:** Support custom miner payouts, scriptSig tagging, and version voting alongside zero-configuration delegated fleets over a single connection and port.
3. **Mining IPC Integration:** Connect mining hardware to Bitcoin Core's multiprocess Mining IPC (`interfaces::Mining`) through a dedicated daemon, insulating hardware from internal node IPC revisions.
4. **Low-Latency Farm Distribution:** Minimize template propagation delay across local mining subnets via optional UDP multicast.

### Non-Goals

The following domains are explicitly out of scope for Stratum Local:
1. **Pool Accounting and Financial Settlement:** The protocol does not specify pool accounting models (e.g., PPLNS, FPPS), credit ledgers, or payment settlement between pools and workers.
2. **Wide-Area Noise-Encrypted Overlay Networks:** Stratum Local is optimized for local networks, on-premise farms, and mining daemons. Multi-hop encrypted routing overlays on untrusted public WANs are addressed by protocols such as Stratum V2.
3. **In-Tree Bitcoin Core Mining Servers:** Bitcoin Core transitions mining server logic outside the node process; Stratum Local does not propose re-introducing network mining servers into Bitcoin Core.
4. **Consensus Rule Changes:** Stratum Local introduces no soft forks, hard forks, or consensus rule changes.

---

## Definitions and Conventions

* **Server / Mining Daemon:** The upstream endpoint providing block templates and ingesting proof-of-work shares. Typically a local mining daemon (`stratum-locald`) interfacing with Bitcoin Core, a pool, or an intermediary proxy.
* **Client / Miner:** The downstream endpoint executing proof-of-work (e.g., an ASIC control board, microcontroller, or mining software).
* **Open Template:** A candidate block template where header parameters and the Merkle branch are fixed by the server, but the miner constructs the coinbase outputs and rolls the `scriptSigTail`.
* **Delegated Template:** An operational mode where the server defines all coinbase outputs (`unallocatedRewardSats = 0`), allowing miners to hash without configuring a local payout address.
* **Assigned Session Partition (`scriptSigBody`):** An opaque byte sequence assigned by the server to a client session during registration to guarantee disjoint search spaces across workers.
* **Consensus Pre-Validation:** The process of validating a candidate block constructed from a lower-difficulty share via Bitcoin Core's validation interface (`checkBlock(checkPow = false)`) before a block is solved.

The key words "MUST", "MUST NOT", "REQUIRED", "SHALL", "SHALL NOT", "SHOULD", "SHOULD NOT", "RECOMMENDED", "MAY", and "OPTIONAL" in this document are to be interpreted as described in RFC 2119.

---

## Specification

### 1. Message Encoding & Wire Schema

All Stratum Local messages are serialized using the Cap'n Proto binary encoding specification. Messages MUST be serialized as single-segment, unpacked Cap'n Proto streams (`stratum.capnp`). To ensure byte buffers match consensus values verbatim for direct memory mapping on microcontrollers, the schema strictly omits non-zero defaults (see [Appendix B.3](#b3-capn-proto-micro-reader-outline-informative)).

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
    userAgent         @1 :Text;     # Client firmware/hardware model identifier (BIP 14 format recommended,
                                    # e.g. "ESP-Miner/2.15.0 (Bitaxe Gamma 801; BM1370)")
    nominalHashRate   @2 :UInt64;   # Declared physical device hashrate in Hashes/sec (0 for proxies/concentrators)
}

struct RegisterResponse {
    status            @0 :RegisterStatus;
    serverAgent       @1 :Text;     # Server software/version banner (BIP 14 format recommended, e.g. "stratum-locald/0.1.0")
    networkMagic      @2 :UInt32;   # 4-byte Bitcoin P2P message start in consensus wire order (LE: 0xD9B4BEF9 = mainnet)
    initialTarget     @3 :Data;     # 32-byte initial difficulty target (LE) (valid if status == accepted)
    scriptSigBody     @4 :Data;     # Unique session scriptSig body/partition assigned to device (valid if status == accepted)
                                    # (Opaque binary; guarantees zero work collision across fleet)
    maxScriptSigLen   @5 :UInt8;    # Total scriptSig budget ceiling (e.g. 100 for BIP 34 standardness)
    rejectReason      @6 :Text;     # Diagnostic explanation if status != accepted (empty on accept)
}

enum RegisterStatus {
    accepted          @0;           # Handshake accepted; session active
    unauthorized      @1;           # Authentication failed (miner should NOT retry with same credentials)
    rejected          @2;           # Generic or policy rejection (miner inspects rejectReason)
}

# 2. Candidate Job Distribution
struct MiningJob {
    # --- 1. Job Control & Dispatch ---
    jobId                 @0 :UInt64;      # Monotonic job sequence ID
    versionRollingMask    @1 :UInt32;      # Allowed rollable version bits (BIP 320 Overt AsicBoost + voting)

    # --- 2. Candidate Coinbase Assembly (Leaf 0) ---
    scriptSigHead         @2 :Data;        # Mandatory BIP 34 block height push + optional server/fleet graffiti
    coinbaseSequence      @3 :UInt32;      # Coinbase input nSequence in consensus wire order (LE; e.g. 0xFFFFFFFF, or 0xFFFFFFFE for BIP 54)
    templateVouts         @4 :Data;        # Mandatory consensus outputs serialized verbatim as contiguous TxOuts
                                           # (Contains SegWit commitment: OP_RETURN 0xaa21a9ed..., pool fees, server payouts)
    coinbaseLockTime      @5 :UInt32;      # Coinbase transaction nLockTime in consensus wire order (LE; e.g. 0, or height - 1 for BIP 54)

    # --- 3. Merkle Root Construction ---
    merklePath            @6 :Data;        # Contiguous concatenation of 32-byte intermediate transaction hashes in internal SHA256d order
                                           # (Ordered from deepest leaf to Merkle root; branch count is len(merklePath) / 32)

    # --- 4. Block Header Consensus Fields (80-Byte Block Header) ---
    version               @7 :UInt32;      # Base block version (little-endian)
    prevHash              @8 :Data;        # 32-byte previous block hash in consensus wire order (LE)
    ntime                 @9 :UInt32;      # Base block header timestamp in consensus wire order (LE)
    nbits                 @10 :UInt32;     # Network difficulty target in compact format (LE)

    # --- 5. Block Template Telemetry & Reward Accounting ---
    height                @11 :UInt32;     # Block height being mined
    totalRewardSats       @12 :UInt64;     # Total candidate block reward in satoshis (subsidy + fees = coinbasevalue)
    feesSats              @13 :UInt64;     # Total transaction fees in satoshis
    unallocatedRewardSats @14 :UInt64;     # Remaining unallocated satoshis available for miner's minerVouts
                                           # (Invariant: unallocatedRewardSats = totalRewardSats - sum(templateVouts[i].nValue))
                                           # If 0: server manages payouts; miner submits empty minerVouts
                                           # If > 0: miner specifies minerVouts up to this budget
    txCount               @15 :UInt32;     # Total transactions included in candidate block
    coinbaseWeightBudget  @16 :UInt32;     # Remaining BIP 141 Weight Units (WU) available for miner additions
                                           # (Invariant: (len(scriptSigTail) + len(minerVouts)) * 4 <= coinbaseWeightBudget; 0 defaults to 4000 WU)
    templateVoutCount     @17 :UInt16;     # Number of serialized TxOuts in templateVouts
}

# 3. Share Submission
struct SubmitShare {
    shareId           @0 :UInt32;   # Client sequence ID for ACK correlation
    jobId             @1 :UInt64;   # References MiningJob.jobId this solve was built upon
    
    # Solved Block Header Fields
    nonce             @2 :UInt32;   # Solved 32-bit nonce (LE)
    ntime             @3 :UInt32;   # Block timestamp used (>= job.ntime, LE)
    version           @4 :UInt32;   # Full 32-bit candidate header version (conforming to versionRollingMask, LE)
    minerVoutCount    @5 :UInt16;   # Number of serialized TxOuts in minerVouts (0 if minerVouts is empty)

    # Miner Coinbase Solution
    scriptSigTail     @6 :Data;     # Miner's rolled counter + optional local graffiti
    minerVouts        @7 :Data;     # Serialized Bitcoin TxOuts paying the miner
                                    # (Sum of values must be <= unallocatedRewardSats; empty if unallocatedRewardSats == 0)
}

# 4. Share Feedback & Telemetry
struct ShareResponse {
    shareId           @0 :UInt32;   # Echoes SubmitShare.shareId
    jobId             @1 :UInt64;   # Echoes SubmitShare.jobId
    status            @2 :ShareStatus;
    blockFound        @3 :Bool;     # True if share met network nbits and was submitted to node
    reason            @4 :Text;     # Diagnostic string (e.g. "stale-prevhash", "invalid-merkle")
}

enum ShareStatus {
    accepted          @0;           # Valid share accepted for accounting
    staleShare        @1;           # Job references prevHash superseded by newer chain tip
    duplicateShare    @2;           # Nonce already submitted
    lowDifficulty     @3;           # Share does not meet worker share target
    invalidCoinbase   @4;           # Coinbase violates reward, scriptSig, or consensus rules
    invalidVersion    @5;           # Version roll exceeds versionRollingMask
    invalidTime       @6;           # Header ntime is earlier than job.ntime or exceeds forward clock skew
    otherError        @7;
}

# 5. Difficulty Management (Vardiff)
struct SetTarget {
    target            @0 :Data;     # 32-byte difficulty boundary (LE)
}
```

#### 1.1 Normative Byte Order and Cryptographic Encodings

To prevent inter-platform inconsistencies and byte-swapping errors, all numerical values, cryptographic hashes, and difficulty targets adhere to the following byte-order specifications:

* **Numerical Scalar Fields (`UInt8`, `UInt16`, `UInt32`, `UInt64`):** Serialized in little-endian byte order per Cap'n Proto unpacked segment rules.
* **Block Header Consensus Fields (`version`, `nbits`, `ntime`, `nonce`):** Serialized in standard 32-bit little-endian byte order matching the 80-byte Bitcoin block header wire serialization.
* **`prevHash` (32 bytes):** Encoded in Bitcoin consensus internal byte order (little-endian byte array, matching the raw digest output of `SHA256d` and bytes 4..35 of the 80-byte block header).
* **`target` (32 bytes):** Encoded in 256-bit little-endian byte order. A proof-of-work share satisfies difficulty if and only if:
  $$\text{SHA256d}(\text{header}) \le \text{target}$$
  where both $\text{SHA256d}(\text{header})$ and $\text{target}$ are evaluated as 256-bit little-endian unsigned integers.
* **`merklePath`:** A contiguous byte buffer of concatenated 32-byte intermediate Merkle branch hashes provided in internal SHA256d byte order (little-endian, matching the direct digest output of pairwise SHA256d hashing without byte reversal). The branch count is derived as `len(merklePath) / 32`, and the byte length MUST be an exact multiple of 32 bytes.

#### 1.2 Wire Precision and Field Invariants

* **Reward Balance Invariant:** The server MUST ensure that:
  $$\text{unallocatedRewardSats} = \text{totalRewardSats} - \sum_{i} \text{templateVouts}[i].nValue$$
  Downstream miners MAY verify that $\text{totalRewardSats} \ge \text{unallocatedRewardSats}$. In delegated mode, $\text{unallocatedRewardSats} = 0$, meaning the server allocates the entire candidate reward across template outputs.
* **Coinbase Weight Budget Invariant:** The server constructs a base coinbase transaction from the template (including inputs, `scriptSigHead`, `templateVouts`, sequence, locktime, and witness commitment). The server transmits `MiningJob.coinbaseWeightBudget`: the remaining BIP 141 Weight Units (WU) available for miner-supplied coinbase additions (`scriptSigTail` and optional `minerVouts`).

  For any candidate coinbase transaction constructed by the downstream miner:
  $$\text{Weight}(\text{MinerAdditions}) = (\text{len}(\text{scriptSigTail}) + \text{len}(\text{minerVouts})) \times 4 \le \text{coinbaseWeightBudget}$$

  **Default / Zero Semantics:** If `MiningJob.coinbaseWeightBudget` is omitted on the wire (e.g. legacy or minimalist framing with data section size $D < 9$) or explicitly set to `0`, compliant implementations MUST interpret the budget as the default operational reservation of **`4000` Weight Units (WU)** (corresponding to 1000 bytes of additions). A value of `0` MUST NOT be interpreted as a literal 0 WU limit or as disabling validation.

  **Client-Side Weight Budgeting:** Autonomous and solo miners constructing custom `minerVouts` or appending miner graffiti in `scriptSigTail` MUST verify that their additions satisfy $(\text{len}(\text{scriptSigTail}) + \text{len}(\text{minerVouts})) \times 4 \le \text{coinbaseWeightBudget}$ before hashing or submitting shares. If candidate additions exceed `coinbaseWeightBudget`, the client MUST NOT alter or drop payout outputs or graffiti (as dropping payouts would cause the miner to hash on burned/unallocated rewards or trigger share rejection); instead, the client MUST reject the job. This eliminates the need for embedded miners to calculate legacy transaction envelopes, perform runtime trimming, or hardcode SegWit witness overheads.

  If a submitted share's additions or assembled coinbase exceeds the allowable budget, the server MUST reject the share with `ShareStatus.invalidCoinbase` (`reason = "coinbase-weight-exceeded"`).
* **Vout Serialization (`templateVouts`, `minerVouts`):** Both `templateVouts` and `minerVouts` are serialized as contiguous byte buffers of standard Bitcoin `TxOut` structures concatenated back-to-back without witness data:
  $$\text{TxOut} = [8\text{ bytes: } nValue \text{ (UInt64 LE)}] \,||\, [\text{CompactSize: } scriptPubKey\text{ length}] \,||\, [scriptPubKey\text{ bytes}]$$
  The number of serialized outputs is given by `MiningJob.templateVoutCount` and `SubmitShare.minerVoutCount`. The total coinbase `vout` count is:
  $$\text{totalVoutCount} = \text{minerVoutCount} + \text{templateVoutCount}$$
  Serialized into the coinbase transaction as:
  $$[\text{CompactSize: } \text{totalVoutCount}] \,||\, [\text{minerVouts}] \,||\, [\text{templateVouts}]$$
* **Handling of Null vs. Empty Data Fields:** Cap'n Proto differentiates between null and zero-length `Data` pointers. In Stratum Local, implementations MUST treat null `Data` fields identically to empty byte slices (`[]`). Specifically:
  - `scriptSigHead`: MUST NOT be null or empty. The BIP 34 block height serialization MUST appear at the start of the assembled `scriptSig` as supplied by the server in `scriptSigHead`. Clients MUST NOT attempt to synthesize or alter BIP 34 height pushes independently.
  - `scriptSigBody`: When `RegisterResponse.status == accepted`, MUST NOT be null or empty.
* **`RegisterResponse` on Rejection:** When `RegisterResponse.status != accepted`, the server MUST set `scriptSigBody` and `initialTarget` to null/empty. Clients MUST NOT read or assume validity of session fields if `status != accepted`.
* **Maximum Message and Job Size Bounds:** 
  - Servers MUST NOT emit a `MiningJob` whose serialized `StratumMessage` envelope exceeds **16 KiB** (16,384 bytes). This bound ensures constrained clients can statically allocate receive buffers and reject oversized messages.
  - General application message frames MUST NOT exceed the 64 KiB framing limit defined in [Security Considerations](#security-considerations).

---

### 2. Protocol Operations & Lifecycle

```mermaid
sequenceDiagram
    autonumber
    participant M as Miner (Client)
    participant S as Mining Daemon (Server)
    participant N as Bitcoin Core (Node)

    Note over M,S: 1. TCP Connection (Default Port 8336)
    M->>S: RegisterRequest(userIdentity, userAgent, nominalHashRate)
    S-->>M: RegisterResponse(status=accepted, serverAgent, networkMagic, initialTarget, scriptSigBody)

    Note over S,N: 2. Template Streaming
    N->>S: IPC waitNext() -> New Block Template

    Note over M,S: 3. Work Distribution
    S->>M: MiningJob(jobId, versionRollingMask, scriptSigHead, coinbaseSequence, merklePath, ...)

    Note over M: 4. Proof-of-Work Search
    Note over M: Miner constructs candidate coinbase & rolls scriptSigTail/nonce

    Note over M,S: 5. Share Submission
    M->>S: SubmitShare(shareId, jobId, nonce, ntime, version, minerVoutCount, scriptSigTail, minerVouts)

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
1. Upon connecting, the client MUST transmit `RegisterRequest` with device metadata (`userIdentity`, `userAgent`, `nominalHashRate`). Only physical mining devices transmit `nominalHashRate > 0`; proxies and aggregators MUST set `nominalHashRate = 0`.
2. The server responds with `RegisterResponse`:
   * `status`: `RegisterStatus.accepted` on success, or a specific rejection code (`unauthorized`, `rejected`).
   * `serverAgent`: Server software/version banner (e.g. `"stratum-locald/0.1.0"`).
   * `rejectReason`: Diagnostic explanation if `status != accepted` (empty on `accepted`).
   * If `status == accepted`: establishes `scriptSigBody`, `initialTarget`, `maxScriptSigLen`, and `networkMagic` (4-byte Bitcoin P2P message start in consensus wire order: `0xD9B4BEF9` for mainnet, `0x283F161C` for testnet4, `0x40CF030A` for signet, `0xDAB5BFFA` for regtest).
   * If `status == unauthorized`: authentication failed; the miner SHOULD NOT retry with the same credentials.
   * If `status == rejected`: generic or policy rejection; the miner inspects `rejectReason` and MUST disconnect or back off before reconnecting.
3. **Registration Lifecycle:** The client MUST transmit `RegisterRequest` exactly once per transport connection immediately after establishing the link. Clients MUST NOT transmit `RegisterRequest` mid-session. If registration fails or the client needs to re-negotiate worker identity, credentials, or target capabilities, it MUST disconnect and establish a new session. (See [Test Vector 2](bip-stratum-local/test-vectors.md#2-registerresponse) for the canonical data packing of `status`, `maxScriptSigLen`, and `networkMagic`).
4. **Agent Formatting (BIP 14):** In line with Bitcoin P2P's `subver` convention ([BIP 14](https://github.com/bitcoin/bips/blob/master/bip-0014.mediawiki)), implementations SHOULD format `userAgent` and `serverAgent` strings using standard slash-delimited naming (`Name/Version (Comments)`), e.g., `"ESP-Miner/2.15.0 (Bitaxe Gamma 801; BM1370)"` or `"stratum-locald/0.1.0"`. Receivers MUST NOT reject connections solely due to unstructured or non-conforming agent strings.

#### 2.2 Job Distribution
When the chain tip advances or mempool transaction fees update, the server transmits `MiningJob`:
* `jobId`: Monotonic job sequence ID identifying the active candidate template.
* `versionRollingMask`: Allowed rollable version bits (BIP 320 Overt AsicBoost + voting bits).
* `scriptSigHead`: Mandatory scriptSig bytes (BIP 34 height push + optional server banner).
* `coinbaseSequence`: Candidate coinbase transaction input `nSequence` in consensus wire order (e.g., `0xFFFFFFFF` for legacy blocks; set to non-final sequence e.g. `0xFFFFFFFE` under consensus rules like BIP 54).
* `templateVouts`: Mandatory serialized `TxOut` outputs from the block template (SegWit commitment, pool fees, server-managed payouts).
* `templateVoutCount`: Number of serialized `TxOut` records in `templateVouts`.
* `coinbaseLockTime`: Candidate coinbase transaction `nLockTime` in consensus wire order (e.g., `0` for legacy blocks; set to `height - 1` under consensus rules like BIP 54).
* `merklePath`: Ordered intermediate Merkle branch hashes (from deepest leaf to Merkle root, in internal SHA256d order).
* `version`: Base block version (little-endian).
* `prevHash`: 32-byte previous block hash in consensus wire order (LE).
* `ntime`: Base block header timestamp (unix epoch seconds) in consensus wire order (LE). Copied directly into bytes 68..71 of the 80-byte candidate block header. Miners with local clocks MAY use $\max(\text{systemTime}, \text{job.ntime})$; miners without local clocks or NTP synchronization copy `job.ntime` directly. As hashing proceeds, miners roll the timestamp forward ($\text{ntime} + 1, \text{ntime} + 2, \dots$).
* `nbits`: Network difficulty target in compact format (LE).
* `height`: Block height being mined (enabling dashboard display and validation of BIP 34 height in `scriptSigHead`).
* `totalRewardSats`: Total candidate block reward in satoshis (subsidy + transaction fees = `coinbasevalue`).
* `feesSats`: Total transaction fees in satoshis included in the candidate block template.
* `unallocatedRewardSats`: Remaining unallocated satoshi budget available for miner payouts ($\text{unallocatedRewardSats} = \text{totalRewardSats} - \sum \text{templateVouts}[i].nValue$). When set to `0`, all payouts are managed by the server in `templateVouts`.
* `txCount`: Total number of transactions included in the candidate block template (providing screen and dashboard displays with exact transaction counts without requiring full block parsing).

##### Work Invalidation & Template Lifecycle
Work invalidation is governed strictly by Bitcoin consensus:
1. **New Chain Tip (`prevHash` Change):** When a new block is mined on the network and the candidate template's `prevHash` changes (`new_job.prevHash != active_job.prevHash`), all existing work on the previous chain tip is rendered consensus-invalid. Miners MUST immediately abort active ASIC search pipelines and restart hashing on the new template. Servers MUST reject any subsequent shares referencing jobs built upon superseded `prevHash` values with `ShareStatus.staleShare`.
2. **Template Refresh (Identical `prevHash`):** When the server transmits a new `MiningJob` with the same `prevHash` (e.g. mempool transaction additions, fee spikes, or updated `templateVouts`), prior jobs on that same `prevHash` remain consensus-valid. Miners MAY smoothly complete active hardware roll cycles before switching, or switch immediately to maximize transaction fee yield. Servers MUST continue to accept and validate shares built on recent, unexpired jobs referencing the current `prevHash`.

#### 2.3 Share Submission
When a miner finds a header meeting its assigned difficulty target ($\text{SHA256d}(\text{header}) \le \text{target}$):
1. The miner submits `SubmitShare` containing header parameters (`nonce`, `ntime`, `version`, `minerVoutCount`), rolled `scriptSigTail`, and custom `minerVouts`.
   * If `unallocatedRewardSats == 0`, `minerVouts` MUST be empty and `minerVoutCount` MUST be `0`.
   * If `unallocatedRewardSats > 0`, $\sum \text{minerVouts}[j].nValue \le \text{unallocatedRewardSats}$.
2. The server acknowledges with `ShareResponse`:
   * `status`: `accepted` if valid, or an error status code.
   * `blockFound`: Set to `true` if the share satisfies the global network target ($\text{hash} \le \text{nbits}$) and was relayed to the network.
   * `reason`: Human-readable diagnostic description (e.g. `"stale-prevhash"`, `"invalid-merkle"`, or `"valid"` on acceptance).
3. **Pipelining and Shares in Flight:** Clients MAY pipeline share submissions asynchronously without waiting for sequential `ShareResponse` acknowledgments. Servers MUST support at least 16 concurrent unacknowledged shares in flight per session. Clients SHOULD limit unacknowledged shares to 16 to avoid client-side correlation overflow. Servers MUST emit exactly one `ShareResponse` per `SubmitShare` and MUST NOT send multiple acknowledgments for the same `shareId`.
4. **Stale and Invalid Shares:** If a client submits a share with an unknown `jobId`, or a `jobId` whose `prevHash` has been superseded by a newer chain tip on the network, the server MUST reject the share with `ShareStatus.staleShare`. Shares submitted for unexpired jobs referencing the current chain tip's `prevHash` MUST NOT be rejected as stale. If a share's `ntime` is less than `job.ntime` or exceeds `systemTime + 7200` (forward clock skew), the server MUST reject the share with `ShareStatus.invalidTime`.

#### 2.4 Delegated Template Operation
When a client connects to a server managing payouts (`unallocatedRewardSats = 0`), the client does not construct custom payout outputs:
1. **Output Pass-Through:** The client treats `templateVouts` as an opaque byte slice, including them verbatim in the candidate legacy coinbase transaction ([Section 3.1](#31-candidate-legacy-coinbase-miner-hashing-merkle-root-derivation)) without deserializing individual `TxOut` records.
2. **Empty Submissions:** The client submits `SubmitShare` with empty `minerVouts` (`minerVoutCount = 0`), minimizing upstream wire overhead (typically under 40 bytes).
3. **Autonomous Guard Policy:** Clients configured for delegated operation SHOULD NOT hash jobs where `unallocatedRewardSats > 0`, as they lack configured payout output scripts to claim the reward.

#### 2.5 Version Rolling & Soft-Fork Policy
`versionRollingMask` is set by the server and defines the only bits the client MAY change in `SubmitShare.version`. Clients MUST NOT set any bit outside the mask; servers MUST reject such shares with `ShareStatus.invalidVersion`.

Exposing soft-fork signaling bits (beyond BIP 320 Overt AsicBoost) is a **server policy choice**:
* **Solo / owner-operated daemons** MAY set a mask that includes signaling bits so local hardware can express the operator’s preference.
* **Pools and multi-tenant fleets** SHOULD restrict the mask to BIP 320 AsicBoost bits (`0x1fffe000`) unless they explicitly intend miner-driven signaling. Signaling policy for shared hashpower SHOULD be applied by fixing those bits in `MiningJob.version`, not by widening the mask.

The protocol does not define which soft forks exist or how bits are interpreted; it only constrains which bits the miner MAY roll. See [Section 6.2](#62-version-rolling--soft-fork-voting) for operational mode interactions.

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
  [4 bytes:  nSequence = coinbaseSequence (LE)]
[CompactSize: vout count = minerVoutCount + templateVoutCount]
  [TxOuts:   minerVouts (Miner's payout addresses; empty if unallocatedRewardSats == 0)]
  [TxOuts:   templateVouts (SegWit commitment, pool fees, server payouts)]
[4 bytes: nLockTime = coinbaseLockTime (LE)]
```

Outputs MUST be concatenated in deterministic order:
$$\text{TxOut}_{\text{total}} = \text{minerVouts} \,||\, \text{templateVouts}$$

All transaction length demarcations (`vin count`, `scriptSig length`, `vout count`, and individual `TxOut.scriptPubKey length`) MUST be serialized using standard Bitcoin **CompactSize** encoding (1 byte for values $< 253$; 3 bytes LE for values up to $65,535$).

* **Sequence and Locktime Semantics:** Clients MUST set coinbase input `nSequence` to `MiningJob.coinbaseSequence` and transaction `nLockTime` to `MiningJob.coinbaseLockTime` when assembling the candidate legacy coinbase used for Merkle root derivation. Servers MUST populate these fields such that candidate blocks satisfy active consensus rules on the target network (e.g., setting `coinbaseSequence = 0xFFFFFFFE` and `coinbaseLockTime = height - 1` when BIP 54 consensus cleanup rules are enforced). For standard blocks where no height-locking rules apply, servers set `coinbaseSequence = 0xFFFFFFFF` and `coinbaseLockTime = 0`. Miners copy these values directly without requiring local knowledge or heuristics of active soft-fork activations.

#### 3.2 Extended Witness Coinbase Assembly (Server Solution Relay)
When a winning share meeting the network target is submitted via `SubmitShare`, the server reconstructs the full BIP 141 extended witness transaction for submission to Bitcoin Core (`submitSolution`):

```
[4 bytes: nVersion = 2]
[1 byte:  marker = 0x00]
[1 byte:  flag = 0x01]
[1 byte:  vin count = 1]
  [32 bytes: prevout hash = 0x00...00]
  [4 bytes:  prevout index = 0xFFFFFFFF]
  [CompactSize: scriptSig length]
    [scriptSigHead || scriptSigBody || scriptSigTail]
  [4 bytes:  nSequence = coinbaseSequence (LE)]
[CompactSize: vout count = minerVoutCount + templateVoutCount]
  [TxOuts:   minerVouts || templateVouts]
[1 byte:  witness count = 1]
  [VarInt:   witness stack items = 1]
    [32 bytes: witness reserved value (BIP 141)]
[4 bytes: nLockTime = coinbaseLockTime (LE)]
```

The server populates the BIP 141 witness reserved value directly from the node's block template (retained in its local template cache). Downstream miners only transmit `scriptSigTail`, `minerVoutCount`, and `minerVouts`, leaving witness assembly entirely to the server.

* **Consensus Invariant Preservation:** Because `nSequence` and `nLockTime` are hashed into the legacy transaction serialization that determines the Leaf 0 $\text{txid}$ and block header $\text{hashMerkleRoot}$, the server MUST construct the final block coinbase using the exact `coinbaseSequence` and `coinbaseLockTime` values provided in the corresponding `MiningJob`. The server MUST NOT alter sequence or locktime values post-solve, as any discrepancy mutates $\text{txid}$ and causes the node to reject the block with `bad-txnmrklroot`. Similarly, server-side pre-validation (`checkBlock(checkPow=false)`) MUST evaluate the exact coinbase shape defined by the job so that the template cache remains valid.

#### 3.3 SegWit Witness Commitment Verification
Under BIP 141, the coinbase transaction MUST commit to the witness root:
$$\text{witnessCommitment} = \text{SHA256d}(\text{witnessRoot} \,||\, \text{witnessReservedValue})$$

The server computes this commitment from candidate mempool transactions and the node's 32-byte witness reserved value, placing the fully serialized `TxOut` into `templateVouts`:
```
scriptPubKey: OP_RETURN 0xaa21a9ed <32-byte witnessCommitment>
```
The miner includes `templateVouts` verbatim without parsing transaction witness trees.

#### 3.4 Merkle Root Derivation
The miner derives the block header Merkle root by hashing the candidate legacy coinbase transaction and folding it with `merklePath`:
$$\text{hash}_0 = \text{SHA256d}(\text{legacyCoinbaseTx})$$
$$\text{hash}_{i+1} = \text{SHA256d}(\text{hash}_i \,||\, \text{merklePath}[i])$$
$$\text{merkleRoot} = \text{hash}_N$$

Each 32-byte element of `merklePath` is provided in internal SHA256d byte order (little-endian binary representation, matching the direct output of `SHA256d`). The pairwise folding operation concatenates intermediate 32-byte hashes without byte-swapping. The resulting `merkleRoot` is placed directly into bytes 36..67 of the 80-byte candidate block header in internal byte order.

#### 3.5 Candidate 80-Byte Block Header Assembly
The candidate 80-byte Bitcoin block header is assembled by direct copy of fields from `MiningJob` and the derived Merkle root:

```
[4 bytes:  version (LE)]           <- MiningJob.version (rolled via versionRollingMask)
[32 bytes: prevHash (LE)]          <- MiningJob.prevHash
[32 bytes: merkleRoot (LE)]        <- Computed Leaf 0 folded with MiningJob.merklePath
[4 bytes:  ntime (LE)]             <- MiningJob.ntime (rolled forward as seconds tick)
[4 bytes:  nbits (LE)]             <- MiningJob.nbits
[4 bytes:  nonce (LE)]             <- Rolled by ASIC hashing loop
```

Miners without a real-time clock or NTP synchronization copy `MiningJob.ntime` directly, ensuring valid block timestamps without external time sources.

---

### 4. Non-Custodial Fee & Output Injection

Stratum Local enables pools and intermediary proxies to inject coordination fee outputs while allowing miners to direct remaining block rewards:

1. **Fee Calculation:** For a fee rate $f$ on block reward $R_{\text{total}}$:
   $$V_{\text{fee}} = \lfloor R_{\text{total}} \times f \rfloor, \quad R_{\text{miner}} = R_{\text{total}} - V_{\text{fee}}$$
2. **Template Construction:** The server sets `totalRewardSats = R_total`, adds a `TxOut` paying $V_{\text{fee}}$ into `templateVouts` (updating `templateVoutCount`), and sets `unallocatedRewardSats = totalRewardSats - \sum \text{templateVouts}[i].nValue` ($= R_{\text{miner}}$).
3. **Miner Output Construction:** The miner adds custom `minerVouts` satisfying $\sum \text{minerVouts}[j].nValue \le \text{unallocatedRewardSats}$ and specifies `minerVoutCount`.
4. **Consensus Invariance:**
   * **Witness Commitment Invariance (BIP 141):** The coinbase `wtxid` is defined as 32 zero bytes. Modifying coinbase outputs does not alter the witness root (`witnessRoot`).
   * **Merkle Path Invariance:** The coinbase transaction is Leaf 0. Modifying coinbase outputs changes $\text{hash}_0$ but leaves all intermediate sibling hashes in `merklePath` invariant.
   Proxies MAY inject fee outputs by appending serialized `TxOut`s and adjusting `unallocatedRewardSats` with zero SHA-256 or Merkle tree recomputations.

---

### 5. Consensus Pre-Validation via Node IPC

To detect coinbase formatting errors before solving a block, mining daemons pre-validate candidate blocks using Bitcoin Core's `Mining.checkBlock(checkPow = false)` IPC interface.

#### 5.1 Verification Flow & Rate-Limiting
To prevent full node validation bottlenecks, servers MUST enforce caching:

1. **Validation Caching Key:**
   The server caches validation results keyed by:
   $$\text{ValidationKey} = \text{SHA256}(\text{jobId} \,||\, \text{scriptSigBody} \,||\, \text{minerVouts})$$
   In delegated fleet mode (`unallocatedRewardSats == 0`), `minerVouts` is empty, collapsing the key to $\text{ValidationKey} = \text{SHA256}(\text{jobId} \,||\, \text{scriptSigBody})$. Furthermore, since all workers under delegated fleet operation share identical server-defined outputs, the server MAY cache pre-validation across the entire fleet keyed simply by $\text{SHA256}(\text{jobId})$.

2. **First-Share Validation (Synchronous Verification):**
   Upon receiving the first share for a given `ValidationKey`, the server reconstructs the candidate block and submits it to Bitcoin Core for consensus validation with PoW checking disabled (`checkPow = false`). Core verifies transaction structure, BIP 34 height encoding, BIP 141 commitments, and subsidy bounds (see Bitcoin Core block validation rules).

   The server completes this verification synchronously before transmitting `ShareResponse`. Servers MUST NOT emit multiple `ShareResponse` acknowledgments for the same `shareId`. If valid, `ValidationKey` is cached as valid and the share is accepted. If invalid, `ValidationKey` is cached as invalid and the share is rejected with `ShareStatus.invalidCoinbase`.

3. **Subsequent Share Verification (Fast Path):**
   Subsequent shares matching an already-validated `ValidationKey` MUST NOT trigger node IPC calls. The server verifies the share locally:
   * **PoW Check:** $\text{SHA256d}(\text{header}) \le \text{workerTarget}$ (rejection: `lowDifficulty`)
   * **ScriptSig Bounds:** $\text{len}(\text{scriptSigHead}) + \text{len}(\text{scriptSigBody}) + \text{len}(\text{scriptSigTail}) \le \text{maxScriptSigLen}$ (rejection: `invalidCoinbase`)
   * **Coinbase Weight Budget Bounds:** $(\text{len}(\text{scriptSigTail}) + \text{len}(\text{minerVouts})) \times 4 \le \text{coinbaseWeightBudget}$ (rejection: `invalidCoinbase`)
   * **Version Roll Check:** $(\text{version} \oplus \text{job.version}) \ \& \ \sim\text{versionRollingMask} == 0$ (rejection: `invalidVersion`)
   * **Timestamp Check:** $\text{job.ntime} \le \text{ntime} \le (\text{systemTime} + 7200)$ (rejection: `invalidTime`)
   If `ValidationKey` is marked invalid in the cache, subsequent shares are rejected immediately on the local path with `ShareStatus.invalidCoinbase`.

4. **Local Structural Checks Before IPC:**
   Before transmitting candidate blocks across IPC via `checkBlock`, the server MUST perform local structural validation (verifying CompactSize lengths, confirming $\sum \text{minerVouts} \le \text{unallocatedRewardSats}$, asserting that `minerVoutCount` matches the serialized `TxOut` count in `minerVouts`, asserting that total scriptSig length does not exceed `maxScriptSigLen`, and asserting that miner additions do not exceed `coinbaseWeightBudget` and candidate coinbase does not exceed consensus template reservation). Client submissions that fail local structural checks MUST be rejected immediately without invoking node IPC.

5. **Verification Pipeline and IPC Resilience:**
   Share processing MUST follow a strict ordered pipeline:
   1. *Local Structural & PoW Verification:* Verify basic wire limits, target difficulty, scriptSig length, version roll mask, and timestamps.
   2. *Cache Query:* If `ValidationKey` is already cached as valid, transmit `ShareResponse(status = accepted)` immediately on the fast path. If cached as invalid, reject with `ShareStatus.invalidCoinbase`.
   3. *Synchronous Node IPC Verification:* On a cache miss, invoke Bitcoin Core's `checkBlock(checkPow = false)` before transmitting `ShareResponse`. Caching the result ensures that node IPC latency (~1–3 ms) is incurred at most once per unique template.
   4. *IPC Unavailability Fallback:* If Bitcoin Core's IPC interface is temporarily unreachable or reconnecting, the server SHOULD NOT drop or reject valid worker shares. The server SHOULD evaluate the share on local structural checks alone and accept it provisionally for accounting (or MAY reject with `ShareStatus.otherError` if strict node validation is mandated by server policy), while buffering any candidate solution blocks ($\text{hash} \le \text{nbits}$) for submission immediately upon IPC reconnection.

#### 5.2 Solution Submission
When a share satisfies the network target ($\text{hash} \le \text{nbits}$):
1. The server MUST submit the solved block to Bitcoin Core via `submitSolution()`.
2. Bitcoin Core validates consensus and relays the block across the P2P network.
3. The server MUST return `ShareResponse` with `blockFound = true`.

---

### 6. Operational Modes: Autonomous vs. Delegated Payouts

Stratum Local accommodates both autonomous solo miners and centralized fleets within a single protocol definition:

| Operational Dimension | Autonomous Mode | Delegated Fleet Mode | Consensus Control Field |
| :--- | :--- | :--- | :--- |
| **Coinbase Payouts** | Miner defines custom `TxOut`s in `SubmitShare.minerVouts`. | Daemon supplies payout in `MiningJob.templateVouts`. Miner submits empty `minerVouts`. | `unallocatedRewardSats` |
| **Soft Fork Signaling** | Downstream miners roll permitted version bits in `SubmitShare.version`. | Server fixes base `version`; miners restricted to BIP 320 Overt AsicBoost. | `versionRollingMask` |

#### 6.1 Payout Configuration
* **Delegated Fleet Mode:** The operator configures a payout address on the mining daemon. In each `MiningJob`, the server inserts the payout `TxOut` into `templateVouts` (setting `templateVoutCount`) and sets `unallocatedRewardSats = 0`. Miners include `templateVouts` verbatim and submit empty `minerVouts` (`minerVoutCount = 0`).
* **Autonomous Mode:** The server leaves reward satoshis unallocated (`unallocatedRewardSats > 0`). The miner constructs its own `minerVouts` up to this satoshi budget and sets `minerVoutCount`.
* **Reward & Fee Accounting Triad:** Each `MiningJob` communicates the exact economic and allocation structure of the block through three scalar fields: `totalRewardSats` (total candidate block reward ceiling = subsidy + transaction fees), `feesSats` (total transaction fees in satoshis), and `unallocatedRewardSats` (the portion available for the miner). Clients derive block subsidy without hardcoded halving arithmetic ($\text{subsidy} = \text{totalRewardSats} - \text{feesSats}$) and calculate the server/pool fee retention ($\text{poolTake} = \text{totalRewardSats} - \text{unallocatedRewardSats}$).

#### 6.2 Version Rolling & Soft Fork Voting
* **Standard AsicBoost:** The server sets `versionRollingMask = 0x1fffe000` (BIP 320), restricting miners to rolling the 16 AsicBoost bits.
* **Delegated Voting:** To delegate soft fork signaling to miners, the server unmasks additional version bits (e.g., BIP 8/9 signaling bits) in `versionRollingMask`.
* **Mask Enforcement:** Downstream miners MUST NOT alter any version bits where the corresponding bit in `versionRollingMask` is 0. If a submitted share modifies version bits outside `versionRollingMask`, the server MUST reject the share with `ShareStatus.invalidVersion`.
* **Policy Guidance:** Exposing signaling bits in `versionRollingMask` is an optional server policy choice (see [Section 2.5](#25-version-rolling-soft-fork-policy)). Servers and mining daemons SHOULD restrict `versionRollingMask` to BIP 320 AsicBoost (`0x1fffe000`) by default, managing consensus signaling centrally via the base `version` field, unless the operator intentionally delegates hashpower-weighted voting to downstream workers (such as in sovereign solo mining setups).

#### 6.3 ScriptSig Graffiti
* **Fleet Identifier:** The server controls and reserves the leading scriptSig bytes in `MiningJob.scriptSigHead` (enforcing the mandatory BIP 34 block height push and optional pool banner).
* **Worker Tagging:** The miner controls the trailing bytes inside `SubmitShare.scriptSigTail` (local rolled nonce counter + optional miner graffiti), subject to `maxScriptSigLen`.
* **Graffiti Budget Control:** A server or pool wishing to restrict or forbid miner graffiti MAY constrain `maxScriptSigLen` during registration to the exact byte budget needed for the required height, partitions, and minimal 4-byte rolled counter ($\text{maxScriptSigLen} = \text{len}(\text{scriptSigHead}) + \text{len}(\text{scriptSigBody}) + 4$).

---

### 7. ScriptSig Slicing & Partition Assignment

#### 7.1 Wire Invariants
1. `RegisterResponse.scriptSigBody` is an opaque byte sequence assigned by the server.
2. The server MUST ensure that `scriptSigBody` is unique among all concurrent active sessions sharing a template stream.
3. The client MUST construct `scriptSig` as:
   $$\text{scriptSig} = \text{scriptSigHead} \,||\, \text{scriptSigBody} \,||\, \text{scriptSigTail}$$
4. Total `scriptSig` length MUST NOT exceed `maxScriptSigLen` (typically 100 bytes per BIP 34 standardness).

#### 7.2 Session Partition Allocation Strategies
The server MUST allocate distinct, disjoint `scriptSigBody` byte sequences across all concurrent active sessions sharing a template stream to ensure disjoint proof-of-work search spaces across workers.

The specific scheme used by the server to generate unique partitions is an internal implementation detail, provided the resulting total scriptSig fits within the available scriptSig budget (`maxScriptSigLen`). For example, servers MAY allocate unique partitions using a monotonic atomic counter encoded with 7-bit continuation varints (LEB128):
* Values `0 .. 127`: Encoded in 1 byte.
* Values `128 .. 16,383`: Encoded in 2 bytes.
* Values `16,384 .. 2,097,151`: Encoded in 3 bytes.

Intermediary proxies MAY nest partitions hierarchically by appending their own local counter:
$$\text{scriptSigBody}_{\text{worker}} = \text{scriptSigBody}_{\text{proxy}} \,||\, \text{varint}(\text{workerId})$$

---

### 8. Share Difficulty Management (Vardiff)

Stratum Local uses an exact 32-byte difficulty boundary `target` (little-endian byte order):
$$\text{SHA256d}(\text{header}) \le \text{target}$$
Both the candidate header double-SHA256 hash and `target` are evaluated as 256-bit little-endian unsigned integers.

1. **Vardiff Hierarchy:** Variable difficulty retargeting (`SetTarget`) MUST only be performed by the layer directly adjacent to physical mining hardware. Intermediary farm proxies and aggregators MUST set `nominalHashRate = 0` during registration and manage downstream difficulty locally.
2. **Initial Target:** `RegisterResponse.initialTarget` is derived from the physical worker's reported `nominalHashRate` to target standard 10–20 second share intervals. For sessions with `nominalHashRate == 0`, the server assigns a static network default target.
3. **Dynamic Retargeting:** The server MAY adjust targets dynamically via `SetTarget` only for active sessions reporting `nominalHashRate > 0`. Upstream servers MUST NOT vardiff sessions with `nominalHashRate == 0`.
4. **Grace Window:** The client MUST update its comparison target upon receipt of `SetTarget`. Shares generated under a previous target during propagation SHOULD be evaluated gracefully for up to 30 seconds.
5. **Session Scope:** `SetTarget` operates on a **per-connection / per-session** basis. Once received, the target applies immediately to all subsequent shares evaluated across that transport connection until another `SetTarget` is received. It is completely decoupled from individual `MiningJob` template updates.

---

### 9. Transport Layer

Stratum Local strictly decouples application-layer message serialization from network transport framing. Direct Framed TCP (`stratum-local://`) on port `8336` is the normative default transport for mining hardware and mining daemons.

Full framing profiles and network bindings—including Direct Framed TCP and UDP Multicast for high-density mining farms—are specified in [Appendix A: Transport Bindings & Network Framing](#appendix-a-transport-bindings-network-framing).

---

## Protocol Comparison

| Metric / Feature | Stratum V1 | Stratum V2 (SV2) | Stratum Local |
| :--- | :--- | :--- | :--- |
| **Transport Protocol** | Raw TCP Stream | TCP with Noise encryption | Framed TCP (Default) or UDP Multicast ([Appendix A](#appendix-a-transport-bindings-network-framing)) |
| **Ports for Open Templates** | N/A (Closed) | 3 ports (Mining, JDP, TDP) | 1 single port (TCP default; optional multicast on LAN) |
| **Serialization** | ASCII JSON-RPC | Binary frames | Cap'n Proto (Unpacked) |
| **Transaction List Overhead** | None (Closed) | Full `wtxid` list (~96 KB) | Merkle Path only (~384 bytes) |
| **Coinbase Output Autonomy** | Closed | Closed (Standard/Extended); Open (JDP) | Configurable via `unallocatedRewardSats` |
| **Consensus Pre-Validation** | No | No | Yes (`Mining.checkBlock`) |
| **Non-Custodial Fee Injection** | No | Custom proxy logic | Native via `templateVouts` |
| **Embedded Client Footprint** | Dynamic JSON parsing | Complex multi-role state machine | Zero-allocation pointer offsets |

---

## Rationale

### 1. Direct Framed TCP with Unpacked Serialization
Direct Framed TCP (`stratum-local://`) avoids the framing overhead of HTTP handshakes and WebSocket masks. Unpacked Cap'n Proto serialization provides fixed 64-bit word alignments, enabling static buffer reads on local networks.

### 2. Cap'n Proto Encoding and Node Decoupling
Stratum Local defines its own schema (`stratum.capnp`) rather than exposing Bitcoin Core's internal `mining.capnp` directly. This decouples hardware firmware from internal node IPC revisions across Bitcoin Core releases, while avoiding the transfer of full mempool transaction vectors over mining links.

### 3. UDP Multicast for Local Farms
Transmitting template updates sequentially over large numbers of unicast TCP connections introduces propagation delay during chain tip updates. Multicasting `MiningJob` datagrams delivers templates to farm subnets simultaneously, minimizing stale work.

### 4. Public Network Operation
While optimized for local networks and mining daemons, Stratum Local MAY be used across public networks by encapsulating connections in TLS (`stratum-local+tls://`) on port `8337`, providing confidentiality and authentication without protocol-level changes.

---

## Backwards Compatibility

Stratum Local is an application-layer mining protocol and introduces no consensus changes. It operates independently of existing Stratum V1 and Stratum V2 deployments. For a conceptual comparison and field mapping glossary between Stratum V1, Stratum V2, and Stratum Local, see the reference documentation (<https://git.mutatrum.com/mutatrum/stratum-local/src/branch/master/docs/translation-reference.md>).

---

## Reference Implementation

* **Reference Implementation:** Reference mining daemon (`stratum-locald`) interfacing Bitcoin Core with local mining hardware: <https://git.mutatrum.com/mutatrum/stratum-local>.

### Auxiliary Files

The following auxiliary files accompany this specification in the [`bip-stratum-local/`](bip-stratum-local/) directory:
* **Canonical Wire Schema:** Cap'n Proto schema: [`bip-stratum-local/stratum.capnp`](bip-stratum-local/stratum.capnp).
* **Protocol Test Vectors:** Comprehensive normative binary test vectors: [`bip-stratum-local/test-vectors.md`](bip-stratum-local/test-vectors.md).

---

## Test Vectors

Normative wire test vectors for all protocol messages (including 4-byte BE length prefix transport framing, Cap'n Proto single-segment stream headers, root pointers, struct data words, and annotated deconstructed byte arrays) are provided in:
* **Protocol Test Vectors:** [bip-stratum-local/test-vectors.md](bip-stratum-local/test-vectors.md).

---

## Security Considerations

1. **Local Network Scope & WAN Security:** Cleartext framed TCP (`stratum-local://`) and UDP Multicast (`stratum-local+mcast://`) are intended strictly for trusted local area networks. For wide-area or internet routing, TLS encryption (TLS-encapsulated TCP `stratum-local+tls://` on port `8337`) MUST be enforced.
2. **Denial-of-Service Limits:** Servers SHOULD enforce a maximum frame size of 64 KiB to prevent malicious clients from exhausting server memory.
3. **Reward Bounds:** Servers MUST verify that $\sum \text{minerVouts} \le \text{unallocatedRewardSats}$. Submissions exceeding available reward satoshis MUST be rejected with `ShareStatus.invalidCoinbase`.
4. **Coinbase Weight Ceiling & Budgeting:** Servers MUST enforce that candidate coinbases do not exceed the template weight reservation (`MiningJob.coinbaseWeightBudget`). Submissions that violate the weight ceiling MUST be rejected locally with `ShareStatus.invalidCoinbase` (`reason = "coinbase-weight-exceeded"`) to prevent submitting oversized blocks that violate consensus weight limits (`bad-blk-weight`).
5. **Version Rolling:** Servers MUST verify that rolled version bits conform to `MiningJob.versionRollingMask`. Submissions altering disallowed consensus version bits MUST be rejected with `ShareStatus.invalidVersion`.
6. **Partition Uniqueness:** Servers MUST ensure that `scriptSigBody` values are unique among all active connected workers. If a server restarts, it MUST regenerate session identifiers to prevent duplicate share collisions.

---

<a id="appendix-a"></a>
## Appendix A: Transport Bindings & Network Framing

Stratum Local supports Direct Framed TCP and UDP Multicast network transport bindings. Both bindings encapsulate identical unpacked Cap'n Proto `StratumMessage` payloads.

### A.0 URI Schemes & Transport Identification

Mining endpoints and hardware configurations MUST use the following canonical URI schemes to identify transport bindings:

| URI Scheme | Transport Protocol | Default Port | Description |
| :--- | :--- | :--- | :--- |
| `stratum-local://[user@]host[:port]` | Direct Framed TCP (Default) | `8336` | Cleartext framed TCP for trusted local area networks. |
| `stratum-local+tls://[user@]host[:port]` | Direct Framed TCP (TLS) | `8337` | TLS-encapsulated framed TCP for wide-area routing (`stratum-local+tcps://` accepted as alias). |
| `stratum-local+mcast://group_ip[:port]` | UDP Multicast | `8336` | One-way candidate job distribution across local farm subnets. |

If the port is omitted from the URI, the client MUST assume the default port specified in the table above.

### A.1 Direct Framed TCP (`stratum-local://`, `stratum-local+tls://`) (Normative Default)

Direct Framed TCP is the primary transport for Stratum Local, optimized for resource-constrained microcontrollers, ASIC control boards, and local mining daemons:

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

### A.2 Optional Farm Distribution: UDP Multicast (`stratum-local+mcast://`)

On local networks with many workers, servers MAY broadcast `MiningJob` messages over UDP multicast as a single transmission to all receivers on the subnet:

* **Multicast Group:** Administratively scoped IPv4 multicast (RFC 2365, e.g., `239.255.83.36:8336`) or IPv6 site-local multicast (e.g., `ff05::8336`).
* **Datagram Framing:** Each UDP datagram encapsulates exactly one **unpacked** Cap'n Proto `StratumMessage` envelope containing a `MiningJob`. The message MUST fit within a single unfragmented Ethernet MTU (1,500 bytes). No length prefix is required as UDP preserves datagram boundaries natively.
* **Unicast Operations:** Handshake registration (`RegisterRequest` / `RegisterResponse`), share submissions (`SubmitShare`), feedback (`ShareResponse`), and difficulty adjustments (`SetTarget`) remain on the bidirectional unicast TCP connection (`stratum-local://`).
* **Dual Unicast Stream & Loss Resilience:** Because UDP multicast is unacknowledged and subject to packet loss, servers broadcasting jobs over UDP multicast MUST concurrently transmit candidate `MiningJob` messages over each connected worker's unicast TCP stream. The unicast TCP stream serves as an authoritative, reliable fallback.
* **Normative Deduplication:** Workers listening on both the multicast group and unicast TCP stream MUST deduplicate incoming jobs by `jobId`. If a worker receives a `MiningJob` whose `jobId` is less than or equal to its currently active `jobId`, it MUST discard the message immediately without resetting or disrupting hardware hashing state.
* **Multicast Trust Model & Security:** UDP multicast distribution operates without transport-level authentication or encryption. Any host attached to the local broadcast domain or VLAN can inject forged `MiningJob` datagrams. Multicast distribution MUST be restricted to physically isolated or VLAN-segmented mining networks.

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
A canonical `MiningJob` with 12 to 14 Merkle branches and 1 to 3 required outputs serializes to approximately 788 to 838 bytes:
* **Cap'n Proto Framing & Envelope:** ~88 bytes
* **Scalar Header Fields & Job Metadata:** 72 bytes (9 words, including `coinbaseWeightBudget`)
* **PrevHash:** 32 bytes
* **ScriptSigHead:** ~8 to 40 bytes (BIP 34 height push + optional banner)
* **MerklePath (12–14 branches $\times$ 32 bytes + list pointers):** ~450 to 560 bytes
* **TemplateVouts (SegWit commitment + fee outputs):** ~50 to 150 bytes

A 2,048-byte receive buffer provides over 1.5$\times$ headroom above typical production block templates. A 4,096-byte buffer provides a conservative ceiling for templates with dozens of auxiliary outputs.

### B.2 Minimal Field Set for Delegated Operation

When operating in delegated fleet mode (`unallocatedRewardSats == 0`), an embedded microcontroller only needs to parse a small subset of fields from `MiningJob` to construct candidate headers, roll nonces, and fold Merkle branches. The remaining fields can be verified or bypassed without deserialization:

| Field | Type | Action | Purpose & Verification Invariant |
| :--- | :--- | :--- | :--- |
| `jobId` | `UInt64` | Parse | Identifies active template; echoed in `SubmitShare.jobId`; used to deduplicate multicast/unicast streams. |
| `versionRollingMask` | `UInt32` | Parse | Bitmask of rollable version bits; limits ASIC version rolling (BIP 320). |
| `scriptSigHead` | `Data` | Parse | Serialized scriptSig head (BIP 34 height push + optional banner); injected into coinbase vin 0 before `scriptSigBody`. |
| `coinbaseSequence` | `UInt32` | Parse / Copy | Candidate coinbase input `nSequence` (e.g., `0xFFFFFFFF`, or `0xFFFFFFFE` for BIP 54); copied to coinbase vin 0. |
| `templateVouts` | `Data` | Pass-Through | Opaque contiguous byte slice of serialized `TxOut`s. Concatenated directly into coinbase `vout` array without parsing individual `TxOut`s. |
| `templateVoutCount` | `UInt16` | Parse / Sum | Number of serialized `TxOut` records in `templateVouts`; added to `minerVoutCount` to form coinbase `vout` count. |
| `coinbaseLockTime` | `UInt32` | Parse / Copy | Candidate coinbase transaction `nLockTime` (e.g., `0`, or `height - 1` for BIP 54); copied to coinbase transaction locktime. |
| `merklePath` | `Data` | Parse | Contiguous buffer of 32-byte intermediate branch hashes; branch count is `len / 32`. Folded with Leaf 0 (`hash0`) to compute `merkleRoot`. |
| `version` | `UInt32` | Parse | Base block header version; copied to bytes 0..3 of the 80-byte candidate header. |
| `prevHash` | `Data` (32B) | Parse | Previous block hash; copied to bytes 4..35 of the 80-byte candidate header. |
| `ntime` | `UInt32` | Parse / Copy | Base block header timestamp; copied directly to bytes 68..71 of candidate header. Miners MAY roll forward as seconds tick. |
| `nbits` | `UInt32` | Parse | Network difficulty target in compact format; copied to bytes 72..75 of candidate header. |
| `height` | `UInt32` | Ignore / Display | Informational display only; BIP 34 block height is already committed inside `scriptSigHead`. |
| `totalRewardSats` | `UInt64` | Parse / Display | Total block reward in satoshis (subsidy + fees = coinbasevalue). Enables percentage splits, fee auditing, and UI display without TxOut parsing. |
| `feesSats` | `UInt64` | Ignore / Display | Total candidate transaction fees in satoshis; enables fee breakdown display. |
| `unallocatedRewardSats` | `UInt64` | Verify | MUST be `0`. If `> 0`, delegated client lacks configured payout output scripts and SHOULD NOT hash. |
| `txCount` | `UInt32` | Ignore / Display | Candidate block transaction count for OLED/dashboard displays. |
| `coinbaseWeightBudget` | `UInt32` | Parse / Verify | Remaining BIP 141 Weight Units (WU) available for miner additions. Word 8, bytes 0..3 (`d + 64`). A value of `0` or omitted field defaults to `4000` WU. When constructing custom `minerVouts`, the client MUST ensure `(len(scriptSigTail) + len(minerVouts)) * 4 <= coinbaseWeightBudget`. |

### B.3 Cap'n Proto Micro-Reader Outline (Informative)

> [!NOTE]
> This section is non-normative and provides an informative implementation outline for firmware developers reading unpacked messages without dynamic libraries. The authoritative wire layout is defined exclusively by the compiled schema (`stratum.capnp`) and the official Cap'n Proto binary encoding specification.

On resource-constrained microcontrollers, an embedded client can decode unpacked `StratumMessage` frames using direct 64-bit word pointer arithmetic:

#### 1. Frame Header, Stream Layout & Serialization Profile
A Direct Framed TCP packet begins with a 4-byte big-endian length prefix, followed by the Cap'n Proto unpacked segment table:
```
[4 bytes: Message Length L (Big-Endian UInt32)]
[4 bytes: Segment Count - 1 (UInt32 LE, 0x00000000 = 1 segment)]
[4 bytes: Segment 0 Word Count W (UInt32 LE)]
```
For single-segment messages (count = 1, odd), Segment 0 starts immediately at byte offset 8 relative to the Cap'n Proto stream payload.

* **Unpacked Flat Stream Format:** Messages MUST be serialized as unpacked Cap'n Proto streams (single-segment stream format, e.g., `capnp::messageToFlatArray` in C++ or `msg.to_bytes()` in Python). Packed stream serialization (`capnp::writePackedMessage`) MUST NOT be used on mining links. Unpacked framing preserves 64-bit alignment and eliminates CPU-intensive bitmask compression passes.
* **Single-Segment Constraint:** Every serialized message MUST reside in a single contiguous segment (Segment 0). Senders MUST NOT emit multi-segment stream tables. Word 0 of every serialized payload is the 8-byte Cap'n Proto stream header specifying a single segment (`seg0_words = (total_bytes / 8) - 1`).
* **Zero-XOR Direct Memory Mapping (No Schema Defaults):** Under standard Cap'n Proto binary encoding, scalar fields with schema defaults are serialized XORed with their default value ($\text{stored} = \text{actual} \oplus \text{default}$). To ensure raw byte buffers on the wire match consensus and protocol integers verbatim, `stratum.capnp` strictly omits non-zero schema defaults across all message types. Constrained C firmwares can directly dereference 8-bit, 16-bit, 32-bit, and 64-bit scalar fields from the buffer at known fixed word offsets (e.g., `*(const uint32_t*)(data + offset)`) with zero XOR transformations and without requiring Cap'n Proto runtime libraries.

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
Exact word and bit offsets are determined by the compiled schema (`stratum.capnp`) and the official Cap'n Proto binary encoding specification; the outline below is illustrative only. Implementers SHOULD consult the normative test vectors ([Test Vectors](#test-vectors)) as the golden reference for wire packing—specifically [Test Vector 2](bip-stratum-local/test-vectors.md#2-registerresponse) for `RegisterResponse` scalar packing (`status`, `maxScriptSigLen`, and `networkMagic`) and [Test Vector 3](bip-stratum-local/test-vectors.md#3-miningjob) for `MiningJob` (`dataWordCount = 9`).

##### MiningJob Wire Memory Layout & Word Offsets

`MiningJob` contains 9 data words ($D = 9$, 72 bytes) and 4 pointer words ($P = 4$):

| Word Index | Byte Offset | Type | Field Name | Consensus Encoding & Content |
| :--- | :--- | :--- | :--- | :--- |
| **Word 0** | `d + 0..7` | `UInt64` | `jobId` | Monotonic 64-bit template sequence ID (LE) |
| **Word 1** | `d + 8..11` | `UInt32` | `versionRollingMask` | Permitted rollable version bits (BIP 320, LE) |
| | `d + 12..15` | `UInt32` | `coinbaseSequence` | Input `nSequence` for coinbase vin 0 (LE) |
| **Word 2** | `d + 16..19` | `UInt32` | `coinbaseLockTime` | Coinbase transaction `nLockTime` (LE) |
| | `d + 20..23` | `UInt32` | `version` | Candidate block header `nVersion` (LE) |
| **Word 3** | `d + 24..27` | `UInt32` | `ntime` | Candidate block header `nTime` (LE) |
| | `d + 28..31` | `UInt32` | `nbits` | Target difficulty in compact format (LE) |
| **Word 4** | `d + 32..35` | `UInt32` | `height` | Candidate block height (LE) |
| | `d + 36..39` | `UInt32` | `txCount` | Total transactions in candidate block (LE) |
| **Word 5** | `d + 40..47` | `UInt64` | `totalRewardSats` | Total candidate block subsidy + fees (LE) |
| **Word 6** | `d + 48..55` | `UInt64` | `feesSats` | Mempool transaction fees (LE) |
| **Word 7** | `d + 56..63` | `UInt64` | `unallocatedRewardSats` | Unallocated payout budget in satoshis (LE) |
| **Word 8** | `d + 64..67` | `UInt32` | `coinbaseWeightBudget` | Remaining weight budget in WU (LE, 0 = 4000 WU) |
| | `d + 68..69` | `UInt16` | `templateVoutCount` | Number of serialized TxOut records in `templateVouts` (LE) |
| | `d + 70..71` | `UInt16` | *(Reserved)* | Zero-initialized padding |
| **Word 9** | `ptr + 0` | `Data` | `scriptSigHead` | Pointer to BIP 34 height push + graffiti |
| **Word 10** | `ptr + 1` | `Data` | `templateVouts` | Pointer to contiguous buffer of serialized `TxOut`s |
| **Word 11** | `ptr + 2` | `Data` | `merklePath` | Pointer to contiguous buffer of 32-byte Merkle branch hashes |
| **Word 12** | `ptr + 3` | `Data` | `prevHash` | Pointer to 32-byte previous block hash (LE) |

* **Scalar Fields & Direct Reading:** Scalar values reside in the struct's data section and are read directly as little-endian integers. Because `stratum.capnp` defines no non-zero schema defaults, scalar fields are stored verbatim without XOR masking, allowing firmware to read values using standard little-endian pointer dereferences (e.g., `*(const uint32_t*)data_ptr`) without performing XOR decoding.
* **Decoder Guidelines for Dynamic Pointers & Defaults:**
  - The pointer section base is dynamically calculated as:
    $$\text{ptr\_base} = \text{struct\_idx} + \text{data\_words}$$
  - Decoders MUST read `coinbaseWeightBudget` at `d + 64` when `data_words >= 9`.
  - If `data_words < 9` (e.g. legacy emitters with 8 data words) or if the decoded value is `0`, decoders MUST treat the budget as `4000` WU.
  - Decoders read `templateVoutCount` at `d + 68` when `data_words >= 9`.
* **Pointer Fields:** References to variable-length elements (e.g., `prevHash`, `scriptSigHead`, `merklePath`, `templateVouts`) reside in the struct's pointer section. A pointer at word index $W$ targeting offset $A$ resolves to:
  $$\text{target\_word} = W + 1 + A$$
* **Blob Data Length:** For 1-byte element list pointers (`Data`), bits 35..63 indicate the byte length $N$, allowing verification without deserialization (e.g., asserting $N == 32$ for `prevHash`).

### B.4 Simplified Legacy Coinbase Concatenation

In delegated mode (`unallocatedRewardSats = 0`), the client constructs the candidate legacy coinbase transaction to derive the Leaf 0 hash ($\text{hash}_0 = \text{txid}$) using direct byte concatenation:

```
[4B nVersion=2] || [1B vinCount=1] || [36B prevout (0x00...00, 0xFFFFFFFF)] ||
[CompactSize scriptSigLen] || [scriptSigHead] || [scriptSigBody] || [scriptSigTail] ||
[4B coinbaseSequence] ||
[CompactSize voutCount = templateVoutCount] || [templateVouts (concatenated TxOuts)] ||
[4B coinbaseLockTime]
```

Under BIP 141, the coinbase transaction ID (`txid`) committed to Leaf 0 of the block Merkle tree is computed from the legacy transaction serialization (which strictly omits the witness marker, flag, and witness stack). Microcontrollers do not parse, assemble, or hash witness stacks.

