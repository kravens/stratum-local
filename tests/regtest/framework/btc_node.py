import os
import time
import json
import subprocess
import urllib.request
import urllib.error
import shutil
from framework.constants import (
    BITCOIND_BIN, DATA_DIR, RPC_PORT, P2P_PORT,
    RPC_USER, RPC_PASS, log_info, log_pass, log_fail
)

class RegtestNode:
    def __init__(self, data_dir=DATA_DIR, rpc_port=RPC_PORT, p2p_port=P2P_PORT,
                 rpc_user=RPC_USER, rpc_pass=RPC_PASS):
        self.data_dir = data_dir
        self.rpc_port = rpc_port
        self.p2p_port = p2p_port
        self.rpc_user = rpc_user
        self.rpc_pass = rpc_pass
        self.proc = None
        self.payout_address = None

    def start(self, clean_data=True, ipc_sock=None, extra_args=None):
        if clean_data and os.path.exists(self.data_dir):
            shutil.rmtree(self.data_dir)
        os.makedirs(self.data_dir, exist_ok=True)

        conf_path = os.path.join(self.data_dir, "bitcoin.conf")
        conf_content = f"""regtest=1
server=1
txindex=0
fallbackfee=0.0001
[regtest]
rpcuser={self.rpc_user}
rpcpassword={self.rpc_pass}
rpcport={self.rpc_port}
port={self.p2p_port}
"""
        with open(conf_path, "w") as f:
            f.write(conf_content)
        log_info(f"Wrote config to {conf_path}")

        cmd = [
            BITCOIND_BIN,
            f"-datadir={self.data_dir}",
            "-daemon=0"
        ]
        if ipc_sock:
            cmd.append(f"-ipcbind=unix:{ipc_sock}")
        if extra_args:
            cmd.extend(extra_args)

        log_info(f"Launching bitcoind: {' '.join(cmd)}")
        self.proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        log_info("Waiting for bitcoind JSON-RPC ready...")
        for _ in range(50):
            try:
                res = self.rpc("getnetworkinfo")
                if res and "version" in res:
                    log_pass("bitcoind is online on regtest network!")
                    return
            except Exception:
                time.sleep(0.2)
        raise RuntimeError("bitcoind failed to start within 10 seconds")

    def rpc(self, method: str, params: list = None, timeout: int = 10):
        url = f"http://127.0.0.1:{self.rpc_port}"
        payload = json.dumps({
            "jsonrpc": "1.0",
            "id": "harness",
            "method": method,
            "params": params or []
        }).encode("utf-8")

        req = urllib.request.Request(url, data=payload, headers={"Content-Type": "application/json"})
        base64string = f"{self.rpc_user}:{self.rpc_pass}".encode("ascii")
        import base64
        base64string = base64.b64encode(base64string).decode("ascii")
        req.add_header("Authorization", f"Basic {base64string}")

        try:
            with urllib.request.urlopen(req, timeout=timeout) as response:
                res = json.loads(response.read().decode("utf-8"))
                if res.get("error"):
                    raise RuntimeError(f"RPC Error [{method}]: {res['error']}")
                return res.get("result")
        except urllib.error.HTTPError as e:
            err_msg = None
            try:
                err_json = json.loads(e.read().decode("utf-8"))
                if err_json.get("error"):
                    err_msg = f"RPC Error [{method}]: {err_json.get('error')}"
            except Exception:
                pass
            if err_msg:
                raise RuntimeError(err_msg)
            raise RuntimeError(f"HTTP Error {e.code}: {e.reason}")

    def init_chain(self, num_blocks: int = 101) -> str:
        """Creates temporary wallet, derives payout address, and mines initial blocks."""
        try:
            self.rpc("createwallet", ["regtest_wallet", False, False, "", False, True])
        except Exception:
            try:
                self.rpc("loadwallet", ["regtest_wallet"])
            except Exception:
                pass

        self.payout_address = self.rpc("getnewaddress", ["payout", "bech32"])
        log_info(f"Derived initial payout address: {self.payout_address}")

        log_info(f"Generating {num_blocks} blocks to mature coinbase subsidies...")
        self.rpc("generatetoaddress", [num_blocks, self.payout_address], timeout=60)
        height = self.rpc("getblockcount")
        log_pass(f"Chain initialized at block height: {height}")
        return self.payout_address

    def get_block_count(self) -> int:
        return self.rpc("getblockcount")

    def get_height(self) -> int:
        return self.rpc("getblockcount")

    def get_tip(self) -> str:
        return self.rpc("getbestblockhash")

    def generate_blocks(self, num_blocks: int = 1) -> list:
        if not self.payout_address:
            self.payout_address = self.rpc("getnewaddress", ["payout", "bech32"])
        return self.rpc("generatetoaddress", [num_blocks, self.payout_address])

    def stop(self):
        if self.proc:
            log_info("Stopping bitcoind...")
            try:
                self.rpc("stop")
            except Exception:
                pass
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
            self.proc = None
            log_pass("bitcoind stopped.")
