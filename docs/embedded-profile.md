# Stratum Local: Minimal Embedded Profile & Buffer Sizing (Informative)

This document provides non-normative implementation guidance for constrained microcontrollers (such as ESP32, ARM Cortex-M, and bare-metal ASIC control boards) with limited SRAM (≤ 64 KiB) and no dynamic heap allocator implementing the **Stratum Local** protocol ([BIP Stratum Local](../spec/bip-stratum-local.md)).

> **Audience:** Firmware and hardware developers implementing Stratum Local on microcontrollers or ASIC control boards. Home, pool, and farm node operators do not need this document.

---

## 1. Static Buffer Sizing Guidelines

Because Stratum Local frames are self-delimiting and bounded in size, embedded firmware can eliminate dynamic memory allocation (`malloc`) entirely in favor of static, compile-time buffers:

| Buffer | Recommended Size (constrained profile) | Profile Maximum | Description |
| :--- | :--- | :--- | :--- |
| **Receive (RX)** | **2 KiB** (`2,048 bytes`) | **16 KiB** (`16,384 bytes`) | 2 KiB holds typical production `MiningJob` messages (SegWit commitment, pool fee outputs, 12–14 Merkle branches). A device with a 2–4 KiB buffer MUST read the 4-byte length prefix first and close the connection on a larger frame; it cannot receive every legal job. A device claiming full interoperability MUST provide a 16 KiB receive buffer or stream the payload into external memory. |
| **Transmit (TX)** | **256 bytes** | **512 bytes** | Holds serialized `RegisterRequest` and `SubmitShare` payloads. |

The protocol ceiling and the recommended embedded buffer serve different purposes. `MAX_FRAME_SIZE` (16 KiB) is the largest frame a conforming peer may send; a constrained device MAY enforce a smaller local maximum, but it then relies on the server keeping jobs under that limit. Servers SHOULD keep production jobs below 4 KiB so a 4 KiB embedded profile can participate without reconnecting. A server that emits a job above the client's local limit causes the client to close and retry; this is a supported failure mode, not a protocol violation. See [BIP Section 1.1](../spec/bip-stratum-local.md#11-framing-byte-order--null-semantics) for the normative frame bound.

### Message Size Breakdown (`MiningJob`)
A canonical `MiningJob` with 12 to 14 Merkle branches and 1 to 3 required outputs serializes to approximately 790 to 850 bytes:
* **Cap'n Proto Framing & Envelope:** ~88 bytes
* **Scalar Header Fields & Job Metadata:** 64 bytes (8 words, including `coinbaseVersion`, `totalSats`, `unallocatedSats`, `coinbaseWeightBudget`, `txCount`, `templateVoutCount`, and `graffitiBudget`)
* **PrevHash:** 32 bytes
* **ScriptSigHead:** ~8 to 40 bytes (BIP 34 height push + optional banner)
* **ScriptSigTail:** 0 to ~12 bytes (optional trailing bytes, empty for typical deployments)
* **MerklePath (12–14 branches × 32 bytes + list pointers):** ~450 to 560 bytes
* **TemplateVouts (SegWit commitment + fee outputs):** ~50 to 150 bytes

A 2,048-byte receive buffer provides over 1.5× headroom above typical production block templates. A 4,096-byte buffer provides a conservative ceiling for templates with dozens of auxiliary outputs.

---

## 2. Minimal Field Set for Server-Managed Payouts (Zero Customization)

When operating with server-managed payouts (`unallocatedSats == 0`, e.g. a home server locking the reward to cold storage; [BIP Section 4.3](../spec/bip-stratum-local.md#43-resource-budgets)), an embedded microcontroller only needs the consensus and coinbase assembly fields defined in [BIP Section 3.1](../spec/bip-stratum-local.md#31-candidate-legacy-coinbase-miner-hashing--merkle-root-derivation) and [BIP Section 3.5](../spec/bip-stratum-local.md#35-candidate-80-byte-block-header-assembly) (`jobId`, `versionRollingMask`, `coinbaseVersion`, `scriptSigHead`, `scriptSigTail`, `templateGraffiti`, `coinbaseSequence`, `templateVouts`, `templateVoutCount`, `coinbaseLockTime`, `merklePath`, `version`, `prevHash`, `ntime`, `nbits`, `unallocatedSats`, `coinbaseWeightBudget`, `graffitiBudget`, and `scriptSigLen`):
* **Opaque Output Pass-Through:** `templateVouts` is concatenated directly into the legacy coinbase `vout` section (`voutCount = templateVoutCount`, `minerVoutCount = 0`; [BIP Section 3.1](../spec/bip-stratum-local.md#31-candidate-legacy-coinbase-miner-hashing--merkle-root-derivation)) without parsing individual `TxOut` records or witness stacks.
* **Ignorable Telemetry Fields:** Constrained headless clients without local displays or reward-splitting logic MAY skip `height` (already committed inside `scriptSigHead`), `totalSats`, and `txCount` without parsing.

---

## 3. Cap'n Proto Micro-Reader Outline (Informative)

> [!NOTE]
> This section is non-normative and provides an informative implementation outline for firmware developers reading unpacked messages without dynamic libraries. The authoritative wire layout is defined exclusively by the compiled schema ([`proto/stratum.capnp`](../proto/stratum.capnp)) and the official Cap'n Proto binary encoding specification.

On resource-constrained microcontrollers, an embedded client can decode unpacked `StratumMessage` frames using direct 64-bit word pointer arithmetic:

### 3.1 Frame Header, Stream Layout & Serialization Profile
A Direct Framed TCP packet begins with a 4-byte big-endian length prefix, followed by the Cap'n Proto unpacked segment table:
```
[4 bytes: Message Length L (Big-Endian UInt32)]
[4 bytes: Segment Count - 1 (UInt32 LE, 0x00000000 = 1 segment)]
[4 bytes: Segment 0 Word Count W (UInt32 LE)]
```
For single-segment messages (count = 1, odd), Segment 0 starts immediately at byte offset 8 relative to the Cap'n Proto stream payload.

* **Unpacked Flat Stream Format:** Messages are serialized as unpacked Cap'n Proto streams (single-segment stream format, e.g., `capnp::messageToFlatArray` in C++ or `msg.to_bytes()` in Python). Packed stream serialization (`capnp::writePackedMessage`) is prohibited on mining links ([BIP Section 1.1](../spec/bip-stratum-local.md#11-framing-byte-order--null-semantics)). Unpacked framing preserves 64-bit alignment and eliminates CPU-intensive bitmask compression passes.
* **Single-Segment Constraint:** Every serialized message resides in a single contiguous segment (Segment 0). Senders do not emit multi-segment stream tables. Word 0 of every serialized payload is the 8-byte Cap'n Proto stream header specifying a single segment (`seg0_words = (total_bytes / 8) - 1`).

### 3.2 Root Pointer Dereferencing
Word 0 of Segment 0 (byte offset 8) is the 64-bit root struct pointer:
* **Struct Pointer Format:**
  - Bits 0..1: `00b` (Struct pointer type)
  - Bits 2..31: Signed word offset `A`. For the root pointer, `A = 0`, pointing directly to Word 1.
  - Bits 32..47: Data section size `D` in 64-bit words.
  - Bits 48..63: Pointer section size `P` in 64-bit words.

### 3.3 Top-Level Multiplexing Envelope (`StratumMessage`)
The `StratumMessage` struct body begins at Word 1:
* **Union Tag:** The union discriminant tag is stored as a 16-bit unsigned integer at Word 1, bytes 0..1:
  - Tag `2`: `miningJob`
* **Payload Pointer:** Pointer 0 of `StratumMessage` is located at Word `1 + D` (Word 2) and references the `MiningJob` struct body.

### 3.4 Field Access and Struct Traversal
Implementers should consult the canonical schema and the normative test vectors ([BIP Test Vectors](../spec/bip-stratum-local.md#test-vectors)) as the authoritative reference for wire packing — specifically [Test Vector 2](../spec/bip-stratum-local/test-vectors.md#2-registerresponse) for `RegisterResponse` wire packing (`dataWordCount = 1`, `pointerCount = 4`) and [Test Vector 3](../spec/bip-stratum-local/test-vectors.md#3-miningjob) for `MiningJob` (`dataWordCount = 8`, `pointerCount = 6`).

An embedded decoder traverses unpacked structs using standard Cap'n Proto pointer arithmetic:
* **Scalar Fields:** Scalar fields reside in the struct's data section (e.g., `D = 8` data words / 64 bytes for `MiningJob`). Because `stratum.capnp` defines only zero defaults ([BIP Section 1.1](../spec/bip-stratum-local.md#11-framing-byte-order--null-semantics)), constrained C firmware can read little-endian integers directly from fixed byte offsets (e.g., `*(const uint32_t*)(data + offset)`) without XOR decoding passes or runtime libraries.
* **Pointer Section:** References to variable-length elements (`scriptSigHead`, `templateGraffiti`, `scriptSigTail`, `templateVouts`, `merklePath`, `prevHash`) reside in the pointer section immediately following the data words (`ptr_base = struct_word + D`). A struct pointer at word index `W` targeting offset `A` resolves to `target_word = W + 1 + A`.
* **Blob Data Lengths:** For 1-byte element list pointers (`Data`), bits 35..63 indicate the byte length `N`, enabling instant wire-level validation (such as asserting `N = 32` for `prevHash` or `N % 32 == 0` for `merklePath`) before dereferencing payload bytes.

