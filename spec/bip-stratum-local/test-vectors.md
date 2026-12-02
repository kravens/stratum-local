# Stratum Local Wire Test Vectors

This document provides canonical, normative wire test vectors, end-to-end consensus derivations, and High-Bit extranonce partitioning vectors for the **Stratum Local** protocol specification ([BIP Stratum Local](../bip-stratum-local.md)), serialized with Cap'n Proto per [`stratum.capnp`](../../proto/stratum.capnp).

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

- **Payload Size**: 96 bytes (12 words)
- **4-Byte BE Length Prefix**: `0x00000060` (`00000060`)
- **Total Framed Wire Size**: 100 bytes

### Full Framed Wire Hex

```hex
00000060000000000b0000000000000001000100010000000000000000000000
0100040000000000f9beb4d90d0000003a0000000d000000320000000d000000
220000000000000000000000706f6f6c30310000726561647900000001020304
00000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000060` | `00 00 00 60` | **Transport Frame Length Prefix** (Big-Endian `96` bytes) |
| Word  0 |   0..  7 | `0x0000000b00000000` | `00 00 00 00 0b 00 00 00` | **Stream Header**: Single segment, `seg0_words = 11` (0x0B) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000001` | `01 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `1` (`registerResponse`) |
| Word  3 |  24.. 31 | `0x0004000100000000` | `00 00 00 00 01 00 04 00` | **StratumMessage Struct Pointer**: points to `RegisterResponse` struct (data=1, ptr=4, offset=0) |
| Word  4 |  32.. 39 | `0xd9b4bef900000000` | `00 00 00 00 f9 be b4 d9` | **RegisterResponse Data Word 0**: `status = 0` (accepted, bytes 0..1), padding (bytes 2..3), `networkMagic = 0xD9B4BEF9` (bytes 4..7) |
| Word  5 |  40.. 47 | `0x0000003a0000000d` | `0d 00 00 00 3a 00 00 00` | **serverIdentity Pointer**: List(1-byte, Text), offset=3 (Word 9), len=7 bytes (`"pool01\0"`) |
| Word  6 |  48.. 55 | `0x000000320000000d` | `0d 00 00 00 32 00 00 00` | **serverAgent Pointer**: List(1-byte, Text), offset=3 (Word 10), len=6 bytes (`"ready\0"`) |
| Word  7 |  56.. 63 | `0x000000220000000d` | `0d 00 00 00 22 00 00 00` | **sessionExtranonce Pointer**: List(1-byte, Data), offset=3 (Word 11), len=4 bytes (`0x01020304`) |
| Word  8 |  64.. 71 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **rejectReason Pointer**: null pointer (omitted when status == accepted) |
| Word  9 |  72.. 79 | `0x000031306c6f6f70` | `70 6f 6f 6c 30 31 00 00` | **serverIdentity String**: `"pool01\0"` padded to 8 bytes |
| Word 10 |  80.. 87 | `0x0000007964616572` | `72 65 61 64 79 00 00 00` | **serverAgent String**: `"ready\0"` padded to 8 bytes |
| Word 11 |  88.. 95 | `0x0000000004030201` | `01 02 03 04 00 00 00 00` | **sessionExtranonce Data**: `0x01 0x02 0x03 0x04` padded to 8 bytes |

---
## 3. MiningJob

- **Payload Size**: 296 bytes (37 words)
- **4-Byte BE Length Prefix**: `0x00000128` (`00000128`)
- **Total Framed Wire Size**: 300 bytes

> [!NOTE]
> This vector exercises the `MiningJob` envelope and the Segment 0 blob ordering rule ([BIP Section 1.1](../bip-stratum-local.md#11-framing-byte-order--null-semantics)): `scriptSigHead` (Word 18) precedes `templateVouts` (Words 19..24), which in turn precedes `merklePath` (Words 25..32) and `prevHash` (Words 33..36). Its `nbits`, `ntime`, `prevHash`, and `merklePath` values are illustrative and do not describe a consensus-valid block.

### Full Framed Wire Hex

```hex
0000012800000000240000000000000001000100020000000000000000000000
0800060065000000e0ffff1f02000000ffffffff000000000100040000000020
00f15365978a051740d10c00a04f9b1500000000a04f9b1500000000401f0000
20000000150000003a000000000000000000000000000000000000000d000000
7a01000021000000020200003d000000020100000320a107534cff0000000000
00000000266a24aa21a9ed000000000000000000000000000000000000000000
000000000000000000000000aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
aaaaaaaaaaaaaaaaaaaaaaaabbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb
bbbbbbbbbbbbbbbbbbbbbbbbab948491071265ad552351d0ad625745668da54b
017201000000000000000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000128` | `00 00 01 28` | **Transport Frame Length Prefix** (Big-Endian `296` bytes) |
| Word  0 |   0..  7 | `0x0000002400000000` | `00 00 00 00 24 00 00 00` | **Stream Header**: Single segment, `seg0_words = 36` (0x24) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000002` | `02 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `2` (`miningJob`) |
| Word  3 |  24.. 31 | `0x0006000800000000` | `00 00 00 00 08 00 06 00` | **StratumMessage Struct Pointer**: points to `MiningJob` struct (data=8, ptr=6, offset=0) |
| Word  4 |  32.. 39 | `0x1fffffe000000065` | `65 00 00 00 e0 ff ff 1f` | **MiningJob Data Word 0**: `jobId = 101` (bytes 0..3), `versionRollingMask = 0x1fffffe0` (bytes 4..7) |
| Word  5 |  40.. 47 | `0xffffffff00000002` | `02 00 00 00 ff ff ff ff` | **MiningJob Data Word 1**: `coinbaseVersion = 2` (bytes 0..3), `coinbaseSequence = 0xFFFFFFFF` (bytes 4..7) |
| Word  6 |  48.. 55 | `0x0004000100000000` | `00 00 00 00 01 00 04 00` | **MiningJob Data Word 2**: `coinbaseLockTime = 0` (bytes 0..3), `templateVoutCount = 1` (bytes 4..5), `txCount = 4` (bytes 6..7) |
| Word  7 |  56.. 63 | `0x6553f10020000000` | `00 00 00 20 00 f1 53 65` | **MiningJob Data Word 3**: `version = 0x20000000` (bytes 0..3), `ntime = 1700000000` (bytes 4..7) |
| Word  8 |  64.. 71 | `0x000cd14017058a97` | `97 8a 05 17 40 d1 0c 00` | **MiningJob Data Word 4**: `nbits = 0x17058a97` (bytes 0..3), `height = 840000` (bytes 4..7) |
| Word  9 |  72.. 79 | `0x00000000159b4fa0` | `a0 4f 9b 15 00 00 00 00` | **MiningJob Data Word 5**: `totalSats = 362500000` (uint64, 3.625 BTC = 3.125 BTC subsidy + 0.5 BTC fees) |
| Word 10 |  80.. 87 | `0x00000000159b4fa0` | `a0 4f 9b 15 00 00 00 00` | **MiningJob Data Word 6**: `unallocatedSats = 362500000` (uint64, 3.625 BTC) |
| Word 11 |  88.. 95 | `0x0000002000001f40` | `40 1f 00 00 20 00 00 00` | **MiningJob Data Word 7**: `coinbaseWeightBudget = 8000` (bytes 0..3), `graffitiBudget = 32` (byte 4), `scriptSigLen = 0` (byte 5), padding (bytes 6..7) |
| Word 12 |  96..103 | `0x0000003a00000015` | `15 00 00 00 3a 00 00 00` | **scriptSigHead Pointer**: List(1-byte, Data, len=7), points to Word 18 |
| Word 13 | 104..111 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateGraffiti Pointer**: null pointer (empty upstream graffiti) |
| Word 14 | 112..119 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **scriptSigTail Pointer**: null pointer (empty suffix for standard pools) |
| Word 15 | 120..127 | `0x0000017a0000000d` | `0d 00 00 00 7a 01 00 00` | **templateVouts Pointer**: List(1-byte, Data, len=47), points to Word 19 |
| Word 16 | 128..135 | `0x0000020200000021` | `21 00 00 00 02 02 00 00` | **merklePath Pointer**: List(1-byte, Data, len=64), points to Word 25 (2 branches × 32 bytes) |
| Word 17 | 136..143 | `0x000001020000003d` | `3d 00 00 00 02 01 00 00` | **prevHash Pointer**: List(1-byte, Data, len=32), points to Word 33 |
| Word 18 | 144..151 | `0x00ff4c5307a12003` | `03 20 a1 07 53 4c ff 00` | **scriptSigHead Data**: `0x03 0x20 0xa1 0x07` (BIP 34 height 840000 push) + `0x53 0x4c 0xff` (`"SL\xff"` `OP_3` + `OP_PUSHDATA1 255` sigop shield), padded to 8 bytes |
| Word 19 | 152..159 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 0..7)**: 0 satoshis |
| Word 20 | 160..167 | `0x00eda921aa246a26` | `26 6a 24 aa 21 a9 ed 00` | **templateVouts TxOut (bytes 8..15)**: `0x26` (script len=38) + SegWit commitment header `OP_RETURN 0xaa21a9ed` |
| Word 21 | 168..175 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 16..23)**: 32-byte witness commitment bytes (part 1) |
| Word 22 | 176..183 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 24..31)**: 32-byte witness commitment bytes (part 2) |
| Word 23 | 184..191 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 32..39)**: 32-byte witness commitment bytes (part 3) |
| Word 24 | 192..199 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **templateVouts TxOut (bytes 40..46)**: 32-byte witness commitment bytes (part 4, padded to 8 bytes) |
| Word 25 | 200..207 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath Hash 0 (bytes 0..7)** |
| Word 26 | 208..215 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath Hash 0 (bytes 8..15)** |
| Word 27 | 216..223 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath Hash 0 (bytes 16..23)** |
| Word 28 | 224..231 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath Hash 0 (bytes 24..31)** |
| Word 29 | 232..239 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath Hash 1 (bytes 0..7)** |
| Word 30 | 240..247 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath Hash 1 (bytes 8..15)** |
| Word 31 | 248..255 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath Hash 1 (bytes 16..23)** |
| Word 32 | 256..263 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath Hash 1 (bytes 24..31)** |
| Word 33 | 264..271 | `0xad651207918494ab` | `ab 94 84 91 07 12 65 ad` | **prevHash Data (bytes 0..7)** |
| Word 34 | 272..279 | `0x455762add0512355` | `55 23 51 d0 ad 62 57 45` | **prevHash Data (bytes 8..15)** |
| Word 35 | 280..287 | `0x000172014ba58d66` | `66 8d a5 4b 01 72 01 00` | **prevHash Data (bytes 16..23)** |
| Word 36 | 288..295 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **prevHash Data (bytes 24..31)**: trailing zeros in consensus order |

---

## 4. SubmitShare (Server-Managed Payouts - Empty minerVouts and graffiti)

- **Payload Size**: 88 bytes (11 words)
- **4-Byte BE Length Prefix**: `0x00000058` (`00000058`)
- **Total Framed Wire Size**: 92 bytes

### Full Framed Wire Hex

```hex
00000058000000000a0000000000000001000100030000000000000000000000
030003005301000065000000785634120af1536500200020e801000009000000
42000000000000000000000000000000000000000102030400000201
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000058` | `00 00 00 58` | **Transport Frame Length Prefix** (Big-Endian `88` bytes) |
| Word  0 |   0..  7 | `0x0000000a00000000` | `00 00 00 00 0a 00 00 00` | **Stream Header**: Single segment, `seg0_words = 10` (0x0a) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000003` | `03 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `3` (`submitShare`) |
| Word  3 |  24.. 31 | `0x0003000300000000` | `00 00 00 00 03 00 03 00` | **StratumMessage Struct Pointer**: points to `SubmitShare` struct (data=3, ptr=3, offset=0) |
| Word  4 |  32.. 39 | `0x0000006500000153` | `53 01 00 00 65 00 00 00` | **SubmitShare Data Word 0**: `shareId = 83` (uint8, byte 0), `targetId = 1` (uint8, byte 1), `minerVoutCount = 0` (uint16, bytes 2..3), `jobId = 101` (uint32, bytes 4..7) |
| Word  5 |  40.. 47 | `0x6553f10a12345678` | `78 56 34 12 0a f1 53 65` | **SubmitShare Data Word 1**: `nonce = 0x12345678` (bytes 0..3), `ntime = 1700000010` (bytes 4..7) |
| Word  6 |  48.. 55 | `0x000001e820002000` | `00 20 00 20 e8 01 00 00` | **SubmitShare Data Word 2**: `version = 0x20002000` (bytes 0..3), `coinbaseWeightNeed = 488` (bytes 4..7, `0x000001e8` = 113B legacy × 4 + 36 WU witness) |
| Word  7 |  56.. 63 | `0x0000004200000009` | `09 00 00 00 42 00 00 00` | **minerExtranonce Pointer**: List(1-byte, Data, len=8), offset=2 (Word 10) |
| Word  8 |  64.. 71 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **minerGraffiti Pointer**: null pointer (empty when minerGraffiti omitted) |
| Word  9 |  72.. 79 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **minerVouts Pointer**: null pointer (omitted when `minerVoutCount == 0`) |
| Word 10 |  80.. 87 | `0x0102000004030201` | `01 02 03 04 00 00 02 01` | **minerExtranonce Data**: `sessionExtranonce` (`01 02 03 04`) \|\| local counter (`00 00 02 01`) |

---
## 5. SubmitShare (Miner-Managed Payouts - With minerVouts and graffiti)

- **Payload Size**: 136 bytes (17 words)
- **4-Byte BE Length Prefix**: `0x00000088` (`00000088`)
- **Total Framed Wire Size**: 140 bytes

### Full Framed Wire Hex

```hex
0000008800000000100000000000000001000100030000000000000000000000
030003005401010065000000795634120af15365002000208402000009000000
42000000090000002a0000000900000012010000010203040000020161786530
31000000a04f9b15000000001976a91411111111111111111111111111111111
1111111188ac000000000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000088` | `00 00 00 88` | **Transport Frame Length Prefix** (Big-Endian `136` bytes) |
| Word  0 |   0..  7 | `0x0000001000000000` | `00 00 00 00 10 00 00 00` | **Stream Header**: Single segment, `seg0_words = 16` (0x10) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000003` | `03 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `3` (`submitShare`) |
| Word  3 |  24.. 31 | `0x0003000300000000` | `00 00 00 00 03 00 03 00` | **StratumMessage Struct Pointer**: points to `SubmitShare` struct (data=3, ptr=3, offset=0) |
| Word  4 |  32.. 39 | `0x0000006500010154` | `54 01 01 00 65 00 00 00` | **SubmitShare Data Word 0**: `shareId = 84` (uint8, byte 0), `targetId = 1` (uint8, byte 1), `minerVoutCount = 1` (uint16, bytes 2..3), `jobId = 101` (uint32, bytes 4..7) |
| Word  5 |  40.. 47 | `0x6553f10a12345679` | `79 56 34 12 0a f1 53 65` | **SubmitShare Data Word 1**: `nonce = 0x12345679` (bytes 0..3), `ntime = 1700000010` (bytes 4..7) |
| Word  6 |  48.. 55 | `0x0000028420002000` | `00 20 00 20 84 02 00 00` | **SubmitShare Data Word 2**: `version = 0x20002000` (bytes 0..3), `coinbaseWeightNeed = 644` (bytes 4..7, `0x00000284` = 152B legacy × 4 + 36 WU witness) |
| Word  7 |  56.. 63 | `0x0000004200000009` | `09 00 00 00 42 00 00 00` | **minerExtranonce Pointer**: List(1-byte, Data, len=8), offset=2 (Word 10) |
| Word  8 |  64.. 71 | `0x0000002a00000009` | `09 00 00 00 2a 00 00 00` | **minerGraffiti Pointer**: List(1-byte, Data, len=5), offset=2 (Word 11) |
| Word  9 |  72.. 79 | `0x0000011200000009` | `09 00 00 00 12 01 00 00` | **minerVouts Pointer**: List(1-byte, Data, len=34), offset=2 (Word 12) |
| Word 10 |  80.. 87 | `0x0102000004030201` | `01 02 03 04 00 00 02 01` | **minerExtranonce Data**: `sessionExtranonce` (`01 02 03 04`) \|\| local counter (`00 00 02 01`) |
| Word 11 |  88.. 95 | `0x0000003130657861` | `61 78 65 30 31 00 00 00` | **minerGraffiti Data**: `"axe01"` (`0x61 0x78 0x65 0x30 0x31`) padded to 8 bytes |
| Word 12 |  96..103 | `0x00000000159b4fa0` | `a0 4f 9b 15 00 00 00 00` | **minerVouts TxOut (bytes 0..7)**: `362500000 sats` (3.625 BTC = 3.125 BTC subsidy + 0.5 BTC fees, `0x159b4fa0` in LE) |
| Word 13 | 104..111 | `0x1111111114a97619` | `19 76 a9 14 11 11 11 11` | **minerVouts TxOut (bytes 8..15)**: `0x19` (script len=25) + `0x76a914` (OP_DUP OP_HASH160 20B) |
| Word 14 | 112..119 | `0x1111111111111111` | `11 11 11 11 11 11 11 11` | **minerVouts TxOut (bytes 16..23)**: 20-byte pubkey hash bytes |
| Word 15 | 120..127 | `0x1111111111111111` | `11 11 11 11 11 11 11 11` | **minerVouts TxOut (bytes 24..31)**: 20-byte pubkey hash bytes |
| Word 16 | 128..135 | `0x000000000000ac88` | `88 ac 00 00 00 00 00 00` | **minerVouts TxOut (bytes 32..33)**: `0x88ac` (OP_EQUALVERIFY OP_CHECKSIG) padded with zeroes |

---
## 6. ShareResponse

- **Payload Size**: 48 bytes (6 words)
- **4-Byte BE Length Prefix**: `0x00000030` (`00000030`)
- **Total Framed Wire Size**: 52 bytes

### Full Framed Wire Hex

```hex
0000003000000000050000000000000001000100040000000000000000000000
0100010054000000650000000000000000000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000030` | `00 00 00 30` | **Transport Frame Length Prefix** (Big-Endian `48` bytes) |
| Word  0 |   0..  7 | `0x0000000500000000` | `00 00 00 00 05 00 00 00` | **Stream Header**: Single segment, `seg0_words = 5` (0x05) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000004` | `04 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `4` (`shareResponse`) |
| Word  3 |  24.. 31 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **StratumMessage Struct Pointer**: points to `ShareResponse` struct (data=1, ptr=1, offset=0) |
| Word  4 |  32.. 39 | `0x0000006500000054` | `54 00 00 00 65 00 00 00` | **ShareResponse Data Word 0**: `shareId = 84` (byte 0), `blockFound = 0` (byte 1, bit 0), `status = 0` (accepted, bytes 2..3), `jobId = 101` (bytes 4..7) |
| Word  5 |  40.. 47 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **reason Pointer**: Null pointer (empty string on `status == accepted`) |

---
## 7. SetTarget

- **Payload Size**: 80 bytes (10 words)
- **4-Byte BE Length Prefix**: `0x00000050` (`00000050`)
- **Total Framed Wire Size**: 84 bytes

### Full Framed Wire Hex

```hex
0000005000000000090000000000000001000100050000000000000000000000
0100010001000000000000000100000002010000000000000000000000000000
0000000000000000000000000000000000000100
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000050` | `00 00 00 50` | **Transport Frame Length Prefix** (Big-Endian `80` bytes) |
| Word  0 |   0..  7 | `0x0000000900000000` | `00 00 00 00 09 00 00 00` | **Stream Header**: Single segment, `seg0_words = 9` (0x09) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000005` | `05 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `5` (`setTarget`) |
| Word  3 |  24.. 31 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **StratumMessage Struct Pointer**: points to `SetTarget` struct (data=1, ptr=1, offset=0) |
| Word  4 |  32.. 39 | `0x0000000000000001` | `01 00 00 00 00 00 00 00` | **SetTarget Data Word 0**: `targetId = 1` (uint8, byte 0), padding (bytes 1..7) |
| Word  5 |  40.. 47 | `0x0000010200000001` | `01 00 00 00 02 01 00 00` | **target Pointer**: List(1-byte, Data, len=32), offset=0 (Word 6) |
| Word  6 |  48.. 55 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **target Data (bytes 0..7)** |
| Word  7 |  56.. 63 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **target Data (bytes 8..15)** |
| Word  8 |  64.. 71 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **target Data (bytes 16..23)** |
| Word  9 |  72.. 79 | `0x0001000000000000` | `00 00 00 00 00 00 01 00` | **target Data (bytes 24..31)**: byte 30 = `0x01` |

---
## 8. End-to-End Coinbase, Merkle Root & Block Header Derivation

This section provides end-to-end cryptographic test vectors combining the session parameters from **Test Vector 2 (`RegisterResponse`)**, the template parameters from **Test Vector 3 (`MiningJob`)**, and the solved share parameters from **Test Vector 4 (Server-Managed Payouts)** and **Test Vector 5 (Miner-Managed Payouts)**.

### Common Session & Template Inputs
- **`coinbaseVersion` (4 bytes LE, from TV3)**: `02000000` (`2`)
- **`scriptSigHead` (7 bytes, from TV3)**: `0320a107534cff` (BIP 34 height `840000` + `"SL\xff"` push-wrapper)
- **`sessionExtranonce` (4 bytes, from TV2)**: `01020304` (`RegisterResponse.sessionExtranonce`)
- **`minerExtranonce` (8 bytes, from TV4 / TV5)**: `0102030400000201` (`sessionExtranonce || local counter`)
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

### 8.1 Server-Managed Payout Derivation (TV2 + TV3 + TV4, Empty `graffiti` and `minerVouts`)

When `minerGraffiti` is omitted, `minerVouts` is empty (`minerVoutCount = 0`, `voutCount = 0 + 1 = 1`), and `nonce = 0x12345678` (`78563412` LE):

Assembled `scriptSig` (15 bytes, `0x0f`, `0` legacy sigops):
`scriptSig = scriptSigHead || minerExtranonce || templateGraffiti || minerGraffiti || scriptSigTail = 0320a107534cff0102030400000201`

Weight budget & demand check (`MiningJob.coinbaseWeightBudget = 8000` WU, `templateVoutCount = 1`):
- `compactSizeDelta(1, 0) = 0` (`vout` count CompactSize remains 1 byte)
- Miner addition weight: `(len(minerExtranonce) + len(minerGraffiti) + len(minerVouts) + compactSizeDelta(1, 0)) × 4 = (8 + 0 + 0 + 0) × 4 = 32 WU ≤ 8000 WU`
- Total extended coinbase weight (`coinbaseWeightNeed` in TV4): `113 × 4 + 36 = 488 WU` (`0x000001e8`)

#### 1. Candidate Legacy Coinbase Transaction (113 bytes)
```hex
0200000001000000000000000000000000000000000000000000000000000000
0000000000ffffffff0f0320a107534cff0102030400000201ffffffff010000
000000000000266a24aa21a9ed00000000000000000000000000000000000000
0000000000000000000000000000000000
```

| Offset | Length | Hex Bytes | Field Description |
|:---:|:---:|:---|:---|
| `0..3` | 4 | `02000000` | `coinbaseVersion = 2` (LE) |
| `4` | 1 | `01` | `vinCount = 1` |
| `5..36` | 32 | `00...00` | Coinbase `prevout.hash` (32 zero bytes) |
| `37..40` | 4 | `ffffffff` | Coinbase `prevout.n = 0xFFFFFFFF` |
| `41` | 1 | `0f` | `scriptSig` CompactSize length (`15` bytes) |
| `42..56` | 15 | `0320a107534cff0102030400000201` | `scriptSigHead` (`0320a107534cff`) \|\| `minerExtranonce` (`0102030400000201`) |
| `57..60` | 4 | `ffffffff` | `coinbaseSequence = 0xFFFFFFFF` (LE) |
| `61` | 1 | `01` | `voutCount = 1` (`minerVoutCount (0) + templateVoutCount (1)`) |
| `62..108` | 47 | `0000000000000000266a24aa21a9ed00...00` | `templateVouts` (SegWit commitment `TxOut`) |
| `109..112` | 4 | `00000000` | `coinbaseLockTime = 0` (LE) |

#### 2. Merkle Root Folding (Internal SHA256d Byte Order)
- **Leaf 0 (`hash0 = SHA256d(legacyCoinbaseTx)`)**:
  `37316709c17a99fc354a2f4606b4ead5463fd80111112545f1ad7fff765bdcda`
- **Branch 0 Fold (`hash1 = SHA256d(hash0 || merklePath[0])`)**:
  `722a7be25f0f544691d14730a8f2bd8b50ffe2aed8a92c8f10bd6d6e24476495`
- **Merkle Root (`merkleRoot = SHA256d(hash1 || merklePath[1])`)**:
  `97f120af58e61316b0c35cabb85602319693e0d0d1bd8d4d6c903068884bda0d`

#### 3. 80-Byte Candidate Block Header & PoW Hash
```hex
00200020ab948491071265ad552351d0ad625745668da54b0172010000000000
0000000097f120af58e61316b0c35cabb85602319693e0d0d1bd8d4d6c903068
884bda0d0af15365978a051778563412
```
- **`SHA256d(header)` (32 bytes, internal LE byte order)**:
  `e769ea5d9145517d97eb0d2747babba246c67c3e13c1b3d60a10862d2bb588fb`

---

### 8.2 Miner-Managed Payout Derivation (TV2 + TV3 + TV5, With `minerVouts` & `minerGraffiti`)

When `minerGraffiti` is populated (`"axe01"` = `0x6178653031`, 5 bytes), `minerVouts` is populated (`minerVoutCount = 1`, `voutCount = 1 + 1 = 2`, claiming `362,500,000 sats` to P2PKH `76a91411...1188ac`), and `nonce = 0x12345679` (`79563412` LE):

Assembled `scriptSig` (20 bytes, `0x14`, `0` legacy sigops):
`scriptSig = scriptSigHead || minerExtranonce || templateGraffiti || minerGraffiti || scriptSigTail = 0320a107534cff01020304000002016178653031`

Weight budget & demand check (`MiningJob.coinbaseWeightBudget = 8000` WU, `templateVoutCount = 1`, `minerVoutCount = 1`):
- `compactSizeDelta(1, 1) = 0` (`vout` count CompactSize remains 1 byte)
- Miner addition weight: `(len(minerExtranonce) + len(minerGraffiti) + len(minerVouts) + compactSizeDelta(1, 1)) × 4 = (8 + 5 + 34 + 0) × 4 = 188 WU ≤ 8000 WU`
- Total extended coinbase weight (`coinbaseWeightNeed` in TV5): `152 × 4 + 36 = 644 WU` (`0x00000284`)

#### 1. Candidate Legacy Coinbase Transaction (152 bytes)
```hex
0200000001000000000000000000000000000000000000000000000000000000
0000000000ffffffff140320a107534cff01020304000002016178653031ffff
ffff02a04f9b15000000001976a9141111111111111111111111111111111111
11111188ac0000000000000000266a24aa21a9ed000000000000000000000000
000000000000000000000000000000000000000000000000
```

| Offset | Length | Hex Bytes | Field Description |
|:---:|:---:|:---|:---|
| `0..36` | 37 | `02000000...00` | Identical version, vin, and `prevout` as Section 8.1 |
| `37..40` | 4 | `ffffffff` | Coinbase `prevout.n = 0xFFFFFFFF` |
| `41` | 1 | `14` | `scriptSig` CompactSize length (`20` bytes) |
| `42..61` | 20 | `0320a107534cff01020304000002016178653031` | `scriptSigHead` \|\| `minerExtranonce` \|\| `minerGraffiti` |
| `62..65` | 4 | `ffffffff` | `coinbaseSequence = 0xFFFFFFFF` (LE) |
| `66` | 1 | `02` | `voutCount = 2` (`minerVoutCount (1) + templateVoutCount (1)`) |
| `67..100` | 34 | `a04f9b15000000001976a91411...1188ac` | `minerVouts` (362,500,000 sats to P2PKH script, placed before `templateVouts`) |
| `101..147` | 47 | `0000000000000000266a24aa21a9ed00...00` | `templateVouts` (SegWit commitment `TxOut`) |
| `148..151` | 4 | `00000000` | `coinbaseLockTime = 0` (LE) |

#### 2. Merkle Root Folding (Internal SHA256d Byte Order)
- **Leaf 0 (`hash0 = SHA256d(legacyCoinbaseTx)`)**:
  `0526441abfef694f9d6b0d161948bbe6f09b3c98a62d78267984cd4cc5036cd0`
- **Branch 0 Fold (`hash1 = SHA256d(hash0 || merklePath[0])`)**:
  `89db78e4e7f89bc43aef17d5c551d1375f1fe88e881450a3737262f75d901921`
- **Merkle Root (`merkleRoot = SHA256d(hash1 || merklePath[1])`)**:
  `a762197af5d22068056fcd2d885d3d57d9785c22d8a79808b357a4631b503724`

#### 3. 80-Byte Candidate Block Header & PoW Hash
```hex
00200020ab948491071265ad552351d0ad625745668da54b0172010000000000
00000000a762197af5d22068056fcd2d885d3d57d9785c22d8a79808b357a463
1b5037240af15365978a051779563412
```
- **`SHA256d(header)` (32 bytes, internal LE byte order)**:
  `20f9a0a5664ccc83d9498be69d46c1d4cc2235c43dff5541194156eab6e270fb`

---

## 9. High-Bit Extranonce Partitioning Vectors

Normative test vectors for **Self-Describing Variable-Length High-Bit Prefix Encoding** search-space partitioning ([BIP Section 4.2](../bip-stratum-local.md#42-variable-length-extranonce-partitioning--high-bit-prefix-slicing)), implemented in [`PrefixSlicer`](../../src/protocol/prefix_slicer.cpp).

### 9.1 Single-Hop Slot Encoding (`PrefixSlicer::encode_slot`)

| Slot ID (0-based) | Tier (`t`) | Byte Length (`k`) | Encoded Prefix (`Hex`) | Lead Bits | Encoded Binary | Annotation |
|---:|:---:|:---:|:---|:---:|:---|:---|
| 0 | 0 | 1 | `0x00` | `0` | `00000000` | Tier 0 Min (First worker slot) |
| 1 | 0 | 1 | `0x01` | `0` | `00000001` | Tier 0 Slot 1 |
| 63 | 0 | 1 | `0x3F` | `0` | `00111111` | Tier 0 Midpoint |
| 127 | 0 | 1 | `0x7F` | `0` | `01111111` | Tier 0 Max (128 single-byte slots) |
| 128 | 1 | 2 | `0x8000` | `10` | `10000000 00000000` | Tier 1 Min |
| 129 | 1 | 2 | `0x8001` | `10` | `10000000 00000001` | Tier 1 Slot 1 |
| 1000 | 1 | 2 | `0x8368` | `10` | `10000011 01101000` | Tier 1 Typical Farm Slot |
| 16511 | 1 | 2 | `0xBFFF` | `10` | `10111111 11111111` | Tier 1 Max (16,384 two-byte slots) |
| 16512 | 2 | 3 | `0xC00000` | `110` | `11000000 00000000 00000000` | Tier 2 Min |
| 16513 | 2 | 3 | `0xC00001` | `110` | `11000000 00000000 00000001` | Tier 2 Slot 1 |
| 100000 | 2 | 3 | `0xC14620` | `110` | `11000001 01000110 00100000` | Tier 2 Industrial Gateway Slot |
| 2113663 | 2 | 3 | `0xDFFFFF` | `110` | `11011111 11111111 11111111` | Tier 2 Max (2,097,152 three-byte slots) |
| 2113664 | 3 | 4 | `0xE0000000` | `1110` | `11100000 00000000 00000000 00000000` | Tier 3 Min |
| 2113665 | 3 | 4 | `0xE0000001` | `1110` | `11100000 00000000 00000000 00000001` | Tier 3 Slot 1 |
| 270549119 | 3 | 4 | `0xEFFFFFFF` | `1110` | `11101111 11111111 11111111 11111111` | Tier 3 Max (268,435,456 four-byte slots) |

### 9.2 Multi-Hop Intermediary Composition (`scriptSigHead` Folding & Share Prepending)

Multi-hop chaining demonstrates how each intermediary assigns its own local `sessionExtranonce` (decoupled from upstream failover) while folding its upstream prefix `E_up` into downstream `MiningJob.scriptSigHead` and prepending `E_up` onto forwarded `SubmitShare.minerExtranonce` ([BIP Section 6.1–6.2](../bip-stratum-local.md#61-intermediary-registration--targets)). Assuming an initial 8-byte extranonce budget:

| Hop | Role | Upstream `E_up` Folded into `scriptSigHead` | Slot ID | Local `sessionExtranonce` Assigned | Cumulative Extranonce Prefix at Root | Remaining Rolling Budget | Annotation |
|:---:|:---|:---|---:|:---|:---|---:|:---|
| Root | Stratum Pool / Node | `(none)` | - | - | `(empty)` | 8 B | Base mining job template |
| 1 | Farm Regional Proxy | `(none)` | 2 | `0x02` | `0x02` | 7 B | Root assigns `0x02` (Tier 0) to Regional Proxy |
| 2 | Building Concentrator | `0x02` | 130 | `0x8002` | `0x028002` | 5 B | Regional Proxy folds `0x02` into `scriptSigHead`, assigns `0x8002` (Tier 1) |
| 3 | End ASIC Miner | `0x028002` | 5 | `0x05` | `0x02800205` | 4 B | Concentrator folds `0x8002` into `scriptSigHead`, assigns `0x05` (Tier 0) |

**Leaf Worker Share & Upstream Reassembly:**
- Leaf miner's assigned `sessionExtranonce`: `0x05` (1 byte)
- Rolling extranonce headroom: $\ge 4$ bytes (guaranteeing sufficient space for industrial ASICs)
- Local ASIC rolling counter: `0x00000042` (`42 00 00 00` LE)
- `SubmitShare.minerExtranonce` sent by Leaf to Concentrator: `05 42 00 00 00` (verified against `0x05`)
- Forwarded by Concentrator to Regional Proxy (prepends `0x8002`): `80 02 05 42 00 00 00` (verified against `0x8002`)
- Forwarded by Regional Proxy to Root (prepends `0x02`): `02 80 02 05 42 00 00 00` (verified against `0x02`)

*(For legacy Stratum V1 downstream bridges that map the full prefix into SV1 `extranonce1` and update it via `mining.set_extranonce`, `PrefixSlicer::combine` yields the identical cumulative prefix `0x02800205`.)*

### 9.3 Validation Predicates & Edge Cases

| Prefix (`Hex`) | Length (Bytes) | Inferred Length (`prefix_length`) | Valid Prefix | Reason / Classification |
|:---|---:|:---:|:---:|:---|
| `0x00` | 1 | 1 | **True** | Valid Tier 0 (Slot 0) |
| `0x7F` | 1 | 1 | **True** | Valid Tier 0 (Slot 127) |
| `0x8000` | 2 | 2 | **True** | Valid Tier 1 (Slot 128) |
| `0xBFFF` | 2 | 2 | **True** | Valid Tier 1 (Slot 16,511) |
| `0xC00000` | 3 | 3 | **True** | Valid Tier 2 (Slot 16,512) |
| `0xDFFFFF` | 3 | 3 | **True** | Valid Tier 2 (Slot 2,113,663) |
| `0xE0000000` | 4 | 4 | **True** | Valid Tier 3 (Slot 2,113,664) |
| `0xEFFFFFFF` | 4 | 4 | **True** | Valid Tier 3 (Slot 270,549,119) |
| `0x80` | 1 | 2 | **False** | Truncated Tier 1 (buffer underrun: requires 2 bytes) |
| `0xC000` | 2 | 3 | **False** | Truncated Tier 2 (buffer underrun: requires 3 bytes) |
| `0xE00000` | 3 | 4 | **False** | Truncated Tier 3 (buffer underrun: requires 4 bytes) |
| `0xF0000000` | 4 | 0 | **False** | Invalid lead byte `0xF0` (reserved 5-byte pattern forbidden) |
| `0xFFFFFFFF` | 4 | 0 | **False** | Invalid lead byte `0xFF` (unsupported tier) |

### 9.4 Prefix-Freedom Guarantee

For any two distinct valid slot encodings $A$ and $B$, $A$ is **never** a prefix of $B$:
1. **Across Tiers:** The leading bit sequences (`0`, `10`, `110`, `1110`) are strictly prefix-free. A shorter tier's lead bit pattern can never match the lead bit pattern of a longer tier.
2. **Within the Same Tier:** All encodings in tier $t$ have identical length $k$. No fixed-length binary string can be a proper prefix of another binary string of the same length.

This guarantees that candidate coinbase transactions produced across workers will never collide in proof-of-work search space, regardless of the rolling values or variable extranonce lengths chosen downstream.

