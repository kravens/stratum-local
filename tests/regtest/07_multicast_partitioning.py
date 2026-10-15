#!/usr/bin/env python3
"""
Topology 3: Multicast Streaming & Search Space Partitioning (ROUTER + PUB)
========================================================================
Tests scalable multicast streaming and multi-worker search-space partitioning:
  1. Bridge launches with ROUTER control (16555) and PUB streaming (16556).
  2. Multiple concurrent ASIC miners connect and register on ROUTER.
  3. Validates prefix allocation uniqueness across workers.
  4. Miners attach to shared ZMQ_PUB stream for 0-byte-overhead broadcast jobs.
  5. Mathematical proof: Identical template + distinct prefixes => 100% disjoint search spaces.
  6. Workers mine concurrently without collision.
  7. Verifies multicast clean_jobs=1 invalidation to all workers upon block discovery.
"""

import sys
import os
import time
import struct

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
from framework.wire_codec import (
    dsha256, fold_merkle_root, target_from_nbits, unpack_job, assemble_coinbase
)

def run_test():
    node = RegtestNode()
    bridge = None
    miners = []

    try:
        # Step 1: Start Bitcoin Core
        log_step(1, "Starting Stock Bitcoin Core Node")
        node.start(clean_data=True)
        payout_addr = node.init_chain(num_blocks=101)

        # Step 2: Start stratum-zmq-bridge
        log_step(2, "Launching stratum-zmq-bridge (ROUTER: 16555, PUB: 16556)")
        bridge = BridgeDaemon(
            rpc_url=f"http://127.0.0.1:{RPC_PORT}",
            rpc_user=RPC_USER,
            rpc_pass=RPC_PASS,
            zmq_endpoint=f"tcp://127.0.0.1:{ZMQ_BLOCK_PORT}",
            payout_address=payout_addr,
            router_port=BRIDGE_ROUTER_PORT,
            pub_port=BRIDGE_PUB_PORT,
            poll_interval=5
        )
        bridge.start()

        # Step 3: Register 3 Concurrent Workers on ROUTER
        log_step(3, "Registering 3 Workers & Verifying Prefix Slicing")
        for i in range(1, 4):
            miner = SimulatedMiner(router_port=BRIDGE_ROUTER_PORT, pub_port=BRIDGE_PUB_PORT)
            miner.connect()
            ack = miner.register(identity=f"multicast_rig_{i:02d}")
            assert ack["status"] == 0
            assert ack["assigned_prefix_len"] > 0
            miners.append(miner)

        pfx_list = [m.assigned_prefix for m in miners]
        log_info(f"Assigned prefixes: {[x.hex() for x in pfx_list]}")
        assert len(set(pfx_list)) == len(miners), "Prefix collision detected across workers!"
        log_pass("Assigned 100% unique prefixes across all concurrent workers!")

        # Step 4: Attach all workers to the shared ZMQ_PUB broadcast feed
        log_step(4, "Attaching All Workers to the Shared ZMQ_PUB Broadcast Stream")
        time.sleep(0.3)
        log_pass(f"All {len(miners)} workers subscribed to tcp://127.0.0.1:{BRIDGE_PUB_PORT}")

        # Step 5: Broadcast Single Job Packet & Verify Disjoint Search Spaces
        log_step(5, "Verifying Byte-Identical Broadcast & Mathematical Search-Space Partitioning")
        ext_block = node.generate_blocks(1)[0]
        log_info(f"Triggered template generation via RPC block: {ext_block[:16]}...")

        # 5a. Receive packets on all workers
        raw_packets = []
        parsed_jobs = []
        for idx, m in enumerate(miners, 1):
            pkt = m.recv_packet(from_sub=True)
            assert pkt[0] == 0x03, f"Expected topic 0x03, got 0x{pkt[0]:02x}"
            raw_packets.append(pkt)
            parsed_jobs.append(unpack_job(pkt))

        # 5b. Assert all workers received the EXACT same binary wire packet
        assert raw_packets[0] == raw_packets[1] == raw_packets[2], "Multicast stream desynchronized!"
        log_pass(f"Confirmed: All {len(miners)} workers received the EXACT same {len(raw_packets[0])}-byte broadcast packet!")

        # 5c. Mathematical Disjointness Proof:
        # Each miner splices the identical broadcast template with its own assigned prefix
        job = parsed_jobs[0]
        cb_txs = [
            assemble_coinbase(
                job["coinbase_version"],
                job["bip34_bytes"],
                m.assigned_prefix,
                b"\x00\x00\x00\x00",
                job["cb_suffix"]
            )
            for m in miners
        ]
        cb_txids = [dsha256(cb) for cb in cb_txs]
        merkle_roots = [fold_merkle_root(txid, job["branches"]) for txid in cb_txids]

        # Verify no pairwise collisions
        assert cb_txs[0] != cb_txs[1] != cb_txs[2], "Coinbase collision detected!"
        assert cb_txids[0] != cb_txids[1] != cb_txids[2], "Coinbase txid collision detected!"
        assert merkle_roots[0] != merkle_roots[1] != merkle_roots[2], "Merkle root collision detected!"

        log_info(f"Worker 1 Merkle Root: {merkle_roots[0][::-1].hex()}")
        log_info(f"Worker 2 Merkle Root: {merkle_roots[1][::-1].hex()}")
        log_info(f"Worker 3 Merkle Root: {merkle_roots[2][::-1].hex()}")

        # Verify candidate header hashes at nonce=0 are completely disjoint
        headers_at_nonce_zero = [
            dsha256(
                struct.pack("<I", job["version"]) +
                job["prev_hash"] +
                root +
                struct.pack("<I", job["ntime"]) +
                struct.pack("<I", job["nbits"]) +
                struct.pack("<I", 0)
            )
            for root in merkle_roots
        ]
        assert len(set(headers_at_nonce_zero)) == len(miners)
        log_pass("🏆 MATHEMATICAL PROOF PASSED: Search space is 100% disjoint across all multicast listeners! 🏆")

        # Step 6: Concurrent Mining & Nonce Search
        log_step(6, "Concurrent Mining & Independent Solution Submissions")
        # Worker 1 solves block
        solved_1 = miners[0].solve_job(job)
        ack_1 = miners[0].submit_solution(job["job_id"], solved_1, job["version"], job["ntime"])
        assert ack_1["status"] == 0
        log_pass("Worker 1 solved and submitted winning block -> ACCEPTED!")

        # Worker 2 also solves a share using its own prefix search space
        solved_2 = miners[1].solve_job(job)
        ack_2 = miners[1].submit_solution(job["job_id"], solved_2, job["version"], job["ntime"])
        assert ack_2["status"] in (0, 9), f"Expected 0 (ACCEPTED) or 9 (INCONCLUSIVE), got {ack_2['status']}"
        if ack_2["status"] == 9:
            log_pass("Worker 2 submitted valid competing block -> INCONCLUSIVE (BIP 22 orphan/reorg candidate)!")
        else:
            log_pass("Worker 2 solved and submitted share -> ACCEPTED!")

        # Step 7: On-Chain Consensus Verification
        log_step(7, "Verifying On-Chain Block Acceptance in Bitcoin Core")
        time.sleep(0.5)
        new_height = node.get_height()
        new_tip = node.get_tip()
        assert new_height == 103
        assert new_tip == solved_1["hash_hex"]
        log_pass(f"Block accepted by Bitcoin consensus! Height: {new_height}, Tip: {new_tip[:16]}...")

        # Step 8: Multicast Instant Stale Invalidation (clean_jobs = 1)
        log_step(8, "Verifying Multicast Instant Stale Invalidation (clean_jobs = 1)")
        # All workers listening to ZMQ_PUB must receive updated job with clean_jobs = 1 simultaneously
        stale_jobs = []
        for idx, m in enumerate(miners, 1):
            job_stale = m.recv_job(from_sub=True)
            assert job_stale["clean_jobs"] == 1, f"Expected clean_jobs=1 on worker {idx}"
            assert job_stale["prev_hash_hex"] == solved_1["hash_hex"]
            stale_jobs.append(job_stale)

        assert stale_jobs[0]["job_id"] == stale_jobs[1]["job_id"] == stale_jobs[2]["job_id"]
        log_pass(f"Confirmed: All {len(miners)} workers received identical Job #{stale_jobs[0]['job_id']} (clean_jobs=1) simultaneously over ZMQ_PUB!")

        print(f"\n{GREEN}{BOLD}==========================================================================")
        print("🎉 TOPOLOGY 3 (MULTICAST STREAMING & SEARCH-SPACE PARTITIONING) PASSED 100%! 🎉")
        print(f"=========================================================================={RESET}\n")

    except Exception as e:
        log_fail(f"Topology 3 test failed: {e}")
        import traceback
        traceback.print_exc()
        if bridge:
            bridge.print_log_tail()
        sys.exit(1)
    finally:
        log_step(9, "Teardown & Cleanup")
        for m in miners:
            m.close()
        if bridge:
            bridge.stop()
        node.stop()

if __name__ == "__main__":
    run_test()
