# `sld`: Unified Topology Daemon

`sld` is an optional single-process daemon that hosts a complete multi-component Stratum Local topology from one INI configuration file. Instead of managing separate systemd units, internal loopback ports, or Unix domain sockets for each hop, `sld` wires collocated components directly over zero-socket KJ in-memory pipes (`inproc://`, backed by `kj::newTwoWayPipe()`).

## When to Use `sld` vs. Standalone `sl-*` Daemons

* **Use `sld`** for home setups, micro-pools, self-hosted appliances, and single-container deployments (Docker, Podman, Umbrel, Start9) where managing one binary and one config file is simpler than supervising 4 to 6 separate processes.
* **Use standalone `sl-*` daemons** when you want OS-level process isolation (so restarting `sl-observer` or `sl-tag` never touches `sl-server`), independent upgrades, or multi-core `SO_REUSEPORT` scaling (`sl-server --workers N`, or multiple stateless `sl-router` / `sl-sv1-listener` processes with `--reuseport`).

## How It Works

1. **Named Component Sections:** Extend the standard INI format with `[<type>]` or `[<type>.<name>]` sections (`server`, `router`, `pool`, `tag`, `sv1-listener`, `sv1-upstream`, `observer`). A `[global]` section provides shared defaults (`magic`, `loglevel`, `timeout`, `allownonstandardpayouts`).
2. **Symbolic `inproc://` Wiring:** When a component sets `upstream = <target>` to another component's full ID (e.g. `server.node1`) or unique short name (e.g. `node1`), `sld` rewrites it to `inproc://<canonical-id>` and automatically binds an `inproc://` listener on the target:
   * If the target has no explicit `listen =`, it listens only on `inproc://<id>` (no external port opened).
   * If the target also has an explicit `listen = tcp://...` (or `unix://...`), it serves both external clients and internal `inproc://` downstreams simultaneously.
3. **Topological Startup & Reverse Shutdown:** `sld` validates the dependency graph (rejecting cycles, ambiguous short names, and non-Stratum-Local upstream targets such as `observer` or `sv1-listener`), starts upstreams before downstreams, and stops components in reverse order on `SIGINT`/`SIGTERM`.
4. **Identical Wire Semantics:** `inproc://` carries the exact same unpacked single-segment Cap'n Proto streams as TCP and Unix sockets, reusing every component class and INI option handler directly.

## Quickstart

```bash
# Validate a topology config and print resolved wiring & startup order without starting
./build/sld --check --config config/sld.conf.example

# Run the topology daemon
./build/sld --config config/sld.conf.example
```

See [config/sld.conf.example](../../config/sld.conf.example) for a complete 7-component example (`server` + `sv1-upstream` -> `router` -> `tag` -> `pool`, plus `sv1-listener` and `observer`).

## CLI Options

| Option | Description |
| :--- | :--- |
| `-c`, `-conf`, `--config <path>` | Path to topology INI file (default search: `./sld.conf`, `~/.sl/sld.conf`, `/etc/sl/sld.conf`, `/etc/sld.conf`) |
| `--check` | Validate topology, print resolved `inproc://` wiring and startup order, and exit |
| `--reset-state` | Forward `reset-state` to all `[pool.*]` instances in the topology |
| `--loglevel <level>` | Override global log level (`trace`, `debug`, `info`, `warn`, `error`) |
| `-v`, `--verbose` / `-q`, `--quiet` | Shorthand for `--loglevel debug` / `--loglevel warn` |
| `-h`, `--help` | Print usage and supported section types |
