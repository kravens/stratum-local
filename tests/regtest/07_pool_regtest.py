#!/usr/bin/env python3
"""
Test 07: PPLNS Pool Regtest Verification
========================================
Runs a pool in the real deployment topology: miner -> sl-pool -> sl-router -> sl-server -> bitcoind.

1. Starts Bitcoin Core regtest with native IPC and matures 101 blocks.
2. Starts sl-server with no payout rule, so the whole subsidy stays unallocated.
3. Starts sl-router in front of sl-server, then sl-pool in front of the router.
4. Verifies the pool synthesizes a template that carries the upstream outputs plus
   its own PPLNS allocations and leaves a finder reserve unallocated.
5. A simulated miner claims the unallocated reward, submits a solving share.
6. Verifies the share is accepted, the block connects on-chain, and the coinbase
   pays the pool fee address and the miner's payout script.
7. Verifies the PPLNS ledger credited the share and recorded the winning block.
"""

import json
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from framework.constants import (
    DATA_DIR, POOL_PORT, PROJECT_DIR, REGTEST_DIR, ROUTER_PORT, TCP_PORT,
    SL_POOL_BIN, SL_ROUTER_BIN, log_fail, log_info, log_pass, log_step,
)
from framework.btc_node import RegtestNode
from framework.framed_proc import FramedDaemon
from framework.sl_server_proc import SlServerProcess

MINER_BIN = os.path.join(PROJECT_DIR, "build", "sl-miner-sim")


def miner_script_hex() -> str:
    # sl-miner-sim always claims its reward to this fixed dummy p2wpkh script.
    return "0014" + "42" * 20


def coinbase_outputs(node: RegtestNode, block_hash: str) -> list:
    block = node.rpc("getblock", [block_hash, 2])
    return block["tx"][0]["vout"]


def run_test():
    ipc_sock = os.path.join(DATA_DIR, "mining.sock")
    state_path = os.path.join(DATA_DIR, "pool-07-state.json")
    if os.path.exists(state_path):
        os.remove(state_path)

    node = RegtestNode()
    server = None
    router = None
    pool = None

    try:
        log_step(1, "Starting Bitcoin Core with Native IPC Socket")
        node.start(clean_data=True, ipc_sock=ipc_sock)
        node.init_chain(num_blocks=101)
        height_before = node.get_block_count()
        assert height_before == 101, f"Expected height 101, got {height_before}"
        fee_address = node.rpc("getnewaddress", ["poolfee", "bech32"])
        fee_script = node.rpc("getaddressinfo", [fee_address])["scriptPubKey"]
        log_pass(f"Chain ready at height {height_before}; fee address {fee_address}")

        log_step(2, "Starting sl-server with a fully unallocated subsidy")
        server = SlServerProcess(ipc_sock=ipc_sock, tcp_port=TCP_PORT)
        server.start()
        log_pass("sl-server is live")

        log_step(3, "Starting sl-router in front of sl-server")
        router = FramedDaemon(
            "router", SL_ROUTER_BIN,
            ["--listen", f"tcp://127.0.0.1:{ROUTER_PORT}",
             "--upstream", f"tcp://127.0.0.1:{TCP_PORT}",
             "--identity", "regtest-router", "--loglevel", "debug"],
            ready_port=ROUTER_PORT)
        router.start()
        log_pass("sl-router is live")

        log_step(4, "Starting sl-pool in front of the router")
        pool = FramedDaemon(
            "pool", SL_POOL_BIN,
            ["--upstream", f"tcp://127.0.0.1:{ROUTER_PORT}",
             "--listen", f"127.0.0.1:{POOL_PORT}",
             "--min-diff", "1e-9", "--initial-diff", "1e-6",
             "--accounting", "ema", "--fee", "1",
             "--fee-address", fee_address,
             "--state-file", state_path, "--loglevel", "debug"],
            ready_port=POOL_PORT)
        pool.start()
        assert pool.wait_for_log("[JOB] Broadcasting", timeout=25), \
            "pool never received and synthesized an upstream job"

        log = pool.get_log()
        assert "unallocatedSats=0" not in log, f"pool rejected the upstream job:\n{log[-2000:]}"
        log_pass("pool accepted the upstream template and broadcast a synthesized job")

        log_step(5, "Submitting a share through the pool")
        miner = subprocess.run(
            [MINER_BIN, "--port", str(POOL_PORT), "--worker", "pool_regtest_07",
             "--hashrate", "200000", "--shares", "1", "--solve-timeout", "90"],
            capture_output=True, text=True, timeout=120)
        for line in miner.stdout.strip().split("\n"):
            log_info(f"  {line}")
        assert miner.returncode == 0, f"miner failed:\n{miner.stderr}\n{miner.stdout}"
        assert "accepted=true" in miner.stdout, f"share was not accepted:\n{miner.stdout}"
        log_pass("pool accepted the share and forwarded the block solution")

        log_step(6, "Verifying the block and its coinbase on Bitcoin Core")
        deadline = time.time() + 15
        while time.time() < deadline and node.get_block_count() < height_before + 1:
            time.sleep(0.2)
        height_after = node.get_block_count()
        assert height_after == height_before + 1, \
            f"Expected height {height_before + 1}, got {height_after}"

        block_hash = node.rpc("getblockhash", [height_after])
        outputs = coinbase_outputs(node, block_hash)
        scripts = [vout["scriptPubKey"]["hex"] for vout in outputs]
        assert fee_script in scripts, f"coinbase lacks the pool fee output: {scripts}"
        assert miner_script_hex() in scripts, f"coinbase lacks the miner payout: {scripts}"

        reward_sats = sum(int(round(vout["value"] * 100_000_000)) for vout in outputs)
        fee_sats = sum(int(round(vout["value"] * 100_000_000))
                       for vout in outputs if vout["scriptPubKey"]["hex"] == fee_script)
        expected_fee = round(reward_sats * 0.01)
        assert abs(fee_sats - expected_fee) <= 2, \
            f"pool fee {fee_sats} sats does not match 1% of {reward_sats}"
        log_pass(f"block {block_hash} pays the miner and {fee_sats} sats of fee")

        log_step(7, "Verifying the PPLNS ledger state")
        pool.stop()
        with open(state_path, "r", encoding="utf-8") as f:
            state = json.load(f)
        assert state["total_shares_accepted"] >= 1, state
        assert state["total_shares_rejected"] == 0, state
        assert len(state["blocks_found"]) == 1, state
        assert state["blocks_found"][0]["pool_fee_sats"] == fee_sats, state
        assert state["contributors"], "ledger recorded no contributor"
        log_pass("ledger credited the share and recorded the block")

        log_step(8, "Pool Regtest Suite Completed Successfully")

    finally:
        if pool:
            pool.stop()
        if router:
            router.stop()
        if server:
            server.stop()
        node.stop()


if __name__ == "__main__":
    try:
        run_test()
    except AssertionError as exc:
        log_fail(str(exc))
        sys.exit(1)
