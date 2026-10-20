# Stratum Local (`stratum-locald`)

> **Binary Mining Protocol for Local Networks with Cap'n Proto Serialization & Consensus Pre-Validation**

`stratum-local` is the reference implementation and companion daemon suite for the **Stratum Local** mining protocol specified in [BIP: Stratum Local](https://git.mutatrum.com/mutatrum/bips/src/branch/stratum-local/bip-stratum-local.md).

It bridges Bitcoin Core v32+ (and v31.1) multiprocess Cap'n Proto IPC (`interfaces::Mining` via `mining.capnp`) to autonomous local miners (such as the Bitaxe, ESP32 microcontrollers, and ASIC control boards) using a lightweight, zero-allocation binary wire protocol.

---

## Built Components & Executables

Building this repository (`cmake --build build`) produces the following components:

| Binary | Source Location | Role | Description |
| :--- | :--- | :--- | :--- |
| **`stratum-locald`** | [`src/main.cpp`](src/main.cpp) | Core Daemon | Reference Bitcoin Core companion mining daemon. Interfaces node IPC (`createNewBlock` / `submitSolution`), serves Direct Framed TCP on port `3332`, performs consensus pre-validation (`checkBlock`), and broadcasts UDP Multicast templates. |
| **`stratum-ws-proxy`** | [`src/proxies/ws/`](src/proxies/ws/README.md) | Web & Observability | WebSocket & HTTP telemetry gateway. Serves binary WebSockets (`/ws/capnp`), real-time JSON event streams (`/ws/json`), REST polling (`/job.json`), status telemetry (`/status`), and Prometheus metrics (`/metrics`). |
| **`stratum-sv1-proxy`** | [`src/proxies/sv1/`](src/proxies/sv1/README.md) | Translation Bridge | Bidirectional Stratum V1 bridge. Translates between legacy SV1 ASIC hardware and Stratum Local daemons (Mode A: ASIC Gateway; Mode B: Upstream Pool Bridge). |
| **`stratum-failover`** | [`src/proxies/failover/`](src/proxies/failover/README.md) | High Availability | Upstream failover arbiter and template multiplexer. Maintains persistent connections across multiple upstreams with Hot Standby, Cold Standby, Race-to-Tip, and Highest-Reward policies. |
| **`stratum-splitter`** | [`src/proxies/splitter/`](src/proxies/splitter/README.md) | Traffic Management | Hashrate splitter and fleet router. Distributes connected miners across multiple upstream targets by proportional weight (e.g. 70/30 split) or worker identity tags. |
| **`stratum-pool`** | [`src/mining/`](src/mining/README.md) | Micro-Pool | Accountless on-chain PPLNS pool coordinator. Reserves a $\ge 546$-sat `unallocatedSats` finder slot so miners self-declare PoW-committed `scriptPubKey`s via `SubmitShare.minerVouts` from share #1 while keeping `MiningJob` broadcasts byte-identical. |
| **`stratum-miner-sim`** | [`tools/stratum-miner-sim.cpp`](tools/stratum-miner-sim.cpp) | Test Harness | Headless simulated miner client for benchmarking, automated testing, and network verification. |

---

## Key Features

* **Default Transport: Direct Framed TCP (`stratum-local://`):** Uses standard port `3332` with a 4-byte big-endian length prefix and unpacked Cap'n Proto serialization. Cleanly decoupled from TLS; wide-area public deployments encapsulate port `4332` (`stratum-local+tls://`) via standard reverse proxies (HAProxy, stunnel, Caddy).
* **Optional Multicast Job Distribution (`stratum-local+mcast://`):** UDP multicast job distribution fits an entire candidate block template into a single ~800–850 byte datagram for $\mathcal{O}(1)$ distribution across dense local mining farms.
* **Modular Companion Proxies:** A composable suite of companion proxies (`ws`, `sv1`, `failover`, `splitter`) decouples transcoding, fleet routing, and dashboard traffic from the core mining loop.
* **Vendored Bitcoin Core SHA-256 & Zero Crypto Dependencies:** Incorporates Bitcoin Core's hardware-accelerated `CSHA256` (AVX2, SSE4.1, x86 SHA-NI, ARMv8 Crypto), eliminating external `libssl`/`libcrypto` runtime dependencies.
* **Cap'n Proto Zero-Copy Serialization:** Embedded-friendly binary schema eliminating JSON heap fragmentation, ASCII string parsing, and hexadecimal decoding on microcontrollers.
* **Autonomous & Delegated Templates:** Autonomous miners can specify custom payout addresses and soft-fork versionbits, while fleet managers can configure centralized cold-storage payouts with `unallocatedSats = 0`.
* **Accountless On-Chain PPLNS Pooling (`stratum-pool`):** Leaves a $\ge 546$-sat `unallocatedSats` finder reservation on synthesized jobs so miners automatically include PoW-committed payout `scriptPubKey`s in `SubmitShare.minerVouts` on every share without misusing `RegisterRequest.userIdentity`, while preserving byte-identical `MiningJob` broadcasts and associative coinbase output composition ($V_{\text{miner}} \;\|\; V_{\text{pool}} \;\|\; T_{\text{up}}$).
* **Consensus Pre-Validation:** Leverages Bitcoin Core's `Mining.checkBlock(checkPow = false)` IPC interface to validate custom coinbase constructions, BIP 34 height commitments, and BIP 141 SegWit commitments on lower-difficulty shares before a block is solved.
* **Non-Custodial Fee & Output Injection:** Intermediary proxies and pools can inject mandatory fee payouts with $\mathcal{O}(1)$ computational complexity (0 SHA-256 hashes, 0 Merkle recalculations).
* **Self-Describing Multi-Hop Nonce Partitioning (`LEB4` + `jobPrefix`):** 1-based Nibble-LEB4 encoding with associative `Combine(jobPrefix, workerPrefix)` guarantees disjoint extranonce search spaces across multi-hop proxy trees, failovers, and splitters while keeping `MiningJob` messages 100% broadcast-identical.
* **Single MTU Efficiency:** All candidate mining jobs fit within ~800–850 bytes ($\le 58\%$ of standard 1,448-byte TCP MSS), preventing network fragmentation and Wi-Fi packet assembly jitter.

---

## Repository Structure

```
stratum-local/
├── proto/
│   └── stratum.capnp          # Canonical wire schema conforming to BIP Stratum Local
├── include/stratum-local/     # Public C++ headers (TCP, endpoints, vardiff, proxies)
├── src/
│   ├── main.cpp               # Core mining daemon (stratum-locald)
│   ├── validator.cpp          # 6-layer protocol share & job validation engine
│   ├── net/                   # Direct Framed TCP server, endpoints, and UDP multicast
│   ├── ipc/                   # Bitcoin Core multiprocess IPC client (interfaces::Mining)
│   ├── crypto/                # Vendored Bitcoin Core SIMD SHA-256 (AVX2, SSE4.1, SHA-NI)
│   ├── mining/                # PPLNS micro-pool coordinator, vardiff, prefix slicer
│   └── proxies/               # Modular companion proxies:
│       ├── proxy_config.cpp   # Unified INI / CLI proxy configuration parser
│       ├── ws/                # stratum-ws-proxy (WebSocket & JSON/Prometheus gateway)
│       ├── sv1/               # stratum-sv1-proxy (Bidirectional Stratum V1 bridge & coinbase splitter)
│       ├── failover/          # stratum-failover (Upstream failover & template arbiter)
│       └── splitter/          # stratum-splitter (Dynamic hashrate splitter & router)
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

### Compiling & Testing
```bash
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
cmake --build . -j$(nproc)
ctest --output-on-failure
```

### Running Regtest Integration Test
```bash
python3 tests/regtest/01_solo_mining_regtest.py
```

---

## Documentation & Specification

* **Protocol Specification:** [bip-stratum-local.md](https://git.mutatrum.com/mutatrum/bips/src/branch/stratum-local/bip-stratum-local.md)
* **Proxy Suite Guide:** [src/proxies/README.md](src/proxies/README.md)
* **Stratum V1 Proxy:** [src/proxies/sv1/README.md](src/proxies/sv1/README.md)
* **WebSocket Proxy:** [src/proxies/ws/README.md](src/proxies/ws/README.md)
* **Failover Arbiter:** [src/proxies/failover/README.md](src/proxies/failover/README.md)
* **Hashrate Splitter:** [src/proxies/splitter/README.md](src/proxies/splitter/README.md)
* **PPLNS Micro-Pool (`stratum-pool`):** [src/mining/README.md](src/mining/README.md)
* **Upstream Bitcoin Core IPC:** [interfaces::Mining](https://github.com/bitcoin/bitcoin/blob/master/src/ipc/capnp/mining.capnp)

---

## License

BSD-2-Clause OR CC0-1.0 (Conforming to BIP standards).
