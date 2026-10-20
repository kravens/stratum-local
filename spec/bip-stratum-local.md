```
  BIP: ?
  Layer: API/RPC
  Title: Stratum Local: Binary Local Mining Protocol
  Authors: mutatrum <mutatrum@gmail.com>
  Status: Draft
  Type: Specification
  Assigned: ?
  License: BSD-2-Clause OR CC0-1.0
  Requires: 34, 141, 320
```

## Copyright

This BIP is dual-licensed under the Open Source Initiative BSD 2-Clause License and Creative Commons CC0 1.0 Universal Public Domain Dedication.

---

## Abstract

This specification defines **Stratum Local**, a binary local mining protocol for embedded microcontrollers, farm infrastructure, and mining daemons interfacing with Bitcoin Core's Mining IPC.

Stratum Local specifies:
1. **Normative Default Transport:** Direct Framed TCP (`stratum-local://` on port `3332`) for mining hardware and core daemons, with specialized transport bindings specified in [Appendix A](#appendix-a-transport-bindings-network-framing).
2. **Zero-Copy Message Layer:** Unpacked Cap'n Proto binary serialization (`stratum.capnp`), enabling in-place direct memory access from network receive buffers without decoding passes or dynamic heap allocation ([Appendix B](#appendix-b-minimal-embedded-profile-buffer-sizing)).
3. **Uniform Job Distribution:** Candidate `MiningJob` messages are broadcast-identical for all workers on a template stream; search-space partitioning (`workerPrefix`) is assigned once at registration, eliminating per-client job serialization and multi-worker search collisions.
4. **Autonomous and Delegated Modes:** Work distribution supporting custom miner payouts (`minerVouts`), scriptSig tagging, and soft-fork version signaling alongside zero-configuration delegated fleets over a single connection and port.
5. **Composable Pipeline:** Associative prefix routing and associative coinbase output concatenation, allowing independent stages - such as farm aggregators, splitters, fee injectors, and pool coordinators - to be chained or nested without per-stage job reconstruction.

---

## Motivation

### Limitations of Existing Protocols

* **Stratum V1 (SV1):** Relies on line-delimited ASCII JSON-RPC with hexadecimal string encoding, increasing bandwidth and requiring dynamic memory allocation on microcontrollers. SV1 templates are closed; miners cannot construct custom payouts or verify consensus validity before finding a block.
* **Stratum V2 (SV2):** Designed primarily for public wide-area networks with Noise encryption. To negotiate open templates via the Job Declaration Protocol (JDP), a miner must manage multiple concurrent encrypted connections across separate ports, which introduces significant resource overhead for embedded devices.

### Full Node Architecture Evolution

Modern Bitcoin Core releases modularize node architecture by exposing local multiprocess IPC interfaces (`interfaces::Mining`) as the successor to `getblocktemplate` (BIP 22/23), delegating network mining protocol services to external daemons.

Stratum Local is designed primarily for local area networks and mining daemons, but MAY be used over TLS (`stratum-local+tls://`) on public networks.

### Goals

1. **Direct Memory Access:** Provide in-place access to all block header, Merkle, and coinbase fields directly from receive buffers without decoding passes or dynamic memory allocation.
2. **Unified Open and Delegated Mining:** Support custom miner payouts, scriptSig tagging, and version voting alongside zero-configuration delegated fleets over a single connection and port.
3. **Mining IPC Integration:** Connect mining hardware to Bitcoin Core's multiprocess Mining IPC (`interfaces::Mining`) through a dedicated daemon, insulating hardware from internal node IPC revisions.
4. **Broadcast-Identical Jobs & Low-Latency Distribution:** Eliminate per-client job generation by decoupling search-space partitioning (`workerPrefix` and `jobPrefix`) from template bodies. The resulting identical `MiningJob` can be fanned out instantaneously across local subnets via unicast copy or single-datagram UDP multicast, minimizing template propagation delay.
5. **Composable Mining Pipeline:** Treat Stratum Local as a modular message bus rather than a monolithic pool server. Through associative prefix path composition and associative coinbase output concatenation, independent stages - such as farm aggregators, upstream splitters, fee injectors, and accountless pool coordinators - can be nested or chained arbitrarily without specialized miner firmware or per-stage job reconstruction.

### Non-Goals

The following domains are explicitly out of scope for Stratum Local:
1. **Pool Accounting and Financial Settlement:** While Stratum Local defines wire primitives for coinbase output composition (`templateVouts` and `minerVouts`), the protocol does not specify internal pool accounting algorithms (e.g., PPLNS, FPPS), credit ledgers, or custodial payment settlement between pools and workers. Reward calculation and settlement remain strictly the domain of external pool daemons.
2. **Wide-Area Noise-Encrypted Overlay Networks:** Stratum Local is optimized for local networks, on-premise farms, and mining daemons. Multi-hop encrypted routing overlays on untrusted public WANs are addressed by protocols such as Stratum V2.
3. **In-Tree Bitcoin Core Integration:** In accordance with Bitcoin Core's modular architecture, Stratum Local does not propose embedding network mining servers directly into `bitcoind`; network mining protocols are served exclusively by external daemons interfacing over Mining IPC.
4. **Consensus Rule Changes:** Stratum Local introduces no soft forks, hard forks, or consensus rule changes.

---

## Conventions

The key words "MUST", "MUST NOT", "REQUIRED", "SHALL", "SHALL NOT", "SHOULD", "SHOULD NOT", "RECOMMENDED", "MAY", and "OPTIONAL" in this document are to be interpreted as described in RFC 2119.

Protocol-specific nouns are introduced at first use in the [Specification](#specification) and collected for reference in [Appendix C: Glossary](#appendix-c-glossary).

---

## Specification

### 1. Message Encoding & Wire Schema

All Stratum Local messages are serialized using the Cap'n Proto binary encoding specification. Messages MUST be serialized as single-segment, unpacked Cap'n Proto streams (`stratum.capnp`). Cap'n Proto XORs scalar fields with their schema defaults on the wire ($\text{stored} = \text{value} \oplus \text{schemaDefault}$). The schema therefore uses only zero defaults so field bytes match logical consensus values verbatim without decoding, which allows fixed-offset reads on constrained clients (see [Appendix B.3](#b3-capn-proto-micro-reader-outline-informative)).

The canonical schema is specified below and provided in [`proto/stratum.capnp`](../proto/stratum.capnp):

```capnp
# Copyright (c) 2026 The Stratum Local Authors
# SPDX-License-Identifier: BSD-2-Clause OR CC0-1.0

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
    workerPrefix      @3 :UInt32;   # Session-local LEB4 single-hop partition prefix (see §4.2); budget is derived
    rejectReason      @4 :Text;     # Diagnostic explanation if status != accepted (empty on accept)
}

enum RegisterStatus {
    accepted          @0;           # Handshake accepted; session active
    unauthorized      @1;           # Authentication failed (miner should NOT retry with same credentials)
    rejected          @2;           # Generic or policy rejection (miner inspects rejectReason)
}

# 2. Candidate Job Distribution
struct MiningJob {
    # --- 1. Job Control & Dispatch ---
    jobId                 @0 :UInt32;      # Monotonic job sequence ID
    versionRollingMask    @1 :UInt32;      # Allowed rollable version bits (BIP 320 Overt AsicBoost + voting)
    jobPrefix             @2 :UInt32;      # Self-describing 1-based Nibble-LEB4 upstream path prefix (0 = root)

    # --- 2. Candidate Coinbase Assembly Envelope (Leaf 0) ---
    coinbaseVersion       @3 :UInt32;      # Coinbase transaction nVersion in consensus wire order (LE; e.g. 2, or 1 for legacy SV1 bridges)
    scriptSigHead         @4 :Data;        # Mandatory BIP 34 block height push + optional server/fleet graffiti
    coinbaseSequence      @5 :UInt32;      # Coinbase input nSequence in consensus wire order (LE; e.g. 0xFFFFFFFF, or 0xFFFFFFFE for BIP 54)
    templateVouts         @6 :Data;        # Mandatory consensus outputs serialized verbatim as contiguous TxOuts
                                           # (Contains SegWit commitment: OP_RETURN 0xaa21a9ed..., pool fees, server payouts)
    coinbaseLockTime      @7 :UInt32;      # Coinbase transaction nLockTime in consensus wire order (LE; e.g. 0, or height - 1 for BIP 54)
    scriptSigTail         @8 :Data;        # Optional trailing scriptSig bytes

    # --- 3. Merkle Root Construction ---
    merklePath            @9 :Data;        # Contiguous concatenation of 32-byte intermediate transaction hashes in internal SHA256d order
                                           # (Ordered from deepest leaf to Merkle root; branch count is len(merklePath) / 32)

    # --- 4. Block Header Consensus Fields (80-Byte Block Header) ---
    version               @10 :UInt32;     # Base block version (little-endian)
    prevHash              @11 :Data;       # 32-byte previous block hash in consensus wire order (LE)
    ntime                 @12 :UInt32;     # Base block header timestamp in consensus wire order (LE)
    nbits                 @13 :UInt32;     # Network difficulty target in compact format (LE)

    # --- 5. Block Template Telemetry & Resource Budgets ---
    height                @14 :UInt32;     # Block height being mined
    totalSats             @15 :UInt64;     # Total candidate block reward in satoshis (subsidy + fees = coinbasevalue)
    unallocatedSats       @16 :UInt64;     # Remaining satoshis available for miner's minerVouts
                                           # (Invariant: unallocatedSats = totalSats - sum(templateVouts[i].nValue))
                                           # If 0: server manages payouts; miner submits empty minerVouts
                                           # If > 0: miner specifies minerVouts up to this budget
    txCount               @17 :UInt16;     # Total transactions included in candidate block
    coinbaseWeightBudget  @18 :UInt32;     # Remaining BIP 141 Weight Units (WU) available for miner additions
                                           # (Invariant: (4 + len(graffiti) + len(minerVouts)) * 4 <= coinbaseWeightBudget)
    templateVoutCount     @19 :UInt16;     # Number of serialized TxOuts in templateVouts
    graffitiBudget        @20 :UInt8;      # Byte headroom available for SubmitShare.graffiti (0 = disabled)
}

# 3. Share Submission
struct SubmitShare {
    shareId           @0 :UInt8;    # Client sequence ID for ACK correlation
    jobId             @1 :UInt32;   # References MiningJob.jobId this solve was built upon
    
    # Solved Block Header Fields
    nonce             @2 :UInt32;   # Solved 32-bit nonce (LE)
    ntime             @3 :UInt32;   # Block timestamp used (>= job.ntime, LE)
    version           @4 :UInt32;   # Full 32-bit candidate header version (conforming to versionRollingMask, LE)
    minerVoutCount    @5 :UInt16;   # Number of serialized TxOuts in minerVouts (0 if minerVouts is empty)

    # Miner Coinbase Solution
    workerNonce       @6 :UInt32;   # Fixed 4-byte LE worker rolling slot: (effectivePrefix & ~mask) | (counter & mask)
    graffiti          @7 :Data;     # Miner's optional vanity text (empty if graffitiBudget == 0)
    minerVouts        @8 :Data;     # Serialized Bitcoin TxOuts paying the miner
                                    # (Sum of values must be <= unallocatedSats; empty if unallocatedSats == 0)
}

# 4. Share Feedback & Telemetry
struct ShareResponse {
    shareId           @0 :UInt8;    # Echoes SubmitShare.shareId
    jobId             @1 :UInt32;   # Echoes SubmitShare.jobId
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
* **`workerNonce` (4 bytes):** Encoded as a 32-bit unsigned integer in little-endian byte order. When concatenated into the candidate coinbase `scriptSig`, it MUST be encoded as exactly 4 bytes in little-endian order (`encode_le32(workerNonce)`).
* **`prevHash` (32 bytes):** Encoded in Bitcoin consensus internal byte order (little-endian byte array, matching the raw digest output of `SHA256d` and bytes 4..35 of the 80-byte block header). `prevHash` MUST be exactly 32 bytes in length; receivers MUST reject jobs where `len(prevHash) != 32`.
* **`target` (32 bytes):** Encoded in 256-bit little-endian byte order. `target` MUST be exactly 32 bytes in length; receivers MUST reject `SetTarget` messages where `len(target) != 32`. A proof-of-work share satisfies difficulty if and only if:
  $$\text{SHA256d}(\text{header}) \le \text{target}$$
  where both $\text{SHA256d}(\text{header})$ and $\text{target}$ are evaluated as 256-bit little-endian unsigned integers.
* **`merklePath`:** A contiguous byte buffer of concatenated 32-byte intermediate Merkle branch hashes provided in internal SHA256d byte order (little-endian, matching the direct digest output of pairwise SHA256d hashing without byte reversal). The branch count is derived as `len(merklePath) / 32`, and the byte length MUST be an exact multiple of 32 bytes.

#### 1.2 Wire Precision and Field Invariants

* **Reward Balance Invariant:** The server MUST ensure that:
  $$\text{unallocatedSats} = \text{totalSats} - \sum_{i} \text{templateVouts}[i].nValue$$
  Downstream miners MAY verify that $\text{totalSats} \ge \text{unallocatedSats}$. In delegated mode, $\text{unallocatedSats} = 0$, meaning the server allocates the entire candidate reward across template outputs. Intermediary proxies and pools MAY prepend coordination fee or payout `TxOut`s to `templateVouts` (incrementing `templateVoutCount` and reducing `unallocatedSats` by the added output values; see [Section 2.6](#26-composable-server-chaining--multi-tier-roles)) without recomputing `merklePath` or the BIP 141 witness commitment.
* **Coinbase Weight Budget Invariant:** The server calculates and transmits `MiningJob.coinbaseWeightBudget`: the remaining BIP 141 Weight Units (WU) available for miner-supplied coinbase additions (the 4-byte `workerNonce`, `graffiti`, and optional `minerVouts`), computed as the node template's remaining reserved weight minus the base coinbase weight already consumed by the server:
  $$\text{coinbaseWeightBudget} = \text{blockReservedWeight} - \text{Weight}(\text{BaseCoinbaseTx})$$
  where $\text{blockReservedWeight}$ is the total weight allocated for the coinbase transaction in the node's block template.

  For any candidate coinbase transaction constructed by the downstream miner, additions MUST satisfy:
  $$(4 + \text{len}(\text{graffiti}) + \text{len}(\text{minerVouts})) \times 4 \le \text{coinbaseWeightBudget}$$
  This is the budgeted allowance for those specific miner blobs given a fixed base coinbase, not a full BIP 141 weight recompute on device. Clients MUST verify this invariant before hashing. If candidate additions exceed `coinbaseWeightBudget`, the client MUST reject the job rather than altering or dropping payout outputs or graffiti. If a submitted share exceeds `coinbaseWeightBudget`, the server MUST reject the share with `ShareStatus.invalidCoinbase` (`reason = "coinbase-weight-exceeded"`).
* **Vout Serialization and Ordering (`minerVouts`, `templateVouts`):** `MiningJob.templateVouts` (mandatory server-provided outputs such as the BIP 141 SegWit commitment, pool fees, and server payouts) and `SubmitShare.minerVouts` (miner-constructed outputs paying custom payout addresses from `unallocatedSats`) are serialized as contiguous byte buffers of standard Bitcoin `TxOut` structures concatenated back-to-back without witness data:
  $$\text{TxOut} = [8\text{ bytes: } nValue \text{ (UInt64 LE)}] \,||\, [\text{CompactSize: } scriptPubKey\text{ length}] \,||\, [scriptPubKey\text{ bytes}]$$
  The number of serialized outputs is given by `MiningJob.templateVoutCount` and `SubmitShare.minerVoutCount`. When assembling the coinbase transaction ([Section 3.1](#31-candidate-legacy-coinbase-miner-hashing-merkle-root-derivation)), `minerVouts` MUST precede `templateVouts` ($\text{totalVoutCount} = \text{minerVoutCount} + \text{templateVoutCount}$).
* **Handling of Null vs. Empty Pointer Fields:** In Cap'n Proto, unassigned pointer fields default to a 64-bit zero NULL pointer (`0x0000000000000000`). Senders serialize omitted or empty optional fields (`scriptSigTail`, `graffiti`, `minerVouts`, `rejectReason`) as NULL pointers, avoiding superfluous allocation words in the wire payload. Receivers MUST treat NULL pointers and explicit zero-length `Data`/`Text` buffers identically: as an empty byte slice (`[]`, length 0). Mandatory consensus fields (`scriptSigHead`, `templateVouts`, `prevHash`, `target`) MUST NOT be null or empty (`merklePath` MAY be null or empty only for coinbase-only blocks where `txCount == 1`), and fixed-width cryptographic fields (`prevHash`, `target`) MUST be exactly 32 bytes in length.
* **`RegisterResponse` Partition Handshake:** When `RegisterResponse.status == accepted`, the server establishes the worker's unique session-local LEB4 `workerPrefix` ([Section 4.2](#42-leb4-partitioning-jobprefix--multi-hop-composition)). Rollable budget is derived: $\text{nonceBudget} = 32 - \text{bits}(\text{workerPrefix})$. When `RegisterResponse.status != accepted`, clients MUST NOT read or assume validity of session fields.
* **Maximum Message and Job Size Bounds:** 
  - Servers MUST NOT emit a `MiningJob` whose serialized `StratumMessage` envelope exceeds **16 KiB** (16,384 bytes). This bound ensures constrained clients can statically allocate receive buffers and reject oversized messages.
  - General application message frames MUST NOT exceed the 64 KiB framing limit defined in [Security Considerations](#security-considerations).

---

### 2. Protocol Operations & Lifecycle

```
Miner (Client)                Mining Daemon (Server)           Bitcoin Core (Node)
      |                                 |<-- createNewBlock() ----------| (initial template)
      |                                 |                               |
      |--- 1. RegisterRequest --------->|                               |
      |       (nominalHashRate)         |                               |
      |<-- 2. RegisterResponse ---------|                               |
      |    (workerPrefix LEB4)          |                               |
      |<-- 3. SetTarget (initial) ------|                               |
      |<-- 4. MiningJob (cached job) ---|                               |
      |                                 |                               |
      |    [Hash & roll workerNonce]    |                               |
      |                                 |                               |
      |--- 5. SubmitShare ------------->|                               |
      |                                 |--- checkBlock(no-PoW) ------->| (new coinbase shape)
      |                                 |--- submitSolution() --------->| (if hash <= nbits)
      |<-- SetTarget (if retarget) -----|                               |
      |<-- 6. ShareResponse ------------|                               |
      |                                 |                               |
      |                                 |<-- waitNext() (Tip / Fees) ---|
      |<-- MiningJob (new template) ----|                               |
```

#### 2.1 Registration Handshake
1. Upon connecting, the client MUST transmit `RegisterRequest` with device metadata (`userIdentity`, `userAgent`, `nominalHashRate`). Physical mining devices SHOULD transmit their hardware `nominalHashRate > 0` (in Hashes/sec, H/s) as an initial difficulty hint; proxies and aggregators with dynamic downstream fleets SHOULD set `nominalHashRate = 0`.
2. The server responds with `RegisterResponse`:
   * `status`: `RegisterStatus.accepted` on success, or a specific rejection code (`unauthorized`, `rejected`).
   * `serverAgent`: Server software/version banner (e.g. `"stratum-locald/0.1.0"`).
   * `rejectReason`: Diagnostic explanation if `status != accepted` (empty on `accepted`).
   * If `status == accepted`: establishes `workerPrefix` (session-local LEB4 single-hop partition; [Section 4.2](#42-leb4-partitioning-jobprefix--multi-hop-composition)) and `networkMagic` (4-byte Bitcoin P2P message start in consensus wire order: `0xD9B4BEF9` for mainnet, `0x283F161C` for testnet4, `0x40CF030A` for signet, `0xDAB5BFFA` for regtest). Rollable budget is derived as $\text{nonceBudget} = 32 - \text{bits}(\text{workerPrefix})$. Clients MUST reject the session if `workerPrefix` fails `leb4_is_valid_hop`. Stratum Local omits an explicit `sessionId`; the transport connection establishes the session context, and `workerPrefix` identifies the unique worker partition. Immediately following an `accepted` `RegisterResponse`, the server MUST transmit an initial `SetTarget` message (derived from `nominalHashRate` when `nominalHashRate > 0`, or the server's default starting target when `nominalHashRate == 0`), followed by the active cached `MiningJob` (if available) as separate length-prefixed frames so the client can begin hashing immediately without waiting for the next node template update. Clients MUST wait until both `SetTarget` and `MiningJob` have been received before hashing.
   * If `status == unauthorized`: authentication failed; the miner SHOULD NOT retry with the same credentials.
   * If `status == rejected`: generic or policy rejection; the miner inspects `rejectReason` and MUST disconnect or back off before reconnecting.
3. **Registration Lifecycle:** The client MUST transmit `RegisterRequest` exactly once per transport connection immediately after establishing the link. Clients MUST NOT transmit `RegisterRequest` mid-session. If registration fails or the client needs to re-negotiate worker identity, credentials, or target capabilities, it MUST disconnect and establish a new session. (See [Test Vector 2](bip-stratum-local/test-vectors.md#2-registerresponse) for the canonical data packing of `status`, `workerPrefix`, and `networkMagic`).
4. **Agent Formatting (BIP 14):** In line with Bitcoin P2P's `subver` convention ([BIP 14](https://github.com/bitcoin/bips/blob/master/bip-0014.mediawiki)), implementations SHOULD format `userAgent` and `serverAgent` strings using standard slash-delimited naming (`Name/Version (Comments)`), e.g., `"ESP-Miner/2.15.0 (Bitaxe Gamma 801; BM1370)"` or `"stratum-locald/0.1.0"`. Receivers MUST NOT reject connections solely due to unstructured or non-conforming agent strings.

#### 2.2 Job Distribution
Servers MUST construct `MiningJob` messages that do not embed per-client state. **Broadcast invariant:** All workers intended to share one multicast/unicast job fan-out MUST receive byte-identical `MiningJob` messages. Path differentiation MUST use `jobPrefix` (and session `workerPrefix`), not per-client job bodies. A proportional splitter (e.g. 60/40 across two upstream pools) emits two job streams (or time-slices jobs across the two upstreams), each carrying its respective upstream's `jobPrefix`.

Root job producers (`stratum-locald`, standalone pools, `Sv1UpstreamBridge`) MUST set `MiningJob.jobPrefix = 0`. Any intermediate proxy forwarding a job from an upstream connection that assigned the proxy prefix $P_u$ MUST set:
$$\text{out\_job.jobPrefix} = \text{Combine}(\text{in\_job.jobPrefix},\, P_u)$$
Downstream miner prefixes are never folded into `jobPrefix`.

Clients MUST recompute `effectivePrefix`, `effectiveBudget`, and `mask` on every `MiningJob`. Caching a fixed mask at registration time is non-compliant because `jobPrefix` changes dynamically on upstream failover, upstream reconnect, or splitter job rotation ([Section 4.2](#42-leb4-partitioning-jobprefix--multi-hop-composition)).

The server transmits the current cached `MiningJob` ([Section 1](#1-message-encoding-wire-schema)) to each client immediately upon successful registration, and broadcasts updated `MiningJob` messages whenever the chain tip advances, mempool transaction fees increase, or the active template is refreshed.

##### Work Invalidation & Job Switching Policy
Work invalidation and job switching are governed by three normative rules:

* **New Chain Tip (`prevHash` Differs):** Clients MUST abandon active work immediately when `MiningJob.prevHash` differs from the job currently being hashed. A new `prevHash` signals a new block on the network, rendering all prior work consensus-invalid. Servers MUST reject any subsequent shares referencing jobs built upon superseded `prevHash` values with `ShareStatus.staleShare`.
* **Upstream Route / Partition Change (`jobPrefix` Differs):** Clients MUST abandon active work immediately when `MiningJob.jobPrefix` differs from the job currently being hashed, even if `prevHash` is unchanged. A changed `jobPrefix` signals an upstream failover, session reconnect, or splitter target rotation; shares generated under the superseded `jobPrefix` carry an obsolete `effectivePrefix` and will be rejected upstream.
* **In-Tip Template Refresh (`prevHash` and `jobPrefix` Unchanged, `jobId` Increases):** When `prevHash` and `jobPrefix` are unchanged but `jobId` increases, clients SHOULD switch to the new job promptly; they MAY finish the current nonce range if the hardware cannot preempt cleanly. Prior jobs referencing the active session remain consensus-valid, and servers MUST continue to accept and validate shares built on recent, unexpired jobs referencing the active chain tip.

##### Timestamp Policy (ntime)
Block header timestamps are governed by the following normative rules:
* **Server Baseline:** Servers MUST set `MiningJob.ntime` to $\max(\text{MTP} + 1, \text{network-adjusted time})$ when building the job - where Median Time Past ($\text{MTP}$) is the median timestamp of the preceding 11 blocks (BIP 113) and network-adjusted time is the node's peer-adjusted consensus clock - rather than raw $\text{MTP} + 1$ when adjusted time is ahead.
* **Client Handling:** Clients MUST set `SubmitShare.ntime` $\ge$ `job.ntime` and MUST NOT advance `ntime` faster than elapsed wall-clock time. Synthetic `ntime` rolling is forbidden; additional search space MUST use `workerNonce` (bounded by per-job `effectiveBudget`) and/or version bits under `versionRollingMask`. Clients without local clocks or NTP synchronization copy `job.ntime` directly into the candidate header without alteration.
* **Server Validation:** Servers MUST reject with `ShareStatus.invalidTime` if `share.ntime < job.ntime` or `share.ntime > adjustedTime + 7200`.

#### 2.3 Share Submission
When a miner finds a header meeting its assigned difficulty target ($\text{SHA256d}(\text{header}) \le \text{target}$):
1. The miner submits `SubmitShare` containing header parameters (`nonce`, `ntime`, `version`, `minerVoutCount`), the 4-byte `workerNonce`, optional `graffiti`, and custom `minerVouts`.
   * If `unallocatedSats == 0`, `minerVouts` MUST be empty and `minerVoutCount` MUST be `0`.
   * If `unallocatedSats > 0`, $\sum \text{minerVouts}[j].nValue \le \text{unallocatedSats}$.
   * If `graffitiBudget == 0`, `graffiti` MUST be empty (`[]`).
   * If `graffitiBudget > 0`, $\text{len}(\text{graffiti}) \le \text{graffitiBudget}$.
   * $(\text{workerNonce} \ \& \ \sim\text{mask}) == \text{effectivePrefix}$, where $\text{effectivePrefix} = \text{Combine}(\text{job.jobPrefix},\, \text{session.workerPrefix})$ and $\text{mask}$ is derived from $\text{effectiveBudget}$ ([Section 4.2](#42-leb4-partitioning-jobprefix--multi-hop-composition)). Mismatch MUST be rejected with `ShareStatus.invalidCoinbase` (`reason = "invalid-worker-prefix"`).
2. The server acknowledges with `ShareResponse`:
   * `status`: `accepted` if valid, or an error status code (`invalidCoinbase` when the reconstructed coinbase violates reward, weight, scriptSig, `workerNonce` prefix, or consensus rules).
   * `blockFound`: Set to `true` when the share meets the network target (`nbits`) and is submitted to the node (Step 3).
   * `reason`: Human-readable diagnostic description (e.g. `"stale-prevhash"`, `"invalid-merkle"`, or `"valid"` on acceptance).
3. **Solution Submission:** When a valid share satisfies the global network target ($\text{SHA256d}(\text{header}) \le \text{nbits}$), the server MUST reconstruct the candidate block with the extended witness coinbase ([Section 3.2](#32-extended-witness-coinbase-assembly-server-solution-relay)), submit the solution to the node (e.g., via `submitSolution()`), and return `ShareResponse` with `blockFound = true`.
4. **Consensus Pre-Validation:** Servers SHOULD validate candidate coinbases against consensus (e.g., via Bitcoin Core `checkBlock(checkPow = false)`) before accepting shares that introduce a new coinbase shape, and MAY cache results so repeated shares with the same coinbase key do not re-enter the node. Wire behavior remains a single `ShareResponse` per `shareId`.
5. **Pipelining and Shares in Flight:** Clients MAY pipeline share submissions asynchronously without waiting for sequential `ShareResponse` acknowledgments. Servers MUST support at least 16 concurrent unacknowledged shares in flight per session. Clients SHOULD limit unacknowledged shares to 16 to avoid client-side correlation overflow. Servers MUST emit exactly one `ShareResponse` per `SubmitShare` and MUST NOT send multiple acknowledgments for the same `shareId`. Aggregating proxies multiplexing multiple downstream workers over a single upstream connection MUST assign and correlate their own upstream `shareId` (`UInt8`) sequence numbers within this in-flight window rather than forwarding downstream `shareId` values verbatim.
6. **Unknown or Superseded Jobs:** If a client submits a share referencing an unknown `jobId`, the server MUST reject the share with `ShareStatus.staleShare` (alongside jobs superseded by a new chain tip `prevHash`, per [Section 2.2](#22-job-distribution)).

#### 2.4 Operational Modes: Autonomous vs. Delegated Payouts
Stratum Local accommodates both autonomous solo miners and centralized fleets within a single protocol definition:

| Operational Dimension | Autonomous Mode | Delegated Fleet Mode | Consensus Control Field |
| :--- | :--- | :--- | :--- |
| **Coinbase Payouts** | Miner defines custom `TxOut`s in `SubmitShare.minerVouts`. | Daemon supplies payout in `MiningJob.templateVouts`. Miner submits empty `minerVouts`. | `unallocatedSats` |
| **Coinbase Vanity Graffiti** | Miner appends custom text in `SubmitShare.graffiti`. | Prohibited or bounded by pool policy (`graffiti = []`). | `graffitiBudget` |
| **Search-Space Nonce** | Miner rolls `workerNonce` within `effectiveBudget` for the job. | Bounded by upstream LEB4 path (`jobPrefix` + session `workerPrefix`). | `workerPrefix` / `jobPrefix` (derived budget) |
| **Soft Fork Signaling** | Downstream miners roll permitted version bits in `SubmitShare.version`. | Server fixes base `version`; miners restricted to BIP 320 Overt AsicBoost. | `versionRollingMask` |

When a client operates in delegated mode (`unallocatedSats == 0`):
1. **Output Pass-Through:** The client treats `templateVouts` as an opaque byte slice, including them verbatim in the candidate legacy coinbase transaction ([Section 3.1](#31-candidate-legacy-coinbase-miner-hashing-merkle-root-derivation)) without deserializing individual `TxOut` records.
2. **Empty Submissions:** The client submits `SubmitShare` with empty `minerVouts` (`minerVoutCount = 0`), minimizing upstream wire overhead (typically under 40 bytes).
3. **Autonomous Guard Policy:** Clients configured for delegated operation SHOULD NOT hash jobs where `unallocatedSats > 0`, as they lack configured payout output scripts to claim the reward.
4. **Dynamic Firmware Adaptation:** Firmware implementations supporting user-configured payout addresses and graffiti SHOULD dynamically adapt to server telemetry without requiring manual profile switching:
   * When `unallocatedSats == 0`, clients MUST automatically suppress local `minerVouts` (`minerVoutCount = 0`).
   * When `unallocatedSats > 0`, clients with a configured local payout script MUST construct `minerVouts` to claim the unallocated reward. If no local payout script is configured, clients MUST pause hashing and alert the operator.
   * When `graffitiBudget == 0`, clients MUST automatically suppress local `graffiti` (`graffiti = []`).
   * When `graffitiBudget > 0`, clients with configured user graffiti attach their vanity text up to `graffitiBudget`.
   * Client telemetry and dashboard interfaces SHOULD visually indicate whether the active session is operating in Delegated or Autonomous mode.

#### 2.5 Version Rolling & Soft-Fork Policy
`versionRollingMask` defines the only bits the client MAY change in `SubmitShare.version`. The mask is server policy; pools and multi-tenant deployments SHOULD default the mask to BIP 320-only (`0x1fffe000`) unless miner signaling is intended. Centralized signaling policy for shared hashpower SHOULD be managed by setting those bits in the base `MiningJob.version` field, not by widening the mask. Solo and autonomous server operators MAY unmask additional bits to delegate soft-fork voting to local hardware.

Downstream clients MUST NOT alter any version bits where the corresponding bit in `versionRollingMask` is 0; servers MUST reject such shares with `ShareStatus.invalidVersion`.

#### 2.6 Composable Server Chaining & Multi-Tier Roles
Because every link uses the same `StratumMessage` schema and associative framing for `scriptSig` and coinbase outputs ([Section 3.1](#31-candidate-legacy-coinbase-miner-hashing-merkle-root-derivation)), multiple Stratum Local servers MAY be chained sequentially across specialized roles without separate sub-protocols:

```
Bitcoin Core ──(IPC)──> Template Provider ──(Stratum Local)──> Pool / Fee Server ──(Stratum Local)──> Farm Proxy ──(Stratum Local)──> ASIC Miner
```

An intermediary server connects upstream as a client (`nominalHashRate = 0`; [Section 5](#5-share-difficulty-management-vardiff)) and serves downstream clients:
* **Downstream Registration:** It assigns each downstream client a distinct LEB4 single-hop `workerPrefix` under its own upstream path and rewrites forwarded jobs with `out_job.jobPrefix = Combine(in_job.jobPrefix, prefix_assigned_to_this_proxy_by_upstream)` ([Section 4.2](#42-leb4-partitioning-jobprefix--multi-hop-composition)).
* **Downstream Jobs (`MiningJob`):** It MAY prepend fee or pool payout `TxOut`s $V_{\text{mid}}$ ahead of $V_{\text{up}}$ in `templateVouts` ($\text{templateVouts}_{\text{down}} = V_{\text{mid}} \,||\, V_{\text{up}}$, keeping the BIP 141 witness commitment last and reducing `unallocatedSats` and `coinbaseWeightBudget` accordingly; [Section 1.2](#12-wire-precision-and-field-invariants)). It MAY also prepend coordination tags $G_{\text{mid}}$ to `scriptSigTail` ($\text{scriptSigTail}_{\text{down}} = G_{\text{mid}} \,||\, \text{scriptSigTail}_{\text{up}}$), decrementing `graffitiBudget` and `coinbaseWeightBudget` to reserve room.
* **Upstream (`SubmitShare`):** When forwarding a share that meets the upstream target ([Section 2.3](#23-share-submission)), the 4-byte `workerNonce` is passed directly upstream without translation, while the intermediary folds its local additions into the upstream submission ($\text{graffiti}_{\text{up}} = \text{graffiti}_{\text{down}} \,||\, G_{\text{mid}}$ and $\text{minerVouts}_{\text{up}} = \text{minerVouts}_{\text{down}} \,||\, V_{\text{mid}}$), allowing the upstream node daemon to reconstruct the exact coinbase hashed by the leaf miner without awareness of the downstream topology.
* **Legacy Stratum V1 Bridging:** The four-part `scriptSig` split (`scriptSigHead || workerNonce || graffiti || scriptSigTail`) and explicit `coinbaseVersion` enable bidirectional SV1 translation.

  **Upstream SV1 Bridge (`Sv1UpstreamBridge`):** Extracts `coinbaseVersion`, `scriptSigHead` (including upstream `extranonce1`), `scriptSigTail`, `coinbaseSequence`, `templateVouts`, and `coinbaseLockTime` from `coinb1`/`coinb2`. Sets `jobPrefix = 0`. When upstream `extranonce2_size >= 4`, the first 4 bytes of upstream `extranonce2` map to the 32-bit `workerNonce` path and the remaining `extranonce2_size - 4` bytes set `graffitiBudget`. On `SubmitShare`, the bridge reconstructs upstream `extranonce2` as little-endian `workerNonce` concatenated with `graffiti`. For dual-SV1 industrial topologies (downstream ASICs requiring `extranonce2_size >= 4` and a non-empty path `extranonce1`), the upstream MUST provide `extranonce2_size >= 8` so `graffitiBudget >= 4`; pools that only offer size 4 remain usable for native Stratum Local clients.

  **Downstream SV1 Gateway (`Sv1DownstreamGateway`):** Allocates each SV1 miner a local LEB4 `workerPrefix` and computes per-job `effectivePrefix = Combine(job.jobPrefix, session.workerPrefix)`.
  * **Mode A (`graffitiBudget >= 4`, required for industrial ASICs):** `extranonce1` is the 4-octet **little-endian** encoding of `effectivePrefix` (matching `workerNonce` wire order). `extranonce2_size = min(graffitiBudget, 8)` (typically 4). The gateway MUST support `mining.extranonce.subscribe` and MUST emit `mining.set_extranonce` **before** the `mining.notify` that introduces a new `effectivePrefix` or size (failover, reconnect, splitter rotation). On downstream `mining.submit`, the gateway maps the share to upstream `SubmitShare` with `workerNonce = effectivePrefix` (held constant by the ASIC) and `graffiti = extranonce2` (the rolling slot searched by the ASIC).
  * **Mode B (`graffitiBudget == 0`):** Fallback only for flexible firmware: split the 4-byte `workerNonce` on whole-byte boundaries. Not suitable for industrial controllers that require `extranonce2_size >= 4` with a non-empty `extranonce1`.

Collocated intermediary components operating on the same physical host, container namespace, or pod MAY communicate over local Unix domain stream sockets (`stratum-local+unix://`; [Appendix A.3](#a3-optional-local-inter-process-communication-unix-domain-sockets-stratum-localunix)) to avoid loopback TCP overhead and port exposure.

For constrained hardware implementations (such as embedded microcontrollers and ASIC control boards), detailed buffer sizing, memory constraints, and zero-allocation parsing guidelines are provided in [Appendix B](#appendix-b-minimal-embedded-profile-buffer-sizing).

---

### 3. Coinbase Transaction & Block Assembly

#### 3.1 Candidate Legacy Coinbase (Miner Hashing & Merkle Root Derivation)
To compute the coinbase transaction ID ($\text{hash}_0 = \text{txid}$) committed to Leaf 0 of the block Merkle tree, the candidate legacy coinbase transaction is constructed as follows:

```
[4 bytes: nVersion = coinbaseVersion (LE)]
[1 byte:  vin count = 1]
  [32 bytes: prevout hash = 0x00...00]
  [4 bytes:  prevout index = 0xFFFFFFFF]
  [CompactSize: scriptSig length = len(scriptSigHead) + 4 + len(graffiti) + len(scriptSigTail)]
    [Data:   scriptSigHead (BIP 34 height + optional server graffiti)]
    [4 bytes: workerNonce (LE: (effectivePrefix & ~mask) | (local_counter & mask))]
    [Data:   graffiti (miner vanity text; empty if graffitiBudget == 0)]
    [Data:   scriptSigTail (optional trailing bytes, empty if omitted)]
  [4 bytes:  nSequence = coinbaseSequence (LE)]
[CompactSize: vout count = minerVoutCount + templateVoutCount]
  [TxOuts:   minerVouts (Miner's payout addresses; empty if unallocatedSats == 0)]
  [TxOuts:   templateVouts (SegWit commitment, pool fees, server payouts)]
[4 bytes: nLockTime = coinbaseLockTime (LE)]
```

Outputs MUST be concatenated in deterministic order:
$$\text{TxOut}_{\text{total}} = \text{minerVouts} \,||\, \text{templateVouts}$$

Placing `minerVouts` first is normative: it ensures that the server-provided witness commitment in `templateVouts` retains the highest output index in the coinbase transaction per BIP 141, and allows delegated miners (`minerVoutCount = 0`) to stream `templateVouts` directly without index reassignment.

All transaction length demarcations (`vin count`, `scriptSig length`, `vout count`, and individual `TxOut.scriptPubKey length`) MUST be serialized using standard Bitcoin **CompactSize** encoding (1 byte for values $< 253$; 3 bytes LE for values up to $65,535$).

* **Version, Sequence, and Locktime Semantics:** Clients MUST set coinbase transaction `nVersion` to `MiningJob.coinbaseVersion`, input `nSequence` to `MiningJob.coinbaseSequence`, and transaction `nLockTime` to `MiningJob.coinbaseLockTime` when assembling the candidate legacy coinbase used for Merkle root derivation. Servers MUST populate these fields such that candidate blocks satisfy active consensus rules on the target network (e.g., setting `coinbaseVersion = 2`, `coinbaseSequence = 0xFFFFFFFE`, and `coinbaseLockTime = height - 1` when BIP 54 consensus cleanup rules are enforced, or `coinbaseVersion = 2`, `coinbaseSequence = 0xFFFFFFFF`, and `coinbaseLockTime = 0` for standard blocks; legacy SV1 bridges copy `nVersion` from `coinb1`). Miners copy these values directly without requiring local knowledge or heuristics of active soft-fork activations.

#### 3.2 Extended Witness Coinbase Assembly (Server Solution Relay)
When a winning share meeting the network target is submitted via `SubmitShare`, the server reconstructs the full BIP 141 extended witness transaction for submission to Bitcoin Core (`submitSolution`):

```
[4 bytes: nVersion = coinbaseVersion (LE)]
[1 byte:  marker = 0x00]
[1 byte:  flag = 0x01]
[1 byte:  vin count = 1]
  [32 bytes: prevout hash = 0x00...00]
  [4 bytes:  prevout index = 0xFFFFFFFF]
  [CompactSize: scriptSig length]
    [scriptSigHead || encode_le32(workerNonce) || graffiti || scriptSigTail]
  [4 bytes:  nSequence = coinbaseSequence (LE)]
[CompactSize: vout count = minerVoutCount + templateVoutCount]
  [TxOuts:   minerVouts || templateVouts]
[1 byte:  witness count = 1]
  [VarInt:   witness stack items = 1]
    [32 bytes: witness reserved value (BIP 141)]
[4 bytes: nLockTime = coinbaseLockTime (LE)]
```

The server populates the BIP 141 witness reserved value directly from the node's block template (retained in its local template cache). Downstream miners only transmit `workerNonce`, `graffiti`, `minerVoutCount`, and `minerVouts`, leaving witness assembly entirely to the server.

* **Consensus Invariant Preservation:** Because `nVersion`, `nSequence`, and `nLockTime` are hashed into the legacy transaction serialization that determines the Leaf 0 $\text{txid}$ and block header $\text{hashMerkleRoot}$, the server MUST construct the final block coinbase using the exact `coinbaseVersion`, `coinbaseSequence`, and `coinbaseLockTime` values provided in the corresponding `MiningJob`. The server MUST NOT alter version, sequence, or locktime values post-solve, as any discrepancy mutates $\text{txid}$ and causes the node to reject the block with `bad-txnmrklroot`. Similarly, server-side pre-validation (`checkBlock(checkPow=false)`) MUST evaluate the exact coinbase shape defined by the job so that the template cache remains valid.

#### 3.3 SegWit Witness Commitment Verification
Under BIP 141, the coinbase transaction MUST commit to the witness root:
$$\text{witnessCommitment} = \text{SHA256d}(\text{witnessRoot} \,||\, \text{witnessReservedValue})$$

The server computes this commitment from candidate mempool transactions and the node's 32-byte witness reserved value, placing the fully serialized `TxOut` into `templateVouts`:
```
scriptPubKey: OP_RETURN 0xaa21a9ed <32-byte witnessCommitment>
```
The miner includes `templateVouts` verbatim without parsing transaction witness trees.

#### 3.4 Merkle Root Derivation
The miner derives the block header Merkle root across $N = \text{len}(\text{merklePath}) / 32$ branch steps by hashing the candidate legacy coinbase transaction and folding it with `merklePath` ([Section 1.1](#11-normative-byte-order-and-cryptographic-encodings)):
$$\text{hash}_0 = \text{SHA256d}(\text{legacyCoinbaseTx})$$
$$\text{hash}_{i+1} = \text{SHA256d}(\text{hash}_i \,||\, \text{merklePath}[i])$$
$$\text{merkleRoot} = \text{hash}_N$$

The pairwise folding operation concatenates intermediate 32-byte hashes in internal SHA256d byte order without byte-swapping. The resulting `merkleRoot` is placed directly into bytes 36..67 of the 80-byte candidate block header in internal byte order.

#### 3.5 Candidate 80-Byte Block Header Assembly
The candidate 80-byte Bitcoin block header is assembled by direct copy of fields from `MiningJob` and the derived Merkle root:

```
[4 bytes:  version (LE)]           <- MiningJob.version (rolled via versionRollingMask)
[32 bytes: prevHash (LE)]          <- MiningJob.prevHash
[32 bytes: merkleRoot (LE)]        <- Computed Leaf 0 folded with MiningJob.merklePath
[4 bytes:  ntime (LE)]             <- MiningJob.ntime (copied directly or rolled per Section 2.2)
[4 bytes:  nbits (LE)]             <- MiningJob.nbits
[4 bytes:  nonce (LE)]             <- Rolled by ASIC hashing loop
```

---

### 4. ScriptSig Framing & Search-Space Partitioning

#### 4.1 Wire Invariants
1. The client constructs the candidate coinbase `scriptSig` by deterministic byte concatenation:
   $$\text{scriptSig} = \text{scriptSigHead} \,||\, \text{encode\_le32}(\text{workerNonce}) \,||\, \text{graffiti} \,||\, \text{scriptSigTail}$$
2. `scriptSigHead` MUST begin with a complete, self-contained BIP 34 height push. The remaining elements (`workerNonce`, `graffiti`, and `scriptSigTail`) are concatenated as raw byte slices without requiring script push opcodes.
3. Total `scriptSig` length MUST NOT exceed 100 bytes (BIP 34 consensus standardness limit):
   $$\text{len}(\text{scriptSigHead}) + 4 + \text{len}(\text{graffiti}) + \text{len}(\text{scriptSigTail}) \le 100$$
   Servers enforce this ceiling when emitting `MiningJob` by bounding `graffitiBudget`:
   $$\text{graffitiBudget} \le \max(0, 100 - \text{len}(\text{scriptSigHead}) - 4 - \text{len}(\text{scriptSigTail}))$$

#### 4.2 LEB4 Partitioning, `jobPrefix` & Multi-Hop Composition

The fixed 4-byte `workerNonce` slot is partitioned with **Self-Describing 1-Based Nibble-LEB4 (`LEB4`)**. Prefixes are subdivided from the most-significant nibble (bits $[31{:}28]$) toward the least-significant nibble (bits $[3{:}0]$) in 4-bit steps:

* **Continuation nibble (`MSB = 1`):** $0x8..0xF$ (8 values). More nibbles follow for this hop's slot ID.
* **Terminating nibble (`MSB = 0`, non-zero):** $0x1..0x7$ (7 values). Final nibble of this hop's slot ID.
* **Unallocated rolling nibble (`0x0`):** Strictly reserved for unallocated trailing nonce space. No allocated prefix nibble is ever $0x0$.

**Tier capacities** (`leb4_encode_slot(slot_id)`, 0-based):

| Tier | Nibbles ($k$) | Slots | Example range | Rollable bits |
| :--- | :--- | :--- | :--- | :--- |
| 0 | 1 (4 bits) | $0..6$ (7) | $0x10000000..0x70000000$ | 28 |
| 1 | 2 (8 bits) | $7..62$ (56) | $[0x8..0xF][0x1..0x7]000000$ | 24 |
| 2 | 3 (12 bits) | $63..510$ (448) | … | 20 |
| $t$ | $k = t + 1$ | $8^t \times 7$ | up to 8 nibbles / 32 bits | $32-4k$ |

**Slot Encoding Formulation:**
To encode a 0-based index `slot_id` into a single-hop prefix $P = \text{leb4\_encode\_slot}(\text{slot\_id})$:
1. Identify tier $t \ge 0$ where cumulative capacity before tier $t$ satisfies $S_t = 8^t - 1 \le \text{slot\_id} < 8^{t+1} - 1$.
2. With tier offset $r = \text{slot\_id} - S_t$, the prefix comprises $k = t + 1$ nibbles left-aligned in the 32-bit word:
   * The terminating nibble at position $k$ is $(r \bmod 7) + 1 \in [0x1..0x7]$.
   * The preceding $t$ continuation nibbles encode $\lfloor r / 7 \rfloor$ in base 8 ($0x8 + d$ for each octal digit $d \in [0..7]$ from least-significant to most-significant continuation nibble).
   * All remaining $8 - k$ trailing nibbles are $0x0$.

Because allocated nibbles are non-zero and trailing unallocated nibbles are $0x0$, any prefix $P$ is self-describing:
$$\text{bits}(P) = (P = 0)\ ?\ 0 : (32 - \lfloor \text{ctz}(P)/4 \rfloor \times 4),\quad \text{effectiveBudget}(P) = 32 - \text{bits}(P).$$

##### Validity Predicates

1. **`leb4_is_valid_path(P)`** (applies to `MiningJob.jobPrefix` and `effectivePrefix`):
   * $P = 0$ is valid ($\text{bits}=0$).
   * Scanning nibbles from MSB to LSB: once a $0x0$ nibble appears, all lower nibbles MUST be $0x0$ (no zero gaps).
   * The lowest-significance non-zero nibble MUST be a terminator in $0x1..0x7$.
   * In a multi-hop path, a terminator from hop $k$ MAY be followed by a continuation from hop $k+1$ (e.g. $0x38100000$).

2. **`leb4_is_valid_hop(P)`** (applies to `RegisterResponse.workerPrefix`):
   * MUST be non-zero ($P \ne 0$), satisfy `leb4_is_valid_path(P)`, and every non-zero nibble *above* the final terminator MUST be a continuation ($0x8..0xF$).

##### Associative Composition

$$\text{Combine}(A,B) = A \mathbin{|} (B \gg \text{bits}(A))$$

`Combine` is associative when $\sum \text{bits}(P_i) \le 32$. Worked example:

* $P_1=\text{leb4\_encode\_slot}(2)=0x30000000$ (4 bits)
* $P_2=\text{leb4\_encode\_slot}(7)=0x81000000$ (8 bits)
* $P_3=\text{leb4\_encode\_slot}(4)=0x50000000$ (4 bits)
* $P_4=\text{leb4\_encode\_slot}(1)=0x20000000$ (4 bits)
* $\text{Combine}(P_1,P_2)=0x38100000$; then $0x38150000$; then **$0x38152000$** (20 bits, budget 12)

##### Effective Prefix on Each Job

At registration the server assigns session-local `workerPrefix` (constant for the connection). On each `MiningJob`:

$$
\begin{align*}
\text{effectivePrefix} &= \text{Combine}(\text{job.jobPrefix},\, \text{session.workerPrefix}) \\
\text{effectiveBudget} &= 32 - \text{bits}(\text{effectivePrefix}) \\
\text{mask} &= (\text{effectiveBudget} \ge 32)\ ?\ 0xFFFFFFFF : ((1 \ll \text{effectiveBudget}) - 1) \\
\text{workerNonce} &= (\text{effectivePrefix} \mathbin{\&} \sim\text{mask}) \mathbin{|} (\text{localCounter} \mathbin{\&} \text{mask})
\end{align*}
$$

**Overflow and rejection:**

* Invalid `workerPrefix` on `RegisterResponse` → client MUST abort the session.
* `MiningJob` with $!\text{leb4\_is\_valid\_path}(\text{jobPrefix})$ or $\text{bits}(\text{jobPrefix})+\text{bits}(\text{session.workerPrefix}) > 32$ → client/proxy MUST drop the job.
* On `SubmitShare`, if $(\text{workerNonce} \mathbin{\&} \sim\text{mask}) \ne \text{effectivePrefix}$, server MUST reject with `ShareStatus.invalidCoinbase` (`reason = "invalid-worker-prefix"`).

Comprehensive test vectors for single-hop slot encoding across tiers, multi-hop composition chains, and path validation predicates are provided in [`bip-stratum-local/test-vectors.md`](bip-stratum-local/test-vectors.md#9-leb4-search-space-partitioning-vectors).

#### 4.3 The Resource Budget Quartet
Every worker session and candidate block template is governed by four independent resource allowances (three per-job template budgets in `MiningJob` and one derived partition budget):
1. **`unallocatedSats` (`UInt64`, `MiningJob`):** Satoshis available for `SubmitShare.minerVouts`. If 0 (delegated pool mode), `minerVouts` MUST be empty (`minerVoutCount = 0`). If $> 0$, the miner claims block subsidy and fees up to this budget.
2. **`coinbaseWeightBudget` (`UInt32`, `MiningJob`):** BIP 141 Weight Units (WU) available for miner additions ($(4 + \text{len}(\text{graffiti}) + \text{len}(\text{minerVouts})) \times 4 \le \text{coinbaseWeightBudget}$).
3. **`graffitiBudget` (`UInt8`, `MiningJob`):** Byte headroom available for `SubmitShare.graffiti`. If 0 (legacy bridges or strict pools), `graffiti` MUST be empty (`[]`). If $> 0$, miners MAY append custom vanity text up to `graffitiBudget`.
4. **`effectiveBudget` (derived):** Rollable bits in `SubmitShare.workerNonce` for the current job: $32 - \text{bits}(\text{Combine}(\text{job.jobPrefix},\, \text{session.workerPrefix}))$. Recomputed on every `MiningJob` ([Section 4.2](#42-leb4-partitioning-jobprefix--multi-hop-composition)).

---

### 5. Share Difficulty Management (Vardiff)

Share difficulty is governed by the 32-byte little-endian `target` boundary defined in [Section 1.1](#11-normative-byte-order-and-cryptographic-encodings) ($\text{SHA256d}(\text{header}) \le \text{target}$):

1. **Multi-Tier Vardiff & Share Concentration:** Every server tier (root node daemon, pool server, or intermediary proxy) MAY independently manage variable difficulty (`SetTarget`) for each of its downstream sessions to regulate incoming share cadence (typically 10–20 seconds per session) and protect links against share flooding. An intermediary validates downstream shares locally against the downstream session's `SetTarget` ($T_{\text{down}}$) and only forwards a share upstream when it also satisfies the active `SetTarget` ($T_{\text{up}}$) received from the upstream server ([Section 2.6](#26-composable-server-chaining--multi-tier-roles)). Because every server clamps its `SetTarget` ceiling to the candidate block's network target (`nbits`, so $T_{\text{block}} \le T_{\text{up}} \le T_{\text{down}}$), any block-solving share ($\text{SHA256d}(\text{header}) \le T_{\text{block}}$) satisfies every tier's target and propagates to the root node.
2. **Initial Target at Registration:** Immediately following an `accepted` `RegisterResponse`, the server MUST emit an initial `SetTarget` message establishing the session's starting target - derived from `nominalHashRate` to target standard 10–20 second share intervals when `nominalHashRate > 0`, or set to the server's default starting target when `nominalHashRate == 0`.
3. **Dynamic Retargeting:** Regardless of whether a session registered with `nominalHashRate > 0` or `nominalHashRate == 0`, the server MAY dynamically adjust the session's target via `SetTarget` based on observed share arrival rates (e.g., emitting `SetTarget` immediately preceding `ShareResponse` when a retarget triggers).
4. **Grace Window:** The client MUST update its comparison target upon receipt of `SetTarget`. Shares generated under a previous target during propagation SHOULD be evaluated gracefully for up to 30 seconds.
5. **Session Scope:** `SetTarget` operates on a **per-connection / per-session** basis. Once received, the target applies immediately to all subsequent shares evaluated across that transport connection until another `SetTarget` is received. It is completely decoupled from individual `MiningJob` template updates.

---

### 6. Transport Layer

Direct Framed TCP (`stratum-local://` on port `3332`) is the normative default transport for mining hardware and core daemons. Implementations MAY specialize in alternative transport bindings defined in [Appendix A](#appendix-a-transport-bindings-network-framing) - such as binary WebSockets (`stratum-local+ws://`, `stratum-local+wss://`) for web observers and browser interfaces, local IPC (`stratum-local+unix://`), or UDP multicast (`stratum-local+mcast://`) - without implementing Direct Framed TCP.

---

## Protocol Comparison

| Metric / Feature | Stratum V1 | Stratum V2 (SV2) | Stratum Local |
| :--- | :--- | :--- | :--- |
| **Transport Protocol** | Raw TCP Stream | TCP with Noise encryption | Framed TCP (Default), UDP Multicast, Local IPC, or WebSocket ([Appendix A](#appendix-a-transport-bindings-network-framing)) |
| **Ports for Open Templates** | N/A (Closed) | 3 ports (Mining, JDP, TDP) | 1 single port (TCP default; optional multicast on LAN) |
| **Serialization** | ASCII JSON-RPC | Binary frames | Cap'n Proto (Unpacked) |
| **Transaction List Overhead** | None (Closed) | Full `wtxid` list (~96 KB) | Merkle Path only (~384 bytes) |
| **Coinbase Output Autonomy** | Closed | Closed (Standard/Extended); Open (JDP) | Configurable via `unallocatedSats` |
| **Consensus Pre-Validation** | No | No | Yes (`Mining.checkBlock`) |
| **Non-Custodial Fee Injection** | No | Custom proxy logic | Native via `templateVouts` |
| **Embedded Client Footprint** | Dynamic JSON parsing | Complex multi-role state machine | Zero-allocation pointer offsets |

---

## Rationale

### 1. Direct Framed TCP with Unpacked Serialization
Direct Framed TCP (`stratum-local://`) avoids the framing overhead of HTTP handshakes and WebSocket masks. Unpacked Cap'n Proto serialization provides fixed 64-bit word alignments, enabling static buffer reads on local networks.

### 2. Cap'n Proto Encoding and Node Decoupling
Stratum Local defines its own schema (`stratum.capnp`) rather than exposing Bitcoin Core's internal `mining.capnp` directly. This decouples hardware firmware from internal node IPC revisions across Bitcoin Core releases, while avoiding the transfer of full mempool transaction vectors over mining links.

### 3. Client-Independent Jobs and UDP Multicast for Local Farms
Partitioning worker search spaces at registration via `RegisterResponse.workerPrefix` keeps `MiningJob` messages free of per-worker state. Transmitting template updates sequentially over large numbers of unicast TCP connections introduces propagation delay during chain tip updates; multicasting the shared `MiningJob` datagram delivers templates to farm subnets simultaneously, minimizing stale work.

### 4. Public Network Operation
While optimized for local networks and mining daemons, Stratum Local MAY be used across public networks by encapsulating connections in TLS (`stratum-local+tls://`) on port `4332`, providing confidentiality and authentication without protocol-level changes. Because Stratum Local cleanly decouples message framing from transport encryption, implementations do not need to embed TLS libraries (such as OpenSSL or mbedTLS) directly; WAN deployments can terminate TLS via standard external reverse proxies (e.g., HAProxy, stunnel, Caddy, or VPN tunnels) forwarding to the plaintext daemon.

### 5. Consensus Pre-Validation and Caching
In open template modes, a misconfigured client could construct malformed `minerVouts` or violate coinbase weight or scriptSig rules. By invoking Bitcoin Core's non-PoW validation interface (`checkBlock(checkPow = false)`) on the first share introducing a new coinbase shape and caching the result (e.g., keyed by `(jobId, workerNonce, minerVouts)` or simply `jobId` in delegated mode), a mining daemon can reject consensus-invalid coinbases immediately while avoiding repeated node IPC calls on subsequent shares. Detailed server pipeline, caching, and IPC resilience patterns are documented in the reference implementation (`server-implementation.md`).

### 6. Composable Server Chaining and Non-Custodial Fee Injection
Under BIP 141, the coinbase transaction `wtxid` is defined as 32 zero bytes, so modifying coinbase outputs does not alter the witness root (`witnessRoot`). Furthermore, because the coinbase transaction sits at Leaf 0 of the block Merkle tree, modifying coinbase outputs changes $\text{hash}_0$ while leaving all sibling branch hashes in `merklePath` invariant. Combined with associative framing of `scriptSig` and `TxOut` buffers ([Section 2.6](#26-composable-server-chaining--multi-tier-roles)), intermediary servers, pools, and farm proxies can be chained over the same protocol to subdivide `workerPrefix` partitions or inject coordination fee outputs by prepending serialized `TxOut`s to `templateVouts` (incrementing `templateVoutCount` and subtracting the fee value from `unallocatedSats`) with zero SHA-256 or Merkle tree recomputations.

---

## Backward Compatibility

Stratum Local is an application-layer mining protocol and introduces no consensus changes. It operates independently of existing Stratum V1 and Stratum V2 deployments. For a conceptual comparison and field mapping glossary between Stratum V1, Stratum V2, and Stratum Local, see the reference documentation (<https://git.mutatrum.com/mutatrum/stratum-local/src/branch/master/docs/translation-reference.md>).

---

## Reference Implementation

Reference mining daemon (`stratum-locald`) interfacing Bitcoin Core with local mining hardware, including daemon architecture and pre-validation pipeline documentation (`server-implementation.md`): <https://git.mutatrum.com/mutatrum/stratum-local>.

### Auxiliary Files

The following auxiliary files accompany this specification:
* **Canonical Wire Schema:** [`proto/stratum.capnp`](../proto/stratum.capnp).
* **Protocol Test Vectors:** [`bip-stratum-local/test-vectors.md`](bip-stratum-local/test-vectors.md).

---

## Test Vectors

Normative wire test vectors for all protocol messages (including 4-byte big-endian length prefix transport framing, Cap'n Proto single-segment stream headers, root pointers, struct data words, and annotated deconstructed byte arrays), together with end-to-end coinbase assembly, Merkle root folding, 80-byte block header hashing, and LEB4 search-space partitioning vectors, are provided in [`bip-stratum-local/test-vectors.md`](bip-stratum-local/test-vectors.md).

---

## Security Considerations

1. **Local Network Scope & WAN Security:** Cleartext framed TCP (`stratum-local://`) and UDP Multicast (`stratum-local+mcast://`) are intended strictly for trusted local area networks. For wide-area or internet routing, TLS encryption (TLS-encapsulated TCP `stratum-local+tls://` on port `4332`) MUST be enforced.
2. **Denial-of-Service Limits:** Servers SHOULD enforce a maximum frame size of 64 KiB to prevent malicious clients from exhausting server memory.
3. **Reward Bounds:** Servers MUST verify that $\sum \text{minerVouts} \le \text{unallocatedSats}$. Submissions exceeding available reward satoshis MUST be rejected with `ShareStatus.invalidCoinbase`.
4. **Coinbase Weight Ceiling & Budgeting:** Servers MUST enforce that candidate coinbases do not exceed the template weight reservation (`MiningJob.coinbaseWeightBudget`). Submissions that violate the weight ceiling MUST be rejected locally with `ShareStatus.invalidCoinbase` (`reason = "coinbase-weight-exceeded"`) to prevent submitting oversized blocks that violate consensus weight limits (`bad-blk-weight`).
5. **Version Rolling:** Servers MUST verify that rolled version bits conform to `MiningJob.versionRollingMask`. Submissions altering disallowed consensus version bits MUST be rejected with `ShareStatus.invalidVersion`.
6. **Partition Uniqueness:** Servers MUST ensure that session `workerPrefix` values are unique among all active connected workers and are valid single-hop LEB4 codes (`leb4_is_valid_hop`). If a server restarts, it MUST regenerate partitions to prevent duplicate share collisions. Proxies MUST apply `Combine` correctly when rewriting `jobPrefix` so effective prefixes remain disjoint across the fan-out.

---

<a id="appendix-a"></a>
## Appendix A: Transport Bindings & Network Framing

Stratum Local supports Direct Framed TCP, UDP Multicast, local Inter-Process Communication (IPC), and binary WebSocket transport bindings. All bindings encapsulate identical unpacked Cap'n Proto `StratumMessage` payloads.

### A.0 URI Schemes & Transport Identification

Mining endpoints and hardware configurations MUST use the following canonical URI schemes to identify transport bindings:

| URI Scheme | Transport Protocol | Default Port / Target | Description |
| :--- | :--- | :--- | :--- |
| `stratum-local://[user@]host[:port]` | Direct Framed TCP (Default) | `3332` | Cleartext framed TCP for trusted local area networks. |
| `stratum-local+tls://[user@]host[:port]` | Direct Framed TCP (TLS) | `4332` | TLS-encapsulated framed TCP for wide-area routing (`stratum-local+tcps://` accepted as alias). |
| `stratum-local+mcast://group_ip[:port]` | UDP Multicast | `3332` | One-way candidate job distribution across local farm subnets. |
| `stratum-local+unix:///path/to/socket` | Unix Domain Socket (IPC) | N/A | Stream-oriented local IPC (`SOCK_STREAM`) for collocated proxies, daemons, and test harnesses. |
| `stratum-local+ws://[user@]host[:port][/path]` | Binary WebSocket | `80` | Cleartext binary WebSocket for web gateways, browser frontends, and HTTP reverse proxies. |
| `stratum-local+wss://[user@]host[:port][/path]` | Binary WebSocket (TLS) | `443` | TLS-encrypted binary WebSocket (`wss://`) with DNS host and path multiplexing. |

If the port is omitted from a network URI, the client MUST assume the default port specified in the table above. For `stratum-local+unix://`, the path specifies a filesystem socket path or Linux abstract namespace socket (e.g., `stratum-local+unix://@stratum-locald`).

<a id="a1-direct-framed-tcp"></a>
### A.1 Direct Framed TCP (`stratum-local://`) (Normative Baseline)

Direct Framed TCP is the primary transport for Stratum Local, optimized for resource-constrained microcontrollers, ASIC control boards, and local mining daemons:

* **Default Ports:** `3332` (cleartext on local area networks, normative baseline); `4332` (TLS-encapsulated TCP for public networks, typically terminated via an external reverse proxy).
* **Framing:** Every message is framed with a **4-byte big-endian length prefix** (standard network byte order) denoting the byte length $L$ of the payload:
  ```
  [4 bytes: Message Length L (Big-Endian UInt32)] [L bytes: Unpacked Cap'n Proto StratumMessage]
  ```
* **Serialization:** The payload MUST be serialized as an **unpacked** Cap'n Proto message stream (segment table followed by 64-bit aligned segment words). Unpacked serialization allows microcontrollers to parse fields directly from the receive buffer without decompression or dynamic heap allocations.
* **Keepalives:** Implementations SHOULD enable TCP keepalives (`SO_KEEPALIVE`). On embedded platforms using lwIP (e.g., ESP32), socket options for idle intervals (`TCP_KEEPIDLE = 60`, `TCP_KEEPINTVL = 10`, `TCP_KEEPCNT = 3`) SHOULD be configured to maintain connections through NAT gateways.
* **Connection Lifecycle:** 
  1. The client establishes a TCP socket connection to the server on port `3332` (or `4332` with TLS).
  2. The client transmits a framed `RegisterRequest`.
  3. The server responds with a framed `RegisterResponse`; if `status == accepted`, it is immediately followed by an initial framed `SetTarget` and the active cached `MiningJob` (if available), which MAY be coalesced into a single TCP write.
  4. Subsequent template updates (`MiningJob`), share submissions (`SubmitShare`), difficulty adjustments (`SetTarget`), and share feedback (`ShareResponse`) are multiplexed over the established bidirectional TCP connection using length-prefixed frames.

### A.2 Optional Farm Distribution: UDP Multicast (`stratum-local+mcast://`)

Because every worker on a template stream receives an identical `MiningJob` ([Section 2.2](#22-job-distribution)), servers on local networks MAY broadcast `MiningJob` messages over UDP multicast as a single transmission to all receivers on the subnet:

* **Multicast Group:** Administratively scoped IPv4 multicast (RFC 2365, e.g., `239.255.33.32:3332`) or IPv6 site-local multicast (e.g., `ff05::3332`).
* **Datagram Framing:** Each UDP datagram encapsulates exactly one **unpacked** Cap'n Proto `StratumMessage` envelope containing a `MiningJob`. No length prefix is required as UDP preserves datagram boundaries natively. The message MUST fit within a single unfragmented datagram payload - up to 1,472 bytes on standard Ethernet (1,500-byte MTU minus 20-byte IPv4 and 8-byte UDP headers; 1,452 bytes for IPv6) or up to 8,972 bytes on 9,000-byte jumbo frame networks where pool templates include large `templateVouts` sets. If a serialized `MiningJob` exceeds the configured single-datagram MTU ceiling, the server MUST skip UDP multicast for that job and rely on the concurrent unicast TCP streams.
* **Unicast Operations:** Handshake registration (`RegisterRequest` / `RegisterResponse`), share submissions (`SubmitShare`), feedback (`ShareResponse`), and difficulty adjustments (`SetTarget`) remain on the bidirectional unicast TCP connection (`stratum-local://`).
* **Dual Unicast Stream & Loss Resilience:** Because UDP multicast is unacknowledged and subject to packet loss, servers broadcasting jobs over UDP multicast MUST concurrently transmit candidate `MiningJob` messages over each connected worker's unicast TCP stream. The unicast TCP stream serves as an authoritative, reliable fallback.
* **Normative Deduplication:** Workers listening on both the multicast group and unicast TCP stream MUST deduplicate incoming jobs by `jobId`. If a worker receives a `MiningJob` whose `jobId` is less than or equal to its currently active `jobId`, it MUST discard the message immediately without resetting or disrupting hardware hashing state.
* **Multicast Trust Model & Security:** UDP multicast distribution operates without transport-level authentication or encryption. Any host attached to the local broadcast domain or VLAN can inject forged `MiningJob` datagrams. Multicast distribution MUST be restricted to physically isolated or VLAN-segmented mining networks, and clients SHOULD verify that incoming multicast datagrams originate from the IP address of their active unicast TCP server (or use IGMPv3 Source-Specific Multicast) to prevent cross-talk when multiple daemons operate on the same LAN.

### A.3 Optional Local Inter-Process Communication: Unix Domain Sockets (`stratum-local+unix://`)

Where intermediate proxies, concentrators, or test runners execute on the same physical host, container namespace, or tightly coupled cluster as the mining daemon ([Section 2.6](#26-composable-server-chaining--multi-tier-roles)), implementations MAY support local inter-process communication (IPC) via Unix domain stream sockets (`AF_UNIX`, `SOCK_STREAM`) or platform equivalents (such as Windows named pipes):

* **Framing & Serialization:** Byte-stream IPC connections use the exact same 4-byte big-endian length prefix and unpacked Cap'n Proto `StratumMessage` serialization specified for Direct Framed TCP ([Section A.1](#a1-direct-framed-tcp)). Senders and receivers require no translation logic or dual parsers between TCP and IPC streams.
* **Connection Lifecycle & Multiplexing:** Handshake registration (`RegisterRequest` / `RegisterResponse`), template dispatch (`MiningJob`), share submission (`SubmitShare`), feedback (`ShareResponse`), and difficulty updates (`SetTarget`) are multiplexed bidirectionally over the socket identically to a framed TCP session.
* **Access Control & Resource Efficiency:** IPC endpoints avoid loopback TCP stack overhead (checksums, window management, ephemeral port exhaustion) and SHOULD utilize standard POSIX filesystem permissions (e.g., `chmod 0660` restricted to a dedicated mining service group) or container volume boundaries to restrict socket access without requiring TLS.
* **Architectural Boundary:** Local IPC transports Stratum Local messages between mining nodes (e.g., edge proxy to `stratum-locald`). It is strictly distinct from, and does not replace, Bitcoin Core's internal multiprocess Mining IPC (`interfaces::Mining`).

### A.4 Optional Web & Gateway Distribution: WebSocket Transport (`stratum-local+ws://`, `stratum-local+wss://`)

To enable native connectivity from browser applications (such as WebAssembly / WebGPU hashing engines, embedded device dashboards, and web-based telemetry monitors) and reverse proxies multiplexing endpoints via DNS and URL paths, implementations MAY support a binary WebSocket transport (RFC 6455):

* **URI Schemes & Default Ports:** `stratum-local+ws://[user@]host[:port][/path]` (cleartext, default port `80`); `stratum-local+wss://[user@]host[:port][/path]` (TLS-encrypted, default port `443`, typically terminated via reverse proxy). Custom ports (e.g., `:3332` or `:8443`) MAY be specified explicitly in the URI.
* **Subprotocol Negotiation:** Implementations SHOULD advertise and negotiate the WebSocket subprotocol `"stratum-local"` using the `Sec-WebSocket-Protocol` header during the HTTP upgrade handshake.
* **Framing & Serialization:** Every message MUST be transmitted as a binary WebSocket message (opcode `0x02`). Because WebSocket frames natively delimit message boundaries, the 4-byte length prefix used in stream TCP is omitted; each binary frame encapsulates exactly one unpacked Cap'n Proto `StratumMessage` stream starting directly with Word 0 (the Cap'n Proto segment table header).
* **Connection Lifecycle:** Handshake registration (`RegisterRequest` / `RegisterResponse`), template dispatch (`MiningJob`), difficulty adjustments (`SetTarget`), and share submissions (`SubmitShare` / `ShareResponse`) are multiplexed bidirectionally over the WebSocket connection identically to a Direct Framed TCP session.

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
A canonical `MiningJob` with 12 to 14 Merkle branches and 1 to 3 required outputs serializes to approximately 790 to 850 bytes:
* **Cap'n Proto Framing & Envelope:** ~88 bytes
* **Scalar Header Fields & Job Metadata:** 64 bytes (8 words, including `coinbaseVersion`, `totalSats`, `unallocatedSats`, `coinbaseWeightBudget`, `txCount`, `templateVoutCount`, and `graffitiBudget`)
* **PrevHash:** 32 bytes
* **ScriptSigHead:** ~8 to 40 bytes (BIP 34 height push + optional banner)
* **ScriptSigTail:** 0 to ~12 bytes (optional trailing bytes, empty for typical deployments)
* **MerklePath (12–14 branches $\times$ 32 bytes + list pointers):** ~450 to 560 bytes
* **TemplateVouts (SegWit commitment + fee outputs):** ~50 to 150 bytes

A 2,048-byte receive buffer provides over 1.5$\times$ headroom above typical production block templates. A 4,096-byte buffer provides a conservative ceiling for templates with dozens of auxiliary outputs.

### B.2 Minimal Field Set for Delegated Operation

When operating in delegated fleet mode (`unallocatedSats == 0`; [Section 2.4](#24-operational-modes-autonomous-vs-delegated-payouts)), an embedded microcontroller only needs the consensus and coinbase assembly fields defined in [Section 3.1](#31-candidate-legacy-coinbase-miner-hashing-merkle-root-derivation) and [Section 3.5](#35-candidate-80-byte-block-header-assembly) (`jobId`, `versionRollingMask`, `jobPrefix`, `coinbaseVersion`, `scriptSigHead`, `coinbaseSequence`, `templateVouts`, `templateVoutCount`, `coinbaseLockTime`, `scriptSigTail`, `merklePath`, `version`, `prevHash`, `ntime`, `nbits`, `unallocatedSats`, `coinbaseWeightBudget`, and `graffitiBudget`):
* **Opaque Output Pass-Through:** `templateVouts` is concatenated directly into the legacy coinbase `vout` section (`voutCount = templateVoutCount`, `minerVoutCount = 0`; [Section 3.1](#31-candidate-legacy-coinbase-miner-hashing-merkle-root-derivation)) without parsing individual `TxOut` records or witness stacks.
* **Ignorable Telemetry Fields:** Constrained headless clients without local displays or reward-splitting logic MAY skip `height` (already committed inside `scriptSigHead`), `totalSats`, and `txCount` without parsing.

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

#### 4. Field Access and Struct Traversal (Informative)

Implementers MUST consult the canonical schema and the normative test vectors ([Test Vectors](#test-vectors)) as the authoritative reference for wire packing - specifically [Test Vector 2](bip-stratum-local/test-vectors.md#2-registerresponse) for `RegisterResponse` scalar packing (`status`, `workerPrefix`, and `networkMagic`) and [Test Vector 3](bip-stratum-local/test-vectors.md#3-miningjob) for `MiningJob` (`dataWordCount = 9`).

An embedded decoder traverses unpacked structs using standard Cap'n Proto pointer arithmetic:
* **Scalar Fields:** Scalar fields reside in the struct's data section (e.g., $D = 9$ data words / 72 bytes for `MiningJob`). Because `stratum.capnp` defines only zero defaults ([Section 1](#1-message-encoding-wire-schema)), constrained C firmware can read little-endian integers directly from fixed byte offsets (e.g., `*(const uint32_t*)(data + offset)`) without XOR decoding passes or runtime libraries.
* **Pointer Section:** References to variable-length elements (`scriptSigHead`, `templateVouts`, `merklePath`, `prevHash`, `scriptSigTail`) reside in the pointer section immediately following the data words ($\text{ptr\_base} = \text{struct\_word} + D$). A struct pointer at word index $W$ targeting offset $A$ resolves to $\text{target\_word} = W + 1 + A$.
* **Blob Data Lengths:** For 1-byte element list pointers (`Data`), bits 35..63 indicate the byte length $N$, enabling instant wire-level validation (such as asserting $N = 32$ for `prevHash` or $N \pmod{32} = 0$ for `merklePath`) before dereferencing payload bytes.

---

<a id="appendix-c"></a>
## Appendix C: Glossary

* **`templateVouts`:** A contiguous byte buffer of serialized Bitcoin `TxOut`s provided by the server in `MiningJob` representing mandatory candidate block outputs (such as the BIP 141 SegWit commitment, pool fees, and server payouts).
* **`minerVouts`:** A contiguous byte buffer of serialized Bitcoin `TxOut`s constructed by the miner in `SubmitShare` paying custom miner payout addresses from the `unallocatedSats` allocation.
* **`unallocatedSats`:** The remaining satoshis allocated by the server in `MiningJob` available for custom miner payout outputs in `SubmitShare.minerVouts`.
* **`totalSats`:** Total candidate block reward in satoshis (subsidy + transaction fees = `coinbasevalue`).
* **`coinbaseWeightBudget`:** The remaining BIP 141 Weight Units (WU) allocated by the server for miner-supplied coinbase additions (the 4-byte `workerNonce`, `graffiti`, and optional `minerVouts`), computed as the node template's remaining reserved weight minus the base coinbase weight consumed by the server.
* **`scriptSig`:** The candidate coinbase transaction input script, assembled strictly by deterministic concatenation: $\text{scriptSigHead} \,||\, \text{encode\_le32}(\text{workerNonce}) \,||\, \text{graffiti} \,||\, \text{scriptSigTail}$. Total length MUST NOT exceed 100 bytes (BIP 34).
* **`scriptSigHead`:** Server-controlled leading bytes of the candidate coinbase input `scriptSig`, containing the mandatory BIP 34 block height push and optional server/fleet banner.
* **`scriptSigTail`:** Optional trailing bytes of the candidate coinbase input `scriptSig` following `workerNonce` and `graffiti` (used by bridge proxies interfacing with legacy pools that require trailing signatures).
* **`workerPrefix`:** Session-local LEB4 single-hop partition assigned in `RegisterResponse`, establishing disjoint search space within the 4-byte `workerNonce`.
* **`jobPrefix`:** Multi-hop LEB4 path prefix on `MiningJob` (0 at root producers); rewritten by proxies via `Combine` without per-client job bodies.
* **`effectivePrefix`:** `Combine(job.jobPrefix, session.workerPrefix)` used to build `workerNonce` for a given job.
* **`workerNonce`:** Fixed 4-byte little-endian worker rolling slot: `(effectivePrefix & ~mask) | (counter & mask)` submitted in `SubmitShare`.
* **`graffitiBudget`:** Byte headroom allocated by the server in `MiningJob` available for optional miner vanity text in `SubmitShare.graffiti`.
* **`effectiveBudget`:** Derived rollable bit count in `workerNonce` ($32 - \text{bits}(\text{prefix})$); not a wire field (derived dynamically from LEB4 prefixes).
* **LEB4:** Self-describing 1-based nibble prefix code for hierarchical partition of the 32-bit `workerNonce` space.
* **Consensus Pre-Validation:** The process of validating a candidate block constructed from a lower-difficulty share via Bitcoin Core's validation interface (`checkBlock(checkPow = false)`) before a block is solved.
* **Median Time Past (MTP):** The median timestamp of the preceding 11 blocks, defining the consensus minimum timestamp for the next block header per BIP 113.
* **Network-Adjusted Time:** The node's internal consensus clock, calculated from local system time adjusted by peer time offsets.