#!/usr/bin/env python3
"""
Test 10: Router Off-Chain Job Guard Regtest Verification
========================================================
Verifies sl-router's off-chain job guard end-to-end with real daemon binaries:

Part 1 (Mixed-chain SV1 FPPS failover and recovery):
  StratumLocalTcpClient -> sl-router -> [sl-sv1-upstream (primary), sl-sv1-upstream (backup)]
                                              |                          |
                                      Mock SV1 FPPS pool         Mock SV1 BTC pool
  1. Both pools start on Bitcoin-scale nBits (0x17034219). Client receives primary's job.
  2. Primary switches to a low-difficulty altcoin job (0x1b0404cb).
     Verify sl-router drops the altcoin job, keeps primary connected, and fails over
     to backup's Bitcoin job immediately.
  3. Primary resumes Bitcoin jobs (0x17034219).
     Verify sl-router automatically switches back to primary.

Part 2 (Regtest non-interference):
  sl-miner-sim -> sl-router (chain-guard=true) -> sl-server -> bitcoind IPC
  4. Mines a real Bitcoin Core regtest block (nbits=0x207fffff) through sl-router
     with default chain-guard enabled and verifies zero false positives and on-chain
     block acceptance at height 102.
"""

import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from framework.constants import (
    DATA_DIR, PROJECT_DIR, ROUTER_PORT, SV1_UPSTREAM_PORT, TCP_PORT,
    SL_ROUTER_BIN, SL_SV1_UPSTREAM_BIN, log_fail, log_info, log_pass, log_step,
)
from framework.btc_node import RegtestNode
from framework.framed_proc import FramedDaemon
from framework.sl_server_proc import SlServerProcess
from framework.tcp_client import StratumLocalTcpClient

MINER_BIN = os.path.join(PROJECT_DIR, "build", "sl-miner-sim")

# Mainnet-scale Bitcoin nBits (~100T) vs low-difficulty altcoin fork nBits (~16k)
BTC_NBITS_HEX = "17034219"
BTC_NBITS_INT = 0x17034219
ALTCOIN_NBITS_HEX = "1b0404cb"


def build_sv1_coinb(height: int, total_sats: int, en1_len: int = 4, en2_len: int = 4):
    """Builds valid SV1 (coinb1_hex, coinb2_hex) with BIP 34 height and one P2PKH output."""
    # BIP 34 minimal height push (3 bytes for heights around 890k-940k)
    h_bytes = bytearray()
    tmp = height
    while tmp > 0:
        h_bytes.append(tmp & 0xFF)
        tmp >>= 8
    if h_bytes and (h_bytes[-1] & 0x80):
        h_bytes.append(0x00)
    bip34 = bytes([len(h_bytes)]) + bytes(h_bytes)

    tail = b"\x2fpool\x2f"
    scriptsig_len = len(bip34) + en1_len + en2_len + len(tail)

    coinb1 = bytearray()
    coinb1 += struct.pack("<I", 2)             # version
    coinb1 += b"\x01"                          # vin count
    coinb1 += b"\x00" * 32                     # prevout hash
    coinb1 += struct.pack("<I", 0xFFFFFFFF)    # prevout index
    coinb1 += bytes([scriptsig_len])           # scriptSig len
    coinb1 += bip34                            # scriptSig head (before en1 + en2)

    spk = bytes([0x76, 0xA9, 0x14]) + (b"\x11" * 20) + bytes([0x88, 0xAC])
    coinb2 = bytearray()
    coinb2 += tail
    coinb2 += struct.pack("<I", 0xFFFFFFFE)    # sequence
    coinb2 += b"\x01"                          # vout count
    coinb2 += struct.pack("<Q", total_sats)    # output value
    coinb2 += bytes([len(spk)]) + spk          # scriptPubKey
    coinb2 += struct.pack("<I", height - 1)    # locktime

    return coinb1.hex(), coinb2.hex()


class MockSv1Pool:
    """Minimal threaded SV1 pool server for driving mining.notify nBits transitions."""

    def __init__(self, name: str, initial_height: int, initial_sats: int, initial_nbits_hex: str):
        self.name = name
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind(("127.0.0.1", 0))
        self.port = self._sock.getsockname()[1]
        self._sock.listen(4)
        self._sock.settimeout(0.5)

        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._clients = []
        self._job_seq = 1
        self._current_job = (initial_height, initial_sats, initial_nbits_hex, "11" * 32)
        self._thread = threading.Thread(target=self._serve, daemon=True)

    def start(self):
        self._thread.start()

    def stop(self):
        self._stop.set()
        with self._lock:
            for c in self._clients:
                try:
                    c.close()
                except OSError:
                    pass
            self._clients.clear()
        try:
            self._sock.close()
        except OSError:
            pass
        self._thread.join(timeout=3.0)

    def _make_notify_line(self, job_id: str, height: int, total_sats: int,
                          nbits_hex: str, prevhash_hex: str) -> bytes:
        coinb1_hex, coinb2_hex = build_sv1_coinb(height, total_sats)
        msg = {
            "id": None,
            "method": "mining.notify",
            "params": [
                job_id, prevhash_hex, coinb1_hex, coinb2_hex,
                [], "20000000", nbits_hex, "67000000", True,
            ],
        }
        return (json.dumps(msg) + "\n").encode("utf-8")

    def broadcast_job(self, height: int, total_sats: int, nbits_hex: str, prevhash_hex: str):
        with self._lock:
            self._job_seq += 1
            job_id = f"{self.name}_{self._job_seq}"
            self._current_job = (height, total_sats, nbits_hex, prevhash_hex)
            payload = self._make_notify_line(job_id, height, total_sats, nbits_hex, prevhash_hex)
            dead = []
            for c in self._clients:
                try:
                    c.sendall(payload)
                except OSError:
                    dead.append(c)
            for c in dead:
                self._clients.remove(c)

    def _serve(self):
        while not self._stop.is_set():
            try:
                conn, _ = self._sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            t = threading.Thread(target=self._handle_client, args=(conn,), daemon=True)
            t.start()

    def _handle_client(self, conn: socket.socket):
        conn.settimeout(0.5)
        with self._lock:
            self._clients.append(conn)
        buf = b""
        try:
            while not self._stop.is_set():
                try:
                    chunk = conn.recv(4096)
                except socket.timeout:
                    continue
                if not chunk:
                    break
                buf += chunk
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    line = line.strip()
                    if not line:
                        continue
                    req = json.loads(line.decode("utf-8"))
                    req_id = req.get("id")
                    method = req.get("method", "")
                    if method == "mining.subscribe":
                        resp = {"id": req_id, "result": [[["mining.notify", "sub1"]], "aabbccdd", 4], "error": None}
                        conn.sendall((json.dumps(resp) + "\n").encode("utf-8"))
                    elif method == "mining.authorize":
                        resp = {"id": req_id, "result": True, "error": None}
                        conn.sendall((json.dumps(resp) + "\n").encode("utf-8"))
                        diff_msg = {"id": None, "method": "mining.set_difficulty", "params": [1.0]}
                        conn.sendall((json.dumps(diff_msg) + "\n").encode("utf-8"))
                        with self._lock:
                            h, sats, nbits_hex, prev_hex = self._current_job
                            job_id = f"{self.name}_{self._job_seq}"
                        conn.sendall(self._make_notify_line(job_id, h, sats, nbits_hex, prev_hex))
                    elif method == "mining.configure":
                        resp = {
                            "id": req_id,
                            "result": {"version-rolling": True, "version-rolling.mask": "1fffe000"},
                            "error": None,
                        }
                        conn.sendall((json.dumps(resp) + "\n").encode("utf-8"))
                    elif method == "mining.suggest_difficulty":
                        resp = {"id": req_id, "result": True, "error": None}
                        conn.sendall((json.dumps(resp) + "\n").encode("utf-8"))
        except OSError:
            pass
        finally:
            with self._lock:
                if conn in self._clients:
                    self._clients.remove(conn)
            try:
                conn.close()
            except OSError:
                pass


def run_part1_sv1_offchain_failover():
    log_step(1, "Starting mock SV1 pools and sl-sv1-upstream bridges")
    primary_pool = MockSv1Pool("primary", 890000, 315_000_000, BTC_NBITS_HEX)
    backup_pool = MockSv1Pool("backup", 890000, 313_000_000, BTC_NBITS_HEX)
    primary_pool.start()
    backup_pool.start()

    primary_bridge_port = SV1_UPSTREAM_PORT
    backup_bridge_port = SV1_UPSTREAM_PORT - 1
    primary_bridge = None
    backup_bridge = None
    router = None
    client = None

    try:
        primary_bridge = FramedDaemon(
            "sv1-upstream-primary", SL_SV1_UPSTREAM_BIN,
            ["--upstream", f"stratum+tcp://127.0.0.1:{primary_pool.port}",
             "--listen", f"tcp://127.0.0.1:{primary_bridge_port}",
             "--identity", "fpps-primary",
             "--user", "worker.primary", "--pass", "x",
             "--loglevel", "info"],
            ready_port=primary_bridge_port)
        primary_bridge.start()
        assert primary_bridge.wait_for_log("[JOB] Broadcasting", timeout=15), \
            "Primary sl-sv1-upstream never broadcast initial job"

        backup_bridge = FramedDaemon(
            "sv1-upstream-backup", SL_SV1_UPSTREAM_BIN,
            ["--upstream", f"stratum+tcp://127.0.0.1:{backup_pool.port}",
             "--listen", f"tcp://127.0.0.1:{backup_bridge_port}",
             "--identity", "btc-backup",
             "--user", "worker.backup", "--pass", "x",
             "--loglevel", "info"],
            ready_port=backup_bridge_port)
        backup_bridge.start()
        assert backup_bridge.wait_for_log("[JOB] Broadcasting", timeout=15), \
            "Backup sl-sv1-upstream never broadcast initial job"
        log_pass("Both sl-sv1-upstream bridges are live with Bitcoin-scale nBits")

        log_step(2, "Starting sl-router in priority mode with default chain-guard")
        router = FramedDaemon(
            "sl-router-guard", SL_ROUTER_BIN,
            ["--listen", f"tcp://127.0.0.1:{ROUTER_PORT}",
             "--upstream", f"tcp://127.0.0.1:{primary_bridge_port}",
             "--upstream", f"tcp://127.0.0.1:{backup_bridge_port}",
             "--select", "priority",
             "--loglevel", "info"],
            ready_port=ROUTER_PORT)
        router.start()
        assert router.wait_for_log("fpps-primary", timeout=15), "Router did not register with primary"
        assert router.wait_for_log("btc-backup", timeout=15), "Router did not register with backup"
        time.sleep(0.5)

        client = StratumLocalTcpClient(port=ROUTER_PORT)
        client.connect()
        client.register(user_identity="guard_regtest_miner")
        init_job = client.recv_job()
        assert init_job["nbits"] == BTC_NBITS_INT, f"Unexpected initial nbits: {hex(init_job['nbits'])}"
        assert init_job["totalSats"] == 315_000_000, f"Expected primary job (315M sats), got {init_job['totalSats']}"
        log_pass(f"Client received primary Bitcoin job (nbits=0x{init_job['nbits']:08x}, sats={init_job['totalSats']})")

        log_step(3, "Injecting low-difficulty altcoin job on primary SV1 pool")
        primary_pool.broadcast_job(940000, 312_500_000, ALTCOIN_NBITS_HEX, "aa" * 32)

        assert router.wait_for_log("Rejecting off-chain job", timeout=10), \
            f"sl-router did not log off-chain rejection:\n{router.get_log()}"
        assert router.wait_for_log("Failing over active upstream", timeout=10), \
            f"sl-router did not fail over:\n{router.get_log()}"

        failover_job = client.recv_job()
        assert failover_job["nbits"] == BTC_NBITS_INT, \
            f"Client received off-chain nbits 0x{failover_job['nbits']:08x}!"
        assert failover_job["totalSats"] == 313_000_000, \
            f"Expected backup job (313M sats), got {failover_job['totalSats']}"
        log_pass(f"Client failed over cleanly to backup Bitcoin job (sats={failover_job['totalSats']})")

        log_step(4, "Primary SV1 pool resumes Bitcoin jobs; verifying automatic recovery")
        primary_pool.broadcast_job(890001, 316_000_000, BTC_NBITS_HEX, "22" * 32)
        recovered_job = client.recv_job()
        assert recovered_job["nbits"] == BTC_NBITS_INT, \
            f"Unexpected recovered nbits: 0x{recovered_job['nbits']:08x}"
        assert recovered_job["totalSats"] == 316_000_000, \
            f"Expected recovered primary job (316M sats), got {recovered_job['totalSats']}"
        log_pass(f"Client automatically returned to primary Bitcoin job (sats={recovered_job['totalSats']})")

    finally:
        if client:
            client.close()
        if router:
            router.stop()
        if backup_bridge:
            backup_bridge.stop()
        if primary_bridge:
            primary_bridge.stop()
        backup_pool.stop()
        primary_pool.stop()


def run_part2_regtest_non_interference():
    log_step(5, "Verifying default chain-guard has zero false positives on real Bitcoin Core regtest")
    ipc_sock = os.path.join(DATA_DIR, "mining.sock")
    node = RegtestNode()
    server = None
    router = None

    try:
        node.start(clean_data=True, ipc_sock=ipc_sock)
        node.init_chain(num_blocks=101)
        height_before = node.get_block_count()
        assert height_before == 101, f"Expected height 101, got {height_before}"

        server = SlServerProcess(ipc_sock=ipc_sock, tcp_port=TCP_PORT)
        server.start()

        router = FramedDaemon(
            "sl-router-regtest", SL_ROUTER_BIN,
            ["--listen", f"tcp://127.0.0.1:{ROUTER_PORT}",
             "--upstream", f"tcp://127.0.0.1:{TCP_PORT}",
             "--min-diff", "1e-9", "--initial-diff", "1e-6",
             "--loglevel", "info"],
            ready_port=ROUTER_PORT)
        router.start()
        assert router.wait_for_log("[JOB] Broadcasting", timeout=15), \
            f"sl-router did not broadcast regtest job:\n{router.get_log()}"

        miner = subprocess.run(
            [MINER_BIN, "--port", str(ROUTER_PORT), "--worker", "regtest_guard_miner",
             "--hashrate", "200000", "--shares", "1", "--solve-timeout", "90"],
            capture_output=True, text=True, timeout=120)
        for line in miner.stdout.strip().split("\n"):
            log_info(f"  {line}")
        assert miner.returncode == 0, f"miner failed:\n{miner.stderr}\n{miner.stdout}"
        assert "accepted=true" in miner.stdout, f"share was not accepted:\n{miner.stdout}"

        deadline = time.time() + 15
        while time.time() < deadline and node.get_block_count() < height_before + 1:
            time.sleep(0.2)
        height_after = node.get_block_count()
        assert height_after == height_before + 1, \
            f"Expected height {height_before + 1}, got {height_after}"

        router_log = router.get_log()
        assert "Rejecting off-chain job" not in router_log, \
            f"Unexpected off-chain rejection on regtest:\n{router_log}"
        log_pass(f"Mined regtest block at height {height_after} through sl-router with zero false positives!")

    finally:
        if router:
            router.stop()
        if server:
            server.stop()
        node.stop()


def run_test():
    run_part1_sv1_offchain_failover()
    run_part2_regtest_non_interference()
    log_step(6, "Router Off-Chain Job Guard Regtest Suite Completed Successfully")


if __name__ == "__main__":
    try:
        run_test()
    except AssertionError as exc:
        log_fail(str(exc))
        sys.exit(1)
