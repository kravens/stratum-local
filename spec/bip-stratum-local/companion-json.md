# Stratum Local Companion JSON Specification (Informative)

This document specifies the companion HTTP and JSON observability interface for the **Stratum Local** protocol ([BIP Stratum Local](../bip-stratum-local.md)).

While production mining hardware communicates strictly via unpacked binary Cap'n Proto over Direct Framed TCP ([Appendix A](../bip-stratum-local.md#appendix-a-transport-bindings--network-framing)), companion daemons optionally expose a companion JSON streaming and polling interface. This interface enables web dashboards (such as Umbrel, Start9, Bitaxe WebUI), mobile applications, and monitoring collectors to consume live telemetry without requiring native binary Cap'n Proto libraries.

---

## 1. Transcoding Rules

Stratum Local JSON messages follow the official Cap'n Proto JSON codec specification (`libcapnp-json.so`) with the following protocol-level rule for binary byte slices (`Data`):

* **Hexadecimal `Data` Encoding:** Rather than default decimal integer arrays (`[0..255]`), all `Data` fields are serialized and deserialized as lowercase hexadecimal strings without a `0x` prefix in **consensus wire order** (for example, `"prevHash": "ab948491071265ad552351d0ad625745668da54b017201000000000000000000"`).

---

## 2. Derived Annotations (`_meta` Dictionary)

To provide human-readable representations (byte-reversed block hashes, difficulty floats, Bech32 addresses) without altering the canonical Cap'n Proto schema, companion daemons MAY attach a non-normative `_meta` object to downstream messages.

`_meta` is strictly a downstream (server-to-client) enrichment. Clients MUST NOT include `_meta` properties when submitting messages upstream to the server; any submitted `_meta` is ignored by the server decoder.

### Standard Downstream `_meta` Fields

| Parent Message | `_meta` Field | Type | Description |
| :--- | :--- | :--- | :--- |
| `MiningJob` | `blockHash` | String (Hex) | RPC display order (byte-reversed, big-endian) of `prevHash` with leading zeros first. |
| `MiningJob` | `networkDifficulty` | String | Human-readable network difficulty derived from `nbits` (e.g., `"92.67 T"`). |
| `MiningJob` | `versionHex` | String (Hex) | Hexadecimal representation of base `version` (e.g., `"0x20000000"`). |
| `MiningJob` | `versionRollingMaskHex` | String (Hex) | Hexadecimal representation of BIP 320 rollable mask (e.g., `"0x1fffe000"`). |
| `MiningJob` | `minNtimeIso` | String (ISO 8601) | UTC timestamp string of `minNtime` (e.g., `"2026-10-04T12:00:00Z"`). |
| `MiningJob` | `subsidyBtc` | String (Decimal) | Decimal string of block subsidy formatted in BTC ($\text{totalReward} - \text{fees}$, e.g., `"3.12500000"`). |
| `MiningJob` | `feesBtc` | String (Decimal) | Decimal string of total candidate transaction fees formatted in BTC (e.g., `"0.50000000"`). |
| `MiningJob` | `totalRewardBtc` | String (Decimal) | Decimal string of total candidate block reward formatted in BTC (e.g., `"3.62500000"`). |
| `MiningJob` | `unallocatedRewardBtc` | String (Decimal) | Decimal string of unallocated satoshis formatted in BTC (e.g., `"3.62500000"`). |
| `MiningJob` | `poolGraffiti` | String (UTF-8) | Printable ASCII/UTF-8 string extracted from `scriptSigHead` (if present). |
| `MiningJob` | `decodedOutputs` | List(Object) | Parsed array of `requiredOutputs`: `{ "type", "valueSats", "valueBtc", "address" (Bech32/Base58), "commitment" }`. |
| `RegisterResponse` | `networkName` | String | Human-readable network name derived from `networkMagic` (e.g., `"mainnet"`, `"testnet4"`, `"signet"`, `"regtest"`). |
| `RegisterResponse` | `networkMagicHex` | String (Hex) | Hexadecimal representation of 4-byte network magic in consensus wire order (e.g., `"0xd9b4bef9"`). |
| `SetTarget` / `RegisterResponse` | `difficulty` | Float | Floating-point share difficulty relative to Diff-1 ($\text{diff} = \text{target}_1 / \text{target}$). |
| `ShareResponse` | `statusDescription` | String | Human-readable diagnostic description of `status`. |
| `ShareResponse` | `shareHash` | String (Hex) | Byte-reversed double-SHA256 candidate header hash achieving the share target. |

---

## 3. Endpoints & Transport Multiplexing

| Protocol | Route / Endpoint | Framing & Opcode | Subprotocol Token | Direction | Purpose |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **JSON WebSocket** | `ws://host:8336/ws/json`<br>(or port `8338`) | Opcode `0x1` (UTF-8 Text Frame) | `stratum-local.json.v1` | Bidirectional (Server-broadcast default) | Real-time candidate block templates, difficulty updates, and share submission responses. |
| **REST Polling** | `GET /job.json` | HTTP `200 OK`<br>`application/json` | N/A | Server $\to$ Client (GET) | Periodic template polling, healthchecks, and CLI scraping (`curl`). |

### 3.1 Port & Transport Multiplexing
Companion daemons MAY serve Direct Framed TCP, Binary WebSockets, JSON WebSockets, and HTTP REST on the same TCP port (`8336` for cleartext, `8337` for TLS). Cleartext transports share port `8336` via HTTP Upgrade detection (sniffing initial incoming stream bytes for `GET /`), URL path routing (`/` vs `/ws/json`), or `Sec-WebSocket-Protocol` subprotocol negotiation. Alternatively, daemons MAY bind WebSockets and HTTP to an independent dedicated port (e.g., `8338`).

### 3.2 Dual-Opcode Policy & Auto-Detection
Unpacked Cap'n Proto binary messages use **Binary Data Frames** (opcode `0x2`), while JSON companion messages use **Text Data Frames** (opcode `0x1`). Servers MAY support both formats on the same WebSocket connection via opcode auto-detection, or MAY negotiate formats during the handshake using `Sec-WebSocket-Protocol`:
* `stratum-local.capnp.v1`: Mandates Binary Data Frames (opcode `0x2`).
* `stratum-local.json.v1`: Mandates Text Data Frames (opcode `0x1`).

If a server restricts a connection to a single format, it SHOULD reject mismatched frame opcodes with close code `1003` (Unsupported Data).

### 3.3 Mining Policy
While the JSON WebSocket supports the full protocol lifecycle, companion daemons SHOULD default to template broadcast mode and MAY require administrative activation (`--enable-json-mining`) to accept share submissions over JSON.

---

## 4. Web Security & CSWSH Mitigation

Because WebSockets bypass browser Same-Origin Policy, daemons implementing `/ws/json` MUST inspect the HTTP `Origin` header during handshake:
* Missing `Origin` headers (CLI tools, `curl`, native scripts) and requests from `localhost`, `127.0.0.1`, `[::1]`, or whitelisted local domains (e.g., `*.local`, `umbrel.local`) MUST be permitted.
* Unrecognized third-party web domains (e.g., `https://malicious-site.example`) MUST be rejected immediately with HTTP `403 Forbidden`.
* Daemons SHOULD enforce a maximum frame size of 64 KiB and rate-limit connection handshakes on JSON routes.

---

## 5. Test Vectors

Annotated JSON test vectors corresponding to canonical binary wire messages are documented in [Test Vectors Section 8](test-vectors.md#8-json-companion-test-vectors-informative).
