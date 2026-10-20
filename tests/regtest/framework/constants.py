import os
import sys
import shutil

FRAMEWORK_DIR = os.path.dirname(os.path.abspath(__file__))
REGTEST_DIR = os.path.dirname(FRAMEWORK_DIR)
TESTS_DIR = os.path.dirname(REGTEST_DIR)
PROJECT_DIR = os.path.dirname(TESTS_DIR)
DATA_DIR = os.path.join(REGTEST_DIR, "data")

def get_bitcoind_bin() -> str:
    """Resolves bitcoind/bitcoin-node binary path via CLI arg, env var, or local build.
    Note: For native Cap'n Proto IPC (-ipcbind), bitcoin-node is required."""
    for i, arg in enumerate(sys.argv):
        if (arg == "--bitcoind" or arg == "--bitcoin-node") and i + 1 < len(sys.argv):
            return os.path.abspath(sys.argv[i + 1])
        elif arg.startswith("--bitcoind=") or arg.startswith("--bitcoin-node="):
            return os.path.abspath(arg.split("=", 1)[1])

    if os.environ.get("BITCOIN_NODE_PATH"):
        return os.path.abspath(os.environ["BITCOIN_NODE_PATH"])
    if os.environ.get("BITCOIND_PATH"):
        return os.path.abspath(os.environ["BITCOIND_PATH"])

    local_node = os.path.abspath(os.path.join(PROJECT_DIR, "../bitcoin/build/bin/bitcoin-node"))
    if os.path.isfile(local_node) and os.access(local_node, os.X_OK):
        return local_node

    local_bitcoind = os.path.abspath(os.path.join(PROJECT_DIR, "../bitcoin/build/bin/bitcoind"))
    if os.path.isfile(local_bitcoind) and os.access(local_bitcoind, os.X_OK):
        return local_bitcoind

    found_node = shutil.which("bitcoin-node")
    if found_node:
        return found_node

    found = shutil.which("bitcoind")
    if found:
        return found

    return "/usr/local/bin/bitcoin-node"

def get_stratum_locald_bin() -> str:
    """Resolves stratum-locald binary path via CLI arg, env var, or build directory."""
    for i, arg in enumerate(sys.argv):
        if arg == "--stratum-locald" and i + 1 < len(sys.argv):
            return os.path.abspath(sys.argv[i + 1])
        elif arg.startswith("--stratum-locald="):
            return os.path.abspath(arg.split("=", 1)[1])

    if os.environ.get("STRATUM_LOCALD_PATH"):
        return os.path.abspath(os.environ["STRATUM_LOCALD_PATH"])

    build_bin = os.path.join(PROJECT_DIR, "build", "stratum-locald")
    if os.path.isfile(build_bin) and os.access(build_bin, os.X_OK):
        return build_bin

    return build_bin

def get_stratum_ws_proxy_bin() -> str:
    """Resolves stratum-observer / stratum-ws-proxy binary path via CLI arg, env var, or build directory."""
    for i, arg in enumerate(sys.argv):
        if (arg == "--stratum-observer" or arg == "--stratum-ws-proxy") and i + 1 < len(sys.argv):
            return os.path.abspath(sys.argv[i + 1])
        elif arg.startswith("--stratum-observer=") or arg.startswith("--stratum-ws-proxy="):
            return os.path.abspath(arg.split("=", 1)[1])

    if os.environ.get("STRATUM_OBSERVER_PATH"):
        return os.path.abspath(os.environ["STRATUM_OBSERVER_PATH"])
    if os.environ.get("STRATUM_WS_PROXY_PATH"):
        return os.path.abspath(os.environ["STRATUM_WS_PROXY_PATH"])

    obs_bin = os.path.join(PROJECT_DIR, "build", "stratum-observer")
    if os.path.isfile(obs_bin) and os.access(obs_bin, os.X_OK):
        return obs_bin

    build_bin = os.path.join(PROJECT_DIR, "build", "stratum-ws-proxy")
    if os.path.isfile(build_bin) and os.access(build_bin, os.X_OK):
        return build_bin

    return obs_bin

BITCOIND_BIN = get_bitcoind_bin()
STRATUM_LOCALD_BIN = get_stratum_locald_bin()
STRATUM_WS_PROXY_BIN = get_stratum_ws_proxy_bin()

# Regtest Network Ports
RPC_USER = "regtest"
RPC_PASS = "regtest"
RPC_PORT = 19443
P2P_PORT = 19444
TCP_PORT = 13332
WS_PORT = TCP_PORT
HTTP_PORT = 18080

# ANSI Colors
GREEN = "\033[92m"
RED = "\033[91m"
BLUE = "\033[94m"
YELLOW = "\033[93m"
BOLD = "\033[1m"
RESET = "\033[0m"

def log_step(step_num: int, title: str):
    print(f"\n{BOLD}{BLUE}======================================================================{RESET}")
    print(f"{BOLD}{BLUE} STEP {step_num}: {title}{RESET}")
    print(f"{BOLD}{BLUE}======================================================================{RESET}")

def log_info(msg: str):
    print(f"[*] {msg}")

def log_pass(msg: str):
    print(f"{GREEN}[✓ PASS] {msg}{RESET}")

def log_fail(msg: str):
    print(f"{RED}[✗ FAIL] {msg}{RESET}")
