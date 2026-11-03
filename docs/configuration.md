# Stratum Local: Comprehensive Configuration Guide

This document provides a complete reference for configuring **Stratum Local** (`sl-server`) and all companion daemons (`sl-observer`, `sl-sv1-listener`, `sl-sv1-upstream`, `sl-router`, and `sl-pool`).

---

## Table of Contents
1. [Configuration Architecture](#1-configuration-architecture)
   - [File Format & Syntax](#file-format--syntax)
   - [Search Hierarchy](#search-hierarchy)
   - [Unified vs. Dedicated Configuration Files](#unified-vs-dedicated-configuration-files)
2. [Shared Companion Settings (`[common]`)](#2-shared-companion-settings-common)
3. [Component Configuration Reference](#3-component-configuration-reference)
   - [Core Server (`sl-server`)](#31-core-server-sl-server)
   - [Observability Gateway (`sl-observer`)](#32-observability-gateway-sl-observer)
   - [SV1 Listener (`sl-sv1-listener`)](#33-sv1-listener-sl-sv1-listener)
   - [SV1 Upstream (`sl-sv1-upstream`)](#34-sv1-upstream-sl-sv1-upstream)
   - [Multi-Upstream Router (`sl-router`)](#35-multi-upstream-router-sl-router)
   - [PPLNS Micro-Pool (`sl-pool`)](#36-pplns-micro-pool-sl-pool)
4. [Master Configuration Matrix](#4-master-configuration-matrix)
5. [Quickstart Configuration Snippets](#5-quickstart-configuration-snippets)
   - [5.1 Solo Sovereign Mining (`sl-server` + `sl-observer`)](#51-solo-sovereign-mining-sl-server--sl-observer)
   - [5.2 SV1 Listener (`sl-sv1-listener`)](#52-sv1-listener-sl-sv1-listener)
   - [5.3 Multi-Upstream Routing (`sl-router`)](#53-multi-upstream-routing-sl-router)
   - [5.4 Accountless PPLNS Micro-Pool (`sl-pool`)](#54-accountless-pplns-micro-pool-sl-pool)
6. [Deployment Topologies & Architectures Guide](topologies.md)

---

## 1. Configuration Architecture

### File Format & Syntax
Configuration files use **Bitcoin Core INI-style syntax**:
* Lines starting with `#` or `;` are comments.
* Directives are expressed as `key=value` (whitespace surrounding `=` is ignored).
* Directives placed before any section header belong to the default `[server]` section.
* **Boolean values** accept: `1` / `0`, `true` / `false`, `yes` / `no`, `y` / `n`, `on` / `off`, or bare key (`allowunallocated`) vs. negation (`noallowunallocated`).
* **Section headers** demarcate component configurations: `[server]`, `[common]`, `[observer]`, `[sv1-listener]`, `[sv1-upstream]`, `[router]`, and `[pool]`.

### Search Hierarchy
When launched without an explicit path, each daemon searches for its configuration in the following order (first match wins):
1. **Command-Line Arguments**: Command-line flags always take the highest precedence.
2. **Explicit Flag**: `-c, --config <path>`.
3. **Current Directory**: `./sl-<component>.conf` or `./sl.conf`.
4. **User Home Directory**: `~/.sl/sl-<component>.conf` or `~/.sl/sl.conf`.
5. **System Directory**: `/etc/sl/sl-<component>.conf` or `/etc/sl/sl.conf`.
6. **System Root**: `/etc/sl.conf`.

### Unified vs. Dedicated Configuration Files
* **Unified Mode**: You can manage all daemons inside a single master configuration file (see [config/sl.conf.example](file:///home/mutatrum/workspace-mut/stratum-local/config/sl.conf.example)). Each daemon parses options under its matching section header and inherits options defined in `[common]`.
* **Dedicated Mode**: Alternatively, each service can use its own isolated configuration file (e.g. `sl-observer.conf`). In dedicated files, options can be placed at the top level without a section header.

---

## 2. Shared Companion Settings (`[common]`)

Options specified under `[common]` apply as defaults across all companion services (`sl-sv1-listener`, `sl-sv1-upstream`, `sl-router`, and `sl-pool`) unless explicitly overridden in that service's specific section:

| INI Key | CLI Flag | Type | Default | Description |
| :--- | :--- | :--- | :--- | :--- |
| `magic` | `--magic <hex\|dec>` | Uint32 | `0xD9B4BEF9` | 4-byte Bitcoin P2P network magic (mainnet: `0xD9B4BEF9`, testnet4: `0x283F161C`, signet: `0x40CF030A`, regtest: `0xDAB5BFFA`). |
| `target_interval` | `--target-interval <sec>` | Float | `10.0` | Target share submission cadence in seconds for dynamic vardiff adjustment. |
| `retarget_interval` | `--retarget-interval <sec>` | Float | `30.0` | Minimum interval between difficulty retargets and grace window for previous targets. |
| `vardiff_trigger` | `--vardiff-trigger <sec>` | Float | `60.0` | Silence window before triggering a vardiff step-down. |
| `min_diff` | `--min-diff <diff>` | Float | `1.0` | Minimum allowed share difficulty floor and valid PoW cutoff. |
| `max_diff` | `--max-diff <diff>` | Float | `1e12` (or `1e15`) | Maximum allowed share difficulty ceiling. |
| `initial_diff` | `--initial-diff <diff>` | Float | `1.0` | Initial difficulty assigned to new workers without declared nominal hashrate. |
| `dampening` | *(INI only)* | Float | `0.15` | Vardiff adjustment dampening factor (limits sharp difficulty oscillations). |
| `timeout` | `--timeout <sec>` | Uint32 | `180` | Downstream client/miner inactivity timeout in seconds. |
| `hashrate` | `--hashrate <rate>` | String/Uint64 | `0` (auto) | Nominal hashrate in H/s (e.g. `5TH`, `500GH`, `1000000000000`). |
| `identity` | `--identity <str>` | String | *(service default)* | Logical node, pool, or proxy name (populates downstream `serverIdentity` and upstream `userIdentity`; e.g. `sl-server`, `farm-node-01`). Aliases: `server_identity`, `--server-identity`. |
| `server_agent` | `--server-agent <str>` | String | *(service banner)* | Custom server software banner string (e.g. `sl-server/0.1.0`). |
| `user_agent` | `--user-agent <str>` | String | *(service banner)* | Custom upstream client User-Agent string. |
| `loglevel` | `--loglevel <level>` | String | `info` | Logging verbosity (`trace`, `debug`, `info`, `warn`, `error`, `off`). |
| `verbose` | `-v, --verbose` | Boolean | `false` | Verbose logging (alias for `--loglevel debug`). |
| `quiet` | `-q, --quiet` | Boolean | `false` | Quiet logging (alias for `--loglevel warn`). |

### Logging Format

Every component writes one timestamped line with a bracketed event tag:

```text
2026-10-29T10:14:48Z [TAG] message
```

Structured events use space-separated `key=value` fields, for example
`[CLIENT REGISTER] conn=4 slot=2 en=02 user=farm-node ...`. Prose messages such as
`[SHUTDOWN] Stopping sl-server...` remain plain text, and a few human-readable
values (hashrate, difficulty, reject reasons) contain spaces. Peer-supplied fields
(`user`, `agent`, `worker`) are escaped (`\n`, `\r`, `\xNN`) and truncated before logging.

`INFO` and `DEBUG` lines go to stdout; `WARN` and `ERROR` lines go to stderr. The bracketed tag names the event rather than the binary, so the same tag means the same thing across components:

| Tag | Meaning |
| :--- | :--- |
| `[STARTUP]` | Startup banner and resolved configuration. |
| `[CONFIG]` | Configuration parsing or validation failure. |
| `[PAYOUT]` | Server payout plan could not be applied to a job. |
| `[NET]` | Listeners, accepts, and transport errors. |
| `[UPSTREAM]` | Upstream connection, registration, target, and disconnect lifecycle. |
| `[CLIENT CONNECT]` / `[CLIENT DISCONNECT]` | Downstream session started or ended. |
| `[CLIENT REGISTER]` / `[CLIENT REGISTER REJECT]` | Downstream registration accepted or rejected. |
| `[CLIENT DISPATCH]` | Message dispatched within a downstream session. |
| `[ROUTE]` | Router upstream selection, session routing, and rebalancing. |
| `[JOB]` | Mining job received, synthesized, or broadcast. |
| `[MINING]` | Periodic miner count, hashrate, and share telemetry. |
| `[VARDIFF]`, `[SHARE ACCEPTED]`, `[SHARE REJECT]` | Difficulty and share events. |
| `[PRE-VALIDATION REJECT]` | Share rejected by consensus pre-validation. |
| `[IPC]`, `[CONSENSUS]`, `[MCAST]` | Bitcoin Core IPC, consensus validation, and multicast. |
| `[WINNING BLOCK]`, `[SOLUTION QUEUE]` | Block found and solution relay. |
| `[FATAL]`, `[SHUTDOWN]` | Unrecoverable failure and clean shutdown. |

Downstream registration shares one core field vocabulary across daemons:

```text
[CLIENT REGISTER] conn=4 slot=2 en=02 user=farm-node agent=ESP-Miner/2.15.0 initial_diff=1.00
```

`sl-server`, `sl-router`, and `sl-pool` also report `nominal=<hashrate>`
or `nominal=dynamic`. The SV1 listener reports the same core fields from
`mining.subscribe`/`mining.authorize`.

Upstream registration reports both the configured peer and the identity returned by it:

```text
[UPSTREAM] Registered: peer=tcp://127.0.0.1:3332 identity=sl-server agent=sl-server/0.1.0 magic=0xd9b4bef9 extranonce=01
```

---

## 3. Component Configuration Reference

### 3.1 Core Server (`sl-server`)
Section header: `[server]` (or top-level directives).

`sl-server` is the primary companion daemon interfacing directly with Bitcoin Core's `interfaces::Mining` multiprocess IPC socket.

#### Network & Listeners
* `magic=<hex|dec>` (CLI: `--magic`): Bitcoin network magic. Downstream miners dynamically inherit this value at registration.
* `listen=<endpoint>` (CLI: `-l, --listen <endpoint>`): Listener endpoint, repeatable. Use `tcp://<ip>:<port>` or `unix://<path>`. Default: `tcp://0.0.0.0:3332`. A `tcp://` endpoint without a port uses `3332`; a bare `<ip>:<port>` is accepted as TCP. The first `listen` entry replaces the default.
* `ipcsocket=<path>` (CLI: `--ipcsocket`): Path to Bitcoin Core multiprocess IPC UNIX socket (default: `/run/bitcoind/mining.sock`).

#### Payout Destination Rules & Autonomy
* `payout=<address[:spec]>` (CLI: `--payout`): Payout destination rule. Can be specified multiple times for multi-party splits.
  - Omitted or `10000bps` / `100%`: 100% of the block reward to cold storage.
  - `<N>bps`: Basis points (`100bps` = 1.00%).
  - `<N>ppm`: Parts per million (`10000ppm` = 1.00%).
  - `<N>%`: Floating percentage (e.g. `1.5%` = 15000 ppm).
  - `<N>sat`: Fixed satoshi amount (e.g. `50000sat`).
  - *Supported formats*: SegWit v0 (`bc1q...`), Taproot v1 (`bc1p...`), Legacy P2PKH (`1...`), P2SH (`3...`), and Testnet/Regtest prefixes.
* `allowunallocated=<0|1>` (CLI: `--allow-unallocated`): Policy guard. When `0` (default), miners cannot submit templates leaving unallocated block reward satoshis. When `1`, autonomous/solo miners can allocate remaining rewards via `SubmitShare.minerVouts`.
* `valcachesize=<count>` (CLI: `--val-cache-size`): Maximum number of consensus pre-validated `scriptPubKey`s to retain in the LRU cache (default: `1000`).
* `graffiti=<text>` (CLI: `--graffiti`): Farm/operator graffiti appended to the candidate coinbase template graffiti, after the extranonce space. Applies on open templates (`scriptSigLen == 0`). The full tag is kept even if it overflows the 100-byte scriptSig limit; the miner graffiti budget then clamps to zero and a warning is logged.

#### Mining Performance & Concurrency
* `workers=<count>` (CLI: `--workers`): Number of worker reactor threads (default: `1`, `0` or `auto` auto-detects hardware concurrency).
* `blockreservedweight=<wu>` (CLI: `--block-reserved-weight`): Coinbase transaction weight reservation in Weight Units (default: `8000`, min: `2000`, max: `4000000`). Bitcoin Core 32+ validates Mining IPC template options and no longer clamps them, so the node rejects requests whose reserved weight exceeds its `-blockmaxweight`. The node also refuses to start when its own `-blockmaxweight` is smaller than `-blockreservedweight`. Run the node with `-debug=mining` to log template-construction details.
* `versionmask=<hex|dec>` (CLI: `--version-mask`): Allowed block header `nVersion` rolling bits (default: `0x1fffffe0`, BIP 323 bits 5..28). `0x1fffe000` selects the narrower BIP 320 range (bits 13..28). Bits 29..31 (BIP 9 top tag) are rejected. Setting bits 0..4 delegates soft-fork signalling to miners and is intended for solo/private deployments. The value is carried to native downstream components in `MiningJob.versionRollingMask`.
* `templateinterval=<sec>` (CLI: `--template-interval`): Template refresh cadence in seconds (default: `25.0s`, same-tip expiry retention window is 3x).
* `feethreshold=<sats>` (CLI: `--fee-threshold`): Mempool fee increase in satoshis to trigger an immediate template refresh (default: `50000`, `0` to disable).

#### UDP Multicast Job Distribution (BIP Appendix A.2)
* `mcast=<0|1>` (CLI: `--mcast`, `--no-mcast`): Enable UDP multicast job broadcasts (default: `0`).
* `mcastgroup=<ip[:port]>` (CLI: `--mcast-group`): Multicast group IP and port (default: `239.255.33.32:3332`).
* `mcastttl=<ttl>` (CLI: `--mcast-ttl`): Multicast time-to-live datagram hop count (default: `1`).

> [!NOTE]
> HTTP, REST polling (`/job.json`, `/status`), Prometheus metrics (`/metrics`), and WebSocket streaming (`/ws/capnp`, `/ws/json`) are handled exclusively by the companion gateway daemon [sl-observer](#32-observability-gateway-sl-observer), keeping `sl-server` free of web server dependencies.

---

### 3.2 Observability Gateway (`sl-observer`)
Section header: `[observer]`.

`sl-observer` exposes JSON, binary WebSocket (`/ws/capnp`), REST (`/job.json`), status (`/status`), and Prometheus metrics (`/metrics`).

| INI Key | CLI Flag | Default | Description |
| :--- | :--- | :--- | :--- |
| `upstream` | `-u, --upstream <endpoint>` | *(required)* | Upstream `sl-server` endpoint (TCP host:port or `unix:///...`). |
| `listen` | `--listen <endpoint>` | `tcp://0.0.0.0:8080` | HTTP / WebSocket listener endpoint (`tcp://` or `unix://`). |
| `acceptshares` | `--accept-shares` | `false` | Accept shares over WebSocket (default: broadcast-only). |
| `allowedorigins` | `--allowed-origins <list>` | *(empty)* | Comma-separated allowed HTTP origins for CSWSH protection. |
| `loglevel` | `--loglevel <level>` | `info` | Log verbosity (`debug`, `info`, `warn`, `error`). |

---

### 3.3 SV1 Listener (`sl-sv1-listener`)
Section header: `[sv1-listener]`.

`sl-sv1-listener` connects legacy Stratum V1 miners (ASICs, Bitaxe, ESP32) to an upstream `sl-server`.

| INI Key | CLI Flag | Default | Description |
| :--- | :--- | :--- | :--- |
| `upstream` | `--upstream <endpoint>` | *(required)* | Upstream `sl-server` endpoint (TCP or `unix:///...`). |
| `listen` | `--listen <endpoint>` | `tcp://0.0.0.0:3333` | Downstream listener for legacy SV1 ASIC hardware. |
| `extranonce2size` | `--extranonce2-size <bytes>` | `2` | Extranonce2 length in bytes allocated to SV1 miners (`2` or `4`). |
| `versionmask` | `--version-mask <mask>` | `0x1fffffe0` | Fallback rolling mask advertised in `mining.configure` before the first upstream job arrives. Once a job is known, its `versionRollingMask` takes precedence. If a later job changes the mask, the listener pushes `mining.set_version_mask`, intersected with the client's requested mask. |
| `initial_diff` | `--initial-diff <diff>` | `1.0` | Initial share difficulty assigned to SV1 workers. |
| `graffiti` | `--graffiti <text>` | *(none)* | Custom farm/miner tag injected into candidate coinbase scriptSig on open templates (`scriptSigLen == 0`). It occupies the miner graffiti slot, after any template graffiti. |
| `loglevel` | `--loglevel <level>` | `info` | Log verbosity. |

---

### 3.4 SV1 Upstream (`sl-sv1-upstream`)
Section header: `[sv1-upstream]`.

`sl-sv1-upstream` connects native Stratum Local miners to legacy external Stratum V1 mining pools.

| INI Key | CLI Flag | Default | Description |
| :--- | :--- | :--- | :--- |
| `upstream` | `--upstream <uri>` | `127.0.0.1:3333` | Upstream legacy SV1 pool endpoint (e.g. `stratum+tcp://pool:3333`). |
| `listen` | `--listen <endpoint>` | *(required)* | Downstream listener for Stratum Local miners. |
| `user` | `--user <username>` | `proxy_worker` | Upstream pool username / worker identifier. |
| `pass` | `--pass <password>` | `x` | Upstream pool worker password. |
| `versionmask` | `--version-mask <mask>` | `0x1fffffe0` | Rolling mask requested during the upstream's `mining.configure` handshake. The pool's response is intersected with this value; if the pool does not negotiate, this value is used as-is. The result is set on downstream `MiningJob.versionRollingMask`. |
| `loglevel` | `--loglevel <level>` | `info` | Log verbosity. |

> [!NOTE]
> `sl-sv1-upstream` connects upstream to legacy SV1 mining pools that dictate rigid Closed Mode (`scriptSigLen > 0`) coinbase chunks (`coinb1`/`coinb2`). The legacy Stratum V1 protocol provides no mechanism for miner-supplied graffiti, and altering coinbase bytes would invalidate the upstream pool's Merkle root. Therefore, `sl-sv1-upstream` does not support custom `graffiti`.

---

### 3.5 Multi-Upstream Router (`sl-router`)
Section header: `[router]`.

`sl-router` maintains connections to multiple upstream nodes and picks one active upstream for the whole fleet according to a selectable mode.

| INI Key | CLI Flag | Default | Description |
| :--- | :--- | :--- | :--- |
| `listen` | `-l, --listen <uri>` | *(required)* | Downstream listener endpoint (`tcp://` or `unix://`), repeatable. Give a `tcp://` endpoint for miners and a `unix://` endpoint for local companions such as `sl-observer`. |
| `upstream` | `-u, --upstream <spec>` | *(required, repeatable)* | Upstream endpoint in priority order, optionally followed by `weight=<n>` (`tcp://` or `unix://`). |
| `weight` | `--weight <n>` | `1.0` | Weight for the preceding upstream (must be `> 0`). |
| `select` | `-s, --select <mode>` | `priority` | Selection mode: `priority` or `reward`. |
| `graffiti` | `--graffiti <text>` | *(none)* | Router-level tag appended to template graffiti on open templates (`scriptSigLen == 0`). |
| `hashrate` | `--hashrate <rate>` | `0` | Optional fleet hashrate declared to upstreams at registration (e.g. `5TH`, `500GH`). Only an `sl-sv1-upstream` uses it, to suggest an initial pool difficulty. Vardiff holds each leaf miner at one share per target interval, so an unset value changes the pool's starting filter, not the forwarded share volume. |
| `loglevel` | `--loglevel <level>` | `info` | Log verbosity. |

**Modes:**
* `priority`: Maintains active connections with all upstreams. Routes to the highest-priority connected upstream and switches instantly on disconnect or higher-priority reconnect.
* `reward`: Concurrently watches all upstreams, follows whichever node announces a new block height first, and selects the highest fee reward (`totalSats`) among templates matching the active tip (`prevHash`).
* `weighted`: Selected automatically when any upstream carries a weight. Keeps all sessions on one active upstream and rotates the active job stream between connected upstreams as share work is delivered. A deficit ledger tracks how far each upstream is behind its weighted share of delivered work. The router switches right after an owed upstream delivers a new job, or when a share lands while an owed upstream holds a fresh job; there is no rotation timer. The long-run work ratio matches the weights, and every client always receives the same job, so job delivery stays multicast-identical. Deficits are capped at ten minutes of current fleet mean work, so an upstream returning from a long outage catches up in bounded time instead of claiming hours of backlog.

`select=reward` cannot be combined with weights.

**Upstream Syntax:**
* `upstream=tcp://node-a.local:3332 weight=70`: Relative weight for weighted rotation.
* `upstream=unix:///run/sl/sl.sock`: Plain upstream with weight 1.0.

When the active upstream disconnects, the whole fleet moves to a healthy upstream and receives its current job without reconnecting. The router's downstream vardiff owns each miner's target; targets are not forwarded when the fleet moves.

---

### 3.6 PPLNS Micro-Pool (`sl-pool`)
Section header: `[pool]`.

`sl-pool` is an accountless, non-custodial PPLNS micro-pool coordinator settling payouts directly on-chain within candidate block coinbase outputs.

| INI Key | CLI Flag | Default | Description |
| :--- | :--- | :--- | :--- |
| `upstream` | `-u, --upstream <uri>` | *(required)* | Upstream template provider endpoint (`tcp://` or `unix://`). |
| `listen` | `-l, --listen <uri>` | *(required)* | Downstream listener endpoint for miners and proxies. |
| `fee` | `--fee <percent>` | `0.0` | Pool fee percentage deducted from available unallocated satoshis. |
| `fee_address` | `--fee-address <addr>` | *(none)* | Bitcoin address for pool fee output (Bech32/Bech32m/Base58). |
| `fallback_address` | `--fallback-address <addr>`| *(none)* | Optional payout address for 100% coinbase reward on cold start. |
| `window_diff` | `--window-diff <diff>` | `10000.0` | Sliding window cumulative difficulty capacity $N$. |
| `graffiti` | `--graffiti <text>` | *(none)* | Pool-level tag appended to template graffiti on open templates (`scriptSigLen == 0`). |
| `loglevel` | `--loglevel <level>` | `info` | Log verbosity. |

---

## 4. Master Configuration Matrix

| Component | Section | Key | CLI Flag | Default | Role |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **All Services** | `[common]` | `magic` | `--magic` | `0xD9B4BEF9` | Bitcoin network magic |
| **All Services** | `[common]` | `target_interval` | `--target-interval` | `10.0` | Vardiff cadence (sec) |
| **All Services** | `[common]` | `retarget_interval`| `--retarget-interval`| `30.0` | Retarget interval (sec) |
| **All Services** | `[common]` | `vardiff_trigger` | `--vardiff-trigger` | `60.0` | Step-down silence (sec) |
| **All Services** | `[common]` | `min_diff` | `--min-diff` | `1.0` | Minimum difficulty floor |
| **All Services** | `[common]` | `max_diff` | `--max-diff` | `1e12` / `1e15` | Maximum difficulty ceiling |
| **All Services** | `[common]` | `initial_diff` | `--initial-diff` | `1.0` | Initial difficulty |
| **All Services** | `[common]` | `timeout` | `--timeout` | `180` | Client timeout (sec) |
| **All Services** | `[common]` | `hashrate` | `--hashrate` | `0` | Nominal hashrate (H/s) |
| **All Services** | `[common]` | `identity` | `--identity` | *(service default)* | Logical node/service identity (alias: `server_identity`) |
| **All Services** | `[common]` | `server_agent` | `--server-agent` | *(banner)* | Server software banner |
| **All Services** | `[common]` | `user_agent` | `--user-agent` | *(banner)* | Client User-Agent |
| **All Services** | `[common]` | `graffiti` | `--graffiti` | *(none)* | Coinbase template/miner graffiti tag |
| **All Services** | `[common]` | `loglevel` | `--loglevel` | `info` | Log verbosity |
| **`sl-server`** | `[server]` | `listen` | `-l, --listen <endpoint>` | `tcp://0.0.0.0:3332` | Listener endpoints (repeatable; an empty value yields none) |
| **`sl-server`** | `[server]` | `ipcsocket` | `--ipcsocket` | `/run/.../mining.sock` | Bitcoin Core IPC socket |
| **`sl-server`** | `[server]` | `payout` | `--payout` | *(none)* | Payout rules (repeatable) |
| **`sl-server`** | `[server]` | `allowunallocated`| `--allow-unallocated`| `0` (false) | Unallocated sats policy |
| **`sl-server`** | `[server]` | `valcachesize` | `--val-cache-size` | `1000` | Pre-validation cache size |
| **`sl-server`** | `[server]` | `graffiti` | `--graffiti` | *(none)* | Coinbase template graffiti tag |
| **`sl-server`** | `[server]` | `workers` | `--workers` | `1` | Concurrency worker threads |
| **`sl-server`** | `[server]` | `blockreservedweight`| `--block-reserved-weight`| `8000` | Coinbase WU reservation |
| **`sl-server`** | `[server]` | `templateinterval`| `--template-interval` | `25.0` | Template refresh (sec) |
| **`sl-server`** | `[server]` | `feethreshold` | `--fee-threshold` | `50000` | Mempool trigger (sats) |
| **`sl-server`** | `[server]` | `mcast` | `--mcast` | `0` (false) | Multicast broadcast toggle |
| **`sl-server`** | `[server]` | `mcastgroup` | `--mcast-group` | `239.255.33.32:3332` | Multicast group & port |
| **`sl-server`** | `[server]` | `mcastttl` | `--mcast-ttl` | `1` | Multicast TTL |
| **`sl-observer`**| `[observer]` | `upstream` | `-u, --upstream` | *(required)* | Upstream target |
| **`sl-observer`**| `[observer]` | `listen` | `--listen <endpoint>` | `tcp://0.0.0.0:8080` | Web & telemetry listener |
| **`sl-observer`**| `[observer]` | `acceptshares` | `--accept-shares` | `false` | Accept WS share submissions |
| **`sl-observer`**| `[observer]` | `allowedorigins`| `--allowed-origins` | *(empty)* | CSWSH allowed origins |
| **`sl-sv1-listener`**| `[sv1-listener]` | `upstream` | `--upstream` | *(required)* | Upstream target |
| **`sl-sv1-listener`**| `[sv1-listener]` | `listen` | `--listen` | `tcp://0.0.0.0:3333` | Downstream SV1 listener |
| **`sl-sv1-listener`**| `[sv1-listener]` | `extranonce2size`| `--extranonce2-size` | `2` | Extranonce2 byte size |
| **`sl-sv1-listener`**| `[sv1-listener]` | `graffiti` | `--graffiti` | *(none)* | Coinbase miner graffiti tag (open templates) |
| **`sl-sv1-upstream`** | `[sv1-upstream]` | `upstream` | `--upstream` | `127.0.0.1:3333` | Upstream SV1 pool URI |
| **`sl-sv1-upstream`** | `[sv1-upstream]` | `listen` | `--listen` | *(required)* | Downstream listener |
| **`sl-sv1-upstream`** | `[sv1-upstream]` | `user` / `pass` | `--user` / `--pass` | `proxy_worker` / `x` | SV1 pool credentials |
| **`sl-router`** | `[router]` | `listen` | `-l, --listen` | *(required)* | Downstream listener endpoints (repeatable) |
| **`sl-router`** | `[router]` | `upstream` | `-u, --upstream` | *(required, repeatable)* | Priority upstreams with optional weights |
| **`sl-router`** | `[router]` | `weight` | `--weight` | `1.0` | Weight for the preceding upstream |
| **`sl-router`** | `[router]` | `select` | `-s, --select` | `priority` | `priority` or `reward` |
| **`sl-router`** | `[router]` | `graffiti` | `--graffiti` | *(none)* | Coinbase template graffiti tag (open templates) |
| **`sl-pool`** | `[pool]` | `upstream` | `-u, --upstream` | *(required)* | Upstream target |
| **`sl-pool`** | `[pool]` | `listen` | `-l, --listen` | *(required)* | Downstream listener |
| **`sl-pool`** | `[pool]` | `fee` | `--fee` | `0.0` | PPLNS pool fee percent |
| **`sl-pool`** | `[pool]` | `fee_address` | `--fee-address` | *(none)* | Bitcoin address for fee |
| **`sl-pool`** | `[pool]` | `fallback_address`| `--fallback-address`| *(none)* | Cold-start 100% address |
| **`sl-pool`** | `[pool]` | `window_diff` | `--window-diff` | `10000.0` | PPLNS window difficulty |
| **`sl-pool`** | `[pool]` | `graffiti` | `--graffiti` | *(none)* | Coinbase template graffiti tag (open templates) |

---

## 5. Quickstart Configuration Snippets

> [!TIP]
> For comprehensive network diagrams, routing patterns, and multi-daemon farm architectures (including multi-node failover, hybrid SV1 pool bridges, and proportional job-stream rotation), consult the dedicated guide: **[Deployment Topologies & Network Architectures](topologies.md)**.

### 5.1 Solo Sovereign Mining (`sl-server` + `sl-observer`)
Direct solo mining from a local Bitcoin Core multiprocess node with browser telemetry:

```ini
# /etc/sl/sl.conf
[server]
listen=tcp://0.0.0.0:3332
listen=unix:///run/sl/sl.sock
ipcsocket=/run/bitcoind/mining.sock
payout=bc1qxxxxxxmycoldstorageaddress...:100%
allowunallocated=0
graffiti=/SovereignFarm/
templateinterval=25.0
feethreshold=50000

[observer]
upstream=unix:///run/sl/sl.sock
listen=tcp://0.0.0.0:8080
```

### 5.2 SV1 Listener (`sl-sv1-listener`)
Bridge stock SV1 miners (ASICs, Bitaxe, ESP32) into a local `sl-server` over a UNIX socket:

```ini
[sv1-listener]
upstream=unix:///run/sl/sl.sock
listen=tcp://0.0.0.0:3333
extranonce2size=4
initial_diff=2048.0
```

### 5.3 Multi-Upstream Routing (`sl-router`)
Zero-downtime failover between a local node, a secondary LAN node, and an off-site TLS backup:

```ini
[router]
listen=tcp://0.0.0.0:3332
listen=unix:///run/sl/router.sock
upstream=unix:///run/sl/sl.sock
upstream=tcp://backup-node.lan:3332
upstream=stratum-local+tls://remote.mining.example.com:4332
```

> [!NOTE]
> Native outbound TLS requires a build with `-DENABLE_TLS=ON` and the `kj-tls` package. Builds without it accept `tls://` endpoints but fail the connection with an explicit "TLS disabled in this build" error.

Divide a fleet's hashrate 70% to solo mining and 30% to a pool by rotating the active multicast job stream as share work is delivered:

```ini
[router]
listen=tcp://0.0.0.0:3332
listen=unix:///run/sl/router.sock
upstream=unix:///run/sl/sl.sock weight=70
upstream=tcp://pool.example.com:3332 weight=30
```

### 5.4 Accountless PPLNS Micro-Pool (`sl-pool`)
Non-custodial micro-pool with automatic on-chain coinbase settlement:

```ini
[pool]
upstream=unix:///run/sl/sl.sock
listen=tcp://0.0.0.0:3333
fee=1.0
fee_address=bc1qfeerewardaddressxxxx...
fallback_address=bc1qoperatorcoldstoragexxxx...
window_diff=50000.0

[common]
min_diff=16.0
target_interval=10.0
```


