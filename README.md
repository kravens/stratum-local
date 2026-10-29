# Stratum Local (`stratum-locald`)

> **Binary Mining Protocol for Local Networks with Cap'n Proto Serialization & Consensus Pre-Validation**

`stratum-local` is the reference implementation and companion daemon suite for the **Stratum Local** mining protocol specified in [BIP: Stratum Local](https://git.mutatrum.com/mutatrum/bips/src/branch/stratum-local/bip-stratum-local.md).

It bridges Bitcoin Core v31.1 and v32.x multiprocess Cap'n Proto IPC (`interfaces::Mining` via `mining.capnp`) to autonomous local miners (such as the Bitaxe, ESP32 microcontrollers, and ASIC control boards) using a lightweight, zero-allocation binary wire protocol.

---

## Built Components & Executables

Building this repository (`cmake --build build`) produces the following components:

| Binary | Source Location | Role | Description |
| :--- | :--- | :--- | :--- |
| **`stratum-locald`** | [`src/locald/`](src/locald/README.md) | Core Daemon | Reference Bitcoin Core companion mining daemon. Interfaces node IPC (`createNewBlock` / `submitSolution`), serves Direct Framed TCP on port `3332`, performs consensus pre-validation (`checkBlock`), and broadcasts UDP Multicast templates. |
| **`stratum-observer`** | [`src/observer/`](src/observer/README.md) | Web & Observability | Telemetry, Prometheus, and WebSocket gateway (formerly `ws-proxy`). Serves binary WebSockets (`/ws/capnp`), real-time JSON event streams (`/ws/json`), REST polling (`/job.json`), status telemetry (`/status`), and Prometheus metrics (`/metrics`). |
| **`stratum-sv1-miner-gateway`** | [`src/sv1/`](src/sv1/README.md) | Miner Gateway | Downstream Stratum V1 gateway. Translates legacy SV1 miners (ASICs, Bitaxe, ESP32) into high-efficiency Stratum Local binary streams. |
| **`stratum-sv1-pool-proxy`** | [`src/sv1/`](src/sv1/README.md) | Pool Proxy | Upstream Stratum V1 pool proxy. Connects native Stratum Local miners to external legacy SV1 mining pools. |
| **`stratum-router`** | [`src/router/`](src/router/README.md) | Traffic Management | Unified multi-upstream router. Selects an active upstream by priority or highest reward, or rotates a shared fleet-wide job stream by weight, with mid-session failover and virtual job IDs. |
| **`stratum-pool`** | [`src/pool/`](src/pool/README.md) | Micro-Pool | Accountless on-chain PPLNS pool coordinator. Reserves a ≥ 546-sat `unallocatedSats` finder slot so miners self-declare PoW-committed `scriptPubKey`s via `SubmitShare.minerVouts` from share #1 while keeping `MiningJob` broadcasts byte-identical. |
| **`stratum-miner-sim`** | [`tools/stratum-miner-sim.cpp`](tools/stratum-miner-sim.cpp) | Test Harness | Headless simulated miner client for benchmarking, automated testing, and network verification. |

---

## Key Features

* **Default Transport: Direct Framed TCP (`stratum-local://`):** Uses standard port `3332` with a 4-byte big-endian length prefix and unpacked Cap'n Proto serialization. Inbound server endpoints are cleanly decoupled from TLS, allowing edge termination on port `4332` (`stratum-local+tls://`) via standard reverse proxies (HAProxy, Caddy, nginx).
* **Native Outbound TLS Client Support (`kj-tls`, opt-in):** Build with `-DENABLE_TLS=ON` to let outbound client and proxy connections (`stratum-router`, `stratum-pool`, `stratum-sv1-miner-gateway`, `stratum-sv1-pool-proxy`) use native embedded TLS encryption (`stratum-local+tls://` on port `4332`, `stratum-local+wss://` on port `443`) via Cap'n Proto's async stream wrapper (`kj-tls`). Connects directly to TLS upstreams and pools with system CA trust store verification and custom CA pinning (`?ca=/path/to/ca.crt`), eliminating the need for external port-forwarding utilities like `stunnel` or `socat`.
* **Optional Multicast Job Distribution (`stratum-local+mcast://`):** UDP multicast job distribution fits an entire candidate block template into a single ~800–850 byte datagram for O(1) distribution across dense local mining farms.
* **Modular Companion Proxies:** A composable suite of companion proxies (`ws`, `sv1`, `router`) decouples transcoding, fleet routing, and dashboard traffic from the core mining loop.
* **Vendored Bitcoin Core SHA-256 & Zero Crypto Dependencies:** Incorporates Bitcoin Core's hardware-accelerated `CSHA256` (AVX2, SSE4.1, x86 SHA-NI, ARMv8 Crypto), eliminating external `libssl`/`libcrypto` runtime dependencies for PoW validation and mining routines.
* **Cap'n Proto Zero-Copy Serialization:** Embedded-friendly binary schema eliminating JSON heap fragmentation, ASCII string parsing, and hexadecimal decoding on microcontrollers.
* **Autonomous & Delegated Templates:** Autonomous miners can specify custom payout addresses and soft-fork versionbits, while fleet managers can configure centralized cold-storage payouts with `unallocatedSats = 0`.
* **Accountless On-Chain PPLNS Pooling (`stratum-pool`):** Leaves a ≥ 546-sat `unallocatedSats` finder reservation on synthesized jobs so miners automatically include PoW-committed payout `scriptPubKey`s in `SubmitShare.minerVouts` on every share without misusing `RegisterRequest.userIdentity`, while preserving byte-identical `MiningJob` broadcasts and associative coinbase output composition (`V_miner || V_pool || T_up`).
* **Consensus Pre-Validation:** Leverages Bitcoin Core's `Mining.checkBlock(checkPow = false)` IPC interface to validate custom coinbase constructions, BIP 34 height commitments, and BIP 141 SegWit commitments on lower-difficulty shares before a block is solved.
* **Non-Custodial Fee & Output Injection:** Intermediary proxies and pools can inject mandatory fee payouts with O(1) computational complexity (0 SHA-256 hashes, 0 Merkle recalculations).
* **Associative Coinbase Graffiti Chaining:** Full end-to-end support for custom scriptSig graffiti across `stratum-locald`, `stratum-router`, `stratum-pool`, and `stratum-sv1-miner-gateway` in Open Mode (`scriptSigHead || minerExtranonce || templateGraffiti || minerGraffiti || scriptSigTail`). Intermediaries transparently append downstream while prepending upstream, guaranteeing byte-identical block hashes without post-PoW mutation.
* **Decoupled Search-Space Partitioning (`sessionExtranonce`):** Self-describing High-Bit prefix slicing (`PrefixSlicer`) assigns disjoint worker partitions at registration (`RegisterResponse.sessionExtranonce`) while keeping `MiningJob` messages 100% broadcast-identical across multi-hop proxy trees, failover, and weighted job rotation.
* **Single MTU Efficiency:** All candidate mining jobs fit within ~800–850 bytes (≤ 58% of standard 1,448-byte TCP MSS), preventing network fragmentation and Wi-Fi packet assembly jitter.

---

## Protocol Comparison

| Metric / Feature | Stratum V1 | Stratum V2 (SV2) | Stratum Local |
| :--- | :--- | :--- | :--- |
| **Transport Protocol** | Raw TCP Stream | TCP with Noise encryption | Framed TCP (Default), UDP Multicast, Local IPC, or WebSocket ([BIP Appendix A](spec/bip-stratum-local.md#appendix-a-transport-bindings-network-framing)) |
| **Ports for Open Templates** | N/A (Closed) | 3 ports (Mining, JDP, TDP) | 1 single port (TCP default; optional multicast on LAN) |
| **Serialization** | ASCII JSON-RPC | Binary frames | Cap'n Proto (Unpacked) |
| **Transaction List Overhead** | None (Closed) | Full `wtxid` list (~96 KB) | Merkle Path only (~384 bytes) |
| **Coinbase Output Autonomy** | Closed | Closed (Standard/Extended); Open (JDP) | Configurable via `unallocatedSats` |
| **Consensus Pre-Validation** | No | No | Yes (`Mining.checkBlock`) |
| **Non-Custodial Fee Injection** | No | Custom proxy logic | Native via `templateVouts` |
| **Embedded Client Footprint** | Dynamic JSON parsing | Complex multi-role state machine | Zero-allocation pointer offsets |

---

## Repository Structure

```
stratum-local/
├── proto/                     # Canonical wire schemas (stratum.capnp, Bitcoin IPC, MP)
├── include/stratum-local/     # Public C++ headers
├── src/
│   ├── locald/                # stratum-locald (core companion mining daemon)
│   ├── pool/                  # stratum-pool (accountless PPLNS micro-pool coordinator)
│   ├── observer/              # stratum-observer (observability, Prometheus metrics, REST, WS)
│   ├── router/                # stratum-router (multi-upstream failover & weighted job rotation)
│   ├── sv1/                   # stratum-sv1-miner-gateway & stratum-sv1-pool-proxy (Stratum V1 miner gateway & pool proxy)
│   ├── protocol/              # Wire & validation logic (validator, prefix slicer, vardiff, codecs)
│   ├── net/                   # Direct Framed TCP server, endpoints, UDP multicast, HTTP/WS
│   ├── ipc/                   # Bitcoin Core multiprocess IPC client (interfaces::Mining)
│   ├── crypto/                # Vendored Bitcoin Core SIMD SHA-256 (AVX2, SSE4.1, SHA-NI)
│   ├── compat/                # Bitcoin address codecs (Base58, SegWit, script builder)
│   ├── config.cpp             # Core server config & Bitcoin payout policy engine
│   └── service_config.cpp     # Unified INI / CLI loader for companion daemons
├── tools/
│   └── stratum-miner-sim.cpp  # Headless hardware miner simulator
└── tests/
    ├── unit/                  # Unit tests (varint, Cap'n Proto wire, TCP, codecs, vardiff)
    ├── integration/           # Asynchronous end-to-end multi-socket integration tests
    └── regtest/               # Integration tests with Bitcoin Core multiprocess node
```

---

## Quickstart & Build Instructions

### Prerequisites
* CMake 3.20+
* Clang 14+ or GCC 11+ (C++20 support)
* Cap'n Proto compiler and C++ runtime (`capnproto`, `libcapnp-dev`)
* Optional: `kj-tls` and OpenSSL for native outbound TLS (`-DENABLE_TLS=ON`)

### Compiling & Testing
```bash
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
cmake --build . -j$(nproc)
ctest --output-on-failure
```

### Bitcoin Core Requirements

Requires the multiprocess `bitcoin-node` binary (not the standard `bitcoind`) started with `-ipcbind=unix:/run/bitcoind/mining.sock`. Bitcoin Core v31.1 and v32.x are supported; `stratum-locald` selects the available submission method automatically, with no configuration.

Bitcoin Core 32+ validates Mining IPC template options instead of clamping them, and refuses to start when `-blockmaxweight < -blockreservedweight`. Ensure the node's `-blockmaxweight` covers `stratum-locald`'s `blockreservedweight` (default `8000` WU, range `2000`–`4000000`). Use `-debug=mining` for node-side template diagnostics.

### Build Configuration Options
| CMake Option | Default | Description |
| :--- | :--- | :--- |
| `-DENABLE_TLS=ON` | `OFF` | Enables native outbound TLS client support via `kj-tls`. Automatically detects system `kj-tls` and OpenSSL. |
| `-DENABLE_TLS=OFF` | `OFF` | Default. Keeps the build free of OpenSSL and `kj-tls`, suitable for local and embedded deployments. |

### Running Regtest Integration Test
```bash
python3 tests/regtest/01_solo_mining_regtest.py
```

---

## Configuration

All components share a unified Bitcoin Core INI-style configuration file format (`key=value`) and command-line interface with hierarchical search order (`CLI args` > `-c <path>` > `./stratum-local.conf` > `~/.stratum-local/stratum-local.conf` > `/etc/stratum-local/stratum-local.conf`).

* **Comprehensive Configuration Guide:** [docs/configuration.md](docs/configuration.md)
* **Deployment Topologies & Architectures:** [docs/topologies.md](docs/topologies.md)
* **Master Configuration Template:** [config/stratum-local.conf.example](config/stratum-local.conf.example)

---

## Extensible Companion Ecosystem & Future Extensions

Stratum Local's associative output composition (`TxOut_total = V_miner || V_proxy || T_up`) and Leaf 0 Merkle path invariance enable lightweight companion proxies to inject coinbase components with zero SHA-256 recalculation:

* **Cryptographic Commitment Proxies (`OP_RETURN` Generators):** Zero-satoshi state commitments such as AuxPoW merge mining (`stratum-rsk-proxy`), OpenTimestamps notarization (`stratum-ots-proxy`), and BIP 301 Blind Merged Mining (`stratum-bmm-proxy`).
* **Monetary Distribution Proxies (Value-Bearing `TxOut` Generators):** Non-custodial on-chain reward slicing such as facility hosting fee deduction (`stratum-fee-proxy`), mining syndicate splits (`stratum-coop-proxy`), and autonomous PPLNS pooling (`stratum-pool`).
* **Header Governance Proxies (`versionRollingMask` Modulators):** Soft-fork signaling proxies (`stratum-voting-proxy`) that dynamically unmask BIP 8/9 version bits, delegating consensus voting to individual ASICs rather than centralized pools.

### Embedded Accumulators & Non-IP Transports

These directions are exploratory and not implemented in this repository.

The static-buffer profile in [Appendix B](spec/bip-stratum-local.md#appendix-b-minimal-embedded-profile--buffer-sizing) makes a **single-upstream MCU accumulator** practical on ESP32- or STM32-class hardware: it registers upstream with `nominalHashRate = 0`, allocates per-miner `sessionExtranonce` prefixes, runs downstream vardiff, and aggregates shares over one connection.

Broadcast-identical `MiningJob` messages also open non-IP fan-out options:

* **Thread / 802.15.4:** IPv6 multicast for one-to-many job delivery, with unicast registration and shares.
* **BLE 5:** extended or periodic advertising for job broadcast, with L2CAP CoC connections or PAwR response slots for shares.
* **ESP-NOW, CAN/CAN-FD, raw sub-GHz:** native broadcast job delivery plus a small reliable-unicast layer for shares.
* **LoRaWAN:** telemetry and status only; payload, duty-cycle, and latency limits rule out the mining data path.

Thread multicast removes per-miner job transfers outright. BLE broadcast scales the job downlink, while the share return path (connection slots or PAwR response slots) sets the practical miner count.

For complete data-flow diagrams and operational invariants, see [Topology 8: Auxiliary Commitments & Non-Custodial Output Injection](docs/topologies.md#topology-8-auxiliary-commitments--non-custodial-output-injection-rsk-ots-bmm-facility-fees).

---

## Documentation & Specification

* **Protocol Specification:** [bip-stratum-local.md](https://git.mutatrum.com/mutatrum/bips/src/branch/stratum-local/bip-stratum-local.md)
* **Configuration Guide:** [docs/configuration.md](docs/configuration.md)
* **Deployment Topologies:** [docs/topologies.md](docs/topologies.md)
* **Core Mining Daemon:** [src/locald/README.md](src/locald/README.md)
* **Observability & Web Gateway:** [src/observer/README.md](src/observer/README.md)
* **Stratum V1 Gateway & Bridge:** [src/sv1/README.md](src/sv1/README.md)
* **Multi-Upstream Router:** [src/router/README.md](src/router/README.md)
* **PPLNS Micro-Pool (`stratum-pool`):** [src/pool/README.md](src/pool/README.md)
* **Protocol Translation Reference:** [docs/translation-reference.md](docs/translation-reference.md)
* **Web & Browser Bindings:** [docs/web-bindings.md](docs/web-bindings.md)
* **Upstream Bitcoin Core IPC:** [interfaces::Mining](https://github.com/bitcoin/bitcoin/blob/master/src/ipc/capnp/mining.capnp)

---

## License

BSD-2-Clause OR CC0-1.0 (Conforming to BIP standards).
