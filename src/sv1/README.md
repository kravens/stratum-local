# Stratum V1 Translation Tools: Gateway & Bridge

High-performance, asynchronous Stratum V1 translation tools for Bitcoin mining networks implementing the **BIP Stratum Local** specification.

The Stratum V1 integration is divided into two specialized standalone daemons:
1. **`stratum-sv1-gateway` (Downstream ASIC Gateway):** Bridges upstream `stratum-local` (Cap'n Proto framed TCP or UNIX domain sockets) to downstream legacy SV1 ASIC hardware (Antminer, Whatsminer, Avalon, Bitaxe, ESP32) using line-delimited JSON-RPC.
2. **`stratum-sv1-bridge` (Upstream Pool Bridge):** Bridges upstream legacy Stratum V1 pools (e.g. Braiins Pool, Antpool, F2Pool, public-pool) to downstream native `stratum-local` miners or micro-miners.

---

## Architecture Overview

```
 Downstream SV1 ASIC Gateway (`stratum-sv1-gateway`)
 ┌──────────────────────┐             ┌─────────────────────┐             ┌────────────────────┐
 │  stratum-locald /    │   Cap'n     │ stratum-sv1-gateway │   SV1       │  Stock SV1 ASICs   │
 │  Bitcoin Core Node   │ ──────────> │                     │ ──────────> │  (Antminer,        │
 │  (stratum-local TCP) │ <────────── │ (ASIC Gateway)      │ <────────── │   Whatsminer, etc) │
 └──────────────────────┘             └─────────────────────┘             └────────────────────┘

 Upstream SV1 Pool Bridge (`stratum-sv1-bridge`)
 ┌──────────────────────┐             ┌─────────────────────┐             ┌────────────────────┐
 │  Legacy SV1 Pool     │    SV1      │ stratum-sv1-bridge  │   Cap'n     │  stratum-local     │
 │  (Braiins, AntPool,  │ ──────────> │                     │ ──────────> │  Native Miners     │
 │   public-pool, etc)  │ <────────── │ (Pool Bridge)       │ <────────── │  (Bitaxe, ASICs)   │
 └──────────────────────┘             └─────────────────────┘             └────────────────────┘
```

---

## Components

### 1. Downstream ASIC Gateway (`stratum-sv1-gateway`)
Bridges upstream `stratum-local` (Cap'n Proto framed TCP or UNIX socket) to downstream legacy SV1 ASIC hardware (Antminer, Whatsminer, Avalon, Bitaxe, ESP32) using line-delimited JSON-RPC.

- **Upstream Connection:** Connects as a client to `stratum-locald` (default port `3332` or UNIX socket `unix:///run/stratum-local/stratum.sock`) using framed Cap'n Proto messages (`RegisterRequest`, `SetTarget`, `MiningJob`, `SubmitShare`, `ShareResponse`).
- **Hierarchical Nonce Partitioning & LEB4 Mapping:**
  - Allocates each connected downstream SV1 miner a local LEB4 `workerPrefix` and computes per-job `effectivePrefix = Combine(job.jobPrefix, session.workerPrefix)`.
- **Downstream Translation Modes:**
  - **Standard (`graffitiBudget >= 4`, required for industrial ASICs):**
    - `extranonce1` is the 4-octet **little-endian** encoding of `effectivePrefix` (matching `workerNonce` wire order).
    - `extranonce2_size = min(graffitiBudget, 8)` (typically 4).
    - The gateway supports `mining.extranonce.subscribe` and emits `mining.set_extranonce` **before** the `mining.notify` that introduces a new `effectivePrefix` or size (failover, reconnect, splitter rotation).
    - On downstream `mining.submit`, the gateway maps the share to upstream `SubmitShare` with `workerNonce = effectivePrefix` (held constant by the ASIC) and `graffiti = extranonce2` (the rolling slot searched by the ASIC).
  - **Compact (`graffitiBudget == 0`):**
    - Fallback only for flexible firmware: splits the 4-byte `workerNonce` on whole-byte boundaries between `extranonce1` and `extranonce2`. Not suitable for industrial controllers that require `extranonce2_size >= 4` with a non-empty `extranonce1`.
- **Coinbase Splicing (`CoinbaseSplitter`):**
  - Converts upstream `MiningJob` block templates into SV1 `coinb1` and `coinb2` chunks (`scriptSigHead || workerNonce || graffiti || scriptSigTail`).
- **Share Translation & Status Codes:**
  - Converts incoming JSON-RPC `mining.submit` (containing miner nonce, extranonce2, ntime, version) into framed `SubmitShare` messages with assembled `workerNonce`.
  - Translates upstream `ShareResponse` status codes into SV1 JSON-RPC responses (`true` on accept, or error codes: stale = 21, duplicate = 22, low-difficulty = 23, other = 20).

### 2. Upstream Pool Bridge (`stratum-sv1-bridge`)
Bridges upstream legacy Stratum V1 pools (e.g. Braiins Pool, Antpool, F2Pool, public-pool) to downstream native `stratum-local` miners or micro-miners.

- **Upstream Connection:** Connects as an SV1 client to an external mining pool (e.g. port `3333`) via line-delimited JSON-RPC, performs `mining.subscribe` and `mining.authorize`.
- **Coinbase Reconstruction (`CoinbaseSplitter`):**
  - Ingests `mining.notify` broadcasts containing `coinb1` and `coinb2`.
  - Extracts `coinbaseVersion`, `scriptSigHead` (including upstream `extranonce1`), `scriptSigTail`, `coinbaseSequence`, `templateVouts`, and `coinbaseLockTime` from `coinb1`/`coinb2`. Sets `jobPrefix = 0`.
  - Reconstructs canonical `MiningJob` structures and broadcasts them downstream.
- **Nonce & Budget Allocation:**
  - When upstream `extranonce2_size >= 4`, the first 4 bytes of upstream `extranonce2` map to the 32-bit `workerNonce` path and the remaining `extranonce2_size - 4` bytes set `graffitiBudget`.
  - On `SubmitShare`, the bridge reconstructs upstream `extranonce2` as little-endian `workerNonce` concatenated with `graffiti`.
  - **Dual-SV1 Industrial Topologies:** For setups where downstream ASICs require `extranonce2_size >= 4` and a non-empty `extranonce1`, the upstream pool MUST provide `extranonce2_size >= 8` so `graffitiBudget >= 4`. Upstream pools offering only `extranonce2_size = 4` remain usable for native Stratum Local clients.
- **Downstream Server:**
  - Runs an embedded `StratumTcpServer` delivering framed `MiningJob` templates and `SetTarget` to connected `stratum-local` miners.
- **Share Translation & Submission:**
  - Receives downstream framed `SubmitShare` messages, reconstructs `mining.submit`, forwards it upstream, and maps pool acknowledgements back to downstream miners.

---

## Command-Line Usage

### `stratum-sv1-gateway`

```bash
stratum-sv1-gateway [options]
```

#### Options:
- `-c, -conf, --conf, --config <path>`: Path to configuration file (default search: `./stratum-sv1-gateway.conf`, `~/.stratum-local/stratum-sv1-gateway.conf`, `/etc/stratum-local/stratum-sv1-gateway.conf`, or `[sv1-gateway]` in `stratum-local.conf`).
- `--upstream <endpoint>`: Upstream `stratum-locald` endpoint (TCP host:port or `unix:///...`; default: `127.0.0.1:3332`).
- `--listen <endpoint>`: Downstream listener endpoint for SV1 ASICs (TCP host:port or `unix:///...`; default: `0.0.0.0:3333`).
- `--extranonce2-size <bytes>`: Extranonce2 length in bytes (`2` or `4`, default: `2`).
  - `2`: Standard 2B `extranonce1` + 2B `extranonce2` = 4B `workerNonce`.
  - `4`: 4B `workerNonce` as `extranonce1`, 4B `graffiti` as `extranonce2`.
- `--initial-diff <val>`: Initial difficulty (default: `1.0`).
- `--magic <hex|dec>`: 4-byte Bitcoin network magic (default: `0xD9B4BEF9`).
- `--loglevel <level>`: Logging verbosity (`trace`, `debug`, `info`, `warn`, `error`).
- `-h, --help`: Display help and options.

#### Example:
Connect to local `stratum-locald` via UNIX domain socket and serve SV1 ASICs on port 3333:
```bash
./build/stratum-sv1-gateway --upstream unix:///run/stratum-local/stratum.sock --listen 0.0.0.0:3333
```

---

### `stratum-sv1-bridge`

```bash
stratum-sv1-bridge [options]
```

#### Options:
- `-c, -conf, --conf, --config <path>`: Path to configuration file (default search: `./stratum-sv1-bridge.conf`, `~/.stratum-local/stratum-sv1-bridge.conf`, `/etc/stratum-local/stratum-sv1-bridge.conf`, or `[sv1-bridge]` in `stratum-local.conf`).
- `--pool, --upstream <endpoint>`: Upstream legacy SV1 pool endpoint (default: `127.0.0.1:3333`).
- `--listen <endpoint>`: Downstream listener endpoint for Stratum Local miners (TCP host:port or `unix:///...`; default: `0.0.0.0:3332`).
- `--user <username>`: SV1 pool username/worker (default: `proxy_worker`).
- `--pass <password>`: SV1 pool worker password (default: `x`).
- `--loglevel <level>`: Logging verbosity (`trace`, `debug`, `info`, `warn`, `error`).
- `-h, --help`: Display help and options.

#### Example:
Connect to an external legacy pool and expose a Stratum Local endpoint:
```bash
./build/stratum-sv1-bridge --pool stratum+tcp://solo.ckpool.org:3333 --user bc1qmyaddress.worker1 --pass x --listen 0.0.0.0:3332
```

---

## Directory Structure

```
src/sv1/
├── gateway_main.cpp      # stratum-sv1-gateway daemon entrypoint
├── bridge_main.cpp       # stratum-sv1-bridge daemon entrypoint
├── sv1_downstream.cpp    # Downstream SV1 ASIC Gateway implementation
├── sv1_upstream.cpp      # Upstream SV1 Pool Bridge implementation
├── sv1_protocol.cpp      # JSON-RPC wire parser & formatter
└── README.md             # This document
```

---

## Testing

Unit and integration tests are registered with CTest:
- `test_sv1_protocol`: JSON-RPC message framing, tokenization, serialization, error mapping.
- `test_prefix_slicer`: Hierarchical search-space slicing and disjointness proofs.
- `test_coinbase_splitter`: Bidirectional coinbase splitting and assembly roundtrips.
- `test_sv1_proxy_e2e`: Full loopback end-to-end integration test exercising both gateway and bridge flows.

Run the test suite:
```bash
ctest --test-dir build -R sv1 --output-on-failure
```
