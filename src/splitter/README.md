# Stratum Hashrate Splitter & Fleet Router (`stratum-splitter`)

A dynamic hashrate splitter, multiplexer, and fleet router for Bitcoin mining networks implementing the **BIP Stratum Local** protocol.

---

## Architecture Overview

```
 ┌──────────────────────┐             ┌────────────────────┐             ┌─────────────────────┐
 │  Downstream Fleet    │   Cap'n     │  stratum-splitter  │   Cap'n     │  Target A (e.g. 70%)│
 │  (Bitaxe, ASICs,     │ ──────────> │  (Routing Engine)  │ ──────────> ├─────────────────────┤
 │   Control Boards)    │ <────────── │                    │ <────────── │  Target B (e.g. 30%)│
 └──────────────────────┘             └────────────────────┘             └─────────────────────┘
```

`stratum-splitter` enables multi-target mining from a single unified local farm endpoint. Fleet operators can divide hardware capacity between solo mining and shared pools, or route distinct sub-fleets based on worker identifiers without reconfiguring hardware settings on individual devices.

---

## Routing Mechanisms

### 1. Weighted / Proportional Routing
Routes incoming miner connections probabilistically according to configured relative weights:
- Example: 70% to Pool A and 30% to Pool B (`weight:70=...`, `weight:30=...`).
- When a worker connects, the splitter assigns an upstream connection that balances the aggregate hashrate to match the desired distribution.

### 2. Worker Tag & Identity Routing
Routes workers deterministically based on their declared `userIdentity` in `RegisterRequest`:
- Example: Workers configured with username `solo.worker1` match route `tag:solo=...`.
- Workers with unmapped tags fall back to the default or highest-weight route.

---

## Endpoint Specifications

`stratum-splitter` supports both TCP network endpoints and high-speed local Unix domain stream sockets:
- `tcp://<host>:<port>` (e.g. `tcp://127.0.0.1:3332` or `tcp://pool.example.com:3332`)
- `unix://<path>` (e.g. `unix:///run/bitcoin/node.sock`)

---

## Command-Line Usage

```bash
stratum-splitter [options]
```

### Options:
- `-c, -conf, --conf, --config <path>`: Path to configuration file (default search: `./stratum-splitter.conf`, `~/.stratum-local/stratum-splitter.conf`, `/etc/stratum-local/stratum-splitter.conf`, or `[splitter]` in `stratum-local.conf`).
- `-r, --route <spec>`: Define route upstream. Can be specified multiple times.
  - Weighted format: `weight:<val>=<uri>` (e.g. `weight:70=tcp://127.0.0.1:3332`)
  - Tag-based format: `tag:<name>=<uri>` (e.g. `tag:solo=tcp://127.0.0.1:3332`)
  - Simple URI format: `<uri>` (defaults to weight 1.0)
- `-l, --listen <uri>`: Downstream miner listening endpoint (default: `tcp://0.0.0.0:3332`).
- `--magic <hex|dec>`: 4-byte Bitcoin network magic (default: `0xD9B4BEF9`).
- `--timeout <sec>`: Client inactivity timeout in seconds (default: `180s`).
- `--loglevel, --log-level <level>`: Logging verbosity (`trace`, `debug`, `info`, `warn`, `error`, default: `info`).
- `-v, --verbose`: Verbose logging (alias for `--loglevel debug`).
- `-q, --quiet`: Quiet logging (alias for `--loglevel warn`).
- `-h, --help`: Display help and options.

### Examples:

#### 1. 80/20 Hashrate Split Between Solo Node and Shared Pool:
```bash
./build/stratum-splitter \
  -r weight:80=tcp://127.0.0.1:3332 \
  -r weight:20=tcp://pool.example.com:3332 \
  -l tcp://0.0.0.0:3332
```

#### 2. Tag-Based Routing by Worker Prefix:
Workers registered as `solo.*` route to local node, while `ocean.*` route to an external pool:
```bash
./build/stratum-splitter \
  -r tag:solo=tcp://127.0.0.1:3332 \
  -r tag:ocean=tcp://ocean.pool:3332 \
  -l tcp://0.0.0.0:3332
```
