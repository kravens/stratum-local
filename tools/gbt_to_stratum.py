#!/usr/bin/env python3
"""
Convert Bitcoin Core getblocktemplate RPC output to a Stratum Local MiningJob JSON.

Usage:
    # 1. Pipe directly from bitcoin-cli:
    bitcoin-cli getblocktemplate '{"rules": ["segwit"]}' | ./gbt_to_stratum.py

    # 2. Run interactively (automatically calls bitcoin-cli if installed):
    ./gbt_to_stratum.py

    # 3. Read from a saved template file:
    ./gbt_to_stratum.py template.json

    # 4. Attach optional non-normative _meta annotations (Appendix C):
    ./gbt_to_stratum.py --meta
"""

import sys, json, struct, hashlib, subprocess
from datetime import datetime, timezone

def sha256d(b: bytes) -> bytes:
    return hashlib.sha256(hashlib.sha256(b).digest()).digest()

def compact_size(n: int) -> bytes:
    """Encode an integer as Bitcoin CompactSize (VarInt)."""
    if n < 0xfd:
        return bytes([n])
    elif n <= 0xffff:
        return b"\xfd" + struct.pack("<H", n)
    elif n <= 0xffffffff:
        return b"\xfe" + struct.pack("<I", n)
    else:
        return b"\xff" + struct.pack("<Q", n)

def bip34_height_script(h: int) -> bytes:
    """Encode block height into minimal CScriptNum push for scriptSigHead."""
    if h == 0:
        return b"\x00"
    if 1 <= h <= 16:
        return bytes([0x50 + h])
    b = h.to_bytes((h.bit_length() + 8) // 8, "little")
    return bytes([len(b)]) + b

def load_gbt():
    args = [a for a in sys.argv[1:] if not a.startswith("-")]
    # 1. If a file path was passed as argument:
    if args:
        with open(args[0], "r") as f:
            return json.load(f)
    # 2. If data is piped via stdin:
    if not sys.stdin.isatty():
        return json.load(sys.stdin)
    # 3. If run interactively in a terminal, query local bitcoin-cli:
    try:
        out = subprocess.check_output(
            ["bitcoin-cli", "getblocktemplate", '{"rules": ["segwit"]}'],
            text=True
        )
        return json.loads(out)
    except FileNotFoundError:
        sys.stderr.write("Error: bitcoin-cli not found in PATH and no input piped.\n")
        sys.exit(1)
    except subprocess.CalledProcessError as e:
        sys.stderr.write(f"Error calling bitcoin-cli: {e}\n")
        sys.exit(1)

def main():
    with_meta = "--meta" in sys.argv or "-m" in sys.argv
    gbt = load_gbt()

    # 1. Calculate Merkle path for Leaf 0 (coinbase placeholder)
    tx_hashes = [b"\x00" * 32] + [bytes.fromhex(tx["txid"])[::-1] for tx in gbt.get("transactions", [])]
    merkle_path = []
    while len(tx_hashes) > 1:
        if len(tx_hashes) % 2 != 0:
            tx_hashes.append(tx_hashes[-1])
        merkle_path.append(tx_hashes[1].hex())
        tx_hashes = [sha256d(tx_hashes[i] + tx_hashes[i+1]) for i in range(0, len(tx_hashes), 2)]

    # 2. Format template witness commitment TxOut (0 sats + CompactSize len + scriptPubKey)
    wc_hex = gbt.get("default_witness_commitment", "")
    template_vouts_hex = ""
    template_vout_count = 0
    if wc_hex:
        wc_script = bytes.fromhex(wc_hex)
        req_txout = b"\x00" * 8 + compact_size(len(wc_script)) + wc_script
        template_vouts_hex = req_txout.hex()
        template_vout_count = 1

    # 3. Assemble canonical MiningJob JSON
    prev_hash_wire = bytes.fromhex(gbt["previousblockhash"])[::-1].hex()
    nbits = int(gbt["bits"], 16)
    version = gbt["version"]
    version_mask = 0x1FFFFFE0  # BIP 323 version rolling

    # BIP §2.1: scriptSigHead = minimal BIP 34 height push + "SL\xff" push-wrapper
    script_sig_head = bip34_height_script(gbt["height"])
    if len(script_sig_head) + 3 <= 100:
        script_sig_head += b"SL\xff"

    # Compute coinbaseWeightBudget and graffitiBudget from actual template geometry
    template_vouts_bytes = bytes.fromhex(template_vouts_hex) if template_vouts_hex else b""
    base_legacy_bytes = (
        4  # version
        + 1  # vin count = 1
        + 36  # prevout
        + len(compact_size(len(script_sig_head)))
        + len(script_sig_head)
        + 4  # sequence
        + len(compact_size(template_vout_count))
        + len(template_vouts_bytes)
        + 4  # locktime
    )
    witness_wu = 36 if wc_hex else 0  # marker(1) + flag(1) + stack_count(1) + push32(1) + 32B
    base_cb_wu = base_legacy_bytes * 4 + witness_wu
    tx_weight_sum = sum(tx.get("weight", 0) for tx in gbt.get("transactions", []))
    weight_limit = gbt.get("weightlimit", 4_000_000)
    envelope_wu = 80 * 4 + 12  # block header + 3-byte tx count CompactSize
    remaining_block_wu = max(0, weight_limit - envelope_wu - tx_weight_sum)
    max_cb_wu = min(remaining_block_wu, 8000 - envelope_wu)
    coinbase_weight_budget = max(0, max_cb_wu - base_cb_wu)
    graffiti_budget = max(0, 100 - len(script_sig_head) - 16)

    ntime = max(gbt["mintime"], gbt.get("curtime", gbt["mintime"]))

    job_body = {
        "jobId": 1,
        "versionRollingMask": version_mask,
        "coinbaseVersion": 2,
        "coinbaseSequence": 4294967295,
        "coinbaseLockTime": 0,
        "scriptSigHead": script_sig_head.hex(),
        "scriptSigTail": "",
        "templateGraffiti": "",
        "templateVoutCount": template_vout_count,
        "templateVouts": template_vouts_hex,
        "merklePath": "".join(merkle_path),
        "version": version,
        "prevHash": prev_hash_wire,
        "ntime": ntime,
        "nbits": nbits,
        "height": gbt["height"],
        "totalSats": str(gbt["coinbasevalue"]),
        "unallocatedSats": str(gbt["coinbasevalue"]),
        "txCount": 1 + len(gbt.get("transactions", [])),
        "coinbaseWeightBudget": coinbase_weight_budget,
        "graffitiBudget": graffiti_budget,
        "scriptSigLen": 0
    }

    # 4. Optional _meta helper annotations (Appendix C)
    if with_meta:
        # Calculate human difficulty from nbits
        shift = (nbits >> 24) & 0xff
        mantissa = nbits & 0x007fffff
        target = mantissa * (2 ** (8 * (shift - 3)))
        diff_1 = 0x00000000ffff0000000000000000000000000000000000000000000000000000
        difficulty = diff_1 / target if target > 0 else 0.0

        diff_str = f"{difficulty / 1e12:.2f} T" if difficulty >= 1e12 else f"{difficulty:.2f}"
        unallocated_btc = f"{gbt['coinbasevalue'] / 1e8:.8f}"

        decoded_outputs = []
        if wc_hex:
            decoded_outputs.append({
                "type": "witnessCommitment",
                "valueSats": "0",
                "valueBtc": "0.00000000",
                "commitment": wc_hex[12:] if wc_hex.startswith("6a24aa21a9ed") else wc_hex
            })

        ntime_iso = datetime.fromtimestamp(job_body["ntime"], tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        job_body["_meta"] = {
            "blockHash": gbt["previousblockhash"],
            "networkDifficulty": diff_str,
            "versionHex": f"0x{version:08x}",
            "versionRollingMaskHex": f"0x{version_mask:08x}",
            "ntimeIso": ntime_iso,
            "totalRewardBtc": unallocated_btc,
            "unallocatedRewardBtc": unallocated_btc,
            "decodedOutputs": decoded_outputs
        }

    print(json.dumps({"miningJob": job_body}, indent=2))

if __name__ == "__main__":
    main()
