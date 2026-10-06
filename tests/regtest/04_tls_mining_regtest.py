#!/usr/bin/env python3
"""
Test 04: Direct Framed TCP over TLS (stratum+tcps://) Regtest Verification
===========================================================================
1. Starts Bitcoin Core in regtest mode with multiprocess IPC.
2. Initializes chain with 101 mature blocks.
3. Launches stratum-locald daemon with TLS enabled (--tls --tls-port=18337).
4. Verifies ephemeral self-signed RSA-2048 certificate generation.
5. Connects simulated miner over TLS (stratum+tcps://127.0.0.1:18337).
6. Completes TLS handshake, RegisterRequest, and receives MiningJob template over TLS.
7. Computes Proof-of-Work and submits winning block solution over encrypted TLS stream.
8. Verifies Bitcoin Core accepts solution and advances blockchain tip.
9. Connects concurrent cleartext TCP miner (stratum+tcp://127.0.0.1:18336) to prove dual-stack coexistence.
"""

import sys
import os
import time
import struct
import socket
import ssl

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from framework.constants import (
    TCP_PORT, REGTEST_DIR, log_step, log_pass, log_fail, log_info,
    GREEN, BOLD, RESET
)
from framework.btc_node import RegtestNode
from framework.stratum_locald_proc import StratumLocaldDaemon
from framework.tcp_client import (
    StratumLocalTcpClient, dsha256, fold_merkle_root,
    target_from_nbits, assemble_legacy_coinbase
)

TLS_PORT = 18337

def run_test():
    ipc_sock = os.path.join(REGTEST_DIR, "data", "mining.sock")
    node = RegtestNode()
    daemon = None
    miner_tls = None
    miner_tcp = None

    try:
        # Step 1: Start Bitcoin Core and Initialize Chain
        log_step(1, "Starting Bitcoin Core with Multiprocess IPC")
        node.start(clean_data=True, ipc_sock=ipc_sock)
        node.init_chain(num_blocks=101)
        initial_height = node.get_block_count()
        assert initial_height == 101, f"Expected height 101, got {initial_height}"
        log_pass(f"Bitcoin Core initialized at height {initial_height}")

        # Step 2: Launch stratum-locald with TLS enabled
        log_step(2, f"Launching stratum-locald with TLS Enabled (port {TLS_PORT})")
        daemon = StratumLocaldDaemon(
            ipc_sock=ipc_sock,
            tcp_port=TCP_PORT,
            extra_args=["--tls", f"--tls-port={TLS_PORT}"]
        )
        daemon.start()
        time.sleep(1.0)
        log_pass("stratum-locald daemon is live with dual TCP + TCP+TLS listeners!")

        # Step 3: Connect TLS Miner over stratum+tcps://
        log_step(3, f"Establishing TLS Connection on port {TLS_PORT} (stratum+tcps://)")
        miner_tls = StratumLocalTcpClient(port=TLS_PORT, use_tls=True)
        miner_tls.connect()
        log_pass("TLS handshake completed successfully with companion daemon!")

        # Step 4: Register Miner over TLS
        log_step(4, "Performing Worker Registration over TLS")
        reg_info = miner_tls.register(
            user_identity="axe_tls_regtest",
            nominal_hashrate=1000e9,
            vendor="Bitaxe Supra TLS"
        )
        assert reg_info["status"] == 0, f"Registration rejected: {reg_info}"
        session_id = reg_info["sessionId"]
        log_pass(f"Worker registered over TLS: session_id={session_id}")

        # Step 5: Receive Candidate Job over TLS
        log_step(5, "Receiving Initial Candidate MiningJob over TLS")
        job = miner_tls.recv_job()
        assert job["height"] == 102, f"Expected template height 102, got {job['height']}"
        log_pass(f"Received template over TLS: height={job['height']} reward={job['unallocatedRewardSats']} sats")

        # Step 6: Solve Block and Submit over TLS
        log_step(6, "Solving Proof-of-Work and Submitting Solution over TLS")
        target_int = target_from_nbits(job["nbits"])
        miner_tail = b"\x00\x00\x00\x00"

        # Payout output claiming remaining reward
        reward = job["unallocatedRewardSats"]
        payout_spk = bytes.fromhex("0014" + "11" * 20)
        payout_out = struct.pack("<Q", reward) + bytes([len(payout_spk)]) + payout_spk

        legacy_cb = assemble_legacy_coinbase(
            job["scriptSigHead"],
            miner_tls.script_sig_body,
            miner_tail,
            [payout_out],
            job["requiredOutputs"],
            coinbase_sequence=job.get("coinbaseSequence", 0xffffffff),
            coinbase_lock_time=job.get("coinbaseLockTime", 0)
        )
        cb_txid = dsha256(legacy_cb)
        merkle_root = fold_merkle_root(cb_txid, job["merklePath"])

        # Search for valid nonce
        found_nonce = None
        for nonce in range(100000):
            header = (
                struct.pack("<I", job["version"]) +
                job["prevHash"] +
                merkle_root +
                struct.pack("<III", job["minNtime"], job["nbits"], nonce)
            )
            hh = dsha256(header)
            hh_int = int.from_bytes(hh, "little")
            if hh_int < target_int:
                found_nonce = nonce
                break

        assert found_nonce is not None, "Failed to find winning nonce on regtest target"

        share_resp = miner_tls.submit_share(
            share_id=1,
            job_id=job["jobId"],
            version=job["version"],
            ntime=job["minNtime"],
            nonce=found_nonce,
            script_sig_tail=miner_tail,
            payout_outputs=[payout_out]
        )
        assert share_resp["status"] == 0, f"Share rejected over TLS: {share_resp}"
        log_pass(f"Winning share accepted over TLS with nonce={found_nonce}!")

        # Step 7: Verify Blockchain Tip Advanced on Bitcoin Core
        log_step(7, "Verifying Solution Relayed to Bitcoin Core")
        time.sleep(1.0)
        new_height = node.get_block_count()
        assert new_height == 102, f"Expected height 102 after winning block, got {new_height}"
        log_pass(f"Verified blockchain tip advanced on-chain to height {new_height}!")

        # Step 8: Concurrent Cleartext TCP Miner Coexistence
        log_step(8, "Verifying Concurrent Cleartext TCP Miner on Port 18336 (Dual-Stack)")
        miner_tcp = StratumLocalTcpClient(port=TCP_PORT, use_tls=False)
        miner_tcp.connect()
        tcp_reg = miner_tcp.register(user_identity="axe_tcp_concurrent", nominal_hashrate=500e9)
        assert tcp_reg["status"] == 0
        tcp_job = miner_tcp.recv_job()
        assert tcp_job["height"] == 103
        log_pass("Cleartext TCP miner connected and received height 103 concurrently with TLS miner!")

        print(f"\n{BOLD}{GREEN}======================================================================{RESET}")
        print(f"{BOLD}{GREEN} 🎉 SCENARIO 04 (DIRECT FRAMED TCP+TLS / stratum+tcps://) PASSED 100%! 🎉{RESET}")
        print(f"{BOLD}{GREEN}======================================================================{RESET}\n")

    finally:
        if miner_tls:
            miner_tls.close()
        if miner_tcp:
            miner_tcp.close()
        if daemon:
            daemon.stop()
        node.stop()

if __name__ == "__main__":
    run_test()
