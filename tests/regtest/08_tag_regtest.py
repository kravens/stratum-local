#!/usr/bin/env python3
"""
Test 08: sl-tag Coinbase OP_RETURN Injector Regtest Verification
================================================================
Verifies sl-tag injecting static (UTF-8 & hex) and dynamic watched-file
0-satoshi OP_RETURN outputs against real Bitcoin Core regtest consensus:
  sl-miner-sim -> sl-tag -> sl-server -> bitcoind IPC.

1. Starts Bitcoin Core regtest with native IPC and matures 101 blocks.
2. Starts sl-server with open payouts (100% unallocatedSats).
3. Starts sl-tag with static UTF-8 text, static hex, a watched tags file
   (Dynamic Tag v1), and graffiti (/regtest-tag/).
4. Mines Block 102 and verifies on-chain coinbase contains all 3 OP_RETURN
   payloads, the miner payout script, and /regtest-tag/ in scriptSig.
5. Updates the watched tags file live to Dynamic Tag v2, waits for reload,
   mines Block 103, and verifies the new on-chain coinbase carries v2 (not v1).
"""

import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from framework.constants import (
    DATA_DIR, PROJECT_DIR, TAG_PORT, TCP_PORT,
    SL_TAG_BIN, log_fail, log_info, log_pass, log_step,
)
from framework.btc_node import RegtestNode
from framework.framed_proc import FramedDaemon
from framework.sl_server_proc import SlServerProcess

MINER_BIN = os.path.join(PROJECT_DIR, "build", "sl-miner-sim")


def op_return_script_hex(payload: bytes) -> str:
    n = len(payload)
    assert n <= 75, f"Helper expects <= 75 bytes, got {n}"
    return (bytes([0x6A, n]) + payload).hex()


def mine_one_block(port: int, worker: str):
    miner = subprocess.run(
        [MINER_BIN, "--port", str(port), "--worker", worker,
         "--hashrate", "200000", "--shares", "1", "--solve-timeout", "90"],
        capture_output=True, text=True, timeout=120)
    for line in miner.stdout.strip().split("\n"):
        log_info(f"  {line}")
    assert miner.returncode == 0, f"miner failed:\n{miner.stderr}\n{miner.stdout}"
    assert "accepted=true" in miner.stdout, f"share was not accepted:\n{miner.stdout}"


def wait_for_height(node: RegtestNode, expected: int, timeout: float = 15.0):
    deadline = time.time() + timeout
    while time.time() < deadline and node.get_block_count() < expected:
        time.sleep(0.2)
    actual = node.get_block_count()
    assert actual == expected, f"Expected height {expected}, got {actual}"


def run_test():
    ipc_sock = os.path.join(DATA_DIR, "mining.sock")
    tags_file = os.path.join(DATA_DIR, "tags-08.txt")
    node = RegtestNode()
    server = None
    tag = None

    try:
        log_step(1, "Starting Bitcoin Core with Native IPC Socket")
        node.start(clean_data=True, ipc_sock=ipc_sock)
        node.init_chain(num_blocks=101)
        assert node.get_block_count() == 101
        with open(tags_file, "w", encoding="utf-8") as f:
            f.write("Dynamic Tag v1\n")
        log_pass("Chain ready at height 101 and tags file initialized")

        log_step(2, "Starting sl-server with open payouts")
        server = SlServerProcess(ipc_sock=ipc_sock, tcp_port=TCP_PORT)
        server.start()
        log_pass("sl-server is live")

        log_step(3, "Starting sl-tag with static text, static hex, and watched file")
        tag = FramedDaemon(
            "tag", SL_TAG_BIN,
            ["--upstream", f"tcp://127.0.0.1:{TCP_PORT}",
             "--listen", f"tcp://127.0.0.1:{TAG_PORT}",
             "--text", "Stratum Local Regtest",
             "--hex", "0xdeadbeef",
             "--file", tags_file,
             "--poll-interval-ms", "200",
             "--graffiti", "/regtest-tag/",
             "--min-diff", "1e-9", "--initial-diff", "1e-6",
             "--loglevel", "debug"],
            ready_port=TAG_PORT)
        tag.start()
        assert tag.wait_for_log("[JOB] Broadcasting", timeout=20), \
            "sl-tag never broadcast an upstream job"
        log_pass("sl-tag is live and broadcasting tagged templates")

        log_step(4, "Mining Block 102 and verifying static + v1 OP_RETURN outputs on-chain")
        mine_one_block(TAG_PORT, "tag_regtest_08_a")
        wait_for_height(node, 102)

        b102 = node.rpc("getblock", [node.rpc("getblockhash", [102]), 2])
        cb102 = b102["tx"][0]
        scripts_102 = [vout["scriptPubKey"]["hex"] for vout in cb102["vout"]]
        expected_text = op_return_script_hex(b"Stratum Local Regtest")
        expected_hex = op_return_script_hex(bytes.fromhex("deadbeef"))
        expected_v1 = op_return_script_hex(b"Dynamic Tag v1")
        expected_miner = "0014" + "42" * 20

        assert expected_text in scripts_102, f"Missing static UTF-8 OP_RETURN in {scripts_102}"
        assert expected_hex in scripts_102, f"Missing static hex OP_RETURN in {scripts_102}"
        assert expected_v1 in scripts_102, f"Missing watched-file v1 OP_RETURN in {scripts_102}"
        assert expected_miner in scripts_102, f"Missing miner payout in {scripts_102}"
        assert b"/regtest-tag/" in bytes.fromhex(cb102["vin"][0]["coinbase"]), \
            "Missing /regtest-tag/ graffiti in Block 102 coinbase"
        log_pass("Block 102 verified on-chain with all 3 OP_RETURN outputs, miner payout, and graffiti!")

        log_step(5, "Updating watched tags file live to Dynamic Tag v2 and mining Block 103")
        with open(tags_file, "w", encoding="utf-8") as f:
            f.write("Dynamic Tag v2\n")
        assert tag.wait_for_log("[TAG] Reloaded", timeout=10), \
            "sl-tag did not reload updated tags file"
        time.sleep(0.3)

        mine_one_block(TAG_PORT, "tag_regtest_08_b")
        wait_for_height(node, 103)

        b103 = node.rpc("getblock", [node.rpc("getblockhash", [103]), 2])
        cb103 = b103["tx"][0]
        scripts_103 = [vout["scriptPubKey"]["hex"] for vout in cb103["vout"]]
        expected_v2 = op_return_script_hex(b"Dynamic Tag v2")

        assert expected_text in scripts_103, f"Missing static UTF-8 OP_RETURN in Block 103: {scripts_103}"
        assert expected_hex in scripts_103, f"Missing static hex OP_RETURN in Block 103: {scripts_103}"
        assert expected_v2 in scripts_103, f"Missing watched-file v2 OP_RETURN in Block 103: {scripts_103}"
        assert expected_v1 not in scripts_103, f"Stale v1 OP_RETURN still present in Block 103: {scripts_103}"
        log_pass("Block 103 verified on-chain with live-reloaded Dynamic Tag v2!")

        log_step(6, "sl-tag Regtest Suite Completed Successfully")

    finally:
        if tag:
            tag.stop()
        if server:
            server.stop()
        node.stop()


if __name__ == "__main__":
    try:
        run_test()
    except AssertionError as exc:
        log_fail(str(exc))
        sys.exit(1)
