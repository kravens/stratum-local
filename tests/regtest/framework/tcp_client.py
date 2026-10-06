import socket
import struct
import hashlib
import os
import capnp
from typing import List, Tuple, Dict, Any, Optional

from framework.constants import TCP_PORT, log_info, log_pass, log_fail

# Load Cap'n Proto schema
SCHEMA_DIR = os.path.abspath(os.path.join(os.path.dirname(__file__), "../../../proto"))
stratum_capnp = capnp.load(os.path.join(SCHEMA_DIR, "stratum.capnp"), imports=["/usr/include"])

def dsha256(data: bytes) -> bytes:
    """Bitcoin standard double-SHA256."""
    return hashlib.sha256(hashlib.sha256(data).digest()).digest()

def fold_merkle_root(cb_txid: bytes, merkle_path: List[bytes]) -> bytes:
    """Computes Merkle root by iteratively folding branches with coinbase txid."""
    curr = cb_txid
    for branch in merkle_path:
        curr = dsha256(curr + branch)
    return curr

def target_from_nbits(nbits: int) -> int:
    """Converts compact nbits to 256-bit integer target."""
    exp = (nbits >> 24) & 0xff
    mantissa = nbits & 0x7fffff
    if nbits & 0x800000:
        return 0
    return mantissa * (2 ** (8 * (exp - 3)))

def write_compact_size(val: int) -> bytes:
    """Encodes integer as Bitcoin CompactSize."""
    if val < 253:
        return bytes([val])
    elif val <= 0xffff:
        return b'\xfd' + struct.pack("<H", val)
    elif val <= 0xffffffff:
        return b'\xfe' + struct.pack("<I", val)
    else:
        return b'\xff' + struct.pack("<Q", val)

def assemble_legacy_coinbase(
    script_sig_head: bytes,
    script_sig_body: bytes,
    script_sig_tail: bytes,
    payout_outputs: List[bytes],
    required_outputs: List[bytes],
    coinbase_sequence: int = 0xffffffff,
    coinbase_lock_time: int = 0
) -> bytes:
    """Assembles candidate legacy coinbase transaction (BIP Section 3.1)."""
    script_sig = script_sig_head + script_sig_body + script_sig_tail
    tx = bytearray()
    tx += struct.pack("<I", 2)  # Version = 2
    tx += write_compact_size(1) # Vin count = 1
    tx += b'\x00' * 32          # Prevout hash
    tx += struct.pack("<I", 0xffffffff) # Prevout index
    tx += write_compact_size(len(script_sig))
    tx += script_sig
    tx += struct.pack("<I", coinbase_sequence) # Sequence

    tx += write_compact_size(len(payout_outputs) + len(required_outputs))
    for po in payout_outputs:
        tx += po
    for ro in required_outputs:
        tx += ro

    tx += struct.pack("<I", coinbase_lock_time)  # Locktime
    return bytes(tx)

def build_p2wpkh_payout(value_sats: int, pkh: bytes = None) -> bytes:
    """Builds serialized TxOut [8-byte value] [CompactSize scriptLen] [0x00 0x14 <20-byte PKH>]."""
    if pkh is None:
        pkh = bytes([0x22] * 20)
    spk = bytes([0x00, 0x14]) + pkh
    return struct.pack("<Q", value_sats) + write_compact_size(len(spk)) + spk

class StratumLocalTcpClient:
    def __init__(self, host: str = "127.0.0.1", port: int = TCP_PORT, use_tls: bool = False):
        self.host = host
        self.port = port
        self.use_tls = use_tls
        self.sock: Optional[socket.socket] = None
        self.session_id: int = 0
        self.script_sig_body: bytes = b""
        self.extranonce_prefix: bytes = b""
        self.target: bytes = b""
        self.target_int: int = 0
        self.last_unallocated_reward: int = 0

    def connect(self):
        raw_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        raw_sock.settimeout(5.0)
        if self.use_tls:
            import ssl
            context = ssl.create_default_context()
            context.check_hostname = False
            context.verify_mode = ssl.CERT_NONE
            self.sock = context.wrap_socket(raw_sock, server_hostname="localhost")
        else:
            self.sock = raw_sock
        self.sock.connect((self.host, self.port))

    def close(self):
        if self.sock:
            try:
                self.sock.close()
            except Exception:
                pass
            self.sock = None

    def send_frame(self, msg) -> None:
        data = msg.to_bytes()
        hdr = struct.pack(">I", len(data))
        self.sock.sendall(hdr + data)

    def recv_exact(self, n: int) -> bytes:
        buf = bytearray()
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("Server closed TCP connection prematurely")
            buf += chunk
        return bytes(buf)

    def recv_frame(self):
        len_bytes = self.recv_exact(4)
        length = struct.unpack(">I", len_bytes)[0]
        data = self.recv_exact(length)
        return stratum_capnp.StratumMessage.from_bytes(data)

    def register(self, user_identity: str = "regtest_miner_01", nominal_hashrate: float = 1e12, user_agent: str = "Bitaxe Ultra", vendor: str = None) -> Dict[str, Any]:
        msg = stratum_capnp.StratumMessage.new_message()
        req = msg.init("registerRequest")
        req.userIdentity = user_identity
        req.nominalHashRate = int(nominal_hashrate)
        req.userAgent = user_agent if vendor is None else vendor

        self.send_frame(msg)

        with self.recv_frame() as resp_msg:
            which = resp_msg.which()
            if which != "registerResponse":
                raise ValueError(f"Expected registerResponse, got {which}")
            resp = resp_msg.registerResponse
            self.session_id = resp.sessionId
            self.script_sig_body = bytes(resp.scriptSigBody)
            self.extranonce_prefix = self.script_sig_body
            self.target = bytes(resp.initialTarget)
            self.target_int = int.from_bytes(self.target, "little")
            return {
                "status": int(resp.status.raw),
                "serverAgent": str(resp.serverAgent),
                "reason": str(resp.rejectReason),
                "rejectReason": str(resp.rejectReason),
                "networkMagic": resp.networkMagic,
                "sessionId": resp.sessionId,
                "scriptSigBody": self.script_sig_body,
                "extranoncePrefix": self.script_sig_body,
                "initialTarget": self.target,
                "maxScriptSigLen": resp.maxScriptSigLen,
            }

    def recv_job(self) -> Dict[str, Any]:
        with self.recv_frame() as job_msg:
            which = job_msg.which()
            if which != "miningJob":
                raise ValueError(f"Expected miningJob, got {which}")
            job = job_msg.miningJob
            self.last_unallocated_reward = job.unallocatedRewardSats
            head = bytes(job.scriptSigHead)
            ntime_val = job.ntime
            return {
                "jobId": job.jobId,
                "versionRollingMask": job.versionRollingMask,
                "version": job.version,
                "prevHash": bytes(job.prevHash),
                "prevHashHex": bytes(job.prevHash)[::-1].hex(),
                "nbits": job.nbits,
                "ntime": ntime_val,
                "minNtime": ntime_val,
                "height": job.height,
                "txCount": job.txCount,
                "feesSats": job.feesSats,
                "merklePath": [bytes(b) for b in job.merklePath],
                "totalRewardSats": job.totalRewardSats,
                "unallocatedRewardSats": job.unallocatedRewardSats,
                "scriptSigHead": head,
                "scriptSigPrefix": head,
                "requiredOutputs": [bytes(ro) for ro in job.requiredOutputs],
                "coinbaseSequence": job.coinbaseSequence,
                "coinbaseLockTime": job.coinbaseLockTime,
            }

    def submit_share(
        self,
        share_id: int,
        job_id: int,
        nonce: int,
        ntime: int,
        version: int,
        script_sig_tail: bytes = b"\x00\x00\x00\x00",
        payout_outputs: Optional[List[bytes]] = None,
        extranonce: Optional[bytes] = None
    ) -> Dict[str, Any]:
        if payout_outputs is None:
            if getattr(self, "last_unallocated_reward", 0) > 0:
                payout_outputs = [build_p2wpkh_payout(self.last_unallocated_reward)]
            else:
                payout_outputs = []

        tail = extranonce if extranonce is not None else script_sig_tail

        msg = stratum_capnp.StratumMessage.new_message()
        sub = msg.init("submitShare")
        sub.shareId = share_id
        sub.jobId = job_id
        sub.nonce = nonce
        sub.ntime = ntime
        sub.version = version
        sub.scriptSigTail = tail
        sub_outs = sub.init("payoutOutputs", len(payout_outputs))
        for i, po in enumerate(payout_outputs):
            sub_outs[i] = po

        self.send_frame(msg)

        set_target_received = None
        new_job_received = None
        while True:
            with self.recv_frame() as resp_msg:
                which = resp_msg.which()
                if which == "setTarget":
                    self.target = bytes(resp_msg.setTarget.target)
                    self.target_int = int.from_bytes(self.target, "little")
                    set_target_received = self.target
                    continue
                elif which == "miningJob":
                    job = resp_msg.miningJob
                    head = bytes(job.scriptSigHead)
                    new_job_received = {
                        "jobId": job.jobId,
                        "version": job.version,
                        "prevHash": bytes(job.prevHash),
                        "nbits": job.nbits,
                        "ntime": job.ntime,
                        "minNtime": job.ntime,
                        "height": job.height,
                        "merklePath": [bytes(b) for b in job.merklePath],
                        "totalRewardSats": job.totalRewardSats,
                        "unallocatedRewardSats": job.unallocatedRewardSats,
                        "scriptSigHead": head,
                        "scriptSigPrefix": head,
                        "requiredOutputs": [bytes(o) for o in job.requiredOutputs],
                        "coinbaseSequence": job.coinbaseSequence,
                        "coinbaseLockTime": job.coinbaseLockTime,
                    }
                    continue
                elif which == "shareResponse":
                    resp = resp_msg.shareResponse
                    return {
                        "shareId": resp.shareId,
                        "jobId": resp.jobId,
                        "status": int(resp.status.raw),
                        "reason": str(resp.reason),
                        "blockFound": resp.blockFound,
                        "setTarget": set_target_received,
                        "newJob": new_job_received,
                    }
                else:
                    raise ValueError(f"Unexpected frame in response to submitShare: {which}")

    def solve_job(
        self,
        job: Dict[str, Any],
        script_sig_tail: Optional[bytes] = None,
        payout_outputs: Optional[List[bytes]] = None,
        version: Optional[int] = None,
        use_network_target: bool = False,
        extranonce: Optional[bytes] = None
    ) -> Tuple[int, bytes, bytes]:
        """Finds a nonce meeting the target. Returns (nonce, header_hash, legacy_cb)."""
        if payout_outputs is None:
            if job.get("unallocatedRewardSats", 0) > 0:
                payout_outputs = [build_p2wpkh_payout(job["unallocatedRewardSats"])]
            else:
                payout_outputs = []

        tail = extranonce if extranonce is not None else (script_sig_tail if script_sig_tail is not None else b"\x00\x00\x00\x00")
        head = job.get("scriptSigHead", job.get("scriptSigPrefix"))
        hdr_version = version if version is not None else job["version"]
        target = target_from_nbits(job["nbits"]) if use_network_target else self.target_int

        legacy_cb = assemble_legacy_coinbase(
            head,
            self.script_sig_body,
            tail,
            payout_outputs,
            job["requiredOutputs"],
            coinbase_sequence=job.get("coinbaseSequence", 0xffffffff),
            coinbase_lock_time=job.get("coinbaseLockTime", 0)
        )
        cb_txid = dsha256(legacy_cb)
        merkle_root = fold_merkle_root(cb_txid, job["merklePath"])

        for nonce in range(1000000):
            header = (
                struct.pack("<I", hdr_version) +
                job["prevHash"] +
                merkle_root +
                struct.pack("<I", job["minNtime"]) +
                struct.pack("<I", job["nbits"]) +
                struct.pack("<I", nonce)
            )
            h = dsha256(header)
            h_int = int.from_bytes(h, "little")
            if h_int <= target:
                return nonce, h, legacy_cb

        raise RuntimeError("Failed to solve regtest block within 1,000,000 nonces")
