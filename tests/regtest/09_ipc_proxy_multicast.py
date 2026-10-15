#!/usr/bin/env python3
"""
Topology 7: Bitcoin Core Native IPC + stratum-zmq-proxy Multicaster
===================================================================
Tests zero-TCP kernel-level IPC communication between Bitcoin Core and the proxy,
paired with downstream multicast/PUB job streaming to the ASIC fleet:
  1. Bitcoin Core runs with native Stratum-ZMQ IPC endpoints ONLY:
     -zmqsubmitsolution=ipc:///path/to/submitsolution.ipc
     -zmqpubminingjob=ipc:///path/to/pubminingjob.ipc
     (Zero TCP mining ports exposed on Bitcoin Core!).
  2. stratum-zmq-proxy connects upstream to Bitcoin Core purely over IPC:
     --upstream-submit=ipc:///path/to/submitsolution.ipc
     --upstream-job=ipc:///path/to/pubminingjob.ipc
  3. stratum-zmq-proxy serves as the downstream multicaster:
     - Control Channel: ZMQ_ROUTER (tcp://0.0.0.0:17555) for registrations and submits.
     - Streaming Channel: ZMQ_PUB (tcp://0.0.0.0:17556) broadcasting 0-copy templates.
  4. Multiple simulated miners connect DEALER to ROUTER and SUB to proxy's PUB stream.
  5. Validates hierarchical prefix allocation and disjoint Merkle roots.
  6. Miners receive candidate block templates streamed directly over downstream PUB.
  7. Miner solves block, submits compact solution (Message 0x04) to proxy over ROUTER.
  8. Proxy verifies share, forwards winning block upstream to Bitcoin Core over IPC.
  9. Bitcoin Core verifies consensus and commits block on-chain at height 102!
"""

import sys
import os
import time
import shutil

# Ensure framework is in path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from framework.constants import (
    ENV_DIR, PROXY_ZMQ_PORT, PROXY_SV1_PORT,
    log_step, log_pass, log_fail, log_info,
    GREEN, BOLD, RESET
)
from framework.btc_node import RegtestNode
from framework.proxy_proc import ProxyDaemon
from framework.miner_sim import SimulatedMiner
from framework.wire_codec import assemble_coinbase, fold_merkle_root, dsha256

def run_test():
    node = RegtestNode()
    proxy = None
    miners = []
    ipc_dir = os.path.join(ENV_DIR, "ipc_test")

    try:
        # Step 1: Clean and Prepare IPC Directory
        log_step(1, "Preparing IPC Environment & Sockets")
        if os.path.exists(ipc_dir):
            shutil.rmtree(ipc_dir)
        os.makedirs(ipc_dir, exist_ok=True)

        ipc_submit = os.path.join(ipc_dir, "submitsolution.ipc")
        ipc_pub = os.path.join(ipc_dir, "pubminingjob.ipc")
        log_pass(f"IPC socket directory ready: {ipc_dir}")

        # Step 2: Initialize Bitcoin Core and Mine 101 Initial Blocks
        log_step(2, "Starting Bitcoin Core to Initialize Chain")
        node.start(clean_data=True)
        payout_addr = node.init_chain(num_blocks=101)
        node.stop()

        # Step 3: Launch Bitcoin Core with Pure IPC Stratum-ZMQ Endpoints
        log_step(3, "Launching Bitcoin Core with Native Stratum-ZMQ over IPC")
        extra_args = [
            f"-zmqsubmitsolution=ipc://{ipc_submit}",
            f"-zmqpubminingjob=ipc://{ipc_pub}",
            "-zmqpubminingjobinterval=5",
            f"-mineraddress={payout_addr}"
        ]
        log_info(f"Restarting bitcoind with IPC: {extra_args}")
        node.start(clean_data=False, extra_args=extra_args)
        time.sleep(1.0)

        # Verify IPC socket files were created on disk by bitcoind/libzmq
        assert os.path.exists(ipc_submit), f"IPC submit socket file {ipc_submit} not created by bitcoind!"
        assert os.path.exists(ipc_pub), f"IPC pub socket file {ipc_pub} not created by bitcoind!"
        log_pass("🏆 Bitcoin Core bound native Stratum-ZMQ endpoints to UNIX domain sockets (IPC)!")

        # Step 4: Launch stratum-zmq-proxy Connected Upstream via IPC
        log_step(4, "Launching stratum-zmq-proxy with Upstream IPC & Downstream Multicast/PUB")
        proxy_pub_port = PROXY_ZMQ_PORT + 1
        proxy = ProxyDaemon(
            upstream_submit=f"ipc://{ipc_submit}",
            upstream_job=f"ipc://{ipc_pub}",
            zmq_port=PROXY_ZMQ_PORT,
            pub_port=proxy_pub_port,
            sv1_port=PROXY_SV1_PORT,
            default_diff=1.0
        )
        proxy.start()
        time.sleep(1.0)
        log_pass("stratum-zmq-proxy running: Upstream connected over IPC, Downstream streaming over PUB!")

        # Step 5: Connect Multiple Downstream Miners to stratum-zmq-proxy
        log_step(5, "Connecting Downstream Miners to Proxy (ROUTER + PUB Stream)")
        for i in range(1, 4):
            m = SimulatedMiner(
                router_port=PROXY_ZMQ_PORT,
                pub_port=proxy_pub_port
            )
            m.connect()
            ack = m.register(identity=f"ipc_mcast_worker_{i:02d}")
            assert ack["status"] == 0, f"Worker {i} registration failed: {ack['status']}"
            assert ack["assigned_prefix_len"] > 0, f"Worker {i} received no prefix"
            miners.append(m)
            log_pass(f"Worker {i} registered with prefix: {ack['assigned_prefix'].hex()} (len: {ack['assigned_prefix_len']})")

        # Step 6: Verify Hierarchical Prefix Allocation
        log_step(6, "Verifying Hierarchical Prefix Delegation Across Workers")
        prefixes = [m.assigned_prefix for m in miners]
        assert len(set(prefixes)) == len(miners), "Prefix collision detected across workers!"
        for idx, pfx in enumerate(prefixes, 1):
            assert pfx.startswith(b"/Stratum-ZMQ/"), f"Worker {idx} prefix does not inherit base tag"
        log_pass("🏆 Hierarchical prefix allocation confirmed! Search spaces are cleanly partitioned.")

        # Step 7: Receive Candidate Block Template from Downstream PUB Multicast
        log_step(7, "Receiving Candidate Block Template from Downstream PUB Stream")
        job = miners[0].recv_job(from_sub=True)
        assert job["job_id"] >= 1
        log_pass(f"Received Job #{job['job_id']} via Multicast/PUB stream: prev_hash={job['prev_hash_hex'][:16]}..., nbits=0x{job['nbits']:08x}")

        # Step 8: Verify Disjoint Merkle Roots Across All Downstream Workers
        log_step(8, "Verifying Disjoint Merkle Roots Across Downstream Workers")
        cb_txs = [
            assemble_coinbase(
                job["coinbase_version"],
                job["bip34_bytes"],
                pfx,
                b"\x00" * 4,
                job["cb_suffix"]
            )
            for pfx in prefixes
        ]
        txids = [dsha256(cb) for cb in cb_txs]
        merkle_roots = [fold_merkle_root(txid, job["branches"]) for txid in txids]
        assert len(set(merkle_roots)) == len(miners), "Merkle root collision across workers!"
        log_pass("Disjoint Merkle roots mathematically confirmed across all proxy downstream sessions!")

        # Step 9: Mine and Solve Block on Worker 1
        log_step(9, "Mining & Solving Candidate Block on Worker 1")
        solved = miners[0].solve_job(job, extra_nonce=b"\x00" * 4, max_nonces=100000)
        assert solved is not None, "Failed to solve block on regtest target"

        # Step 10: Submit Solution to Proxy via DEALER
        log_step(10, "Submitting Compact Solution to Proxy (Forwarded Upstream via IPC)")
        ack = miners[0].submit_solution(job["job_id"], solved, job["version"], job["ntime"])
        assert ack["status"] == 0, f"Share submission rejected with status {ack['status']}"
        log_pass(f"Received Share ACK: status={ack['status']} (winning block accepted by proxy and relayed over IPC!)")

        # Step 11: Verify On-Chain Consensus Acceptance in Bitcoin Core
        log_step(11, "Verifying Consensus Acceptance in Bitcoin Core")
        time.sleep(1.0)
        height = node.get_height()
        tip_hash = node.get_tip()

        log_info(f"Bitcoin Core block height: {height}")
        log_info(f"Bitcoin Core tip hash: {tip_hash}")

        assert height == 102, f"Expected height 102, got {height}"
        assert tip_hash == solved["hash_hex"], f"Expected tip {solved['hash_hex']}, got {tip_hash}"

        log_pass("🏆 TOPOLOGY 7 VERIFIED: Bitcoin Core Native IPC + Proxy Multicast Architecture PASSED! 🏆")

        print("\n" + "=" * 74)
        print(f"{GREEN}{BOLD}🎉 TOPOLOGY 7 (BITCOIND IPC + PROXY MULTICAST) PASSED 100%! 🎉{RESET}")
        print("=" * 74 + "\n")

    except Exception as e:
        log_fail(f"Test failed with error: {e}")
        if proxy:
            proxy.print_log_tail()
        raise
    finally:
        log_step(12, "Teardown & Cleanup")
        for m in miners:
            m.close()
        if proxy:
            proxy.stop()
        node.stop()
        if os.path.exists(ipc_dir):
            shutil.rmtree(ipc_dir, ignore_errors=True)

if __name__ == "__main__":
    run_test()
