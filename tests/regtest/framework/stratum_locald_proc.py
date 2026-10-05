import subprocess
import time
import socket
import signal
from framework.constants import STRATUM_LOCALD_BIN, TCP_PORT, log_info, log_pass, log_fail

class StratumLocaldProcess:
    def __init__(self, ipc_sock: str, tcp_port: int = TCP_PORT, bin_path: str = STRATUM_LOCALD_BIN, extra_args: list = None):
        self.ipc_sock = ipc_sock
        self.tcp_port = tcp_port
        self.bin_path = bin_path
        self.extra_args = extra_args or []
        self.proc = None

    def start(self, extra_args: list = None):
        cmd = [
            self.bin_path,
            f"--ipc-sock={self.ipc_sock}",
            f"--port={self.tcp_port}"
        ]
        args_to_add = list(extra_args if extra_args is not None else (self.extra_args or []))
        if not any(arg.startswith("--http-port") for arg in args_to_add):
            args_to_add.append("--http-port=0")
        if args_to_add:
            cmd.extend(args_to_add)
        log_info(f"Launching stratum-locald: {' '.join(cmd)}")
        self.proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

        log_info(f"Waiting for stratum-locald Direct Framed TCP endpoint on port {self.tcp_port}...")
        for _ in range(40):
            if self.proc.poll() is not None:
                stdout, stderr = self.proc.communicate()
                raise RuntimeError(f"stratum-locald exited prematurely (code {self.proc.returncode}):\n{stderr}\n{stdout}")
            try:
                with socket.create_connection(("127.0.0.1", self.tcp_port), timeout=0.5):
                    log_pass(f"stratum-locald is listening on Direct Framed TCP port {self.tcp_port}!")
                    return
            except (ConnectionRefusedError, OSError):
                time.sleep(0.2)

        raise RuntimeError(f"stratum-locald failed to listen on port {self.tcp_port} within 8 seconds")

    def stop(self):
        if self.proc:
            log_info("Stopping stratum-locald...")
            self.proc.send_signal(signal.SIGINT)
            try:
                stdout, stderr = self.proc.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                stdout, stderr = self.proc.communicate()
            if stdout:
                log_info(f"stratum-locald stdout:\n{stdout}")
            if stderr:
                log_info(f"stratum-locald stderr:\n{stderr}")
            self.proc = None
            log_pass("stratum-locald stopped.")

    def print_log_tail(self):
        if self.proc:
            try:
                stdout, stderr = self.proc.communicate(timeout=1)
                if stdout:
                    print(f"stdout:\n{stdout}")
                if stderr:
                    print(f"stderr:\n{stderr}")
            except Exception:
                pass

StratumLocaldDaemon = StratumLocaldProcess
