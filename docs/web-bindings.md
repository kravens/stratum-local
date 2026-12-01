# Stratum Local Web & Monitoring Bindings (Informative)

This document specifies optional browser WebSocket transports and companion HTTP/JSON interfaces for the **Stratum Local** protocol ([BIP Stratum Local](../spec/bip-stratum-local.md)).

Production mining hardware communicates strictly via unpacked binary Cap'n Proto over Direct Framed TCP (`stratum-local://`, `stratum-local+tls://`) or UDP Multicast (`stratum-local+mcast://`) ([Appendix A of the BIP](../spec/bip-stratum-local.md#appendix-a-optional-transport-bindings--uri-schemes)). This auxiliary specification enables web browsers, monitoring dashboards (such as Umbrel, Start9, Bitaxe WebUI), mobile applications, and development scripts to interface with companion daemons (`sl-server`) without requiring native raw TCP sockets or binary Cap'n Proto compilation.

> **Audience:** Dashboard, node-appliance UI (Umbrel, Start9), and web-app developers integrating with `sl-observer` (`ws://`, REST, Prometheus). Hardware miner firmware uses Direct Framed TCP instead ([Minimal Embedded Profile](embedded-profile.md)).

---

## 1. Web Transport Bindings (`stratum-local+ws://`, `stratum-local+wss://`)

For web browsers, monitoring dashboards, proxy gateways, and environments where raw TCP sockets cannot be opened directly, implementations MAY optionally support a Binary WebSocket transport binding:

| URI Scheme | Transport Protocol | Default Port | Description |
| :--- | :--- | :--- | :--- |
| `stratum-local+ws://[user@]host[:port][/path]` | Binary WebSocket | `80` | Cleartext WebSocket transport for local web browsers and proxies. |
| `stratum-local+wss://[user@]host[:port][/path]` | Binary WebSocket (TLS) | `443` | Secure WebSocket transport for remote web dashboards and WAN proxies. |

* **Default URI Ports:** The default ports above match [BIP Appendix A.0](../spec/bip-stratum-local.md#a0-uri-schemes--transport-identification) and apply when a URI omits the port.
* **Gateway Listener Ports:** The standalone dashboard gateway (`sl-observer`) listens on port `8080` by default, so local URIs normally name the port explicitly (for example `stratum-local+ws://umbrel.local:8080/ws/capnp`). Secure WebSocket connections are typically terminated by a reverse proxy on port `443` that forwards to the gateway.
* **Subprotocol Negotiation:** Clients MUST initiate an HTTP/1.1 Upgrade handshake requesting subprotocol `stratum-local` ([BIP Appendix A.3](../spec/bip-stratum-local.md#a3-optional-web--gateway-distribution-websocket-transport-stratum-localws-stratum-localwss)). Servers MUST verify and echo this subprotocol token:
  ```http
  Sec-WebSocket-Protocol: stratum-local
  ```
* **Framing:** Unpacked Cap'n Proto binary messages MUST be transmitted as **Binary Data Frames** (WebSocket opcode `0x2`). Each binary frame encapsulates exactly one **unpacked** Cap'n Proto `StratumMessage`. Frame length demarcations are provided natively by WebSocket frame headers; the 4-byte length prefix used in Direct Framed TCP MUST NOT be included inside WebSocket frames. Binary miner sessions negotiated with `stratum-local` SHOULD reject Text frames (opcode `0x1`) with close code `1003` (Unsupported Data), unless the server supports dual-opcode auto-detection ([Section 3.2](#32-dual-opcode-policy--auto-detection)).
* **Keepalives:** Standard WebSocket Ping (`0x9`) and Pong (`0xA`) control frames MUST be supported.
* **Security:** WebSocket connections routed across untrusted networks or the public internet MUST use TLS (`stratum-local+wss://`, default port `443`).

---

## 2. Companion JSON Streaming & REST Telemetry

To eliminate client-side Cap'n Proto dependencies for web dashboards, companion daemons optionally expose a companion JSON streaming and polling interface.

| Protocol | Route / Endpoint | Framing & Opcode | Subprotocol Token | Direction | Purpose |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Web Dashboard** | `GET /` (or `/index.html`) | HTTP `200 OK`<br>`text/html` | N/A | Server → Browser (GET) | Embedded minimal block template dashboard built from `web/index.html`. |
| **JSON WebSocket** | `ws://host:8080/ws/json`<br>(or `wss://host/ws/json` via a TLS reverse proxy) | Opcode `0x1` (UTF-8 Text Frame) | Optional (e.g. `stratum-local-json` or `stratum-local.json.v1`) | Bidirectional (Server-broadcast default) | Real-time candidate block templates, difficulty updates, and share submission responses. |
| **REST Polling** | `GET /job.json` | HTTP `200 OK`<br>`application/json` | N/A | Server → Client (GET) | Periodic template polling, healthchecks, and CLI scraping (`curl`). |
| **Status Telemetry** | `GET /status` | HTTP `200 OK`<br>`application/json` | N/A | Server → Client (GET) | Service telemetry (active clients, tip height, accepted/rejected shares). |

### 2.1 Transcoding Rules

Stratum Local JSON messages follow the official Cap'n Proto JSON codec specification (`libcapnp-json.so`) with the following protocol-level rule for binary byte slices (`Data`):

* **Hexadecimal `Data` Encoding:** Rather than default decimal integer arrays (`[0..255]`), all `Data` fields are serialized and deserialized as lowercase hexadecimal strings without a `0x` prefix in **consensus wire order** (for example, `"prevHash": "ab948491071265ad552351d0ad625745668da54b017201000000000000000000"`).

### 2.2 Mining Policy over JSON

While the JSON WebSocket supports the full protocol lifecycle, companion daemons SHOULD default to template broadcast mode and MAY require administrative activation (`--accept-shares`) to accept share submissions over JSON.

---

## 3. Endpoints & Transport Multiplexing

### 3.1 Port & Transport Multiplexing

Companion daemons MAY serve Direct Framed TCP, Binary WebSockets, JSON WebSockets, and HTTP REST on the same TCP port (`3332` for cleartext, `4332` for TLS) via HTTP Upgrade detection. Alternatively, standalone companion daemons (`sl-observer`) bind WebSockets and HTTP to a dedicated web port (`8080` by default), with TLS/WSS typically terminated by a reverse proxy on `443`.

### 3.2 Dual-Opcode Policy & Auto-Detection

Unpacked Cap'n Proto binary messages use **Binary Data Frames** (opcode `0x2`), while JSON companion messages use **Text Data Frames** (opcode `0x1`). Servers MAY support both formats on the same WebSocket connection via opcode auto-detection, or MAY negotiate formats during the handshake using `Sec-WebSocket-Protocol`:
* `stratum-local`: Mandates Binary Data Frames (opcode `0x2`).
* `/ws/json` route: Mandates Text Data Frames (opcode `0x1`). Subprotocol token is optional and echoed if provided.

If a server restricts a connection to a single format, it SHOULD reject mismatched frame opcodes with close code `1003` (Unsupported Data).

---

## 4. Derived Annotations (`_meta` Dictionary)

To provide human-readable representations (byte-reversed block hashes, difficulty floats, Bech32 addresses) without altering the canonical Cap'n Proto schema, companion daemons MAY attach a non-normative `_meta` object to downstream messages.

`_meta` is strictly a downstream (server-to-client) enrichment. Clients MUST NOT include `_meta` properties when submitting messages upstream to the server; any submitted `_meta` is ignored by the server decoder.

### Standard Downstream `_meta` Fields

| Parent Message | `_meta` Field | Type | Description |
| :--- | :--- | :--- | :--- |
| `MiningJob` | `blockHash` | String (Hex) | RPC display order (byte-reversed, big-endian) of `prevHash` with leading zeros first. |
| `MiningJob` | `networkDifficulty` | String | Human-readable network difficulty derived from `nbits` (e.g., `"92.67 T"`). |
| `MiningJob` | `versionHex` | String (Hex) | Hexadecimal representation of base `version` (e.g., `"0x20000000"`). |
| `MiningJob` | `versionRollingMaskHex` | String (Hex) | Hexadecimal representation of BIP 323 rollable mask (e.g., `"0x1fffffe0"`). |
| `MiningJob` | `ntimeIso` | String (ISO 8601) | UTC timestamp string of block template `ntime` (e.g., `"2026-10-04T12:00:00Z"`). |
| `MiningJob` | `totalRewardBtc` | String (Decimal) | Decimal string of total candidate block reward (`totalSats`) formatted in BTC (e.g., `"3.62500000"`). |
| `MiningJob` | `unallocatedRewardBtc` | String (Decimal) | Decimal string of unallocated satoshis (`unallocatedSats`) formatted in BTC (e.g., `"3.62500000"`). |
| `MiningJob` | `poolGraffiti` | String (ASCII) | Printable ASCII string extracted from `scriptSigHead` or `templateGraffiti` (omitted if empty or non-ASCII). |
| `MiningJob` | `decodedOutputs` | List(Object) | Parsed array of `templateVouts`: `{ "type", "valueSats", "valueBtc", "address" (Bech32/Base58, if spendable), "commitment" (Hex, if OP_RETURN) }`. |
| `RegisterResponse` | `networkName` | String | Human-readable network name derived from `networkMagic` (e.g., `"mainnet"`, `"testnet4"`, `"signet"`, `"regtest"`). |
| `RegisterResponse` | `networkMagicHex` | String (Hex) | Hexadecimal representation of the 32-bit `networkMagic` value (e.g., `"0xd9b4bef9"`). |
| `SetTarget` | `difficulty` | Float | Floating-point share difficulty relative to Diff-1 (`diff = target_1 / target`). |
| `ShareResponse` | `statusDescription` | String | Human-readable diagnostic description of `status`. |
| `ShareResponse` | `shareHash` | String (Hex) | Byte-reversed double-SHA256 candidate header hash achieving the share target (when evaluated). |

---

## 5. Web Security & CSWSH Mitigation

Because WebSockets bypass browser Same-Origin Policy, daemons implementing `/ws/json` MUST inspect the HTTP `Origin` header during handshake:
* Missing `Origin` headers (CLI tools, `curl`, native scripts) and requests from `localhost`, `127.0.0.1`, `[::1]`, or whitelisted local domains (e.g., `*.local`, `umbrel.local`) MUST be permitted.
* Unrecognized third-party web domains (e.g., `https://malicious-site.example`) MUST be rejected immediately with HTTP `403 Forbidden`.
* Daemons SHOULD enforce a maximum binary frame size of 1 MiB (`MAX_FRAME_SIZE`, or 4 MiB on hex-encoded JSON routes) and rate-limit connection handshakes on JSON routes.

---

## 6. JSON Companion Test Vectors (Informative)

This section provides canonical JSON representations and annotated downstream `_meta` payloads corresponding to the binary test vectors in [`test-vectors.md`](../spec/bip-stratum-local/test-vectors.md).

### 6.1 MiningJob JSON (Corresponds to Binary Test Vector 3)

Below is the canonical JSON representation of **Test Vector 3 (`MiningJob`)**, including the non-normative downstream `_meta` annotations:

```json
{
  "miningJob": {
    "jobId": 101,
    "versionRollingMask": 536870880,
    "coinbaseVersion": 2,
    "coinbaseSequence": 4294967295,
    "coinbaseLockTime": 0,
    "scriptSigHead": "0320a107534cff",
    "templateGraffiti": "",
    "scriptSigTail": "",
    "templateVoutCount": 1,
    "templateVouts": "0000000000000000266a24aa21a9ed0000000000000000000000000000000000000000000000000000000000000000",
    "merklePath": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaabbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
    "version": 536870912,
    "prevHash": "ab948491071265ad552351d0ad625745668da54b017201000000000000000000",
    "ntime": 1700000000,
    "nbits": 386247319,
    "height": 840000,
    "totalSats": "362500000",
    "unallocatedSats": "362500000",
    "txCount": 4,
    "coinbaseWeightBudget": 8000,
    "graffitiBudget": 32,
    "scriptSigLen": 0,
    "_meta": {
      "blockHash": "0000000000000000000172014ba58d66455762add0512355ad651207918494ab",
      "networkDifficulty": "73.20 T",
      "versionHex": "0x20000000",
      "versionRollingMaskHex": "0x1fffffe0",
      "ntimeIso": "2023-11-14T22:13:20Z",
      "totalRewardBtc": "3.62500000",
      "unallocatedRewardBtc": "3.62500000",
      "decodedOutputs": [
        {
          "type": "witnessCommitment",
          "valueSats": "0",
          "valueBtc": "0.00000000",
          "commitment": "0000000000000000000000000000000000000000000000000000000000000000"
        }
      ]
    }
  }
}
```

### 6.2 RegisterResponse JSON (Corresponds to Binary Test Vector 2)

```json
{
  "registerResponse": {
    "status": "accepted",
    "serverIdentity": "pool01",
    "serverAgent": "ready",
    "networkMagic": 3652501241,
    "sessionExtranonce": "01020304",
    "rejectReason": "",
    "_meta": {
      "networkName": "mainnet",
      "networkMagicHex": "0xd9b4bef9"
    }
  }
}
```

### 6.3 SetTarget JSON (Corresponds to Binary Test Vector 7)

```json
{
  "setTarget": {
    "target": "0000000000000000000000000000000000000000000000000000000000000100",
    "_meta": {
      "difficulty": 1.5258556e-05
    }
  }
}
```

### 6.4 ShareResponse JSON (Corresponds to Binary Test Vector 6)

```json
{
  "shareResponse": {
    "shareId": 84,
    "jobId": 101,
    "status": "accepted",
    "blockFound": false,
    "reason": "",
    "_meta": {
      "statusDescription": "Share accepted"
    }
  }
}
```
