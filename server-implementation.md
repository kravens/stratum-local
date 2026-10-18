# Stratum Local Server Implementation Guide (`stratum-locald`)

This document provides technical implementation specifications and architectural patterns for engineering a production-grade Stratum Local companion daemon (`stratum-locald`). It covers the dual binary/JSON transport architecture, `libcapnp-json` integration, the `MetaEnricher` decoding pipeline, scriptPubKey pattern matching, web security controls, consensus pre-validation caching via Bitcoin Core IPC, and non-custodial fee injection.

---

## 1. High-Level Daemon Architecture

The companion daemon bridges Bitcoin Core's internal node IPC (`interfaces::Mining`) with local mining hardware and web observability clients:

```
                              +---------------------------------------+
                              |      Bitcoin Core Full Node (v28+)    |
                              |  (interfaces::Mining via UNIX Socket) |
                              +---------------------------------------+
                                                  |
                                                  | IPC: mining.capnp
                                                  v
+----------------------------------------------------------------------------------------------------+
|                                    stratum-locald Daemon                                           |
|                                                                                                    |
|  +---------------------+        +-------------------------+        +----------------------------+  |
|  | Template Manager    | <----> | Coinbase & PoW Engine   | <----> | Session & Partition Table  |  |
|  | (Block tracking)    |        | (checkBlock validation) |        | (scriptSigBody allocation) |  |
|  +---------------------+        +-------------------------+        +----------------------------+  |
|             |                                                                     |                |
|             v                                                                     v                |
|  +----------------------------------------------------------------------------------------------+  |
|  | Canonical Wire Message Builder (bip-stratum-local/stratum.capnp)                             |  |
|  +----------------------------------------------------------------------------------------------+  |
|             |                                                                     |                |
|             | (Lossless Binary Frame)                         (Lossless JSON)     |                |
|             v                                                                     v                |
|  +----------------------+                                         +-----------------------------+  |
|  | Unpacked Wire Engine |                                         | capnp::JsonCodec            |  |
|  +----------------------+                                         +-----------------------------+  |
|             |                                                                     |                |
|             |                                                                     v                |
|             |                                                     +-----------------------------+  |
|             |                                                     | MetaEnricher (Bech32 / Hex) |  |
|             |                                                     +-----------------------------+  |
|             |                                                                     |                |
|             v                                                                     v                |
|  +-------------------------------------+               +----------------------------------------+  |
|  | Raw Mining Transports (Ports 3332)  |               | HTTP & WebSocket Transports (Port 8080)|  |
|  |  * Framed TCP (stratum+tcp://)      |               |  * Binary WS (/ws/capnp, Opcode 0x2)   |  |
|  |  * UDP Multicast (stratum+mcast://) |               |  * JSON WS (/ws/json, Opcode 0x1)      |  |
|  |  * TLS TCP (4332, stratum+tcps://)  |               |  * REST: GET /job.json (HTTP 200)      |  |
|  |                                     |               |  * WSS TLS: 8443                       |  |
|  |                                     |               |  * CSWSH Origin Security Filter        |  |
|  +-------------------------------------+               +----------------------------------------+  |
+----------------------------------------------------------------------------------------------------+
             |                                                                     |
             v                                                                     v
  [ ASIC Hardware / Bitaxe ]                                          [ Web Dashboards / Grafana ]
```

---

## 2. Multi-Transport Listener & Port Strategy

The daemon supports two listener binding modes:

### Mode A: Dedicated Ports (Layer 4 vs. Layer 7 Separation - Recommended)
Separates raw Layer 4 socket streaming from Layer 7 HTTP/WebSocket framing, ensuring compatibility with standard network architectures and reverse proxies without packet inspection:
* **Port `3332` (Raw Cleartext Mining):** Listens strictly for Direct Framed TCP (`stratum+tcp://`) and UDP Multicast.
* **Port `4332` (Raw TLS Mining):** Listens strictly for TLS-encapsulated Framed TCP (`stratum+tcps://`).
* **Port `8080` / `8443` (Unified HTTP & WebSockets via stratum-ws-proxy):** Serves all Layer 7 HTTP-based interfaces on standard web proxy ports (default `8080` for cleartext WS/HTTP, `8443` for TLS/WSS) via URL routing:
  * **Binary WebSockets:** `/` or `/ws/capnp` (opcode `0x2`, subprotocol `stratum-local`) for browser-based miners.
  * **JSON WebSockets:** `/ws/json` (opcode `0x1`, optional subprotocol) for observability dashboards.
  * **HTTP REST:** `GET /job.json` for template polling and healthchecks.
  * **Web Security:** Origin validation for Cross-Site WebSocket Hijacking (CSWSH) protection.

### Mode B: Single-Port Multiplexing (Port `3332`)
A single TCP socket on port `3332` inspects the initial 4 bytes of an incoming connection:
1. **Direct Framed TCP:** The first 4 bytes are a big-endian UInt32 length prefix (typically small, e.g., `0x00000045`).
2. **HTTP / WebSocket Upgrade:** The first 4 bytes match the ASCII sequence `GET ` (`0x47 0x45 0x54 0x20`). The connection is routed to the HTTP/WebSocket engine.

---

## 3. Cap'n Proto JSON Transcoding Pipeline

### 3.1 Initializing `capnp::JsonCodec`

The daemon links `libcapnp-json.so` and includes `<capnp/compat/json.h>`:

```cpp
#include <capnp/compat/json.h>
#include <capnp/message.h>
#include "stratum.capnp.h"

class JsonTranscoder {
public:
    JsonTranscoder() {
        // Enforce minimal whitespace for streaming efficiency
        codec.setPrettyPrint(false);
        
        // Ignore unknown/derived fields during decode to support _meta
        codec.setRejectUnknownFields(false);
        
        // Register custom handler for Cap'n Proto Data slices (Hexadecimal)
        registerHexDataHandler();
    }

    // Lossless encode to JSON text
    kj::String encodeMessage(const stratum::capnp::StratumMessage::Reader& msg) {
        return codec.encode(msg);
    }

    // Lossless decode from JSON text back into Cap'n Proto builder
    void decodeMessage(kj::ArrayPtr<const char> jsonText, 
                       stratum::capnp::StratumMessage::Builder& builder) {
        codec.decode(jsonText, builder);
    }

private:
    capnp::JsonCodec codec;
    void registerHexDataHandler();
};
```

### 3.2 Canonical Wire Hex Handler for `capnp::Data`
By default, `capnp::JsonCodec` serializes `Data` as an array of decimal integers (`[0, 255, ...]`). The daemon overrides this behavior by registering a custom `JsonCodec::Handler` for `capnp::Data`:
* **Encoding:** Formats bytes as a contiguous lowercase hex string without `0x` prefix.
* **Decoding:** Parses a hex string back into raw bytes, writing directly into the `capnp::Data::Builder`.
* **Endianness Invariant:** Byte slices (`prevHash`, `initialTarget`, `scriptSigHead`) MUST remain in **consensus wire order**. Byte reversal is strictly reserved for the `_meta` layer.

---

## 4. The `MetaEnricher` Engine

The `MetaEnricher` inspects the canonical `MiningJob` and generates the informative `_meta` JSON object.

### 4.1 Block Hash Inversion (`prevHash` $\to$ `_meta.blockHash`)
Consensus wire order is little-endian (leading zeros appear at the end). The `MetaEnricher` reverses the 32-byte sequence to produce standard RPC / block explorer display order:

```cpp
std::string toRpcDisplayHash(kj::ArrayPtr<const kj::byte> prevHashWire) {
    if (prevHashWire.size() != 32) return "";
    std::string reversedHex;
    reversedHex.reserve(64);
    
    // Reverse byte-by-byte (from index 31 down to 0)
    for (int i = 31; i >= 0; --i) {
        char buf[3];
        snprintf(buf, sizeof(buf), "%02x", prevHashWire[i]);
        reversedHex.append(buf);
    }
    return reversedHex; // Leading zeros now appear at index 0
}
```

### 4.2 Network Difficulty Calculation (`nbits` $\to$ `_meta.networkDifficulty`)
The 32-bit compact target format `nbits` (`0x18058436`) encodes a 256-bit target:
$$\text{target} = \text{mantissa} \times 256^{(\text{exponent} - 3)}$$
Where:
* $\text{exponent} = \text{nbits} \gg 24$
* $\text{mantissa} = \text{nbits} \ \& \ \text{0x007FFFFF}$

The difficulty relative to Diff-1 ($\text{target}_1 = \text{0x00000000FFFF0000} \dots$) is:
$$\text{diff} = \frac{\text{0xFFFF} \times 256^{29}}{\text{target}}$$

The daemon formats values above $10^{12}$ with suffix `T` (Trillion) or `P` (Petahash):
```cpp
std::string formatNetworkDifficulty(uint32_t nbits) {
    double diff = calculateDifficultyFromNbits(nbits);
    char buf[32];
    if (diff >= 1e12) {
        snprintf(buf, sizeof(buf), "%.2f T", diff / 1e12);
    } else if (diff >= 1e9) {
        snprintf(buf, sizeof(buf), "%.2f G", diff / 1e9);
    } else {
        snprintf(buf, sizeof(buf), "%.2f", diff);
    }
    return std::string(buf);
}
```

### 4.3 ScriptPubKey Decoder & Address Formatter (`_meta.decodedOutputs`)

For every serialized `TxOut` in `MiningJob.requiredOutputs`:
1. Parse the 8-byte little-endian satoshi value:
   $$\text{valueSats} = \text{uint64\_t}(b_0 \,|\, (b_1 \ll 8) \,|\, \dots \,|\, (b_7 \ll 56))$$
2. Read the CompactSize varint script length.
3. Match the `scriptPubKey` against standard Bitcoin consensus patterns:

```cpp
struct DecodedOutput {
    std::string type;
    uint64_t valueSats;
    std::string valueBtc;
    std::string address;     // Bech32, Bech32m, or Base58Check
    std::string commitment;  // Raw hex data for OP_RETURN
};

DecodedOutput parseTxOut(const uint8_t* data, size_t len) {
    DecodedOutput out;
    if (len < 9) return out;

    // 1. Read 8-byte value
    uint64_t sats = 0;
    memcpy(&sats, data, 8);
    out.valueSats = sats;
    
    char btcBuf[32];
    snprintf(btcBuf, sizeof(btcBuf), "%.8f", (double)sats / 1e8);
    out.valueBtc = btcBuf;

    // 2. Read CompactSize script length
    size_t scriptOffset = 8;
    uint64_t scriptLen = readCompactSize(data, len, scriptOffset);
    const uint8_t* script = data + scriptOffset;

    // 3. Pattern Matching
    // SegWit Commitment: OP_RETURN (0x6a) 0x24 0xaa 0x21 0xa9 0xed...
    if (scriptLen == 38 && script[0] == 0x6a && script[1] == 0x24 &&
        memcmp(script + 2, "\xaa\x21\xa9\xed", 4) == 0) {
        out.type = "witnessCommitment";
        out.commitment = toHex(script + 6, 32);
        return out;
    }

    // P2WPKH: 0x00 0x14 <20-byte keyhash>
    if (scriptLen == 22 && script[0] == 0x00 && script[1] == 0x14) {
        out.type = "p2wpkh";
        out.address = bech32::encode("bc", 0, script + 2, 20);
        return out;
    }

    // P2TR: 0x51 0x20 <32-byte pubkey>
    if (scriptLen == 34 && script[0] == 0x51 && script[1] == 0x20) {
        out.type = "p2tr";
        out.address = bech32m::encode("bc", 1, script + 2, 32);
        return out;
    }

    // P2PKH: OP_DUP OP_HASH160 0x14 <20-byte keyhash> OP_EQUALVERIFY OP_CHECKSIG
    if (scriptLen == 25 && script[0] == 0x76 && script[1] == 0xa9 && script[2] == 0x14 &&
        script[23] == 0x88 && script[24] == 0xac) {
        out.type = "p2pkh";
        out.address = base58::encodeCheck(0x00, script + 3, 20);
        return out;
    }

    // P2SH: OP_HASH160 0x14 <20-byte scripthash> OP_EQUAL
    if (scriptLen == 23 && script[0] == 0xa9 && script[1] == 0x14 && script[22] == 0x87) {
        out.type = "p2sh";
        out.address = base58::encodeCheck(0x05, script + 2, 20);
        return out;
    }

    out.type = "unknown";
    return out;
}
```

---

## 5. Web Security & CSWSH Filter Implementation

Because WebSockets are exempt from standard Same-Origin Policy (SOP), the HTTP server **must** implement origin filtering on the `/ws/json` route:

```cpp
bool handleWebSocketUpgrade(const HttpRequest& req, HttpResponse& res, const Config& config) {
    // 1. Check Subprotocol (optional on /ws/json, required canonical 'stratum-local' on /ws)
    auto subprotocol = req.getHeader("Sec-WebSocket-Protocol");
    if (req.path == "/ws" || req.path == "/ws/capnp") {
        if (!subprotocol.empty() && subprotocol.find("stratum-local") == std::string::npos) {
            res.setStatus(400, "Bad Request: Sec-WebSocket-Protocol stratum-local required");
            return false;
        }
    }

    // 2. Validate Origin (Cross-Site WebSocket Hijacking Mitigation)
    auto origin = req.getHeader("Origin");
    if (!origin.empty()) {
        bool allowed = false;
        
        // Always allow localhost and loopback interfaces
        if (origin.starts_with("http://localhost") || 
            origin.starts_with("http://127.0.0.1") ||
            origin.starts_with("http://[::1]")) {
            allowed = true;
        }
        
        // Check configured domain whitelist (e.g. *.local, umbrel.local)
        for (const auto& domain : config.allowedWebOrigins) {
            if (origin == domain || origin.ends_with("." + domain)) {
                allowed = true;
                break;
            }
        }

        if (!allowed) {
            // Reject unauthorized third-party cross-site connections
            res.setStatus(403, "Forbidden Origin");
            return false;
        }
    }

    // Accept handshake and echo subprotocol if provided
    if (!subprotocol.empty()) {
        res.setHeader("Sec-WebSocket-Protocol", subprotocol);
    }
    res.upgradeToWebSocket();
    return true;
}
```

---

## 6. Bidirectional Share Submission Handling

The server controls whether `/ws/json` permits share submissions:

```cpp
void onWebSocketTextMessage(WebSocketConnection& conn, std::string_view textPayload) {
    if (!daemonConfig.enableJsonMining) {
        // Template broadcast-only mode: reject share submissions unless JSON mining is enabled
        conn.close(1008, "JSON mining disabled; use binary transport");
        return;
    }

    try {
        capnp::MallocMessageBuilder messageBuilder;
        auto stratumMsg = messageBuilder.initRoot<stratum::capnp::StratumMessage>();
        
        // Decode JSON into Cap'n Proto builder
        jsonTranscoder.decodeMessage(kj::arrayPtr(textPayload.data(), textPayload.size()), stratumMsg);

        if (stratumMsg.isSubmitShare()) {
            auto share = stratumMsg.getSubmitShare();
            
            // Execute proof-of-work share verification
            ShareVerificationResult result = powEngine.verifyShare(share);

            // Construct ShareResponse
            capnp::MallocMessageBuilder responseBuilder;
            auto respMsg = responseBuilder.initRoot<stratum::capnp::StratumMessage>();
            auto shareResp = respMsg.initShareResponse();
            shareResp.setShareId(share.getShareId());
            shareResp.setJobId(share.getJobId());
            shareResp.setStatus(result.status);
            shareResp.setReason(result.reason);
            shareResp.setBlockFound(result.blockFound);

            // Encode to JSON and send response
            kj::String responseJson = jsonTranscoder.encodeMessage(respMsg.asReader());
            conn.sendText(responseJson.cStr());

            // If block found, submit to Bitcoin Core IPC immediately
            if (result.blockFound) {
                miningIpc.submitBlock(result.solvedBlock);
            }
        }
    } catch (const kj::Exception& e) {
        conn.close(1007, "Invalid JSON StratumMessage payload");
    }
}
```

---

## 7. Consensus Pre-Validation via Node IPC

To detect coinbase formatting errors before solving a block, `stratum-locald` pre-validates candidate blocks using Bitcoin Core's `Mining.checkBlock(checkPow = false)` IPC interface.

### 7.1 Verification Flow & Rate-Limiting
To prevent full node validation bottlenecks, the daemon enforces caching across incoming shares:

1. **Validation Caching Key:**
   The server caches validation results keyed by:
   $$\text{ValidationKey} = \text{SHA256}(\text{jobId} \,||\, \text{scriptSigBody} \,||\, \text{minerVouts})$$
   In delegated fleet mode (`unallocatedRewardSats == 0`), `minerVouts` is empty, collapsing the key to $\text{ValidationKey} = \text{SHA256}(\text{jobId} \,||\, \text{scriptSigBody})$. Furthermore, since all workers under delegated fleet operation share identical server-defined outputs, the server may cache pre-validation across the entire fleet keyed simply by $\text{SHA256}(\text{jobId})$.

2. **First-Share Validation (Synchronous Verification):**
   Upon receiving the first share for a given `ValidationKey`, the server reconstructs the candidate block and submits it to Bitcoin Core for consensus validation with PoW checking disabled (`checkPow = false`). Core verifies transaction structure, BIP 34 height encoding, BIP 141 commitments, and subsidy bounds.

   The server completes this verification synchronously before transmitting `ShareResponse` (emitting exactly one `ShareResponse` per `shareId`). If valid, `ValidationKey` is cached as valid and the share is accepted. If invalid, `ValidationKey` is cached as invalid and the share is rejected with `ShareStatus.invalidCoinbase`.

3. **Subsequent Share Verification (Fast Path):**
   Subsequent shares matching an already-validated `ValidationKey` do not trigger node IPC calls. The server verifies the share locally:
   * **PoW Check:** $\text{SHA256d}(\text{header}) \le \text{workerTarget}$ (rejection: `lowDifficulty`)
   * **ScriptSig Bounds:** $\text{len}(\text{scriptSigHead}) + \text{len}(\text{scriptSigBody}) + \text{len}(\text{scriptSigTail}) \le \text{maxScriptSigLen}$ (rejection: `invalidCoinbase`)
   * **Coinbase Weight Budget Bounds:** $(\text{len}(\text{scriptSigTail}) + \text{len}(\text{minerVouts})) \times 4 \le \text{coinbaseWeightBudget}$ (rejection: `invalidCoinbase`)
   * **Version Roll Check:** $(\text{version} \oplus \text{job.version}) \ \& \ \sim\text{versionRollingMask} == 0$ (rejection: `invalidVersion`)
   * **Timestamp Check:** $\text{job.ntime} \le \text{ntime} \le (\text{systemTime} + 7200)$ (rejection: `invalidTime`)
   If `ValidationKey` is marked invalid in the cache, subsequent shares are rejected immediately on the local path with `ShareStatus.invalidCoinbase`.

4. **Local Structural Checks Before IPC:**
   Before transmitting candidate blocks across IPC via `checkBlock`, the server performs local structural validation (verifying CompactSize lengths, confirming $\sum \text{minerVouts} \le \text{unallocatedRewardSats}$, asserting that `minerVoutCount` matches the serialized `TxOut` count in `minerVouts`, asserting that total scriptSig length does not exceed `maxScriptSigLen`, and asserting that miner additions do not exceed `coinbaseWeightBudget` and candidate coinbase does not exceed consensus template reservation). Client submissions that fail local structural checks are rejected immediately without invoking node IPC.

5. **Verification Pipeline and IPC Resilience:**
   Share processing follows a strict ordered pipeline:
   1. *Local Structural & PoW Verification:* Verify basic wire limits, target difficulty, scriptSig length, version roll mask, and timestamps.
   2. *Cache Query:* If `ValidationKey` is already cached as valid, transmit `ShareResponse(status = accepted)` immediately on the fast path. If cached as invalid, reject with `ShareStatus.invalidCoinbase`.
   3. *Synchronous Node IPC Verification:* On a cache miss, invoke Bitcoin Core's `checkBlock(checkPow = false)` before transmitting `ShareResponse`. Caching the result ensures that node IPC latency (~1–3 ms) is incurred at most once per unique template.
   4. *IPC Unavailability Fallback:* If Bitcoin Core's IPC interface is temporarily unreachable or reconnecting, the server does not drop or reject valid worker shares. It evaluates the share on local structural checks alone and accepts it provisionally for accounting (or rejects with `ShareStatus.otherError` if strict node validation is mandated by server policy), while buffering any candidate solution blocks ($\text{hash} \le \text{nbits}$) for submission immediately upon IPC reconnection.

### 7.2 Solution Submission
When a share satisfies the network target ($\text{SHA256d}(\text{header}) \le \text{nbits}$):
1. The server reconstructs the full block with the extended witness coinbase and submits it to Bitcoin Core via `submitSolution()`.
2. Bitcoin Core validates consensus and relays the block across the P2P network.
3. The server returns `ShareResponse` with `blockFound = true`.

---

## 8. Non-Custodial Fee & Output Injection

Pools and intermediary proxies can inject coordination fee outputs into `MiningJob` while allowing miners to direct remaining block rewards:

1. **Fee Calculation:** For a fee rate $f$ on block reward $R_{\text{total}}$:
   $$V_{\text{fee}} = \lfloor R_{\text{total}} \times f \rfloor, \quad R_{\text{miner}} = R_{\text{total}} - V_{\text{fee}}$$
2. **Template Construction:** The server sets `totalRewardSats = R_total`, appends a serialized `TxOut` paying $V_{\text{fee}}$ into `templateVouts` (incrementing `templateVoutCount`), and sets `unallocatedRewardSats = totalRewardSats - \sum \text{templateVouts}[i].nValue` ($= R_{\text{miner}}$).
3. **Miner Output Construction:** The miner adds custom `minerVouts` satisfying $\sum \text{minerVouts}[j].nValue \le \text{unallocatedRewardSats}$ and specifies `minerVoutCount`.
4. **Consensus Invariance:**
   * **Witness Commitment Invariance (BIP 141):** The coinbase `wtxid` is defined as 32 zero bytes. Modifying coinbase outputs does not alter the witness root (`witnessRoot`).
   * **Merkle Path Invariance:** The coinbase transaction is Leaf 0. Modifying coinbase outputs changes $\text{hash}_0$ but leaves all intermediate sibling hashes in `merklePath` invariant.
   Proxies can therefore inject fee outputs by appending serialized `TxOut`s and adjusting `unallocatedRewardSats` with zero SHA-256 or Merkle tree recomputations.

---

## 9. Automated Test & Validation Scripts

### 9.1 Round-Trip CLI Verification
Ensure all protocol messages round-trip losslessly between unpacked binary and JSON:

```bash
#!/usr/bin/env bash
set -euo pipefail

SCHEMA="bip-stratum-local/stratum.capnp"

for bin_file in test_vectors/*.bin; do
    echo "Verifying $bin_file..."
    
    # 1. Binary -> JSON
    capnp convert binary:json "$SCHEMA" StratumMessage < "$bin_file" > /tmp/msg.json
    
    # 2. JSON -> Binary
    capnp convert json:binary "$SCHEMA" StratumMessage < /tmp/msg.json > /tmp/msg.bin
    
    # 3. Assert exact byte equivalence
    cmp "$bin_file" /tmp/msg.bin
    echo "  [PASS] Bit-exact match"
done
```

### 9.2 Web Client Testing via `curl` and `websocat`
```bash
# Test REST endpoint
curl -s http://localhost:8080/job.json | jq .miningJob._meta

# Test WebSocket live stream
websocat -H="Origin: http://localhost:8080" ws://localhost:8080/ws/json
```

