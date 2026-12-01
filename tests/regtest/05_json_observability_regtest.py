#!/usr/bin/env python3
"""
Test 05: Companion HTTP REST & JSON Observability Stream Regtest
================================================================
1. Starts Bitcoin Core in regtest mode with native IPC socket bound.
2. Initializes chain with 101 mature blocks.
3. Starts sl-server with:
   - Direct Framed TCP on port 13332
   - Companion HTTP & WebSockets on port 18080
   - JSON mining enabled (--enable-json-mining)
   - CSWSH allowed origins: umbrel.lan, dashboard.example
4. Tests HTTP REST Endpoints:
   - GET / -> 200 OK, daemon status JSON
   - GET /metrics -> 200 OK, Prometheus metrics
   - GET /job.json -> 200 OK, cached candidate block template with _meta annotations
5. Tests Cross-Site WebSocket Hijacking (CSWSH) Origin Protection:
   - Foreign Origin (https://malicious-site.example) -> HTTP 403 Forbidden
   - Localhost Origin (http://localhost:3000) -> HTTP 101 Switching Protocols
   - Whitelisted Domain Origin (http://umbrel.lan:8080) -> HTTP 101 Switching Protocols
6. Tests JSON WebSocket (/ws/json):
   - Client sends registerRequest JSON -> receives registerResponse JSON
   - Client receives candidate block template JSON stream with _meta
7. Tests Real-time Tip Update Push:
   - Generates new block on Bitcoin Core -> verifies sl-server pushes new template JSON
"""

import sys
import os
import time
import json
import urllib.request
import urllib.error

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from framework.constants import (
    TCP_PORT, HTTP_PORT, REGTEST_DIR, log_step, log_pass, log_fail, log_info,
    GREEN, BOLD, RESET
)
from framework.btc_node import RegtestNode
from framework.sl_server_proc import SlServerProcess as SlServerDaemon
from framework.observer_proc import StratumObserverProcess
from framework.ws_client import SimpleWebSocketClient

def run_test():
    ipc_sock = os.path.join(REGTEST_DIR, "data", "mining.sock")
    node = RegtestNode()
    daemon = None
    observer = None

    try:
        # Step 1: Initialize Bitcoin Core Chain
        log_step(1, "Starting Bitcoin Core with Native IPC Socket")
        node.start(clean_data=True, ipc_sock=ipc_sock)
        payout_addr = node.init_chain(num_blocks=101)
        initial_height = node.get_block_count()
        assert initial_height == 101, f"Expected height 101, got {initial_height}"
        log_pass(f"Bitcoin Core initialized at height {initial_height}")

        # Step 2: Start sl-server (core TCP) and sl-observer (HTTP/WS)
        log_step(2, "Launching sl-server and decoupled sl-observer")
        daemon = SlServerDaemon(ipc_sock=ipc_sock, tcp_port=TCP_PORT)
        daemon.start()
        time.sleep(0.5)
        log_pass(f"sl-server daemon is live on Direct Framed TCP port {TCP_PORT}!")

        observer_args = [
            "--accept-shares",
            "--allowed-origins=umbrel.lan,dashboard.example"
        ]
        observer = StratumObserverProcess(upstream_port=TCP_PORT, http_port=HTTP_PORT, extra_args=observer_args)
        observer.start()
        time.sleep(0.5)
        log_pass(f"sl-observer gateway is live on HTTP/WS port {HTTP_PORT}!")

        # Step 3: Test HTTP Endpoints
        log_step(3, "Testing HTTP Endpoints (GET /, /status, /metrics, /job.json)")

        # 3.0 Embedded Web Dashboard (GET /)
        url_web = f"http://127.0.0.1:{HTTP_PORT}/"
        with urllib.request.urlopen(url_web, timeout=3.0) as resp:
            assert resp.status == 200, f"Expected 200 OK, got {resp.status}"
            assert "text/html" in resp.headers.get("Content-Type", "")
            html_body = resp.read().decode('utf-8')
            assert "Stratum Local" in html_body and "/ws/json" in html_body
            log_pass(f"GET / verified: embedded HTML dashboard ({len(html_body)} bytes)")

        # 3.1 Status Endpoint (GET /status)
        url_status = f"http://127.0.0.1:{HTTP_PORT}/status"
        with urllib.request.urlopen(url_status, timeout=3.0) as resp:
            assert resp.status == 200, f"Expected 200 OK, got {resp.status}"
            assert "application/json" in resp.headers.get("Content-Type", "")
            status_data = json.loads(resp.read().decode('utf-8'))
            assert status_data.get("service") == "sl-observer"
            assert status_data.get("accept_shares") is True
            log_pass(f"GET /status verified: service={status_data['service']}, version={status_data['version']}")

        # 3.2 Prometheus Metrics (GET /metrics)
        url_metrics = f"http://127.0.0.1:{HTTP_PORT}/metrics"
        with urllib.request.urlopen(url_metrics, timeout=3.0) as resp:
            assert resp.status == 200, f"Expected 200 OK, got {resp.status}"
            metrics_text = resp.read().decode('utf-8')
            assert "stratum_local_connected_clients" in metrics_text
            assert "stratum_local_connected_json_clients" in metrics_text
            log_pass("GET /metrics verified: valid Prometheus metrics format")

        # 3.3 Candidate Block Template REST Polling (GET /job.json)
        url_job = f"http://127.0.0.1:{HTTP_PORT}/job.json"
        with urllib.request.urlopen(url_job, timeout=3.0) as resp:
            assert resp.status == 200, f"Expected 200 OK, got {resp.status}"
            assert "application/json" in resp.headers.get("Content-Type", "")
            job_obj = json.loads(resp.read().decode('utf-8'))

            assert "miningJob" in job_obj, "Expected miningJob in job.json"
            mjob = job_obj["miningJob"]
            assert "jobId" in mjob
            assert "prevHash" in mjob
            assert "_meta" in mjob, "Expected _meta in miningJob"

            meta = mjob["_meta"]
            assert "blockHash" in meta
            assert len(meta["blockHash"]) == 64, f"Invalid blockHash length: {len(meta['blockHash'])}"
            assert "networkDifficulty" in meta
            assert "versionHex" in meta
            assert "totalSats" in mjob
            assert "totalRewardBtc" in meta
            assert "unallocatedRewardBtc" in meta
            assert "decodedOutputs" in meta
            assert len(meta["decodedOutputs"]) > 0

            log_pass(f"GET /job.json verified: height={mjob['height']}, blockHash={meta['blockHash'][:16]}..., diff={meta['networkDifficulty']}")

        # Step 4: CSWSH Origin Security Verification
        log_step(4, "Testing CSWSH Origin Protection on /ws/json")

        # 4.1 Unauthorized Foreign Origin -> MUST return HTTP 403 Forbidden
        ws_unauth = SimpleWebSocketClient(host="127.0.0.1", port=HTTP_PORT)
        status_unauth = ws_unauth.connect(path="/ws/json", origin="https://malicious-site.example")
        assert status_unauth == 403, f"Expected HTTP 403 for malicious origin, got {status_unauth}"
        log_pass("CSWSH: Foreign origin https://malicious-site.example rejected with HTTP 403 Forbidden")
        ws_unauth.close()

        # 4.2 Localhost Origin -> MUST succeed (HTTP 101 Switching Protocols)
        ws_local = SimpleWebSocketClient(host="127.0.0.1", port=HTTP_PORT)
        status_local = ws_local.connect(path="/ws/json", origin="http://localhost:3000")
        assert status_local == 101, f"Expected HTTP 101 for localhost origin, got {status_local}"
        log_pass("CSWSH: Localhost origin http://localhost:3000 accepted with HTTP 101 Switching Protocols")
        ws_local.close()

        # 4.3 Whitelisted Domain Origin -> MUST succeed (HTTP 101 Switching Protocols)
        ws_white = SimpleWebSocketClient(host="127.0.0.1", port=HTTP_PORT)
        status_white = ws_white.connect(path="/ws/json", origin="http://umbrel.lan:8080")
        assert status_white == 101, f"Expected HTTP 101 for whitelisted origin, got {status_white}"
        log_pass("CSWSH: Whitelisted origin http://umbrel.lan:8080 accepted with HTTP 101 Switching Protocols")
        ws_white.close()

        # Step 5: JSON WebSocket Session Lifecycle
        log_step(5, "Testing JSON WebSocket Session Lifecycle & Streaming")
        ws_client = SimpleWebSocketClient(host="127.0.0.1", port=HTTP_PORT)
        status = ws_client.connect(path="/ws/json", subprotocol="stratum-local.json.v1")
        assert status == 101, f"Expected HTTP 101 on /ws/json, got {status}"

        # 5.1 Send registerRequest JSON
        reg_payload = json.dumps({
            "registerRequest": {
                "userIdentity": "dashboard-observer-01",
                "nominalHashRate": 1000000000,
                "userAgent": "WebDashboard"
            }
        })
        ws_client.send_text(reg_payload)

        # 5.2 Receive registerResponse, setTarget, and initial miningJob JSON
        received_msgs = {}
        for _ in range(3):
            raw = ws_client.receive_text(timeout=5.0)
            msg_data = json.loads(raw)
            if "registerResponse" in msg_data:
                received_msgs["registerResponse"] = (raw, msg_data)
            elif "setTarget" in msg_data:
                received_msgs["setTarget"] = (raw, msg_data)
            elif "miningJob" in msg_data:
                received_msgs["miningJob"] = (raw, msg_data)

        assert "registerResponse" in received_msgs, f"Expected registerResponse among frames, got: {list(received_msgs.keys())}"
        reg_resp_raw, reg_resp_json = received_msgs["registerResponse"]
        r_resp = reg_resp_json["registerResponse"]
        assert r_resp.get("status") == "accepted"
        assert r_resp.get("sessionExtranonce") is not None
        log_pass(f"JSON WebSocket: registerResponse received (serverAgent={r_resp.get('serverAgent')})")

        assert "setTarget" in received_msgs, f"Expected setTarget among frames, got: {list(received_msgs.keys())}"
        target_raw, target_json = received_msgs["setTarget"]
        log_pass(f"JSON WebSocket: initial setTarget received (diff={target_json['setTarget'].get('_meta', {}).get('difficulty')})")

        assert "miningJob" in received_msgs, f"Expected miningJob among frames, got: {list(received_msgs.keys())}"
        job_raw, job_json = received_msgs["miningJob"]
        streamed_job = job_json["miningJob"]
        assert streamed_job["height"] == 102
        assert "totalSats" in streamed_job
        assert "_meta" in streamed_job
        assert "totalRewardBtc" in streamed_job["_meta"]
        log_pass(f"JSON WebSocket: instant template streamed (height={streamed_job['height']}, diff={streamed_job['_meta']['networkDifficulty']})")

        # Step 6: Real-time Template Push upon Blockchain Tip Advance
        log_step(6, "Testing Real-Time Push upon Blockchain Tip Advance")
        log_info("Generating new block on Bitcoin Core...")
        node.generate_blocks(1)

        # The WebSocket client must receive a pushed miningJob update within <= 2.0s
        tip_update_raw = ws_client.receive_text(timeout=5.0)
        tip_update_json = json.loads(tip_update_raw)
        assert "miningJob" in tip_update_json, f"Expected pushed miningJob on tip update, got: {tip_update_raw}"
        pushed_job = tip_update_json["miningJob"]
        assert pushed_job["height"] == 103, f"Expected height 103 on new tip, got {pushed_job['height']}"
        assert "ntime" in pushed_job, f"Expected ntime in pushed job, got: {pushed_job}"
        assert "_meta" in pushed_job
        log_pass(f"JSON WebSocket: real-time tip update pushed (height={pushed_job['height']}, prevHash={pushed_job['_meta']['blockHash'][:16]}...)")

        ws_client.close()

        log_step(7, "Companion HTTP & JSON Regtest Completed Successfully")
        print(f"\n{BOLD}{GREEN}======================================================================{RESET}")
        print(f"{BOLD}{GREEN} 🎉 ALL COMPANION HTTP & JSON OBSERVABILITY ASSERTIONS PASSED!{RESET}")
        print(f"{BOLD}{GREEN}======================================================================{RESET}\n")

    finally:
        if observer:
            observer.stop()
        if daemon:
            daemon.stop()
        node.stop()

if __name__ == "__main__":
    run_test()
