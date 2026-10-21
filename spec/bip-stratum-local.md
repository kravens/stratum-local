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

This specification defines **Stratum Local**, a binary mining protocol designed for embedded microcontrollers, farm infrastructure, and mining daemons interfacing with Bitcoin Core's multiprocess Mining IPC (`interfaces::Mining`). Stratum Local provides a zero-copy wire format enabling constrained hardware to process jobs directly from receive buffers without dynamic memory allocation, and decouples search-space partitioning from job distribution to deliver broadcast-identical work with granular, parameter-budgeted template customization over a single connection.

---

## Motivation

### Limitations of Existing Protocols

* **Stratum V1 (SV1):** Relies on line-delimited ASCII JSON-RPC with hexadecimal string encoding, increasing bandwidth and requiring dynamic memory allocation on microcontrollers. SV1 templates are closed; miners cannot construct custom payouts or verify consensus validity before finding a block.
* **Stratum V2 (SV2):** Designed primarily for public wide-area networks with mandatory transport encryption. Negotiating autonomous templates via the Job Declaration Protocol (JDP) requires managing multiple concurrent encrypted Noise sessions across separate ports, non-native cryptographic curve dependencies (Curve25519 vs. Bitcoin's native secp256k1), and transferring full transaction vectors (~96 KB wtxid lists), which exhausts memory and CPU budgets on resource-constrained microcontrollers.

### Full Node Architecture Evolution

Modern Bitcoin Core releases modularize node architecture by exposing local multiprocess IPC interfaces (`interfaces::Mining`) as the successor to `getblocktemplate` (BIP 22/23), delegating network mining protocol services to external daemons.

Stratum Local is designed primarily for local area networks and mining daemons, but MAY be used over TLS (`stratum-local+tls://`) on public networks.

### Goals

1. **Direct Memory Access & Zero Allocation:** Enable constrained microcontrollers to parse and validate mining messages directly within fixed receive buffers using unpacked binary serialization (Cap'n Proto), eliminating runtime memory allocation, string conversions, and deserialization overhead.
2. **Broadcast-Identical Jobs & Low-Latency Distribution:** Decouple search-space allocation (`workerPrefix`) from job payloads so that `MiningJob` messages are identical across all clients. This enables single-datagram UDP multicast or parallel unicast distribution, eliminating per-worker Merkle recomputations and slashing template propagation latency during chain tip transitions.
3. **Granular Template Customization:** Support custom miner payouts, vanity scriptSig tagging, and soft-fork version voting alongside zero-configuration pooled fleets over a single connection and port, governed entirely by explicit server budgets rather than secondary negotiation subprotocols.
4. **Mining IPC Integration:** Interface mining hardware directly with Bitcoin Core's multiprocess Mining IPC (`interfaces::Mining`) through a modular daemon, insulating mining firmware from internal node revisions while eliminating the bandwidth of raw mempool transaction vectors.
5. **Composable Pipeline Architecture:** Provide a modular message bus where intermediate proxy stages (such as farm aggregators, splitters, fee injectors, and pool coordinators) can be nested or chained arbitrarily using associative prefix routing and deterministic coinbase output concatenation without per-stage job reconstruction.

### Non-Goals

The following domains are explicitly out of scope for Stratum Local:
1. **Pool Accounting and Financial Settlement:** While Stratum Local defines wire primitives for coinbase output composition (`templateVouts` and `minerVouts`), the protocol does not specify internal pool accounting algorithms (e.g., PPLNS, FPPS), credit ledgers, or custodial payment settlement between pools and workers. Reward calculation and settlement remain strictly the domain of external pool daemons.
2. **Multi-Protocol Role Negotiation & WAN Overlays:** Stratum Local is intentionally not a multi-protocol suite. While Stratum V2 defines distinct subprotocols and encrypted roles across multiple ports (Mining Protocol, Job Declaration Protocol, and Template Distribution Protocol), Stratum Local unifies all mining and template customization operations over a single port and message framing. WAN overlay routing and end-to-end transport encryption are left to standard network tools (TLS/VPN) rather than the mining protocol itself.
3. **In-Tree Bitcoin Core Integration:** In accordance with Bitcoin Core's modular architecture, Stratum Local does not propose embedding network mining servers directly into `bitcoind`; network mining protocols are served exclusively by external daemons interfacing over Mining IPC.
4. **Consensus Rule Changes:** Stratum Local introduces no soft forks, hard forks, or consensus rule changes.

---

## Conventions

The key words "MUST", "MUST NOT", "REQUIRED", "SHALL", "SHALL NOT", "SHOULD", "SHOULD NOT", "RECOMMENDED", "MAY", and "OPTIONAL" in this document are to be interpreted as described in RFC 2119.

Protocol-specific nouns are introduced at first use in the [Specification](#specification) and collected for reference in [Appendix C: Glossary](#appendix-c-glossary).

---

## Specification

<a id="1-message-encoding-wire-schema"></a>
### 1. Transport Framing & Wire Schema

Direct Framed TCP (`stratum-local://` on port `3332`) is the normative default transport for mining hardware and core daemons, framing each message with a 4-byte big-endian length prefix ([Appendix A.1](#a-1-direct-framed-tcp-stratum-local-normative-baseline)). Specialized transport bindings (UDP multicast, IPC, WebSockets) are specified in [Appendix A](#appendix-a-transport-bindings-network-framing).

Across all transports, messages MUST be serialized as single-segment, unpacked Cap'n Proto binary streams. The canonical schema is specified below and provided in [`proto/stratum.capnp`](../proto/stratum.capnp):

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
    workerPrefix      @3 :UInt32;   # Session-local LEB4 single-hop partition prefix (see §4.2)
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
    coinbaseVersion       @3 :UInt32;      # Coinbase transaction nVersion in consensus wire order (LE; e.g. 2)
    scriptSigHead         @4 :Data;        # Mandatory BIP 34 block height push + optional server/fleet graffiti
    coinbaseSequence      @5 :UInt32;      # Coinbase input nSequence in consensus wire order (LE; e.g. 0xFFFFFFFF, or 0xFFFFFFFE for BIP 54)
    templateVoutCount     @6 :UInt16;      # Number of serialized TxOuts in templateVouts
    templateVouts         @7 :Data;        # Mandatory consensus outputs serialized verbatim as contiguous TxOuts
                                           # (Contains SegWit commitment: OP_RETURN 0xaa21a9ed..., pool fees, server payouts)
    coinbaseLockTime      @8 :UInt32;      # Coinbase transaction nLockTime in consensus wire order (LE; e.g. 0, or height - 1 for BIP 54)
    scriptSigTail         @9 :Data;        # Optional trailing scriptSig bytes

    # --- 3. Merkle Root Construction ---
    merklePath            @10 :Data;       # Contiguous concatenation of 32-byte intermediate transaction hashes in internal SHA256d order
                                           # (Ordered from deepest leaf to Merkle root; branch count is len(merklePath) / 32)

    # --- 4. Block Header Consensus Fields (80-Byte Block Header) ---
    version               @11 :UInt32;     # Base block version (little-endian)
    prevHash              @12 :Data;       # 32-byte previous block hash in consensus wire order (LE)
    ntime                 @13 :UInt32;     # Base block header timestamp in seconds since Unix epoch (LE)
    nbits                 @14 :UInt32;     # Network difficulty target in compact format (LE)

    # --- 5. Block Template Telemetry & Resource Budgets ---
    height                @15 :UInt32;     # Block height being mined
    totalSats             @16 :UInt64;     # Total candidate block reward in satoshis (subsidy + fees = coinbasevalue)
    unallocatedSats       @17 :UInt64;     # Remaining satoshis available for miner's minerVouts
                                           # (Invariant: unallocatedSats = totalSats - sum(templateVouts[i].nValue))
                                           # If 0: server manages payouts; miner submits empty minerVouts
                                           # If > 0: miner specifies minerVouts up to this budget
    txCount               @18 :UInt16;     # Total transactions included in candidate block
    coinbaseWeightBudget  @19 :UInt32;     # Remaining BIP 141 Weight Units (WU) available for miner additions
                                           # (Invariant: (4 + len(graffiti) + len(minerVouts)) * 4 <= coinbaseWeightBudget)
    graffitiBudget        @20 :UInt8;      # Byte headroom available for SubmitShare.graffiti (0 = disabled)
}

# 3. Share Submission
struct SubmitShare {
    shareId           @0 :UInt8;    # Client sequence ID for ACK correlation
    jobId             @1 :UInt32;   # References MiningJob.jobId this solve was built upon
    
    # Solved Block Header Fields
    nonce             @2 :UInt32;   # Solved 32-bit nonce (LE)
    ntime             @3 :UInt32;   # Block timestamp in Unix epoch seconds (>= job.ntime, LE)
    version           @4 :UInt32;   # Full 32-bit candidate header version (conforming to versionRollingMask, LE)

    # Miner Coinbase Solution
    workerNonce       @5 :UInt32;   # Fixed 4-byte LE worker rolling slot: (effectivePrefix & ~mask) | (counter & mask)
    graffiti          @6 :Data;     # Miner's optional vanity text (empty if graffitiBudget == 0)
    minerVoutCount    @7 :UInt16;   # Number of serialized TxOuts in minerVouts (0 if minerVouts is empty)
    minerVouts        @8 :Data;     # Serialized Bitcoin TxOuts paying the miner
                                    # (Sum of values must be <= unallocatedSats; empty if unallocatedSats == 0)
}

# 4. Share Feedback & Telemetry
struct ShareResponse {
    shareId           @0 :UInt8;    # Echoes SubmitShare.shareId
    jobId             @1 :UInt32;   # Echoes SubmitShare.jobId
    status            @2 :ShareStatus;
    blockFound        @3 :Bool;     # True if share met network nbits and was submitted to node
    reason            @4 :Text;     # Diagnostic explanation if status != accepted (empty on accept)
}

enum ShareStatus {
    accepted          @0;           # Valid share accepted for accounting (reason is empty)
    stale             @1;           # Share built on superseded chain tip or unknown/expired job (network latency)
    rejected          @2;           # Share rejected (diagnostic details provided in reason string)
}

# 5. Difficulty Management (Vardiff)
struct SetTarget {
    target            @0 :Data;     # 32-byte difficulty boundary (LE)
}
```

#### 1.1 Normative Byte Order and Cryptographic Encodings

Because Cap'n Proto XORs scalar fields with their schema defaults on the wire (`stored = value ⊕ schemaDefault`), the schema defines only zero defaults so field bytes match logical consensus values verbatim, enabling zero-copy, fixed-offset reads on constrained microcontrollers ([Appendix B.3](#b-3-cap-n-proto-micro-reader-outline-informative)).

Similarly, unassigned pointer fields default to a 64-bit zero NULL pointer (`0x0000000000000000`). Senders serialize omitted or empty optional fields (`scriptSigTail`, `graffiti`, `minerVouts`, `rejectReason`) as NULL pointers, avoiding superfluous allocation words in the wire payload. Receivers MUST treat NULL pointers and explicit zero-length `Data`/`Text` buffers identically: as an empty byte slice (`[]`, length 0).

To prevent inter-platform inconsistencies and byte-swapping errors, all numerical values, cryptographic hashes, and difficulty targets adhere to the following byte-order specifications:

* **Numerical Scalar Fields (`UInt8`, `UInt16`, `UInt32`, `UInt64`):** Serialized in little-endian byte order per Cap'n Proto unpacked segment rules.
* **Block Header Consensus Fields (`version`, `nbits`, `ntime`, `nonce`):** Serialized in standard 32-bit little-endian byte order matching the 80-byte Bitcoin block header wire serialization.
* **`workerNonce` (4 bytes):** Encoded as a 32-bit unsigned integer in little-endian byte order. When concatenated into the candidate coinbase `scriptSig`, it MUST be encoded as exactly 4 bytes in little-endian order (`encode_le32(workerNonce)`).
* **`prevHash` (32 bytes):** Encoded in Bitcoin consensus internal byte order (little-endian byte array, matching the raw digest output of `SHA256d` and bytes 4..35 of the 80-byte block header). `prevHash` MUST be exactly 32 bytes in length; receivers MUST reject jobs where `len(prevHash) != 32`.
* **`target` (32 bytes):** Encoded in 256-bit little-endian byte order. `target` MUST be exactly 32 bytes in length; receivers MUST reject `SetTarget` messages where `len(target) != 32`. A proof-of-work share satisfies difficulty if and only if:
  `SHA256d(header) ≤ target`
  where both `SHA256d(header)` and `target` are evaluated as 256-bit little-endian unsigned integers.
* **`merklePath`:** A contiguous byte buffer of concatenated 32-byte intermediate Merkle branch hashes provided in internal SHA256d byte order (little-endian, matching the direct digest output of pairwise SHA256d hashing without byte reversal). The branch count is derived as `len(merklePath) / 32`, and the byte length MUST be an exact multiple of 32 bytes.

#### 1.2 Wire Precision and Field Invariants

##### Reward Balance Invariant
The server MUST ensure that:
`unallocatedSats = totalSats - ∑ templateVouts[i].nValue`
Downstream miners MAY verify that `totalSats ≥ unallocatedSats`. When `unallocatedSats = 0` (server-allocated payouts, such as pooled mining), the server allocates the entire candidate reward across template outputs. Intermediary proxies and pools MAY prepend coordination fee or payout `TxOut`s to `templateVouts` (incrementing `templateVoutCount` and reducing `unallocatedSats` by the added output values; see [Section 2.5](#2-5-composable-server-chaining-multi-tier-roles)) without recomputing `merklePath` or the BIP 141 witness commitment.

##### Coinbase Weight Budget Invariant
The server calculates and transmits `MiningJob.coinbaseWeightBudget`: the remaining BIP 141 Weight Units (WU) available for miner-supplied coinbase additions (the 4-byte `workerNonce`, `graffiti`, and optional `minerVouts`), computed as the node template's remaining reserved weight minus the base coinbase weight already consumed by the server:
`coinbaseWeightBudget = blockReservedWeight - Weight(BaseCoinbaseTx)`
where `blockReservedWeight` is the total weight allocated for the coinbase transaction in the node's block template.

For any candidate coinbase transaction constructed by the downstream miner, additions MUST satisfy:
`(4 + len(graffiti) + len(minerVouts)) × 4 ≤ coinbaseWeightBudget`
This is the budgeted allowance for those specific miner blobs given a fixed base coinbase, not a full BIP 141 weight recompute on device. Clients MUST verify this invariant before hashing. If candidate additions exceed `coinbaseWeightBudget`, the client MUST reject the job rather than altering or dropping payout outputs or graffiti. If a submitted share exceeds `coinbaseWeightBudget`, the server MUST reject the share with `ShareStatus.rejected` (`reason = "coinbase-weight-exceeded"`).

##### Vout Serialization and Ordering (`minerVouts`, `templateVouts`)
`MiningJob.templateVouts` (mandatory server-provided outputs such as the BIP 141 SegWit commitment, pool fees, and server payouts) and `SubmitShare.minerVouts` (miner-constructed outputs paying custom payout addresses from `unallocatedSats`) are serialized as contiguous byte buffers of standard Bitcoin `TxOut` structures concatenated back-to-back without witness data:
`TxOut = [8 bytes: nValue (UInt64 LE)] || [CompactSize: scriptPubKey length] || [scriptPubKey bytes]`
The number of serialized outputs is given by `MiningJob.templateVoutCount` and `SubmitShare.minerVoutCount`. When assembling the coinbase transaction ([Section 3.1](#3-1-candidate-legacy-coinbase-miner-hashing-merkle-root-derivation)), `minerVouts` MUST precede `templateVouts` (`totalVoutCount = minerVoutCount + templateVoutCount`).

##### Mandatory Field Invariants
Mandatory consensus fields (`scriptSigHead`, `templateVouts`, `prevHash`, `target`) MUST NOT be null or empty. `merklePath` MAY be null or empty only for coinbase-only blocks where `txCount == 1`. (Fixed-width requirements for `prevHash` and `target` are defined in [Section 1.1](#1-1-normative-byte-order-and-cryptographic-encodings)).

##### Search-Space Partitioning (LEB4 Overview)
Stratum Local partitions the 32-bit `workerNonce` search space across workers using **Self-Describing 1-Based Nibble-LEB4 (`LEB4`)** prefixes (detailed in [Section 4.2](#4-2-leb4-partitioning-jobprefix-multi-hop-composition)). Rather than mutating coinbase outputs or recomputing Merkle roots per worker, disjoint search spaces are assigned via nibble (4-bit) prefixes allocated in the most-significant bits of the 4-byte `workerNonce`:
* **Single-Hop Prefix (`workerPrefix`):** Upon registration, the server assigns each connected worker a single-hop LEB4 prefix in `RegisterResponse.workerPrefix` (occupying 4 to 16 bits). Senders MUST ensure and receivers MUST verify that this prefix is a valid single-hop encoding.
* **Nonce Budget:** The remaining least-significant bits form the worker's local rollable nonce space: `nonceBudget = 32 - bits(workerPrefix)`.
* **Multi-Hop Composition (`jobPrefix`):** Intermediate proxies and splitters concatenate upstream paths with downstream worker prefixes via `Combine(jobPrefix, workerPrefix)` without mutating candidate template bodies.

##### Maximum Message and Frame Size Bound
Every serialized `StratumMessage` envelope and transport frame MUST NOT exceed **16 KiB** (16,384 bytes; `MAX_FRAME_SIZE`). Implementations reading length-prefixed streams (Direct Framed TCP and Unix IPC) MUST reject frames and close the connection if the 4-byte length prefix `L` exceeds 16 KiB, preventing buffer allocation exhaustion before deserialization. This single bound ensures constrained microcontrollers can statically allocate receive buffers with an absolute worst-case ceiling (see [Appendix B.1](#b-1-static-buffer-sizing-guidelines)).

---

### 2. Protocol Operations & Lifecycle

Stratum Local coordinates work distribution, share submission, and search-space partitioning across miners and proxies. Proof-of-work search space is partitioned using LEB4 prefixes in `workerNonce`, enabling byte-identical job distribution without per-worker coinbase mutations.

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
1. **Client Registration Request:** Upon connecting, the client MUST transmit `RegisterRequest` with device metadata (`userIdentity`, `userAgent`, `nominalHashRate`). Physical mining devices SHOULD transmit their hardware `nominalHashRate > 0` (in Hashes/sec, H/s) as an initial difficulty hint; proxies and aggregators with dynamic downstream fleets SHOULD set `nominalHashRate = 0`.
2. **Server Registration Response:** The server responds with `RegisterResponse`:
   * `status`: `RegisterStatus` code:
     - `accepted`: Handshake accepted; session active and partition assigned.
     - `unauthorized`: Authentication failed; the miner SHOULD NOT retry with the same credentials.
     - `rejected`: Generic or policy rejection; the miner inspects `rejectReason` and MUST disconnect or back off before reconnecting.
   * `serverAgent`: Server software/version banner (e.g. `"stratum-locald/0.1.0"`).
   * `rejectReason`: Diagnostic explanation if `status != accepted` (empty on `accepted`).
   * `workerPrefix`: When `status == accepted`, establishes the worker's session-local LEB4 single-hop partition prefix ([Section 4.2](#4-2-leb4-partitioning-jobprefix-multi-hop-composition)). Rollable budget is derived: `nonceBudget = 32 - bits(workerPrefix)`. Clients MUST reject the session if `workerPrefix` fails `leb4_is_valid_hop`. When `status != accepted`, clients MUST NOT read or assume validity of `workerPrefix`.
   * `networkMagic`: 4-byte Bitcoin P2P message start in consensus wire order (e.g., `0xD9B4BEF9` for mainnet, `0x283F161C` for testnet4, `0x40CF030A` for signet, `0xDAB5BFFA` for regtest). Clients MUST verify that `networkMagic` matches their configured chain.
3. **Initial Target & Job Dispatch:** Immediately following an `accepted` `RegisterResponse`, the server MUST transmit an initial `SetTarget` message (derived from `nominalHashRate` to target standard 10–20 second share intervals when `nominalHashRate > 0`, or set to the server's configured starting target, defaulting to standard Difficulty 1.0 / `diff1`, clamped to the active network target if network difficulty < 1.0 when `nominalHashRate == 0`), followed by the active cached `MiningJob` (if available) as separate length-prefixed frames so the client can begin hashing immediately without waiting for the next node template update. Clients MUST wait until both `SetTarget` and `MiningJob` have been received before beginning hashing.

##### Registration Lifecycle
The client MUST transmit `RegisterRequest` exactly once per transport connection immediately after establishing the link. Clients MUST NOT transmit `RegisterRequest` mid-session. If registration fails or the client needs to re-negotiate worker identity, credentials, or target capabilities, it MUST disconnect and establish a new session. (See [Test Vector 2](bip-stratum-local/test-vectors.md#2-registerresponse) for the canonical data packing of `status`, `workerPrefix`, and `networkMagic`).

##### Agent Formatting (BIP 14)
In line with Bitcoin P2P's `subver` convention ([BIP 14](https://github.com/bitcoin/bips/blob/master/bip-0014.mediawiki)), implementations SHOULD format `userAgent` and `serverAgent` strings using standard slash-delimited naming (`Name/Version (Comments)`), e.g., `"ESP-Miner/2.15.0 (Bitaxe Gamma 801; BM1370)"` or `"stratum-locald/0.1.0"`. Receivers MUST NOT reject connections solely due to unstructured or non-conforming agent strings.

#### 2.2 Job Distribution
Servers MUST construct `MiningJob` messages that do not embed per-client state. **Broadcast invariant:** All workers intended to share one multicast/unicast job fan-out MUST receive byte-identical `MiningJob` messages. Path differentiation MUST use `jobPrefix` (and session `workerPrefix`), not per-client job bodies. A proportional splitter (e.g. 60/40 across two upstream pools) emits two job streams (or time-slices jobs across the two upstreams), each carrying its respective upstream's `jobPrefix`.

Root job producers (e.g., node daemons, standalone pools, or root bridges) MUST set `MiningJob.jobPrefix = 0`. Any intermediate proxy forwarding a job from an upstream connection that assigned the proxy prefix `P_u` MUST set:
`out_job.jobPrefix = Combine(in_job.jobPrefix, P_u)`
A server MUST NOT fold individual downstream workers' `workerPrefix` values into `jobPrefix`; doing so would require per-worker job synthesis and violate the broadcast invariant. Instead, `jobPrefix` carries only the common upstream path, and each downstream miner combines `jobPrefix` with its session `workerPrefix` locally on device.

Clients MUST recompute `effectivePrefix` and `mask` on every `MiningJob`. Caching a fixed mask at registration time is non-compliant because `jobPrefix` changes dynamically on upstream failover, upstream reconnect, or splitter job rotation ([Section 4.2](#4-2-leb4-partitioning-jobprefix-multi-hop-composition)).

Following the initial registration dispatch (Step 3 in [Section 2.1](#2-1-registration-handshake)), servers broadcast updated `MiningJob` messages whenever the chain tip advances, mempool transaction fees increase, or the active template is refreshed.

##### Work Invalidation & Job Switching Policy
Work invalidation and job switching are governed by three normative rules:

* **New Chain Tip (`prevHash` Differs):** Clients MUST abandon active work immediately when `MiningJob.prevHash` differs from the job currently being hashed. A new `prevHash` signals a new block on the network, rendering all prior work consensus-invalid. Servers MUST reject any subsequent shares referencing jobs built upon superseded `prevHash` values with `ShareStatus.stale` (`reason = "stale-prevhash"`).
* **Upstream Route / Partition Change (`jobPrefix` Differs):** Clients MUST abandon active work immediately when `MiningJob.jobPrefix` differs from the job currently being hashed, even if `prevHash` is unchanged. A changed `jobPrefix` signals an upstream failover, session reconnect, or splitter target rotation; shares generated under the superseded `jobPrefix` carry an obsolete `effectivePrefix` and will be rejected upstream.
* **In-Tip Template Refresh (`prevHash` and `jobPrefix` Unchanged, `jobId` Increases):** When `prevHash` and `jobPrefix` are unchanged but `jobId` increases, clients SHOULD switch to the new job promptly; they MAY finish the current nonce range if the hardware cannot preempt cleanly. Prior jobs referencing the active session remain consensus-valid, and servers MUST continue to accept and validate shares built on recent, unexpired jobs referencing the active chain tip.

##### Timestamp Policy (ntime)
Block header timestamps are measured in seconds since Unix epoch (1970-01-01T00:00:00Z UTC) and are governed by the following normative rules:
* **Server Baseline:** Servers MUST set `MiningJob.ntime` to `max(MTP + 1 s, network-adjusted time)` in seconds when building the job - where Median Time Past (MTP) is the median timestamp of the preceding 11 blocks (BIP 113) and network-adjusted time is the node's peer-adjusted consensus clock - rather than raw `MTP + 1 s` when adjusted time is ahead. Note: Bitcoin consensus requires `block.nTime > MTP`; with discrete 1-second integer resolution, the consensus lower bound is strictly `MTP + 1 s` (not 1 hour / 3600 seconds).
* **Client Handling:** Clients MUST set `SubmitShare.ntime >= job.ntime` (in seconds) and MUST NOT advance `ntime` faster than elapsed wall-clock time. Synthetic `ntime` rolling is forbidden; additional search space MUST use `workerNonce` (bounded by the remaining rollable bits under `effectivePrefix`) and/or version bits under `versionRollingMask`. Clients without local clocks or NTP synchronization copy `job.ntime` directly into the candidate header without alteration.
* **Server Validation:** Servers MUST reject with `ShareStatus.rejected` (`reason = "time-too-old"` if `share.ntime < job.ntime`, or `reason = "time-too-new"` if `share.ntime > adjustedTime + 7200`, where 7,200 seconds (2 hours) matches Bitcoin consensus `MAX_FUTURE_BLOCK_TIME` clock drift limit).

##### Candidate Preparation (Pre-Hashing)
Prior to loading work into the hashing engine, the miner establishes its candidate coinbase additions and derives the candidate Merkle root ([Section 3.1](#3-1-candidate-legacy-coinbase-miner-hashing-merkle-root-derivation)):
* **Search Space Partitioning:** The miner recomputes `effectivePrefix = Combine(job.jobPrefix, session.workerPrefix)` and derives the roll mask: `mask = (1 << (32 - bits(effectivePrefix))) - 1`. The rolling `workerNonce` MUST satisfy `(workerNonce & ~mask) == effectivePrefix`.
* **Vanity Graffiti:** If `graffitiBudget == 0`, `graffiti` MUST be empty (`[]`). If `graffitiBudget > 0`, the miner MAY attach vanity text with `len(graffiti) ≤ graffitiBudget`.
* **Custom Payout Outputs:** If `unallocatedSats == 0` (server-allocated payouts), `minerVouts` MUST be empty (`minerVoutCount = 0`). If `unallocatedSats > 0` (miner-allocated payouts), the miner constructs custom payout `TxOut`s satisfying `∑ minerVouts[j].nValue ≤ unallocatedSats`.
* **Coinbase Weight Ceiling:** Miner additions MUST satisfy `(4 + len(graffiti) + len(minerVouts)) × 4 ≤ coinbaseWeightBudget`.
The miner serializes the candidate legacy coinbase transaction, computes its txid, folds it with `merklePath` to derive the Merkle root, and loads the 80-byte block header into the hashing engine.

<a id="23-share-submission"></a>
#### 2.3 Share Submission & Server Validation
When the ASIC discovers a header meeting the session difficulty target (`SHA256d(header) ≤ target`):
1. **Share Submission:** The miner submits `SubmitShare` containing the winning header fields (`nonce`, `ntime`, `version`, `minerVoutCount`) alongside the candidate coinbase components (`workerNonce`, `graffiti`, `minerVouts`) committed in the Merkle root.
2. **Server Verification:** The server verifies that:
   * `share.ntime` satisfies the timestamp policy ([Section 2.2](#timestamp-policy-ntime)) with `share.ntime >= job.ntime` and `share.ntime <= adjustedTime + 7200`.
   * Rolled version bits conform to `job.versionRollingMask` (`(version ⊕ job.version) & ~versionRollingMask == 0`).
   * `(workerNonce & ~mask) == effectivePrefix` (mismatches are rejected with `ShareStatus.rejected`, `reason = "invalid-worker-prefix"`).
   * `minerVouts` and `graffiti` respect `unallocatedSats`, `graffitiBudget`, and `coinbaseWeightBudget`.
   * The reconstructed coinbase → Merkle root → 80-byte block header hash satisfies `SHA256d(header) ≤ session.target`.
3. **Server Acknowledgment:** The server responds with `ShareResponse`:
   * `status`: `accepted` if valid, `stale` if superseded by chain tip or job expiration, or `rejected` if invalid.
   * `blockFound`: Set to `true` when the share meets the network target (`nbits`) and is submitted to the node (Step 4).
   * `reason`: Diagnostic explanation if `status != accepted`. When `status == accepted`, `reason` MUST be empty (`""`).
4. **Solution Relay:** When a valid share satisfies the global network target (`SHA256d(header) ≤ nbits`), the server MUST reconstruct the candidate block with the extended witness coinbase ([Section 3.2](#3-2-extended-witness-coinbase-assembly-server-solution-relay)), submit the solution to the node (e.g., via `submitSolution()`), and return `ShareResponse` with `blockFound = true`.

##### Consensus Pre-Validation
Servers SHOULD validate candidate coinbases against consensus (e.g., via Bitcoin Core `checkBlock(checkPow = false)`) before accepting shares that introduce a new coinbase shape, and MAY cache results so repeated shares with the same coinbase key do not re-enter the node. Wire behavior remains a single `ShareResponse` per `shareId`.

##### Pipelining and In-Flight Shares
Clients MAY pipeline share submissions asynchronously without waiting for sequential `ShareResponse` acknowledgments. Servers MUST support at least 16 concurrent unacknowledged shares in flight per session. Clients SHOULD limit unacknowledged shares to 16 to avoid client-side correlation overflow. Servers MUST emit exactly one `ShareResponse` per `SubmitShare` and MUST NOT send multiple acknowledgments for the same `shareId`. Aggregating proxies multiplexing multiple downstream workers over a single upstream connection MUST assign and correlate their own upstream `shareId` (`UInt8`) sequence numbers within this in-flight window rather than forwarding downstream `shareId` values verbatim.

##### Unknown or Superseded Jobs
If a client submits a share referencing an unknown `jobId`, the server MUST reject the share with `ShareStatus.stale` (`reason = "stale-job"`), alongside jobs superseded by a new chain tip `prevHash` (`reason = "stale-prevhash"`).

##### Normative Reason Strings
When `status == accepted`, `reason` MUST be empty (`""`). When `status == stale` or `status == rejected`, `reason` conveys a machine-parseable ASCII diagnostic code. Implementations SHOULD adhere to the standard reason strings defined in [Appendix D: Standard Reason Strings](#appendix-d-standard-reason-strings).

#### 2.4 Version Rolling & Soft-Fork Policy
`versionRollingMask` defines the only bits the client MAY change in `SubmitShare.version`. The mask is server policy; pools and multi-tenant deployments SHOULD default the mask to BIP 320-only (`0x1fffe000`) unless miner signaling is intended. Centralized signaling policy for shared hashpower SHOULD be managed by setting those bits in the base `MiningJob.version` field, not by widening the mask. Solo mining and private server operators MAY unmask additional bits to delegate soft-fork voting to local hardware.

Downstream clients MUST NOT alter any version bits where the corresponding bit in `versionRollingMask` is 0; servers MUST reject such shares with `ShareStatus.rejected` (`reason = "invalid-version-mask"`).

#### 2.5 Composable Server Chaining & Multi-Tier Roles
Because every link uses the same `StratumMessage` schema and associative framing for `scriptSig` and coinbase outputs ([Section 3.1](#3-1-candidate-legacy-coinbase-miner-hashing-merkle-root-derivation)), multiple Stratum Local servers MAY be chained sequentially across specialized roles without separate sub-protocols:

```
Bitcoin Core ──(IPC)──> Template Provider ──(Stratum Local)──> Pool / Fee Server ──(Stratum Local)──> Farm Proxy ──(Stratum Local)──> ASIC Miner
```

An intermediary server connects upstream as a client (`nominalHashRate = 0`; [Section 5](#5-share-difficulty-management-vardiff)) and serves downstream clients:
* **Downstream Registration:** It assigns each downstream client a distinct LEB4 single-hop `workerPrefix` under its own upstream path and rewrites forwarded jobs with `out_job.jobPrefix = Combine(in_job.jobPrefix, prefix_assigned_to_this_proxy_by_upstream)` ([Section 4.2](#4-2-leb4-partitioning-jobprefix-multi-hop-composition)).
* **Downstream Jobs (`MiningJob`):** It MAY prepend fee or pool payout `TxOut`s `V_mid` ahead of `V_up` in `templateVouts` (`templateVouts_down = V_mid || V_up`, keeping the BIP 141 witness commitment last and reducing `unallocatedSats` and `coinbaseWeightBudget` accordingly; [Section 1.2](#1-2-wire-precision-and-field-invariants)). Optional trailing bytes in `scriptSigTail` (such as pool identifiers or translated legacy extranonce suffixes) are passed through to downstream jobs.
* **Upstream (`SubmitShare`):** When forwarding a share that meets the upstream target ([Section 2.3](#2-3-share-submission)), the 4-byte `workerNonce` and `graffiti` are passed directly upstream without translation, while the intermediary folds its local additions into the upstream submission (`minerVouts_up = minerVouts_down || V_mid`), allowing the upstream node daemon to reconstruct the exact coinbase hashed by the leaf miner without awareness of the downstream topology.
* **Legacy Stratum V1 Bridging:** The four-part `scriptSig` split (`scriptSigHead || workerNonce || graffiti || scriptSigTail`) and explicit `coinbaseVersion` enable bidirectional translation between Stratum Local and legacy Stratum V1 protocols. Detailed bridging mechanics, extranonce mapping, and ASIC gateway modes are documented in the companion translation guide ([`translation-reference.md`](../docs/translation-reference.md)) and the proxy reference implementation ([`src/sv1/README.md`](../src/sv1/README.md)).
* **Horizontal Scaling & Facility Segmentation:** Rather than stacking deep proxy tiers that progressively consume the 32-bit LEB4 prefix budget, large facilities (mega-farms) SHOULD scale horizontally across physical or logical network boundaries (VLANs, containers, or buildings). In solo or private node deployments, operators SHOULD run dedicated `stratum-locald` instances per VLAN or pod connecting concurrently to Bitcoin Core's multiprocess Mining IPC; each daemon acts as a root job producer (`jobPrefix = 0`), granting every subnet the full 32-bit rollable nonce space and scoping UDP multicast broadcasts to the local L2 broadcast domain. In pooled mining, running independent proxy sessions per pod (e.g., `farm.pod01`, `farm.pod02`) preserves shallow proxy depth ($\le 2$ hops) and guarantees large rollable nonce budgets ($16\text{–}20\text{ bits}$) for downstream ASICs.

Collocated intermediary components operating on the same physical host, container namespace, or pod MAY communicate over local Unix domain stream sockets (`stratum-local+unix://`; [Appendix A.3](#a-3-optional-local-inter-process-communication-unix-domain-sockets-stratum-localunix)) to avoid loopback TCP overhead and port exposure.

For constrained hardware implementations (such as embedded microcontrollers and ASIC control boards), detailed buffer sizing, memory constraints, and zero-allocation parsing guidelines are provided in [Appendix B](#appendix-b-minimal-embedded-profile-buffer-sizing).

---

### 3. Coinbase Transaction & Block Assembly

#### 3.1 Candidate Legacy Coinbase (Miner Hashing & Merkle Root Derivation)
To compute the coinbase transaction ID (`hash_0 = txid`) committed to Leaf 0 of the block Merkle tree, the candidate legacy coinbase transaction is constructed as follows:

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
`TxOut_total = minerVouts || templateVouts`

Placing `minerVouts` first is normative: it ensures that the server-provided witness commitment in `templateVouts` retains the highest output index in the coinbase transaction per BIP 141, and allows miners without custom payouts (`minerVoutCount = 0`) to stream `templateVouts` directly without index reassignment.

All transaction length demarcations (`vin count`, `scriptSig length`, `vout count`, and individual `TxOut.scriptPubKey length`) MUST be serialized using standard Bitcoin **CompactSize** encoding (1 byte for values `< 253`; 3 bytes LE for values up to 65,535).

* **Version, Sequence, and Locktime Semantics:** Clients MUST set coinbase transaction `nVersion` to `MiningJob.coinbaseVersion`, input `nSequence` to `MiningJob.coinbaseSequence`, and transaction `nLockTime` to `MiningJob.coinbaseLockTime` when assembling the candidate legacy coinbase used for Merkle root derivation. Servers MUST populate these fields such that candidate blocks satisfy active consensus rules on the target network (e.g., setting `coinbaseVersion = 2`, `coinbaseSequence = 0xFFFFFFFE`, and `coinbaseLockTime = height - 1` when BIP 54 consensus cleanup rules are enforced, or `coinbaseVersion = 2`, `coinbaseSequence = 0xFFFFFFFF`, and `coinbaseLockTime = 0` for standard blocks). Miners copy these values directly without requiring local knowledge or heuristics of active soft-fork activations.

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

* **Consensus Invariant Preservation:** Because `nVersion`, `nSequence`, and `nLockTime` are hashed into the legacy transaction serialization that determines the Leaf 0 `txid` and block header `hashMerkleRoot`, the server MUST construct the final block coinbase using the exact `coinbaseVersion`, `coinbaseSequence`, and `coinbaseLockTime` values provided in the corresponding `MiningJob`. The server MUST NOT alter version, sequence, or locktime values post-solve, as any discrepancy mutates `txid` and causes the node to reject the block with `bad-txnmrklroot`. Similarly, server-side pre-validation (`checkBlock(checkPow=false)`) MUST evaluate the exact coinbase shape defined by the job so that the template cache remains valid.

#### 3.3 SegWit Witness Commitment Verification
Under BIP 141, the coinbase transaction MUST commit to the witness root:
`witnessCommitment = SHA256d(witnessRoot || witnessReservedValue)`

The server computes this commitment from candidate mempool transactions and the node's 32-byte witness reserved value, placing the fully serialized `TxOut` into `templateVouts`:
```
scriptPubKey: OP_RETURN 0xaa21a9ed <32-byte witnessCommitment>
```
The miner includes `templateVouts` verbatim without parsing transaction witness trees.

#### 3.4 Merkle Root Derivation
The miner derives the block header Merkle root across `N = len(merklePath) / 32` branch steps by hashing the candidate legacy coinbase transaction and folding it with `merklePath` ([Section 1.1](#1-1-normative-byte-order-and-cryptographic-encodings)):
`hash_0 = SHA256d(legacyCoinbaseTx)`
`hash_{i+1} = SHA256d(hash_i || merklePath[i])`
`merkleRoot = hash_N`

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
   `scriptSig = scriptSigHead || encode_le32(workerNonce) || graffiti || scriptSigTail`
2. `scriptSigHead` MUST begin with a complete, self-contained BIP 34 height push. The remaining elements (`workerNonce`, `graffiti`, and `scriptSigTail`) are concatenated as raw byte slices without requiring script push opcodes.
3. Total `scriptSig` length MUST NOT exceed 100 bytes (BIP 34 consensus standardness limit):
   `len(scriptSigHead) + 4 + len(graffiti) + len(scriptSigTail) ≤ 100`
   Servers enforce this ceiling when emitting `MiningJob` by bounding `graffitiBudget`:
   `graffitiBudget ≤ max(0, 100 - len(scriptSigHead) - 4 - len(scriptSigTail))`

#### 4.2 LEB4 Partitioning, `jobPrefix` & Multi-Hop Composition

The fixed 4-byte `workerNonce` slot is partitioned with **Self-Describing 1-Based Nibble-LEB4 (`LEB4`)**. Prefixes are subdivided from the most-significant nibble (bits [31:28]) toward the least-significant nibble (bits [3:0]) in 4-bit steps:

* **Continuation nibble (`MSB = 1`):** `0x8..0xF` (8 values). More nibbles follow for this hop's slot ID.
* **Terminating nibble (`MSB = 0`, non-zero):** `0x1..0x7` (7 values). Final nibble of this hop's slot ID.
* **Unallocated rolling nibble (`0x0`):** Strictly reserved for unallocated trailing nonce space. No allocated prefix nibble is ever `0x0`.

**Tier capacities** (`leb4_encode_slot(slot_id)`, 0-based):

| Tier | Nibbles (`k`) | Slots | Example range | Rollable bits |
| :--- | :--- | :--- | :--- | :--- |
| 0 | 1 (4 bits) | 0..6 (7) | `0x10000000..0x70000000` | 28 |
| 1 | 2 (8 bits) | 7..62 (56) | `[0x8..0xF][0x1..0x7]000000` | 24 |
| 2 | 3 (12 bits) | 63..510 (448) | … | 20 |
| `t` | `k = t + 1` | 8^t × 7 | up to 8 nibbles / 32 bits | 32 - 4k |

**Slot Encoding Formulation:**
To encode a 0-based index `slot_id` into a single-hop prefix `P = leb4_encode_slot(slot_id)`:
1. Identify tier `t ≥ 0` where cumulative capacity before tier `t` satisfies `S_t = 8^t - 1 ≤ slot_id < 8^{t+1} - 1`.
2. With tier offset `r = slot_id - S_t`, the prefix comprises `k = t + 1` nibbles left-aligned in the 32-bit word:
   * The terminating nibble at position `k` is `(r % 7) + 1 ∈ [0x1..0x7]`.
   * The preceding `t` continuation nibbles encode `floor(r / 7)` in base 8 (`0x8 + d` for each octal digit `d ∈ [0..7]` from least-significant to most-significant continuation nibble).
   * All remaining `8 - k` trailing nibbles are `0x0`.

Because allocated nibbles are non-zero and trailing unallocated nibbles are `0x0`, any prefix `P` is self-describing:
`bits(P) = (P == 0) ? 0 : (32 - floor(ctz(P) / 4) × 4),   budget(P) = 32 - bits(P)`

##### Validity Predicates

1. **`leb4_is_valid_path(P)`** (applies to `MiningJob.jobPrefix` and `effectivePrefix`):
   * `P == 0` is valid (`bits = 0`).
   * Scanning nibbles from MSB to LSB: once a `0x0` nibble appears, all lower nibbles MUST be `0x0` (no zero gaps).
   * The lowest-significance non-zero nibble MUST be a terminator in `0x1..0x7`.
   * In a multi-hop path, a terminator from hop `k` MAY be followed by a continuation from hop `k+1` (e.g. `0x38100000`).

2. **`leb4_is_valid_hop(P)`** (applies to `RegisterResponse.workerPrefix`):
   * MUST be non-zero (`P != 0`), satisfy `leb4_is_valid_path(P)`, and every non-zero nibble *above* the final terminator MUST be a continuation (`0x8..0xF`).

##### Associative Composition

`Combine(A, B) = A | (B >> bits(A))`

`Combine` is associative when `∑ bits(P_i) ≤ 32`. Worked example:

* `P_1 = leb4_encode_slot(2) = 0x30000000` (4 bits)
* `P_2 = leb4_encode_slot(7) = 0x81000000` (8 bits)
* `P_3 = leb4_encode_slot(4) = 0x50000000` (4 bits)
* `P_4 = leb4_encode_slot(1) = 0x20000000` (4 bits)
* `Combine(P_1, P_2) = 0x38100000`; then `0x38150000`; then **`0x38152000`** (20 bits, budget 12)

##### Effective Prefix on Each Job

At registration the server assigns session-local `workerPrefix` (constant for the connection). On each `MiningJob`:

```c
effectivePrefix = Combine(job.jobPrefix, session.workerPrefix);
budget          = 32 - bits(effectivePrefix);
mask            = (budget >= 32) ? 0xFFFFFFFF : ((1U << budget) - 1);
workerNonce     = (effectivePrefix & ~mask) | (localCounter & mask);
```

**Overflow and rejection:**

* Invalid `workerPrefix` on `RegisterResponse` → client MUST abort the session.
* `MiningJob` with `!leb4_is_valid_path(jobPrefix)` or `bits(jobPrefix) + bits(session.workerPrefix) > 32` → client/proxy MUST drop the job.
* On `SubmitShare`, if `(workerNonce & ~mask) != effectivePrefix`, server MUST reject with `ShareStatus.rejected` (`reason = "invalid-worker-prefix"`).

Comprehensive test vectors for single-hop slot encoding across tiers, multi-hop composition chains, and path validation predicates are provided in [`bip-stratum-local/test-vectors.md`](bip-stratum-local/test-vectors.md#9-leb4-search-space-partitioning-vectors).

#### 4.3 Resource Budgets
Every candidate block template specifies three independent resource budget fields in `MiningJob` to bound downstream miner additions:
1. **`unallocatedSats` (`UInt64`, `MiningJob`):** Satoshis available for `SubmitShare.minerVouts`. If 0 (server-allocated payouts), `minerVouts` MUST be empty (`minerVoutCount = 0`). If > 0 (miner-allocated payouts), the miner claims block subsidy and fees up to this budget.
2. **`coinbaseWeightBudget` (`UInt32`, `MiningJob`):** BIP 141 Weight Units (WU) available for miner additions (`(4 + len(graffiti) + len(minerVouts)) × 4 ≤ coinbaseWeightBudget`).
3. **`graffitiBudget` (`UInt8`, `MiningJob`):** Byte headroom available for `SubmitShare.graffiti`. If 0 (strict pools or zero-vanity policy), `graffiti` MUST be empty (`[]`). If > 0, miners MAY append custom vanity text up to `graffitiBudget`.

---

### 5. Share Difficulty Management (Vardiff)

Share difficulty is governed by the 32-byte little-endian `target` boundary defined in [Section 1.1](#1-1-normative-byte-order-and-cryptographic-encodings) (`SHA256d(header) ≤ target`):

1. **Multi-Tier Vardiff & Share Concentration:** Every server tier (root node daemon, pool server, or intermediary proxy) MAY independently manage variable difficulty (`SetTarget`) for each of its downstream sessions to regulate incoming share cadence (typically 10–20 seconds per session) and protect links against share flooding. An intermediary validates downstream shares locally against the downstream session's `SetTarget` (`T_down`) and only forwards a share upstream when it also satisfies the active `SetTarget` (`T_up`) received from the upstream server ([Section 2.5](#2-5-composable-server-chaining-multi-tier-roles)). Because every server clamps its `SetTarget` ceiling to the candidate block's network target (`nbits`, so `T_block ≤ T_up ≤ T_down`), any block-solving share (`SHA256d(header) ≤ T_block`) satisfies every tier's target and propagates to the root node.
2. **Initial Target at Registration:** Immediately following an `accepted` `RegisterResponse`, the server MUST emit an initial `SetTarget` message establishing the session's starting target - derived from `nominalHashRate` to target standard 10–20 second share intervals when `nominalHashRate > 0`, or set to the server's configured starting target (defaulting to standard Difficulty 1.0 / `diff1`, clamped to the active network target if network difficulty < 1.0) when `nominalHashRate == 0`.
3. **Dynamic Retargeting:** Regardless of whether a session registered with `nominalHashRate > 0` or `nominalHashRate == 0`, the server MAY dynamically adjust the session's target via `SetTarget` based on observed share arrival rates (e.g., emitting `SetTarget` immediately preceding `ShareResponse` when a retarget triggers).
4. **Grace Window:** The client MUST update its comparison target upon receipt of `SetTarget`. To accommodate network propagation and hardware hashing pipeline latency when difficulty increases, the server SHOULD accept in-flight shares meeting the previous target for a brief grace window (recommended: 2–3 nominal share intervals, e.g., 30 seconds).
5. **Session Scope:** `SetTarget` operates on a **per-connection / per-session** basis. Once received, the target applies immediately to all subsequent shares evaluated across that transport connection until another `SetTarget` is received. It is completely decoupled from individual `MiningJob` template updates.

---

## Rationale

### 1. Direct Framed TCP with Unpacked Serialization
Direct Framed TCP (`stratum-local://`) avoids the framing overhead of HTTP handshakes and WebSocket masks. Unpacked Cap'n Proto serialization provides fixed 64-bit word alignments, enabling static buffer reads on local networks.

### 2. Cap'n Proto Encoding and Node Decoupling
Stratum Local defines its own schema (`stratum.capnp`) rather than exposing Bitcoin Core's internal `mining.capnp` directly. This decouples hardware firmware from internal node IPC revisions across Bitcoin Core releases, while avoiding the transfer of full mempool transaction vectors over mining links.

### 3. Client-Independent Jobs and UDP Multicast for Local Farms
Partitioning worker search spaces at registration via `RegisterResponse.workerPrefix` keeps `MiningJob` messages free of per-worker state. Transmitting template updates sequentially over large numbers of unicast TCP connections introduces propagation delay during chain tip updates; multicasting the shared `MiningJob` datagram delivers templates to farm subnets simultaneously, minimizing stale work.

### 4. Public Network Operation
While optimized for local networks and mining daemons, Stratum Local MAY be used across public networks by encapsulating connections in TLS (`stratum-local+tls://`) on port `4332`, providing confidentiality and authentication without protocol-level changes. Because Stratum Local cleanly decouples message framing from transport encryption, implementations do not need to embed TLS libraries (such as OpenSSL or mbedTLS) directly; WAN deployments can terminate TLS via standard external reverse proxies (e.g., HAProxy, stunnel, Caddy, or VPN tunnels) forwarding to the plaintext daemon. To avoid reliance on centralized Certificate Authorities or heavyweight X.509 parsing on embedded hardware, future revisions may define native, CA-free authenticated transport bindings, for example a single-connection BIP-324 (secp256k1 ElligatorSwift) stream wrapper as optional wire schemes.

### 5. Consensus Pre-Validation and Caching
When miner customization is permitted (`unallocatedSats > 0` or `graffitiBudget > 0`), a misconfigured client could construct malformed `minerVouts` or violate coinbase weight or scriptSig rules. By invoking Bitcoin Core's non-PoW validation interface (`checkBlock(checkPow = false)`) on the first share introducing a new coinbase shape and caching the result (e.g., keyed by `(jobId, workerNonce, minerVouts)` or simply `jobId` when `unallocatedSats == 0` and `len(graffiti) == 0`), a mining daemon can reject consensus-invalid coinbases immediately while avoiding repeated node IPC calls on subsequent shares. Detailed server pipeline, caching, and IPC resilience patterns are documented in the reference implementation (`server-implementation.md`).

### 6. Composable Server Chaining and Non-Custodial Fee Injection
Under BIP 141, the coinbase transaction `wtxid` is defined as 32 zero bytes, so modifying coinbase outputs does not alter the witness root (`witnessRoot`). Furthermore, because the coinbase transaction sits at Leaf 0 of the block Merkle tree, modifying coinbase outputs changes `hash_0` while leaving all sibling branch hashes in `merklePath` invariant. Combined with associative framing of `scriptSig` and `TxOut` buffers ([Section 2.5](#2-5-composable-server-chaining-multi-tier-roles)), intermediary servers, pools, and farm proxies can be chained over the same protocol to subdivide `workerPrefix` partitions or inject coordination fee outputs by prepending serialized `TxOut`s to `templateVouts` (incrementing `templateVoutCount` and subtracting the fee value from `unallocatedSats`).

### 7. Self-Describing LEB4 Search-Space Partitioning
Legacy protocols partition work by mutating an `extranonce` inside the candidate coinbase `scriptSig`. Because the coinbase transaction resides at Leaf 0 of the block Merkle tree, mutating `scriptSig` alters the coinbase transaction hash (`hash_0 = txid`), forcing servers to recompute the entire Merkle root and serialize unique, per-client jobs. This per-worker serialization creates a severe CPU and bandwidth bottleneck during chain tip updates and prevents broadcast distribution (such as single-datagram UDP multicast).

Stratum Local solves this by moving search-space partitioning entirely into the 4-byte `workerNonce` field of the block header. Fixed-width slicing (such as static 8-bit or 16-bit masks) is rejected because it either caps farm topologies at 256 endpoints or starves small miners by restricting their roll space to 65,536 nonces.

Self-describing 1-based nibble LEB4 was chosen because:
1. **Fine-Grained Nibble Hierarchy:** 4-bit steps scale naturally across deployment tiers (16, 256, 4,096, …), enabling proxies to allocate compact prefixes that preserve 20 to 28 bits of rolling space for downstream hashing chips.
2. **Zero Wire and Memory Overhead:** Because allocated nibbles are non-zero and terminating nibbles are bounded (`0x1..0x7`), any prefix is self-describing. Its bit-depth and corresponding roll mask are derived in a single CPU clock cycle via trailing-zero count intrinsics (`__builtin_ctz`) without extra length or mask fields on the wire.
3. **Associative Multi-Hop Composition:** The prefix composition operator `Combine(A, B) = A | (B >> bits(A))` is associative, allowing intermediary splitters, proxies, and pool aggregators to be chained arbitrarily while preserving a single, byte-identical `MiningJob` template across the entire network fan-out.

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

1. **Cleartext Transport & WAN Tampering:** Cleartext framed TCP (`stratum-local://`) and UDP Multicast (`stratum-local+mcast://`) provide neither encryption nor authentication and are intended strictly for trusted local area networks. For wide-area or internet routing, TLS encryption (TLS-encapsulated TCP `stratum-local+tls://` on port `4332`) MUST be enforced to prevent man-in-the-middle attackers from eavesdropping, intercepting hashrate, or tampering with `templateVouts` (e.g., redirecting candidate block rewards). Where TLS is deployed across public networks, implementations SHOULD prefer explicit certificate pinning or private trust anchors over ambient public WebPKI Certificate Authorities to mitigate third-party CA compromise, rogue issuance, or revocation failures. Future protocol extensions may specify native, CA-free cryptographic transport bindings (such as single-connection BIP-324 stream framing) to provide authenticated WAN encryption using Bitcoin-native public keys.
2. **Denial-of-Service & Frame Bounds:** Servers and clients MUST enforce a maximum transport frame size of 16 KiB (`MAX_FRAME_SIZE`) to reject oversized or malicious frames before memory allocation. Furthermore, implementations parsing Cap'n Proto frames SHOULD enforce pointer boundary checks to protect constrained microcontrollers against maliciously crafted or out-of-bounds pointer offsets.
3. **Consensus Block Poisoning (Miner-Supplied Additions):** When miner customization is permitted (`unallocatedSats > 0`, `graffitiBudget > 0`, or version bit rolling), downstream miners construct custom `minerVouts`, insert graffiti, or roll version bits. Malicious or misconfigured clients could submit shares that satisfy share difficulty but violate Bitcoin consensus rules (such as exceeding `unallocatedSats`, exceeding `coinbaseWeightBudget`, or modifying reserved consensus version bits). Servers MUST validate all consensus bounds locally, and mining daemons SHOULD pre-validate block templates via Bitcoin Core's non-PoW validation interface (`checkBlock(checkPow = false)`) before submitting solutions to the network.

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
* **Framing:** Every message is framed with a **4-byte big-endian length prefix** (standard network byte order) denoting the byte length `L` of the payload:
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

Because every worker on a template stream receives an identical `MiningJob` ([Section 2.2](#2-2-job-distribution)), servers on local networks MAY broadcast `MiningJob` messages over UDP multicast as a single transmission to all receivers on the subnet:

* **Multicast Group:** Administratively scoped IPv4 multicast (RFC 2365, e.g., `239.255.33.32:3332`) or IPv6 site-local multicast (e.g., `ff05::3332`).
* **Datagram Framing:** Each UDP datagram encapsulates exactly one **unpacked** Cap'n Proto `StratumMessage` envelope containing a `MiningJob`. No length prefix is required as UDP preserves datagram boundaries natively. The message MUST fit within a single unfragmented datagram payload - up to 1,472 bytes on standard Ethernet (1,500-byte MTU minus 20-byte IPv4 and 8-byte UDP headers; 1,452 bytes for IPv6) or up to 8,972 bytes on 9,000-byte jumbo frame networks where pool templates include large `templateVouts` sets. If a serialized `MiningJob` exceeds the configured single-datagram MTU ceiling, the server MUST skip UDP multicast for that job and rely on the concurrent unicast TCP streams.
* **Unicast Operations:** Handshake registration (`RegisterRequest` / `RegisterResponse`), share submissions (`SubmitShare`), feedback (`ShareResponse`), and difficulty adjustments (`SetTarget`) remain on the bidirectional unicast TCP connection (`stratum-local://`).
* **Dual Unicast Stream & Loss Resilience:** Because UDP multicast is unacknowledged and subject to packet loss, servers broadcasting jobs over UDP multicast MUST concurrently transmit candidate `MiningJob` messages over each connected worker's unicast TCP stream. The unicast TCP stream serves as an authoritative, reliable fallback.
* **Normative Deduplication:** Workers listening on both the multicast group and unicast TCP stream MUST deduplicate incoming jobs by `jobId`. If a worker receives a `MiningJob` whose `jobId` is less than or equal to its currently active `jobId`, it MUST discard the message immediately without resetting or disrupting hardware hashing state.
* **Multicast Trust Model & Security:** UDP multicast distribution operates without transport-level authentication or encryption. Any host attached to the local broadcast domain or VLAN can inject forged `MiningJob` datagrams. Multicast distribution MUST be restricted to physically isolated or VLAN-segmented mining networks, and clients SHOULD verify that incoming multicast datagrams originate from the IP address of their active unicast TCP server (or use IGMPv3 Source-Specific Multicast) to prevent cross-talk when multiple daemons operate on the same LAN. Deploying dedicated `stratum-locald` instances per VLAN or pod naturally bounds multicast traffic to the local physical or virtual switch fabric without requiring complex inter-VLAN multicast routing.

### A.3 Optional Local Inter-Process Communication: Unix Domain Sockets (`stratum-local+unix://`)

Where intermediate proxies, concentrators, or test runners execute on the same physical host, container namespace, or tightly coupled cluster as the mining daemon ([Section 2.5](#2-5-composable-server-chaining-multi-tier-roles)), implementations MAY support local inter-process communication (IPC) via Unix domain stream sockets (`AF_UNIX`, `SOCK_STREAM`) or platform equivalents (such as Windows named pipes):

* **Framing & Serialization:** Byte-stream IPC connections use the exact same 4-byte big-endian length prefix and unpacked Cap'n Proto `StratumMessage` serialization specified for Direct Framed TCP ([Section A.1](#a-1-direct-framed-tcp)). Senders and receivers require no translation logic or dual parsers between TCP and IPC streams.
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

This appendix provides non-normative implementation guidance for constrained microcontrollers (such as ESP32, ARM Cortex-M, and bare-metal ASIC control boards) with limited SRAM (≤ 64 KiB) and no dynamic heap allocator.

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
* **MerklePath (12–14 branches × 32 bytes + list pointers):** ~450 to 560 bytes
* **TemplateVouts (SegWit commitment + fee outputs):** ~50 to 150 bytes

A 2,048-byte receive buffer provides over 1.5× headroom above typical production block templates. A 4,096-byte buffer provides a conservative ceiling for templates with dozens of auxiliary outputs.

### B.2 Minimal Field Set for Server-Allocated Payouts (Zero Customization)

When operating with server-allocated payouts (`unallocatedSats == 0`; [Section 4.3](#4-3-resource-budgets)), an embedded microcontroller only needs the consensus and coinbase assembly fields defined in [Section 3.1](#3-1-candidate-legacy-coinbase-miner-hashing-merkle-root-derivation) and [Section 3.5](#3-5-candidate-80-byte-block-header-assembly) (`jobId`, `versionRollingMask`, `jobPrefix`, `coinbaseVersion`, `scriptSigHead`, `coinbaseSequence`, `templateVouts`, `templateVoutCount`, `coinbaseLockTime`, `scriptSigTail`, `merklePath`, `version`, `prevHash`, `ntime`, `nbits`, `unallocatedSats`, `coinbaseWeightBudget`, and `graffitiBudget`):
* **Opaque Output Pass-Through:** `templateVouts` is concatenated directly into the legacy coinbase `vout` section (`voutCount = templateVoutCount`, `minerVoutCount = 0`; [Section 3.1](#3-1-candidate-legacy-coinbase-miner-hashing-merkle-root-derivation)) without parsing individual `TxOut` records or witness stacks.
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
  - Bits 2..31: Signed word offset `A`. For the root pointer, `A = 0`, pointing directly to Word 1.
  - Bits 32..47: Data section size `D` in 64-bit words.
  - Bits 48..63: Pointer section size `P` in 64-bit words.

#### 3. Top-Level Multiplexing Envelope (`StratumMessage`)
The `StratumMessage` struct body begins at Word 1:
* **Union Tag:** The union discriminant tag is stored as a 16-bit unsigned integer at Word 1, bytes 0..1:
  - Tag `2`: `miningJob`
* **Payload Pointer:** Pointer 0 of `StratumMessage` is located at Word `1 + D` (Word 2) and references the `MiningJob` struct body.

#### 4. Field Access and Struct Traversal (Informative)

Implementers MUST consult the canonical schema and the normative test vectors ([Test Vectors](#test-vectors)) as the authoritative reference for wire packing - specifically [Test Vector 2](bip-stratum-local/test-vectors.md#2-registerresponse) for `RegisterResponse` scalar packing (`status`, `workerPrefix`, and `networkMagic`) and [Test Vector 3](bip-stratum-local/test-vectors.md#3-miningjob) for `MiningJob` (`dataWordCount = 9`).

An embedded decoder traverses unpacked structs using standard Cap'n Proto pointer arithmetic:
* **Scalar Fields:** Scalar fields reside in the struct's data section (e.g., `D = 9` data words / 72 bytes for `MiningJob`). Because `stratum.capnp` defines only zero defaults ([Section 1](#1-message-encoding-wire-schema)), constrained C firmware can read little-endian integers directly from fixed byte offsets (e.g., `*(const uint32_t*)(data + offset)`) without XOR decoding passes or runtime libraries.
* **Pointer Section:** References to variable-length elements (`scriptSigHead`, `templateVouts`, `merklePath`, `prevHash`, `scriptSigTail`) reside in the pointer section immediately following the data words (`ptr_base = struct_word + D`). A struct pointer at word index `W` targeting offset `A` resolves to `target_word = W + 1 + A`.
* **Blob Data Lengths:** For 1-byte element list pointers (`Data`), bits 35..63 indicate the byte length `N`, enabling instant wire-level validation (such as asserting `N = 32` for `prevHash` or `N % 32 == 0` for `merklePath`) before dereferencing payload bytes.

---

<a id="appendix-c"></a>
## Appendix C: Glossary

* **`coinbaseWeightBudget`:** The remaining BIP 141 Weight Units (WU) allocated by the server for miner-supplied coinbase additions (the 4-byte `workerNonce`, `graffiti`, and optional `minerVouts`), computed as the node template's remaining reserved weight minus the base coinbase weight consumed by the server.
* **`Combine`:** The associative LEB4 prefix composition operator: `Combine(A, B) = A | (B >> bits(A))`.
* **Consensus Pre-Validation:** Validating candidate block consensus integrity (via Bitcoin Core's `checkBlock(checkPow = false)` interface) on the first share introducing a new coinbase shape before a block is solved.
* **`effectivePrefix`:** Combined multi-hop LEB4 partition prefix (`Combine(job.jobPrefix, session.workerPrefix)`) assigned to the worker for a given job.
* **`graffiti`:** Optional miner-supplied vanity or identification byte slice submitted in `SubmitShare.graffiti`, inserted between `workerNonce` and `scriptSigTail` in the candidate coinbase `scriptSig`.
* **`graffitiBudget`:** Byte headroom allocated by the server in `MiningJob` available for optional miner vanity text in `SubmitShare.graffiti`.
* **Granular Template Customization:** Protocol design where candidate block attributes (payout outputs, vanity graffiti, version bits) are independently adjusted by the miner within explicit server-defined budgets (`unallocatedSats`, `graffitiBudget`, `versionRollingMask`) without separate protocol modes.
* **`jobPrefix`:** Multi-hop LEB4 path prefix in `MiningJob` (0 at root producers); rewritten by proxies via `Combine` without per-client job bodies.
* **LEB4:** Self-describing 1-based nibble prefix code for hierarchical partition of the 32-bit `workerNonce` space.
* **`merklePath`:** Contiguous byte buffer of 32-byte intermediate SHA256d branch hashes in `MiningJob`, folded with candidate coinbase hash `hash_0` to derive the block header's `merkleRoot`.
* **Miner-Allocated Payouts:** Configuration where `unallocatedSats > 0`, permitting the downstream miner to construct custom coinbase payout outputs in `SubmitShare.minerVouts` (historically termed "autonomous" or "solo" mining).
* **`minerVouts`:** Contiguous byte buffer of serialized Bitcoin `TxOut`s constructed by the miner in `SubmitShare` paying custom miner payout addresses from the `unallocatedSats` allocation.
* **`scriptSig`:** The candidate coinbase transaction input script, assembled strictly by deterministic concatenation: `scriptSigHead || encode_le32(workerNonce) || graffiti || scriptSigTail`. Total length MUST NOT exceed 100 bytes (BIP 34).
* **`scriptSigHead`:** Server-controlled leading bytes of the candidate coinbase input `scriptSig`, containing the mandatory BIP 34 block height push and optional server/fleet banner.
* **`scriptSigTail`:** Optional trailing bytes of the candidate coinbase input `scriptSig` following `workerNonce` and `graffiti` (empty when omitted).
* **Server-Allocated Payouts:** Configuration where `unallocatedSats == 0`, meaning the server pre-allocates all candidate block outputs in `MiningJob.templateVouts` and `SubmitShare.minerVouts` MUST be empty (historically termed "delegated" or "pooled" mining).
* **`templateVouts`:** Contiguous byte buffer of serialized Bitcoin `TxOut`s provided by the server in `MiningJob` representing mandatory candidate block outputs (such as the BIP 141 SegWit commitment, pool fees, and server payouts).
* **`totalSats`:** Total candidate block reward in satoshis (subsidy + transaction fees = `coinbasevalue`).
* **`unallocatedSats`:** The remaining satoshis allocated by the server in `MiningJob` available for custom miner payout outputs in `SubmitShare.minerVouts`.
* **`versionRollingMask`:** 32-bit mask in `MiningJob` designating which block header version bits the miner is permitted to roll in `SubmitShare.version` (BIP 320 Overt AsicBoost and optional soft-fork voting).
* **`workerNonce`:** Fixed 4-byte little-endian worker rolling slot: `(effectivePrefix & ~mask) | (counter & mask)` submitted in `SubmitShare`.
* **`workerPrefix`:** Session-local LEB4 single-hop partition assigned in `RegisterResponse`, establishing disjoint search space within the 4-byte `workerNonce`.

---

<a id="appendix-d"></a>
## Appendix D: Standard Reason Strings

When `status == accepted`, `reason` MUST be empty (`""`). When `status == stale` or `status == rejected`, `reason` conveys a machine-parseable ASCII diagnostic code. Implementations SHOULD adhere to the following normative baseline strings:

| Status | `reason` String | Category | Description |
| :--- | :--- | :--- | :--- |
| `stale` | `"stale-prevhash"` | Job Freshness | Job was built upon a previous block hash (`prevHash`) superseded by a newer chain tip. |
| `stale` | `"stale-job"` | Job Freshness | Job ID is unknown, evicted, or expired on the server. |
| `rejected` | `"hashrate-exceeds-pool-cap"` | Session & Search Space | Worker hashrate abnormally exceeds configured account ceiling. |
| `rejected` | `"invalid-session"` | Session & Search Space | Share received on an unauthenticated or invalid session. |
| `rejected` | `"invalid-worker-prefix"` | Session & Search Space | `workerNonce` violates assigned LEB4 prefix (`(workerNonce & ~mask) != effectivePrefix`). |
| `rejected` | `"duplicate"` | Proof-of-Work | Winning header hash has already been submitted and accepted on the active tip. |
| `rejected` | `"low-difficulty"` | Proof-of-Work | Candidate header hash does not satisfy session target (`SHA256d(header) > target`). |
| `rejected` | `"pow-failure"` | Proof-of-Work | Candidate header hash fails minimum sanity cutoff difficulty. |
| `rejected` | `"invalid-version-mask"` | Header Policy | Version bits modified outside allowed `MiningJob.versionRollingMask`. |
| `rejected` | `"time-too-new"` | Header Policy | `SubmitShare.ntime > adjustedTime + 7200` (exceeds 2-hour consensus clock drift limit). |
| `rejected` | `"time-too-old"` | Header Policy | `SubmitShare.ntime < MiningJob.ntime`. |
| `rejected` | `"coinbase-weight-exceeded"` | Coinbase & Budgets | Miner additions exceed `coinbaseWeightBudget` or total coinbase exceeds block reservation. |
| `rejected` | `"graffiti-budget-exceeded"` | Coinbase & Budgets | `len(graffiti)` exceeds `MiningJob.graffitiBudget`. |
| `rejected` | `"malformed-payout-output"` | Coinbase & Budgets | Serialized `minerVouts` buffer truncated or contains invalid `TxOut` length. |
| `rejected` | `"malformed-payout-script"` | Coinbase & Budgets | CompactSize or `scriptPubKey` encoding in `minerVouts` is invalid. |
| `rejected` | `"payout-output-size-mismatch"` | Coinbase & Budgets | Serialized `minerVouts` byte length does not match parsed `minerVoutCount` outputs. |
| `rejected` | `"reward-overclaim"` | Coinbase & Budgets | Sum of miner output values exceeds `MiningJob.unallocatedSats`. |
| `rejected` | `"script0-prohibited"` | Coinbase & Budgets | Output `scriptPubKey` has zero length (unspendable/burn). |
| `rejected` | `"scriptsig-too-long"` | Coinbase & Budgets | Candidate coinbase `scriptSig` exceeds maximum consensus length (100 bytes). |
| `rejected` | `"unallocated-funds-prohibited"` | Coinbase & Budgets | Miner claimed less than `unallocatedSats` on a server enforcing full payout allocation. |
| `rejected` | `"unexpected-miner-vouts"` | Coinbase & Budgets | `minerVoutCount == 0` but `minerVouts` buffer is non-empty. |
| `rejected` | `"consensus-invalid"` | Consensus & Upstream Relay | Candidate block fails consensus pre-validation (`checkBlock(checkPow = false)`). |
| `rejected` | `"upstream-disconnected"` | Consensus & Upstream Relay | Upstream pool connection lost while forwarding share. |
| `rejected` | `"upstream-write-failed"` | Consensus & Upstream Relay | Socket write failure while forwarding share upstream. |
