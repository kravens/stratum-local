# Stratum Local Wire Test Vectors

This document provides canonical, normative wire test vectors, end-to-end consensus derivations, and LEB4 search-space partitioning vectors for the **Stratum Local** protocol specification ([BIP Stratum Local](../bip-stratum-local.md)), serialized with Cap'n Proto per [`stratum.capnp`](../../proto/stratum.capnp).

## Transport Framing Specification

Each message on the wire is transmitted as:
1. **Length Prefix (4 bytes)**: Big-endian unsigned 32-bit integer indicating the exact byte length of the subsequent unpacked Cap'n Proto stream payload.
2. **Cap'n Proto Stream Serialization**: Unpacked single-segment message stream:
   - **Word 0**: Stream Header `[num_segs - 1 (32-bit LE), seg0_words (32-bit LE)]`
   - **Word 1**: Root Struct Pointer (points to `StratumMessage` struct: `data=1, ptr=1, offset=0`)
   - **Word 2**: `StratumMessage` union discriminant (16-bit LE)
   - **Word 3**: Struct Pointer pointing to the specific message payload
   - **Word 4+**: Struct data words, pointers, and blob payloads

### Discriminant Mapping (`StratumMessage`)
- `0`: `registerRequest`
- `1`: `registerResponse`
- `2`: `miningJob`
- `3`: `submitShare`
- `4`: `shareResponse`
- `5`: `setTarget`

---

## 1. RegisterRequest

- **Payload Size**: 80 bytes (10 words)
- **4-Byte BE Length Prefix**: `0x00000050` (`00000050`)
- **Total Framed Wire Size**: 84 bytes

### Full Framed Wire Hex

```hex
0000005000000000090000000000000001000100000000000000000000000000
010002000088526a740000000500000032000000050000006a00000061786530
3100000042697461786520556c74726100000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000050` | `00 00 00 50` | **Transport Frame Length Prefix** (Big-Endian `80` bytes) |
| Word  0 |   0..  7 | `0x0000000900000000` | `00 00 00 00 09 00 00 00` | **Stream Header**: Single segment, `seg0_words = 9` (0x09) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `0` (`registerRequest`) |
| Word  3 |  24.. 31 | `0x0002000100000000` | `00 00 00 00 01 00 02 00` | **StratumMessage Struct Pointer**: points to `RegisterRequest` struct (data=1, ptr=2, offset=0) |
| Word  4 |  32.. 39 | `0x000000746a528800` | `00 88 52 6a 74 00 00 00` | **RegisterRequest Data**: `nominalHashRate = 500000000000` (uint64, 500 GH/s in H/s: `0x746a528800`) |
| Word  5 |  40.. 47 | `0x0000003200000005` | `05 00 00 00 32 00 00 00` | **userIdentity Pointer**: List(1-byte, Text), offset=1 (Word 7), len=6 bytes (`"axe01\0"`) |
| Word  6 |  48.. 55 | `0x0000006a00000005` | `05 00 00 00 6a 00 00 00` | **userAgent Pointer**: List(1-byte, Text), offset=1 (Word 8), len=13 bytes (`"Bitaxe Ultra\0"`) |
| Word  7 |  56.. 63 | `0x0000003130657861` | `61 78 65 30 31 00 00 00` | **userIdentity String**: `"axe01\0"` padded to 8 bytes |
| Word  8 |  64.. 71 | `0x5520657861746942` | `42 69 74 61 78 65 20 55` | **userAgent String (part 1)**: `"Bitaxe U"` (8 bytes) |
| Word  9 |  72.. 79 | `0x000000006172746c` | `6c 74 72 61 00 00 00 00` | **userAgent String (part 2)**: `"ltra\0"` padded to 8 bytes |

---
## 2. RegisterResponse

- **Payload Size**: 72 bytes (9 words)
- **4-Byte BE Length Prefix**: `0x00000048` (`00000048`)
- **Total Framed Wire Size**: 76 bytes

### Full Framed Wire Hex

```hex
0000004800000000080000000000000001000100010000000000000000000000
0200020000001000f9beb4d90000030400000000050000003200000000000000
000000007265616479000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000048` | `00 00 00 48` | **Transport Frame Length Prefix** (Big-Endian `72` bytes) |
| Word  0 |   0..  7 | `0x0000000800000000` | `00 00 00 00 08 00 00 00` | **Stream Header**: Single segment, `seg0_words = 8` (0x08) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000001` | `01 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `1` (`registerResponse`) |
| Word  3 |  24.. 31 | `0x0002000200000000` | `00 00 00 00 02 00 02 00` | **StratumMessage Struct Pointer**: points to `RegisterResponse` struct (data=2, ptr=2, offset=0) |
| Word  4 |  32.. 39 | `0xd9b4bef900100000` | `00 00 10 00 f9 be b4 d9` | **RegisterResponse Data Word 0**: `status = 0` (accepted, bytes 0..1), `nonceBudget = 16` (byte 2), padding (byte 3), `networkMagic = 0xD9B4BEF9` (bytes 4..7) |
| Word  5 |  40.. 47 | `0x0000000004030000` | `00 00 03 04 00 00 00 00` | **RegisterResponse Data Word 1**: `workerPrefix = 0x04030000` (bytes 0..3), padding (bytes 4..7) |
| Word  6 |  48.. 55 | `0x0000003200000005` | `05 00 00 00 32 00 00 00` | **serverAgent Pointer**: List(1-byte, Text), offset=1 (Word 8), len=6 bytes (`"ready\0"`) |
| Word  7 |  56.. 63 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **rejectReason Pointer**: null pointer (omitted when status == accepted) |
| Word  8 |  64.. 71 | `0x0000007964616572` | `72 65 61 64 79 00 00 00` | **serverAgent String**: `"ready\0"` padded to 8 bytes |

---
## 3. MiningJob

- **Payload Size**: 288 bytes (36 words)
- **4-Byte BE Length Prefix**: `0x00000120` (`00000120`)
- **Total Framed Wire Size**: 292 bytes

### Full Framed Wire Hex

```hex
0000012000000000230000000000000001000100020000000000000000000000
080005006500000000e0ff1f02000000ffffffff000000000000002000f15365
978a051740d10c009a0d0100a04f9b1500000000a04f9b1500000000401f0000
200000001100000022000000110000007a010000000000000000000021000000
020200003d000000020100000320a107000000000000000000000000266a24aa
21a9ed0000000000000000000000000000000000000000000000000000000000
00000000aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
aaaaaaaabbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb
bbbbbbbbab948491071265ad552351d0ad625745668da54b0172010000000000
00000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000120` | `00 00 01 20` | **Transport Frame Length Prefix** (Big-Endian `288` bytes) |
| Word  0 |   0..  7 | `0x0000002300000000` | `00 00 00 00 23 00 00 00` | **Stream Header**: Single segment, `seg0_words = 35` (0x23) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000002` | `02 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `2` (`miningJob`) |
| Word  3 |  24.. 31 | `0x0005000800000000` | `00 00 00 00 08 00 05 00` | **StratumMessage Struct Pointer**: points to `MiningJob` struct (data=8, ptr=5, offset=0) |
| Word  4 |  32.. 39 | `0x1fffe00000000065` | `65 00 00 00 00 e0 ff 1f` | **MiningJob Data Word 0**: `jobId = 101` (bytes 0..3), `versionRollingMask = 0x1fffe000` (bytes 4..7) |
| Word  5 |  40.. 47 | `0xffffffff00000002` | `02 00 00 00 ff ff ff ff` | **MiningJob Data Word 1**: `coinbaseVersion = 2` (bytes 0..3), `coinbaseSequence = 0xFFFFFFFF` (bytes 4..7) |
| Word  6 |  48.. 55 | `0x2000000000000000` | `00 00 00 00 00 00 00 20` | **MiningJob Data Word 2**: `coinbaseLockTime = 0` (bytes 0..3), `version = 0x20000000` (bytes 4..7) |
| Word  7 |  56.. 63 | `0x17058a976553f100` | `00 f1 53 65 97 8a 05 17` | **MiningJob Data Word 3**: `ntime = 1700000000` (bytes 0..3), `nbits = 0x17058a97` (bytes 4..7) |
| Word  8 |  64.. 71 | `0x00010d9a000cd140` | `40 d1 0c 00 9a 0d 01 00` | **MiningJob Data Word 4**: `height = 840000` (bytes 0..3), `txCount = 3482` (bytes 4..5), `templateVoutCount = 1` (bytes 6..7) |
| Word  9 |  72.. 79 | `0x00000000159b4fa0` | `a0 4f 9b 15 00 00 00 00` | **MiningJob Data Word 5**: `totalSats = 362500000` (uint64, 3.625 BTC = 3.125 BTC subsidy + 0.5 BTC fees) |
| Word 10 |  80.. 87 | `0x00000000159b4fa0` | `a0 4f 9b 15 00 00 00 00` | **MiningJob Data Word 6**: `unallocatedSats = 362500000` (uint64, 3.625 BTC) |
| Word 11 |  88.. 95 | `0x0000002000001f40` | `40 1f 00 00 20 00 00 00` | **MiningJob Data Word 7**: `coinbaseWeightBudget = 8000` (bytes 0..3), `graffitiBudget = 32` (byte 4), padding (bytes 5..7) |
| Word 12 |  96..103 | `0x0000002200000011` | `11 00 00 00 22 00 00 00` | **scriptSigHead Pointer**: List(1-byte, Data, len=4), points to Word 17 |
| Word 13 | 104..111 | `0x0000017a00000011` | `11 00 00 00 7a 01 00 00` | **templateVouts Pointer**: List(1-byte, Data, len=47), points to Word 18 |
| Word 14 | 112..119 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **scriptSigTail Pointer**: null pointer (empty suffix for standard pools) |
| Word 15 | 120..127 | `0x0000020200000021` | `21 00 00 00 02 02 00 00` | **merklePath Pointer**: List(1-byte, Data, len=64), points to Word 24 (2 branches × 32 bytes) |
| Word 16 | 128..135 | `0x000001020000003d` | `3d 00 00 00 02 01 00 00` | **prevHash Pointer**: List(1-byte, Data, len=32), points to Word 32 |
| Word 17 | 136..143 | `0x0000000007a12003` | `03 20 a1 07 00 00 00 00` | **scriptSigHead Data**: `0x03 0x20 0xa1 0x07` (BIP 34 height 840000 push) |
| Word 18 | 144..151 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 0..7)**: 0 satoshis |
| Word 19 | 152..159 | `0x00eda921aa246a26` | `26 6a 24 aa 21 a9 ed 00` | **templateVouts TxOut (bytes 8..15)**: `0x26` (script len=38) + SegWit commitment header `OP_RETURN 0xaa21a9ed` |
| Word 20 | 160..167 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 16..23)**: 32-byte witness commitment bytes (part 1) |
| Word 21 | 168..175 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 24..31)**: 32-byte witness commitment bytes (part 2) |
| Word 22 | 176..183 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 32..39)**: 32-byte witness commitment bytes (part 3) |
| Word 23 | 184..191 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 40..46)**: 32-byte witness commitment bytes (part 4, padded to 8 bytes) |
| Word 24 | 192..199 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath Hash 0 (bytes 0..7)** |
| Word 25 | 200..207 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath Hash 0 (bytes 8..15)** |
| Word 26 | 208..215 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath Hash 0 (bytes 16..23)** |
| Word 27 | 216..223 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath Hash 0 (bytes 24..31)** |
| Word 28 | 224..231 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath Hash 1 (bytes 0..7)** |
| Word 29 | 232..239 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath Hash 1 (bytes 8..15)** |
| Word 30 | 240..247 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath Hash 1 (bytes 16..23)** |
| Word 31 | 248..255 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath Hash 1 (bytes 24..31)** |
| Word 32 | 256..263 | `0xad651207918494ab` | `ab 94 84 91 07 12 65 ad` | **prevHash Data (bytes 0..7)** |
| Word 33 | 264..271 | `0x455762add0512355` | `55 23 51 d0 ad 62 57 45` | **prevHash Data (bytes 8..15)** |
| Word 34 | 272..279 | `0x000172014ba58d66` | `66 8d a5 4b 01 72 01 00` | **prevHash Data (bytes 16..23)** |
| Word 35 | 280..287 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **prevHash Data (bytes 24..31)**: trailing zeros in consensus order |

---
## 4. SubmitShare (Delegated Mode - Empty minerVouts and graffiti)

- **Payload Size**: 72 bytes (9 words)
- **4-Byte BE Length Prefix**: `0x00000048` (`00000048`)
- **Total Framed Wire Size**: 76 bytes

### Full Framed Wire Hex

```hex
0000004800000000080000000000000001000100030000000000000000000000
030002005300000065000000785634120af15365002000200102030400000000
000000000000000000000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000048` | `00 00 00 48` | **Transport Frame Length Prefix** (Big-Endian `72` bytes) |
| Word  0 |   0..  7 | `0x0000000800000000` | `00 00 00 00 08 00 00 00` | **Stream Header**: Single segment, `seg0_words = 8` (0x08) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000003` | `03 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `3` (`submitShare`) |
| Word  3 |  24.. 31 | `0x0002000300000000` | `00 00 00 00 03 00 02 00` | **StratumMessage Struct Pointer**: points to `SubmitShare` struct (data=3, ptr=2, offset=0) |
| Word  4 |  32.. 39 | `0x0000006500000053` | `53 00 00 00 65 00 00 00` | **SubmitShare Data Word 0**: `shareId = 83` (uint8, byte 0), padding (byte 1), `minerVoutCount = 0` (uint16, bytes 2..3), `jobId = 101` (uint32, bytes 4..7) |
| Word  5 |  40.. 47 | `0x6553f10a12345678` | `78 56 34 12 0a f1 53 65` | **SubmitShare Data Word 1**: `nonce = 0x12345678` (bytes 0..3), `ntime = 1700000010` (bytes 4..7) |
| Word  6 |  48.. 55 | `0x0403020120002000` | `00 20 00 20 01 02 03 04` | **SubmitShare Data Word 2**: `version = 0x20002000` (bytes 0..3), `workerNonce = 0x04030201` (bytes 4..7, `01 02 03 04` LE) |
| Word  7 |  56.. 63 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **graffiti Pointer**: null pointer (empty when graffiti omitted) |
| Word  8 |  64.. 71 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **minerVouts Pointer**: null pointer (omitted when `minerVoutCount == 0`) |

---
## 5. SubmitShare (Decentralized / Solo Mode - With minerVouts and graffiti)

- **Payload Size**: 120 bytes (15 words)
- **4-Byte BE Length Prefix**: `0x00000078` (`00000078`)
- **Total Framed Wire Size**: 124 bytes

### Full Framed Wire Hex

```hex
00000078000000000e0000000000000001000100030000000000000000000000
030002005400010065000000795634120af15365002000200102030405000000
2a00000005000000120100006178653031000000a04f9b15000000001976a914
111111111111111111111111111111111111111188ac000000000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000078` | `00 00 00 78` | **Transport Frame Length Prefix** (Big-Endian `120` bytes) |
| Word  0 |   0..  7 | `0x0000000e00000000` | `00 00 00 00 0e 00 00 00` | **Stream Header**: Single segment, `seg0_words = 14` (0x0e) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000003` | `03 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `3` (`submitShare`) |
| Word  3 |  24.. 31 | `0x0002000300000000` | `00 00 00 00 03 00 02 00` | **StratumMessage Struct Pointer**: points to `SubmitShare` struct (data=3, ptr=2, offset=0) |
| Word  4 |  32.. 39 | `0x0000006500010054` | `54 00 01 00 65 00 00 00` | **SubmitShare Data Word 0**: `shareId = 84` (uint8, byte 0), padding (byte 1), `minerVoutCount = 1` (uint16, bytes 2..3), `jobId = 101` (uint32, bytes 4..7) |
| Word  5 |  40.. 47 | `0x6553f10a12345679` | `79 56 34 12 0a f1 53 65` | **SubmitShare Data Word 1**: `nonce = 0x12345679` (bytes 0..3), `ntime = 1700000010` (bytes 4..7) |
| Word  6 |  48.. 55 | `0x0403020120002000` | `00 20 00 20 01 02 03 04` | **SubmitShare Data Word 2**: `version = 0x20002000` (bytes 0..3), `workerNonce = 0x04030201` (bytes 4..7, `01 02 03 04` LE) |
| Word  7 |  56.. 63 | `0x0000002a00000005` | `05 00 00 00 2a 00 00 00` | **graffiti Pointer**: List(1-byte, Data, len=5), offset=1 (Word 9) |
| Word  8 |  64.. 71 | `0x0000011200000005` | `05 00 00 00 12 01 00 00` | **minerVouts Pointer**: List(1-byte, Data, len=34), offset=1 (Word 10) |
| Word  9 |  72.. 79 | `0x0000003130657861` | `61 78 65 30 31 00 00 00` | **graffiti Data**: `"axe01"` (`0x61 0x78 0x65 0x30 0x31`) padded to 8 bytes |
| Word 10 |  80.. 87 | `0x00000000159b4fa0` | `a0 4f 9b 15 00 00 00 00` | **minerVouts TxOut (bytes 0..7)**: `362500000 sats` (3.625 BTC = 3.125 BTC subsidy + 0.5 BTC fees, `0x159b4fa0` in LE) |
| Word 11 |  88.. 95 | `0x1111111114a97619` | `19 76 a9 14 11 11 11 11` | **minerVouts TxOut (bytes 8..15)**: `0x19` (script len=25) + `0x76a914` (OP_DUP OP_HASH160 20B) |
| Word 12 |  96..103 | `0x1111111111111111` | `11 11 11 11 11 11 11 11` | **minerVouts TxOut (bytes 16..23)**: 20-byte pubkey hash bytes |
| Word 13 | 104..111 | `0x1111111111111111` | `11 11 11 11 11 11 11 11` | **minerVouts TxOut (bytes 24..31)**: 20-byte pubkey hash bytes |
| Word 14 | 112..119 | `0x000000000000ac88` | `88 ac 00 00 00 00 00 00` | **minerVouts TxOut (bytes 32..33)**: `0x88ac` (OP_EQUALVERIFY OP_CHECKSIG) padded with zeroes |

---
## 6. ShareResponse

- **Payload Size**: 56 bytes (7 words)
- **4-Byte BE Length Prefix**: `0x00000038` (`00000038`)
- **Total Framed Wire Size**: 60 bytes

### Full Framed Wire Hex

```hex
0000003800000000060000000000000001000100040000000000000000000000
010001005400000065000000010000003200000076616c6964000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000038` | `00 00 00 38` | **Transport Frame Length Prefix** (Big-Endian `56` bytes) |
| Word  0 |   0..  7 | `0x0000000600000000` | `00 00 00 00 06 00 00 00` | **Stream Header**: Single segment, `seg0_words = 6` (0x06) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000004` | `04 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `4` (`shareResponse`) |
| Word  3 |  24.. 31 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **StratumMessage Struct Pointer**: points to `ShareResponse` struct (data=1, ptr=1, offset=0) |
| Word  4 |  32.. 39 | `0x0000006500000054` | `54 00 00 00 65 00 00 00` | **ShareResponse Data Word 0**: `shareId = 84` (byte 0), `blockFound = 0` (byte 1, bit 0), `status = 0` (accepted, bytes 2..3), `jobId = 101` (bytes 4..7) |
| Word  5 |  40.. 47 | `0x0000003200000001` | `01 00 00 00 32 00 00 00` | **reason Pointer**: List(1-byte, Text), offset=0 (Word 6), len=6 bytes (`"valid\0"`) |
| Word  6 |  48.. 55 | `0x00000064696c6176` | `76 61 6c 69 64 00 00 00` | **reason String**: `"valid\0"` padded to 8 bytes |

---
## 7. SetTarget

- **Payload Size**: 72 bytes (9 words)
- **4-Byte BE Length Prefix**: `0x00000048` (`00000048`)
- **Total Framed Wire Size**: 76 bytes

### Full Framed Wire Hex

```hex
0000004800000000080000000000000001000100050000000000000000000000
0000010001000000020100000000000000000000000000000000000000000000
000000000000000000000100
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000048` | `00 00 00 48` | **Transport Frame Length Prefix** (Big-Endian `72` bytes) |
| Word  0 |   0..  7 | `0x0000000800000000` | `00 00 00 00 08 00 00 00` | **Stream Header**: Single segment, `seg0_words = 8` (0x08) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000005` | `05 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `5` (`setTarget`) |
| Word  3 |  24.. 31 | `0x0001000000000000` | `00 00 00 00 00 00 01 00` | **StratumMessage Struct Pointer**: points to `SetTarget` struct (data=0, ptr=1, offset=0) |
| Word  4 |  32.. 39 | `0x0000010200000001` | `01 00 00 00 02 01 00 00` | **target Pointer**: List(1-byte, Data, len=32), offset=0 (Word 5) |
| Word  5 |  40.. 47 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **target Data (bytes 0..7)** |
| Word  6 |  48.. 55 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **target Data (bytes 8..15)** |
| Word  7 |  56.. 63 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **target Data (bytes 16..23)** |
| Word  8 |  64.. 71 | `0x0001000000000000` | `00 00 00 00 00 00 01 00` | **target Data (bytes 24..31)**: byte 30 = `0x01` |

---
## 8. End-to-End Coinbase, Merkle Root & Block Header Derivation

This section provides end-to-end cryptographic test vectors combining the session parameters from **Test Vector 2 (`RegisterResponse`)**, the template parameters from **Test Vector 3 (`MiningJob`)**, and the solved share parameters from **Test Vector 4 (Delegated Mode)** and **Test Vector 5 (Autonomous / Solo Mode)**.

### Common Session & Template Inputs
- **`coinbaseVersion` (4 bytes LE, from TV3)**: `02000000` (`2`)
- **`scriptSigHead` (4 bytes, from TV3)**: `0320a107` (BIP 34 height `840000`)
- **`workerPrefix` (4 bytes LE, from TV2)**: `00000304` (`0x04030000`, `nonceBudget = 16`)
- **`workerNonce` (4 bytes LE, from TV4 / TV5)**: `01020304` (`0x04030201` = `workerPrefix | 0x0201`)
- **`scriptSigTail` (0 bytes, from TV3)**: empty
- **`coinbaseSequence` (4 bytes LE, from TV3)**: `ffffffff` (`0xFFFFFFFF`)
- **`coinbaseLockTime` (4 bytes LE, from TV3)**: `00000000` (`0`)
- **`templateVouts` (47 bytes, `templateVoutCount = 1`, from TV3)**:
  `0000000000000000266a24aa21a9ed0000000000000000000000000000000000000000000000000000000000000000`
- **`merklePath[0]` (32 bytes, from TV3)**: `aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa`
- **`merklePath[1]` (32 bytes, from TV3)**: `bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb`
- **Rolled `version` (4 bytes LE, from TV4 / TV5)**: `00200020` (`0x20002000`)
- **`prevHash` (32 bytes LE, from TV3)**: `ab948491071265ad552351d0ad625745668da54b017201000000000000000000`
- **`ntime` (4 bytes LE, from TV4 / TV5)**: `0af15365` (`1700000010` = `0x6553f10a`)
- **`nbits` (4 bytes LE, from TV3)**: `978a0517` (`0x17058a97`)

---

### 8.1 Delegated Mode Derivation (TV2 + TV3 + TV4, Empty `graffiti` and `minerVouts`)

When `graffiti` is omitted, `minerVouts` is empty (`minerVoutCount = 0`, `voutCount = 0 + 1 = 1`), and `nonce = 0x12345678` (`78563412` LE):

Assembled `scriptSig` (8 bytes, `0x08`):
$$\text{scriptSig} = \text{scriptSigHead} \;||\; \text{encode\_le32}(\text{workerNonce}) \;||\; \text{graffiti} \;||\; \text{scriptSigTail} = \text{0320a10701020304}$$

#### 1. Candidate Legacy Coinbase Transaction (106 bytes)
```hex
0200000001000000000000000000000000000000000000000000000000000000
0000000000ffffffff080320a10701020304ffffffff01000000000000000026
6a24aa21a9ed0000000000000000000000000000000000000000000000000000
00000000000000000000
```

| Offset | Length | Hex Bytes | Field Description |
|:---:|:---:|:---|:---|
| `0..3` | 4 | `02000000` | `coinbaseVersion = 2` (LE) |
| `4` | 1 | `01` | `vinCount = 1` |
| `5..36` | 32 | `00...00` | Coinbase `prevout.hash` (32 zero bytes) |
| `37..40` | 4 | `ffffffff` | Coinbase `prevout.n = 0xFFFFFFFF` |
| `41` | 1 | `08` | `scriptSig` CompactSize length (`8` bytes) |
| `42..49` | 8 | `0320a10701020304` | `scriptSigHead` (`0320a107`) $\parallel$ `encode_le32(workerNonce)` (`01020304`) |
| `50..53` | 4 | `ffffffff` | `coinbaseSequence = 0xFFFFFFFF` (LE) |
| `54` | 1 | `01` | `voutCount = 1` (`minerVoutCount (0) + templateVoutCount (1)`) |
| `55..101` | 47 | `0000000000000000266a24aa21a9ed00...00` | `templateVouts` (SegWit commitment `TxOut`) |
| `102..105` | 4 | `00000000` | `coinbaseLockTime = 0` (LE) |

#### 2. Merkle Root Folding (Internal SHA256d Byte Order)
- **Leaf 0 (`hash0 = SHA256d(legacyCoinbaseTx)`)**:
  `c880f0e5dac68f0f73e15c2b5c3842b7edd799e9dd5cea17aace2872f2b14a2e`
- **Branch 0 Fold (`hash1 = SHA256d(hash0 || merklePath[0])`)**:
  `7e446826f79e727b1f9d87c3cf2d4a95a31360aaf1e229233607d1aa1fcf32e8`
- **Merkle Root (`merkleRoot = SHA256d(hash1 || merklePath[1])`)**:
  `5dc283d28b1c551aab77e670c9efdc1bb6453c9bb57d2275d35d9f24e400f1d1`

#### 3. 80-Byte Candidate Block Header & PoW Hash
```hex
00200020ab948491071265ad552351d0ad625745668da54b0172010000000000
000000005dc283d28b1c551aab77e670c9efdc1bb6453c9bb57d2275d35d9f24
e400f1d10af15365978a051778563412
```
- **`SHA256d(header)` (32 bytes, internal LE byte order)**:
  `7b1e9f0808487d46e91b69162c478d22256f9ab3db6bb3eb23e65f401410baff`

---

### 8.2 Autonomous / Solo Mode Derivation (TV2 + TV3 + TV5, With `minerVouts` & `graffiti`)

When `graffiti` is populated (`"axe01"` = `0x6178653031`, 5 bytes), `minerVouts` is populated (`minerVoutCount = 1`, `voutCount = 1 + 1 = 2`, claiming `362,500,000 sats` to P2PKH `76a91411...1188ac`), and `nonce = 0x12345679` (`79563412` LE):

Assembled `scriptSig` (13 bytes, `0x0d`):
$$\text{scriptSig} = \text{scriptSigHead} \;||\; \text{encode\_le32}(\text{workerNonce}) \;||\; \text{graffiti} \;||\; \text{scriptSigTail} = \text{0320a107010203046178653031}$$

#### 1. Candidate Legacy Coinbase Transaction (145 bytes)
```hex
0200000001000000000000000000000000000000000000000000000000000000
0000000000ffffffff0d0320a107010203046178653031ffffffff02a04f9b15
000000001976a914111111111111111111111111111111111111111188ac0000
000000000000266a24aa21a9ed00000000000000000000000000000000000000
0000000000000000000000000000000000
```

| Offset | Length | Hex Bytes | Field Description |
|:---:|:---:|:---|:---|
| `0..36` | 37 | `02000000...00` | Identical version, vin, and `prevout` as Section 8.1 |
| `37..40` | 4 | `ffffffff` | Coinbase `prevout.n = 0xFFFFFFFF` |
| `41` | 1 | `0d` | `scriptSig` CompactSize length (`13` bytes) |
| `42..54` | 13 | `0320a107010203046178653031` | `scriptSigHead` $\parallel$ `encode_le32(workerNonce)` $\parallel$ `graffiti` |
| `55..58` | 4 | `ffffffff` | `coinbaseSequence = 0xFFFFFFFF` (LE) |
| `59` | 1 | `02` | `voutCount = 2` (`minerVoutCount (1) + templateVoutCount (1)`) |
| `60..93` | 34 | `a04f9b15000000001976a91411...1188ac` | `minerVouts` (362,500,000 sats to P2PKH script, placed before `templateVouts`) |
| `94..140` | 47 | `0000000000000000266a24aa21a9ed00...00` | `templateVouts` (SegWit commitment `TxOut`) |
| `141..144` | 4 | `00000000` | `coinbaseLockTime = 0` (LE) |

#### 2. Merkle Root Folding (Internal SHA256d Byte Order)
- **Leaf 0 (`hash0 = SHA256d(legacyCoinbaseTx)`)**:
  `d2a6b6f614c578d9a142949a8a3c259c82325dcb03fba7f992bef21378156bf7`
- **Branch 0 Fold (`hash1 = SHA256d(hash0 || merklePath[0])`)**:
  `279d2353efaa52c41f013ba94feb6ad0a016ac3700cd7aaa9b9124f9205a469e`
- **Merkle Root (`merkleRoot = SHA256d(hash1 || merklePath[1])`)**:
  `9abbeb3486f4d07fe1983c0587ce2a70d7902ecf6daca5bed2c732406f19062d`

#### 3. 80-Byte Candidate Block Header & PoW Hash
```hex
00200020ab948491071265ad552351d0ad625745668da54b0172010000000000
000000009abbeb3486f4d07fe1983c0587ce2a70d7902ecf6daca5bed2c73240
6f19062d0af15365978a051779563412
```
- **`SHA256d(header)` (32 bytes, internal LE byte order)**:
  `9f46036e87c7f63138cb261a051130464a6627b2c0e81a5dadf127f59751a9de`

---

## 9. LEB4 Search-Space Partitioning Vectors

Normative test vectors for **Self-Describing 1-Based Nibble-LEB4 (`LEB4`)** search-space partitioning ([BIP Section 4.2](../bip-stratum-local.md#42-leb4-partitioning-jobprefix--multi-hop-composition)).

### 9.1 Single-Hop Slot Encoding (`leb4_encode_slot`)

| Slot ID (0-based) | Tier ($t$) | Nibbles ($k$) | Encoded Prefix (`Hex`) | Prefix Bits | Rollable Budget | Annotation |
|---:|:---:|:---:|:---|---:|---:|:---|
| 0 | 0 | 1 | `0x10000000` | 4 | 28 | Tier 0 Min (First solo slot) |
| 1 | 0 | 1 | `0x20000000` | 4 | 28 | Tier 0 Slot 1 |
| 6 | 0 | 1 | `0x70000000` | 4 | 28 | Tier 0 Max |
| 7 | 1 | 2 | `0x81000000` | 8 | 24 | Tier 1 Min |
| 13 | 1 | 2 | `0x87000000` | 8 | 24 | Tier 1 First Block Max |
| 14 | 1 | 2 | `0x91000000` | 8 | 24 | Tier 1 Second Block Min |
| 62 | 1 | 2 | `0xF7000000` | 8 | 24 | Tier 1 Max |
| 63 | 2 | 3 | `0x88100000` | 12 | 20 | Tier 2 Min |
| 510 | 2 | 3 | `0xFF700000` | 12 | 20 | Tier 2 Max |
| 511 | 3 | 4 | `0x88810000` | 16 | 16 | Tier 3 Min |
| 4094 | 3 | 4 | `0xFFF70000` | 16 | 16 | Tier 3 Max |
| 4095 | 4 | 5 | `0x88881000` | 20 | 12 | Tier 4 Min |
| 32766 | 4 | 5 | `0xFFFF7000` | 20 | 12 | Tier 4 Max |
| 32767 | 5 | 6 | `0x88888100` | 24 | 8 | Tier 5 Min |
| 262142 | 5 | 6 | `0xFFFFF700` | 24 | 8 | Tier 5 Max |
| 262143 | 6 | 7 | `0x88888810` | 28 | 4 | Tier 6 Min |
| 2097150 | 6 | 7 | `0xFFFFFF70` | 28 | 4 | Tier 6 Max |
| 2097151 | 7 | 8 | `0x88888881` | 32 | 0 | Tier 7 Min (Full 32-bit partition) |
| 16777214 | 7 | 8 | `0xFFFFFFF7` | 32 | 0 | Tier 7 Max (All 8 nibbles continuation/terminator) |

### 9.2 Multi-Hop Associative Composition (`Combine`)

| Hop | Input $P_i$ (`leb4_encode_slot`) | Slot ID | Hex Prefix | Prefix Bits | Cumulative `effectivePrefix` | Cumulative Bits | Budget |
|:---:|:---|---:|:---|---:|:---|---:|---:|
| Root | Base job | - | `0x00000000` | 0 | `0x00000000` | 0 | 32 |
| 1 | $P_1 = \text{slot}(2)$ | 2 | `0x30000000` | 4 | `0x30000000` | 4 | 28 |
| 2 | $P_2 = \text{slot}(7)$ | 7 | `0x81000000` | 8 | `0x38100000` | 12 | 20 |
| 3 | $P_3 = \text{slot}(4)$ | 4 | `0x50000000` | 4 | `0x38150000` | 16 | 16 |
| 4 | $P_4 = \text{slot}(1)$ | 1 | `0x20000000` | 4 | `0x38152000` | 20 | 12 |

**Leaf Worker Nonce Derivation:**
- `effectivePrefix`: `0x38152000`
- `effectiveBudget`: `12` bits ($\text{mask} = \text{0x00000FFF}$)
- Local Rolling Counter: `0xABC`
- Derived `workerNonce`: `(0x38152000 & ~0x00000FFF) | (0xABC & 0x00000FFF) = 0x38152ABC`
- Coinbase `scriptSig` wire bytes (4 bytes LE): `bc 2a 15 38`

### 9.3 Validation Predicates & Edge Cases

| Prefix (`Hex`) | `bits(P)` | `budget(P)` | `leb4_is_valid_path` | `leb4_is_valid_hop` | Reason / Classification |
|:---|---:|---:|:---:|:---:|:---|
| `0x00000000` | 0 | 32 | **True** | **False** | Valid empty job path (root); invalid as single-hop worker prefix |
| `0x10000000` | 4 | 28 | **True** | **True** | Tier 0 single-hop (Slot 0) |
| `0x70000000` | 4 | 28 | **True** | **True** | Tier 0 single-hop (Slot 6) |
| `0x81000000` | 8 | 24 | **True** | **True** | Tier 1 single-hop (Slot 7) |
| `0x88100000` | 12 | 20 | **True** | **True** | Tier 2 single-hop (Slot 63) |
| `0x38100000` | 12 | 20 | **True** | **False** | Valid 2-hop composite path ($0x3 \parallel 0x81$); invalid single-hop (two terminators) |
| `0x38152000` | 20 | 12 | **True** | **False** | Valid 4-hop composite path; invalid single-hop |
| `0x80000000` | 4 | 28 | **False** | **False** | Invalid: dangling continuation without terminator |
| `0x88000000` | 8 | 24 | **False** | **False** | Invalid: continuation followed by zero without terminator |
| `0x10200000` | 12 | 20 | **False** | **False** | Invalid: zero gap between non-zero nibbles |
| `0x01000000` | 8 | 24 | **False** | **False** | Invalid: leading zero nibble (prefixes must be left-aligned) |
| `0x88888888` | 32 | 0 | **False** | **False** | Invalid: 8 continuations without terminator |
| `0xFFFFFFFF` | 32 | 0 | **False** | **False** | Invalid: final nibble is $0xF \ge 0x8$ (continuation without terminator) |

