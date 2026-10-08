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

- **Payload Size**: 304 bytes (38 words)
- **4-Byte BE Length Prefix**: `0x00000130` (`00000130`)
- **Total Framed Wire Size**: 308 bytes

### Full Framed Wire Hex

```hex
0000013000000000250000000000000001000100020000000000000000000000
09000400650000000000000000e0ff1fffffffff000000000000002000f15365
978a051740d10c009a0d0000a04f9b150000000080f0fa0200000000a04f9b15
00000000401f0000010000000d000000220000000d0000007a01000021000000
1600000045000000020100000320a107000000000000000000000000266a24aa
21a9ed0000000000000000000000000000000000000000000000000000000000
0000000005000000020100001100000002010000aaaaaaaaaaaaaaaaaaaaaaaa
aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaabbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb
bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbab948491071265ad552351d0ad625745
668da54b017201000000000000000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000130` | `00 00 01 30` | **Transport Frame Length Prefix** (Big-Endian `304` bytes) |
| Word  0 |   0..  7 | `0x0000002500000000` | `00 00 00 00 25 00 00 00` | **Stream Header**: Single segment, `seg0_words = 37` (0x25) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000002` | `02 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `2` (`miningJob`) |
| Word  3 |  24.. 31 | `0x0004000900000000` | `00 00 00 00 09 00 04 00` | **StratumMessage Struct Pointer**: points to `MiningJob` struct (data=9, ptr=4, offset=0) |
| Word  4 |  32.. 39 | `0x0000000000000065` | `65 00 00 00 00 00 00 00` | **MiningJob Data Word 0**: `jobId = 101` (uint64) |
| Word  5 |  40.. 47 | `0xffffffff1fffe000` | `00 e0 ff 1f ff ff ff ff` | **MiningJob Data Word 1**: `versionRollingMask = 0x1fffe000` (uint32, LE), `coinbaseSequence = 0xFFFFFFFF` (uint32, LE) |
| Word  6 |  48.. 55 | `0x2000000000000000` | `00 00 00 00 00 00 00 20` | **MiningJob Data Word 2**: `coinbaseLockTime = 0` (uint32, LE), `version = 0x20000000` (uint32, LE) |
| Word  7 |  56.. 63 | `0x17058a976553f100` | `00 f1 53 65 97 8a 05 17` | **MiningJob Data Word 3**: `ntime = 1700000000` (uint32, LE), `nbits = 0x17058a97` (uint32, LE) |
| Word  8 |  64.. 71 | `0x00000d9a000cd140` | `40 d1 0c 00 9a 0d 00 00` | **MiningJob Data Word 4**: `height = 840000` (uint32, LE), `txCount = 3482` (uint32, LE) |
| Word  9 |  72.. 79 | `0x00000000159b4fa0` | `a0 4f 9b 15 00 00 00 00` | **MiningJob Data Word 5**: `totalRewardSats = 362500000` (uint64, 3.625 BTC = 3.125 BTC subsidy + 0.5 BTC fees) |
| Word 10 |  80.. 87 | `0x0000000002faf080` | `80 f0 fa 02 00 00 00 00` | **MiningJob Data Word 6**: `feesSats = 50000000` (uint64, 0.5 BTC) |
| Word 11 |  88.. 95 | `0x00000000159b4fa0` | `a0 4f 9b 15 00 00 00 00` | **MiningJob Data Word 7**: `unallocatedRewardSats = 362500000` (uint64, 3.625 BTC) |
| Word 12 |  96..103 | `0x0000000100001f40` | `40 1f 00 00 01 00 00 00` | **MiningJob Data Word 8**: `coinbaseWeightBudget = 8000` (uint32, LE), `templateVoutCount = 1` (uint16, LE), reserved/padding (uint16 = 0) |
| Word 13 | 104..111 | `0x000000220000000d` | `0d 00 00 00 22 00 00 00` | **scriptSigHead Pointer**: List(1-byte, Data, len=4), points to Word 17 |
| Word 14 | 112..119 | `0x0000017a0000000d` | `0d 00 00 00 7a 01 00 00` | **templateVouts Pointer**: List(1-byte, Data, len=47), points to Word 18 |
| Word 15 | 120..127 | `0x0000001600000021` | `21 00 00 00 16 00 00 00` | **merklePath Pointer**: List(POINTER=6, count=2), points to Word 24 |
| Word 16 | 128..135 | `0x0000010200000045` | `45 00 00 00 02 01 00 00` | **prevHash Pointer**: List(1-byte, Data, len=32), points to Word 34 |
| Word 17 | 136..143 | `0x0000000007a12003` | `03 20 a1 07 00 00 00 00` | **scriptSigHead Data**: `0x03 0x20 0xa1 0x07` (BIP 34 height 840000 push) |
| Word 18 | 144..151 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 0..7)**: 0 satoshis |
| Word 19 | 152..159 | `0x00eda921aa246a26` | `26 6a 24 aa 21 a9 ed 00` | **templateVouts TxOut (bytes 8..15)**: `0x26` (script len=38) + SegWit commitment header `OP_RETURN 0xaa21a9ed` |
| Word 20 | 160..167 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 16..23)**: 32-byte witness commitment bytes (part 1) |
| Word 21 | 168..175 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 24..31)**: 32-byte witness commitment bytes (part 2) |
| Word 22 | 176..183 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 32..39)**: 32-byte witness commitment bytes (part 3) |
| Word 23 | 184..191 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 40..46)**: 32-byte witness commitment bytes (part 4, padded to 8 bytes) |
| Word 24 | 192..199 | `0x0000010200000005` | `05 00 00 00 02 01 00 00` | **merklePath[0] Pointer**: points to branch 0 (Word 26, len=32) |
| Word 25 | 200..207 | `0x0000010200000011` | `11 00 00 00 02 01 00 00` | **merklePath[1] Pointer**: points to branch 1 (Word 30, len=32) |
| Word 26 | 208..215 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath[0] Hash (bytes 0..7)** |
| Word 27 | 216..223 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath[0] Hash (bytes 8..15)** |
| Word 28 | 224..231 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath[0] Hash (bytes 16..23)** |
| Word 29 | 232..239 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath[0] Hash (bytes 24..31)** |
| Word 30 | 240..247 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath[1] Hash (bytes 0..7)** |
| Word 31 | 248..255 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath[1] Hash (bytes 8..15)** |
| Word 32 | 256..263 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath[1] Hash (bytes 16..23)** |
| Word 33 | 264..271 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath[1] Hash (bytes 24..31)** |
| Word 34 | 272..279 | `0xad651207918494ab` | `ab 94 84 91 07 12 65 ad` | **prevHash Data (bytes 0..7)** |
| Word 35 | 280..287 | `0x455762add0512355` | `55 23 51 d0 ad 62 57 45` | **prevHash Data (bytes 8..15)** |
| Word 36 | 288..295 | `0x000172014ba58d66` | `66 8d a5 4b 01 72 01 00` | **prevHash Data (bytes 16..23)** |
| Word 37 | 296..303 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **prevHash Data (bytes 24..31)**: trailing zeros in consensus order |

---
## 4. SubmitShare (Delegated Mode - Empty minerVouts)

- **Payload Size**: 88 bytes (11 words)
- **4-Byte BE Length Prefix**: `0x00000058` (`00000058`)
- **Total Framed Wire Size**: 92 bytes

### Full Framed Wire Hex

```hex
00000058000000000a0000000000000001000100030000000000000000000000
04000200530000007856341265000000000000000af153650020002000000000
00000000050000002200000000000000000000000102030400000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000058` | `00 00 00 58` | **Transport Frame Length Prefix** (Big-Endian `88` bytes) |
| Word  0 |   0..  7 | `0x0000000a00000000` | `00 00 00 00 0a 00 00 00` | **Stream Header**: Single segment, `seg0_words = 10` (0x0a) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000003` | `03 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `3` (`submitShare`) |
| Word  3 |  24.. 31 | `0x0002000400000000` | `00 00 00 00 04 00 02 00` | **StratumMessage Struct Pointer**: points to `SubmitShare` struct (data=4, ptr=2, offset=0) |
| Word  4 |  32.. 39 | `0x1234567800000053` | `53 00 00 00 78 56 34 12` | **SubmitShare Data Word 0**: `shareId = 83` (bytes 0..3), `nonce = 0x12345678` (bytes 4..7) |
| Word  5 |  40.. 47 | `0x0000000000000065` | `65 00 00 00 00 00 00 00` | **SubmitShare Data Word 1**: `jobId = 101` (uint64) |
| Word  6 |  48.. 55 | `0x200020006553f10a` | `0a f1 53 65 00 20 00 20` | **SubmitShare Data Word 2**: `ntime = 1700000010` (bytes 0..3), `version = 0x20002000` (bytes 4..7) |
| Word  7 |  56.. 63 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **SubmitShare Data Word 3**: `minerVoutCount = 0` (bytes 0..1), padding (bytes 2..7) |
| Word  8 |  64.. 71 | `0x0000002200000005` | `05 00 00 00 22 00 00 00` | **scriptSigTail Pointer**: List(1-byte, Data, len=4), offset=1 (Word 10) |
| Word  9 |  72.. 79 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **minerVouts Pointer**: Null pointer (omitted when `minerVoutCount == 0`) |
| Word 10 |  80.. 87 | `0x0000000004030201` | `01 02 03 04 00 00 00 00` | **scriptSigTail Data**: `0x01, 0x02, 0x03, 0x04` padded to 8 bytes |

---
## 5. SubmitShare (Decentralized / Solo Mode - With minerVouts)

- **Payload Size**: 128 bytes (16 words)
- **4-Byte BE Length Prefix**: `0x00000080` (`00000080`)
- **Total Framed Wire Size**: 132 bytes

### Full Framed Wire Hex

```hex
00000080000000000f0000000000000001000100030000000000000000000000
04000200540000007956341265000000000000000af153650020002001000000
00000000050000002200000005000000120100000102030400000000205fa012
000000001976a914111111111111111111111111111111111111111188ac0000
00000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000080` | `00 00 00 80` | **Transport Frame Length Prefix** (Big-Endian `128` bytes) |
| Word  0 |   0..  7 | `0x0000000f00000000` | `00 00 00 00 0f 00 00 00` | **Stream Header**: Single segment, `seg0_words = 15` (0x0f) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000003` | `03 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `3` (`submitShare`) |
| Word  3 |  24.. 31 | `0x0002000400000000` | `00 00 00 00 04 00 02 00` | **StratumMessage Struct Pointer**: points to `SubmitShare` struct (data=4, ptr=2, offset=0) |
| Word  4 |  32.. 39 | `0x1234567900000054` | `54 00 00 00 79 56 34 12` | **SubmitShare Data Word 0**: `shareId = 84` (bytes 0..3), `nonce = 0x12345679` (bytes 4..7) |
| Word  5 |  40.. 47 | `0x0000000000000065` | `65 00 00 00 00 00 00 00` | **SubmitShare Data Word 1**: `jobId = 101` (uint64) |
| Word  6 |  48.. 55 | `0x200020006553f10a` | `0a f1 53 65 00 20 00 20` | **SubmitShare Data Word 2**: `ntime = 1700000010` (bytes 0..3), `version = 0x20002000` (bytes 4..7) |
| Word  7 |  56.. 63 | `0x0000000000000001` | `01 00 00 00 00 00 00 00` | **SubmitShare Data Word 3**: `minerVoutCount = 1` (bytes 0..1), padding (bytes 2..7) |
| Word  8 |  64.. 71 | `0x0000002200000005` | `05 00 00 00 22 00 00 00` | **scriptSigTail Pointer**: List(1-byte, Data, len=4), offset=1 (Word 10) |
| Word  9 |  72.. 79 | `0x0000011200000005` | `05 00 00 00 12 01 00 00` | **minerVouts Pointer**: List(1-byte, Data, len=34), offset=1 (Word 11) |
| Word 10 |  80.. 87 | `0x0000000004030201` | `01 02 03 04 00 00 00 00` | **scriptSigTail Data**: `0x01, 0x02, 0x03, 0x04` padded to 8 bytes |
| Word 11 |  88.. 95 | `0x0000000012a05f20` | `20 5f a0 12 00 00 00 00` | **minerVouts TxOut (bytes 0..7)**: `312500000 sats` (0x12a05f20 in LE) |
| Word 12 |  96..103 | `0x1111111114a97619` | `19 76 a9 14 11 11 11 11` | **minerVouts TxOut (bytes 8..15)**: `0x19` (script len=25) + `0x76a914` (OP_DUP OP_HASH160 20B) |
| Word 13 | 104..111 | `0x1111111111111111` | `11 11 11 11 11 11 11 11` | **minerVouts TxOut (bytes 16..23)**: 20-byte pubkey hash bytes |
| Word 14 | 112..119 | `0x1111111111111111` | `11 11 11 11 11 11 11 11` | **minerVouts TxOut (bytes 24..31)**: 20-byte pubkey hash bytes |
| Word 15 | 120..127 | `0x000000000000ac88` | `88 ac 00 00 00 00 00 00` | **minerVouts TxOut (bytes 32..33)**: `0x88ac` (OP_EQUALVERIFY OP_CHECKSIG) padded with zeroes |

---
## 6. ShareResponse

- **Payload Size**: 64 bytes (8 words)
- **4-Byte BE Length Prefix**: `0x00000040` (`00000040`)
- **Total Framed Wire Size**: 68 bytes

### Full Framed Wire Hex

```hex
0000004000000000070000000000000001000100040000000000000000000000
0200010054000000000000006500000000000000010000003200000076616c69
64000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000040` | `00 00 00 40` | **Transport Frame Length Prefix** (Big-Endian `64` bytes) |
| Word  0 |   0..  7 | `0x0000000700000000` | `00 00 00 00 07 00 00 00` | **Stream Header**: Single segment, `seg0_words = 7` (0x07) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000004` | `04 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `4` (`shareResponse`) |
| Word  3 |  24.. 31 | `0x0001000200000000` | `00 00 00 00 02 00 01 00` | **StratumMessage Struct Pointer**: points to `ShareResponse` struct (data=2, ptr=1, offset=0) |
| Word  4 |  32.. 39 | `0x0000000000000054` | `54 00 00 00 00 00 00 00` | **ShareResponse Data Word 0**: `shareId = 84` (bytes 0..3), `status = 0` (accepted, bytes 4..5), `blockFound = 0` (byte 6) |
| Word  5 |  40.. 47 | `0x0000000000000065` | `65 00 00 00 00 00 00 00` | **ShareResponse Data Word 1**: `jobId = 101` (uint64) |
| Word  6 |  48.. 55 | `0x0000003200000001` | `01 00 00 00 32 00 00 00` | **reason Pointer**: List(1-byte, Text), offset=0 (Word 7), len=6 bytes (`"valid\0"`) |
| Word  7 |  56.. 63 | `0x00000064696c6176` | `76 61 6c 69 64 00 00 00` | **reason String**: `"valid\0"` padded to 8 bytes |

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



