# Stratum Local Server (`sl-server`)

> **Reference Server for Bitcoin Core multiprocess IPC (`interfaces::Mining`) with Cap'n Proto Serialization & Consensus Pre-Validation**

`sl-server` is the core reference server for the **Stratum Local** protocol specified in [BIP: Stratum Local](https://git.mutatrum.com/mutatrum/bips/src/branch/stratum-local/bip-stratum-local.md).

It bridges Bitcoin Core v32+ (and v31.1) multiprocess Cap'n Proto IPC (`interfaces::Mining` via `mining.capnp`) to autonomous local miners (such as the Bitaxe, ESP32 microcontrollers, and ASIC control boards) using a lightweight, zero-allocation binary wire protocol.

---

## Architecture Overview

```
 ┌──────────────────────┐             ┌─────────────────────┐             ┌─────────────────────┐
 │  Bitcoin Core Node   │  Cap'n IPC  │   sl-server         │ Framed TCP  │ Autonomous Miners   │
 │  (bitcoin-node)      │ ──────────> │   (Mining Reactor)  │ ──────────> │ (Bitaxe, ESP32,     │
 │  interfaces::Mining  │ <────────── │   Port 3332         │ <────────── │  ASIC Controllers)  │
 └──────────────────────┘             └──────────┬──────────┘             └─────────────────────┘
                                                 │
                                                 ├──────────────────────> Optional UDP Multicast (LAN)
                                                 │                        (239.255.33.32:3332)
                                                 │
                                                 └──────────────────────> Local UNIX Domain Socket
                                                                          (/run/sl/sl.sock)
                                                                          (Consumed by sl-observer,
                                                                           sl-sv1-listener, etc.)
```

Observability, browser WebSockets, Prometheus metrics, and REST polling are decoupled from `sl-server` into the companion daemon [sl-observer](../observer/README.md), ensuring that web traffic and dashboard scrapers cannot block or add latency to hardware mining loops.

---

## Configuration & Command-Line Usage

For all `[server]` and `[common]` INI keys and CLI flags, see [Comprehensive Configuration Guide — §3.1 Core Server (`sl-server`)](../../docs/configuration.md#31-core-server-sl-server) and [config/sl.conf.example](../../config/sl.conf.example).

### 1. Minimal Server (Default Socket & Listener, Open `unallocatedSats`)
```bash
./build/sl-server
```

### 2. Home Solo Mining Locked to Your Cold Storage (Server-Managed Payouts)
```bash
./build/sl-server \
  --ipcsocket /run/bitcoind/mining.sock \
  --payout bc1qxxxxxx...:100% \
  --listen tcp://0.0.0.0:3332
```

### 3. Multi-Party Payout Split (e.g. 98% Miner, 2% Dev/Host)
```bash
./build/sl-server \
  --ipcsocket /run/bitcoind/mining.sock \
  --payout bc1qcoldstorage...:98% \
  --payout bc1qhostingfee...:200bps \
  --listen tcp://0.0.0.0:3332
```

### 4. Regtest Testing with Multicast Enabled
```bash
./build/sl-server \
  --magic 0xDAB5BFFA \
  --ipcsocket /tmp/mining_regtest.sock \
  --payout bcrt1qxxxxxx... \
  --mcast \
  --loglevel debug
```
