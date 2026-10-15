#!/usr/bin/env python3
"""
Topology 4: Periodic Template Refreshes & Mempool Updates (clean_jobs = 0)
===========================================================================
Validates that:
  1. stratum-zmq-bridge periodically refreshes block templates on the same tip
     (poll_interval) broadcasting Message 0x03 with clean_jobs = 0 and rolled ntime.
  2. Mempool transaction arrivals are incorporated into the next periodic refresh
     with clean_jobs = 0.
  3. Bitcoin Core's native CZMQPublishMiningJobNotifier periodically refreshes
     templates (-zmqpubminingjobinterval) with clean_jobs = 0 when tip is unchanged.
  4. Tip updates emit clean_jobs = 1.
"""

import sys
import os
import time
import zmq

# Ensure framework is in path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from framework.constants import (
    RPC_PORT, ZMQ_BLOCK_PORT, RPC_USER, RPC_PASS,
    BRIDGE_ROUTER_PORT, BRIDGE_PUB_PORT, log_step, log_pass, log_fail, log_info,
    GREEN, BOLD, RESET
)
from framework.btc_node import RegtestNode
from framework.bridge_proc import BridgeDaemon
from framework.miner_sim import SimulatedMiner
from framework.wire_codec import unpack_job

def run_test():
    node = RegtestNode()
    bridge = None
    miner = None

    try:
        # Step 1: Start Bitcoin Core
        log_step(1, "Starting Bitcoin Core Node with native Stratum-ZMQ enabled")
        node.start(clean_data=True)
        payout_addr = node.init_chain(num_blocks=101)

        # -------------------------------------------------------------
        # Part A: Test stratum-zmq-bridge Periodic Refresh
        # -------------------------------------------------------------
        log_step(2, "Launching stratum-zmq-bridge with 2s mempool poll interval")
        bridge = BridgeDaemon(
            rpc_url=f"http://127.0.0.1:{RPC_PORT}",
            rpc_user=RPC_USER,
            rpc_pass=RPC_PASS,
            zmq_endpoint=f"tcp://127.0.0.1:{ZMQ_BLOCK_PORT}",
            payout_address=payout_addr,
            router_port=BRIDGE_ROUTER_PORT,
            pub_port=BRIDGE_PUB_PORT,
            poll_interval=2  # 2 second periodic refresh
        )
        bridge.start()

        log_step(3, "Connecting Simulated Miner to Bridge (ROUTER + PUB)")
        miner = SimulatedMiner(router_port=BRIDGE_ROUTER_PORT, pub_port=BRIDGE_PUB_PORT)
        miner.connect()
        reg_ack = miner.register(identity="refresh_miner.rig_01")
        assert reg_ack["status"] == 0

        # Receive Initial Job #1 from registration bootstrap
        job1 = miner.recv_job(from_sub=False)
        log_info(f"Received Job #{job1['job_id']}: clean_jobs={job1['clean_jobs']}, ntime={job1['ntime']}, branches={len(job1['branches'])}")
        assert job1["clean_jobs"] == 1, "Initial job should have clean_jobs = 1"

        log_step(4, "Waiting for Bridge Periodic Refresh (same tip, 2s interval)")
        # In ~2.5s, the bridge should broadcast a refreshed job on PUB with clean_jobs = 0
        t0 = time.time()
        job2 = miner.recv_job(from_sub=True)
        elapsed = time.time() - t0
        log_info(f"Received Refreshed Job #{job2['job_id']} in {elapsed:.2f}s: clean_jobs={job2['clean_jobs']}, ntime={job2['ntime']}")

        assert job2["clean_jobs"] == 0, f"Periodic refresh MUST have clean_jobs = 0, got {job2['clean_jobs']}"
        assert job2["job_id"] > job1["job_id"], "Refreshed job must increment job_id"
        assert job2["prev_hash"] == job1["prev_hash"], "Tip has not changed, prev_hash must match"
        assert job2["ntime"] >= job1["ntime"], "Refreshed job timestamp must advance"
        log_pass("Bridge periodic template refresh verified (clean_jobs=0, rolled ntime, tip preserved)!")

        log_step(5, "Sending Mempool Transaction and verifying template incorporation")
        txid = node.rpc("sendtoaddress", [payout_addr, 1.5])
        log_info(f"Broadcasted mempool tx: {txid}")

        # Poll for periodic refresh that incorporates the mempool transaction
        job3 = None
        for _ in range(6):
            j = miner.recv_job(from_sub=True)
            if len(j["branches"]) >= 1:
                job3 = j
                break
        assert job3 is not None, "Failed to receive template containing mempool transaction"
        log_info(f"Received Refreshed Job #{job3['job_id']} with mempool tx: clean_jobs={job3['clean_jobs']}, branches={len(job3['branches'])}")

        assert job3["clean_jobs"] == 0, "Mempool refresh on same tip must have clean_jobs = 0"
        assert len(job3["branches"]) >= 1, "Template should now contain merkle branches for mempool transaction"
        log_pass("Bridge incorporated mempool transaction with clean_jobs=0 without stale work abort!")

        # Shutdown bridge and miner for Part B
        miner.close()
        miner = None
        bridge.stop()
        bridge = None
        node.stop()

        # -------------------------------------------------------------
        # Part B: Test Bitcoin Core Native Periodic Refresh
        # -------------------------------------------------------------
        log_step(6, "Starting Bitcoin Core with native -zmqpubminingjob & 2s interval")
        node.start(clean_data=True)
        payout_addr = node.init_chain(num_blocks=101)
        node.stop()

        native_zmq_port = 28334
        extra_args = [
            f"-zmqpubminingjob=tcp://127.0.0.1:{native_zmq_port}",
            "-zmqpubminingjobinterval=2",
            f"-mineraddress={payout_addr}"
        ]
        node.start(clean_data=False, extra_args=extra_args)
        try:
            node.rpc("loadwallet", ["mining_test"])
        except Exception:
            pass
        log_pass("Bitcoin Core running with native Stratum-ZMQ publisher on port 28334")

        # Connect a ZMQ SUB subscriber to the native publisher
        ctx = zmq.Context()
        sub = ctx.socket(zmq.SUB)
        sub.setsockopt(zmq.RCVTIMEO, 5000)
        sub.setsockopt(zmq.LINGER, 0)
        sub.connect(f"tcp://127.0.0.1:{native_zmq_port}")
        sub.setsockopt(zmq.SUBSCRIBE, b"")
        time.sleep(0.3)

        # Drain any residual packets from initial chain generation
        while True:
            try:
                sub.recv(zmq.NOBLOCK)
            except zmq.Again:
                break

        log_step(7, "Connecting Native ZMQ Subscriber & Triggering Tip Connection")
        # Mine 1 block via RPC to trigger ConnectTip notification
        node.rpc("generatetoaddress", [1, payout_addr])

        pkt = sub.recv()
        assert pkt[0] == 0x03, f"Expected Job (0x03), got 0x{pkt[0]:02x}"
        native_job1 = unpack_job(pkt)
        log_info(f"Native Job #{native_job1['job_id']}: clean_jobs={native_job1['clean_jobs']}, ntime={native_job1['ntime']}")
        assert native_job1["clean_jobs"] == 1, "Tip connection must emit clean_jobs = 1"

        log_step(8, "Waiting for Native Periodic Refresh (same tip, 2s interval)")
        # Periodic refresh should fire after 2 seconds with clean_jobs = 0
        t0 = time.time()
        pkt_refresh = sub.recv()
        elapsed = time.time() - t0

        assert pkt_refresh[0] == 0x03, f"Expected Job (0x03), got 0x{pkt_refresh[0]:02x}"
        native_job2 = unpack_job(pkt_refresh)
        log_info(f"Received Native Periodic Job #{native_job2['job_id']} in {elapsed:.2f}s: clean_jobs={native_job2['clean_jobs']}, ntime={native_job2['ntime']}")

        assert native_job2["clean_jobs"] == 0, f"Native periodic refresh MUST have clean_jobs = 0, got {native_job2['clean_jobs']}"
        assert native_job2["job_id"] > native_job1["job_id"]
        assert native_job2["prev_hash"] == native_job1["prev_hash"], "Tip has not changed, prev_hash must match"
        log_pass("Bitcoin Core native periodic refresh verified (clean_jobs=0)!")

        log_step(9, "Sending Mempool Tx & Verifying Native Template Refresh")
        txid = node.rpc("sendtoaddress", [payout_addr, 2.0])
        log_info(f"Broadcasted mempool tx: {txid}")

        # Poll for periodic refresh that incorporates the mempool transaction
        native_job3 = None
        for _ in range(6):
            pkt_mempool = sub.recv()
            if pkt_mempool[0] == 0x03:
                j = unpack_job(pkt_mempool)
                if len(j["branches"]) >= 1:
                    native_job3 = j
                    break
        assert native_job3 is not None, "Failed to receive native template containing mempool transaction"
        log_info(f"Received Native Job #{native_job3['job_id']} with mempool tx: clean_jobs={native_job3['clean_jobs']}, branches={len(native_job3['branches'])}")

        assert native_job3["clean_jobs"] == 0, "Native mempool refresh on same tip must have clean_jobs = 0"
        assert len(native_job3["branches"]) >= 1, "Native template should now contain merkle branches for mempool transaction"
        log_pass("Bitcoin Core native template incorporated mempool transaction with clean_jobs=0!")

        sub.close()
        ctx.term()

        print(f"\n{GREEN}{BOLD}==========================================================================")
        print("🎉 TOPOLOGY 4 (PERIODIC TEMPLATE REFRESHES & MEMPOOL UPDATES) PASSED 100%! 🎉")
        print(f"=========================================================================={RESET}\n")

    except Exception as e:
        log_fail(f"Topology 4 test failed: {e}")
        import traceback
        traceback.print_exc()
        if bridge:
            bridge.print_log_tail()
        sys.exit(1)
    finally:
        if miner:
            miner.close()
        if bridge:
            bridge.stop()
        if node:
            node.stop()

if __name__ == "__main__":
    run_test()
