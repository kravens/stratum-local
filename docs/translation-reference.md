# Stratum Local: Field Translation & Migration Reference (Informative)

This document provides a translation reference for developers implementing proxy bridges, protocol translators, and migration shims between **Stratum Local** ([BIP Stratum Local](https://git.mutatrum.com/mutatrum/bips/src/branch/stratum-local/bip-stratum-local.md)), legacy **Stratum V1** (JSON-RPC), and **Stratum V2** (SV2).

---

## 1. Architectural Model Comparison

| Protocol | Framing & Transport | Message Encoding | Template Autonomy | State Model |
| :--- | :--- | :--- | :--- | :--- |
| **Stratum V1 (SV1)** | Raw TCP stream (line-delimited `\n`) | ASCII JSON-RPC with hex strings | Closed (server controls outputs & payouts) | Stateful JSON session |
| **Stratum V2 (SV2)** | TCP with Noise protocol encryption | Custom binary frames | Modular (Standard/Extended/JDP channels) | Multi-role connection multiplexing |
| **Stratum Local** | Framed TCP (Default), UDP, or WebSockets | Cap'n Proto (Unpacked binary) | Autonomous or Delegated (governed by satoshi budget) | Single multiplexed peer session |

---

## 2. Message Mapping Overview

| Lifecycle Phase | Stratum Local Message | Stratum V1 Equivalent | Stratum V2 Equivalent |
| :--- | :--- | :--- | :--- |
| **Registration / Handshake** | `RegisterRequest` $\rightarrow$ `RegisterResponse` | `mining.subscribe` + `mining.authorize` | `SetupConnection` + `OpenStandardMiningChannel` |
| **Job Distribution** | `MiningJob` | `mining.notify` | `NewExtendedMiningJob` + `SetNewPrevHash` |
| **Difficulty Management** | `SetTarget` | `mining.set_difficulty` | `SetTarget` |
| **Share Submission** | `SubmitShare` | `mining.submit` | `SubmitSharesStandard` / `SubmitSharesExtended` |
| **Share Feedback** | `ShareResponse` | JSON-RPC result boolean / error object | `SubmitSharesSuccess` / `SubmitSharesError` |

---

## 3. Comprehensive Field Translation Reference

### 3.1 Registration & Handshake

#### `RegisterRequest` (Miner $\rightarrow$ Server)

| Stratum Local Field | Type | Stratum V1 Equivalent | Stratum V2 Equivalent | Conversion / Semantic Notes |
| :--- | :--- | :--- | :--- | :--- |
| `userIdentity` | `Text` | `params[0]` in `mining.authorize` | `OpenStandardMiningChannel.user_identity` | Worker account name or local identifier (e.g. `"axe01"`). |
| `nominalHashRate` | `UInt64` | *None* (server estimates via vardiff) | `OpenStandardMiningChannel.nominal_hash_rate` | Device hashrate in Hashes/sec (`UInt64`). Translators bridging to SV1 consume this locally to set an appropriate initial diff. |
| `userAgent` | `Text` | `params[1]` in `mining.subscribe` | `SetupConnection.vendor` | Firmware and hardware banner formatted per BIP 14 (e.g. `"ESP-Miner/2.15.0 (Bitaxe Gamma 801; BM1370)"`). |

#### `RegisterResponse` (Server $\rightarrow$ Miner)

| Stratum Local Field | Type | Stratum V1 Equivalent | Stratum V2 Equivalent | Conversion / Semantic Notes |
| :--- | :--- | :--- | :--- | :--- |
| `status` | `RegisterStatus` | JSON-RPC error response | `OpenStandardMiningChannelSuccess` / `Error` | Handshake outcome (`accepted`, `unauthorized`, `rejected`). |
| `serverAgent` | `Text` | Server response string | `SetupConnectionSuccess.flags` | Server banner (e.g. `"stratum-locald/0.1.0"`). |
| `networkMagic` | `UInt32` | *None* (out-of-band network config) | *None* | 4-byte Bitcoin P2P message start in consensus wire order (`0xD9B4BEF9` = mainnet). |
| `sessionId` | `UInt32` | `result[0][0][1]` in `mining.subscribe` | `channel_id` | Connection/session tracking identifier. |
| `initialTarget` | `Data` (32B LE) | Initial `mining.set_difficulty` | `SetTarget.max_target` | Initial difficulty target (see [Section 4.2](#42-difficulty-target-conversion) for conversion). |
| `scriptSigBody` | `Data` | `extranonce1` (hex string in `result[1]`) | `extranonce_prefix` | Unique device partition in coinbase `scriptSig`. Guarantees non-overlapping search spaces across fleet. |
| `maxScriptSigLen` | `UInt8` | *Implicit* (typically 100 bytes) | *Implicit* | Total scriptSig byte ceiling (BIP 34 standardness). Zero wire default; servers provide explicit limit (e.g. `100`). |
| `rejectReason` | `Text` | JSON-RPC error `message` | `error_code` string | Diagnostic string explaining rejection when `status != accepted`. |

---

### 3.2 Work Distribution (`MiningJob`)

Work invalidation is governed strictly by Bitcoin consensus (`prevHash`):
* **New Tip (`prevHash` changes):** When a new block is mined on the network, the companion daemon receives a new template with a different `prevHash`. The miner MUST drop its ASIC pipeline and switch immediately; older jobs referencing the prior tip are consensus-invalid and rejected with `ShareStatus.staleShare` (`"stale-prevhash"`).
* **Template Refresh (same `prevHash`):** When mempool transactions or fee distributions change within the same block height, the daemon broadcasts a refreshed template sharing the active `prevHash`. Existing jobs remain consensus-valid; miners may finish rolling nonces or transition smoothly without discarding valid work.

The legacy `cleanJobs` / `flushWork` flag has been removed.

| Stratum Local Field | Type | Stratum V1 Equivalent | Stratum V2 Equivalent | Conversion / Semantic Notes |
| :--- | :--- | :--- | :--- | :--- |
| `jobId` | `UInt64` | `params[0]` (`job_id` string) in `mining.notify` | `NewExtendedMiningJob.job_id` | Monotonic job sequence ID. Translators to SV1 convert between integer and hex string. |
| `versionRollingMask` | `UInt32` | `version_rolling.mask` in `mining.configure` | `version_rolling_allowed_bits` | Permitted version roll bits (default `0x1fffe000` for BIP 320 Overt AsicBoost). |
| `version` | `UInt32` | `params[5]` (`version` hex) in `mining.notify` | `version` | Base block header version (4 bytes, little-endian). |
| `coinbaseSequence` | `UInt32` | Sequence in `coinb2` (4 bytes LE) | Suffix sequence | Consensus `nSequence` field of the coinbase input (default `0xFFFFFFFF`). |
| `coinbaseLockTime` | `UInt32` | Locktime in `coinb2` (4 bytes LE) | Suffix locktime | Consensus `nLockTime` field of the coinbase transaction (default `0`). |
| `prevHash` | `Data` (32B LE) | `params[1]` (`prevhash` hex) in `mining.notify` | `prev_hash` (32 bytes) | Consensus wire order (LE). In SV1, pools transmit 8 32-bit big-endian words (see [Section 4.1](#41-byte-ordering-hash-reversal)). Governs consensus work invalidation. |
| `nbits` | `UInt32` | `params[6]` (`nbits` hex) in `mining.notify` | `nbits` | Network difficulty target in compact format (4 bytes, little-endian). |
| `ntime` | `UInt32` | `params[7]` (`ntime` hex) in `mining.notify` | `min_ntime` / `ntime` | Candidate block header timestamp (unix epoch seconds). |
| `height` | `UInt32` | *None* (embedded in `coinb1`) | *None* / out-of-band | Candidate block height being mined. |
| `txCount` | `UInt32` | *None* | `tx_count` (in JDP) | Total transaction count included in candidate block. |
| `feesSats` | `UInt64` | *None* | *None* | Total transaction fees in candidate block (satoshis). |
| `merklePath` | `List(Data)` | `params[4]` (`merkle_branch` hex array) | `merkle_path` | Array of 32-byte intermediate transaction hashes in internal SHA256d order. |
| `totalRewardSats` | `UInt64` | `coinbasevalue` in GBT RPC | `total_reward` | Total candidate block reward (subsidy + fees). |
| `unallocatedRewardSats` | `UInt64` | *None* (SV1 templates are closed) | *None* (SV2 JDP allocates separately) | Satoshi budget available for miner's `payoutOutputs`. If `0`, server manages payouts in `requiredOutputs`. |
| `scriptSigHead` | `Data` | Head of `coinb1` | Head of `coinbase_tx_prefix` | BIP 34 block height push + server/pool graffiti (see [Section 4.3](#43-coinbase-splitting-reconstruction)). |
| `requiredOutputs` | `List(Data)` | Tail of `coinb1` + `coinb2` outputs | Tail of prefix + suffix outputs | Mandatory consensus outputs serialized verbatim (SegWit commitment, pool fee cut, cold storage). |

---

### 3.3 Share Submission (`SubmitShare`)

| Stratum Local Field | Type | Stratum V1 Equivalent | Stratum V2 Equivalent | Conversion / Semantic Notes |
| :--- | :--- | :--- | :--- | :--- |
| `shareId` | `UInt32` | JSON-RPC `id` | `sequence_number` | Correlation ID echoed in `ShareResponse.shareId`. |
| `jobId` | `UInt64` | `params[1]` (`job_id`) in `mining.submit` | `job_id` | References `MiningJob.jobId`. |
| `nonce` | `UInt32` | `params[4]` (`nonce` hex) in `mining.submit` | `nonce` | 32-bit golden nonce discovered by ASIC (little-endian). |
| `ntime` | `UInt32` | `params[3]` (`ntime` hex) in `mining.submit` | `ntime` | Block header timestamp used (little-endian). |
| `version` | `UInt32` | `params[5]` (`version_bits` hex) in `mining.submit` | `version` | Full 32-bit header version conforming to `versionRollingMask`. |
| `scriptSigTail` | `Data` | `params[2]` (`extranonce2` hex) in `mining.submit` | `extranonce` | Miner's rolled scriptSig slice + optional miner graffiti. |
| `payoutOutputs` | `List(Data)` | *None* (closed coinbase) | *None* | Serialized Bitcoin `TxOut`s paying the miner (empty if `unallocatedRewardSats == 0`). |

---

### 3.4 Share Response (`ShareResponse`)

| Stratum Local Field | Type | Stratum V1 Equivalent | Stratum V2 Equivalent | Conversion / Semantic Notes |
| :--- | :--- | :--- | :--- | :--- |
| `shareId` | `UInt32` | JSON-RPC `id` | `sequence_number` | Echoes `SubmitShare.shareId`. |
| `jobId` | `UInt64` | *Implicit* | `job_id` | Echoes `SubmitShare.jobId`. |
| `status` | `ShareStatus` | `result: true` or error code | `SubmitSharesSuccess` / `Error` | Status enum (`accepted`, `staleShare`, etc.; see [Section 4.4](#44-share-status-mapping)). |
| `blockFound` | `Bool` | *None* (inferred if share meets net target) | *None* | `true` if share met network `nBits` and was relayed as a valid block. |
| `reason` | `Text` | JSON-RPC error `message` | `error_code` string | Diagnostic string on rejection (empty on accept). |

---

### 3.5 Difficulty Setting (`SetTarget`)

| Stratum Local Field | Type | Stratum V1 Equivalent | Stratum V2 Equivalent | Conversion / Semantic Notes |
| :--- | :--- | :--- | :--- | :--- |
| `target` | `Data` (32B LE) | `params[0]` (float) in `mining.set_difficulty` | `SetTarget.max_target` | Exact 32-byte difficulty boundary in little-endian byte order. |

---

## 4. Key Conversion Mechanics

### 4.1 Byte Ordering & Hash Reversal

A frequent source of bugs in Stratum translation shims is mismatched hash byte ordering:

* **Consensus Wire Order (Little-Endian):** Stratum Local transmits all block hashes (`prevHash`, `networkMagic`) and difficulty targets in **consensus wire order** (the exact byte order serialized inside standard Bitcoin P2P block headers).
* **Display Order (Big-Endian):** Bitcoin block explorers and RPC commands display hashes reversed (leading zeros first).
* **Legacy Stratum V1 `prevhash` Encoding:** In SV1 `mining.notify`, the 32-byte previous block hash is traditionally formatted as 8 32-bit big-endian words. A shim translating between SV1 and Stratum Local must swap the endianness of each 4-byte chunk:
  ```python
  def sv1_prevhash_to_wire(sv1_hex: str) -> bytes:
      raw = bytes.fromhex(sv1_hex)
      # SV1 packs 8 32-bit words in big-endian order
      words = [raw[i:i+4] for i in range(0, 32, 4)]
      return b"".join(w[::-1] for w in words)
  ```

---

### 4.2 Difficulty Target Conversion

Legacy Stratum V1 specifies share difficulty as a floating-point multiplier relative to Bitcoin's historic difficulty 1 target ($\text{target}_1 = \text{0x00000000ffff0000000000000000000000000000000000000000000000000000}$).

Stratum Local specifies difficulty directly as an exact **32-byte little-endian target boundary** (`SetTarget.target` and `RegisterResponse.initialTarget`), eliminating floating-point rounding divergence across hardware.

#### Converting SV1 Difficulty Float to Stratum Local 32-Byte Target:
$$\text{target}_{256} = \left\lfloor \frac{\text{0x00000000ffff0000000000000000000000000000000000000000000000000000}}{\text{difficulty}} \right\rfloor$$

```python
DIFF1_TARGET = 0x00000000FFFF0000000000000000000000000000000000000000000000000000

def diff_to_stratum_local_target(difficulty: float) -> bytes:
    target_int = int(DIFF1_TARGET / difficulty)
    return target_int.to_bytes(32, byteorder="little")
```

#### Converting Stratum Local Target to SV1 Difficulty Float:
```python
def stratum_local_target_to_diff(target_bytes: bytes) -> float:
    target_int = int.from_bytes(target_bytes, byteorder="little")
    if target_int == 0:
        return float("inf")
    return DIFF1_TARGET / target_int
```

---

### 4.3 Coinbase Splitting & Reconstruction

#### Legacy Stratum V1 Split:
In Stratum V1, the pool splits the raw coinbase transaction into two hex pieces around the extranonce fields:
$$\text{coinbase} = \text{coinb1} \,||\, \text{extranonce1} \,||\, \text{extranonce2} \,||\, \text{coinb2}$$

Where:
* `coinb1` contains the transaction version (`4 bytes`), input count (`1 byte`), null prevout (`36 bytes`), `scriptSig` varint length, and the initial `scriptSig` bytes (BIP 34 height push).
* `coinb2` contains the input sequence (`4 bytes`), output count varint, all transaction outputs (`requiredOutputs`), and the locktime (`4 bytes`).

#### Translating SV1 $\rightarrow$ Stratum Local:
When an intermediary bridge consumes an SV1 pool job and serves Stratum Local miners:
1. **`scriptSigHead` Extraction:** The bridge strips the leading 41 bytes of transaction header framing from `coinb1` plus the `scriptSig` length byte. The remaining bytes become `MiningJob.scriptSigHead`.
2. **`scriptSigBody`:** Mapped directly from SV1 `extranonce1`.
3. **`scriptSigTail`:** Mapped directly from SV1 `extranonce2`.
4. **`requiredOutputs`:** The bridge parses the serialized outputs from `coinb2` (skipping the 4-byte sequence and reading the varint output count) and places the raw output slices into `MiningJob.requiredOutputs`.
5. **Autonomy Constraint:** Because SV1 pools fix all outputs, the bridge sets `unallocatedRewardSats = 0`.

---

### 4.4 Share Status Mapping

| Stratum Local `ShareStatus` | Stratum V1 JSON-RPC | Stratum V2 Wire Code | Meaning |
| :--- | :--- | :--- | :--- |
| `accepted` (`0`) | `result: true` | `SubmitSharesSuccess` | Share satisfies worker difficulty; accepted for accounting. |
| `staleShare` (`1`) | Error `21` (`"Job not found / Stale"`) | `"stale-share"` | Candidate block header `prevHash` is superseded by a newer block tip (`"stale-prevhash"`) or expired job. |
| `duplicateShare` (`2`) | Error `22` (`"Duplicate share"`) | `"duplicate-share"` | Exact nonce and rolled slice already recorded. |
| `lowDifficulty` (`3`) | Error `23` (`"Low difficulty share"`) | `"difficulty-too-low"` | Share PoW does not satisfy worker's target. |
| `invalidCoinbase` (`4`) | Error `20` (`"Other/Unknown"`) | `"invalid-coinbase"` | Coinbase exceeds reward, fails BIP 34, or breaks consensus. |
| `invalidVersion` (`5`) | Rejection (`"Invalid version bits"`) | `"invalid-version"` | Version roll modifies bits outside `versionRollingMask`. |
| `invalidTime` (`6`) | Error `20` / Rejection | `"invalid-time"` | Header timestamp is older than template `ntime` or exceeds maximum forward skew. |
| `otherError` (`7`) | Error `20` (`"Other/Unknown"`) | Generic error string | Unspecified daemon or upstream validation failure. |
