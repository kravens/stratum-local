# stratum-zmq-proxy

A high-performance, multi-tenant Stratum-ZMQ proxy, dynamic difficulty decoupler (vardiff), and legacy Stratum V1 protocol gateway for Bitcoin mining operations.

`stratum-zmq-proxy` operates as a middleware layer between downstream mining hardware fleets and upstream Stratum-ZMQ block/job providers.

---

## Architecture & Ecosystem Role

The operational migration path for Stratum-ZMQ is structured top-down:
1. **Node Layer:** Bitcoin Core is upgraded to Stratum-ZMQ (native `-zmqpubminingjob` / `-zmqsubmitsolution` or via `stratum-zmq-bridge`).
2. **Middleware Layer:** Deploy `stratum-zmq-proxy`, which connects exclusively via Stratum-ZMQ upstream.
3. **Miner Layer:** Miners connect via native Stratum-ZMQ (ASICs, ESP32 miners) or continue using legacy Stratum V1 via the proxy's downstream JSON-RPC gateway.

```
                      ┌───────────────────────────────────────────────┐
                      │ UPSTREAM BLOCK PROVIDERS / POOLS              │
                      │ • Native Bitcoin Core (-zmqpubminingjob)      │
                      │ • bitcoind + stratum-zmq-bridge               │
                      │ • Stratum-ZMQ Pool / Proxy Endpoints          │
                      └───────────────────────┬───────────────────────┘
                                              │ Stratum-ZMQ (DEALER / SUB)
                      ┌───────────────────────▼───────────────────────┐
                      │ stratum-zmq-proxy                             │
                      │ • Upstream Multi-Session & Failover           │
                      │ • Multi-Tenant Routing (Hashrate Allocation)  │
                      │ • Downstream Vardiff & Share Filtering        │
                      │ • Hierarchical Extranonce Management          │
                      │ • Downstream Dual Protocol Engine:            │
                      │   - Stratum-ZMQ (Multicast EPGM / ROUTER)     │
                      │   - Stratum V1 (JSON-RPC over TCP)            │
                      │ • Zero-Allocation Template Ring Buffer        │
                      │ • Prometheus Metrics & Hot-Reload Config      │
                      └──────────────┬─────────────────┬──────────────┘
                                     │                 │
                  Stratum-ZMQ Stream │                 │ Legacy Stratum V1
                 (Multicast / Unicast│                 │ (JSON-RPC over TCP)
                                     ▼                 ▼
                         ┌─────────────────┐     ┌─────────────────┐
                         │ Native ASICs &  │     │ Stock ASICs     │
                         │ ESP32 Miners    │     │ (Antminer,      │
                         │ (Stratum-ZMQ)   │     │  Whatsminer)    │
                         └─────────────────┘     └─────────────────┘
```

---

## Core Capabilities

- **Protocol Decoupling:**
  - **Upstream:** 100% Stratum-ZMQ binary framing (`zmq_protocol.h`) using ZeroMQ `DEALER` (unicast commands/submissions) and `SUB` (job streaming).
  - **Downstream:** Dual-mode support for both high-efficiency native Stratum-ZMQ clients (`ROUTER` / `PUB` / `EPGM` multicast) and legacy Stratum V1 ASIC fleets (`epoll`-driven line-delimited JSON-RPC).

- **Dynamic Difficulty Decoupling (Vardiff):**
  - Per-worker exponential moving average (EMA) difficulty controller targeting configurable share intervals (e.g., 4–6 shares/minute).
  - In-band retargeting via `next_diff` in Message 0x06 (`ZMQ_TOPIC_ACK`) without out-of-band renegotiation overhead.
  - Upstream share filtering: absorbs and tallies local-diff shares; forwards pool-diff qualifying shares and winning candidate blocks upstream.

- **Zero-Allocation Template Cache:**
  - Thread-safe circular ring buffer storing candidate block templates and Merkle branch arrays in fixed-layout slots, eliminating dynamic heap allocations in hot share validation paths.

- **Hierarchical Extranonce Management:**
  - Dynamic prefix partitioning using `extranonce1_mask` (Message 0x02) to prevent search-space overlap across multi-tier proxy deployments, racks, and individual ASICs.

- **Hardware Line-Rate Multicast:**
  - Instant job broadcasting (Message 0x03) and stale interrupts (Message 0x04) via Pragmatic General Multicast (`epgm://`) and UDP multicast.
  - Stream Retain Mode (`share_diff = 0.0`) allowing multicast job broadcasts without overriding individual worker in-band vardiff targets.

---

## Directory Structure

```
stratum-zmq-proxy/
├── config/
│   └── proxy.conf.example    # Reference configuration template
│
├── include/
│   ├── zmq_protocol.h        # Canonical Stratum-ZMQ wire protocol definitions
│   ├── template_cache.h      # Zero-allocation candidate template ring buffer
│   ├── session.h             # Worker session table & extranonce allocator
│   ├── vardiff.h             # EMA dynamic difficulty engine
│   ├── merkle.h              # Double-SHA256, Merkle folding, header evaluation
│   └── uthash.h              # Fast hash map macros
│
├── src/
│   ├── core/
│   │   ├── template_cache.c  # Template ring buffer implementation
│   │   ├── session.c         # Session management & hierarchical extranonce
│   │   ├── vardiff.c         # Vardiff retargeting & decay logic
│   │   └── merkle.c          # Double-SHA256 & Merkle branch verification
│   │
│   ├── upstream/
│   │   ├── driver_zmq.h      # Stratum-ZMQ upstream client interface
│   │   └── driver_zmq.c      # DEALER/SUB upstream connection engine
│   │
│   ├── include/
│   │   ├── server_sv1.h      # Non-blocking Stratum V1 server interface
│   │   └── sv1_codec.h       # Stratum V1 protocol codec & coinbase splicing
│   │
│   └── downstream/
│       ├── server_zmq.h      # Downstream Stratum-ZMQ server interface
│       ├── server_zmq.c      # ROUTER/PUB downstream server with immediate dispatch
│       ├── server_sv1.h      # Downstream Stratum V1 epoll server header
│       ├── server_sv1.c      # Non-blocking epoll Stratum V1 JSON-RPC server
│       ├── sv1_codec.h       # Stratum V1 codec header
│       └── sv1_codec.c       # JSON-RPC parser, notify formatting, coinbase splicing
│
├── tests/
│   ├── test_template_cache.c # Ring buffer & eviction tests
│   ├── test_vardiff.c        # Vardiff convergence & decay tests
│   ├── test_extranonce.c     # Extranonce collision test (10k workers)
│   ├── test_proxy_e2e.c      # End-to-end ZMQ registration & submission flow
│   ├── test_sv1_codec.c      # Stratum V1 protocol encoding/decoding unit tests
│   └── test_sv1_server_e2e.c # End-to-end Stratum V1 server integration tests
│
├── Makefile                  # Build and test orchestration
└── README.md                 # Project documentation
```

---

## Configuration

Copy the reference configuration file to create your active profile:

```bash
cp config/proxy.conf.example config/proxy.conf
```

Edit `config/proxy.conf` to configure listener ports, vardiff parameters, and upstream Stratum-ZMQ endpoints. Local `config/proxy.conf` profiles are excluded by `.gitignore` to prevent committing site-specific configurations.

---

## Building & Testing

### Prerequisites

Install required libraries (Ubuntu / Debian):

```bash
sudo apt-get update
sudo apt-get install -y build-essential libzmq3-dev libssl-dev
```

### Build

Compile all modules with strict warnings and optimizations (`-Wall -Wextra -O2`):

```bash
make
```

### Run Test Suite

Execute all unit and end-to-end integration tests:

```bash
make test
```

Test output:

```
======================================
Running all Stratum Unit & E2E Tests
======================================
./tests/test_template_cache
test_cache_basic_and_rollover PASSED!
./tests/test_vardiff
=== All Vardiff Tests Passed Successfully! ===
./tests/test_extranonce
=== All Session & Extranonce Tests Passed! ===
./tests/test_proxy_e2e
=== All Proxy End-to-End Tests Passed! ===
./tests/test_sv1_codec
=== All Stratum V1 Codec Tests Passed! ===
./tests/test_sv1_server_e2e
=== All Stratum V1 Server Tests Passed! ===
======================================
All unit & E2E tests passed successfully!
======================================
```

---

## Specifications & References

- **BIP Stratum-ZMQ:** Specification document for the binary wire protocol.
- **Reference Bridge:** `stratum-zmq-bridge` (RPC-to-ZMQ translation bridge for standard `bitcoind`).
- **Core Node Integration:** Native `-zmqpubminingjob` and `-zmqsubmitsolution` in patched Bitcoin Core.
