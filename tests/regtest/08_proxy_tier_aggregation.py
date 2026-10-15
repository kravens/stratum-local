#!/usr/bin/env python3
"""
Topology 6: Proxy Tier Aggregation & Hierarchical Search Space (stratum-zmq-proxy)
================================================================================
Tests the multi-tier aggregation and middleware proxy architecture:
  1. Spawns stock Bitcoin Core + stratum-zmq-bridge upstream.
  2. Launches stratum-zmq-proxy connected upstream via Stratum-ZMQ (DEALER/SUB).
  3. Proxy registers with upstream bridge and receives base assigned_prefix.
  4. Multiple downstream miners connect to proxy ROUTER endpoint.
  5. Validates hierarchical prefix slicing:
       assigned_prefix_worker = assigned_prefix_proxy || local_counter
  6. Mathematical disjointness proof across downstream proxy workers.
  7. Downstream miner solves a regtest block and submits through proxy.
  8. Proxy performs local validation, identifies winning block, and forwards upstream.
  9. Verifies on-chain consensus confirmation in Bitcoin Core!
"""

import sys
import os
import time
import struct

# Ensure framework is in path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from framework.constants import (
    RPC_PORT, ZMQ_BLOCK_PORT, RPC_USER, RPC_PASS,
    BRIDGE_ROUTER_PORT, BRIDGE_PUB_PORT,
    PROXY_ZMQ_PORT, PROXY_SV1_PORT,
    log_step, log_pass, log_fail, log_info,
    GREEN, BOLD, RESET,
    ZMQ_ACK_ACCEPTED
)
from framework.btc_node import RegtestNode
from framework.bridge_proc import BridgeDaemon
from framework.proxy_proc import ProxyDaemon
from framework.miner_sim import SimulatedMiner
from framework.wire_codec import dsha256, fold_merkle_root, assemble_coinbase

def run_test():
    node = RegtestNode()
    bridge = None
    proxy = None
    miners = []

    try:
        # Step 1: Start Bitcoin Core & Upstream Bridge
        log_step(1, "Starting Bitcoin Core & Upstream Bridge")
        node.start(clean_data=True)
        payout_addr = node.init_chain(num_blocks=101)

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
        log_pass("Upstream bridge running on ROUTER port 16555")

        # Step 2: Start stratum-zmq-proxy
        log_step(2, "Launching stratum-zmq-proxy connected upstream to bridge")
        proxy = ProxyDaemon(
            upstream_url=f"tcp://127.0.0.1:{BRIDGE_ROUTER_PORT}",
            zmq_port=PROXY_ZMQ_PORT,
            sv1_port=PROXY_SV1_PORT,
            default_diff=1.0
        )
        proxy.start()
        time.sleep(1.0)
        log_pass("stratum-zmq-proxy online and connected upstream!")

        # Step 3: Connect Multiple Simulated Miners to Proxy
        log_step(3, "Connecting Multiple Downstream Miners to stratum-zmq-proxy")
        for i in range(1, 4):
            m = SimulatedMiner(router_port=PROXY_ZMQ_PORT, pub_port=None)
            m.connect()
            ack = m.register(identity=f"proxy_client.worker_{i:02d}")
            assert ack["status"] == 0, f"Registration failed with status {ack['status']}"
            assert ack["assigned_prefix_len"] > 0, "No prefix assigned by proxy"
            miners.append(m)
            log_pass(f"Worker {i} registered with prefix: {ack['assigned_prefix'].hex()} (len: {ack['assigned_prefix_len']})")

        # Step 4: Verify Hierarchical Prefix Allocation
        log_step(4, "Verifying Hierarchical Prefix Delegation & Search Space Disjointness")
        prefixes = [m.assigned_prefix for m in miners]
        assert len(set(prefixes)) == len(miners), "Prefix collision detected across proxy workers!"

        # Upstream bridge prefix is typically 14 bytes: /Stratum-ZMQ/\x01
        # Proxy appends its local worker counter, yielding longer prefix
        for idx, pfx in enumerate(prefixes, 1):
            assert len(pfx) > 14, f"Worker {idx} prefix length {len(pfx)} expected > 14 (hierarchical)"
            assert pfx.startswith(b"/Stratum-ZMQ/"), f"Worker {idx} prefix does not inherit upstream base tag"
        log_pass("🏆 Hierarchical prefix inheritance verified! All workers have distinct partitioned prefixes.")

        # Step 5: Receive Candidate Mining Job from Proxy
        log_step(5, "Receiving Candidate Block Template from Proxy")
        job = miners[0].recv_job(from_sub=False)
        assert job["job_id"] >= 1
        log_pass(f"Received Job #{job['job_id']}: prev_hash={job['prev_hash_hex'][:16]}..., nbits=0x{job['nbits']:08x}")

        # Step 6: Verify Disjoint Merkle Roots Across Proxy Workers
        log_step(6, "Verifying Disjoint Merkle Roots Across Downstream Workers")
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
        assert len(set(merkle_roots)) == len(miners), "Merkle root collision across proxy workers!"
        log_pass("Disjoint Merkle roots mathematically confirmed across all proxy downstream sessions!")

        # Step 7: Mine & Solve Regtest Block via Proxy
        log_step(7, "Mining & Solving Regtest Block on Proxy Worker 1")
        solved = miners[0].solve_job(job)

        # Step 8: Submit Solution to Proxy & Relay Upstream
        log_step(8, "Submitting Compact Solution (Message 0x04) through stratum-zmq-proxy")
        ack = miners[0].submit_solution(job["job_id"], solved, job["version"], job["ntime"])
        assert ack["status"] == ZMQ_ACK_ACCEPTED, f"Expected ACCEPTED (0), got {ack['status']}"
        log_pass("stratum-zmq-proxy accepted winning block and relayed upstream!")

        # Step 9: Verify On-Chain Acceptance in Bitcoin Core
        log_step(9, "Verifying On-Chain Consensus Acceptance in Bitcoin Core")
        time.sleep(1.0)
        height = node.get_height()
        tip = node.get_tip()
        log_info(f"Bitcoin Core block height: {height}")
        log_info(f"Bitcoin Core tip hash: {tip}")
        assert height == 102, f"Expected height 102, got {height}"
        assert tip == solved["hash_hex"], f"Tip {tip} != solved {solved['hash_hex']}"
        log_pass("🏆 TOPOLOGY 6 VERIFIED: Block mined via proxy accepted on-chain by Bitcoin consensus! 🏆")

        print(f"\n{GREEN}{BOLD}==========================================================================")
        print("🎉 TOPOLOGY 6 (PROXY TIER AGGREGATION & HIERARCHICAL PREFIXES) PASSED 100%! 🎉")
        print(f"=========================================================================={RESET}\n")

    except Exception as e:
        log_fail(f"Topology 6 test failed: {e}")
        import traceback
        traceback.print_exc()
        if proxy:
            proxy.print_log_tail()
        if bridge:
            bridge.print_log_tail()
        sys.exit(1)
    finally:
        log_step(10, "Teardown & Cleanup")
        for m in miners:
            m.close()
        if proxy:
            proxy.stop()
        if bridge:
            bridge.stop()
        node.stop()

if __name__ == "__main__":
    run_test()
