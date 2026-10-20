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

def leb4_bits(p: int) -> int:
    """Returns consumed bit length (0..32, multiple of 4) of a 32-bit LEB4 prefix."""
    p &= 0xFFFFFFFF
    if p == 0:
        return 0
    tz = (p & -p).bit_length() - 1
    return 32 - (tz // 4) * 4

def leb4_budget(p: int) -> int:
    """Returns rollable nonce budget bits (32 - leb4_bits(p))."""
    return 32 - leb4_bits(p)

def leb4_combine(a: int, b: int) -> int:
    """Associative LEB4 prefix composition: A | (B >> bits(A))."""
    a &= 0xFFFFFFFF
    b &= 0xFFFFFFFF
    if a == 0:
        return b
    if b == 0:
        return a
    shift = leb4_bits(a)
    if shift + leb4_bits(b) > 32:
        raise ValueError("LEB4 prefix overflow (> 32 bits)")
    return (a | (b >> shift)) & 0xFFFFFFFF

def leb4_make_worker_nonce(effective_prefix: int, local_counter: int) -> int:
    """Constructs 32-bit workerNonce from effectivePrefix and local rolling counter."""
    effective_prefix &= 0xFFFFFFFF
    budget = leb4_budget(effective_prefix)
    if budget >= 32:
        return local_counter & 0xFFFFFFFF
    if budget == 0:
        return effective_prefix
    mask = (1 << budget) - 1
    return ((effective_prefix & ~mask) | (local_counter & mask)) & 0xFFFFFFFF

def assemble_legacy_coinbase(
    script_sig_head: bytes,
    worker_nonce: int,
    graffiti: bytes,
    script_sig_tail: bytes,
    miner_vouts: Union[bytes, List[bytes]],
    template_vouts: Union[bytes, List[bytes]],
    miner_vout_count: Optional[int] = None,
    template_vout_count: Optional[int] = None,
    coinbase_version: int = 2,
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

    script_sig = script_sig_head + struct.pack("<I", worker_nonce & 0xFFFFFFFF) + graffiti + script_sig_tail
    tx = bytearray()
    tx += struct.pack("<I", coinbase_version)   # Version (LE)
    tx += write_compact_size(1)                 # Vin count = 1
    tx += b'\x00' * 32                          # Prevout hash
    tx += struct.pack("<I", 0xffffffff)         # Prevout index
    tx += write_compact_size(len(script_sig))
    tx += script_sig
    tx += struct.pack("<I", coinbase_sequence)  # Sequence

    tx += write_compact_size(miner_count + template_count)
    tx += miner_bytes
    tx += template_bytes

    tx += struct.pack("<I", coinbase_lock_time) # Locktime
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
        self.worker_prefix: int = 0
        self.nonce_budget: int = 32
        self.target: bytes = b""
        self.target_int: int = 0
        self.last_unallocated_sats: int = 0
        self.last_job_prefix: int = 0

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
            self.worker_prefix = resp.workerPrefix
            self.nonce_budget = leb4_budget(self.worker_prefix)
            self.session_id = 0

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
            "workerPrefix": self.worker_prefix,
            "nonceBudget": self.nonce_budget,
            "initialTarget": self.target,
        }

    def recv_job(self) -> Dict[str, Any]:
        with self.recv_frame() as job_msg:
            which = job_msg.which()
            if which != "miningJob":
                raise ValueError(f"Expected miningJob, got {which}")
            job = job_msg.miningJob
            self.last_unallocated_sats = job.unallocatedSats
            self.last_job_prefix = job.jobPrefix
            head = bytes(job.scriptSigHead)
            tail = bytes(job.scriptSigTail)
            ntime_val = job.ntime
            return {
                "jobId": job.jobId,
                "versionRollingMask": job.versionRollingMask,
                "jobPrefix": job.jobPrefix,
                "coinbaseVersion": job.coinbaseVersion,
                "scriptSigHead": head,
                "coinbaseSequence": job.coinbaseSequence,
                "templateVouts": bytes(job.templateVouts),
                "coinbaseLockTime": job.coinbaseLockTime,
                "scriptSigTail": tail,
                "merklePath": [bytes(job.merklePath)[i:i+32] for i in range(0, len(bytes(job.merklePath)), 32)],
                "version": job.version,
                "prevHash": bytes(job.prevHash),
                "prevHashHex": bytes(job.prevHash)[::-1].hex(),
                "ntime": ntime_val,
                "minNtime": ntime_val,
                "nbits": job.nbits,
                "height": job.height,
                "totalSats": job.totalSats,
                "unallocatedSats": job.unallocatedSats,
                "txCount": job.txCount,
                "coinbaseWeightBudget": job.coinbaseWeightBudget,
                "templateVoutCount": job.templateVoutCount,
                "graffitiBudget": job.graffitiBudget,
            }

    def compute_worker_nonce(self, local_counter: int = 1, job_prefix: Optional[int] = None) -> int:
        jp = self.last_job_prefix if job_prefix is None else job_prefix
        eff = leb4_combine(jp, self.worker_prefix)
        return leb4_make_worker_nonce(eff, local_counter)

    def submit_share(
        self,
        share_id: int,
        job_id: int,
        nonce: int,
        ntime: int,
        version: int,
        worker_nonce: Optional[int] = None,
        local_counter: int = 1,
        graffiti: bytes = b"",
        payout_outputs: Optional[List[bytes]] = None,
        miner_vouts: Optional[bytes] = None,
        miner_vout_count: Optional[int] = None,
    ) -> Dict[str, Any]:
        if miner_vouts is None:
            if payout_outputs is not None:
                miner_vouts = b"".join(payout_outputs)
                miner_vout_count = len(payout_outputs)
            elif getattr(self, "last_unallocated_sats", 0) > 0:
                miner_vouts = build_p2wpkh_payout(self.last_unallocated_sats)
                miner_vout_count = 1
            else:
                miner_vouts = b""
                miner_vout_count = 0
        elif miner_vout_count is None:
            miner_vout_count = 1 if len(miner_vouts) > 0 else 0

        if worker_nonce is None:
            worker_nonce = self.compute_worker_nonce(local_counter)

        msg = stratum_capnp.StratumMessage.new_message()
        sub = msg.init("submitShare")
        sub.shareId = share_id
        sub.jobId = job_id
        sub.nonce = nonce
        sub.ntime = ntime
        sub.version = version
        sub.minerVoutCount = miner_vout_count
        sub.workerNonce = worker_nonce
        if len(graffiti) > 0:
            sub.graffiti = graffiti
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
                    self.last_unallocated_sats = job.unallocatedSats
                    self.last_job_prefix = job.jobPrefix
                    new_job_received = {
                        "jobId": job.jobId,
                        "versionRollingMask": job.versionRollingMask,
                        "jobPrefix": job.jobPrefix,
                        "coinbaseVersion": job.coinbaseVersion,
                        "scriptSigHead": bytes(job.scriptSigHead),
                        "coinbaseSequence": job.coinbaseSequence,
                        "templateVouts": bytes(job.templateVouts),
                        "coinbaseLockTime": job.coinbaseLockTime,
                        "scriptSigTail": bytes(job.scriptSigTail),
                        "merklePath": [bytes(job.merklePath)[i:i+32] for i in range(0, len(bytes(job.merklePath)), 32)],
                        "version": job.version,
                        "prevHash": bytes(job.prevHash),
                        "ntime": job.ntime,
                        "minNtime": job.ntime,
                        "nbits": job.nbits,
                        "height": job.height,
                        "totalSats": job.totalSats,
                        "unallocatedSats": job.unallocatedSats,
                        "txCount": job.txCount,
                        "coinbaseWeightBudget": job.coinbaseWeightBudget,
                        "templateVoutCount": job.templateVoutCount,
                        "graffitiBudget": job.graffitiBudget,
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
        worker_nonce: Optional[int] = None,
        local_counter: int = 1,
        graffiti: bytes = b"",
        payout_outputs: Optional[List[bytes]] = None,
        miner_vouts: Optional[bytes] = None,
        miner_vout_count: Optional[int] = None,
        version: Optional[int] = None,
        use_network_target: bool = False,
    ) -> Tuple[int, bytes, bytes]:
        """Finds a nonce meeting the target. Returns (nonce, header_hash, legacy_cb)."""
        if miner_vouts is None:
            if payout_outputs is not None:
                miner_vouts = b"".join(payout_outputs)
                miner_vout_count = len(payout_outputs)
            elif job.get("unallocatedSats", 0) > 0:
                miner_vouts = build_p2wpkh_payout(job["unallocatedSats"])
                miner_vout_count = 1
            else:
                miner_vouts = b""
                miner_vout_count = 0
        elif miner_vout_count is None:
            miner_vout_count = 1 if len(miner_vouts) > 0 else 0

        if worker_nonce is None:
            worker_nonce = self.compute_worker_nonce(local_counter, job.get("jobPrefix", 0))

        head = job["scriptSigHead"]
        tail = job.get("scriptSigTail", b"")
        hdr_version = version if version is not None else job["version"]
        target = target_from_nbits(job["nbits"]) if use_network_target else self.target_int

        template_vouts = job["templateVouts"]
        template_vout_count = job.get("templateVoutCount", 1 if len(template_vouts) > 0 else 0)

        legacy_cb = assemble_legacy_coinbase(
            head,
            worker_nonce,
            graffiti,
            tail,
            miner_vouts,
            template_vouts,
            miner_vout_count=miner_vout_count,
            template_vout_count=template_vout_count,
            coinbase_version=job.get("coinbaseVersion", 2),
            coinbase_sequence=job.get("coinbaseSequence", 0xffffffff),
            coinbase_lock_time=job.get("coinbaseLockTime", 0)
        )
        cb_txid = dsha256(legacy_cb)
        merkle_root = fold_merkle_root(cb_txid, job["merklePath"])

        hdr_prefix = (
            struct.pack("<I", hdr_version) +
            job["prevHash"] +
            merkle_root +
            struct.pack("<I", job["ntime"]) +
            struct.pack("<I", job["nbits"])
        )

        nonce = 0
        while True:
            hdr = hdr_prefix + struct.pack("<I", nonce)
            h = dsha256(hdr)
            if int.from_bytes(h, "little") <= target:
                return nonce, h, legacy_cb
            nonce += 1
