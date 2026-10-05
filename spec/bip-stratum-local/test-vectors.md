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
01000200a5d4e852000000000500000032000000050000006a00000061786530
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
| Word  4 |  32.. 39 | `0x0000000052e8d4a5` | `a5 d4 e8 52 00 00 00 00` | **RegisterRequest Data**: `nominalHashRate = 500.0e9` (float32 at bytes 0..3: `0x52e8d4a5`) |
| Word  5 |  40.. 47 | `0x0000003200000005` | `05 00 00 00 32 00 00 00` | **userIdentity Pointer**: List(1-byte, Text), offset=1 (Word 7), len=6 bytes (`"axe01\0"`) |
| Word  6 |  48.. 55 | `0x0000006a00000005` | `05 00 00 00 6a 00 00 00` | **userAgent Pointer**: List(1-byte, Text), offset=1 (Word 8), len=13 bytes (`"Bitaxe Ultra\0"`) |
| Word  7 |  56.. 63 | `0x0000003130657861` | `61 78 65 30 31 00 00 00` | **userIdentity String**: `"axe01\0"` padded to 8 bytes |
| Word  8 |  64.. 71 | `0x5520657861746942` | `42 69 74 61 78 65 20 55` | **userAgent String (part 1)**: `"Bitaxe U"` (8 bytes) |
| Word  9 |  72.. 79 | `0x000000006172746c` | `6c 74 72 61 00 00 00 00` | **userAgent String (part 2)**: `"ltra\0"` padded to 8 bytes |

---
## 2. RegisterResponse

- **Payload Size**: 128 bytes (16 words)
- **4-Byte BE Length Prefix**: `0x00000080` (`00000080`)
- **Total Framed Wire Size**: 132 bytes

### Full Framed Wire Hex

```hex
00000080000000000f0000000000000001000100010000000000000000000000
02000400000000002a000000f9beb4d9000000000d000000320000000d000000
1a0000000d000000020100000000000000000000726561647900000001020300
0000000000000000000000000000000000000000000000000000000000000000
00000100
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000080` | `00 00 00 80` | **Transport Frame Length Prefix** (Big-Endian `128` bytes) |
| Word  0 |   0..  7 | `0x0000000f00000000` | `00 00 00 00 0f 00 00 00` | **Stream Header**: Single segment, `seg0_words = 15` (0x0f) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000001` | `01 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `1` (`registerResponse`) |
| Word  3 |  24.. 31 | `0x0004000200000000` | `00 00 00 00 02 00 04 00` | **StratumMessage Struct Pointer**: points to `RegisterResponse` struct (data=2, ptr=4, offset=0) |
| Word  4 |  32.. 39 | `0x0000002a00000000` | `00 00 00 00 2a 00 00 00` | **RegisterResponse Data Word 0**: `status=0` (accepted), `maxScriptSigLen=100` (0x64), `sessionId=42` (0x2a) |
| Word  5 |  40.. 47 | `0x00000000d9b4bef9` | `f9 be b4 d9 00 00 00 00` | **RegisterResponse Data Word 1**: `networkMagic = 0xd9b4bef9` (Mainnet P2P magic) |
| Word  6 |  48.. 55 | `0x000000320000000d` | `0d 00 00 00 32 00 00 00` | **serverAgent Pointer**: List(1-byte, Text), offset=3 (Word 10), len=6 bytes (`"ready\0"`) |
| Word  7 |  56.. 63 | `0x0000001a0000000d` | `0d 00 00 00 1a 00 00 00` | **scriptSigBody Pointer**: List(1-byte, Data), offset=3 (Word 11), len=3 bytes (`0x010203`) |
| Word  8 |  64.. 71 | `0x000001020000000d` | `0d 00 00 00 02 01 00 00` | **initialTarget Pointer**: List(1-byte, Data), offset=3 (Word 12), len=32 bytes |
| Word  9 |  72.. 79 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **rejectReason Pointer**: null pointer (omitted when status == accepted) |
| Word 10 |  80.. 87 | `0x0000007964616572` | `72 65 61 64 79 00 00 00` | **serverAgent String**: `"ready\0"` padded to 8 bytes |
| Word 11 |  88.. 95 | `0x0000000000030201` | `01 02 03 00 00 00 00 00` | **scriptSigBody Bytes**: `0x01, 0x02, 0x03` padded to 8 bytes |
| Word 12 |  96..103 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **initialTarget Data (bytes 0..7)** |
| Word 13 | 104..111 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **initialTarget Data (bytes 8..15)** |
| Word 14 | 112..119 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **initialTarget Data (bytes 16..23)** |
| Word 15 | 120..127 | `0x0001000000000000` | `00 00 00 00 00 00 01 00` | **initialTarget Data (bytes 24..31)**: byte 30 = `0x01` |

---
## 3. MiningJob

- **Payload Size**: 304 bytes (38 words)
- **4-Byte BE Length Prefix**: `0x00000130` (`00000130`)
- **Total Framed Wire Size**: 308 bytes

### Full Framed Wire Hex

```hex
0000013000000000250000000000000001000100020000000000000000000000
0800040065000000000000000100000000e0ff1f00000020978a051700f15365
40d10c009a0d00000000000080f0fa0200000000a04f9b1500000000a04f9b15
000000000d0000000201000019000000160000003d000000220000003d000000
0e000000ab948491071265ad552351d0ad625745668da54b0172010000000000
0000000005000000020100001100000002010000aaaaaaaaaaaaaaaaaaaaaaaa
aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaabbbbbbbbbbbbbbbbbbbbbbbb
bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb0320a1070000000001000000
7a0100000000000000000000266a24aa21a9ed00000000000000000000000000
0000000000000000000000000000000000000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000130` | `00 00 01 30` | **Transport Frame Length Prefix** (Big-Endian `304` bytes) |
| Word  0 |   0..  7 | `0x0000002500000000` | `00 00 00 00 25 00 00 00` | **Stream Header**: Single segment, `seg0_words = 37` (0x25) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000002` | `02 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `2` (`miningJob`) |
| Word  3 |  24.. 31 | `0x0004000800000000` | `00 00 00 00 08 00 04 00` | **StratumMessage Struct Pointer**: points to `MiningJob` struct (data=8, ptr=4, offset=0) |
| Word  4 |  32.. 39 | `0x0000000000000065` | `65 00 00 00 00 00 00 00` | **MiningJob Data Word 0**: `jobId = 101` (uint64) |
| Word  5 |  40.. 47 | `0x1fffe00000000001` | `01 00 00 00 00 e0 ff 1f` | **MiningJob Data Word 1**: `cleanJobs = 1`, `versionRollingMask = 0x1fffe000` |
| Word  6 |  48.. 55 | `0x17058a9720000000` | `00 00 00 20 97 8a 05 17` | **MiningJob Data Word 2**: `version = 0x20000000`, `nbits = 0x17058a97` |
| Word  7 |  56.. 63 | `0x000cd1406553f100` | `00 f1 53 65 40 d1 0c 00` | **MiningJob Data Word 3**: `minNtime = 1700000000`, `height = 840000` |
| Word  8 |  64.. 71 | `0x0000000000000d9a` | `9a 0d 00 00 00 00 00 00` | **MiningJob Data Word 4**: `txCount = 3482` (uint32) |
| Word  9 |  72.. 79 | `0x0000000002faf080` | `80 f0 fa 02 00 00 00 00` | **MiningJob Data Word 5**: `feesSats = 50000000` (uint64, 0.5 BTC) |
| Word 10 |  80.. 87 | `0x00000000159b4fa0` | `a0 4f 9b 15 00 00 00 00` | **MiningJob Data Word 6**: `totalRewardSats = 362500000` (uint64, 3.625 BTC = 3.125 BTC subsidy + 0.5 BTC fees) |
| Word 11 |  88.. 95 | `0x00000000159b4fa0` | `a0 4f 9b 15 00 00 00 00` | **MiningJob Data Word 7**: `unallocatedRewardSats = 362500000` (uint64, 3.625 BTC) |
| Word 12 |  96..103 | `0x000001020000000d` | `0d 00 00 00 02 01 00 00` | **prevHash Pointer**: List(1-byte, Data, len=32), points to Word 16 |
| Word 13 | 104..111 | `0x0000001600000019` | `19 00 00 00 16 00 00 00` | **merklePath Pointer**: List(POINTER=6, count=2), points to Word 20 |
| Word 14 | 112..119 | `0x000000220000003d` | `3d 00 00 00 22 00 00 00` | **scriptSigHead Pointer**: List(1-byte, Data, len=4), points to Word 30 |
| Word 15 | 120..127 | `0x0000000e0000003d` | `3d 00 00 00 0e 00 00 00` | **requiredOutputs Pointer**: List(POINTER=6, count=1), points to Word 31 |
| Word 16 | 128..135 | `0xad651207918494ab` | `ab 94 84 91 07 12 65 ad` | **prevHash Data (bytes 0..7)** |
| Word 17 | 136..143 | `0x455762add0512355` | `55 23 51 d0 ad 62 57 45` | **prevHash Data (bytes 8..15)** |
| Word 18 | 144..151 | `0x000172014ba58d66` | `66 8d a5 4b 01 72 01 00` | **prevHash Data (bytes 16..23)** |
| Word 19 | 152..159 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **prevHash Data (bytes 24..31)**: trailing zeros in consensus order |
| Word 20 | 160..167 | `0x0000010200000005` | `05 00 00 00 02 01 00 00` | **merklePath[0] Pointer**: points to branch 0 (Word 22, len=32) |
| Word 21 | 168..175 | `0x0000010200000011` | `11 00 00 00 02 01 00 00` | **merklePath[1] Pointer**: points to branch 1 (Word 26, len=32) |
| Word 22 | 176..183 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath[0] Hash (bytes 0..7)** |
| Word 23 | 184..191 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath[0] Hash (bytes 8..15)** |
| Word 24 | 192..199 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath[0] Hash (bytes 16..23)** |
| Word 25 | 200..207 | `0xaaaaaaaaaaaaaaaa` | `aa aa aa aa aa aa aa aa` | **merklePath[0] Hash (bytes 24..31)** |
| Word 26 | 208..215 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath[1] Hash (bytes 0..7)** |
| Word 27 | 216..223 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath[1] Hash (bytes 8..15)** |
| Word 28 | 224..231 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath[1] Hash (bytes 16..23)** |
| Word 29 | 232..239 | `0xbbbbbbbbbbbbbbbb` | `bb bb bb bb bb bb bb bb` | **merklePath[1] Hash (bytes 24..31)** |
| Word 30 | 240..247 | `0x0000000007a12003` | `03 20 a1 07 00 00 00 00` | **scriptSigHead Data**: `0x03 0x20 0xa1 0x07` (BIP 34 height 840000 push) |
| Word 31 | 248..255 | `0x0000017a00000001` | `01 00 00 00 7a 01 00 00` | **requiredOutputs[0] Pointer**: points to output 0 TxOut (Word 33, len=47) |
| Word 32 | 256..263 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | **requiredOutputs[0] TxOut**: 0 satoshis + SegWit commitment OP_RETURN... |
| Word 33 | 264..271 | `0x00eda921aa246a26` | `26 6a 24 aa 21 a9 ed 00` | |
| Word 34 | 272..279 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | |
| Word 35 | 280..287 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | |
| Word 36 | 288..295 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | |
| Word 37 | 296..303 | `0x0000000000000000` | `00 00 00 00 00 00 00 00` | |

---
## 4. SubmitShare (Delegated Mode - Empty payoutOutputs)

- **Payload Size**: 80 bytes (10 words)
- **4-Byte BE Length Prefix**: `0x00000050` (`00000050`)
- **Total Framed Wire Size**: 84 bytes

### Full Framed Wire Hex

```hex
0000005000000000090000000000000001000100030000000000000000000000
03000200530000007856341265000000000000000af153650020002005000000
2200000005000000060000000102030400000000
```

### Deconstructed Word-by-Word Breakdown

| Word | Bytes | 64-bit Hex (LE) | Byte Sequence | Annotation |
|:---:|:---:|:---|:---|:---|
| Prefix | -4..-1 | `0x00000050` | `00 00 00 50` | **Transport Frame Length Prefix** (Big-Endian `80` bytes) |
| Word  0 |   0..  7 | `0x0000000900000000` | `00 00 00 00 09 00 00 00` | **Stream Header**: Single segment, `seg0_words = 9` (0x09) |
| Word  1 |   8.. 15 | `0x0001000100000000` | `00 00 00 00 01 00 01 00` | **Root Struct Pointer**: points to `StratumMessage` (data=1, ptr=1, offset=0) |
| Word  2 |  16.. 23 | `0x0000000000000003` | `03 00 00 00 00 00 00 00` | **StratumMessage Union Data**: discriminant = `3` (`submitShare`) |
| Word  3 |  24.. 31 | `0x0002000300000000` | `00 00 00 00 03 00 02 00` | **StratumMessage Struct Pointer**: points to `SubmitShare` struct (data=3, ptr=2, offset=0) |
| Word  4 |  32.. 39 | `0x1234567800000053` | `53 00 00 00 78 56 34 12` | **SubmitShare Data Word 0**: `shareId = 83` (bytes 0..3), `nonce = 0x12345678` (bytes 4..7) |
| Word  5 |  40.. 47 | `0x0000000000000065` | `65 00 00 00 00 00 00 00` | **SubmitShare Data Word 1**: `jobId = 101` (uint64) |
| Word  6 |  48.. 55 | `0x200020006553f10a` | `0a f1 53 65 00 20 00 20` | **SubmitShare Data Word 2**: `ntime = 1700000010` (bytes 0..3), `version = 0x20002000` (bytes 4..7) |
| Word  7 |  56.. 63 | `0x0000002200000005` | `05 00 00 00 22 00 00 00` | **scriptSigTail Pointer**: List(1-byte, Data, len=4), offset=1 (Word 9) |
| Word  8 |  64.. 71 | `0x0000000600000005` | `05 00 00 00 06 00 00 00` | **payoutOutputs Pointer**: Empty list (`count=0`, element size POINTER=6) |
| Word  9 |  72.. 79 | `0x0000000004030201` | `01 02 03 04 00 00 00 00` | **scriptSigTail Data**: `0x01, 0x02, 0x03, 0x04` padded to 8 bytes |

---
## 5. SubmitShare (Decentralized / Solo Mode - With Payout Output)

- **Payload Size**: 128 bytes (16 words)
- **4-Byte BE Length Prefix**: `0x00000080` (`00000080`)
- **Total Framed Wire Size**: 132 bytes

### Full Framed Wire Hex

```hex
00000080000000000f0000000000000001000100030000000000000000000000
03000200540000007956341265000000000000000af153650020002005000000
22000000050000000e00000001020304000000000100000012010000205fa012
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
| Word  3 |  24.. 31 | `0x0002000300000000` | `00 00 00 00 03 00 02 00` | **StratumMessage Struct Pointer**: points to `SubmitShare` struct (data=3, ptr=2, offset=0) |
| Word  4 |  32.. 39 | `0x1234567900000054` | `54 00 00 00 79 56 34 12` | **SubmitShare Data Word 0**: `shareId = 84` (bytes 0..3), `nonce = 0x12345679` (bytes 4..7) |
| Word  5 |  40.. 47 | `0x0000000000000065` | `65 00 00 00 00 00 00 00` | **SubmitShare Data Word 1**: `jobId = 101` (uint64) |
| Word  6 |  48.. 55 | `0x200020006553f10a` | `0a f1 53 65 00 20 00 20` | **SubmitShare Data Word 2**: `ntime = 1700000010` (bytes 0..3), `version = 0x20002000` (bytes 4..7) |
| Word  7 |  56.. 63 | `0x0000002200000005` | `05 00 00 00 22 00 00 00` | **scriptSigTail Pointer**: List(1-byte, Data, len=4), offset=1 (Word 9) |
| Word  8 |  64.. 71 | `0x0000000e00000005` | `05 00 00 00 0e 00 00 00` | **payoutOutputs Pointer**: List(POINTER=6, count=1), offset=1 (Word 10) |
| Word  9 |  72.. 79 | `0x0000000004030201` | `01 02 03 04 00 00 00 00` | **scriptSigTail Data**: `0x01, 0x02, 0x03, 0x04` padded to 8 bytes |
| Word 10 |  80.. 87 | `0x0000011200000001` | `01 00 00 00 12 01 00 00` | **payoutOutputs[0] Pointer**: List(1-byte, Data, len=34), offset=0 (Word 11) |
| Word 11 |  88.. 95 | `0x0000000012a05f20` | `20 5f a0 12 00 00 00 00` | **payoutOutputs[0] TxOut (bytes 0..7)**: `312500000 sats` (0x12a05f20 in LE) |
| Word 12 |  96..103 | `0x1111111114a97619` | `19 76 a9 14 11 11 11 11` | **payoutOutputs[0] TxOut (bytes 8..15)**: `0x19` (script len=25) + `0x76a914` (OP_DUP OP_HASH160 20B) |
| Word 13 | 104..111 | `0x1111111111111111` | `11 11 11 11 11 11 11 11` | **payoutOutputs[0] TxOut (bytes 16..23)**: 20-byte pubkey hash bytes |
| Word 14 | 112..119 | `0x1111111111111111` | `11 11 11 11 11 11 11 11` | **payoutOutputs[0] TxOut (bytes 24..31)**: 20-byte pubkey hash bytes |
| Word 15 | 120..127 | `0x000000000000ac88` | `88 ac 00 00 00 00 00 00` | **payoutOutputs[0] TxOut (bytes 32..33)**: `0x88ac` (OP_EQUALVERIFY OP_CHECKSIG) padded with zeroes |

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

---

## 8. JSON Companion Test Vectors (Informative)

This section provides canonical JSON representations and annotated downstream `_meta` payloads corresponding to the binary test vectors above, conforming to [Appendix C of the BIP](../bip-stratum-local.md#appendix-c-companion-http-json-observability-stream-informative).

### 8.1 MiningJob JSON (Corresponds to Binary Test Vector 3)

Below is the canonical JSON representation of **Test Vector 3 (`MiningJob`)**, including the non-normative downstream `_meta` annotations:

```json
{
  "miningJob": {
    "jobId": "101",
    "cleanJobs": true,
    "versionRollingMask": 536862720,
    "version": 536870912,
    "prevHash": "ab948491071265ad552351d0ad625745668da54b017201000000000000000000",
    "nbits": 386247319,
    "minNtime": 1700000000,
    "height": 840000,
    "txCount": 3482,
    "feesSats": "50000000",
    "merklePath": [
      "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
    ],
    "totalRewardSats": "362500000",
    "unallocatedRewardSats": "362500000",
    "scriptSigHead": "0320a107",
    "requiredOutputs": [
      "0000000000000000266a24aa21a9ed0000000000000000000000000000000000000000000000000000000000000000"
    ],
    "_meta": {
      "blockHash": "0000000000000000000172014ba58d66455762add0512355ad651207918494ab",
      "networkDifficulty": "73.20 T",
      "versionHex": "0x20000000",
      "versionRollingMaskHex": "0x1fffe000",
      "minNtimeIso": "2023-11-14T22:13:20Z",
      "subsidyBtc": "3.12500000",
      "feesBtc": "0.50000000",
      "totalRewardBtc": "3.62500000",
      "unallocatedRewardBtc": "3.62500000",
      "decodedOutputs": [
        {
          "type": "witnessCommitment",
          "valueSats": "0",
          "valueBtc": "0.00000000",
          "commitment": "aa21a9ed00000000000000000000000000000000000000000000000000000000"
        }
      ]
    }
  }
}
```

### 8.2 RegisterResponse JSON (Corresponds to Binary Test Vector 2)

```json
{
  "registerResponse": {
    "status": "accepted",
    "serverAgent": "ready",
    "sessionId": 42,
    "scriptSigBody": "010203",
    "initialTarget": "0000000000000000000000000000000000000000000000000000000000000100",
    "maxScriptSigLen": 100,
    "rejectReason": "",
    "networkMagic": 3652501241,
    "_meta": {
      "networkName": "mainnet",
      "networkMagicHex": "0xd9b4bef9",
      "difficulty": 65536.0
    }
  }
}
```

### 8.3 SetTarget JSON (Corresponds to Binary Test Vector 7)

```json
{
  "setTarget": {
    "target": "0000000000000000000000000000000000000000000000000000000000000100",
    "_meta": {
      "difficulty": 65536.0
    }
  }
}
```

### 8.4 ShareResponse JSON (Corresponds to Binary Test Vector 6)

```json
{
  "shareResponse": {
    "shareId": 84,
    "jobId": "101",
    "status": "accepted",
    "reason": "valid",
    "blockFound": false,
    "_meta": {
      "statusDescription": "Share accepted"
    }
  }
}
```


