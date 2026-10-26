# Stratum Local Observability & Telemetry Gateway (`stratum-observer`)

A lightweight, asynchronous WebSocket and HTTP observability gateway bridging web browsers, monitoring dashboards, and telemetry clients to upstream `stratum-locald` instances over the **BIP Stratum Local** protocol.

---

## Architecture Overview

```
 ┌──────────────────────┐             ┌────────────────────┐             ┌─────────────────────┐
 │  Web Browsers /      │   HTTP/WS   │  stratum-observer  │   Cap'n     │  stratum-locald /   │
 │  Dashboards /        │ ──────────> │  Gateway           │ ──────────> │  Bitcoin Core Node  │
 │  Prometheus Scrapers │ <────────── │                    │ <────────── │  (stratum-local)    │
 └──────────────────────┘             └────────────────────┘             └─────────────────────┘
```

`stratum-observer` decouples browser WebSockets and HTTP polling from the core mining server, ensuring that high-concurrency dashboard traffic or slow web clients cannot block low-latency hardware mining loops.

---

## Exposed Endpoints

| Endpoint | Protocol | Description |
| :--- | :--- | :--- |
| `/ws/capnp` | Binary WebSocket | Full duplex binary Cap'n Proto stream (`Sec-WebSocket-Protocol: stratum-local`). |
| `/ws/json` | Text WebSocket | Real-time JSON text stream broadcasting incoming `MiningJob`, `SetTarget`, and block notifications. |
| `/job.json` | HTTP REST | On-demand HTTP GET returning the active candidate block template in human-readable JSON. |
| `/` or `/status` | HTTP REST | JSON telemetry status (active clients, tip height, accepted/rejected share counters). |
| `/metrics` | HTTP REST | Prometheus-compatible metrics endpoint for Grafana and cluster scraping. |

---

## Security & Origin Validation (CSWSH)

To mitigate Cross-Site WebSocket Hijacking (CSWSH) in browser environments:
- By default, requests with standard browser `Origin` headers are checked against configured allowed origins.
- Custom origins can be provided via `--allowed-origins <origin1,origin2,...>` (e.g. `https://pool.example.com,http://localhost:3000`).

---

## Command-Line Usage

```bash
stratum-observer [options]
```

### Options:
- `-c, -conf, --conf, --config <path>`: Path to configuration file (default search: `./stratum-observer.conf`, `~/.stratum-local/stratum-observer.conf`, `/etc/stratum-local/stratum-observer.conf`, or `[observer]` in `stratum-local.conf`).
- `-u, --upstream <endpoint>`: Upstream `stratum-locald` endpoint as `host[:port]` or `unix:///path` (default: `127.0.0.1:3332`).
- `-port, --port <port>`: HTTP / WebSocket listening port (default: `8080`).
- `-bind, --bind <ip>`: Bind address for HTTP / WebSocket server (default: `0.0.0.0`).
- `-accept-shares, --accept-shares`: Accept mining share submissions over WebSocket (default: false, broadcast-only).
- `-allowed-origins, --allowed-origins <origins>`: Comma-separated list of allowed HTTP origins for WebSocket connections.
- `--loglevel, --log-level <level>`: Logging verbosity (`trace`, `debug`, `info`, `warn`, `error`, default: `info`).
- `-v, --verbose`: Verbose logging (alias for `--loglevel debug`).
- `-q, --quiet`: Quiet logging (alias for `--loglevel warn`).
- `-h, --help`: Display help and options.

### Examples:

#### 1. Standard Dashboard Gateway:
Connects to local `stratum-locald` on port 3332 and serves web frontends on port 8080:
```bash
./build/stratum-observer --upstream 127.0.0.1:3332 --port 8080
```

#### 2. Local UNIX Domain Socket Connection:
Connects to local `stratum-locald` via UNIX domain socket for zero TCP overhead:
```bash
./build/stratum-observer --upstream unix:///run/stratum-local/stratum.sock --port 8080
```

#### 3. Public Frontend with Origin Restriction:
Serves browser clients on port 80, restricting WebSockets to trusted domains:
```bash
./build/stratum-observer --upstream 10.0.0.5:3332 --port 80 --allowed-origins "https://miner.mydomain.com,https://dash.mydomain.com"
```

#### 4. Production Deployment with TLS (HTTPS / WSS):
`stratum-observer` serves cleartext HTTP/WebSockets on its configured port (default `8080`), avoiding runtime SSL library dependencies. In production environments exposed across public networks, TLS is terminated by an external reverse proxy (e.g., Caddy, nginx, or Cloudflare):

```nginx
# Example nginx configuration terminating HTTPS / WSS on port 443
server {
    listen 443 ssl http2;
    server_name observer.example.com;

    ssl_certificate     /etc/ssl/certs/observer.crt;
    ssl_certificate_key /etc/ssl/private/observer.key;

    location / {
        proxy_pass http://127.0.0.1:8080;
        proxy_http_version 1.1;
        proxy_set_header Upgrade $http_upgrade;
        proxy_set_header Connection "Upgrade";
        proxy_set_header Host $host;
        proxy_set_header X-Real-IP $remote_addr;
    }
}
```
