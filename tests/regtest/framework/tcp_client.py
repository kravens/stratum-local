import socket
import struct
import hashlib
import os
import capnp
from typing import List, Tuple, Dict, Any, Optional, Union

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
    miner_vouts: Union[bytes, List[bytes]],
    template_vouts: Union[bytes, List[bytes]],
    miner_vout_count: Optional[int] = None,
    template_vout_count: Optional[int] = None,
    coinbase_sequence: int = 0xffffffff,
    coinbase_lock_time: int = 0
) -> bytes:
    """Assembles candidate legacy coinbase transaction (BIP Section 3.1)."""
    if isinstance(miner_vouts, list):
        miner_bytes = b"".join(miner_vouts)
        miner_count = len(miner_vouts)
    else:
        miner_bytes = miner_vouts
        miner_count = miner_vout_count if miner_vout_count is not None else (1 if len(miner_bytes) > 0 else 0)

    if isinstance(template_vouts, list):
        template_bytes = b"".join(template_vouts)
        template_count = len(template_vouts)
    else:
        template_bytes = template_vouts
        template_count = template_vout_count if template_vout_count is not None else (1 if len(template_bytes) > 0 else 0)

    script_sig = script_sig_head + script_sig_body + script_sig_tail
    tx = bytearray()
    tx += struct.pack("<I", 2)  # Version = 2
    tx += write_compact_size(1) # Vin count = 1
    tx += b'\x00' * 32          # Prevout hash
    tx += struct.pack("<I", 0xffffffff) # Prevout index
    tx += write_compact_size(len(script_sig))
    tx += script_sig
    tx += struct.pack("<I", coinbase_sequence) # Sequence

    tx += write_compact_size(miner_count + template_count)
    tx += miner_bytes
    tx += template_bytes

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
            status = int(resp.status.raw)
            server_agent = str(resp.serverAgent)
            reject_reason = str(resp.rejectReason)
            net_magic = resp.networkMagic
            max_ss_len = resp.maxScriptSigLen
            self.session_id = 0
            self.script_sig_body = bytes(resp.scriptSigBody)
            self.extranonce_prefix = self.script_sig_body

        if status == 0:
            with self.recv_frame() as target_msg:
                t_which = target_msg.which()
                if t_which != "setTarget":
                    raise ValueError(f"Expected initial setTarget after accepted registerResponse, got {t_which}")
                self.target = bytes(target_msg.setTarget.target)
                self.target_int = int.from_bytes(self.target, "little")
        else:
            self.target = b""
            self.target_int = 0

        return {
            "status": status,
            "serverAgent": server_agent,
            "reason": reject_reason,
            "rejectReason": reject_reason,
            "networkMagic": net_magic,
            "scriptSigBody": self.script_sig_body,
            "extranoncePrefix": self.script_sig_body,
            "initialTarget": self.target,
            "maxScriptSigLen": max_ss_len,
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
                "merklePath": [bytes(job.merklePath)[i:i+32] for i in range(0, len(bytes(job.merklePath)), 32)],
                "totalRewardSats": job.totalRewardSats,
                "unallocatedRewardSats": job.unallocatedRewardSats,
                "scriptSigHead": head,
                "scriptSigPrefix": head,
                "templateVouts": bytes(job.templateVouts),
                "templateVoutCount": job.templateVoutCount,
                "requiredOutputs": bytes(job.templateVouts),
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
        miner_vouts: Optional[bytes] = None,
        miner_vout_count: Optional[int] = None,
        extranonce: Optional[bytes] = None
    ) -> Dict[str, Any]:
        if miner_vouts is None:
            if payout_outputs is not None:
                miner_vouts = b"".join(payout_outputs)
                miner_vout_count = len(payout_outputs)
            elif getattr(self, "last_unallocated_reward", 0) > 0:
                miner_vouts = build_p2wpkh_payout(self.last_unallocated_reward)
                miner_vout_count = 1
            else:
                miner_vouts = b""
                miner_vout_count = 0
        elif miner_vout_count is None:
            miner_vout_count = 1 if len(miner_vouts) > 0 else 0

        tail = extranonce if extranonce is not None else script_sig_tail

        msg = stratum_capnp.StratumMessage.new_message()
        sub = msg.init("submitShare")
        sub.shareId = share_id
        sub.jobId = job_id
        sub.nonce = nonce
        sub.ntime = ntime
        sub.version = version
        sub.minerVoutCount = miner_vout_count
        sub.scriptSigTail = tail
        if len(miner_vouts) > 0:
            sub.minerVouts = miner_vouts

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
                        "merklePath": [bytes(job.merklePath)[i:i+32] for i in range(0, len(bytes(job.merklePath)), 32)],
                        "totalRewardSats": job.totalRewardSats,
                        "unallocatedRewardSats": job.unallocatedRewardSats,
                        "scriptSigHead": head,
                        "scriptSigPrefix": head,
                        "templateVouts": bytes(job.templateVouts),
                        "templateVoutCount": job.templateVoutCount,
                        "requiredOutputs": bytes(job.templateVouts),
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
        miner_vouts: Optional[bytes] = None,
        miner_vout_count: Optional[int] = None,
        version: Optional[int] = None,
        use_network_target: bool = False,
        extranonce: Optional[bytes] = None
    ) -> Tuple[int, bytes, bytes]:
        """Finds a nonce meeting the target. Returns (nonce, header_hash, legacy_cb)."""
        if miner_vouts is None:
            if payout_outputs is not None:
                miner_vouts = b"".join(payout_outputs)
                miner_vout_count = len(payout_outputs)
            elif job.get("unallocatedRewardSats", 0) > 0:
                miner_vouts = build_p2wpkh_payout(job["unallocatedRewardSats"])
                miner_vout_count = 1
            else:
                miner_vouts = b""
                miner_vout_count = 0
        elif miner_vout_count is None:
            miner_vout_count = 1 if len(miner_vouts) > 0 else 0

        tail = extranonce if extranonce is not None else (script_sig_tail if script_sig_tail is not None else b"\x00\x00\x00\x00")
        head = job.get("scriptSigHead", job.get("scriptSigPrefix"))
        hdr_version = version if version is not None else job["version"]
        target = target_from_nbits(job["nbits"]) if use_network_target else self.target_int

        template_vouts = job.get("templateVouts", job.get("requiredOutputs", b""))
        template_vout_count = job.get("templateVoutCount", 1 if len(template_vouts) > 0 else 0)

        legacy_cb = assemble_legacy_coinbase(
            head,
            self.script_sig_body,
            tail,
            miner_vouts,
            template_vouts,
            miner_vout_count=miner_vout_count,
            template_vout_count=template_vout_count,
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
