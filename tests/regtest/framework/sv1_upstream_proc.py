import os
import subprocess
import time
from framework.constants import (
    PROXY_BIN, PROXY_DIR, ENV_DIR, PROXY_ZMQ_PORT, PROXY_SV1_PORT,
    log_info, log_pass, log_fail
)

class Sv1UpstreamDaemon:
    def __init__(self, upstream_url: str = None,
                 upstream_submit: str = None,
                 upstream_job: str = None,
                 zmq_port: int = PROXY_ZMQ_PORT,
                 pub_port: int = None,
                 router_endpoint: str = None,
                 pub_endpoint: str = None,
                 sv1_port: int = PROXY_SV1_PORT,
                 default_diff: float = 1.0,
                 config_path: str = None):
        self.upstream_url = upstream_url
        self.upstream_submit = upstream_submit
        self.upstream_job = upstream_job
        self.zmq_port = zmq_port
        self.pub_port = pub_port
        self.router_endpoint = router_endpoint
        self.pub_endpoint = pub_endpoint
        self.sv1_port = sv1_port
        self.default_diff = default_diff
        self.config_path = config_path

        self.proc = None
        self.log_file = None
        self.log_path = os.path.join(ENV_DIR, "proxy.log")

    def start(self):
        if not os.path.exists(PROXY_BIN):
            log_info("Compiling stratum-zmq-proxy...")
            subprocess.run(["make", "-j4"], cwd=PROXY_DIR, check=True)

        cmd = [
            "stdbuf", "-oL", "-eL",
            PROXY_BIN,
            "-s", str(self.sv1_port),
            "-d", str(self.default_diff)
        ]
        if self.upstream_submit:
            cmd.extend(["--upstream-submit", self.upstream_submit])
        if self.upstream_job:
            cmd.extend(["--upstream-job", self.upstream_job])
        if self.upstream_url:
            cmd.extend(["-u", self.upstream_url])

        if self.router_endpoint:
            cmd.extend(["--router-endpoint", self.router_endpoint])
        elif self.zmq_port:
            cmd.extend(["-z", str(self.zmq_port)])

        if self.pub_endpoint:
            cmd.extend(["--pub-endpoint", self.pub_endpoint])
        elif self.pub_port:
            cmd.extend(["-B", str(self.pub_port)])

        if self.config_path:
            cmd.extend(["-c", self.config_path])

        log_info(f"Launching proxy: {' '.join(cmd)}")
        self.log_file = open(self.log_path, "w")
        self.proc = subprocess.Popen(
            cmd,
            stdout=self.log_file,
            stderr=subprocess.STDOUT,
            text=True
        )
        time.sleep(1.0)
        if self.proc.poll() is not None:
            self.log_file.close()
            with open(self.log_path) as f:
                out = f.read()
            raise RuntimeError(f"stratum-zmq-proxy exited immediately with code {self.proc.returncode}:\n{out}")

        log_pass(f"stratum-zmq-proxy running (Upstream: {self.upstream_url}, Downstream ZMQ: {self.zmq_port}, SV1: {self.sv1_port})")

    def print_log_tail(self):
        if os.path.exists(self.log_path):
            with open(self.log_path, "r") as f:
                content = f.read()
            print(f"\n--- stratum-zmq-proxy log tail ---\n{content}\n----------------------------------\n")

    def stop(self):
        if self.proc:
            log_info("Stopping stratum-zmq-proxy...")
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                self.proc.kill()
            self.proc = None
        if self.log_file and not self.log_file.closed:
            self.log_file.close()
