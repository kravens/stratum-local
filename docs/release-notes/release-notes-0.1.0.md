# Stratum Local v0.1.0

First public release of **Stratum Local**: a compact, 6-message Cap'n Proto mining protocol and C++20 reference implementation built directly on Bitcoin Core's multiprocess Mining IPC (`bitcoin-node` / `interfaces::Mining`).

> **Status:** Early release / draft BIP. Suitable for home solo mining, regtest/testnet4/signet experiments, and LAN topologies. Feedback and review are very welcome.

## Minimal Quick Start

No configuration file is required for a baseline solo setup:

```bash
bitcoin-node -ipcbind=unix
sl-server --socket ~/.bitcoin/node.sock
```

This listens on `tcp://0.0.0.0:3332` (Bitcoin Mainnet) so miners running Stratum Local firmware (such as Bitaxe with the [`ESP-Miner` `stratum-local` branch](https://github.com/mutatrum/ESP-Miner/tree/stratum-local)) can connect directly and specify their own payout address. Add `--payout bc1q...:100%` to lock 100% of payouts on the server.

> **Network Security:** `sl-server` serves plaintext TCP (`stratum-local://`) intended for trusted local networks (LAN / localhost / Unix sockets). Do not expose port `3332` directly to the public internet; for remote access, put it behind a VPN (e.g. WireGuard/Tailscale) or a TLS-terminating reverse proxy (e.g. Caddy, Nginx stream, HAProxy) and connect clients via `stratum-local+tls://` (port `4332`).

## Included Binaries

| Binary | Role |
| :--- | :--- |
| **`sl-server`** | Core mining daemon connecting to Bitcoin Core Mining IPC (`createNewBlock`, `waitNext`, `getTip`, `checkBlock`, `submitSolution`). |
| **`sl-router`** | Multi-upstream failover, highest-reward, and weighted job-stream router. |
| **`sl-pool`** | Accountless, non-custodial on-chain PPLNS micro-pool coordinator (`ema`, `fifo`, `prop`). |
| **`sl-tag`** | Reference `OP_RETURN` output injector (`V_miner || V_tag || T_up`) with zero Merkle recomputation. |
| **`sl-observer`** | Companion HTTP/REST (`/job.json`, `/status`), WebSocket (`/ws/capnp`, `/ws/json`), embedded web dashboard (`/`), and Prometheus (`/metrics`) gateway. |
| **`sl-sv1-listener`** | Legacy Stratum V1 downstream gateway for stock ASICs and SV1 miners. |
| **`sl-sv1-upstream`** | Legacy Stratum V1 upstream bridge for routing to external SV1 pools. |
| **`sld`** | Unified single-process topology runner wiring multiple components over zero-socket `inproc://` pipes. |
| **`sl-miner-sim`** | Synthetic Stratum Local load/benchmark miner simulator. |

## Highlights

- **6-message binary wire protocol:** Single-segment, unpacked Cap'n Proto over 4-byte length-prefixed TCP (`stratum-local://`, port `3332`), with optional TLS (`stratum-local+tls://`), Unix sockets (`stratum-local+unix://`), and single-datagram UDP multicast (`stratum-local+mcast://`).
- **Open & closed coinbase by budgets:** Advertises `unallocatedSats`, `graffitiBudget`, `versionRollingMask` (BIP 323), `coinbaseWeightBudget`, and `scriptSigLen` per job; pre-validates novel coinbases via `Mining::checkBlock(checkPow=false)` and dynamically sizes `blockReservedWeight` from live `coinbaseWeightNeed` reports.
- **High-availability liveness:** Clears active jobs and drops downstream sessions after a 3s Bitcoin Core IPC outage grace window, enforces a configurable upstream read-silence watchdog (`--upstream-timeout`, default `90s`), and uses lightweight `Mining::getTip()` checks on quiet-mempool watchdog ticks.
- **Zero-allocation embedded client support:** Broadcast-identical ~800-byte jobs designed for constrained hardware (see the companion `ESP-Miner` Bitaxe branch).
- **Hardware-accelerated SHA-256:** Vendored Bitcoin Core SHA-256 with runtime CPU detection (`SSE4.1`, `AVX2`, `x86 SHA-NI`, and `ARMv8 Crypto`).

## Release Assets & Requirements

- **`stratum-local-v0.1.0-x86_64-linux-gnu.tar.gz`** and **`stratum-local-v0.1.0-aarch64-linux-gnu.tar.gz`**
  - Statically linked against Cap'n Proto, KJ, OpenSSL, zlib, `libstdc++`, and `libgcc`.
  - Requires only **`glibc >= 2.38`** (Ubuntu 24.04+, Debian 13 / Raspberry Pi OS Trixie, Fedora 39+, Arch Linux, openSUSE Tumbleweed).
- **OCI Container Image:** `git.mutatrum.com/mutatrum/stratum-local:v0.1.0`
- **Bitcoin Core Requirement:** Bitcoin Core v31.1 / v32.x with multiprocess Mining IPC (`bitcoin-node -ipcbind=unix`).

Verify checksums after downloading:

```bash
sha256sum -c SHA256SUMS --ignore-missing
```

## Links

- **BIP Specification:** `spec/bip-stratum-local.md`
- **Wire Test Vectors:** `spec/bip-stratum-local/test-vectors.md`
- **Deployment Topologies:** `docs/topologies.md`
- **Bitaxe / ESP-Miner Client:** https://github.com/mutatrum/ESP-Miner/tree/stratum-local
- **Canaan Avalon Client (`canaan_sdk_for_linux`, experimental / untested on hardware):** https://github.com/mutatrum/canaan_sdk_for_linux/tree/stratum-local