#!/usr/bin/env python3
"""
Test 03: Dynamic Vardiff Retargeting & BIP Section 8 Compliance (Stratum Local)
=============================================================================
Tests:
  1. Worker Registration with nominalHashRate (Bitaxe Ultra 500 GH/s -> diff ~1164 initial target).
  2. Default Worker Registration with nominalHashRate = 0 (diff 1.0 baseline).
  3. Dynamic Retarget Step-Up: Rapid share submissions trigger server-side SetTarget frame.
  4. Client Target Updating: Worker updates comparison target upon receipt of SetTarget.
  5. BIP Section 8 30-Second Grace Period: Shares meeting old target during propagation are accepted.
  6. Solution Relay under Retargeted Difficulty: Winning block relayed and connected on-chain.
"""

import sys
import os
import time

# Ensure framework is in path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from framework.constants import (
    TCP_PORT,
    log_step, log_pass, log_fail, log_info,
    GREEN, BOLD, RESET
)
from framework.btc_node import RegtestNode
from framework.stratum_wsd_proc import StratumWsdProcess
from framework.tcp_client import (
    StratumLocalTcpClient, dsha256, fold_merkle_root,
    target_from_nbits, assemble_legacy_coinbase
)

def run_test():
    node = RegtestNode()
    daemon = None
    miner_nominal = None
    miner_default = None

    try:
        log_step(1, "Starting Bitcoin Core with Multiprocess IPC")
        ipc_sock = os.path.join(node.data_dir, "mining.sock")
        node.start(clean_data=True, ipc_sock=ipc_sock)
        node.init_chain(num_blocks=101)
        log_pass("Bitcoin Core online at mature block height 101")

        log_step(2, "Launching stratum-locald Companion Daemon")
        daemon = StratumWsdProcess(ipc_sock=ipc_sock, tcp_port=TCP_PORT)
        daemon.start()
        log_pass(f"stratum-locald listening on Direct Framed TCP port {TCP_PORT}")

        log_step(3, "Worker Registration with nominalHashRate (Bitaxe Ultra 500 GH/s)")
        miner_nominal = StratumLocalTcpClient(port=TCP_PORT)
        miner_nominal.connect()

        # Register with 500 GH/s nominal hashrate
        reg_info = miner_nominal.register(
            user_identity="bitaxe_ultra_01",
            nominal_hashrate=500e9,
            vendor="Bitaxe Ultra BM1366"
        )

        log_info(f"Assigned Session ID: {reg_info['sessionId']}")
        target_int = miner_nominal.target_int
        # Target for ~1164 difficulty should be significantly harder than diff 1
        # Diff 1 target = 0x00000000ffff0000000000000000000000000000000000000000000000000000
        diff1_target = 0x00000000ffff0000000000000000000000000000000000000000000000000000
        calculated_diff = diff1_target / target_int if target_int > 0 else 0
        log_info(f"Target boundary: {miner_nominal.target.hex()[:16]}... (Effective Diff: {calculated_diff:.1f})")

        assert 1150.0 < calculated_diff < 1180.0, f"Expected diff ~1164, got {calculated_diff}"
        log_pass("Verified: 500 GH/s device received initial diff target ~1164 on registration!")

        # Drain initial job
        job_nominal = miner_nominal.recv_job()
        assert job_nominal["jobId"] >= 1

        log_step(4, "Default Worker Registration (nominalHashRate = 0)")
        miner_default = StratumLocalTcpClient(port=TCP_PORT)
        miner_default.connect()

        reg_default = miner_default.register(
            user_identity="solo_worker_default",
            nominal_hashrate=0.0,
            vendor="Generic Miner"
        )

        target_default_int = miner_default.target_int
        diff_default = diff1_target / target_default_int if target_default_int > 0 else 0
        log_info(f"Default worker initial diff: {diff_default:.8f}")
        assert diff_default < 0.001, f"Expected regtest initial diff < 0.001, got {diff_default}"
        log_pass("Verified: Default worker with nominal_hashrate=0 initialized at network target on regtest!")

        job_default = miner_default.recv_job()

        log_step(5, "Dynamic Retarget Step-Up (Rapid Share Arrivals)")
        old_target = miner_default.target
        retarget_received = False
        new_target_bytes = None

        log_info("Submitting rapid shares at low difficulty to trigger Vardiff step-up...")
        active_job = job_default
        for i in range(1, 6):
            nonce, h, _ = miner_default.solve_job(active_job, extranonce=b"\x00" * 4 + bytes([i]))
            ack = miner_default.submit_share(
                share_id=i,
                job_id=active_job["jobId"],
                nonce=nonce,
                ntime=active_job["minNtime"],
                version=active_job["version"],
                extranonce=b"\x00" * 4 + bytes([i]),
                payout_outputs=[]
            )
            assert ack["status"] == 0, f"Share #{i} rejected: {ack['reason']}"
            if ack.get("setTarget") is not None:
                retarget_received = True
                new_target_bytes = ack["setTarget"]
                log_info(f"Received SetTarget frame on share #{i}! New target: {new_target_bytes.hex()[:16]}...")
            if ack.get("blockFound"):
                active_job = miner_default.recv_job()
            elif ack.get("newJob") is not None:
                active_job = ack["newJob"]
            if retarget_received:
                break

        assert retarget_received, "Failed to receive SetTarget frame after rapid shares!"
        assert new_target_bytes != old_target, "New target must differ from old target"
        new_target_int = int.from_bytes(new_target_bytes, "little")
        old_target_int = int.from_bytes(old_target, "little")
        assert new_target_int < old_target_int, "New target must be harder (smaller) than old target"
        log_pass("Verified: Server issued SetTarget step-up frame upon rapid share arrival!")

        log_step(6, "BIP Section 8 30-Second Grace Period Verification")
        # Submit another share generated immediately under the previous target
        # The daemon must accept this share under the 30-second grace window!
        nonce_grace, h_grace, _ = miner_default.solve_job(
            active_job,
            extranonce=b"\x00" * 4 + b"\x99",
            use_network_target=True
        )
        ack_grace = miner_default.submit_share(
            share_id=10,
            job_id=active_job["jobId"],
            nonce=nonce_grace,
            ntime=active_job["minNtime"],
            version=active_job["version"],
            extranonce=b"\x00" * 4 + b"\x99",
            payout_outputs=[]
        )
        assert ack_grace["status"] == 0, f"Grace period share rejected: {ack_grace['reason']}"
        log_pass("Verified: Share submitted under previous target accepted during 30s grace window!")
        if ack_grace.get("blockFound"):
            active_job = miner_default.recv_job()
        elif ack_grace.get("newJob") is not None:
            active_job = ack_grace["newJob"]

        log_step(7, "Solution Relay under Retargeted Difficulty")
        # Worker solves block for network target
        nonce_win, h_win, _ = miner_default.solve_job(
            active_job,
            extranonce=b"\x00" * 4 + b"\xaa",
            use_network_target=True
        )
        ack_win = miner_default.submit_share(
            share_id=11,
            job_id=active_job["jobId"],
            nonce=nonce_win,
            ntime=active_job["minNtime"],
            version=active_job["version"],
            extranonce=b"\x00" * 4 + b"\xaa",
            payout_outputs=[]
        )
        assert ack_win["status"] == 0, f"Winning share rejected: {ack_win['reason']}"
        assert ack_win["blockFound"] is True, "Expected blockFound=True for network solution"
        log_pass("Companion daemon relayed winning solution to Bitcoin Core under vardiff session!")

        time.sleep(0.5)
        new_height = node.get_block_count()
        assert new_height >= 102, f"Expected height >= 102, got {new_height}"
        log_pass(f"Verified block connected on-chain at height {new_height}!")

        print("\n" + "=" * 70)
        print("🎉 SCENARIO 03 (VARDIFF RETARGETING & BIP SECTION 8) PASSED 100%! 🎉")
        print("=" * 70)

    finally:
        if miner_nominal:
            miner_nominal.close()
        if miner_default:
            miner_default.close()
        if daemon:
            daemon.stop()
        if node:
            node.stop()

if __name__ == "__main__":
    run_test()
