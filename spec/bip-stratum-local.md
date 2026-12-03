```
  BIP: ?
  Layer: API/RPC
  Title: Stratum Local: Binary Local Mining Protocol
  Authors: mutatrum <mutatrum@gmail.com>
  Status: Draft
  Type: Specification
  Created: 2026-10-01
  License: BSD-2-Clause OR CC0-1.0
  Requires: 34, 141
```

## Copyright

This BIP is dual-licensed under the Open Source Initiative BSD 2-Clause License and Creative Commons CC0 1.0 Universal Public Domain Dedication.

---

## Abstract

This specification defines **Stratum Local**, a binary local mining protocol connecting home and small-scale mining hardware (such as Wi-Fi microcontrollers and home ASICs) to a personal Bitcoin Core node's multiprocess Mining IPC (`interfaces::Mining`) via a local daemon. Unpacked Cap'n Proto framing enables zero-allocation parsing in static buffers, while registration-time `sessionExtranonce` prefixes keep `MiningJob` broadcasts identical across workers. Over one TCP port, operators can lock rewards on the server (`unallocatedSats = 0`) or let miners supply custom payouts, graffiti, and version bits within server budgets; optional routers, Stratum V1 bridges, and micro-pools compose over the same wire format.

---

## Motivation

### Why Home Miners Need a Local Protocol

Home miners running a personal Bitcoin Core node alongside local hashing hardware face a mismatch with existing protocols:

* **Stratum V1 (SV1):** Uses ASCII JSON-RPC with hex-encoded strings, inflating Wi-Fi payloads and requiring heap allocation on microcontrollers. Closed templates traditionally require running pool software on the LAN and prevent custom payouts or pre-solve consensus checks.
* **Stratum V2 (SV2):** Targets untrusted WAN links between remote miners and public pools. Customizing templates via the Job Declaration Protocol (JDP) requires multiple Noise-encrypted sessions across separate ports, non-Bitcoin Curve25519 primitives, and ~96 KB `wtxid` transfers—exceeding microcontroller memory budgets when talking to a trusted node on the same LAN.

### Full Node Architecture Evolution

Modern Bitcoin Core exposes local multiprocess IPC (`interfaces::Mining` on `bitcoin-node`) as the successor to `getblocktemplate` (BIP 22/23), delegating LAN mining protocols to lightweight companion daemons (`stratum-local://` on TCP port `3332`, or `stratum-local+tls://` across untrusted networks).

### Goals

1. **Zero-Allocation Embedded Parsing:** Parse and validate messages directly in small static buffers (e.g., 2 KiB; [`embedded-profile.md`](../docs/embedded-profile.md)) via unpacked Cap'n Proto framing without `malloc`, string parsing, or hex decoding. The embedded profile assumes a hand-rolled single-segment reader and static scratch space sized for default-reserve jobs, not a full Cap'n Proto library or a 1 MiB RX buffer.
2. **Turnkey Solo & Custom Templates:** Support zero-wallet-config **server-managed payouts** (`unallocatedSats = 0`) alongside **miner-managed payouts** (`unallocatedSats > 0`), coinbase graffiti, and version rolling on a single port via explicit server budgets.
3. **Direct Mining IPC Integration:** Bridge hardware to `interfaces::Mining`, insulating firmware from node revisions, pre-validating custom coinbases (`checkBlock`), and avoiding mempool transaction transfers.
4. **Broadcast-Identical Jobs:** Assign `sessionExtranonce` prefixes at registration so every miner receives the same ~800-byte `MiningJob` frame.
5. **Transparent Composability:** Use associative `scriptSig` and output framing so optional failover routers, SV1 bridges, and micro-pools ([Section 6](#6-intermediary-proxies--chaining)) require zero firmware changes.

### Non-Goals

1. **Share Accounting & Off-Chain Settlement:** While the wire format carries coinbase outputs (`templateVouts` and `minerVouts`) that intermediaries such as micro-pools can populate, the protocol does not define share-scoring formulas (e.g., PPLNS, FPPS), credit ledgers, or custodial payouts.
2. **Multi-Protocol Suites & Custom WAN Handshakes:** Mining and template customization share one port and framing; untrusted links use standard TLS or VPN tunnels.
3. **In-Tree `bitcoind` Integration:** LAN mining servers remain external companion daemons over Mining IPC.
4. **Consensus Changes:** Introduces no soft forks, hard forks, or consensus rule changes.

---

## Conventions

The key words "MUST", "MUST NOT", "REQUIRED", "SHALL", "SHALL NOT", "SHOULD", "SHOULD NOT", "RECOMMENDED", "MAY", and "OPTIONAL" in this document are to be interpreted as described in RFC 2119.

---

## Specification

Sections 1–5 specify the minimal baseline deployment: one Bitcoin Core node (`bitcoin-node` with `-ipcbind=unix`), one local mining server listening on Direct Framed TCP (`stratum-local://`, port `3332`), and one or more miners. Everything outside Sections 1–5 (intermediary proxies in [Section 6](#6-intermediary-proxies--chaining), TLS, UDP multicast, Unix domain sockets, WebSockets, observer gateways, and SV1 bridges in [Appendix A](#appendix-a-optional-transport-bindings--uri-schemes)) is strictly optional; miner firmware speaks the exact same baseline protocol regardless of topology.

Each miner receives a unique `sessionExtranonce` prefix at registration and appends its rolling counter, keeping `MiningJob` broadcasts free of per-miner state:

```
Miner (Client)                Mining Daemon (Server)           Bitcoin Core (Node)
      |                                 |--- createNewBlock() --------->| [initial template]
      |                                 |<-- BlockTemplate -------------|
      |                                 |                               |
      |--- RegisterRequest ------------>|                               | [connect]
      |<-- RegisterResponse ------------|                               | [assign sessionExtranonce]
      |<-- SetTarget -------------------|                               | [if nominalHashRate > 0]
      |<-- MiningJob -------------------|                               | [active cached job]
      |                                 |                               |
      |    [Hash candidate header]      |                               |
      |--- SubmitShare ---------------->|                               | [hash <= target]
      |                                 |--- checkBlock(no-PoW) ------->| [if new coinbase shape]
      |                                 |--- submitSolution() --------->| [if hash <= nbits]
      |<-- ShareResponse ---------------|                               | [accepted / stale / rejected]
      |                                 |                               |
      |                                 |--- waitNext() --------------->|
      |                                 |<-- BlockTemplate -------------| [new tip or higher fees]
      |<-- MiningJob -------------------|                               | [broadcast update]
      |<-- SetTarget -------------------|                               | [if vardiff retargets]
```

### 1. Transport Framing & Wire Schema

Direct Framed TCP (`stratum-local://` on port `3332`, or TLS-encapsulated `stratum-local+tls://` on port `4332`) is the normative baseline transport for mining hardware and local servers ([Section 1.1](#11-framing-byte-order--null-semantics)). Optional transport bindings (UDP multicast, local Unix IPC, WebSockets) and canonical URI schemes are specified in [Appendix A](#appendix-a-optional-transport-bindings--uri-schemes). Static buffer sizing and zero-allocation parsing guidelines for embedded microcontrollers (e.g., ESP32 / Bitaxe) are provided in [`embedded-profile.md`](../docs/embedded-profile.md), which assumes a hand-rolled single-segment reader and static scratch space sized for default-reserve jobs rather than a full Cap'n Proto library or a 1 MiB RX buffer.

#### 1.1 Framing, Byte Order & Null Semantics

* **Direct Framed TCP (Normative Baseline):** Direct Framed TCP (`stratum-local://`, default port `3332`; TLS-encapsulated `stratum-local+tls://`, default port `4332`) is the only transport a miner MUST implement. Every message is transmitted directly as an unpacked, single-segment Cap'n Proto stream starting with the 8-byte Cap'n Proto stream header (with no additional outer length prefix):
  ```
  [4 bytes: 0x00000000 (segmentCount - 1, LE)] [4 bytes: seg0_words (UInt32 LE)] [seg0_words * 8 bytes: Segment 0]
  ```
  The total byte length of each message is `L = 8 + 8 * seg0_words`. Because every transport (TCP, TLS, Unix domain sockets, UDP multicast, and WebSocket) uses this identical framing starting at Word 0, messages remain 8-byte aligned from offset 0 with a single authoritative length field. Following an `accepted` `RegisterResponse`, the server MAY coalesce the initial `SetTarget` and active `MiningJob` frames into a single TCP write. Implementations SHOULD enable TCP keepalives (`SO_KEEPALIVE`; on embedded lwIP stacks, `TCP_KEEPIDLE = 60`, `TCP_KEEPINTVL = 10`, `TCP_KEEPCNT = 3` are RECOMMENDED).
* **Single-Segment Unpacked Stream, Blob Ordering & Frame Bound (`MAX_FRAME_SIZE`):** Every `StratumMessage` MUST be serialized as a single-segment, unpacked Cap'n Proto stream (Segment 0 only, prefixed by the 8-byte stream header `[0x00000000, seg0_words LE]`); packed serialization (`capnp::writePackedMessage`) and multi-segment tables MUST NOT be used.
  * *Frame ceiling vs. production sizing:* Protocol `MAX_FRAME_SIZE` is **1 MiB** (1,048,576 bytes), accommodating elevated coinbase reservations up to the full `4,000,000 WU` block weight ceiling. Under default `blockReservedWeight` (~8,000 WU), `MiningJob` frames are expected to stay on the order of **~1 KiB** (~800–1,000 bytes). Servers SHOULD keep ordinary jobs well below common path MTUs when UDP multicast is used ([Appendix A.1](#a1-optional-lan-broadcast-udp-multicast-stratum-localmcast)).
  * *Constrained receivers & fail-closed framing:* Constrained clients MUST NOT be required to allocate 1 MiB. They MAY enforce a smaller local receive cap `RX_MAX` and disconnect if `L > RX_MAX`, or hand-parse and stream large `Data` blobs directly from the transport. Implementations reading stream transports (Direct Framed TCP and Unix domain sockets) MUST read the 8-byte Cap'n Proto stream header first and MUST reject the frame and close the connection before reading or allocating Segment 0 if `segmentCount - 1 != 0`, `seg0_words == 0`, or `L = 8 + 8 * seg0_words` exceeds `MAX_FRAME_SIZE` (or exceeds a non-streaming client's local `RX_MAX`).
  * *Segment 0 blob ordering:* In `MiningJob`, senders MUST allocate any non-empty `scriptSigHead`, `templateGraffiti`, and `scriptSigTail` slices in Segment 0 at lower word offsets than `templateVouts` (and SHOULD allocate `merklePath` after `templateVouts`), so hand-rolled parsers can stream `templateVouts` into the coinbase `SHA-256` digest without buffering the whole frame ([Section 2.2](#candidate-preparation-pre-hashing)). Receivers MAY stream `templateVouts` during a single pass over Segment 0; senders MUST NOT place those bytes behind fields the client needs only after the digest.
* **Zero Defaults & Null Pointers:** Because Cap'n Proto XORs scalar fields with their schema defaults on the wire (`stored = value ⊕ schemaDefault`), the schema defines only zero defaults so field bytes match logical consensus values verbatim, enabling zero-copy fixed-offset reads. Senders serialize omitted or empty optional fields (`scriptSigTail`, `templateGraffiti`, `minerGraffiti`, `minerVouts`, `rejectReason`, `reason`) as 64-bit zero NULL pointers (`0x0000000000000000`). Receivers MUST treat NULL pointers and explicit zero-length `Data`/`Text` buffers identically as an empty byte slice (`[]`, length 0).
* **Byte Order & Cryptographic Digests:** All scalar integers (`UInt8`, `UInt16`, `UInt32`, `UInt64`), 80-byte block header fields (`version`, `nbits`, `ntime`, `nonce`), `prevHash` (32 bytes), and `SetTarget.target` (32 bytes) are serialized in little-endian byte order. A proof-of-work share satisfies difficulty if and only if `SHA256d(header) ≤ target`, where both values are evaluated as 256-bit little-endian unsigned integers. Variable-length `Data` fields (`scriptSig` slices, serialized `TxOut`s, and the concatenated 32-byte branch digests in `merklePath`) are transmitted in raw consensus / internal `SHA256d` byte order without byte reversal. Mandatory field presence and byte-length bounds are specified in [Appendix B.1](#b1-field-length-and-structural-bounds).

#### 1.2 Schema Evolution & Extensibility
The Cap'n Proto schema is the normative wire contract. Implementations MUST preserve all existing field ordinals, types, and union tags. Future revisions MAY add fields only by appending new ordinals with zero defaults; readers that do not know a new field MUST ignore its data word or pointer and continue processing the message. The following rules apply:

* **Unknown data words and pointers:** A reader MUST ignore extra data words beyond the fields it knows and MUST ignore unknown pointers in a struct pointer section. It MUST NOT reinterpret them as known fields.
* **Unknown union tags:** A `StratumMessage` discriminant outside the defined range MUST be ignored by clients (inbound server messages) and rejected by servers by closing the connection, because the client cannot know whether the server processed the message.
* **Optional extensions (capability flags):** Future revisions introducing optional client-to-server union tags MAY append zero-defaulted capability fields (such as `Bool` flags) to `RegisterRequest` and `RegisterResponse`. Older peers ignore unknown fields and omit them (so newer peers read them as `false` / `0`); clients MUST NOT send a new client-to-server union tag unless the server advertises support for it in `RegisterResponse`.
* **Breaking extensions:** A revision that cannot be expressed as additive fields or capability-gated union tags MUST use a new URI scheme (for example, `stratum-local2://`) and a new schema ID. `userAgent`/`serverAgent` are descriptive banners, not capability negotiation.
* **Schema identity:** The schema ID `@0xbf812c39e2a4a701` identifies this contract. Implementations SHOULD verify that a peer's encoded struct pointer does not exceed the 1 MiB frame bound before reading fields.

#### 1.3 Wire Schema

Across all transports, messages MUST be serialized as single-segment, unpacked Cap'n Proto binary streams conforming to the canonical schema below (mirrored in [`proto/stratum.capnp`](../proto/stratum.capnp)):

```capnp
# Copyright (c) 2026 The Stratum Local Authors
# SPDX-License-Identifier: BSD-2-Clause OR CC0-1.0

@0xbf812c39e2a4a701;

using Cxx = import "/capnp/c++.capnp";
$Cxx.namespace("stratum::capnp");

# Top-Level Multiplexing Envelope
struct StratumMessage {
    union {
        registerRequest       @0 :RegisterRequest;
        registerResponse      @1 :RegisterResponse;
        miningJob             @2 :MiningJob;
        submitShare           @3 :SubmitShare;
        shareResponse         @4 :ShareResponse;
        setTarget             @5 :SetTarget;
    }
}

# Registration (Section 2.1: Worker Handshake & ScriptSig Partition Negotiation)
struct RegisterRequest {
    userIdentity      @0 :Text;     # Application-defined worker or account identifier (e.g. "axe01")
    userAgent         @1 :Text;     # Client, proxy, or server software/firmware/hardware identifier (BIP 14 format recommended,
                                    # e.g. "ESP-Miner/2.15.0 (Bitaxe Gamma 801; BM1370)", "sl-router/0.1.0")
    nominalHashRate   @2 :UInt64;   # Declared physical device hashrate in Hashes/sec (0 for proxies)
}

struct RegisterResponse {
    status             @0 :RegisterStatus;
    serverIdentity     @1 :Text;     # Logical server, node, or proxy identifier (e.g. "home-node", "umbrel")
    serverAgent        @2 :Text;     # Server software/version banner (BIP 14 format recommended, e.g. "sl-server/0.1.0")
    networkMagic       @3 :UInt32;   # 4-byte Bitcoin P2P message start in consensus wire order (LE: 0xD9B4BEF9 = mainnet)
    sessionExtranonce  @4 :Data;     # Unique extranonce prefix assigned per session (e.g. 1 to 4 bytes in consensus order)
    rejectReason       @5 :Text;     # Diagnostic explanation if status != accepted (empty on accept)
}

enum RegisterStatus {
    accepted          @0;           # Handshake accepted; session active
    unauthorized      @1;           # Authentication failed (miner should NOT retry with same credentials)
    rejected          @2;           # Generic or policy rejection (miner inspects rejectReason)
}

# Candidate Job Distribution (Section 2.2)
struct MiningJob {
    # --- Job Control & Dispatch ---
    jobId                 @0 :UInt32;      # Monotonic job sequence ID
    versionRollingMask    @1 :UInt32;      # Allowed rollable version bits (BIP 323 extra nonce; supersedes BIP 320)

    # --- Candidate Coinbase Template ---
    coinbaseVersion       @2 :UInt32;      # Coinbase transaction nVersion (LE; e.g. 2)
    coinbaseSequence      @3 :UInt32;      # Coinbase input nSequence (LE; e.g. 0xFFFFFFFF, or 0xFFFFFFFE for BIP 54)
    coinbaseLockTime      @4 :UInt32;      # Coinbase transaction nLockTime (LE; e.g. 0)

    # scriptSig Template
    scriptSigHead         @5 :Data;        # Mandatory BIP 34 block height push (+ upstream/session prefix)
    templateGraffiti      @6 :Data;        # Server/node graffiti tag (e.g. "/HomeNode/")
    scriptSigTail         @7 :Data;        # Optional trailing scriptSig bytes (coinb2 in closed mode)

    # Outputs Template
    templateVoutCount     @8 :UInt16;      # Number of serialized TxOuts in templateVouts
    templateVouts         @9 :Data;        # Mandatory consensus outputs serialized verbatim as contiguous TxOuts
                                           # (Contains SegWit commitment: OP_RETURN 0xaa21a9ed..., server-configured payouts)

    # --- Merkle Root Construction ---
    merklePath            @10 :Data;       # Contiguous concatenation of 32-byte intermediate transaction hashes in internal SHA256d order
                                           # (Ordered from the sibling of the coinbase leaf upward toward the Merkle root;
                                           #  branch count is len(merklePath) / 32)

    # --- Block Header Consensus Fields (80-Byte Block Header) ---
    version               @11 :UInt32;     # Base block version (little-endian)
    prevHash              @12 :Data;       # 32-byte previous block hash in consensus wire order (LE)
    ntime                 @13 :UInt32;     # Base block header timestamp in seconds since Unix epoch (LE)
    nbits                 @14 :UInt32;     # Network difficulty target in compact format (LE)

    # --- Block Template Telemetry & Resource Budgets ---
    height                @15 :UInt32;     # Block height being mined
    totalSats             @16 :UInt64;     # Total candidate block reward in satoshis (subsidy + fees = coinbasevalue)
    unallocatedSats       @17 :UInt64;     # Remaining satoshis available for miner's minerVouts
                                           # (Invariant: unallocatedSats = totalSats - sum(templateVouts[i].nValue))
                                           # If 0: server manages payouts; miner submits no value-bearing minerVouts (0-sat OP_RETURN permitted within coinbaseWeightBudget)
                                           # If > 0: miner specifies minerVouts up to this budget
    txCount               @18 :UInt16;     # Total transactions in the candidate block, including the coinbase
    coinbaseWeightBudget  @19 :UInt32;     # Remaining BIP 141 Weight Units (WU) available for miner additions (Section 4.3)
    graffitiBudget        @20 :UInt8;      # Global byte headroom for SubmitShare.minerGraffiti (0 = disabled)
    scriptSigLen          @21 :UInt8;      # 0 = dynamic open mode (total length 2..100); 2..100 = exact closed mode
}

# Share Submission (Section 2.3)
struct SubmitShare {
    shareId           @0 :UInt8;       # Client sequence ID for ACK correlation
    jobId             @1 :UInt32;      # References MiningJob.jobId this solve was built upon
    
    # --- Solved Block Header Fields ---
    nonce             @2 :UInt32;      # Winning 32-bit nonce discovered by ASIC (0..0xFFFFFFFF)
    ntime             @3 :UInt32;      # Block timestamp in Unix epoch seconds (>= job.ntime, LE)
    version           @4 :UInt32;      # Full 32-bit candidate header version (LE) conforming to versionRollingMask

    # --- Miner's Coinbase Solution ---
    minerExtranonce   @5 :Data;        # Session prefix + ASIC rolled counter (width chosen by miner firmware)
    minerGraffiti     @6 :Data;        # Miner's optional vanity text (length <= graffitiBudget)
    minerVoutCount    @7 :UInt16;      # Number of serialized TxOuts in minerVouts (0 if minerVouts is empty)
    minerVouts        @8 :Data;        # Serialized Bitcoin TxOuts paying the miner
                                       # (Sum of values must be <= unallocatedSats; no value-bearing outputs if unallocatedSats == 0)

    # --- Submitter's Coinbase Requirement ---
    coinbaseWeightNeed @9 :UInt32;     # Total coinbase weight (WU) the submitter's intended payout set needs,
                                       # including the received base coinbase and every added output.
                                       # Restated on every submission; MUST be > 0.
    targetId          @10 :UInt8;      # Echoes SetTarget.targetId this share was mined against (0 = initial default target)
}

# Share Feedback & Telemetry (Section 2.3)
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

# Difficulty Management (Section 5: Vardiff)
struct SetTarget {
    target            @0 :Data;     # 32-byte difficulty boundary (LE)
    targetId          @1 :UInt8;    # Session-scoped target identifier (0 = implicit default; emitted SetTarget starts at 1)
}
```

---

### 2. Protocol Operations & Lifecycle

#### 2.1 Registration Handshake
1. **Client Registration Request:** Upon connecting, the client MUST transmit `RegisterRequest` with device metadata (`userIdentity`, `userAgent`, `nominalHashRate`). Physical mining devices SHOULD transmit their hardware `nominalHashRate > 0` (in Hashes/sec, H/s) as an initial difficulty hint; intermediaries and observers set `nominalHashRate = 0` ([Section 6.1](#61-intermediary-registration--targets)).
2. **Server Registration Response:** The server responds with `RegisterResponse`:
   * `status`: `RegisterStatus` code:
     - `accepted`: Handshake accepted; session active and partition assigned.
     - `unauthorized`: Authentication failed; the miner SHOULD NOT retry with the same credentials.
     - `rejected`: Generic or policy rejection; the miner inspects `rejectReason` and MUST disconnect or back off before reconnecting.
   * `serverIdentity`: Logical server, node, or proxy identifier (e.g. `"home-node"` or `"umbrel"`).
   * `serverAgent`: Server software/version banner (e.g. `"sl-server/0.1.0"`).
   * `rejectReason`: Diagnostic explanation if `status != accepted` (empty on `accepted`).
   * `sessionExtranonce`: Assigned extranonce prefix ([Section 4.2](#42-variable-length-extranonce-partitioning--high-bit-prefix-slicing)). The server MUST assign a non-empty prefix to every accepted session; when `status != accepted`, clients MUST NOT read or assume validity of `sessionExtranonce`.
   * `networkMagic`: The four Bitcoin P2P message-start bytes interpreted as a little-endian `UInt32` (e.g., wire bytes `F9 BE B4 D9` → `0xD9B4BEF9` for mainnet, `0x283F161C` for testnet4, `0x40CF030A` for signet, `0xDAB5BFFA` for regtest). Clients MUST verify that `networkMagic` matches their configured chain.
3. **Initial Target & Job Dispatch:** When `nominalHashRate > 0`, immediately following an `accepted` `RegisterResponse` the server MUST transmit an initial `SetTarget` derived from that hashrate to target 10–20 second share intervals (clamped per [Section 5](#5-share-difficulty-management-vardiff)), followed by the active cached `MiningJob` (if available) as a separate `StratumMessage` frame. Miners registering with `nominalHashRate > 0` MUST wait until both `SetTarget` and `MiningJob` have been received before hashing. Sessions registering with `nominalHashRate == 0` follow [Section 6.1](#61-intermediary-registration--targets).

##### Registration Lifecycle
The client MUST transmit `RegisterRequest` exactly once per transport connection immediately after establishing the link. Clients MUST NOT transmit `RegisterRequest` mid-session. If registration fails or the client needs to re-negotiate worker identity, credentials, or target capabilities, it MUST disconnect and establish a new session. (See [Test Vector 2](bip-stratum-local/test-vectors.md#2-registerresponse) for the canonical data packing of `status`, `sessionExtranonce`, and `networkMagic`).

##### Authentication and Authorization
Stratum Local does not carry credentials in `RegisterRequest`, nor does it authenticate the server in-band (`serverIdentity` and `networkMagic` are not MITM-proof). `userIdentity` is an application-defined label, not a secret and not proof of identity. Both client and server authentication are deployment concerns and MUST be established out of band, before or alongside the connection (cleartext `stratum-local://` assumes a trusted LAN; any link beyond a trusted LAN requires verified TLS or a VPN with no plaintext fallback; see [Security Considerations](#security-considerations)):

* **Transport-level identity:** TLS client certificates (`stratum-local+tls://`, `stratum-local+wss://`), Unix domain socket peer credentials (`SO_PEERCRED`), or a trusted reverse proxy that injects an authenticated identity.
* **Network-level policy:** Source-address allowlists, VLAN or interface binding, or WireGuard/IPsec tunnel membership for cleartext LAN deployments.
* **Application-level policy:** A server MAY map the `userIdentity` label to a pre-provisioned account after the transport has been authenticated; the mapping MUST NOT be treated as authentication on its own.

If the server cannot authenticate or authorize the session, it MUST respond with `RegisterStatus.unauthorized`, set a stable `rejectReason` (`"unauthorized"` or `"invalid-identity"`), and close the connection after the response. It MUST NOT assign a `sessionExtranonce` or send a `MiningJob` on an unauthorized session. Clients that receive `unauthorized` MUST NOT retry with the same credentials; they MUST surface the failure to the operator and back off.

##### Agent and Identity Formatting (BIP 14)
`userIdentity` and `serverIdentity` are logical, human-readable labels identifying the miner, server, or intermediary (up to 64 bytes, e.g., `"axe01"`, `"home-node"`). In line with Bitcoin P2P's `subver` convention ([BIP 14](https://github.com/bitcoin/bips/blob/master/bip-0014.mediawiki)), implementations SHOULD format `userAgent` and `serverAgent` software banners using standard slash-delimited naming (`Name/Version (Comments)`), e.g., `"ESP-Miner/2.15.0 (Bitaxe Gamma 801; BM1370)"`, `"sl-router/0.1.0"`, or `"sl-server/0.1.0"`. Receivers MUST NOT reject connections solely due to unstructured or non-conforming agent or identity strings.

#### 2.2 Job Distribution
Servers MUST construct `MiningJob` messages that do not embed per-client state. **Broadcast invariant:** All workers served the same job stream MUST receive byte-identical `MiningJob` messages. `MiningJob` carries common template consensus fields, including the optional server `templateGraffiti`. Per-worker search-space isolation is maintained entirely through the `sessionExtranonce` prefix assigned during the registration handshake.

Following the initial registration dispatch (Step 3 in [Section 2.1](#21-registration-handshake)), servers broadcast updated `MiningJob` messages whenever the chain tip advances, mempool transaction fees increase, or the active template is refreshed.

##### Work Invalidation & Job Switching Policy
Work invalidation and job switching are governed by two normative rules:

* **New Chain Tip (`prevHash` Differs):** Clients MUST abandon active work immediately when `MiningJob.prevHash` differs from the job currently being hashed. A new `prevHash` signals a new block on the network, rendering all prior work consensus-invalid. Servers MUST reject any subsequent shares referencing jobs built upon superseded `prevHash` values with `ShareStatus.stale` (`reason = "stale-prevhash"`).
* **In-Tip Template Refresh (`prevHash` Unchanged, `jobId` Increases):** When `prevHash` is unchanged but `jobId` increases, clients SHOULD switch to the new job promptly; they MAY finish the current nonce range if the hardware cannot preempt cleanly. Prior jobs referencing the active session remain consensus-valid, and servers MUST continue to accept and validate shares built on recent, unexpired jobs referencing the active chain tip.

##### Job Identity & Retention
`jobId` is a 32-bit identifier that MUST increase monotonically within one server process. To avoid reusing identifiers after a restart, servers SHOULD seed the counter from a wall-clock-derived value (e.g., Unix epoch seconds) or persist the last emitted value, and MUST NOT wrap or reuse a `jobId` while any job with that identifier remains valid. `jobId` is scoped to one server process; clients MUST NOT compare `jobId` values across sessions or upstreams.

Servers MUST retain every accepted `MiningJob` for at least `JOB_RETENTION` (RECOMMENDED: 120 seconds, or three nominal share intervals, whichever is longer) and MUST reject shares for evicted jobs with `ShareStatus.stale` (`reason = "stale-job"`). Servers MAY evict a job earlier only after rejecting all in-flight shares for it. Deduplication rules for optional UDP multicast and failover routers are specified in [Appendix A.1](#a1-optional-lan-broadcast-udp-multicast-stratum-localmcast) and [Section 6.2](#62-job-and-share-composition).

##### Timestamp Policy (ntime)
Block header timestamps are measured in seconds since Unix epoch (1970-01-01T00:00:00Z UTC) and are governed by the following normative rules:
* **Server Baseline:** Servers MUST set `MiningJob.ntime` to `max(MTP + 1 s, network-adjusted time)` in seconds when building the job - where Median Time Past (MTP) is the median timestamp of the preceding 11 blocks (BIP 113) and network-adjusted time is the node's peer-adjusted consensus clock - rather than raw `MTP + 1 s` when adjusted time is ahead. Note: Bitcoin consensus requires `block.nTime > MTP`; with discrete 1-second integer resolution, the consensus lower bound is strictly `MTP + 1 s` (not 1 hour / 3600 seconds).
* **Client Handling:** Clients MUST set `SubmitShare.ntime >= job.ntime` (in seconds) and SHOULD NOT advance `ntime` faster than elapsed wall-clock time (synthetic `ntime` rolling is discouraged; additional search space SHOULD use `minerExtranonce` and/or version bits under `versionRollingMask`). Clients without local clocks or NTP synchronization copy `job.ntime` directly into the candidate header without alteration.
* **Server Validation:** Servers MUST reject with `ShareStatus.rejected` (`reason = "time-too-old"` if `share.ntime < job.ntime`, or `reason = "time-too-new"` if `share.ntime > adjustedTime + 7200`, where 7,200 seconds (2 hours) matches Bitcoin consensus `MAX_FUTURE_BLOCK_TIME` clock drift limit).

##### Candidate Preparation (Pre-Hashing)
Prior to loading work into the hashing engine, the miner validates the job's budgets ([Section 4.3](#43-resource-budgets)) and prepares its candidate coinbase additions ([Section 3.1](#31-candidate-legacy-coinbase-miner-hashing--merkle-root-derivation)):
* **Search Space Partitioning:** Prepend the assigned `sessionExtranonce` ahead of any local rolling counter in `SubmitShare.minerExtranonce` ([Section 4.1](#41-wire-invariants)).
* **Vanity Graffiti:** Leave `minerGraffiti` empty when `graffitiBudget == 0`; otherwise attach optional vanity text within `graffitiBudget`.
* **Custom Payout Outputs:** Omit value-bearing outputs (`∑ minerVouts[j].nValue == 0`; 0-sat `OP_RETURN` outputs remain permitted within `coinbaseWeightBudget`) when `unallocatedSats == 0` (server-managed payouts); when `unallocatedSats > 0` (miner-managed payouts), verify `unallocatedSats + ∑ templateVouts[i].nValue == totalSats` and construct `minerVouts` within `unallocatedSats`.
* **Coinbase Weight Budget & Need:** Verify miner additions fit within `coinbaseWeightBudget` and compute the positive absolute `coinbaseWeightNeed` to report on `SubmitShare` ([Section 4.3](#43-resource-budgets)).

The miner then serializes the candidate legacy coinbase transaction, computes its `txid`, folds it with `merklePath` to derive the Merkle root, and loads the 80-byte block header into the hashing engine.

* **Single-Pass Streaming Preparation (Constrained Devices):** Because 32-bit `nonce` rolling plus `versionRollingMask` and wall-clock `ntime` provide $2^{48}$–$2^{56}$ hashes per second without mutating `minerExtranonce`, a constrained miner MAY hold `minerExtranonce` fixed for a job (`sessionExtranonce` in Open Mode, or padded to `scriptSigLen` in Closed Mode) and stream `templateVouts` directly into incremental `SHA-256` in a single pass over Segment 0 ([Section 1.1](#11-framing-byte-order--null-semantics)), retaining only the 80-byte candidate header and its own `SubmitShare` fields (see [`embedded-profile.md`](../docs/embedded-profile.md)).

#### 2.3 Share Submission & Server Validation
When the ASIC discovers a header meeting the session difficulty target (`SHA256d(header) ≤ target`):
1. **Share Submission:** The miner submits `SubmitShare` containing the winning header fields (`nonce`, `ntime`, `version`), the candidate coinbase components (`minerExtranonce`, `minerGraffiti`, `minerVoutCount`, `minerVouts`) committed in the Merkle root, its absolute `coinbaseWeightNeed`, and the `targetId` of the target it mined against.
2. **Server Verification:** The server verifies that:
   * `share.ntime` satisfies the timestamp policy ([Section 2.2](#timestamp-policy-ntime)) with `share.ntime >= job.ntime` and `share.ntime <= adjustedTime + 7200`.
   * Rolled version bits conform to `job.versionRollingMask` (`(version ⊕ job.version) & ~versionRollingMask == 0`).
   * If `session.sessionExtranonce` is non-empty, `share.minerExtranonce` MUST begin with `session.sessionExtranonce` (mismatches are rejected with `ShareStatus.rejected`, `reason = "invalid-extranonce-prefix"`).
   * `minerVouts` and `minerGraffiti` respect `unallocatedSats`, `graffitiBudget`, and `coinbaseWeightBudget`.
   * `share.targetId` identifies a retained target for the session (otherwise rejected with `ShareStatus.stale`, `reason = "stale-target"`, unless the share satisfies `job.nbits`), and the reconstructed coinbase → Merkle root → 80-byte block header hash satisfies `SHA256d(header) ≤ target` (clamped to the job's network target per [Section 5](#5-share-difficulty-management-vardiff)).
3. **Server Acknowledgment:** The server responds with `ShareResponse`:
   * `status`: `accepted` if valid, `stale` if superseded by chain tip or job expiration, or `rejected` if invalid.
   * `blockFound`: Set to `true` when the share meets the network target (`nbits`) and is submitted to the node (Step 4).
   * `reason`: Diagnostic explanation if `status != accepted`. When `status == accepted`, `reason` MUST be empty (`""`).
4. **Solution Relay:** When a valid share satisfies the global network target (`SHA256d(header) ≤ nbits`), the server MUST reconstruct the candidate block with the extended witness coinbase ([Section 3.2](#32-extended-witness-coinbase-assembly-server-solution-relay)), submit the solution to the node (e.g., via `submitSolution()`), and return `ShareResponse` with `blockFound = true`.

##### Consensus Pre-Validation
Servers SHOULD validate candidate coinbases against consensus (e.g., via Bitcoin Core `checkBlock(checkPow = false)`) before accepting shares that introduce a new coinbase shape, and MAY cache results so repeated shares with the same coinbase key do not re-enter the node. Wire behavior remains a single `ShareResponse` per `shareId`.

##### Pipelining and In-Flight Shares
Clients MAY pipeline share submissions asynchronously without waiting for sequential `ShareResponse` acknowledgments. Servers MUST support at least 16 concurrent unacknowledged shares in flight per session. `shareId` is an 8-bit correlation key scoped to one transport session: clients MUST NOT reuse a `shareId` while a response for it is outstanding, and therefore MUST NOT exceed 256 unacknowledged shares. Clients SHOULD limit in-flight shares to 16. If all 256 identifiers are in use, the client MUST wait for a response before submitting another share. Servers MUST emit exactly one `ShareResponse` per `SubmitShare`, echo both `shareId` and `jobId`, and correlate responses by the `(jobId, shareId)` pair.

##### Unknown or Superseded Jobs
If a client submits a share referencing an unknown `jobId`, the server MUST reject the share with `ShareStatus.stale` (`reason = "stale-job"`), alongside jobs superseded by a new chain tip `prevHash` (`reason = "stale-prevhash"`).

##### Normative Reason Strings
When `status == accepted`, `reason` MUST be empty (`""`). When `status == stale` or `status == rejected`, `reason` conveys a machine-parseable ASCII diagnostic code of at most 128 bytes. Servers MUST use the standard reason strings defined in [Appendix B.2: Standard Reason Strings](#b2-standard-reason-strings) for the conditions they describe. A server MAY emit an implementation-specific code only when no standard code applies, and such codes MUST start with `"x-"`; clients MUST treat unrecognized codes as opaque diagnostics and MUST NOT infer acceptance from them.

#### 2.4 Version Rolling & Soft-Fork Policy
`versionRollingMask` defines the only bits the client MAY change in `SubmitShare.version`. The mask is server policy. Servers SHOULD default the mask to the BIP 323 extra-nonce range (`0x1fffffe0`, bits 5..28) unless miner signaling is intended. BIP 323 replaces BIP 320; the narrower BIP 320 mask (`0x1fffe000`, bits 13..28) remains valid as an explicit policy choice for older ASIC firmware. A solo operator on their own node MAY unmask additional bits to let local hardware signal soft-fork readiness. Servers that combine hashpower from several operators SHOULD instead set signaling bits in the base `MiningJob.version` field rather than widening the mask.

Downstream clients MUST NOT alter any version bits where the corresponding bit in `versionRollingMask` is 0; servers MUST reject such shares with `ShareStatus.rejected` (`reason = "invalid-version-mask"`).

---

### 3. Coinbase Transaction & Block Assembly

#### 3.1 Candidate Legacy Coinbase (Miner Hashing & Merkle Root Derivation)
To compute the coinbase transaction ID (`hash_0 = txid`) committed to Leaf 0 of the block Merkle tree, the candidate legacy coinbase transaction is constructed as follows:

```
[4 bytes: nVersion = coinbaseVersion (LE)]
[1 byte:  vin count = 1]
  [32 bytes: prevout hash = 0x00...00]
  [4 bytes:  prevout index = 0xFFFFFFFF]
  [CompactSize: scriptSig length = len(scriptSigHead) + len(minerExtranonce) + len(templateGraffiti) + len(minerGraffiti) + len(scriptSigTail)]
    [Data:   scriptSigHead (BIP 34 height + optional upstream prefix)]
    [Data:   minerExtranonce (sessionExtranonce prefix + ASIC rolled counter)]
    [Data:   templateGraffiti (server/node graffiti tag, if any)]
    [Data:   minerGraffiti (miner vanity text; empty if graffitiBudget == 0)]
    [Data:   scriptSigTail (optional trailing bytes, empty if omitted)]
  [4 bytes:  nSequence = coinbaseSequence (LE)]
[CompactSize: vout count = minerVoutCount + templateVoutCount]
  [TxOuts:   minerVouts (Miner's payout outputs; zero-value only if unallocatedSats == 0)]
  [TxOuts:   templateVouts (SegWit commitment, server-configured payouts)]
[4 bytes: nLockTime = coinbaseLockTime (LE)]
```

Outputs in `minerVouts` and `templateVouts` are serialized as contiguous Bitcoin `TxOut` structures (`[8 bytes: nValue (UInt64 LE)] || [CompactSize: scriptPubKey length] || [scriptPubKey bytes]`) and MUST be concatenated in deterministic order:
`TxOut_total = minerVouts || templateVouts`

Placing `minerVouts` first is normative: it ensures that the server-provided witness commitment in `templateVouts` retains the highest output index in the coinbase transaction per BIP 141, and allows miners without custom payouts (`minerVoutCount = 0`) to stream `templateVouts` directly without index reassignment.

All transaction length demarcations (`vin count`, `scriptSig length`, `vout count`, and individual `TxOut.scriptPubKey length`) MUST be serialized using standard Bitcoin **CompactSize** encoding (1 byte for values `< 253`; 3 bytes LE for values up to 65,535; 5 bytes LE above 65,535).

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
    [scriptSigHead || minerExtranonce || templateGraffiti || minerGraffiti || scriptSigTail]
  [4 bytes:  nSequence = coinbaseSequence (LE)]
[CompactSize: vout count = minerVoutCount + templateVoutCount]
  [TxOuts:   minerVouts || templateVouts]
[1 byte:  witness count = 1]
  [VarInt:   witness stack items = 1]
    [32 bytes: witness reserved value (BIP 141)]
[4 bytes: nLockTime = coinbaseLockTime (LE)]
```

The server populates the BIP 141 witness reserved value directly from the node's block template (retained in its local template cache). Downstream miners only transmit `minerExtranonce`, `minerGraffiti`, `minerVoutCount`, and `minerVouts`, leaving witness assembly entirely to the server.

* **Consensus Invariant Preservation:** Because `nVersion`, `nSequence`, and `nLockTime` are hashed into the legacy transaction serialization that determines the Leaf 0 `txid` and block header `hashMerkleRoot`, the server MUST construct the final block coinbase using the exact `coinbaseVersion`, `coinbaseSequence`, and `coinbaseLockTime` values provided in the corresponding `MiningJob`. The server MUST NOT alter version, sequence, or locktime values post-solve, as any discrepancy mutates `txid` and causes the node to reject the block with `bad-txnmrklroot`. Similarly, server-side pre-validation (`checkBlock(checkPow=false)`) MUST evaluate the exact coinbase shape defined by the job so that the template cache remains valid.

Submission outcomes are handled by the server without changing the immediate `ShareResponse`, which reports only that the share met the network target:

| Node result | Server behavior |
| :--- | :--- |
| Accepted | Log the winning block and stop tracking the solution. |
| Duplicate | Treat the block as already accepted and stop tracking it; no retry. |
| Concrete rejection (for example `bad-txnmrklroot` or `bad-cb-height`) | Log the reason and debug text and stop retrying; the block is invalid. |
| Inconclusive (validation still in progress, node or transport unavailable) | Retain the solution and retry with backoff until the tip advances two blocks or a 15-second deadline expires. |

#### 3.3 SegWit Witness Commitment Verification
Under BIP 141, the coinbase transaction MUST commit to the witness root:
`witnessCommitment = SHA256d(witnessRoot || witnessReservedValue)`

The server computes this commitment from candidate mempool transactions and the node's 32-byte witness reserved value, placing the fully serialized `TxOut` into `templateVouts`:
```
scriptPubKey: OP_RETURN 0xaa21a9ed <32-byte witnessCommitment>
```
The miner includes `templateVouts` verbatim without parsing transaction witness trees.

#### 3.4 Merkle Root Derivation
The miner derives the block header Merkle root across `N = len(merklePath) / 32` branch steps by hashing the candidate legacy coinbase transaction and folding it with `merklePath`:
`hash_0 = SHA256d(legacyCoinbaseTx)`
`hash_{i+1} = SHA256d(hash_i || merklePath[i])`
`merkleRoot = hash_N`

The first 32-byte entry `merklePath[0]` is the sibling of the coinbase leaf (level 0), and subsequent entries proceed upward toward the Merkle root. The pairwise folding operation concatenates intermediate 32-byte hashes in internal SHA256d byte order without byte-swapping. The resulting `merkleRoot` is placed directly into bytes 36..67 of the 80-byte candidate block header in internal byte order.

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
   `scriptSig = scriptSigHead || minerExtranonce || templateGraffiti || minerGraffiti || scriptSigTail`
2. `scriptSigHead` MUST begin with a complete, self-contained BIP 34 height push. The remaining elements (`minerExtranonce`, `templateGraffiti`, `minerGraffiti`, and `scriptSigTail`) are concatenated as raw byte slices without requiring script push opcodes. Because Bitcoin consensus counts legacy signature operations (`CScript::GetSigOpCount(false)`) across raw coinbase `scriptSig` bytes (`0xac`/`0xad` = 4 sigop cost, `0xae`/`0xaf` = 80 sigop cost), root template servers in Open Mode SHOULD append a script push header immediately after the BIP 34 height push in `scriptSigHead` (such as `0x53 0x4c 0xff`, i.e., `OP_3` followed by `OP_PUSHDATA1 255` `"SL\xff"`, where `GetScriptOp` terminates cleanly when fewer than 255 bytes remain) so downstream extranonce counters and graffiti bytes contribute 0 sigop cost.
3. Total `scriptSig` length MUST conform to `MiningJob.scriptSigLen`. A server MUST set `scriptSigLen` to either `0` (Open Mode) or an integer in `2..100` (Closed Mode); any other value is invalid and clients MUST NOT hash the job.
   * **Open Mode (`scriptSigLen == 0`):** Total scriptSig length is dynamic and bounded by Bitcoin consensus limits ($2 \le \text{len} \le 100$ bytes). Servers enforce this ceiling when emitting `MiningJob` by bounding `graffitiBudget` with the protocol constant `MAX_MINER_EXTRANONCE_LEN = 16` (the worst-case `sessionExtranonce` plus ASIC counter width):
     `graffitiBudget ≤ max(0, 100 - len(scriptSigHead) - MAX_MINER_EXTRANONCE_LEN - len(templateGraffiti) - len(scriptSigTail))`
     `graffitiBudget` is a single global upper bound carried in the broadcast-identical `MiningJob`; it MUST NOT depend on the prefix assigned to an individual session. A miner whose actual `minerExtranonce` is shorter than 16 bytes MAY use the unused headroom for `minerGraffiti`, but it MUST still keep the final `scriptSig` within both `graffitiBudget` and the 100-byte consensus limit. Servers SHOULD NOT raise `graffitiBudget` above 32 in Open Mode unless the operator explicitly configures a larger value.
   * **Closed Mode (`scriptSigLen > 0`):** Emitted only by bridges to legacy upstreams with fixed-width coinbases ([Section 6.3](#63-legacy-stratum-v1-bridging-closed-mode)); a server attached to Bitcoin Core always uses Open Mode. In Closed Mode, `len(scriptSig)` MUST equal `job.scriptSigLen`, `graffitiBudget` MUST be 0, and `minerGraffiti` MUST be empty.
4. `minerExtranonce` MUST contain 1 to 16 bytes and MUST begin with the session's `sessionExtranonce`.

#### 4.2 Variable-Length Extranonce Partitioning & High-Bit Prefix Slicing

Miner firmware does not need the server-side allocation or slot-encoding tables below: `sessionExtranonce` is strictly opaque on the wire, receivers MUST NOT decode it, and miners simply prepend the 1–8 byte slice verbatim to their rolling counter. (More generally, no received field in Stratum Local requires bit-level decoding—every budget or parameter a client needs is transmitted explicitly.)

Servers and intermediaries partition search space across connected workers by allocating unique, prefix-free 1–8 byte `sessionExtranonce` prefixes at registration. The **High-Bit Self-Describing Slot Encoding** below is the RECOMMENDED allocation scheme (on a server with fewer than 128 sessions, every prefix is 1 byte); servers MAY use any other allocation scheme that preserves uniqueness and prefix-freedom.

##### Prefix Lifecycle, Exhaustion and Reuse
* **Uniqueness:** A server MUST NOT assign the same prefix—or one that is a prefix of another—to two live sessions.
* **Release:** A server MAY release a session's prefix when the connection closes, but MUST NOT reuse it while any `MiningJob` that could still be referenced by an in-flight share remains valid, or while a late share could pass prefix validation (RECOMMENDED quarantine: `JOB_RETENTION`, 120 seconds).
* **Exhaustion:** If no prefix can be allocated, the server MUST reject registration with `RegisterStatus.rejected` (`rejectReason = "extranonce-exhausted"`) and close the connection; it MUST NOT accept an empty or duplicate prefix.

##### Recommended High-Bit Self-Describing Slot Encoding
To allocate slot IDs dynamically without fixed-width partition constraints or pre-configured capacity ceilings, servers and intermediaries SHOULD encode slot numbers into self-describing, prefix-free High-Bit byte sequences (UTF-8 style), where the prefix length is determined by the most significant bits of the lead byte:

| Tier | Lead Bits | Encoded Length | Slot Range | Capacity | Rollable Floor (8B Base) |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **0** | `0xxxxxxx` | 1 byte | $0 \dots 127$ | 128 | 7 bytes ($2^{56}$) |
| **1** | `10xxxxxx` | 2 bytes | $128 \dots 16,511$ | 16,384 | 6 bytes ($2^{48}$) |
| **2** | `110xxxxx` | 3 bytes | $16,512 \dots 2,113,663$ | 2,097,152 | 5 bytes ($2^{40}$) |
| **3** | `1110xxxx` | 4 bytes | $2,113,664 \dots 270,549,119$ | 268,435,456 | 4 bytes ($2^{32}$) |

Lead bytes with high nibble `0xF0..0xFF` are reserved.

##### Slot Encoding Formulation
To encode a 0-based integer `slot` into High-Bit prefix bytes:

| Tier | Offset (`s`) | `byte[0]` | `byte[1]` | `byte[2]` | `byte[3]` |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **0** | `slot` | `s & 0x7F` | — | — | — |
| **1** | `slot - 128` | `0x80 \| ((s >> 8) & 0x3F)` | `s & 0xFF` | — | — |
| **2** | `slot - 16512` | `0xC0 \| ((s >> 16) & 0x1F)` | `(s >> 8) & 0xFF` | `s & 0xFF` | — |
| **3** | `slot - 2113664` | `0xE0 \| ((s >> 24) & 0x0F)` | `(s >> 16) & 0xFF` | `(s >> 8) & 0xFF` | `s & 0xFF` |

##### Prefix-Freedom and Validation
Because the lead bits (`0`, `10`, `110`, `1110`) fix the byte length, for any two distinct slot encodings $A$ and $B$, $A$ is never a prefix of $B$, so $\text{sessionExtranonce} \parallel \text{asic\_counter}$ never collides across workers regardless of counter width or leading zeros. On `SubmitShare`, the server verifies `share.minerExtranonce.starts_with(session.sessionExtranonce)` and MUST reject mismatches with `ShareStatus.rejected` (`reason = "invalid-extranonce-prefix"`). Multi-hop chaining and SV1 8-byte compatibility are covered in [Section 6](#6-intermediary-proxies--chaining), and test vectors are in [`bip-stratum-local/test-vectors.md`](bip-stratum-local/test-vectors.md#9-high-bit-extranonce-partitioning-vectors).

#### 4.3 Resource Budgets
Every `MiningJob` specifies resource budgets bounding downstream miner additions:
1. **Reward Balance (`unallocatedSats`, `UInt64`):** The server MUST ensure `unallocatedSats = totalSats - ∑ templateVouts[i].nValue`. Miners supporting custom payouts MUST parse `templateVouts` (via `templateVoutCount`), verify `unallocatedSats ≤ totalSats` and `unallocatedSats + ∑ templateVouts[i].nValue == totalSats`, and MUST NOT hash the job on mismatch. When `unallocatedSats = 0` (**server-managed payouts**, e.g., a home server paying cold storage), `minerVouts` MUST carry zero value (`∑ minerVouts[j].nValue == 0`; miners without 0-sat `OP_RETURN` additions leave `minerVoutCount = 0`). When `unallocatedSats > 0` (**miner-managed payouts**), the miner claims up to `unallocatedSats`.
2. **Coinbase Weight Budget (`coinbaseWeightBudget`, `UInt32`):** Remaining BIP 141 Weight Units (WU) for miner coinbase additions, computed as `coinbaseWeightBudget = blockReservedWeight - Weight(BlockHeader) - Weight(TxCount) - Weight(BaseCoinbaseTx)` (covering the 320 WU header and 4–12 WU `txCount` CompactSize, so the coinbase ceiling is at most `blockReservedWeight - 332 WU`). Define the CompactSize byte-length delta on the coinbase `vout` count as:
   * `compactSizeLen(n) = 1` for `n < 253`, `3` for `253 ≤ n ≤ 65,535`, and `5` for `65,536 ≤ n ≤ 2^32 - 1`;
   * `compactSizeDelta(base, added) = compactSizeLen(base + added) - compactSizeLen(base)` (e.g., `+2` bytes / `+8 WU` when `templateVoutCount < 253` and `templateVoutCount + minerVoutCount ≥ 253`).

   Miner additions MUST satisfy `(len(minerExtranonce) + len(minerGraffiti) + len(minerVouts) + compactSizeDelta(templateVoutCount, minerVoutCount)) × 4 ≤ coinbaseWeightBudget`; clients MUST NOT hash the job if exceeded rather than dropping outputs or graffiti. Servers MUST recompute exact legacy and witness coinbase weight and reject shares exceeding `coinbaseWeightBudget` or the coinbase ceiling with `ShareStatus.rejected` (`reason = "coinbase-weight-exceeded"`).
3. **Graffiti Budget (`graffitiBudget`, `UInt8`) & ScriptSig Length (`scriptSigLen`, `UInt8`):** Enforced per [Section 4.1](#41-wire-invariants) (`0` = disabled / Open Mode; `scriptSigLen = 1` is invalid).
4. **Coinbase Weight Need (`coinbaseWeightNeed`, `UInt32`):** Advisory demand signal allowing servers to size `blockReservedWeight` across active sessions without a separate stateful control message:
   * *Value:* Every `SubmitShare` MUST carry the positive absolute BIP 141 weight (in WU) of the full coinbase the submitter intends to fit—including the received base coinbase, 32-byte witness reserved value, upstream outputs, and intended miner outputs—never a delta. When a share's intended payout set fits within the current job, `coinbaseWeightNeed` equals the assembled coinbase weight: `Weight(BaseCoinbaseTx) + (len(minerExtranonce) + len(minerGraffiti) + len(minerVouts) + compactSizeDelta(templateVoutCount, minerVoutCount)) × 4` (equivalently `len(legacyCoinbaseTx) × 4 + 36 WU` with the 32-byte BIP 141 witness reserved value). When a client or intermediary needs more payout outputs on subsequent templates than fit in the current job's `coinbaseWeightBudget`, it MAY report a higher `coinbaseWeightNeed` reflecting its full intended payout set while keeping the share's actual additions within `coinbaseWeightBudget`.
   * *Server reserve sizing:* Reserve sizing is server policy. Servers supporting dynamic coinbase reservation SHOULD track the latest report from PoW-valid shares per live session (discarding on disconnect) and size `blockReservedWeight` as `max(reported need) + 332 WU`, clamped to the node floor and configured ceiling, rebuilding templates promptly on raises (or on the next scheduled build) and adopting lowers on the next scheduled build. Servers operating with a static reservation or across mixed-trust clients MAY ignore in-range `coinbaseWeightNeed` values after wire validation, or rate-limit reserve-driven rebuilds.
   * *Validation & wire errors:* A `coinbaseWeightNeed` of `0` or above `4,000,000 WU` is out of spec; servers MUST reject the frame and close the connection ([Appendix B.1](#b1-field-length-and-structural-bounds)). For in-range values, servers that act on `coinbaseWeightNeed` MUST clamp reports to their configured ceiling; all servers MUST validate the share's actual assembled coinbase against item 2 and MUST NOT compare `coinbaseWeightNeed` against `coinbaseWeightBudget` as a rejection check or reject a share solely because `coinbaseWeightNeed` exceeds the current job's `coinbaseWeightBudget` or coinbase ceiling.

---

### 5. Share Difficulty Management (Vardiff)

Share difficulty uses the 32-byte little-endian `target` boundary from [Section 1.1](#11-framing-byte-order--null-semantics) (`SHA256d(header) ≤ target`):

1. **Target Units and Network Clamp:** A `target` is a 256-bit LE unsigned integer where **smaller** means harder. `target_from_nbits(nbits)` decodes Bitcoin's compact 32-bit `nBits` representation (`mantissa × 2^(8 × (exponent - 3))`), and `difficulty_from_target(target) = diff1_target / target` where `diff1_target = 0x00000000ffff0000000000000000000000000000000000000000000000000000`. Let `networkTarget = target_from_nbits(job.nbits)` and `networkDifficulty = difficulty_from_target(networkTarget)`. On production networks (`networkDifficulty > 1`), servers MUST clamp every session target so it is never harder than the network target (`sessionTarget = max(computedTarget, networkTarget)`, i.e., `sessionDifficulty = min(computedDifficulty, networkDifficulty)`). On test networks where `networkDifficulty ≤ 1`, a server MAY enforce a configured minimum difficulty and check block solutions against `networkTarget` independently. Implementations MUST NOT compare difficulty to targets without inverting the inequality.
2. **Per-Session Vardiff & Initial Target:** When `nominalHashRate > 0`, the server MUST emit an initial `SetTarget` immediately after `accepted` `RegisterResponse` targeting 10–20 second share intervals (`nominalHashRate == 0` follows [Section 6.1](#61-intermediary-registration--targets)). Servers MAY dynamically retarget each session via `SetTarget` based on share arrival cadence (e.g., immediately before `ShareResponse`); every initial and dynamic target MUST obey rule 1. Servers SHOULD NOT target a share cadence faster than 1 share/second (i.e., target share interval ≥ 1 second) so steady-state difficulty remains above ASIC chip-level hardware difficulty floors; if a miner's hardware cannot lower difficulty below its base floor, shares emitted at that floor still satisfy any easier target and remain valid.
3. **Session-Scoped `targetId` & Retention:** Clients MUST apply a received `SetTarget` immediately across the session, decoupled from `MiningJob` updates, and MUST echo the active `targetId` in every `SubmitShare`. `targetId = 0` identifies the initial default target in force before any `SetTarget` is received (covering `nominalHashRate == 0` sessions); emitted `SetTarget` messages start at `targetId = 1` and MAY wrap (`1..255`). `targetId` is compared for equality only. Servers MUST retain unpurged targets in issue order per session, validate and credit each share against the target named by `SubmitShare.targetId` (clamped to the job's network target per rule 1), and purge older targets once a share referencing a newer `targetId` arrives. To prevent a non-compliant client from pinning an old target indefinitely, servers MAY also evict superseded targets after a local retention limit (e.g., 60 seconds). A share with an unknown, purged, or evicted `targetId` MUST be rejected with `ShareStatus.stale` (`reason = "stale-target"`), unless it satisfies the job's network target (`nbits`).

---

### 6. Intermediary Proxies & Chaining

Miner firmware does not need this section. An **intermediary** (such as a node-maintenance failover router, a Stratum V1 bridge for stock ASICs or external pools, or a friends-and-family micro-pool; see [`topologies.md`](../docs/topologies.md)) connects upstream as a Stratum Local client while serving downstream miners over the same `StratumMessage` schema:

```
Bitcoin Core ──(IPC)──> Mining Server ──(Stratum Local)──> Intermediary ──(Stratum Local)──> Miner
```

#### 6.1 Intermediary Registration & Targets
* **Zero-Hashrate Upstream Registration (`nominalHashRate == 0`):** Intermediaries with no connected miners (and passive observers) SHOULD register upstream with `nominalHashRate = 0`; an intermediary reconnecting or failing over with an active downstream fleet MAY register with the aggregate downstream `nominalHashRate > 0` to start upstream vardiff near the fleet's actual cadence. For `nominalHashRate == 0`, the upstream server MUST still assign a non-empty `sessionExtranonce`, MUST initialize and validate the session against its configured default target (RECOMMENDED: difficulty 1.0, clamped per [Section 5](#5-share-difficulty-management-vardiff) rule 1), and MAY send an initial `SetTarget` (for example, when its floor or network target differs from difficulty 1.0). A client registering with `nominalHashRate == 0` MUST NOT block waiting for an initial `SetTarget` before operating on a received `MiningJob` (using the default difficulty 1.0 target until a `SetTarget` arrives) and MUST apply any received `SetTarget` immediately.
* **Local Prefix Allocation (Decoupled from Upstream):** Each intermediary assigns every downstream session its own unique, prefix-free `sessionExtranonce` (RECOMMENDED: High-Bit slot encoding per [Section 4.2](#42-variable-length-extranonce-partitioning--high-bit-prefix-slicing), $\text{sessionExtranonce}_{\text{down}} = \text{encodeSlot}(\text{slot})$) without embedding the upstream prefix `E_up`. Because `E_up` travels in `MiningJob.scriptSigHead` ([Section 6.2](#62-job-and-share-composition)) rather than in `RegisterResponse.sessionExtranonce`, downstream miners stay connected across upstream reconnects, failover, and weighted job rotation without re-registering.
* **Share Concentration & Clamp:** The intermediary validates downstream shares against `T_down`, enforces the target ordering `T_block ≤ T_up ≤ T_down` (equivalently `D_down ≤ D_up ≤ D_block`, so every share satisfying `T_up` or `T_block` is submitted by the miner and propagates upstream), and forwards upstream only shares satisfying `T_up` (or the default target prior to the first upstream `SetTarget`), absorbing easier valid shares locally. When running local downstream vardiff, the intermediary SHOULD treat `D_up` as a one-way upper bound (ceiling) on downstream difficulty, clamping any session with `D_down > D_up` down to `D_up` without forcing easier sessions upward; this keeps the upstream share arrival rate at `D_up` invariant to `D_down` and prevents upstream/downstream vardiff oscillation even with a single downstream miner.
* **Share & Target Correlation:** An intermediary multiplexing downstream workers onto one upstream session MUST allocate and correlate its own upstream `shareId` values within the 256-share window ([Section 2.3](#23-share-submission--server-validation)), and MUST manage `targetId` independently per hop (validating downstream shares against downstream `targetId` and stamping its active upstream `targetId` on forwarded shares).

#### 6.2 Job and Share Composition
* **Downstream Jobs (`MiningJob`):** The intermediary appends its upstream extranonce prefix `E_up` to `scriptSigHead` (`scriptSigHead_down = scriptSigHead_up || E_up`), keeps upstream `templateGraffiti` (and in Open Mode (`scriptSigLen == 0`) MAY append its own tag `G_mid` within `len(G_mid) ≤ graffitiBudget_up`, setting `graffitiBudget_down ≤ graffitiBudget_up - len(G_mid)` and within the [Section 4.1](#41-wire-invariants) `scriptSig` headroom), and MAY prepend its own fee/payout `TxOut`s `V_mid` ahead of upstream outputs `V_up` (`templateVouts_down = V_mid || V_up`, keeping the BIP 141 witness commitment last). It MUST update `templateVoutCount`, `unallocatedSats`, and `coinbaseWeightBudget` (deducting `4 × len(E_up)` WU, `4 × len(G_mid)` WU, `4 × len(V_mid)` WU, and any `vout` `compactSizeDelta` per [Section 4.3](#43-resource-budgets)). `scriptSigTail` passes through unchanged.
* **Upstream Shares (`SubmitShare`):** On receipt, the intermediary verifies `minerExtranonce_down.starts_with(sessionExtranonce_down)`. On forward, it prepends `E_up` (`minerExtranonce_up = E_up || minerExtranonce_down`), prepends `G_mid` (`minerGraffiti_up = G_mid || minerGraffiti_down`), and folds its outputs (`minerVouts_up = minerVouts_down || V_mid`). Each hop therefore verifies its own `sessionExtranonce` prefix, and by associativity of concatenation, the upstream server reconstructs the exact coinbase hashed by the miner.
* **Upstream Coinbase Need & Failover:** On every forwarded share, the intermediary SHALL restate `coinbaseWeightNeed = max(reported needs on the job) + Weight(V_mid)` so the base coinbase is counted once. When a client or router reconnects or fails over to a different upstream, it MUST reset any `jobId` high-water mark before processing the new upstream's jobs.

#### 6.3 Legacy Stratum V1 Bridging (Closed Mode)
The five-part `scriptSig` layout and explicit coinbase `nVersion`/`nSequence`/`nLockTime` fields support bidirectional translation ([`translation-reference.md`](../docs/translation-reference.md)):
* **Stratum Local → SV1 miners:** Maps `sessionExtranonce` to `extranonce1` and splits the Open Mode coinbase into `coinb1`/`coinb2`.
* **SV1 pool → Stratum Local miners:** The bridge MUST emit Closed Mode jobs (`scriptSigLen` = exact pool `scriptSig` length, `graffitiBudget = 0`, `unallocatedSats = 0`). Across an 8-byte SV1 extranonce allocation, High-Bit Tier 3 encoding ([Section 4.2](#42-variable-length-extranonce-partitioning--high-bit-prefix-slicing)) consumes at most 4 bytes (268M sessions), preserving the 4-byte rolling counter floor required by stock SV1 ASIC firmware.

#### 6.4 Collocated Components
Collocated intermediaries MAY connect over Unix domain stream sockets (`stratum-local+unix://`; [Appendix A.2](#a2-optional-local-inter-process-communication-unix-domain-sockets-stratum-localunix)) to avoid loopback TCP overhead and port exposure.

---

## Rationale

### 1. Direct Framed TCP with Unpacked Serialization
Direct Framed TCP (`stratum-local://`) avoids the framing overhead of HTTP handshakes and WebSocket masks. Unpacked single-segment Cap'n Proto serialization preserves 64-bit word alignment and the Segment 0 blob order ([Section 1.1](#11-framing-byte-order--null-semantics)), enabling zero-copy static reads and single-pass `templateVouts` hashing on SRAM-constrained microcontrollers.

### 2. Cap'n Proto Encoding and Node Decoupling
Stratum Local defines its own schema (`stratum.capnp`) rather than exposing Bitcoin Core's internal `mining.capnp` directly. This decouples hardware firmware from internal node IPC revisions across Bitcoin Core releases, while avoiding the transfer of full mempool transaction vectors over mining links.

### 3. Client-Independent Jobs & High-Bit Prefix Slicing
Legacy protocols mutate an `extranonce` inside the coinbase `scriptSig` per client, altering Leaf 0 (`hash_0 = txid`) and forcing per-client Merkle recomputation and serialization on every tip update. Partitioning search spaces once at registration via `RegisterResponse.sessionExtranonce` keeps `MiningJob` messages free of per-worker state: the server serializes a template once and writes the identical bytes to every connection (or a single LAN multicast datagram; [Appendix A.1](#a1-optional-lan-broadcast-udp-multicast-stratum-localmcast)). Self-describing High-Bit prefix coding (`PrefixSlicer`) guarantees prefix-freedom without pre-configuring fixed slice widths while preserving a 4-byte rolling counter floor on 8-byte SV1 allocations.

### 4. Public Network Operation
While optimized for trusted local networks, Stratum Local MAY run over public networks (e.g., an off-site backup node) via verified TLS (`stratum-local+tls://` on port `4332`, with no plaintext fallback; [Security Considerations](#security-considerations)). Decoupling framing from transport encryption lets constrained or plaintext daemons terminate TLS at standard reverse proxies (HAProxy, stunnel, Caddy) or VPN tunnels; future revisions may define CA-free transport bindings such as single-connection BIP-324 streams.

### 5. Consensus Pre-Validation and Caching
When miner customization is permitted (`unallocatedSats > 0` or `graffitiBudget > 0`), invoking Bitcoin Core's `checkBlock(checkPow = false)` on the first share introducing a new coinbase shape and caching the result (e.g., by `(jobId, minerExtranonce, minerVouts)`, or `jobId` alone when uncustomized) rejects consensus-invalid coinbases immediately without repeated IPC round-trips.

### 6. Composable Server Chaining and Non-Custodial Fee Injection
Under BIP 141, the coinbase `wtxid` is 32 zero bytes, so modifying coinbase outputs leaves `witnessRoot` unchanged; because the coinbase sits at Leaf 0, sibling hashes in `merklePath` also remain invariant. Associative `scriptSig` and `TxOut` framing ([Section 6](#6-intermediary-proxies--chaining)) therefore lets intermediaries subdivide `sessionExtranonce` or prepend fee/payout `TxOut`s to `templateVouts` without recomputing Merkle or witness commitments.

---

## Backward Compatibility

Stratum Local is an application-layer mining protocol and introduces no consensus changes. It operates independently of existing Stratum V1 and Stratum V2 deployments. For a conceptual comparison and field mapping glossary between Stratum V1, Stratum V2, and Stratum Local, see the reference documentation (<https://git.mutatrum.com/mutatrum/stratum-local/src/branch/master/docs/translation-reference.md>).

---

## Reference Implementation

Reference mining daemon (`sl-server`) and companion intermediaries interfacing Bitcoin Core with local mining hardware: <https://git.mutatrum.com/mutatrum/stratum-local>.

### Auxiliary Files

The following auxiliary files accompany this specification:
* **Canonical Wire Schema:** [`proto/stratum.capnp`](../proto/stratum.capnp).
* **Protocol Test Vectors:** [`bip-stratum-local/test-vectors.md`](bip-stratum-local/test-vectors.md).

---

## Test Vectors

Normative wire test vectors for all protocol messages (including Cap'n Proto single-segment stream headers, root pointers, struct data words, and annotated deconstructed byte arrays), together with end-to-end coinbase assembly, Merkle root folding, 80-byte block header hashing, and High-Bit extranonce partitioning vectors, are provided in [`bip-stratum-local/test-vectors.md`](bip-stratum-local/test-vectors.md).

---

## Security Considerations

1. **Cleartext Transport, Server Authentication & No Plaintext Fallback:**
   * *Threat model & cleartext trust boundary:* Cleartext framed TCP (`stratum-local://`) and UDP Multicast (`stratum-local+mcast://`) provide neither encryption nor server authentication—`serverIdentity` and `networkMagic` are not MITM-proof—and are intended strictly for trusted, private local area networks. Whenever a miner speaks cleartext over an attacker-controlled path (a compromised LAN, or a public route subject to BGP or proxy hijacking if port `3332` is exposed to the Internet), any party terminating the TCP session can impersonate the server, feed `MiningJob`s, steal hashrate, or redirect payouts in `templateVouts`. Operators MUST NOT expose cleartext port `3332` to the public Internet.
   * *Required WAN transport & no downgrade:* Beyond a trusted LAN, an authenticated transport—TLS-encapsulated TCP (`stratum-local+tls://` on port `4332`) or an authenticated VPN tunnel—MUST be enforced. TLS clients MUST verify the server's certificate (rejecting invalid, mismatched, or unpinned certificates) and MUST NOT silently downgrade or fail over to cleartext `stratum-local://`; operators SHOULD NOT configure a cleartext backup endpoint alongside a TLS primary.
   * *Certificate pinning & future bindings:* Where TLS is deployed across public networks, implementations SHOULD prefer explicit certificate pinning or private trust anchors over ambient public WebPKI Certificate Authorities to mitigate third-party CA compromise, rogue issuance, or revocation failures. Future protocol extensions may specify native, CA-free cryptographic transport bindings (such as single-connection BIP-324 stream framing) to provide authenticated WAN encryption using Bitcoin-native public keys.
2. **Denial-of-Service & Frame Bounds:** Servers and clients MUST enforce a maximum transport frame size of 1 MiB (`MAX_FRAME_SIZE`)—or a smaller local `RX_MAX` on constrained non-streaming clients—to reject oversized or malicious frames before memory allocation. Implementations parsing Cap'n Proto frames MUST validate struct and list pointers (offset, data-word count, pointer count, and element count) against the bounds of the received segment before dereferencing them; a pointer that points outside the segment or whose list length exceeds the remaining bytes MUST terminate processing of that frame and close the connection. Pointer arithmetic on untrusted offsets without this check is a remote memory-safety defect.
3. **Consensus Block Poisoning (Miner-Supplied Additions):** When miner customization is permitted (`unallocatedSats > 0`, `graffitiBudget > 0`, or version bit rolling), downstream miners construct custom `minerVouts`, insert graffiti, or roll version bits. Malicious or misconfigured clients could submit shares that satisfy share difficulty but violate Bitcoin consensus rules (such as exceeding `unallocatedSats`, exceeding `coinbaseWeightBudget`, exceeding the template's reserved coinbase sigop cost via unpushed `OP_CHECKMULTISIG` bytes in `scriptSig` or non-push `OP_RETURN` outputs, or modifying reserved consensus version bits). Servers enforcing standard payout scripts MUST verify that `OP_RETURN` (`0x6a`) outputs contain push-only opcodes (`<= OP_16`), MUST validate legacy coinbase sigop cost (`GetLegacySigOpCount(coinbase) * 4`) against the template's reserved sigop allowance (`reason = "coinbase-sigops-exceeded"`), and mining daemons SHOULD pre-validate block templates via Bitcoin Core's non-PoW validation interface (`checkBlock(checkPow = false)`) before submitting solutions to the network.

---

## Appendix A: Optional Transport Bindings & URI Schemes

Direct Framed TCP (`stratum-local://` / `stratum-local+tls://`; [Section 1.1](#11-framing-byte-order--null-semantics)) is the only transport a miner MUST implement. This appendix specifies canonical URI schemes and optional transport bindings (UDP Multicast, Unix Domain Sockets, and Binary WebSockets), all encapsulating identical unpacked Cap'n Proto `StratumMessage` payloads.

### A.0 URI Schemes & Transport Identification

Mining endpoints and hardware configurations MUST use the following canonical URI schemes to identify transport bindings:

| URI Scheme | Transport Protocol | Default Port / Target | Description |
| :--- | :--- | :--- | :--- |
| `stratum-local://[user@]host[:port]` | Direct Framed TCP (Default) | `3332` | Cleartext framed TCP for trusted local area networks ([Section 1.1](#11-framing-byte-order--null-semantics)). |
| `stratum-local+tls://[user@]host[:port]` | Direct Framed TCP (TLS) | `4332` | TLS-encapsulated framed TCP for wide-area routing. |
| `stratum-local+mcast://group_ip[:port]` | UDP Multicast | `3332` | Optional one-way job broadcast to miners on the same LAN segment. |
| `stratum-local+unix:///path/to/socket` | Unix Domain Socket (IPC) | N/A | Stream-oriented local IPC (`SOCK_STREAM`) for collocated intermediaries, dashboards, and test harnesses. |
| `stratum-local+ws://[user@]host[:port][/path]` | Binary WebSocket | `80` | Cleartext binary WebSocket for web gateways, browser frontends, and HTTP reverse proxies. |
| `stratum-local+wss://[user@]host[:port][/path]` | Binary WebSocket (TLS) | `443` | TLS-encrypted binary WebSocket (`wss://`) with DNS host and path multiplexing. |

If the port is omitted from a network URI, the client MUST assume the default port specified in the table above. For `stratum-local+unix://`, the path specifies a filesystem socket path or Linux abstract namespace socket (e.g., `stratum-local+unix://@sl-server`).

### A.1 Optional LAN Broadcast: UDP Multicast (`stratum-local+mcast://`)

Because every worker on a template stream receives an identical `MiningJob` ([Section 2.2](#22-job-distribution)), servers MAY additionally broadcast `MiningJob` messages over UDP multicast as a single transmission to all miners on the local network segment:

* **Multicast Group:** Administratively scoped IPv4 multicast (RFC 2365, e.g., `239.255.33.32:3332`) or IPv6 site-local multicast (e.g., `ff05::3332`).
* **Datagram Framing:** Each UDP datagram encapsulates exactly one **unpacked** Cap'n Proto `StratumMessage` envelope containing a `MiningJob`. No length prefix is required as UDP preserves datagram boundaries natively. Unlike unicast stream bindings bounded at 1 MiB ([Section 1.1](#11-framing-byte-order--null-semantics)), a multicast `MiningJob` MUST fit within a single unfragmented datagram payload: up to 1,472 bytes on standard Ethernet or Wi-Fi (1,500-byte MTU minus 20-byte IPv4 and 8-byte UDP headers; 1,452 bytes for IPv6), or the operator-configured ceiling on jumbo-frame networks. Typical jobs under default `blockReservedWeight` serialize to about 800–850 bytes. If a serialized `MiningJob` exceeds the configured datagram ceiling, the server MUST skip UDP multicast for that job and rely on the concurrent unicast TCP streams.
* **Unicast Operations:** Handshake registration (`RegisterRequest` / `RegisterResponse`), share submissions (`SubmitShare`), feedback (`ShareResponse`), and difficulty adjustments (`SetTarget`) remain on the bidirectional unicast TCP connection (`stratum-local://`).
* **Dual Unicast Stream & Loss Resilience:** Because UDP multicast is unacknowledged and subject to packet loss, servers broadcasting jobs over UDP multicast MUST concurrently transmit candidate `MiningJob` messages over each connected worker's unicast TCP stream. The unicast TCP stream serves as an authoritative, reliable fallback.
* **Normative Deduplication:** Deduplication of multicast and unicast copies is scoped to one transport session and one active upstream. Within a session, a client MUST discard a multicast `MiningJob` whose `jobId ≤ activeJobId` and whose `prevHash == activePrevHash`, MUST accept and process a job with a different `prevHash` even if its `jobId` is not greater than the prior high-water mark, and MUST reset its `jobId` high-water mark whenever `prevHash` changes, the session reconnects, or an upstream fails over ([Section 2.2](#job-identity--retention)).
* **Multicast Trust Model & Security:** UDP multicast distribution operates without transport-level authentication or encryption. Any host on the same broadcast domain can inject forged `MiningJob` datagrams. Multicast distribution MUST be restricted to trusted network segments (for example, a home LAN or a dedicated mining VLAN without guest devices), and clients SHOULD verify that incoming multicast datagrams originate from the IP address of their active unicast TCP server (or use IGMPv3 Source-Specific Multicast) to prevent cross-talk when multiple servers operate on the same LAN. Servers SHOULD use a multicast TTL of 1 so broadcasts stay on the local segment.

### A.2 Optional Local Inter-Process Communication: Unix Domain Sockets (`stratum-local+unix://`)

Where intermediaries, dashboards, or test runners execute on the same host or container namespace as the server ([Section 6.4](#64-collocated-components)), implementations MAY support local inter-process communication (IPC) via Unix domain stream sockets (`AF_UNIX`, `SOCK_STREAM`) or platform equivalents (such as Windows named pipes):

* **Framing & Serialization:** Byte-stream IPC connections use the exact same unpacked single-segment Cap'n Proto `StratumMessage` stream framing specified for Direct Framed TCP ([Section 1.1](#11-framing-byte-order--null-semantics)). Senders and receivers require no translation logic or dual parsers between TCP and IPC streams.
* **Connection Lifecycle & Multiplexing:** Handshake registration (`RegisterRequest` / `RegisterResponse`), template dispatch (`MiningJob`), share submission (`SubmitShare`), feedback (`ShareResponse`), and difficulty updates (`SetTarget`) are multiplexed bidirectionally over the socket identically to a framed TCP session.
* **Access Control & Resource Efficiency:** IPC endpoints avoid loopback TCP stack overhead (checksums, window management, ephemeral port exhaustion) and SHOULD utilize standard POSIX filesystem permissions (e.g., `chmod 0660` restricted to a dedicated mining service group) or container volume boundaries to restrict socket access without requiring TLS.
* **Architectural Boundary:** Local IPC transports Stratum Local messages between local components (e.g., a router or SV1 bridge to the local mining server). It is strictly distinct from, and does not replace, Bitcoin Core's internal multiprocess Mining IPC (`interfaces::Mining`).

### A.3 Optional Web & Gateway Distribution: WebSocket Transport (`stratum-local+ws://`, `stratum-local+wss://`)

To enable native connectivity from browser applications (such as WebAssembly / WebGPU hashing engines, embedded device dashboards, and web-based telemetry monitors) and reverse proxies multiplexing endpoints via DNS and URL paths, implementations MAY support a binary WebSocket transport (RFC 6455):

* **URI Schemes & Default Ports:** `stratum-local+ws://[user@]host[:port][/path]` (cleartext, default port `80`); `stratum-local+wss://[user@]host[:port][/path]` (TLS-encrypted, default port `443`, typically terminated via reverse proxy). Custom ports (e.g., `:8080` for a dashboard gateway such as `sl-observer`) MAY be specified explicitly in the URI. Companion HTTP/JSON interfaces for dashboards are described in [`web-bindings.md`](../docs/web-bindings.md).
* **Subprotocol Negotiation:** Implementations SHOULD advertise and negotiate the WebSocket subprotocol `"stratum-local"` using the `Sec-WebSocket-Protocol` header during the HTTP upgrade handshake.
* **Framing & Serialization:** Every message MUST be transmitted as a binary WebSocket message (opcode `0x02`). Each binary frame encapsulates exactly one unpacked single-segment Cap'n Proto `StratumMessage` stream starting directly with Word 0 (the Cap'n Proto segment table header), identical to Direct Framed TCP ([Section 1.1](#11-framing-byte-order--null-semantics)).
* **Connection Lifecycle:** Handshake registration (`RegisterRequest` / `RegisterResponse`), template dispatch (`MiningJob`), difficulty adjustments (`SetTarget`), and share submissions (`SubmitShare` / `ShareResponse`) are multiplexed bidirectionally over the WebSocket connection identically to a Direct Framed TCP session.

---

## Appendix B: Wire Validation Bounds & Standard Reason Strings

### B.1 Field Length and Structural Bounds

Mandatory consensus fields (`MiningJob.scriptSigHead`, `MiningJob.templateVouts`, `MiningJob.prevHash`, and `SetTarget.target`) MUST NOT be null or empty. `MiningJob.merklePath` MAY be null or empty only for coinbase-only blocks where `txCount == 1`.

All lengths below are byte lengths, not character counts; `Text` fields MUST be valid UTF-8 and receivers MAY replace invalid sequences with U+FFFD. Senders MUST NOT exceed these bounds, and receivers MUST enforce the limits below (rejecting over-length `userIdentity` and truncating descriptive banner/diagnostic metadata) rather than allocate unbounded buffers:

| Field | Bound | Receiver Behavior on Violation |
| :--- | :--- | :--- |
| `RegisterRequest.userIdentity` (`Text`) | 0..64 bytes | Reject with `RegisterStatus.rejected` (`rejectReason = "invalid-identity"`) and close the connection. |
| `RegisterRequest.userAgent` (`Text`) | 0..128 bytes | Truncate; do not reject solely for length. |
| `RegisterResponse.serverIdentity` (`Text`) | 0..64 bytes | Truncate when displaying or storing. |
| `RegisterResponse.serverAgent` (`Text`) | 0..128 bytes | Truncate when displaying or storing. |
| `RegisterResponse.rejectReason`, `ShareResponse.reason` (`Text`) | 0..128 bytes | Truncate when displaying or storing. |
| `RegisterResponse.sessionExtranonce` (`Data`) | 1..8 bytes | Reject the `RegisterResponse` outside this range. |
| `SubmitShare.minerExtranonce` (`Data`) | 1..16 bytes | Reject the share with `reason = "invalid-extranonce-prefix"`. |
| `SubmitShare.minerGraffiti` (`Data`) | 0..255 bytes | Reject when `len > MiningJob.graffitiBudget` (`reason = "graffiti-budget-exceeded"`). |
| `MiningJob.prevHash` (`Data`) | Exactly 32 bytes | Reject the `MiningJob` if `len != 32`. |
| `SetTarget.target` (`Data`) | Exactly 32 bytes | Reject the `SetTarget` if `len != 32`. |
| `MiningJob.scriptSigHead` / `templateGraffiti` / `scriptSigTail` (`Data`) | `scriptSigHead` non-empty; combined with miner fields, total `scriptSig` MUST be 2..100 bytes | Do not hash the job. |
| `MiningJob.txCount` (`UInt16`) | 1..65,535 (covers every consensus-valid 4 MW block) | Reject the `MiningJob` if `0`. |
| `MiningJob.merklePath` (`Data`) | 0..512 bytes (0..16 × 32 bytes; exact multiple of 32) | Reject the `MiningJob`. |
| `MiningJob.templateVoutCount`, `SubmitShare.minerVoutCount` (`UInt16`) | 0..65,535 (`templateVouts` non-empty) | Reject when the serialized `TxOut` bytes do not match the declared count. |
| `SubmitShare.coinbaseWeightNeed` (`UInt32`) | 1..4,000,000 WU | Reject the frame and close the connection (out-of-spec wire value). |

`txCount` counts every transaction in the candidate block, including the coinbase at index 0. For a coinbase-only block, `txCount == 1` and `merklePath` is empty. Receivers MUST reject a `MiningJob` whose `merklePath` branch count is inconsistent with `txCount` (a tree with `txCount` leaves has `ceil(log2(txCount))` branch levels, allowing for Bitcoin's duplicate-last-hash rule).

### B.2 Standard Reason Strings

When `status == accepted`, `reason` MUST be empty (`""`). When `status == stale` or `status == rejected`, `reason` conveys a machine-parseable ASCII diagnostic code of at most 128 bytes. Servers MUST use the following strings for the conditions they describe; an implementation-specific code is permitted only when no listed code applies and MUST start with `"x-"`.

`RegisterResponse.rejectReason` uses the same rules. Servers MUST use `"unauthorized"` for failed authentication, `"invalid-identity"` for a malformed or unacceptable identity label, `"extranonce-exhausted"` when no prefix is available, `"nominal-hashrate-exceeds-pool-cap"` for the hashrate ceiling, and `"server-full"` for capacity rejection. Registration reasons are not share statuses and MUST NOT be reused as `ShareResponse.reason` values.

| Status | `reason` String | Category | Description |
| :--- | :--- | :--- | :--- |
| `stale` | `"stale-prevhash"` | Job Freshness | Job was built upon a previous block hash (`prevHash`) superseded by a newer chain tip. |
| `stale` | `"stale-job"` | Job Freshness | Job ID is unknown, evicted, or expired on the server. |
| `stale` | `"stale-target"` | Target Freshness | `SubmitShare.targetId` is unknown or has been purged after a newer target was acknowledged. |
| `rejected` | `"hashrate-exceeds-pool-cap"` | Session & Search Space | Worker hashrate abnormally exceeds configured account ceiling. |
| `rejected` | `"invalid-session"` | Session & Search Space | Share received on an unauthenticated or invalid session. |
| `rejected` | `"invalid-extranonce-prefix"` | Session & Search Space | `SubmitShare.minerExtranonce` does not start with session `sessionExtranonce`. |
| `rejected` | `"duplicate"` | Proof-of-Work | Winning header hash has already been submitted and accepted on the active tip. |
| `rejected` | `"low-difficulty"` | Proof-of-Work | Candidate header hash does not satisfy session target (`SHA256d(header) > target`). |
| `rejected` | `"pow-failure"` | Proof-of-Work | Candidate header hash fails minimum sanity cutoff difficulty. |
| `rejected` | `"invalid-version-mask"` | Header Policy | Version bits modified outside allowed `MiningJob.versionRollingMask`. |
| `rejected` | `"time-too-new"` | Header Policy | `SubmitShare.ntime > adjustedTime + 7200` (exceeds 2-hour consensus clock drift limit). |
| `rejected` | `"time-too-old"` | Header Policy | `SubmitShare.ntime < MiningJob.ntime`. |
| `rejected` | `"coinbase-weight-exceeded"` | Coinbase & Budgets | Miner additions exceed `coinbaseWeightBudget` or total coinbase exceeds the coinbase ceiling (`blockReservedWeight - 332 WU`). |
| `rejected` | `"coinbase-sigops-exceeded"` | Coinbase & Budgets | Candidate coinbase legacy sigop cost (`GetLegacySigOpCount(coinbase) * 4`) exceeds the template's reserved sigop allowance. |
| `rejected` | `"graffiti-budget-exceeded"` | Coinbase & Budgets | `len(minerGraffiti)` exceeds `MiningJob.graffitiBudget`. |
| `rejected` | `"malformed-payout-output"` | Coinbase & Budgets | Serialized `minerVouts` buffer truncated or contains invalid `TxOut` length. |
| `rejected` | `"malformed-payout-script"` | Coinbase & Budgets | CompactSize or `scriptPubKey` encoding in `minerVouts` is invalid. |
| `rejected` | `"dust-output"` | Coinbase & Budgets | Miner payout output value is below the dust threshold for its script type. |
| `rejected` | `"payout-output-size-mismatch"` | Coinbase & Budgets | Serialized `minerVouts` byte length does not match parsed `minerVoutCount` outputs. |
| `rejected` | `"reward-overclaim"` | Coinbase & Budgets | Sum of miner output values exceeds `MiningJob.unallocatedSats`. |
| `rejected` | `"script0-prohibited"` | Coinbase & Budgets | Output `scriptPubKey` has zero length (unspendable/burn). |
| `rejected` | `"invalid-scriptsig-length"` | Coinbase & Budgets | Candidate coinbase `scriptSig` length violates consensus bounds (2..100 bytes in Open Mode) or does not match `MiningJob.scriptSigLen` (Closed Mode). |
| `rejected` | `"unallocated-funds-prohibited"` | Coinbase & Budgets | Miner claimed less than `unallocatedSats` on a server enforcing full payout allocation. |
| `rejected` | `"unexpected-miner-vouts"` | Coinbase & Budgets | `minerVoutCount == 0` but `minerVouts` buffer is non-empty. |
| `rejected` | `"consensus-invalid"` | Consensus & Upstream Relay | Candidate block fails consensus pre-validation (`checkBlock(checkPow = false)`). |
| `rejected` | `"pool-rejected"` | Consensus & Upstream Relay | Upstream pool rejected the share without a more specific standard code. |
| `rejected` | `"upstream-disconnected"` | Consensus & Upstream Relay | Upstream pool connection lost while forwarding share. |
| `rejected` | `"upstream-write-failed"` | Consensus & Upstream Relay | Socket write failure while forwarding share upstream. |

