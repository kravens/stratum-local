# Stratum V1 Translation Tools: Miner Gateway & Pool Proxy

High-performance, asynchronous Stratum V1 translation tools for Bitcoin mining networks implementing the **BIP Stratum Local** specification.

The Stratum V1 integration is divided into two specialized standalone daemons:
1. **`stratum-sv1-miner-gateway` (Downstream Miner Gateway):** Bridges upstream `stratum-local` (Cap'n Proto framed TCP or UNIX domain sockets) to downstream legacy SV1 miner hardware (Antminer, Whatsminer, Avalon, Bitaxe, ESP32) using line-delimited JSON-RPC.
2. **`stratum-sv1-pool-proxy` (Upstream Pool Proxy):** Bridges upstream legacy Stratum V1 pools (e.g. Braiins Pool, Antpool, F2Pool, public-pool) to downstream native `stratum-local` miners or micro-miners.

---

## Architecture Overview

```
 Downstream SV1 Miner Gateway (`stratum-sv1-miner-gateway`)
 ┌──────────────────────┐             ┌─────────────────────────┐             ┌────────────────────┐
 │  stratum-locald /    │   Cap'n     │stratum-sv1-miner-gateway│   SV1       │  Stock SV1 Miners  │
 │  Bitcoin Core Node   │ ──────────> │                         │ ──────────> │  (Antminer,        │
 │  (stratum-local TCP) │ <────────── │ (Miner Gateway)         │ <────────── │   Whatsminer, etc) │
 └──────────────────────┘             └─────────────────────────┘             └────────────────────┘

 Upstream SV1 Pool Proxy (`stratum-sv1-pool-proxy`)
 ┌──────────────────────┐             ┌─────────────────────────┐             ┌────────────────────┐
 │  Legacy SV1 Pool     │    SV1      │ stratum-sv1-pool-proxy  │   Cap'n     │  stratum-local     │
 │  (Braiins, AntPool,  │ ──────────> │                         │ ──────────> │  Native Miners     │
 │   public-pool, etc)  │ <────────── │ (Pool Proxy)            │ <────────── │  (Bitaxe, ASICs)   │
 └──────────────────────┘             └─────────────────────────┘             └────────────────────┘
```

---

## Components

### 1. Downstream Miner Gateway (`stratum-sv1-miner-gateway`)
Bridges upstream `stratum-local` (Cap'n Proto framed TCP or UNIX socket) to downstream legacy SV1 miner hardware (Antminer, Whatsminer, Avalon, Bitaxe, ESP32) using line-delimited JSON-RPC.

- **Upstream Connection:** Connects as a client to `stratum-locald` (default port `3332` or UNIX socket `unix:///run/stratum-local/stratum.sock`) using framed Cap'n Proto messages (`RegisterRequest`, `SetTarget`, `MiningJob`, `SubmitShare`, `ShareResponse`).
- **Search-Space Partitioning (`PrefixSlicer`):**
  - Allocates each connected downstream SV1 miner an extranonce prefix via `PrefixSlicer` and sets `extranonce1 = sessionExtranonce`.
  - Configures downstream `extranonce2_size` (default: 2 or 4) within the available budget.
- **Downstream Translation:**
  - `extranonce1` contains the assigned `sessionExtranonce` bytes.
  - `extranonce2_size` is allocated to the miner for rolling.
  - On downstream `mining.submit`, the gateway maps the share to upstream `SubmitShare` with `minerExtranonce = extranonce1 || extranonce2`.
- **Coinbase Splicing (`CoinbaseSplitter`):**
  - Converts upstream `MiningJob` block templates into SV1 `coinb1` and `coinb2` chunks (`scriptSigHead || minerExtranonce || templateGraffiti || minerGraffiti || scriptSigTail`).
  - Supports custom farm/miner `--graffiti` injection when upstream provides open templates (`scriptSigLen == 0`), bounded by the upstream template graffiti budget and transaction weight limits.
- **Share Translation & Status Codes:**
  - Converts incoming JSON-RPC `mining.submit` (containing miner nonce, extranonce2, ntime, version) into framed `SubmitShare` messages with `minerExtranonce`.
  - Translates upstream `ShareResponse` status codes into SV1 JSON-RPC responses (`true` on accept, or error codes: stale = 21, duplicate = 22, low-difficulty = 23, other = 20).

### 2. Upstream Pool Proxy (`stratum-sv1-pool-proxy`)
Bridges upstream legacy Stratum V1 pools (e.g. Braiins Pool, Antpool, F2Pool, public-pool) to downstream native `stratum-local` miners or micro-miners.

- **Upstream Connection:** Connects as an SV1 client to an external mining pool (e.g. port `3333`) via line-delimited JSON-RPC, performs `mining.subscribe` and `mining.authorize`.
- **Coinbase Reconstruction (`CoinbaseSplitter`):**
  - Ingests `mining.notify` broadcasts containing `coinb1` and `coinb2`.
  - Extracts `coinbaseVersion`, `scriptSigHead` (including upstream `extranonce1`), `scriptSigTail`, `coinbaseSequence`, `templateVouts`, and `coinbaseLockTime` from `coinb1`/`coinb2`. Sets `scriptSigLen` to match the exact upstream scriptSig length.
  - Reconstructs canonical `MiningJob` structures and broadcasts them downstream.
- **Nonce & Budget Allocation:**
  - Uses available extranonce headroom to partition extranonce search space across downstream miners via `PrefixSlicer`.
  - On `SubmitShare`, the proxy maps downstream `minerExtranonce` directly into upstream `mining.submit`.
- **Downstream Server:**
  - Runs an embedded `StratumTcpServer` delivering framed `MiningJob` templates and `SetTarget` to connected `stratum-local` miners.
- **Share Translation & Submission:**
  - Receives downstream framed `SubmitShare` messages, reconstructs `mining.submit`, forwards it upstream, and maps pool acknowledgements back to downstream miners.
  - *Note on Graffiti:* Legacy SV1 upstream pools mandate strict Closed Mode (`scriptSigLen > 0`) with predetermined `coinb1`/`coinb2` byte sequences. The SV1 protocol contains no provision for miner-specified graffiti, and altering coinbase bytes would invalidate the pool's Merkle root. Therefore, `stratum-sv1-pool-proxy` intentionally does not support the `--graffiti` option.

---

## Command-Line Usage

### `stratum-sv1-miner-gateway`

```bash
stratum-sv1-miner-gateway [options]
```

#### Options:
- `-c, --config <path>`: Path to configuration file (default search: `./stratum-sv1-miner-gateway.conf`, `~/.stratum-local/stratum-sv1-miner-gateway.conf`, `/etc/stratum-local/stratum-sv1-miner-gateway.conf`, or `[sv1-miner-gateway]` in `stratum-local.conf`).
- `--upstream <endpoint>`: Upstream `stratum-locald` endpoint (TCP host:port or `unix:///...`; default: `127.0.0.1:3332`).
- `--listen <endpoint>`: Downstream listener endpoint for SV1 miners (`tcp://host:port` or `unix:///...`; default: `tcp://0.0.0.0:3333`).
- `--extranonce2-size <bytes>`: Extranonce2 length in bytes (`2` or `4`, default: `2`).
- `--initial-diff <val>`: Initial difficulty (default: `1.0`).
- `--graffiti <text>`: Custom farm/miner tag placed in the candidate coinbase miner graffiti slot on open templates (`scriptSigLen == 0`).
- `--magic <hex|dec>`: 4-byte Bitcoin network magic (default: `0xD9B4BEF9`).
- `--loglevel <level>`: Logging verbosity (`trace`, `debug`, `info`, `warn`, `error`).
- `-h, --help`: Display help and options.

#### Example:
Connect to local `stratum-locald` via UNIX domain socket and serve SV1 miners on port 3333:
```bash
./build/stratum-sv1-miner-gateway --upstream unix:///run/stratum-local/stratum.sock --listen tcp://0.0.0.0:3333
```

---

### `stratum-sv1-pool-proxy`

```bash
stratum-sv1-pool-proxy [options]
```

#### Options:
- `-c, --config <path>`: Path to configuration file (default search: `./stratum-sv1-pool-proxy.conf`, `~/.stratum-local/stratum-sv1-pool-proxy.conf`, `/etc/stratum-local/stratum-sv1-pool-proxy.conf`, or `[sv1-pool-proxy]` in `stratum-local.conf`).
- `--pool <endpoint>`: Upstream legacy SV1 pool endpoint (default: `127.0.0.1:3333`).
- `--listen <endpoint>`: Downstream listener endpoint for Stratum Local miners (`tcp://host:port` or `unix:///...`; default: `tcp://0.0.0.0:3332`).
- `--user <username>`: SV1 pool username/worker (default: `proxy_worker`).
- `--pass <password>`: SV1 pool worker password (default: `x`).
- `--loglevel <level>`: Logging verbosity (`trace`, `debug`, `info`, `warn`, `error`).
- `-h, --help`: Display help and options.

#### Example:
Connect to an external legacy pool and expose a Stratum Local endpoint:
```bash
./build/stratum-sv1-pool-proxy --pool stratum+tcp://solo.ckpool.org:3333 --user bc1qmyaddress.worker1 --pass x --listen tcp://0.0.0.0:3332
```

---

## Directory Structure

```
src/sv1/
├── miner_gateway_main.cpp # stratum-sv1-miner-gateway daemon entrypoint
├── pool_proxy_main.cpp    # stratum-sv1-pool-proxy daemon entrypoint
├── sv1_downstream.cpp     # Downstream SV1 Miner Gateway implementation
├── sv1_upstream.cpp       # Upstream SV1 Pool Proxy implementation
├── sv1_protocol.cpp       # JSON-RPC wire parser & formatter
└── README.md              # This document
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
