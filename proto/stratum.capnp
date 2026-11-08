# Copyright (c) 2026 The Stratum Local Authors
# SPDX-License-Identifier: BSD-2-Clause OR CC0-1.0

@0xbf812c39e2a4a701;

using Cxx = import "/capnp/c++.capnp";
$Cxx.namespace("stratum::capnp");

# ==============================================================================
# Top-Level Envelope (Single-Port Message Framing)
# ==============================================================================

struct StratumMessage {
    union {
        registerRequest       @0 :RegisterRequest;
        registerResponse      @1 :RegisterResponse;
        miningJob             @2 :MiningJob;
        submitShare           @3 :SubmitShare;
        shareResponse         @4 :ShareResponse;
        setTarget             @5 :SetTarget;
        coinbaseWeightRequest @6 :CoinbaseWeightRequest;
    }
}

# ==============================================================================
# 1. Registration (Worker Handshake & ScriptSig Partition Negotiation)
# ==============================================================================

struct RegisterRequest {
    userIdentity       @0 :Text;     # Application-defined worker or account identifier (e.g. "axe01")
    userAgent          @1 :Text;     # Client, proxy, or server software/firmware/hardware identifier (BIP 14 format recommended,
                                     # e.g. "ESP-Miner/2.15.0 (Bitaxe Gamma 801; BM1370)", "sl-router/0.1.0")
    nominalHashRate    @2 :UInt64;   # Declared physical device hashrate in Hashes/sec (0 for proxies/concentrators)
}

struct RegisterResponse {
    status             @0 :RegisterStatus;
    serverIdentity     @1 :Text;     # Logical server, pool, or proxy identifier (e.g. "ocean-primary", "farm-node-01")
    serverAgent        @2 :Text;     # Server software/version banner (BIP 14 format recommended, e.g. "sl-server/0.1.0")
    networkMagic       @3 :UInt32;   # 4-byte Bitcoin P2P message start in consensus wire order (LE: 0xD9B4BEF9 = mainnet)
    sessionExtranonce  @4 :Data;     # Unique extranonce prefix assigned per session (e.g. 1 to 4 bytes in consensus order)
    rejectReason       @5 :Text;     # Diagnostic explanation if status != accepted (empty on accept)
}

enum RegisterStatus {
    accepted           @0;           # Handshake accepted; session active
    unauthorized       @1;           # Authentication failed (miner should NOT retry with same credentials)
    rejected           @2;           # Generic or policy rejection (miner inspects rejectReason)
}

# ==============================================================================
# 2. Work Distribution (Candidate Block Template)
# ==============================================================================

struct MiningJob {
    # --- 1. Job Control & Dispatch ---
    jobId                 @0 :UInt32;      # Monotonic job sequence ID
    versionRollingMask    @1 :UInt32;      # Allowed rollable version bits (BIP 323 extra nonce; supersedes BIP 320)

    # --- 2. Candidate Coinbase Template ---
    coinbaseVersion       @2 :UInt32;      # Coinbase transaction nVersion (LE; e.g. 2)
    coinbaseSequence      @3 :UInt32;      # Coinbase input nSequence (LE; e.g. 0xFFFFFFFF, or 0xFFFFFFFE for BIP 54)
    coinbaseLockTime      @4 :UInt32;      # Coinbase transaction nLockTime (LE; e.g. 0)

    # scriptSig Template
    scriptSigHead         @5 :Data;        # Mandatory BIP 34 block height push (+ upstream/session prefix)
    templateGraffiti      @6 :Data;        # Upstream/pool graffiti tag (e.g. "/Ocean/")
    scriptSigTail         @7 :Data;        # Optional trailing scriptSig bytes (coinb2 in closed mode)

    # Outputs Template
    templateVoutCount     @8 :UInt16;      # Number of serialized TxOuts in templateVouts
    templateVouts         @9 :Data;        # Mandatory consensus outputs serialized verbatim as contiguous TxOuts
                                           # (Contains SegWit commitment: OP_RETURN 0xaa21a9ed..., pool fees, server payouts)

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
                                           # (Invariant: (len(minerExtranonce) + len(minerGraffiti) + len(minerVouts)) * 4 <= coinbaseWeightBudget)
    graffitiBudget        @20 :UInt8;      # Byte headroom available for SubmitShare.minerGraffiti (0 = disabled)
    scriptSigLen          @21 :UInt8;      # Max/exact scriptSig length (0 = dynamic open mode 2..100; >0 = exact closed mode)
}

# ==============================================================================
# 3. Share Submission (Proof-of-Work Verification)
# ==============================================================================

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
                                       # (Sum of values must be <= unallocatedSats; empty if unallocatedSats == 0)
}

# ==============================================================================
# 4. Share Feedback & Telemetry
# ==============================================================================

struct ShareResponse {
    shareId           @0 :UInt8;       # Echoes SubmitShare.shareId
    jobId             @1 :UInt32;      # Echoes SubmitShare.jobId
    status            @2 :ShareStatus;
    blockFound        @3 :Bool;        # True if share met network nBits and was relayed as a block!
    reason            @4 :Text;        # Diagnostic explanation if status != accepted (empty on accept)
}

enum ShareStatus {
    accepted          @0;              # Valid share accepted for accounting (reason is empty)
    stale             @1;              # Share references superseded chain tip or unknown/expired job (network latency)
    rejected          @2;              # Share rejected (diagnostic details provided in reason string)
}

# ==============================================================================
# 5. Difficulty Management (Vardiff)
# ==============================================================================

struct SetTarget {
    target            @0 :Data;        # Exact 32-byte difficulty boundary (LE)
}

# ==============================================================================
# 6. Coinbase Weight Request (downstream to upstream)
# ==============================================================================

struct CoinbaseWeightRequest {
    # Total coinbase WU needed to fit every output in the sender's current job,
    # including the base coinbase and everything the upstream already added.
    # Sent only when the sender had to fold or discard payout outputs.
    totalDemandWu     @0 :UInt32;
}
