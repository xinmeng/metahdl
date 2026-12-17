"""Client library and one-shot CLI against a live server."""

import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path

from slang_mhdlc_py.client import RemoteSession
from slang_mhdlc_py.protocol import RpcError

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class ClientTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.socket_path = os.path.join(cls.tmp.name, "design.sock")
        env = os.environ.copy()
        cls.proc = subprocess.Popen(
            [sys.executable, "-m", "slang_mhdlc_py",
             str(FIXTURES / "basic.sv"),
             "--server", "--socket", cls.socket_path],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
        cls.ready = json.loads(cls.proc.stdout.readline())

    @classmethod
    def tearDownClass(cls):
        if cls.proc.poll() is None:
            cls.proc.terminate()
            try:
                cls.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                cls.proc.kill()
        cls.proc.stdout.close()
        cls.proc.stderr.close()
        cls.tmp.cleanup()

    def test_remote_session(self):
        remote = RemoteSession(self.socket_path)
        try:
            result = remote.status()
            self.assertEqual(result["protocol"], 1)
            drivers = remote.drivers(target={"path": "top.u_mid.o0"})
            self.assertGreaterEqual(len(drivers["bits"]), 1)
        finally:
            remote.close()

    def test_one_shot_cli(self):
        result = subprocess.run(
            [sys.executable, "-m", "slang_mhdlc_py",
             "--attach", self.socket_path, "status"],
            capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        payload = json.loads(result.stdout)
        self.assertGreater(payload["counts"]["nodes"], 0)

    def test_remote_shell(self):
        result = subprocess.run(
            [sys.executable, "-m", "slang_mhdlc_py",
             "--attach", self.socket_path, "--interactive", "--plain"],
            input="status()\n", capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("remote shell", result.stderr)

    def test_protocol_mismatch(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "fake.sock")
            server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            server.bind(path)
            server.listen(1)

            def serve_once():
                conn, _ = server.accept()
                with conn:
                    reader = conn.makefile("rb")
                    request = json.loads(reader.readline())
                    conn.sendall(json.dumps({
                        "id": request["id"],
                        "ok": True,
                        "result": {"protocol": 999},
                    }).encode() + b"\n")

            thread = threading.Thread(target=serve_once, daemon=True)
            thread.start()
            try:
                with self.assertRaises(RpcError) as caught:
                    RemoteSession(path)
                self.assertIn("protocol", str(caught.exception))
            finally:
                server.close()


if __name__ == "__main__":
    unittest.main()
