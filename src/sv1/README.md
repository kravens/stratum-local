# Stratum V1 Bidirectional Proxy (`stratum-sv1-proxy`)

A high-performance, asynchronous Stratum V1 bidirectional bridge and ASIC gateway for Bitcoin mining networks implementing the **BIP Stratum Local** specification.

`stratum-sv1-proxy` is a single unified C++ binary operating in one of two modes:
1. **Mode A — Downstream SV1 ASIC Gateway:** Bridges upstream `stratum-local` (Cap'n Proto framed TCP) to downstream legacy SV1 ASIC hardware (Antminer, Whatsminer, Avalon, Bitaxe, ESP32) using line-delimited JSON-RPC.
2. **Mode B — Upstream SV1 Pool Bridge:** Bridges upstream legacy Stratum V1 pools (e.g. Braiins Pool, Antpool, F2Pool, public-pool) to downstream native `stratum-local` miners or micro-miners.

---

## Architecture Overview

```
 Mode A: Downstream SV1 ASIC Gateway
 ┌──────────────────────┐             ┌─────────────────────┐             ┌────────────────────┐
 │  stratum-locald /    │   Cap'n     │  stratum-sv1-proxy  │   SV1       │  Stock SV1 ASICs   │
 │  Bitcoin Core Node   │ ──────────> │  (Downstream Mode)  │ ──────────> │  (Antminer,        │
 │  (stratum-local TCP) │ <────────── │                     │ <────────── │   Whatsminer, etc) │
 └──────────────────────┘             └─────────────────────┘             └────────────────────┘

 Mode B: Upstream SV1 Pool Bridge
 ┌──────────────────────┐             ┌─────────────────────┐             ┌────────────────────┐
 │  Legacy SV1 Pool     │    SV1      │  stratum-sv1-proxy  │   Cap'n     │  stratum-local     │
 │  (Braiins, AntPool,  │ ──────────> │  (Upstream Mode)    │ ──────────> │  Native Miners     │
 │   public-pool, etc)  │ <────────── │                     │ <────────── │  (Bitaxe, ASICs)   │
 └──────────────────────┘             └─────────────────────┘             └────────────────────┘
```

---

## Operating Modes

### Mode A: Downstream SV1 ASIC Gateway
- **Upstream:** Connects as a client to `stratum-locald` (default port `3332`) using framed Cap'n Proto messages (`RegisterRequest`, `SetTarget`, `MiningJob`, `SubmitShare`, `ShareResponse`).
- **Hierarchical Nonce Partitioning:**
  - Receives assigned `workerPrefix` from upstream during registration and derives the variable nonce budget directly from the trailing bit structure of `workerPrefix`.
  - Dynamically slices the 32-bit search space among connected SV1 ASIC workers via `PrefixSlicer`.
  - Injects disjoint `extranonce1` slices to downstream miners in response to `mining.subscribe`.
- **Coinbase Splicing (`CoinbaseSplitter`):**
  - Converts upstream `MiningJob` block templates into SV1 `coinb1` and `coinb2` chunks (`scriptSigHead` + `workerNonce` + `graffiti` + `scriptSigTail`).
  - Inserts miner's `extranonce1 || extranonce2` into the coinbase transaction `scriptSig`.
- **Share Translation:**
  - Converts incoming JSON-RPC `mining.submit` (containing miner nonce, extranonce2, ntime, version) into framed `SubmitShare` messages with assembled `workerNonce`.
  - Translates upstream `ShareResponse` status codes into SV1 JSON-RPC responses (`true` or error codes: stale=21, duplicate=22, low-diff=23).

### Mode B: Upstream SV1 Pool Bridge
- **Upstream:** Connects as an SV1 client to an external mining pool (e.g. port `3333`) via line-delimited JSON-RPC, performs `mining.subscribe` and `mining.authorize`.
- **Coinbase Reconstruction (`CoinbaseSplitter`):**
  - Ingests `mining.notify` broadcasts containing `coinb1` and `coinb2`.
  - Reconstructs canonical `MiningJob` structures (`scriptSigHead`, `scriptSigTail`, `coinbaseVersion`, `coinbaseSequence`, `coinbaseLockTime`, `templateVouts`).
- **Downstream Server:**
  - Runs an embedded `StratumTcpServer` delivering framed `MiningJob` templates and `SetTarget` to connected `stratum-local` miners.
- **Share Translation & Submission:**
  - Receives downstream framed `SubmitShare` messages.
  - Slices `workerNonce` into pool `extranonce2` values.
  - Forwards `mining.submit` to the upstream pool and maps pool acknowledgements back to downstream miners.

---

## Command-Line Usage

```bash
stratum-sv1-proxy [options]
```

### Options:
- `-c, -conf, --conf, --config <path>`: Path to configuration file (default search: `./stratum-sv1-proxy.conf`, `~/.stratum-local/stratum-sv1-proxy.conf`, `/etc/stratum-local/stratum-sv1-proxy.conf`, or `[sv1-proxy]` in `stratum-local.conf`).
- `--mode <downstream|upstream|auto>`: Proxy mode (default: `auto`). In auto mode:
  - If `--user` is specified $\to$ runs in **upstream** bridge mode.
  - Otherwise $\to$ runs in **downstream** gateway mode.
- `--upstream <host:port>`: Upstream target endpoint.
  - Mode A default: `127.0.0.1:3332` (stratum-locald).
  - Mode B default: `127.0.0.1:3333` (SV1 pool).
- `--listen <host:port>`: Downstream listener endpoint.
  - Mode A default: `0.0.0.0:3333` (SV1 ASICs).
  - Mode B default: `0.0.0.0:3332` (stratum-local miners).
- `--user <username>`: SV1 pool username/worker (Mode B).
- `--pass <password>`: SV1 pool worker password (Mode B, default: `x`).
- `--extranonce2-size <bytes>`: Extranonce2 length in bytes (`2` or `4`, default: `2`).
  - `2`: Standard 2B `extranonce1` + 2B `extranonce2` = 4B `workerNonce`.
  - `4`: 4B `workerNonce` as `extranonce1`, 4B `graffiti` as `extranonce2`.
- `--diff <val>`: Initial difficulty (default: `1.0`).
- `--log-level <level>`: Logging verbosity (`DEBUG`, `INFO`, `WARN`, `ERROR`).
- `-h, --help`: Display help and options.

### Examples:

#### 1. Run as Downstream ASIC Gateway (Mode A):
Connects to local `stratum-locald` on port 3332 and serves SV1 ASICs on port 3333:
```bash
./build/stratum-sv1-proxy --mode downstream --upstream 127.0.0.1:3332 --listen 0.0.0.0:3333
```

#### 2. Run as Upstream Pool Bridge (Mode B):
Connects to an external pool (e.g. `solo.ckpool.org:3333`) and exposes a `stratum-local` Cap'n Proto endpoint on port 3332:
```bash
./build/stratum-sv1-proxy --mode upstream --upstream solo.ckpool.org:3333 --user bc1qmyaddress.worker1 --pass x --listen 0.0.0.0:3332
```

---

## Directory Structure

```
src/proxies/sv1/
├── sv1_proxy_main.cpp    # CLI parser & daemon entrypoint
├── sv1_downstream.cpp    # Mode A: Downstream SV1 ASIC Gateway
├── sv1_upstream.cpp      # Mode B: Upstream SV1 Pool Bridge
├── sv1_protocol.cpp      # JSON-RPC wire parser & formatter
└── README.md             # This document
```

---

## Testing

Unit and integration tests are registered with CTest:
- `test_sv1_protocol`: JSON-RPC message framing, tokenization, serialization, error mapping.
- `test_prefix_slicer`: Hierarchical search-space slicing and disjointness proofs.
- `test_coinbase_splitter`: Bidirectional coinbase splitting and assembly roundtrips.
- `test_sv1_proxy_e2e`: Full loopback end-to-end integration test exercising both Mode A and Mode B concurrently.

Run the test suite:
```bash
ctest --test-dir build -R sv1 --output-on-failure
```
