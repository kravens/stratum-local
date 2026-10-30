import subprocess
import time
import socket
import signal
import os
from framework.constants import STRATUM_LOCALD_BIN, TCP_PORT, DATA_DIR, log_info, log_pass, log_fail

class StratumLocaldProcess:
    def __init__(self, ipc_sock: str, tcp_port: int = TCP_PORT, bin_path: str = STRATUM_LOCALD_BIN, extra_args: list = None):
        self.ipc_sock = ipc_sock
        self.tcp_port = tcp_port
        self.bin_path = bin_path
        self.extra_args = extra_args or []
        self.proc = None
        self.log_path = os.path.join(DATA_DIR, f"stratum-locald-{self.tcp_port}.log")
        self.log_file = None
        self.last_stdout = ""

    def start(self, extra_args: list = None):
        cmd = [
            self.bin_path,
            f"--ipcsocket={self.ipc_sock}",
            f"--listen=tcp://127.0.0.1:{self.tcp_port}"
        ]
        args_to_add = list(extra_args if extra_args is not None else (self.extra_args or []))
        if not any(arg.startswith("--http-port") for arg in args_to_add):
            args_to_add.append("--http-port=0")
        if args_to_add:
            cmd.extend(args_to_add)
        log_info(f"Launching stratum-locald: {' '.join(cmd)}")

        os.makedirs(DATA_DIR, exist_ok=True)
        self.log_file = open(self.log_path, "w+", encoding="utf-8")
        self.proc = subprocess.Popen(cmd, stdout=self.log_file, stderr=subprocess.STDOUT, text=True)

        log_info(f"Waiting for stratum-locald Direct Framed TCP endpoint on port {self.tcp_port}...")
        for _ in range(40):
            if self.proc.poll() is not None:
                self.log_file.flush()
                self.log_file.seek(0)
                output = self.log_file.read()
                raise RuntimeError(f"stratum-locald exited prematurely (code {self.proc.returncode}):\n{output}")
            try:
                with socket.create_connection(("127.0.0.1", self.tcp_port), timeout=0.5):
                    log_pass(f"stratum-locald is listening on Direct Framed TCP port {self.tcp_port}!")
                    return
            except (ConnectionRefusedError, OSError):
                time.sleep(0.2)

        raise RuntimeError(f"stratum-locald failed to listen on port {self.tcp_port} within 8 seconds")

    def get_log(self) -> str:
        if self.log_file:
            self.log_file.flush()
            pos = self.log_file.tell()
            self.log_file.seek(0)
            data = self.log_file.read()
            self.log_file.seek(pos)
            return data
        if os.path.exists(self.log_path):
            with open(self.log_path, "r", encoding="utf-8") as f:
                return f.read()
        return self.last_stdout

    def stop(self):
        if self.proc:
            log_info("Stopping stratum-locald...")
            self.proc.send_signal(signal.SIGINT)
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
            if self.log_file:
                self.log_file.flush()
                self.log_file.seek(0)
                self.last_stdout = self.log_file.read()
                self.log_file.close()
                self.log_file = None
            if self.last_stdout:
                log_info(f"stratum-locald stdout:\n{self.last_stdout}")
            self.proc = None
            log_pass("stratum-locald stopped.")

    def print_log_tail(self):
        log = self.get_log()
        if log:
            tail = log[-2000:]
            print(f"Log tail:\n{tail}")

StratumLocaldDaemon = StratumLocaldProcess
