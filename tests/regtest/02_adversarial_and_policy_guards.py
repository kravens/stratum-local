#!/usr/bin/env python3
"""
Test 02: Adversarial Security & Policy Guards (Stratum Local)
============================================================
Tests protocol defenses, consensus pre-validation, and policy boundaries:
  1. Concurrent Miners & Non-Overlapping Extranonce Prefix Allocation.
  2. ScriptSig Length Ceiling Guard (> 100 bytes -> REJECTED / scriptsig-too-long).
  3. BIP 323 Version Mask Violation Guard (Disallowed bits -> REJECTED / invalid-version-mask).
  4. nTime Rollback & Future Drift Guards (REJECTED / time-too-old, time-too-new).
  5. Script {0} Prohibition Guard (Empty scriptPubKey -> REJECTED / script0-prohibited).
  6. Reward Overclaim Guard (payoutOutputs > unallocatedRewardSats -> REJECTED / reward-overclaim).
  7. Baseline PoW Difficulty Guard (hash > target -> REJECTED / low-difficulty).
  8. Stale Job Invalidation (Expired/unknown jobId -> STALE / stale-job).
  9. BIP 323 version rolling Valid Solution Relay (On-chain block verification).
 10. Autonomous Miner Custom Payout Output Verification (Subsidy mined on-chain).
"""

import sys
import os
import time
import struct

# Ensure framework is in path
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from framework.constants import (
    RPC_PORT, TCP_PORT, RPC_USER, RPC_PASS,
    log_step, log_pass, log_fail, log_info,
    GREEN, BOLD, RESET
)
from framework.btc_node import RegtestNode
from framework.sl_server_proc import SlServerProcess
from framework.tcp_client import (
    StratumLocalTcpClient, dsha256, fold_merkle_root,
    target_from_nbits, write_compact_size, assemble_legacy_coinbase,
    build_p2wpkh_payout
)

# Stratum Local ShareStatus Enums (proto/stratum.capnp)
SHARE_STATUS_ACCEPTED = 0
SHARE_STATUS_STALE = 1
SHARE_STATUS_REJECTED = 2

def run_test():
    node = RegtestNode()
    daemon = None
    miner_a = None
    miner_b = None

    try:
        # Step 1: Start Bitcoin Core and sl-server
        log_step(1, "Starting Bitcoin Core with Multiprocess IPC")
        ipc_sock = os.path.join(node.data_dir, "mining.sock")
        node.start(clean_data=True, ipc_sock=ipc_sock)
        node.init_chain(num_blocks=101)
        log_pass("Bitcoin Core online at mature block height 101")

        log_step(2, "Launching sl-server Server")
        daemon = SlServerProcess(ipc_sock=ipc_sock, tcp_port=TCP_PORT)
        daemon.start()
        log_pass(f"sl-server listening on Direct Framed TCP port {TCP_PORT}")

        # Step 2: Concurrent Miners & Prefix Allocation
        log_step(3, "Registering Concurrent Miners (Session Extranonce Allocation)")
        miner_a = StratumLocalTcpClient(port=TCP_PORT)
        miner_a.connect()
        ack_a = miner_a.register(user_identity="worker_A", vendor="Bitaxe Ultra")
        assert ack_a["status"] == 0
        assert len(ack_a["sessionExtranonce"]) > 0

        miner_b = StratumLocalTcpClient(port=TCP_PORT)
        miner_b.connect()
        ack_b = miner_b.register(user_identity="worker_B", vendor="Bitaxe Supra")
        assert ack_b["status"] == 0
        assert len(ack_b["sessionExtranonce"]) > 0

        assert ack_a["sessionExtranonce"] != ack_b["sessionExtranonce"], "sessionExtranonce must not collide!"
        log_pass(f"Assigned non-overlapping sessionExtranonce prefixes: Worker A={ack_a['sessionExtranonce'].hex()}, Worker B={ack_b['sessionExtranonce'].hex()}")

        job1 = miner_a.recv_job()
        miner_b.recv_job() # drain initial job on miner B
        log_pass(f"Received initial candidate template: jobId={job1['jobId']}, height={job1['height']}")

        # Step 3: Adversarial Test 1 - Graffiti / ScriptSig Length Ceiling (> graffitiBudget / 100 bytes)
        log_step(4, "Adversarial Test 1: ScriptSig / Graffiti Budget Ceiling (> 100 bytes)")
        oversized_graffiti = b"\xaa" * 105
        ack_ss = miner_a.submit_share(
            share_id=1,
            job_id=job1["jobId"],
            nonce=0x1234,
            ntime=job1["minNtime"],
            version=job1["version"],
            graffiti=oversized_graffiti
        )
        assert ack_ss["status"] == SHARE_STATUS_REJECTED, f"Expected REJECTED (2), got {ack_ss['status']}"
        assert ack_ss["reason"] in ("scriptsig-too-long", "graffiti-budget-exceeded")
        log_pass("Verified policy guard: Oversized graffiti/scriptSig rejected with REJECTED (graffiti-budget-exceeded / scriptsig-too-long)!")

        # Step 4: Adversarial Test 2 - BIP 323 Version Mask Violation
        log_step(5, "Adversarial Test 2: BIP 323 Version Mask Violation Guard")
        illegal_version = job1["version"] ^ 0x20000000  # altering bits outside 0x1fffffe0 mask
        ack_ver = miner_a.submit_share(
            share_id=2,
            job_id=job1["jobId"],
            nonce=0x1234,
            ntime=job1["minNtime"],
            version=illegal_version,
        )
        assert ack_ver["status"] == SHARE_STATUS_REJECTED, f"Expected REJECTED (2), got {ack_ver['status']}"
        assert ack_ver["reason"] == "invalid-version-mask"
        log_pass("Verified policy guard: Version roll exceeding mask rejected with REJECTED (invalid-version-mask)!")

        # Step 5: Adversarial Test 3 - nTime Bounds Guards (Past & Future)
        log_step(6, "Adversarial Test 3: nTime Bounds Guards (Past & Future Drift)")
        old_time = job1["minNtime"] - 100
        ack_old = miner_a.submit_share(
            share_id=3,
            job_id=job1["jobId"],
            nonce=0x1234,
            ntime=old_time,
            version=job1["version"],
        )
        assert ack_old["status"] == SHARE_STATUS_REJECTED, f"Expected REJECTED (2), got {ack_old['status']}"
        assert ack_old["reason"] == "time-too-old"
        log_pass("Verified policy guard: Timestamp older than minNtime rejected with REJECTED (time-too-old)!")

        future_time = int(time.time()) + 8000  # > 7200s forward drift
        ack_future = miner_a.submit_share(
            share_id=4,
            job_id=job1["jobId"],
            nonce=0x1234,
            ntime=future_time,
            version=job1["version"],
        )
        assert ack_future["status"] == SHARE_STATUS_REJECTED, f"Expected REJECTED (2), got {ack_future['status']}"
        assert ack_future["reason"] == "time-too-new"
        log_pass("Verified policy guard: Timestamp exceeding 7200s future skew rejected with REJECTED (time-too-new)!")

        # Step 6: Adversarial Test 4 - Script {0} Prohibition Guard
        log_step(7, "Adversarial Test 4: Script {0} Prohibition Guard (Empty scriptPubKey)")
        empty_spk_out = bytearray()
        empty_spk_out += struct.pack("<Q", 100000000) # 1 BTC
        empty_spk_out += write_compact_size(0)         # 0-length scriptPubKey!
        ack_s0 = miner_a.submit_share(
            share_id=5,
            job_id=job1["jobId"],
            nonce=0x1234,
            ntime=job1["minNtime"],
            version=job1["version"],
            payout_outputs=[bytes(empty_spk_out)]
        )
        assert ack_s0["status"] == SHARE_STATUS_REJECTED, f"Expected REJECTED (2), got {ack_s0['status']}"
        assert ack_s0["reason"] == "script0-prohibited"
        log_pass("Verified policy guard: Empty scriptPubKey rejected with REJECTED (script0-prohibited)!")

        # Step 7: Adversarial Test 5 - Reward Overclaim Guard
        log_step(8, "Adversarial Test 5: Reward Overclaim Guard")
        overclaim_val = job1["unallocatedSats"] + 5000000000 # claiming extra 50 BTC!
        overclaim_spk = b"\x00\x14" + (b"\x11" * 20)
        overclaim_out = bytearray()
        overclaim_out += struct.pack("<Q", overclaim_val)
        overclaim_out += write_compact_size(len(overclaim_spk))
        overclaim_out += overclaim_spk
        ack_over = miner_a.submit_share(
            share_id=6,
            job_id=job1["jobId"],
            nonce=0x1234,
            ntime=job1["minNtime"],
            version=job1["version"],
            payout_outputs=[bytes(overclaim_out)]
        )
        assert ack_over["status"] == SHARE_STATUS_REJECTED, f"Expected REJECTED (2), got {ack_over['status']}"
        assert ack_over["reason"] == "reward-overclaim"
        log_pass("Verified policy guard: Payout exceeding unallocatedSats rejected with REJECTED (reward-overclaim)!")

        # Step 7b: Adversarial Test 5b - Default Unallocated Funds Guard (underclaim prohibited by default)
        log_step(8, "Adversarial Test 5b: Default Unallocated Funds Guard")
        # 1. Test empty payout outputs when unallocatedSats > 0
        ack_unalloc = miner_a.submit_share(
            share_id=60,
            job_id=job1["jobId"],
            nonce=0x1234,
            ntime=job1["minNtime"],
            version=job1["version"],
            payout_outputs=[] # 0 sats claimed out of 50 BTC!
        )
        assert ack_unalloc["status"] == SHARE_STATUS_REJECTED, f"Expected REJECTED (2), got {ack_unalloc['status']}"
        assert "unallocated-funds-prohibited" in ack_unalloc["reason"], f"Expected unallocated-funds-prohibited, got: {ack_unalloc['reason']}"
        log_pass("Verified default guard: Share leaving unallocated funds rejected with unallocated-funds-prohibited!")

        # 2. Test partial underclaim (claiming less than available)
        underclaim_val = job1["unallocatedSats"] - 1000
        underclaim_spk = b"\x00\x14" + (b"\x11" * 20)
        underclaim_out = bytearray()
        underclaim_out += struct.pack("<Q", underclaim_val)
        underclaim_out += write_compact_size(len(underclaim_spk))
        underclaim_out += underclaim_spk
        ack_under = miner_a.submit_share(
            share_id=61,
            job_id=job1["jobId"],
            nonce=0x1234,
            ntime=job1["minNtime"],
            version=job1["version"],
            payout_outputs=[bytes(underclaim_out)]
        )
        assert ack_under["status"] == SHARE_STATUS_REJECTED, f"Expected REJECTED (2), got {ack_under['status']}"
        assert "unallocated-funds-prohibited" in ack_under["reason"], f"Expected unallocated-funds-prohibited, got: {ack_under['reason']}"
        log_pass("Verified default guard: Partial reward underclaim rejected with unallocated-funds-prohibited!")

        # Step 8: Adversarial Test 6 - Baseline Low Difficulty Guard
        log_step(9, "Adversarial Test 6: Baseline Low Difficulty Guard")
        net_target_int = target_from_nbits(job1["nbits"])
        legacy_cb_test = assemble_legacy_coinbase(
            job1["scriptSigHead"],
            job1["scriptSigTail"],
            miner_a.session_extranonce + b"\x00\x00\x00\x00",
            job1.get("templateGraffiti", b""),
            b"",
            [build_p2wpkh_payout(job1["unallocatedSats"])],
            job1["templateVouts"],
            template_vout_count=job1["templateVoutCount"],
            coinbase_version=job1.get("coinbaseVersion", 2),
            coinbase_sequence=job1.get("coinbaseSequence", 0xffffffff),
            coinbase_lock_time=job1.get("coinbaseLockTime", 0)
        )
        mr_test = fold_merkle_root(dsha256(legacy_cb_test), job1["merklePath"])
        bad_nonce = None
        for n in range(1000):
            hdr = (
                struct.pack("<I", job1["version"]) +
                job1["prevHash"] +
                mr_test +
                struct.pack("<I", job1["minNtime"]) +
                struct.pack("<I", job1["nbits"]) +
                struct.pack("<I", n)
            )
            if int.from_bytes(dsha256(hdr), "little") > net_target_int:
                bad_nonce = n
                break
        assert bad_nonce is not None, "Failed to find sub-target nonce"

        ack_diff = miner_a.submit_share(
            share_id=7,
            job_id=job1["jobId"],
            nonce=bad_nonce,
            ntime=job1["minNtime"],
            version=job1["version"],
            miner_extranonce=miner_a.session_extranonce + b"\x00\x00\x00\x00",
            local_counter=1
        )
        assert ack_diff["status"] == SHARE_STATUS_REJECTED, f"Expected REJECTED (2), got {ack_diff['status']}"
        assert ack_diff["reason"] in ("low-difficulty", "pow-failure")
        log_pass("Verified policy guard: Sub-target share rejected with REJECTED (low-difficulty)!")

        # Step 9: Adversarial Test 7 - Stale Job Invalidation
        log_step(10, "Adversarial Test 7: Stale Job Invalidation Guard")
        ack_stale = miner_a.submit_share(
            share_id=8,
            job_id=999999, # non-existent / expired job ID
            nonce=0x1234,
            ntime=job1["minNtime"],
            version=job1["version"],
        )
        assert ack_stale["status"] == SHARE_STATUS_STALE, f"Expected STALE (1), got {ack_stale['status']}"
        assert ack_stale["reason"] in ("stale-job", "stale-prevhash")
        log_pass("Verified policy guard: Submission against expired/unknown job rejected with STALE!")

        # Step 10: Positive Test - Legitimate BIP 323 Version Roll & Mining Block On-Chain
        log_step(11, "Positive Test 1: BIP 323 version rolling Version Roll Accepted On-Chain")
        legal_roll_version = job1["version"] ^ (job1["versionRollingMask"] & 0x00002000)
        assert legal_roll_version != job1["version"], "Must alter version within permitted mask"

        log_info("Solving candidate block with rolled version bits for global network target...")
        nonce, h_hash, _ = miner_a.solve_job(
            job1,
            local_counter=2,
            version=legal_roll_version,
            use_network_target=True
        )
        log_info(f"Found winning nonce: 0x{nonce:08x} (hash: {h_hash[::-1].hex()})")

        ack_win = miner_a.submit_share(
            share_id=9,
            job_id=job1["jobId"],
            nonce=nonce,
            ntime=job1["minNtime"],
            version=legal_roll_version,
            local_counter=2
        )
        assert ack_win["status"] == SHARE_STATUS_ACCEPTED, f"Expected ACCEPTED (0), got {ack_win['status']}"
        assert ack_win["reason"] == "", f"Expected empty reason string on accepted, got {ack_win['reason']}"
        assert ack_win["blockFound"] is True, f"Expected blockFound=True, got {ack_win['blockFound']}"
        log_pass("Companion daemon accepted winning share and relayed solution to Bitcoin Core!")

        time.sleep(0.5)
        new_height = node.get_height()
        assert new_height == 102, f"Expected blockchain height 102, got {new_height}"
        tip_hash = node.get_tip()
        block_info = node.rpc("getblock", [tip_hash, 1])
        assert block_info["version"] == legal_roll_version, f"Expected header version 0x{legal_roll_version:08x}, got 0x{block_info['version']:08x}"
        log_pass(f"Verified block connected on-chain at height 102 with rolled version 0x{block_info['version']:08x}!")

        # Receive new template after block 102
        job2 = miner_a.recv_job()
        assert job2["jobId"] > job1["jobId"]
        assert job2["height"] == 103
        log_pass(f"Received clean template for new tip: jobId={job2['jobId']}, height={job2['height']}")

        # Step 11: Positive Test 2 - Autonomous Custom Payout Output Verified On-Chain
        log_step(12, "Positive Test 2: Autonomous Miner Custom Payout Output Verification")
        # Construct custom P2WPKH output for miner's own address
        miner_addr = node.rpc("getnewaddress")
        miner_addr_info = node.rpc("getaddressinfo", [miner_addr])
        witness_prog = bytes.fromhex(miner_addr_info["witness_program"])
        p2wpkh_spk = b"\x00\x14" + witness_prog

        custom_payout = bytearray()
        custom_payout += struct.pack("<Q", job2["unallocatedSats"])
        custom_payout += write_compact_size(len(p2wpkh_spk))
        custom_payout += p2wpkh_spk
        payout_outputs = [bytes(custom_payout)]

        log_info(f"Solving candidate block with custom payout to {miner_addr} ({job2['unallocatedSats']} sats)...")
        auto_nonce, auto_hash, _ = miner_a.solve_job(
            job2,
            local_counter=3,
            payout_outputs=payout_outputs,
            use_network_target=True
        )
        log_info(f"Found winning nonce: 0x{auto_nonce:08x} (hash: {auto_hash[::-1].hex()})")

        ack_auto = miner_a.submit_share(
            share_id=10,
            job_id=job2["jobId"],
            nonce=auto_nonce,
            ntime=job2["minNtime"],
            version=job2["version"],
            local_counter=3,
            payout_outputs=payout_outputs
        )
        assert ack_auto["status"] == SHARE_STATUS_ACCEPTED, f"Expected ACCEPTED (0), got {ack_auto['status']}"
        assert ack_auto["reason"] == "", f"Expected empty reason string on accepted, got {ack_auto['reason']}"
        assert ack_auto["blockFound"] is True, f"Expected blockFound=True, got {ack_auto['blockFound']}"
        log_pass("Companion daemon pre-validated custom coinbase via checkBlock and relayed winning solution!")

        time.sleep(0.5)
        height_103 = node.get_height()
        assert height_103 == 103, f"Expected blockchain height 103, got {height_103}"
        tip_103 = node.get_tip()
        block_103 = node.rpc("getblock", [tip_103, 2])
        coinbase_tx = block_103["tx"][0]
        # Verify custom payout address received the block reward
        received_reward = False
        for vout in coinbase_tx["vout"]:
            if vout.get("scriptPubKey", {}).get("address") == miner_addr:
                received_reward = True
                assert int(vout["value"] * 100000000) == job2["unallocatedSats"]
                break
        assert received_reward is True, f"Miner address {miner_addr} not found in coinbase outputs!"
        log_pass(f"Verified on-chain: Miner address {miner_addr} received full block reward ({job2['unallocatedSats']} sats)!")

        # Step 12: Positive Test 3 - Flag Override (--allow-unallocated) Permits Incomplete Payout
        log_step(13, "Positive Test 3: Flag Override (--allow-unallocated)")
        log_info("Launching second daemon with --allow-unallocated override flag...")
        daemon_opt = SlServerProcess(ipc_sock=ipc_sock, tcp_port=TCP_PORT + 1, extra_args=["--allow-unallocated"])
        daemon_opt.start()
        try:
            miner_opt = StratumLocalTcpClient(port=TCP_PORT + 1)
            miner_opt.connect()
            miner_opt.register(user_identity="opt_worker")
            job_opt = miner_opt.recv_job()
            nonce_opt, _, _ = miner_opt.solve_job(
                job_opt,
                local_counter=1,
                payout_outputs=[],
                use_network_target=True
            )
            ack_opt = miner_opt.submit_share(
                share_id=1,
                job_id=job_opt["jobId"],
                nonce=nonce_opt,
                ntime=job_opt["minNtime"],
                version=job_opt["version"],
                local_counter=1,
                payout_outputs=[]
            )
            assert ack_opt["status"] == SHARE_STATUS_ACCEPTED, f"Expected ACCEPTED (0) with --allow-unallocated, got {ack_opt['status']} ({ack_opt['reason']})"
            assert ack_opt["reason"] == "", f"Expected empty reason string on accepted, got {ack_opt['reason']}"
            log_pass("Verified flag override: --allow-unallocated permits shares with unallocated funds!")
        finally:
            daemon_opt.stop()

        # Step 14: Server Graffiti Budget Enforcement & Exact Boundary Testing
        log_step(14, "Server Graffiti ScriptSig Budget Enforcement & Boundary Testing")
        graffiti_text = "/StratumLocal:Farm42/"
        graffiti_bytes = graffiti_text.encode("utf-8")
        log_info(f"Launching daemon with --graffiti={graffiti_text} ({len(graffiti_bytes)} bytes)...")
        daemon_graf = SlServerProcess(
            ipc_sock=ipc_sock,
            tcp_port=TCP_PORT + 2,
            extra_args=[f"--graffiti={graffiti_text}"]
        )
        daemon_graf.start()
        try:
            miner_graf = StratumLocalTcpClient(port=TCP_PORT + 2)
            miner_graf.connect()
            miner_graf.register(user_identity="graf_worker")

            job_graf = miner_graf.recv_job()
            head = job_graf["scriptSigHead"]
            tmpl_graf = job_graf["templateGraffiti"]
            tail = job_graf["scriptSigTail"]
            budget = job_graf["graffitiBudget"]
            assert tmpl_graf.endswith(graffiti_bytes), f"templateGraffiti {tmpl_graf} does not end with graffiti {graffiti_bytes}"
            log_pass(f"Verified server appended graffiti ({len(graffiti_bytes)} bytes) into templateGraffiti: {tmpl_graf.hex()} (graffitiBudget={budget})")

            # 14a. Adversarial: exceed graffitiBudget by 1 byte -> REJECTED (graffiti-budget-exceeded)
            over_graffiti = b"\xee" * (budget + 1)
            ack_over = miner_graf.submit_share(
                share_id=1,
                job_id=job_graf["jobId"],
                nonce=0x1234,
                ntime=job_graf["minNtime"],
                version=job_graf["version"],
                graffiti=over_graffiti,
                payout_outputs=[build_p2wpkh_payout(job_graf["unallocatedSats"])]
            )
            assert ack_over["status"] == SHARE_STATUS_REJECTED, f"Expected REJECTED for budget+1, got {ack_over}"
            assert ack_over["reason"] == "graffiti-budget-exceeded"
            log_pass(f"Verified guard: Submitting {len(over_graffiti)} bytes (graffitiBudget + 1) rejected with REJECTED (graffiti-budget-exceeded)!")

            # 14b. Exact boundary: exactly budget bytes -> ACCEPTED (total scriptSig <= 100 bytes)
            exact_graffiti = b"\xdd" * budget
            assert len(head) + 4 + len(tmpl_graf) + len(exact_graffiti) + len(tail) <= 100
            nonce_exact, _, _ = miner_graf.solve_job(
                job_graf,
                local_counter=1,
                graffiti=exact_graffiti,
                payout_outputs=[build_p2wpkh_payout(job_graf["unallocatedSats"])],
                use_network_target=True
            )
            ack_exact = miner_graf.submit_share(
                share_id=2,
                job_id=job_graf["jobId"],
                nonce=nonce_exact,
                ntime=job_graf["minNtime"],
                version=job_graf["version"],
                local_counter=1,
                graffiti=exact_graffiti,
                payout_outputs=[build_p2wpkh_payout(job_graf["unallocatedSats"])]
            )
            assert ack_exact["status"] == SHARE_STATUS_ACCEPTED, f"Expected ACCEPTED at exact boundary, got {ack_exact}"
            assert ack_exact["reason"] == "", f"Expected empty reason string on accepted, got {ack_exact['reason']}"
            assert ack_exact["blockFound"] is True
            log_pass(f"Verified boundary: Submitting {len(exact_graffiti)} bytes (exact graffitiBudget) ACCEPTED!")

            # Verify mined block on Bitcoin Core contains server graffiti on-chain!
            time.sleep(0.5)
            tip_hash = node.get_tip()
            block_data = node.rpc("getblock", [tip_hash, 2])
            coinbase_tx = block_data["tx"][0]
            coinbase_vin_script = coinbase_tx["vin"][0]["coinbase"]
            assert graffiti_bytes.hex() in coinbase_vin_script, f"Graffiti {graffiti_bytes} not found in on-chain coinbase {coinbase_vin_script}"
            log_pass(f"Verified on-chain: Block coinbase scriptSig confirmed containing server graffiti: {coinbase_vin_script}")
        finally:
            daemon_graf.stop()

        print(f"\n{GREEN}{BOLD}==========================================================================")
        print("🎉 SCENARIO 2 (ADVERSARIAL SECURITY & POLICY GUARDS) PASSED 100%! 🎉")
        print(f"=========================================================================={RESET}\n")

    except Exception as e:
        log_fail(f"Adversarial test failed: {e}")
        import traceback
        traceback.print_exc()
        if daemon:
            daemon.print_log_tail()
        sys.exit(1)
    finally:
        log_step(13, "Teardown & Cleanup")
        if miner_a:
            miner_a.close()
        if miner_b:
            miner_b.close()
        if daemon:
            daemon.stop()
        node.stop()

if __name__ == "__main__":
    run_test()
