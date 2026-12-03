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

def high_bit_prefix_length(lead_byte: int) -> int:
    """Returns the encoded byte length of a High-Bit prefix from its lead byte."""
    if (lead_byte & 0x80) == 0x00:
        return 1
    elif (lead_byte & 0xC0) == 0x80:
        return 2
    elif (lead_byte & 0xE0) == 0xC0:
        return 3
    elif (lead_byte & 0xF0) == 0xE0:
        return 4
    return 0

def high_bit_encode_slot(slot: int) -> bytes:
    """Encodes a slot ID into self-describing High-Bit prefix bytes."""
    if slot < 128:
        return bytes([slot & 0x7F])
    elif slot < 16512:
        s = slot - 128
        return bytes([0x80 | ((s >> 8) & 0x3F), s & 0xFF])
    elif slot < 2113664:
        s = slot - 16512
        return bytes([0xC0 | ((s >> 16) & 0x1F), (s >> 8) & 0xFF, s & 0xFF])
    else:
        s = slot - 2113664
        return bytes([0xE0 | ((s >> 24) & 0x0F), (s >> 16) & 0xFF, (s >> 8) & 0xFF, s & 0xFF])

def assemble_legacy_coinbase(
    script_sig_head: bytes,
    script_sig_tail: bytes,
    miner_extranonce: bytes,
    template_graffiti: bytes,
    miner_graffiti: bytes,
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

    script_sig = script_sig_head + miner_extranonce + template_graffiti + miner_graffiti + script_sig_tail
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
        self.session_extranonce: bytes = b""
        self.extranonce1: bytes = b""
        self.session_extranonce1: bytes = b""
        self.extra_nonce2_len: int = 0
        self.target: bytes = b""
        self.target_int: int = 0
        self.target_id: int = 0
        self.last_unallocated_sats: int = 0
        self.last_job: Optional[Dict[str, Any]] = None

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
        self.sock.sendall(msg.to_bytes())

    def recv_exact(self, n: int) -> bytes:
        buf = bytearray()
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("Server closed TCP connection prematurely")
            buf += chunk
        return bytes(buf)

    def recv_frame(self):
        hdr = self.recv_exact(8)
        num_segs_minus_1, seg0_words = struct.unpack("<II", hdr)
        if num_segs_minus_1 != 0 or seg0_words == 0:
            raise ValueError(f"Invalid single-segment Cap'n Proto header: segs-1={num_segs_minus_1}, words={seg0_words}")
        data = hdr + self.recv_exact(seg0_words * 8)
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
            server_identity = str(resp.serverIdentity) if hasattr(resp, "serverIdentity") else ""
            server_agent = str(resp.serverAgent)
            reject_reason = str(resp.rejectReason)
            net_magic = resp.networkMagic
            self.session_extranonce = bytes(resp.sessionExtranonce)
            if status == 0 and (len(self.session_extranonce) == 0 or len(self.session_extranonce) > 16):
                raise ValueError(f"Invalid sessionExtranonce length: {len(self.session_extranonce)}")
            self.extranonce1 = self.session_extranonce
            self.session_extranonce1 = self.extranonce1
            self.session_id = 0

        if status == 0:
            # The server sends its starting target to every accepted session,
            # including zero-nominal proxies.
            with self.recv_frame() as target_msg:
                t_which = target_msg.which()
                if t_which != "setTarget":
                    raise ValueError(f"Expected initial setTarget after accepted registerResponse, got {t_which}")
                self.target = bytes(target_msg.setTarget.target)
                self.target_int = int.from_bytes(self.target, "little")
                self.target_id = int(target_msg.setTarget.targetId)
        else:
            self.target = b""
            self.target_int = 0
            self.target_id = 0

        return {
            "status": status,
            "serverIdentity": server_identity,
            "serverAgent": server_agent,
            "reason": reject_reason,
            "rejectReason": reject_reason,
            "networkMagic": net_magic,
            "sessionExtranonce": self.session_extranonce,
            "extraNonce1": self.extranonce1,
            "sessionExtraNonce1": self.extranonce1,
            "initialTarget": self.target,
        }

    def recv_job(self) -> Dict[str, Any]:
        # A zero-nominal registration gets a starting SetTarget. Skip it and
        # keep it as the effective target for the caller.
        while True:
            with self.recv_frame() as job_msg:
                which = job_msg.which()
                if which == "setTarget":
                    self.target = bytes(job_msg.setTarget.target)
                    self.target_int = int.from_bytes(self.target, "little")
                    self.target_id = int(job_msg.setTarget.targetId)
                    continue
                if which != "miningJob":
                    raise ValueError(f"Expected miningJob, got {which}")
            job = job_msg.miningJob
            self.last_unallocated_sats = job.unallocatedSats
            self.graffiti_budget = job.graffitiBudget
            self.script_sig_len = job.scriptSigLen
            head = bytes(job.scriptSigHead)
            tail = bytes(job.scriptSigTail)
            tmpl_graf = bytes(job.templateGraffiti)
            ntime_val = job.ntime
            job_info = {
                "jobId": job.jobId,
                "versionRollingMask": job.versionRollingMask,
                "coinbaseVersion": job.coinbaseVersion,
                "coinbaseSequence": job.coinbaseSequence,
                "coinbaseLockTime": job.coinbaseLockTime,
                "scriptSigHead": head,
                "scriptSigTail": tail,
                "templateGraffiti": tmpl_graf,
                "templateVouts": bytes(job.templateVouts),
                "templateVoutCount": job.templateVoutCount,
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
                "graffitiBudget": job.graffitiBudget,
                "scriptSigLen": job.scriptSigLen,
            }
            self.last_job = job_info
            return job_info

    def submit_share(
        self,
        share_id: int,
        job_id: int,
        nonce: int,
        ntime: int,
        version: int,
        miner_extranonce: Optional[bytes] = None,
        extra_nonce2: Optional[bytes] = None,
        local_counter: int = 1,
        graffiti: bytes = b"",
        miner_graffiti: Optional[bytes] = None,
        payout_outputs: Optional[List[bytes]] = None,
        miner_vouts: Optional[bytes] = None,
        miner_vout_count: Optional[int] = None,
        coinbase_weight_need: Optional[int] = None,
        target_id: Optional[int] = None,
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

        if miner_extranonce is None:
            if extra_nonce2 is None:
                extra_nonce2 = local_counter.to_bytes(4, byteorder="big")
            miner_extranonce = self.session_extranonce + extra_nonce2

        if miner_graffiti is None:
            miner_graffiti = graffiti

        if coinbase_weight_need is None:
            job = self.last_job
            if job is not None:
                cb = assemble_legacy_coinbase(
                    job["scriptSigHead"], job["scriptSigTail"], miner_extranonce,
                    job["templateGraffiti"], miner_graffiti, miner_vouts,
                    job["templateVouts"], miner_vout_count, job["templateVoutCount"],
                    job["coinbaseVersion"], job["coinbaseSequence"], job["coinbaseLockTime"])
                coinbase_weight_need = len(cb) * 4 + 36
            else:
                coinbase_weight_need = 2000

        msg = stratum_capnp.StratumMessage.new_message()
        sub = msg.init("submitShare")
        sub.shareId = share_id
        sub.jobId = job_id
        sub.targetId = self.target_id if target_id is None else target_id
        sub.coinbaseWeightNeed = coinbase_weight_need
        sub.nonce = nonce
        sub.ntime = ntime
        sub.version = version
        sub.minerVoutCount = miner_vout_count
        sub.minerExtranonce = miner_extranonce
        if len(miner_graffiti) > 0:
            sub.minerGraffiti = miner_graffiti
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
                    self.target_id = int(resp_msg.setTarget.targetId)
                    set_target_received = self.target
                    continue
                elif which == "miningJob":
                    job = resp_msg.miningJob
                    self.last_unallocated_sats = job.unallocatedSats
                    self.graffiti_budget = job.graffitiBudget
                    self.script_sig_len = job.scriptSigLen
                    new_job_received = {
                        "jobId": job.jobId,
                        "versionRollingMask": job.versionRollingMask,
                        "coinbaseVersion": job.coinbaseVersion,
                        "coinbaseSequence": job.coinbaseSequence,
                        "coinbaseLockTime": job.coinbaseLockTime,
                        "scriptSigHead": bytes(job.scriptSigHead),
                        "scriptSigTail": bytes(job.scriptSigTail),
                        "templateGraffiti": bytes(job.templateGraffiti),
                        "templateVouts": bytes(job.templateVouts),
                        "templateVoutCount": job.templateVoutCount,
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
                        "graffitiBudget": job.graffitiBudget,
                        "scriptSigLen": job.scriptSigLen,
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
        miner_extranonce: Optional[bytes] = None,
        extra_nonce2: Optional[bytes] = None,
        local_counter: int = 1,
        graffiti: bytes = b"",
        miner_graffiti: Optional[bytes] = None,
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

        if miner_extranonce is None:
            if extra_nonce2 is None:
                extra_nonce2 = local_counter.to_bytes(4, byteorder="big")
            miner_extranonce = self.session_extranonce + extra_nonce2

        if miner_graffiti is None:
            miner_graffiti = graffiti

        head = job["scriptSigHead"]
        tail = job.get("scriptSigTail", b"")
        tmpl_graf = job.get("templateGraffiti", b"")
        hdr_version = version if version is not None else job["version"]
        target = target_from_nbits(job["nbits"]) if (use_network_target or self.target_int == 0) else self.target_int

        template_vouts = job["templateVouts"]
        template_vout_count = job.get("templateVoutCount", 1 if len(template_vouts) > 0 else 0)

        legacy_cb = assemble_legacy_coinbase(
            head,
            tail,
            miner_extranonce,
            tmpl_graf,
            miner_graffiti,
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
