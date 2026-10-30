# Stratum V1 Translation Tools: SV1 Listener & SV1 Upstream

High-performance, asynchronous Stratum V1 translation tools for Bitcoin mining networks implementing the **BIP Stratum Local** specification.

The Stratum V1 integration is divided into two specialized standalone daemons:
1. **`sl-sv1-listener` (SV1 Listener):** Bridges upstream `stratum-local` (Cap'n Proto framed TCP or UNIX domain sockets) to downstream legacy SV1 miner hardware (Antminer, Whatsminer, Avalon, Bitaxe, ESP32) using line-delimited JSON-RPC.
2. **`sl-sv1-upstream` (SV1 Upstream):** Bridges upstream legacy Stratum V1 pools (e.g. Braiins Pool, Antpool, F2Pool, public-pool) to downstream native `stratum-local` miners or micro-miners.

---

## Architecture Overview

```
 SV1 Listener (`sl-sv1-listener`)
 ┌──────────────────────┐             ┌───────────────────────┐             ┌────────────────────┐
 │  sl-server /         │   Cap'n     │ sl-sv1-listener       │   SV1       │  Stock SV1 Miners  │
 │  Bitcoin Core Node   │ ──────────> │                       │ ──────────> │  (Antminer,        │
 │  (stratum-local TCP) │ <────────── │ (SV1 Listener)        │ <────────── │   Whatsminer, etc) │
 └──────────────────────┘             └───────────────────────┘             └────────────────────┘

 SV1 Upstream (`sl-sv1-upstream`)
 ┌──────────────────────┐             ┌───────────────────────┐             ┌────────────────────┐
 │  Legacy SV1 Pool     │    SV1      │ sl-sv1-upstream       │   Cap'n     │  stratum-local     │
 │  (Braiins, AntPool,  │ ──────────> │                       │ ──────────> │  Native Miners     │
 │   public-pool, etc)  │ <────────── │ (SV1 Upstream)        │ <────────── │  (Bitaxe, ASICs)   │
 └──────────────────────┘             └───────────────────────┘             └────────────────────┘
```

---

## Components

### 1. SV1 Listener (`sl-sv1-listener`)
Bridges upstream `stratum-local` (Cap'n Proto framed TCP or UNIX socket) to downstream legacy SV1 miner hardware (Antminer, Whatsminer, Avalon, Bitaxe, ESP32) using line-delimited JSON-RPC.

- **Upstream Connection:** Connects as a client to `sl-server` (TCP port `3332` or any explicit UNIX socket path) using framed Cap'n Proto messages (`RegisterRequest`, `SetTarget`, `MiningJob`, `SubmitShare`, `ShareResponse`).
- **Search-Space Partitioning (`PrefixSlicer`):**
  - Allocates each connected downstream SV1 miner an extranonce prefix via `PrefixSlicer` and sets `extranonce1 = sessionExtranonce`.
  - Configures downstream `extranonce2_size` (default: 2 or 4) within the available budget.
- **Downstream Translation:**
  - `extranonce1` contains the assigned `sessionExtranonce` bytes.
  - `extranonce2_size` is allocated to the miner for rolling.
  - On downstream `mining.submit`, the listener maps the share to upstream `SubmitShare` with `minerExtranonce = extranonce1 || extranonce2`.
- **Coinbase Splicing (`CoinbaseSplitter`):**
  - Converts upstream `MiningJob` block templates into SV1 `coinb1` and `coinb2` chunks (`scriptSigHead || minerExtranonce || templateGraffiti || minerGraffiti || scriptSigTail`).
  - Supports custom farm/miner `--graffiti` injection when upstream provides open templates (`scriptSigLen == 0`), bounded by the upstream template graffiti budget and transaction weight limits.
- **Share Translation & Status Codes:**
  - Converts incoming JSON-RPC `mining.submit` (containing miner nonce, extranonce2, ntime, version) into framed `SubmitShare` messages with `minerExtranonce`.
  - Translates upstream `ShareResponse` status codes into SV1 JSON-RPC responses (`true` on accept, or error codes: stale = 21, duplicate = 22, low-difficulty = 23, other = 20).

### 2. SV1 Upstream (`sl-sv1-upstream`)
Bridges upstream legacy Stratum V1 pools (e.g. Braiins Pool, Antpool, F2Pool, public-pool) to downstream native `stratum-local` miners or micro-miners.

- **Upstream Connection:** Connects as an SV1 client to an external mining pool (e.g. port `3333`) via line-delimited JSON-RPC, performs `mining.subscribe` and `mining.authorize`.
- **Coinbase Reconstruction (`CoinbaseSplitter`):**
  - Ingests `mining.notify` broadcasts containing `coinb1` and `coinb2`.
  - Extracts `coinbaseVersion`, `scriptSigHead` (including upstream `extranonce1`), `scriptSigTail`, `coinbaseSequence`, `templateVouts`, and `coinbaseLockTime` from `coinb1`/`coinb2`. Sets `scriptSigLen` to match the exact upstream scriptSig length.
  - Reconstructs canonical `MiningJob` structures and broadcasts them downstream.
- **Nonce & Budget Allocation:**
  - Uses available extranonce headroom to partition extranonce search space across downstream miners via `PrefixSlicer`.
  - On `SubmitShare`, the upstream maps downstream `minerExtranonce` directly into upstream `mining.submit`.
- **Downstream Server:**
  - Runs an embedded `StratumTcpServer` delivering framed `MiningJob` templates and `SetTarget` to connected `stratum-local` miners.
- **Share Translation & Submission:**
  - Receives downstream framed `SubmitShare` messages, reconstructs `mining.submit`, forwards it upstream, and maps pool acknowledgements back to downstream miners.
  - *Note on Graffiti:* Legacy SV1 upstream pools mandate strict Closed Mode (`scriptSigLen > 0`) with predetermined `coinb1`/`coinb2` byte sequences. The SV1 protocol contains no provision for miner-specified graffiti, and altering coinbase bytes would invalidate the pool's Merkle root. Therefore, `sl-sv1-upstream` intentionally does not support the `--graffiti` option.

---

## Command-Line Usage

### `sl-sv1-listener`

```bash
sl-sv1-listener [options]
```

#### Options:
- `-c, --config <path>`: Path to configuration file (default search: `./sl-sv1-listener.conf`, `~/.sl/sl-sv1-listener.conf`, `/etc/sl/sl-sv1-listener.conf`, or `[sv1-listener]` in `sl.conf`).
- `--upstream <endpoint>`: Upstream `sl-server` endpoint (TCP host:port or `unix:///...`; required).
- `--listen <endpoint>`: Downstream listener endpoint for SV1 miners (`tcp://host:port` or `unix:///...`; default: `tcp://0.0.0.0:3333`).
- `--extranonce2-size <bytes>`: Extranonce2 length in bytes (`2` or `4`, default: `2`).
- `--initial-diff <val>`: Initial difficulty (default: `1.0`).
- `--graffiti <text>`: Custom farm/miner tag placed in the candidate coinbase miner graffiti slot on open templates (`scriptSigLen == 0`).
- `--magic <hex|dec>`: 4-byte Bitcoin network magic (default: `0xD9B4BEF9`).
- `--loglevel <level>`: Logging verbosity (`trace`, `debug`, `info`, `warn`, `error`).
- `-h, --help`: Display help and options.

#### Example:
Connect to local `sl-server` via UNIX domain socket and serve SV1 miners on port 3333:
```bash
./build/sl-sv1-listener --upstream unix:///run/sl/sl.sock --listen tcp://0.0.0.0:3333
```

---

### `sl-sv1-upstream`

```bash
sl-sv1-upstream [options]
```

#### Options:
- `-c, --config <path>`: Path to configuration file (default search: `./sl-sv1-upstream.conf`, `~/.sl/sl-sv1-upstream.conf`, `/etc/sl/sl-sv1-upstream.conf`, or `[sv1-upstream]` in `sl.conf`).
- `--upstream <endpoint>`: Upstream legacy SV1 pool endpoint (default: `127.0.0.1:3333`).
- `--listen <endpoint>`: Downstream listener endpoint for Stratum Local miners (`tcp://host:port` or `unix:///...`; required).
- `--user <username>`: SV1 pool username/worker (default: `proxy_worker`).
- `--pass <password>`: SV1 pool worker password (default: `x`).
- `--loglevel <level>`: Logging verbosity (`trace`, `debug`, `info`, `warn`, `error`).
- `-h, --help`: Display help and options.

#### Example:
Connect to an external legacy pool and expose a Stratum Local endpoint:
```bash
./build/sl-sv1-upstream --upstream stratum+tcp://solo.ckpool.org:3333 --user bc1qmyaddress.worker1 --pass x --listen tcp://0.0.0.0:3332
```

---

## Directory Structure

```
src/sv1/
├── sv1_listener_main.cpp  # sl-sv1-listener daemon entrypoint
├── sv1_upstream_main.cpp  # sl-sv1-upstream daemon entrypoint
├── sv1_downstream.cpp     # SV1 Listener implementation
├── sv1_upstream.cpp       # SV1 Upstream implementation
├── sv1_protocol.cpp       # JSON-RPC wire parser & formatter
└── README.md              # This document
```

---

## Testing

Unit and integration tests are registered with CTest:
- `test_sv1_protocol`: JSON-RPC message framing, tokenization, serialization, error mapping.
- `test_prefix_slicer`: Hierarchical search-space slicing and disjointness proofs.
- `test_coinbase_splitter`: Bidirectional coinbase splitting and assembly roundtrips.
- `test_sv1_upstream_e2e`: Full loopback end-to-end integration test exercising both listener and upstream flows.

Run the test suite:
```bash
ctest --test-dir build -R sv1 --output-on-failure
```
