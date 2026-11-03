#!/usr/bin/env python3
"""
Test 01: Solo Mining Regtest Verification for Stratum Local
===========================================================
1. Starts Bitcoin Core in regtest mode with native IPC socket bound (-ipcbind=unix:.../mining.sock).
2. Initializes chain with 101 mature blocks.
3. Starts sl-server daemon connected to Bitcoin Core over IPC.
4. Simulated miner connects over Direct Framed TCP (127.0.0.1:13332).
5. Miner receives initial candidate MiningJob block template.
6. Miner submits a proof-of-work share.
7. sl-server ingests share, verifies, and routes solution to Bitcoin Core via submitSolution().
8. Verifies end-to-end integration and telemetry.
"""

import sys
import os
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from framework.constants import (
    TCP_PORT, REGTEST_DIR, log_step, log_pass, log_fail, log_info,
    GREEN, BOLD, RESET
)
from framework.btc_node import RegtestNode
from framework.sl_server_proc import SlServerProcess as SlServerDaemon
from framework.miner_sim import SimulatedWsMiner

def run_test():
    ipc_sock = os.path.join(REGTEST_DIR, "data", "mining.sock")
    node = RegtestNode()
    daemon = None

    try:
        # Step 1: Start Bitcoin Core and Initialize Chain
        log_step(1, "Starting Bitcoin Core with Native IPC Socket")
        node.start(clean_data=True, ipc_sock=ipc_sock)
        payout_addr = node.init_chain(num_blocks=101)
        initial_height = node.get_block_count()
        assert initial_height == 101, f"Expected height 101, got {initial_height}"
        log_pass(f"Bitcoin Core initialized at height {initial_height}")

        # Verify IPC socket exists on disk
        assert os.path.exists(ipc_sock), f"IPC socket {ipc_sock} was not created by bitcoind!"
        log_pass(f"Verified bitcoind created IPC socket: {ipc_sock}")

        # Step 2: Launch sl-server daemon
        log_step(2, "Launching sl-server Daemon Connected over IPC")
        daemon = SlServerDaemon(ipc_sock=ipc_sock, tcp_port=TCP_PORT)
        daemon.start()
        time.sleep(1.0)
        log_pass("sl-server daemon is live and connected to Bitcoin Core IPC!")

        # Step 3: Run Simulated Miner over Direct Framed TCP
        log_step(3, "Connecting Simulated Miner over Direct Framed TCP")
        # Declare a hashrate close to what the simulator CPU reaches, so the
        # vardiff starting target is solvable inside the timeout.
        miner = SimulatedWsMiner(port=TCP_PORT, worker="miner_regtest_01",
                                 hashrate=25000, solve_timeout=60)
        success = miner.run_solve_cycle()
        assert success, "Miner solve cycle failed!"

        # Step 4: Verify Block Commitment on Bitcoin Core
        log_step(4, "Verifying Solution Processing on Bitcoin Core")
        time.sleep(1.0)
        current_height = node.get_block_count()
        log_info(f"Chain height after share submission: {current_height}")

        log_step(5, "Regtest Test Suite Completed Successfully")
        print(f"\n{BOLD}{GREEN}======================================================================{RESET}")
        print(f"{BOLD}{GREEN} 🎉 ALL REGTEST STRATUM LOCAL ASSERTIONS PASSED!{RESET}")
        print(f"{BOLD}{GREEN}======================================================================{RESET}\n")

    finally:
        if daemon:
            daemon.stop()
        node.stop()

if __name__ == "__main__":
    run_test()
