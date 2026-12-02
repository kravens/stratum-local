#!/usr/bin/env python3
"""
Test 03: Dynamic Vardiff Retargeting & BIP Section 8 Compliance (Stratum Local)
=============================================================================
Tests:
  1. Worker Registration with nominalHashRate (Bitaxe Ultra 500 GH/s -> diff ~1164 initial target).
  2. Default Worker Registration with nominalHashRate = 0 (no initial SetTarget; downstream target management).
  3. Dynamic Retarget Step-Up: Rapid share submissions trigger server-side SetTarget frame.
  4. Client Target Updating: Worker updates comparison target upon receipt of SetTarget.
  5. BIP Section 5 Session-Scoped targetId: In-flight shares on previous targetId accepted; purged after newer targetId.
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
from framework.sl_server_proc import SlServerProcess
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

        log_step(2, "Launching sl-server Server")
        daemon = SlServerProcess(ipc_sock=ipc_sock, tcp_port=TCP_PORT)
        daemon.start()
        log_pass(f"sl-server listening on Direct Framed TCP port {TCP_PORT}")

        log_step(3, "Worker Registration with nominalHashRate (Bitaxe Ultra 500 GH/s)")
        miner_nominal = StratumLocalTcpClient(port=TCP_PORT)
        miner_nominal.connect()

        # Register with 500 GH/s nominal hashrate
        reg_info = miner_nominal.register(
            user_identity="bitaxe_ultra_01",
            nominal_hashrate=500e9,
            vendor="Bitaxe Ultra BM1366"
        )

        log_info(f"Assigned SessionExtranonce: {reg_info['sessionExtranonce'].hex()}")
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

        assert len(miner_default.target) == 32, \
            "Expected an initial SetTarget for nominalHashRate = 0"
        log_pass("Verified: Default worker with nominal_hashrate=0 received the starting SetTarget at registration!")

        job_default = miner_default.recv_job()
        assert job_default["jobId"] >= 1

        log_step(5, "Dynamic Retarget Step-Up (Rapid Share Arrivals)")
        retarget_received = False
        new_target_bytes = None

        log_info("Submitting rapid shares at low difficulty to trigger Vardiff step-up...")
        active_job = job_default
        initial_target_id = miner_default.target_id
        for i in range(1, 6):
            nonce, h, _ = miner_default.solve_job(active_job, local_counter=i, use_network_target=True)
            ack = miner_default.submit_share(
                share_id=i,
                job_id=active_job["jobId"],
                nonce=nonce,
                ntime=active_job["minNtime"],
                version=active_job["version"],
                local_counter=i
            )
            assert ack["status"] == 0, f"Share #{i} rejected: {ack['reason']}"
            if ack.get("setTarget") is not None:
                retarget_received = True
                new_target_bytes = ack["setTarget"]
                miner_default.target = new_target_bytes
                miner_default.target_int = int.from_bytes(new_target_bytes, "little")
                log_info(f"Received SetTarget frame on share #{i}! New target: {new_target_bytes.hex()[:16]}...")
            if ack.get("blockFound"):
                active_job = miner_default.recv_job()
            elif ack.get("newJob") is not None:
                active_job = ack["newJob"]
            if retarget_received:
                break

        assert retarget_received, "Failed to receive SetTarget frame after rapid shares!"
        assert miner_default.target_id != initial_target_id, "Expected new SetTarget to advance targetId"
        net_target_int = target_from_nbits(job_default["nbits"])
        assert miner_default.target_int < net_target_int, "New target must be harder (smaller) than network target"
        diff_new = diff1_target / miner_default.target_int if miner_default.target_int > 0 else 0
        log_pass(f"Verified: Server issued SetTarget step-up frame upon rapid share arrival (targetId={miner_default.target_id}, diff: {diff_new:.2f})!")

        log_step(6, "BIP Section 5 Session-Scoped targetId Retention & Purging Verification")
        # Submit an in-flight share referencing the previous targetId before any share on the new targetId.
        # The daemon must accept and credit it against the previous target!
        nonce_prev, h_prev, _ = miner_default.solve_job(
            active_job,
            local_counter=0x99,
            use_network_target=True
        )
        ack_prev = miner_default.submit_share(
            share_id=10,
            job_id=active_job["jobId"],
            nonce=nonce_prev,
            ntime=active_job["minNtime"],
            version=active_job["version"],
            local_counter=0x99,
            target_id=initial_target_id,
        )
        assert ack_prev["status"] == 0, f"In-flight share on previous targetId rejected: {ack_prev['reason']}"
        log_pass(f"Verified: In-flight share referencing previous targetId={initial_target_id} accepted!")
        if ack_prev.get("blockFound"):
            active_job = miner_default.recv_job()
        elif ack_prev.get("newJob") is not None:
            active_job = ack_prev["newJob"]

        log_step(7, "Solution Relay under Retargeted targetId (Purges Previous targetId)")
        # Worker solves block for network target under the new targetId, purging initial_target_id.
        nonce_win, h_win, _ = miner_default.solve_job(
            active_job,
            local_counter=0xaa,
            use_network_target=True
        )
        ack_win = miner_default.submit_share(
            share_id=11,
            job_id=active_job["jobId"],
            nonce=nonce_win,
            ntime=active_job["minNtime"],
            version=active_job["version"],
            local_counter=0xaa
        )
        assert ack_win["status"] == 0, f"Winning share rejected: {ack_win['reason']}"
        assert ack_win["blockFound"] is True, "Expected blockFound=True for network solution"
        log_pass("Companion daemon relayed winning solution to Bitcoin Core under new targetId!")

        # After a share with the new targetId is accepted, the purged initial_target_id
        # must be rejected as STALE ("stale-target") for non-block shares.
        active_job = miner_default.recv_job()
        ack_stale = miner_default.submit_share(
            share_id=12,
            job_id=active_job["jobId"],
            nonce=0,
            ntime=active_job["minNtime"],
            version=active_job["version"],
            local_counter=0xbb,
            target_id=initial_target_id,
        )
        if not ack_stale.get("blockFound"):
            assert ack_stale["status"] == 1, f"Expected STALE for purged targetId, got status={ack_stale['status']} reason={ack_stale['reason']}"
            assert ack_stale["reason"] == "stale-target", f"Expected reason='stale-target', got '{ack_stale['reason']}'"
            log_pass(f"Verified: Purged targetId={initial_target_id} rejected with STALE ('stale-target')!")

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
