# Stratum Local Wire Test Vectors

This document provides canonical, normative wire test vectors for the **Stratum Local** protocol specification ([BIP Stratum Local](../bip-stratum-local.md)), serialized with Cap'n Proto per [`stratum.capnp`](stratum.capnp).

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

- **Payload Size**: 120 bytes (15 words)
- **4-Byte BE Length Prefix**: `0x00000078` (`00000078`)
- **Total Framed Wire Size**: 124 bytes

### Full Framed Wire Hex

```hex
00000078000000000e0000000000000001000100010000000000000000000000
0100040000006400f9beb4d90d000000320000000d0000000201000019000000
1a00000000000000000000007265616479000000000000000000000000000000
0000000000000000000000000000000000000000000000000000010001020300
00000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000078` | `00 00 00 78` | **Transport Frame Length Prefix** (Big-Endian `120` bytes) |
| Word  0 |   0..  7 | `0x0000000e00000000` | `00 00 00 00 0e 00 00 00` | **Stream Header**: Single segment, `seg0_words = 14` (0x0e) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000001` | `01 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `1` (`registerResponse`) |
| Word  3 |  24.. 31 | `0x0004000100000000` | `00 00 00 00 01 00 04 00` | **StratumMessage Struct Pointer**: points to `RegisterResponse` struct (data=1, ptr=4, offset=0) |
| Word  4 |  32.. 39 | `0xd9b4bef900640000` | `00 00 64 00 f9 be b4 d9` | **RegisterResponse Data Word 0**: `status=0` (accepted), `maxScriptSigLen=100` (0x64), `networkMagic=0xD9B4BEF9` |
| Word  5 |  40.. 47 | `0x000000320000000d` | `0d 00 00 00 32 00 00 00` | **serverAgent Pointer**: List(1-byte, Text), offset=3 (Word 9), len=6 bytes (`"ready\0"`) |
| Word  6 |  48.. 55 | `0x000001020000000d` | `0d 00 00 00 02 01 00 00` | **initialTarget Pointer**: List(1-byte, Data), offset=3 (Word 10), len=32 bytes |
| Word  7 |  56.. 63 | `0x0000001a00000019` | `19 00 00 00 1a 00 00 00` | **scriptSigBody Pointer**: List(1-byte, Data), offset=6 (Word 14), len=3 bytes (`0x010203`) |
| Word  8 |  64.. 71 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **rejectReason Pointer**: null pointer (omitted when status == accepted) |
| Word  9 |  72.. 79 | `0x0000007964616572` | `72 65 61 64 79 00 00 00` | **serverAgent String**: `"ready\0"` padded to 8 bytes |
| Word 10 |  80.. 87 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **initialTarget Data (bytes 0..7)** |
| Word 11 |  88.. 95 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **initialTarget Data (bytes 8..15)** |
| Word 12 |  96..103 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **initialTarget Data (bytes 16..23)** |
| Word 13 | 104..111 | `0x0001000000000000` | `00 00 00 00 00 00 01 00` | **initialTarget Data (bytes 24..31)**: byte 30 = `0x01` |
| Word 14 | 112..119 | `0x0000000000030201` | `01 02 03 00 00 00 00 00` | **scriptSigBody Bytes**: `0x01, 0x02, 0x03` padded to 8 bytes |

---
## 3. MiningJob

- **Payload Size**: 280 bytes (35 words)
- **4-Byte BE Length Prefix**: `0x00000118` (`00000118`)
- **Total Framed Wire Size**: 284 bytes

### Full Framed Wire Hex

```hex
0000011800000000220000000000000001000100020000000000000000000000
080004006500000000e0ff1fffffffff000000000000002000f15365978a0517
40d10c00a04f9b150000000080f0fa0200000000a04f9b15000000009a0d0100
401f00000d000000220000000d0000007a01000021000000020200003d000000
020100000320a107000000000000000000000000266a24aa21a9ed0000000000
0000000000000000000000000000000000000000aaaaaaaaaaaaaaaaaaaaaaaa
aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaabbbbbbbbbbbbbbbb
bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbab948491071265ad
552351d0ad625745668da54b017201000000000000000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000118` | `00 00 01 18` | **Transport Frame Length Prefix** (Big-Endian `280` bytes) |
| Word  0 |   0..  7 | `0x0000002200000000` | `00 00 00 00 22 00 00 00` | **Stream Header**: Single segment, `seg0_words = 34` (0x22) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000002` | `02 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `2` (`miningJob`) |
| Word  3 |  24.. 31 | `0x0004000800000000` | `00 00 00 00 08 00 04 00` | **StratumMessage Struct Pointer**: points to `MiningJob` struct (data=8, ptr=4, offset=0) |
| Word  4 |  32.. 39 | `0x1fffe00000000065` | `65 00 00 00 00 e0 ff 1f` | **MiningJob Data Word 0**: `jobId = 101` (bytes 0..3), `versionRollingMask = 0x1fffe000` (bytes 4..7) |
| Word  5 |  40.. 47 | `0x00000000ffffffff` | `ff ff ff ff 00 00 00 00` | **MiningJob Data Word 1**: `coinbaseSequence = 0xFFFFFFFF` (bytes 0..3), `coinbaseLockTime = 0` (bytes 4..7) |
| Word  6 |  48.. 55 | `0x6553f10020000000` | `00 00 00 20 00 f1 53 65` | **MiningJob Data Word 2**: `version = 0x20000000` (bytes 0..3), `ntime = 1700000000` (bytes 4..7) |
| Word  7 |  56.. 63 | `0x000cd14017058a97` | `97 8a 05 17 40 d1 0c 00` | **MiningJob Data Word 3**: `nbits = 0x17058a97` (bytes 0..3), `height = 840000` (bytes 4..7) |
| Word  8 |  64.. 71 | `0x00000000159b4fa0` | `a0 4f 9b 15 00 00 00 00` | **MiningJob Data Word 4**: `totalRewardSats = 362500000` (uint64, 3.625 BTC = 3.125 BTC subsidy + 0.5 BTC fees) |
| Word  9 |  72.. 79 | `0x0000000002faf080` | `80 f0 fa 02 00 00 00 00` | **MiningJob Data Word 5**: `feesSats = 50000000` (uint64, 0.5 BTC) |
| Word 10 |  80.. 87 | `0x00000000159b4fa0` | `a0 4f 9b 15 00 00 00 00` | **MiningJob Data Word 6**: `unallocatedRewardSats = 362500000` (uint64, 3.625 BTC) |
| Word 11 |  88.. 95 | `0x00001f4000010d9a` | `9a 0d 01 00 40 1f 00 00` | **MiningJob Data Word 7**: `txCount = 3482` (bytes 0..1), `templateVoutCount = 1` (bytes 2..3), `coinbaseWeightBudget = 8000` (bytes 4..7) |
| Word 12 |  96..103 | `0x000000220000000d` | `0d 00 00 00 22 00 00 00` | **scriptSigHead Pointer**: List(1-byte, Data, len=4), points to Word 16 |
| Word 13 | 104..111 | `0x0000017a0000000d` | `0d 00 00 00 7a 01 00 00` | **templateVouts Pointer**: List(1-byte, Data, len=47), points to Word 17 |
| Word 14 | 112..119 | `0x0000020200000021` | `21 00 00 00 02 02 00 00` | **merklePath Pointer**: List(1-byte, Data, len=64), points to Word 23 (2 branches × 32 bytes) |
| Word 15 | 120..127 | `0x000001020000003d` | `3d 00 00 00 02 01 00 00` | **prevHash Pointer**: List(1-byte, Data, len=32), points to Word 31 |
| Word 16 | 128..135 | `0x0000000007a12003` | `03 20 a1 07 00 00 00 00` | **scriptSigHead Data**: `0x03 0x20 0xa1 0x07` (BIP 34 height 840000 push) |
| Word 17 | 136..143 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 0..7)**: 0 satoshis |
| Word 18 | 144..151 | `0x00eda921aa246a26` | `26 6a 24 aa 21 a9 ed 00` | **templateVouts TxOut (bytes 8..15)**: `0x26` (script len=38) + SegWit commitment header `OP_RETURN 0xaa21a9ed` |
| Word 19 | 152..159 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 16..23)**: 32-byte witness commitment bytes (part 1) |
| Word 20 | 160..167 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 24..31)**: 32-byte witness commitment bytes (part 2) |
| Word 21 | 168..175 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 32..39)**: 32-byte witness commitment bytes (part 3) |
| Word 22 | 176..183 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 40..46)**: 32-byte witness commitment bytes (part 4, padded to 8 bytes) |
| Word 23 | 184..191 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath Hash 0 (bytes 0..7)** |
| Word 24 | 192..199 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath Hash 0 (bytes 8..15)** |
| Word 25 | 200..207 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath Hash 0 (bytes 16..23)** |
| Word 26 | 208..215 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath Hash 0 (bytes 24..31)** |
| Word 27 | 216..223 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath Hash 1 (bytes 0..7)** |
| Word 28 | 224..231 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath Hash 1 (bytes 8..15)** |
| Word 29 | 232..239 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath Hash 1 (bytes 16..23)** |
| Word 30 | 240..247 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath Hash 1 (bytes 24..31)** |
| Word 31 | 248..255 | `0xad651207918494ab` | `ab 94 84 91 07 12 65 ad` | **prevHash Data (bytes 0..7)** |
| Word 32 | 256..263 | `0x455762add0512355` | `55 23 51 d0 ad 62 57 45` | **prevHash Data (bytes 8..15)** |
| Word 33 | 264..271 | `0x000172014ba58d66` | `66 8d a5 4b 01 72 01 00` | **prevHash Data (bytes 16..23)** |
| Word 34 | 272..279 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **prevHash Data (bytes 24..31)**: trailing zeros in consensus order |

---
## 4. SubmitShare (Delegated Mode - Empty minerVouts)

- **Payload Size**: 80 bytes (10 words)
- **4-Byte BE Length Prefix**: `0x00000050` (`00000050`)
- **Total Framed Wire Size**: 84 bytes

### Full Framed Wire Hex

```hex
0000005000000000090000000000000001000100030000000000000000000000
030002005300000065000000785634120af15365002000200000000005000000
2200000000000000000000000102030400000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000050` | `00 00 00 50` | **Transport Frame Length Prefix** (Big-Endian `80` bytes) |
| Word  0 |   0..  7 | `0x0000000900000000` | `00 00 00 00 09 00 00 00` | **Stream Header**: Single segment, `seg0_words = 9` (0x09) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000003` | `03 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `3` (`submitShare`) |
| Word  3 |  24.. 31 | `0x0002000300000000` | `00 00 00 00 03 00 02 00` | **StratumMessage Struct Pointer**: points to `SubmitShare` struct (data=3, ptr=2, offset=0) |
| Word  4 |  32.. 39 | `0x0000006500000053` | `53 00 00 00 65 00 00 00` | **SubmitShare Data Word 0**: `shareId = 83` (uint8, byte 0), padding (byte 1), `minerVoutCount = 0` (uint16, bytes 2..3), `jobId = 101` (uint32, bytes 4..7) |
| Word  5 |  40.. 47 | `0x6553f10a12345678` | `78 56 34 12 0a f1 53 65` | **SubmitShare Data Word 1**: `nonce = 0x12345678` (bytes 0..3), `ntime = 1700000010` (bytes 4..7) |
| Word  6 |  48.. 55 | `0x0000000020002000` | `00 20 00 20 00 00 00 00` | **SubmitShare Data Word 2**: `version = 0x20002000` (bytes 0..3), padding (bytes 4..7) |
| Word  7 |  56.. 63 | `0x0000002200000005` | `05 00 00 00 22 00 00 00` | **scriptSigTail Pointer**: List(1-byte, Data, len=4), offset=1 (Word 9) |
| Word  8 |  64.. 71 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **minerVouts Pointer**: Null pointer (omitted when `minerVoutCount == 0`) |
| Word  9 |  72.. 79 | `0x0000000004030201` | `01 02 03 04 00 00 00 00` | **scriptSigTail Data**: `0x01, 0x02, 0x03, 0x04` padded to 8 bytes |

---
## 5. SubmitShare (Decentralized / Solo Mode - With minerVouts)

- **Payload Size**: 120 bytes (15 words)
- **4-Byte BE Length Prefix**: `0x00000078` (`00000078`)
- **Total Framed Wire Size**: 124 bytes

### Full Framed Wire Hex

```hex
00000078000000000e0000000000000001000100030000000000000000000000
030002005400010065000000795634120af15365002000200000000005000000
2200000005000000120100000102030400000000a04f9b15000000001976a914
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
| Word  6 |  48.. 55 | `0x0000000020002000` | `00 20 00 20 00 00 00 00` | **SubmitShare Data Word 2**: `version = 0x20002000` (bytes 0..3), padding (bytes 4..7) |
| Word  7 |  56.. 63 | `0x0000002200000005` | `05 00 00 00 22 00 00 00` | **scriptSigTail Pointer**: List(1-byte, Data, len=4), offset=1 (Word 9) |
| Word  8 |  64.. 71 | `0x0000011200000005` | `05 00 00 00 12 01 00 00` | **minerVouts Pointer**: List(1-byte, Data, len=34), offset=1 (Word 10) |
| Word  9 |  72.. 79 | `0x0000000004030201` | `01 02 03 04 00 00 00 00` | **scriptSigTail Data**: `0x01, 0x02, 0x03, 0x04` padded to 8 bytes |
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
- **`scriptSigHead` (4 bytes, from TV3)**: `0320a107` (BIP 34 height `840000`)
- **`scriptSigBody` (3 bytes, from TV2)**: `010203`
- **`scriptSigTail` (4 bytes, from TV4 / TV5)**: `01020304`
- **Assembled `scriptSig` (11 bytes, `0x0b`)**: `0320a10701020301020304`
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

### 8.1 Delegated Mode Derivation (TV2 + TV3 + TV4, Empty `minerVouts`)

When `minerVouts` is empty (`minerVoutCount = 0`, `voutCount = 0 + 1 = 1`) and `nonce = 0x12345678` (`78563412` LE):

#### 1. Candidate Legacy Coinbase Transaction (109 bytes)
```hex
0200000001000000000000000000000000000000000000000000000000000000
0000000000ffffffff0b0320a10701020301020304ffffffff01000000000000
0000266a24aa21a9ed0000000000000000000000000000000000000000000000
00000000000000000000000000
```

| Offset | Length | Hex Bytes | Field Description |
|:---:|:---:|:---|:---|
| `0..3` | 4 | `02000000` | `nVersion = 2` (LE) |
| `4` | 1 | `01` | `vinCount = 1` |
| `5..36` | 32 | `00...00` | Coinbase `prevout.hash` (32 zero bytes) |
| `37..40` | 4 | `ffffffff` | Coinbase `prevout.n = 0xFFFFFFFF` |
| `41` | 1 | `0b` | `scriptSig` CompactSize length (`11` bytes) |
| `42..52` | 11 | `0320a10701020301020304` | `scriptSigHead` (`0320a107`) $\parallel$ `scriptSigBody` (`010203`) $\parallel$ `scriptSigTail` (`01020304`) |
| `53..56` | 4 | `ffffffff` | `coinbaseSequence = 0xFFFFFFFF` (LE) |
| `57` | 1 | `01` | `voutCount = 1` (`minerVoutCount (0) + templateVoutCount (1)`) |
| `58..104` | 47 | `0000000000000000266a24aa21a9ed00...00` | `templateVouts` (SegWit commitment `TxOut`) |
| `105..108` | 4 | `00000000` | `coinbaseLockTime = 0` (LE) |

#### 2. Merkle Root Folding (Internal SHA256d Byte Order)
- **Leaf 0 (`hash0 = SHA256d(legacyCoinbaseTx)`)**:
  `dd2464f738c7cfe9023cb7b6b6ac84078bf650aecc1612189f4c1f0f9ab14452`
- **Branch 0 Fold (`hash1 = SHA256d(hash0 || merklePath[0])`)**:
  `0fdf55703c0adcad225296defd9ad61f6f5da086faae5a9a960193badb72ff4c`
- **Merkle Root (`merkleRoot = SHA256d(hash1 || merklePath[1])`)**:
  `df1782dc17143619f97f1a829d79531d28b076b4140f1ac00811782cc8dab649`

#### 3. 80-Byte Candidate Block Header & PoW Hash
```hex
00200020ab948491071265ad552351d0ad625745668da54b0172010000000000
00000000df1782dc17143619f97f1a829d79531d28b076b4140f1ac00811782c
c8dab6490af15365978a051778563412
```
- **`SHA256d(header)` (32 bytes, internal LE byte order)**:
  `b843b116a63798d498f4ce8b40509b913d13d0acf92892fc5399cadc1c13e37b`

---

### 8.2 Autonomous / Solo Mode Derivation (TV2 + TV3 + TV5, With `minerVouts`)

When `minerVouts` is populated (`minerVoutCount = 1`, `voutCount = 1 + 1 = 2`, claiming `362,500,000 sats` to P2PKH `76a91411...1188ac`) and `nonce = 0x12345679` (`79563412` LE):

#### 1. Candidate Legacy Coinbase Transaction (143 bytes)
```hex
0200000001000000000000000000000000000000000000000000000000000000
0000000000ffffffff0b0320a10701020301020304ffffffff02a04f9b150000
00001976a914111111111111111111111111111111111111111188ac00000000
00000000266a24aa21a9ed000000000000000000000000000000000000000000
000000000000000000000000000000
```

| Offset | Length | Hex Bytes | Field Description |
|:---:|:---:|:---|:---|
| `0..56` | 57 | `02000000...ffffffff` | Identical version, vin, `scriptSig`, and `coinbaseSequence` as Section 8.1 |
| `57` | 1 | `02` | `voutCount = 2` (`minerVoutCount (1) + templateVoutCount (1)`) |
| `58..91` | 34 | `a04f9b15000000001976a91411...1188ac` | `minerVouts` (362,500,000 sats to P2PKH script, placed before `templateVouts`) |
| `92..138` | 47 | `0000000000000000266a24aa21a9ed00...00` | `templateVouts` (SegWit commitment `TxOut`) |
| `139..142` | 4 | `00000000` | `coinbaseLockTime = 0` (LE) |

#### 2. Merkle Root Folding (Internal SHA256d Byte Order)
- **Leaf 0 (`hash0 = SHA256d(legacyCoinbaseTx)`)**:
  `ed1a70dc7aec2d2aff0dd030e14212e172ced83213a90f167624ab94b738909e`
- **Branch 0 Fold (`hash1 = SHA256d(hash0 || merklePath[0])`)**:
  `dc9cb5ab15df6fb4b14cd92ca6dbf2f7ed3303eb7b7e6472e908ca5facdf8feb`
- **Merkle Root (`merkleRoot = SHA256d(hash1 || merklePath[1])`)**:
  `2e045c7812b041eda873ae022cdbcdf3ac1c4d8225562fabc85bc858e2f678f1`

#### 3. 80-Byte Candidate Block Header & PoW Hash
```hex
00200020ab948491071265ad552351d0ad625745668da54b0172010000000000
000000002e045c7812b041eda873ae022cdbcdf3ac1c4d8225562fabc85bc858
e2f678f10af15365978a051779563412
```
- **`SHA256d(header)` (32 bytes, internal LE byte order)**:
  `33f90f997bda4bc39dc00fdf5d24049437027dca61aaf329d9453e1a39b45627`
