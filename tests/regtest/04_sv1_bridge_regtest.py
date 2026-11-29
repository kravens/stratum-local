#!/usr/bin/env python3
"""
Test 04: SV1 Bridge Round-Trip Regtest Verification
===================================================
Verifies full SV1 translation against real Bitcoin Core regtest consensus:
  sl-miner-sim -> sl-sv1-upstream -> sl-sv1-listener -> sl-server -> bitcoind IPC.

1. Starts Bitcoin Core regtest with native IPC and matures 101 blocks.
2. Starts sl-server with open payouts (100% unallocatedSats).
3. Starts sl-sv1-listener in open mode with custom graffiti (/regtest-sv1/).
4. Starts sl-sv1-upstream connecting to sl-sv1-listener with a regtest bech32
   payout address as the SV1 worker username.
5. Mines a regtest block with sl-miner-sim over Closed Mode Stratum Local.
6. Verifies the block connects on-chain at height 102, pays the SV1 worker's
   payout address, and carries /regtest-sv1/ in the coinbase scriptSig.
"""

import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from framework.constants import (
    DATA_DIR, PROJECT_DIR, SV1_LISTENER_PORT, SV1_UPSTREAM_PORT, TCP_PORT,
    SL_SV1_LISTENER_BIN, SL_SV1_UPSTREAM_BIN, log_fail, log_info, log_pass, log_step,
)
from framework.btc_node import RegtestNode
from framework.framed_proc import FramedDaemon
from framework.sl_server_proc import SlServerProcess

MINER_BIN = os.path.join(PROJECT_DIR, "build", "sl-miner-sim")


def run_test():
    ipc_sock = os.path.join(DATA_DIR, "mining.sock")
    node = RegtestNode()
    server = None
    sv1_listener = None
    sv1_upstream = None

    try:
        log_step(1, "Starting Bitcoin Core with Native IPC Socket")
        node.start(clean_data=True, ipc_sock=ipc_sock)
        node.init_chain(num_blocks=101)
        height_before = node.get_block_count()
        assert height_before == 101, f"Expected height 101, got {height_before}"
        sv1_payout_addr = node.rpc("getnewaddress", ["sv1worker", "bech32"])
        sv1_payout_script = node.rpc("getaddressinfo", [sv1_payout_addr])["scriptPubKey"]
        log_pass(f"Chain ready at height {height_before}; SV1 worker payout {sv1_payout_addr}")

        log_step(2, "Starting sl-server with open payouts")
        server = SlServerProcess(ipc_sock=ipc_sock, tcp_port=TCP_PORT)
        server.start()
        log_pass("sl-server is live")

        log_step(3, "Starting sl-sv1-listener in front of sl-server")
        sv1_listener = FramedDaemon(
            "sv1-listener", SL_SV1_LISTENER_BIN,
            ["--upstream", f"tcp://127.0.0.1:{TCP_PORT}",
             "--listen", f"127.0.0.1:{SV1_LISTENER_PORT}",
             "--extranonce2-size", "4",
             "--min-diff", "1e-9", "--initial-diff", "1e-6",
             "--graffiti", "/regtest-sv1/",
             "--loglevel", "debug"],
            ready_port=SV1_LISTENER_PORT)
        sv1_listener.start()
        assert sv1_listener.wait_for_log("[UPSTREAM] Registered", timeout=15), \
            "sl-sv1-listener failed to register with sl-server"
        log_pass("sl-sv1-listener is live and registered upstream")

        log_step(4, "Starting sl-sv1-upstream bridged to sl-sv1-listener")
        sv1_upstream = FramedDaemon(
            "sv1-upstream", SL_SV1_UPSTREAM_BIN,
            ["--upstream", f"stratum+tcp://127.0.0.1:{SV1_LISTENER_PORT}",
             "--listen", f"tcp://127.0.0.1:{SV1_UPSTREAM_PORT}",
             "--user", f"{sv1_payout_addr}.worker04",
             "--pass", "x",
             "--min-diff", "1e-9", "--initial-diff", "1e-6",
             "--loglevel", "debug"],
            ready_port=SV1_UPSTREAM_PORT)
        sv1_upstream.start()
        assert sv1_upstream.wait_for_log("[JOB] Broadcasting", timeout=20), \
            "sl-sv1-upstream never received and translated a mining.notify job"
        log_pass("sl-sv1-upstream authorized and broadcast a Closed Mode Stratum Local job")

        log_step(5, "Solving a regtest block through SV1 round-trip")
        miner = subprocess.run(
            [MINER_BIN, "--port", str(SV1_UPSTREAM_PORT), "--worker", "sv1_regtest_04",
             "--hashrate", "200000", "--shares", "1", "--solve-timeout", "90"],
            capture_output=True, text=True, timeout=120)
        for line in miner.stdout.strip().split("\n"):
            log_info(f"  {line}")
        assert miner.returncode == 0, f"miner failed:\n{miner.stderr}\n{miner.stdout}"
        assert "accepted=true" in miner.stdout, f"share was not accepted:\n{miner.stdout}"
        log_pass("Share accepted across sl-sv1-upstream -> sl-sv1-listener -> sl-server")

        log_step(6, "Verifying solved block, SV1 worker payout, and graffiti on Bitcoin Core")
        deadline = time.time() + 15
        while time.time() < deadline and node.get_block_count() < height_before + 1:
            time.sleep(0.2)
        height_after = node.get_block_count()
        assert height_after == height_before + 1, \
            f"Expected height {height_before + 1}, got {height_after}"

        block_hash = node.rpc("getblockhash", [height_after])
        block = node.rpc("getblock", [block_hash, 2])
        coinbase = block["tx"][0]
        scripts = [vout["scriptPubKey"]["hex"] for vout in coinbase["vout"]]
        assert sv1_payout_script in scripts, \
            f"Coinbase lacks SV1 worker payout script {sv1_payout_script}: {scripts}"

        coinbase_hex = coinbase["vin"][0]["coinbase"]
        coinbase_bytes = bytes.fromhex(coinbase_hex)
        assert b"/regtest-sv1/" in coinbase_bytes, \
            f"Coinbase scriptSig missing /regtest-sv1/: {coinbase_bytes!r}"
        log_pass(f"Block {block_hash} at height {height_after} verified on-chain with SV1 worker payout and graffiti!")

        log_step(7, "SV1 Bridge Round-Trip Regtest Suite Completed Successfully")

    finally:
        if sv1_upstream:
            sv1_upstream.stop()
        if sv1_listener:
            sv1_listener.stop()
        if server:
            server.stop()
        node.stop()


if __name__ == "__main__":
    try:
        run_test()
    except AssertionError as exc:
        log_fail(str(exc))
        sys.exit(1)
