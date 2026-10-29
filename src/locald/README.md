# Stratum Local Companion Mining Daemon (`stratum-locald`)

> **Reference Companion Mining Daemon for Bitcoin Core multiprocess IPC (`interfaces::Mining`) with Cap'n Proto Serialization & Consensus Pre-Validation**

`stratum-locald` is the core reference daemon for the **Stratum Local** protocol specified in [BIP: Stratum Local](https://git.mutatrum.com/mutatrum/bips/src/branch/stratum-local/bip-stratum-local.md).

It bridges Bitcoin Core v32+ (and v31.1) multiprocess Cap'n Proto IPC (`interfaces::Mining` via `mining.capnp`) to autonomous local miners (such as the Bitaxe, ESP32 microcontrollers, and ASIC control boards) using a lightweight, zero-allocation binary wire protocol.

---

## Architecture Overview

```
 ┌──────────────────────┐             ┌─────────────────────┐             ┌─────────────────────┐
 │  Bitcoin Core Node   │  Cap'n IPC  │   stratum-locald    │ Framed TCP  │ Autonomous Miners   │
 │  (bitcoin-node)      │ ──────────> │   (Mining Reactor)  │ ──────────> │ (Bitaxe, ESP32,     │
 │  interfaces::Mining  │ <────────── │   Port 3332         │ <────────── │  ASIC Controllers)  │
 └──────────────────────┘             └──────────┬──────────┘             └─────────────────────┘
                                                 │
                                                 ├──────────────────────> UDP Multicast Farm LAN
                                                 │                        (239.255.33.32:3332)
                                                 │
                                                 └──────────────────────> Local UNIX Domain Socket
                                                                          (/run/stratum-local/stratum.sock)
                                                                          (Consumed by stratum-observer,
                                                                           stratum-sv1-miner-gateway, etc.)
```

Observability, browser WebSockets, Prometheus metrics, and REST polling are decoupled from `stratum-locald` into the companion daemon [stratum-observer](../observer/README.md), ensuring that web traffic and dashboard scrapers cannot block or add latency to hardware mining loops.

---

## Core Capabilities

1. **Direct Framed TCP Transport (`stratum-local://`)**:
   - Serves clients on default port `3332` with a 4-byte big-endian length prefix and unpacked Cap'n Proto serialization.
   - Cleanly decoupled from TLS; public endpoints encapsulate port `4332` via standard reverse proxies (HAProxy, Caddy, nginx).
2. **Local UNIX Domain Socket (`stratum-local+unix://`)**:
   - Listens on `/run/stratum-local/stratum.sock` for zero-overhead, sub-millisecond local IPC with companion daemons (`stratum-observer`, `stratum-sv1-miner-gateway`, `stratum-pool`).
3. **Consensus Pre-Validation**:
   - Leverages Bitcoin Core's `Mining.checkBlock(checkPow = false)` IPC interface to validate custom coinbase constructions, BIP 34 height commitments, and BIP 141 SegWit commitments on lower-difficulty shares before a block is solved.
4. **Decoupled Search-Space Partitioning (`PrefixSlicer`)**:
   - Assigns disjoint worker partitions at registration (`RegisterResponse.sessionExtranonce`) while keeping `MiningJob` messages 100% broadcast-identical across downstream clients.
5. **Flexible Payout Policy Engine**:
   - Supports 100% full solo block rewards to cold storage, basis points (`<N>bps`), parts per million (`<N>ppm`), floating percentage splits (`<N>%`), or fixed amounts (`<N>sat`) with automatic dust threshold enforcement.
6. **UDP Multicast Job Distribution (`stratum-local+mcast://`)**:
   - Fits entire candidate block templates into a single ~800–850 byte datagram for $O(1)$ distribution across dense local mining farms without network fragmentation.
7. **Zero HTTP/SSL Overhead (Decoupled Telemetry)**:
   - Eliminates web servers and runtime SSL dependencies from the mining daemon. Telemetry, Prometheus `/metrics`, and WebSockets are served out-of-band by the companion `stratum-observer` daemon over the local UNIX domain socket.
8. **Coinbase Graffiti & ScriptSig Composition**:
   - For open templates (`scriptSigLen == 0`), candidate coinbase scriptSigs support associative chaining (`scriptSigHead || minerExtranonce || templateGraffiti || minerGraffiti || scriptSigTail`). Operator-configured `--graffiti` is placed in `templateGraffiti`, while remaining budget is delegated downstream for proxy, pool, or miner graffiti.

---

## Command-Line Usage

```bash
stratum-locald [options]
```

### Options Reference

| Flag | Argument | Default | Description |
| :--- | :--- | :--- | :--- |
| `-c, --config` | `<path>` | *(search path)* | Path to configuration file (`stratum-local.conf`). |
| `--magic` | `<hex\|dec>` | `0xD9B4BEF9` | 4-byte Bitcoin P2P network magic (mainnet: `0xD9B4BEF9`, regtest: `0xDAB5BFFA`). |
| `--bind` | `<address>` | `0.0.0.0` | IP address to bind listeners. |
| `--port` | `<port>` | `3332` | Direct Framed TCP listener port. |
| `--listensocket` | `<path>` | `/run/stratum-local/stratum.sock` | Local UNIX domain socket listener (`none` to disable). |
| `--ipcsocket` | `<path>` | `/run/bitcoind/mining.sock` | Path to `bitcoin-node` multiprocess mining IPC socket. |
| `--payout` | `<addr[:spec]>` | *(none)* | Server payout rule (repeatable). E.g. `bc1q...:100%` or `bc1q...:100bps`. |
| `--allow-unallocated` | *(none)* | `false` | Allow shares that leave unallocated block rewards. |
| `--val-cache-size` | `<count>` | `1000` | Max consensus pre-validated `scriptPubKey`s to cache. |
| `--graffiti` | `<text>` | *(none)* | Server graffiti text appended to candidate coinbase template graffiti. |
| `--workers` | `<count>` | `1` | Number of worker reactor threads (`0` or `auto` = hardware concurrency). |
| `--block-reserved-weight` | `<wu>` | `8000` | Coinbase transaction weight reservation in WU (min 2000). |
| `--template-interval` | `<sec>` | `25.0` | Cadence in seconds to refresh templates and reset miner watchdogs. |
| `--fee-threshold` | `<sats>` | `50000` | Mempool fee increase in satoshis to trigger immediate template refresh. |
| `--target-interval` | `<sec>` | `10.0` | Target share submission cadence for dynamic vardiff. |
| `--retarget-interval` | `<sec>` | `30.0` | Minimum interval between retargets and grace window. |
| `--vardiff-trigger` | `<sec>` | `60.0` | Silence interval before triggering vardiff step-down. |
| `--min-diff` | `<diff>` | `1.0` | Minimum difficulty floor and valid PoW cutoff. |
| `--initial-diff` | `<diff>` | `1.0` | Initial difficulty for workers without declared nominal hashrate. |
| `--max-hashrate` | `<rate>` | `0` (unlimited) | Maximum allowed worker hashrate cap (e.g. `5TH`, `500GH`). |
| `--max-diff` | `<diff>` | `1e15` | Maximum allowed difficulty ceiling in vardiff. |
| `--timeout` | `<sec>` | `180` | Worker inactivity timeout in seconds. |
| `--mcast` | *(none)* | `disabled` | Enable UDP multicast job distribution (use `--no-mcast` to disable). |
| `--mcast-group` | `<ip[:port]>` | `239.255.33.32:3332` | Multicast group IP and optional port. |
| `--mcast-ttl` | `<ttl>` | `1` | Multicast datagram time-to-live. |
| `--loglevel` | `<level>` | `info` | Logging level (`trace`, `debug`, `info`, `warn`, `error`, `off`). |
| `-v, --verbose` | *(none)* | `false` | Verbose logging (alias for `--loglevel debug`). |
| `-q, --quiet` | *(none)* | `false` | Quiet logging (alias for `--loglevel warn`). |
| `-h, --help` | *(none)* | - | Display help and exit. |

---

## Configuration File Usage

Options can be defined inside the `[server]` section of `stratum-local.conf` (or at the top of the file without a section header):

```ini
# /etc/stratum-local/stratum-local.conf

[server]
magic=0xD9B4BEF9
bind=0.0.0.0
port=3332
ipcsocket=/run/bitcoind/mining.sock
listensocket=/run/stratum-local/stratum.sock

# Payout destination (100% full solo reward to cold storage)
payout=bc1qxxxxxxmycoldstorageaddress...:100%

# Mempool and template refresh tuning
templateinterval=25.0
feethreshold=50000

# Concurrency & cache
workers=4
valcachesize=2000

# Mining vardiff defaults
target_interval=10.0
min_diff=1.0

# Optional UDP Multicast for dense local LAN farms
mcast=1
mcastgroup=239.255.33.32:3332
mcastttl=1
```

For the master configuration reference covering all companion daemons, consult the [Comprehensive Configuration Guide](../../docs/configuration.md) and [config/stratum-local.conf.example](../../config/stratum-local.conf.example).

---

## Running `stratum-locald`

### 1. Solo Mining with Local Bitcoin Core Node
```bash
./build/stratum-locald \
  --ipcsocket /run/bitcoind/mining.sock \
  --payout bc1qxxxxxx...:100% \
  --port 3332
```

### 2. Multi-Party Payout Split (e.g. 98% Miner, 2% Dev/Host)
```bash
./build/stratum-locald \
  --ipcsocket /run/bitcoind/mining.sock \
  --payout bc1qcoldstorage...:98% \
  --payout bc1qhostingfee...:200bps \
  --port 3332
```

### 3. Regtest Testing with Multicast Enabled
```bash
./build/stratum-locald \
  --magic 0xDAB5BFFA \
  --ipcsocket /tmp/mining_regtest.sock \
  --payout bcrt1qxxxxxx... \
  --allow-unallocated \
  --mcast \
  --loglevel debug
```
