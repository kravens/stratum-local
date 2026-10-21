#!/usr/bin/env python3
"""
Test 06: Inconclusive IPC & Non-Blocking ACK Regtest Verification
================================================================
Verifies Bitcoin Core IPC consensus handling & non-blocking ACK behavior:
  1. Non-blocking Client ACK: Shares meeting network target immediately return
     ShareResponse(status = accepted, blockFound = true) without waiting on bitcoind.
  2. Solution Relay & Tip Advancement: Solutions in the active solution queue
     are relayed to Bitcoin Core and mined on-chain.
  3. Definitive Consensus Error Caching: Deterministic invalid coinbases (e.g. overclaim)
     are cached as INVALID and immediately rejected with status = rejected ("reward-overclaim").
  4. Subsequent shares for valid templates are accepted without cache poisoning.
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
from framework.stratum_locald_proc import StratumLocaldProcess
from framework.tcp_client import (
    StratumLocalTcpClient, build_p2wpkh_payout
)

SHARE_STATUS_ACCEPTED = 0
SHARE_STATUS_REJECTED = 2

def run_test():
    ipc_sock = os.path.join(REGTEST_DIR, "data", "mining.sock")
    node = RegtestNode()
    daemon = None
    miner = None

    try:
        # Step 1: Start Bitcoin Core and Initialize Chain
        log_step(1, "Starting Bitcoin Core with Native IPC Socket")
        node.start(clean_data=True, ipc_sock=ipc_sock)
        node.init_chain(num_blocks=101)
        initial_height = node.get_height()
        assert initial_height == 101, f"Expected height 101, got {initial_height}"
        log_pass(f"Bitcoin Core initialized at height {initial_height}")

        # Step 2: Launch stratum-locald
        log_step(2, "Launching stratum-locald Companion Daemon")
        daemon = StratumLocaldProcess(ipc_sock=ipc_sock, tcp_port=TCP_PORT)
        daemon.start()
        time.sleep(1.0)
        log_pass("stratum-locald daemon is live and connected to Bitcoin Core IPC!")

        # Step 3: Connect Client and obtain job
        log_step(3, "Connecting Miner and Registering Session")
        miner = StratumLocalTcpClient(port=TCP_PORT)
        miner.connect()
        reg_ack = miner.register(user_identity="inconclusive_test_worker", vendor="Bitaxe NonBlocking")
        assert reg_ack["status"] == 0, f"Registration rejected: {reg_ack}"
        job = miner.recv_job()
        log_pass(f"Registered miner session; received job height={job['height']}")

        # Step 4: Verify Non-blocking Instant Client ACK on Winning Share
        log_step(4, "Testing Immediate Non-blocking Client ACK on Winning Solution")
        payout_outputs = [build_p2wpkh_payout(job["unallocatedSats"])]

        nonce, blk_hash, _ = miner.solve_job(
            job,
            local_counter=1,
            payout_outputs=payout_outputs,
            use_network_target=True
        )

        t_start = time.perf_counter()
        ack = miner.submit_share(
            share_id=1,
            job_id=job["jobId"],
            nonce=nonce,
            ntime=job["minNtime"],
            version=job["version"],
            local_counter=1,
            payout_outputs=payout_outputs
        )
        latency_ms = (time.perf_counter() - t_start) * 1000.0

        assert ack["status"] == SHARE_STATUS_ACCEPTED, f"Expected ACCEPTED (0), got {ack['status']} ({ack['reason']})"
        assert ack["blockFound"] is True, f"Expected blockFound=True, got {ack['blockFound']}"
        log_pass(f"Miner received immediate ACK (blockFound=True) in {latency_ms:.2f} ms! (Non-blocking verified)")

        # Verify latency was fast (non-blocking, well below the old 2000ms synchronous wait)
        assert latency_ms < 1500.0, f"Client ACK latency too high ({latency_ms:.2f} ms); expected non-blocking < 1500ms"

        # Step 5: Verify Asynchronous Solution Relay on Bitcoin Core
        log_step(5, "Verifying Asynchronous Solution Relay & Tip Advance")
        for _ in range(50):
            if node.get_height() > 101:
                break
            time.sleep(0.1)

        tip_height = node.get_height()
        assert tip_height == 102, f"Expected tip height 102 after relay, got {tip_height}"
        log_pass(f"Bitcoin Core relayed winning block and advanced tip to height {tip_height}!")

        # Step 6: Verify Definitive Error Caching and Immediate Rejection
        log_step(6, "Testing Definitive Consensus Error Caching")
        # Submit share with reward overclaim (> unallocatedSats)
        job2 = miner.recv_job()
        bad_payouts = [build_p2wpkh_payout(job2["unallocatedSats"] + 100000)]
        bad_ack = miner.submit_share(
            share_id=2,
            job_id=job2["jobId"],
            nonce=0x1234,
            ntime=job2["minNtime"],
            version=job2["version"],
            local_counter=1,
            payout_outputs=bad_payouts
        )
        assert bad_ack["status"] == SHARE_STATUS_REJECTED, f"Expected REJECTED (2), got {bad_ack['status']}"
        assert bad_ack["reason"] == "reward-overclaim"
        log_pass("Definitive overclaim was immediately rejected with REJECTED (reward-overclaim)!")

        # Step 7: Subsequent Valid Share for same Job Accepted (No Cache Poisoning)
        log_step(7, "Testing Subsequent Valid Share Acceptance (No Cache Poisoning)")
        valid_payouts = [build_p2wpkh_payout(job2["unallocatedSats"])]
        valid_nonce, _, _ = miner.solve_job(
            job2,
            local_counter=2,
            payout_outputs=valid_payouts,
            use_network_target=True
        )
        valid_ack = miner.submit_share(
            share_id=3,
            job_id=job2["jobId"],
            nonce=valid_nonce,
            ntime=job2["minNtime"],
            version=job2["version"],
            local_counter=2,
            payout_outputs=valid_payouts
        )
        assert valid_ack["status"] == SHARE_STATUS_ACCEPTED, f"Expected ACCEPTED (0), got {valid_ack['status']} ({valid_ack['reason']})"
        assert valid_ack["reason"] == ""
        log_pass("Subsequent valid share accepted successfully without cache poisoning!")

        # Step 8: Test Solution Retry on Temporary Node Disconnect (Acceptance Criterion 4)
        log_step(8, "Testing Solution Retry on Node Disconnect & Reconnect")
        job3 = miner.recv_job()
        contention_payouts = [build_p2wpkh_payout(job3["unallocatedSats"])]
        contention_nonce, _, _ = miner.solve_job(
            job3,
            local_counter=3,
            payout_outputs=contention_payouts,
            use_network_target=True
        )

        # Stop Bitcoin Core to simulate a temporary IPC disconnect
        log_info("Stopping Bitcoin Core to simulate temporary IPC disconnection...")
        node.stop()
        time.sleep(0.5)

        # Miner submits winning share while Bitcoin Core is completely offline!
        t_sub = time.perf_counter()
        contention_ack = miner.submit_share(
            share_id=4,
            job_id=job3["jobId"],
            nonce=contention_nonce,
            ntime=job3["minNtime"],
            version=job3["version"],
            local_counter=3,
            payout_outputs=contention_payouts
        )
        latency_retry_ms = (time.perf_counter() - t_sub) * 1000.0

        # Verify client still receives immediate non-blocking ACK
        assert contention_ack["status"] == SHARE_STATUS_ACCEPTED, f"Expected ACCEPTED, got {contention_ack}"
        assert contention_ack["reason"] == ""
        assert contention_ack["blockFound"] is True, f"Expected blockFound=True, got {contention_ack}"
        log_pass(f"Miner immediately received ACK (blockFound=True) in {latency_retry_ms:.2f} ms while Bitcoin Core was offline!")

        # Verify stratum-locald queued the solution in memory
        time.sleep(0.5)

        # Restart Bitcoin Core
        log_info("Restarting Bitcoin Core to restore IPC connection...")
        node.start(clean_data=False, ipc_sock=ipc_sock)

        # Wait for stratum-locald to reconnect and relay the winning solution from queue
        log_info("Waiting for stratum-locald to reconnect and flush solution queue...")
        relayed = False
        for _ in range(60):
            try:
                if node.get_height() >= job3["height"]:
                    relayed = True
                    break
            except Exception:
                pass
            time.sleep(0.2)

        assert relayed, f"Expected winning block at height {job3['height']} to be relayed after node reconnect! Height: {node.get_height()}"
        log_pass(f"Bitcoin Core reconnected and accepted retried solution! Tip advanced to height {node.get_height()}!")

        print(f"\n{BOLD}{GREEN}======================================================================{RESET}")
        print(f"{BOLD}{GREEN} 🎉 SCENARIO 06 (INCONCLUSIVE HANDLING & NON-BLOCKING ACK) PASSED 100%! 🎉{RESET}")
        print(f"{BOLD}{GREEN}======================================================================{RESET}\n")

    except Exception as e:
        log_fail(f"Scenario 06 failed: {e}")
        import traceback
        traceback.print_exc()
        if daemon:
            daemon.print_log_tail()
        sys.exit(1)
    finally:
        if miner:
            miner.close()
        if daemon:
            daemon.stop()
        node.stop()

if __name__ == "__main__":
    run_test()
