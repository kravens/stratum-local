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

def get_sl_server_bin() -> str:
    """Resolves sl-server binary path via CLI arg, env var, or build directory."""
    for i, arg in enumerate(sys.argv):
        if arg == "--sl-server" and i + 1 < len(sys.argv):
            return os.path.abspath(sys.argv[i + 1])
        elif arg.startswith("--sl-server="):
            return os.path.abspath(arg.split("=", 1)[1])

    if os.environ.get("SL_SERVER_PATH"):
        return os.path.abspath(os.environ["SL_SERVER_PATH"])

    build_bin = os.path.join(PROJECT_DIR, "build", "sl-server")
    if os.path.isfile(build_bin) and os.access(build_bin, os.X_OK):
        return build_bin

    return build_bin

def get_sl_observer_bin() -> str:
    """Resolves sl-observer binary path via CLI arg, env var, or build directory."""
    for i, arg in enumerate(sys.argv):
        if arg == "--sl-observer" and i + 1 < len(sys.argv):
            return os.path.abspath(sys.argv[i + 1])
        elif arg.startswith("--sl-observer="):
            return os.path.abspath(arg.split("=", 1)[1])

    if os.environ.get("SL_OBSERVER_PATH"):
        return os.path.abspath(os.environ["SL_OBSERVER_PATH"])

    obs_bin = os.path.join(PROJECT_DIR, "build", "sl-observer")
    if os.path.isfile(obs_bin) and os.access(obs_bin, os.X_OK):
        return obs_bin

    return obs_bin

def _component_bin(binary_name: str, cli_flag: str, env_name: str) -> str:
    for i, arg in enumerate(sys.argv):
        if arg == cli_flag and i + 1 < len(sys.argv):
            return os.path.abspath(sys.argv[i + 1])
        elif arg.startswith(cli_flag + "="):
            return os.path.abspath(arg.split("=", 1)[1])

    if os.environ.get(env_name):
        return os.path.abspath(os.environ[env_name])

    return os.path.join(PROJECT_DIR, "build", binary_name)

def get_sl_pool_bin() -> str:
    """Resolves sl-pool binary path via CLI arg, env var, or build directory."""
    return _component_bin("sl-pool", "--sl-pool", "SL_POOL_PATH")

def get_sl_router_bin() -> str:
    """Resolves sl-router binary path via CLI arg, env var, or build directory."""
    return _component_bin("sl-router", "--sl-router", "SL_ROUTER_PATH")

def get_sl_tag_bin() -> str:
    """Resolves sl-tag binary path via CLI arg, env var, or build directory."""
    return _component_bin("sl-tag", "--sl-tag", "SL_TAG_PATH")

def get_sl_sv1_listener_bin() -> str:
    """Resolves sl-sv1-listener binary path via CLI arg, env var, or build directory."""
    return _component_bin("sl-sv1-listener", "--sl-sv1-listener", "SL_SV1_LISTENER_PATH")

def get_sl_sv1_upstream_bin() -> str:
    """Resolves sl-sv1-upstream binary path via CLI arg, env var, or build directory."""
    return _component_bin("sl-sv1-upstream", "--sl-sv1-upstream", "SL_SV1_UPSTREAM_PATH")

def get_sld_bin() -> str:
    """Resolves sld binary path via CLI arg, env var, or build directory."""
    return _component_bin("sld", "--sld", "SLD_PATH")

BITCOIND_BIN = get_bitcoind_bin()
SL_SERVER_BIN = get_sl_server_bin()
SL_OBSERVER_BIN = get_sl_observer_bin()
SL_POOL_BIN = get_sl_pool_bin()
SL_ROUTER_BIN = get_sl_router_bin()
SL_TAG_BIN = get_sl_tag_bin()
SL_SV1_LISTENER_BIN = get_sl_sv1_listener_bin()
SL_SV1_UPSTREAM_BIN = get_sl_sv1_upstream_bin()
SLD_BIN = get_sld_bin()

# Regtest Network Ports
RPC_USER = "regtest"
RPC_PASS = "regtest"
RPC_PORT = 19443
P2P_PORT = 19444
TCP_PORT = 13332
POOL_PORT = 13399
ROUTER_PORT = 13398
TAG_PORT = 13397
SV1_UPSTREAM_PORT = 13396
SV1_LISTENER_PORT = 17333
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
