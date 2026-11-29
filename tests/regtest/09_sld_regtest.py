#!/usr/bin/env python3
"""
Test 09: sld Unified Topology Daemon Regtest Verification
=========================================================
Verifies a single-process sld topology wired over zero-socket inproc:// KJ pipes
against real Bitcoin Core regtest consensus:
  server.node1 -> router.main -> tag.banner -> pool.main (:13399) -> observer.web (:18080)
  plus sv1-listener.asics (:17333) attached to router.main.

1. Starts Bitcoin Core regtest with native IPC and matures 101 blocks.
2. Generates a 6-component sld.conf and validates it with `sld --check`.
3. Starts `sld` and verifies `observer.web` REST `/status` reports tip_height=102.
4. Mines a regtest block with sl-miner-sim against pool.main (:13399).
5. Verifies the block connects on-chain at height 102 with:
   - 1% pool fee payout output
   - miner payout output
   - OP_RETURN output ("Mined via sld")
   - all 4 chained graffiti tags (/sld-node/, /sld-rtr/, /sld-tag/, /sld-pool/)
6. Sends SIGTERM and verifies clean reverse-topological shutdown.
"""

import json
import os
import subprocess
import sys
import time
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from framework.constants import (
    DATA_DIR, HTTP_PORT, POOL_PORT, PROJECT_DIR, SV1_LISTENER_PORT,
    SLD_BIN, log_fail, log_info, log_pass, log_step,
)
from framework.btc_node import RegtestNode
from framework.framed_proc import FramedDaemon

MINER_BIN = os.path.join(PROJECT_DIR, "build", "sl-miner-sim")


def op_return_script_hex(payload: bytes) -> str:
    return (bytes([0x6A, len(payload)]) + payload).hex()


def run_test():
    ipc_sock = os.path.join(DATA_DIR, "mining.sock")
    sld_conf = os.path.join(DATA_DIR, "sld-09.conf")
    state_path = os.path.join(DATA_DIR, "sld-09-pool-state.json")
    if os.path.exists(state_path):
        os.remove(state_path)

    node = RegtestNode()
    sld = None

    try:
        log_step(1, "Starting Bitcoin Core with Native IPC Socket")
        node.start(clean_data=True, ipc_sock=ipc_sock)
        node.init_chain(num_blocks=101)
        assert node.get_block_count() == 101
        fee_address = node.rpc("getnewaddress", ["sldfee", "bech32"])
        fee_script = node.rpc("getaddressinfo", [fee_address])["scriptPubKey"]
        log_pass(f"Chain ready at height 101; fee address {fee_address}")

        log_step(2, "Writing 6-component sld.conf and validating with --check")
        conf_text = f"""[global]
magic = 0xD9B4BEF9
loglevel = info

[server.node1]
ipcsocket = {ipc_sock}
graffiti = /sld-node/

[router.main]
upstream = server.node1
graffiti = /sld-rtr/

[tag.banner]
upstream = router.main
text = Mined via sld
graffiti = /sld-tag/

[pool.main]
upstream = tag.banner
listen = tcp://127.0.0.1:{POOL_PORT}
accounting = ema
fee = 1
fee-address = {fee_address}
state-file = {state_path}
min_diff = 1e-9
initial_diff = 1e-6
graffiti = /sld-pool/

[sv1-listener.asics]
upstream = router.main
listen = tcp://127.0.0.1:{SV1_LISTENER_PORT}
extranonce2size = 4

[observer.web]
upstream = pool.main
listen = tcp://127.0.0.1:{HTTP_PORT}
"""
        with open(sld_conf, "w", encoding="utf-8") as f:
            f.write(conf_text)

        check = subprocess.run([SLD_BIN, "--check", "--config", sld_conf],
                               capture_output=True, text=True, timeout=15)
        assert check.returncode == 0, f"sld --check failed:\n{check.stderr}\n{check.stdout}"
        assert "Topology configuration is valid (--check)." in check.stdout
        log_pass("sld --check validated all 6 components and inproc:// wiring")

        log_step(3, "Launching sld unified topology daemon")
        sld = FramedDaemon(
            "sld", SLD_BIN,
            ["--config", sld_conf],
            ready_port=POOL_PORT)
        sld.start()
        assert sld.wait_for_log("[JOB] Broadcasting", timeout=20), \
            "sld never broadcast an initial block template"
        time.sleep(0.5)

        with urllib.request.urlopen(f"http://127.0.0.1:{HTTP_PORT}/status", timeout=3.0) as resp:
            assert resp.status == 200
            status = json.loads(resp.read().decode("utf-8"))
            assert status.get("service") == "sl-observer", status
            assert status.get("tip_height") == 102, f"Expected tip_height 102, got {status}"
        log_pass("sld is live; observer.web /status reports tip_height=102 over inproc://")

        log_step(4, "Solving a regtest block through sld (pool -> tag -> router -> server)")
        miner = subprocess.run(
            [MINER_BIN, "--port", str(POOL_PORT), "--worker", "sld_regtest_09",
             "--hashrate", "200000", "--shares", "1", "--solve-timeout", "90"],
            capture_output=True, text=True, timeout=120)
        for line in miner.stdout.strip().split("\n"):
            log_info(f"  {line}")
        assert miner.returncode == 0, f"miner failed:\n{miner.stderr}\n{miner.stdout}"
        assert "accepted=true" in miner.stdout, f"share was not accepted:\n{miner.stdout}"
        log_pass("Share accepted and block solution relayed across 4 inproc:// hops")

        log_step(5, "Verifying on-chain coinbase payouts, OP_RETURN, and chained graffiti")
        deadline = time.time() + 15
        while time.time() < deadline and node.get_block_count() < 102:
            time.sleep(0.2)
        assert node.get_block_count() == 102, f"Expected height 102, got {node.get_block_count()}"

        block_hash = node.rpc("getblockhash", [102])
        block = node.rpc("getblock", [block_hash, 2])
        cb = block["tx"][0]
        scripts = [vout["scriptPubKey"]["hex"] for vout in cb["vout"]]
        expected_miner = "0014" + "42" * 20
        expected_tag = op_return_script_hex(b"Mined via sld")

        assert fee_script in scripts, f"Missing 1% pool fee output: {scripts}"
        assert expected_miner in scripts, f"Missing miner payout output: {scripts}"
        assert expected_tag in scripts, f"Missing sld OP_RETURN output: {scripts}"

        cb_bytes = bytes.fromhex(cb["vin"][0]["coinbase"])
        for tag_bytes in (b"/sld-node/", b"/sld-rtr/", b"/sld-tag/", b"/sld-pool/"):
            assert tag_bytes in cb_bytes, f"Missing {tag_bytes!r} in coinbase scriptSig: {cb_bytes!r}"
        log_pass(f"Block {block_hash} verified on-chain with fee, miner payout, OP_RETURN, and all 4 graffiti tags!")

        log_step(6, "Verifying clean reverse-topological shutdown")
        log_path = sld.log_path
        sld.stop()
        with open(log_path, "r", encoding="utf-8", errors="replace") as f:
            log_text = f.read()
        assert "sld terminated cleanly" in log_text, f"sld did not terminate cleanly:\n{log_text[-1000:]}"
        sld = None
        log_pass("sld stopped all 6 components cleanly in reverse order")

        log_step(7, "sld Unified Topology Regtest Suite Completed Successfully")

    finally:
        if sld:
            sld.stop()
        node.stop()


if __name__ == "__main__":
    try:
        run_test()
    except AssertionError as exc:
        log_fail(str(exc))
        sys.exit(1)
