Protocol and specification refinement release for **Stratum Local**, unifying wire framing across all transports, adding deterministic session-scoped `targetId` accounting, and tightening registration and coinbase-weight validation.

> **Breaking Wire Changes (Pre-1.0):** `v0.2.0` drops the 4-byte TCP/TLS/Unix stream length prefix and adds `targetId` to `SetTarget` and `SubmitShare`. `v0.2.0` servers and `v0.1.0` clients/firmware are **not** wire-compatible; upgrade servers, intermediaries, and miner firmware (such as the `ESP-Miner` `stratum-local` branch) together.

## Breaking Protocol & Wire Changes

- **Unified framing across all transports (no 4-byte stream prefix):** Direct Framed TCP (`stratum-local://`), TLS (`stratum-local+tls://`), and Unix domain sockets (`stratum-local+unix://`) now carry the raw unpacked single-segment Cap'n Proto stream starting directly at Word 0 (`[0x00000000, seg0_words LE]`, total length `L = 8 + 8 * seg0_words`), identical to UDP multicast and binary WebSocket frames. Stream readers validate the 8-byte Cap'n Proto stream header fail-closed before allocating Segment 0, and `sl-server` broadcasts shared `JobBuffer`s zero-copy without per-frame prefix packing.
- **Session-scoped `targetId` on `SetTarget` and `SubmitShare`:** Adds `UInt8 targetId` to `SetTarget` (+8 bytes) and `SubmitShare` (packed into existing Data Word 0 padding, +0 bytes). Replaces wall-clock grace-window target matching with deterministic equality lookup against per-session retained targets, exact share difficulty credit, immediate purging of superseded targets once a newer `targetId` is acknowledged, a 60-second backstop eviction timer, and `ShareStatus.stale` (`reason = "stale-target"`) for unknown or purged IDs.
- **Reject over-length `RegisterRequest.userIdentity`:** `userIdentity` values exceeding 64 bytes are now rejected with `RegisterStatus.rejected` (`rejectReason = "invalid-identity"`) and connection close instead of being silently truncated. `userAgent` (> 128 bytes) continues to be truncated without rejecting the session.

## Validator, Specification & Documentation Improvements

- **`coinbaseWeightNeed` policy & PoW gating:** Clarifies dynamic `blockReservedWeight` sizing as server policy, clamps in-range reports to the configured ceiling, and gates observed coinbase-weight updates on PoW-valid shares.
- **BIP readability & conformance structure:** Restructured `spec/bip-stratum-local.md` so each normative section separates atomic requirement lists (`MUST` / `SHOULD` / `MAY`) from notes, rationale, and examples; aligned `proto/stratum.capnp` section headings with the BIP body; documented additive capability flags on `RegisterRequest` / `RegisterResponse`; and softened the unverifiable client `ntime` wall-clock rule to `SHOULD NOT` while keeping verifiable server bounds as `MUST`.
- **Test vectors & verification:** Updated canonical wire test vectors (`TV1`-`TV7`) in `spec/bip-stratum-local/test-vectors.md` and `test_capnp_wire` for unified framing and `targetId`, and added unit, E2E, and regtest coverage for target retention, wraparound, purging, and backstop eviction.
- **Pre-1.0 status notice:** Added a draft protocol notice to `README.md` clarifying that breaking wire changes may occur prior to `v1.0.0`.

## Release Assets & Requirements

- **`stratum-local-v0.2.0-x86_64-linux-gnu.tar.gz`** and **`stratum-local-v0.2.0-aarch64-linux-gnu.tar.gz`**
  - Statically linked against Cap'n Proto, KJ, OpenSSL, zlib, `libstdc++`, and `libgcc`.
  - Requires only **`glibc >= 2.38`** (Ubuntu 24.04+, Debian 13 / Raspberry Pi OS Trixie, Fedora 39+, Arch Linux, openSUSE Tumbleweed).
- **OCI Container Image:** `git.mutatrum.com/mutatrum/stratum-local:v0.2.0`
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

## Acknowledgments

* [Eric Voskuil](https://github.com/evoskuil) ([Libbitcoin](https://github.com/libbitcoin)) for the feedback that directly shaped this release.
