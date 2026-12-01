# Stratum Local Observability & Telemetry Gateway (`sl-observer`)

A lightweight, asynchronous WebSocket and HTTP observability gateway bridging web browsers, monitoring dashboards, and telemetry clients to upstream `sl-server` instances over the **Stratum Local** protocol.

---

## Architecture Overview

```
 ┌──────────────────────┐             ┌────────────────────┐             ┌─────────────────────┐
 │  Web Browsers /      │   HTTP/WS   │  sl-observer       │   Cap'n     │  sl-server /        │
 │  Dashboards /        │ ──────────> │  Gateway           │ ──────────> │  Bitcoin Core Node  │
 │  Prometheus Scrapers │ <────────── │                    │ <────────── │  (stratum-local)    │
 └──────────────────────┘             └────────────────────┘             └─────────────────────┘
```

`sl-observer` decouples browser WebSockets and HTTP polling from the core mining server, ensuring that high-concurrency dashboard traffic or slow web clients cannot block low-latency hardware mining loops.

---

## Exposed Endpoints

| Endpoint | Protocol | Description |
| :--- | :--- | :--- |
| `/` or `/index.html` | HTTP HTML | Embedded real-time candidate block template dashboard (built from `web/index.html`). |
| `/status` | HTTP REST | JSON telemetry status (active clients, tip height, accepted/rejected share counters). |
| `/job.json` | HTTP REST | On-demand HTTP GET returning the active candidate block template in human-readable JSON. |
| `/metrics` | HTTP REST | Prometheus-compatible metrics endpoint for Grafana and cluster scraping. |
| `/ws/capnp` | Binary WebSocket | Full duplex binary Cap'n Proto stream (`Sec-WebSocket-Protocol: stratum-local`). |
| `/ws/json` | Text WebSocket | Real-time JSON text stream broadcasting incoming `MiningJob`, `SetTarget`, and block notifications. |

For WebSocket subprotocol negotiation, downstream `_meta` enrichment fields, and Cross-Site WebSocket Hijacking (CSWSH) `Origin` validation rules, see [Web & Monitoring Bindings](../../docs/web-bindings.md).

---

## Configuration & Command-Line Usage

For all `[observer]` INI keys and CLI flags, see [Comprehensive Configuration Guide — §3.2 Observability Gateway (`sl-observer`)](../../docs/configuration.md#32-observability-gateway-sl-observer).

### Examples:

#### 1. Standard Dashboard Gateway:
Connects to local `sl-server` on port 3332 and serves web frontends on port 8080:
```bash
./build/sl-observer --upstream 127.0.0.1:3332 --listen tcp://0.0.0.0:8080
```

#### 2. Local UNIX Domain Socket Connection:
Connects to local `sl-server` via UNIX domain socket for zero TCP overhead:
```bash
./build/sl-observer --upstream unix:///run/sl/sl.sock --listen tcp://0.0.0.0:8080
```

#### 3. Public Frontend with Origin Restriction:
Serves browser clients on port 80, restricting WebSockets to trusted domains:
```bash
./build/sl-observer --upstream 10.0.0.5:3332 --listen tcp://0.0.0.0:80 --allowed-origins "https://miner.mydomain.com,https://dash.mydomain.com"
```

#### 4. Production Deployment with TLS (HTTPS / WSS):
`sl-observer` serves cleartext HTTP/WebSockets on its configured endpoint (default `tcp://0.0.0.0:8080`), avoiding runtime SSL library dependencies. In production environments exposed across public networks, TLS is terminated by an external reverse proxy (e.g., Caddy, nginx, or Cloudflare):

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
