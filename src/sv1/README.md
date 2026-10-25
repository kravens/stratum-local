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
- **Search-Space Partitioning (`PrefixSlicer`):**
  - Allocates each connected downstream SV1 miner a session prefix via `PrefixSlicer` and sets `extranonce1 = sessionExtraNonce1`.
  - Configures downstream `extranonce2_size` (default: 2 or 4) within the available budget.
- **Downstream Translation:**
  - `extranonce1` contains the assigned `sessionExtraNonce1` bytes.
  - `extranonce2_size` is allocated to the miner for rolling.
  - On downstream `mining.submit`, the gateway maps the share to upstream `SubmitShare` with `extraNonce2 = extranonce2`.
- **Coinbase Splicing (`CoinbaseSplitter`):**
  - Converts upstream `MiningJob` block templates into SV1 `coinb1` and `coinb2` chunks (`scriptSigHead || sessionExtraNonce1 || extraNonce2 || graffiti || scriptSigTail`).
- **Share Translation & Status Codes:**
  - Converts incoming JSON-RPC `mining.submit` (containing miner nonce, extranonce2, ntime, version) into framed `SubmitShare` messages with `extraNonce2`.
  - Translates upstream `ShareResponse` status codes into SV1 JSON-RPC responses (`true` on accept, or error codes: stale = 21, duplicate = 22, low-difficulty = 23, other = 20).

### 2. Upstream Pool Bridge (`stratum-sv1-bridge`)
Bridges upstream legacy Stratum V1 pools (e.g. Braiins Pool, Antpool, F2Pool, public-pool) to downstream native `stratum-local` miners or micro-miners.

- **Upstream Connection:** Connects as an SV1 client to an external mining pool (e.g. port `3333`) via line-delimited JSON-RPC, performs `mining.subscribe` and `mining.authorize`.
- **Coinbase Reconstruction (`CoinbaseSplitter`):**
  - Ingests `mining.notify` broadcasts containing `coinb1` and `coinb2`.
  - Extracts `coinbaseVersion`, `scriptSigHead` (including upstream `extranonce1`), `scriptSigTail`, `coinbaseSequence`, `templateVouts`, and `coinbaseLockTime` from `coinb1`/`coinb2`. Sets `extraNonce2Len` from upstream `extranonce2_size`.
  - Reconstructs canonical `MiningJob` structures and broadcasts them downstream.
- **Nonce & Budget Allocation:**
  - Uses upstream `extranonce2_size` to partition extranonce search space across downstream miners via `PrefixSlicer`.
  - On `SubmitShare`, the bridge maps downstream `extraNonce2` directly into upstream `mining.submit`.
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
