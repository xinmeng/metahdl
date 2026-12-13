"""Start a real server process and speak NDJSON to it."""

import json
import os
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

FIXTURES = Path(__file__).resolve().parent / "fixtures"


def rpc(socket_path, method, params=None, req_id=1):
    payload = json.dumps({"id": req_id, "method": method,
                          "params": params or {}})
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.connect(socket_path)
        sock.sendall(payload.encode() + b"\n")
        reader = sock.makefile("rb")
        return json.loads(reader.readline())


class ServerTest(unittest.TestCase):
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
        line = cls.proc.stdout.readline()
        cls.ready = json.loads(line)
        assert cls.ready["event"] == "ready", line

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

    def test_ready_line(self):
        self.assertEqual(self.ready["protocol"], 1)
        self.assertTrue(os.path.exists(self.socket_path))

    def test_status(self):
        response = rpc(self.socket_path, "status")
        self.assertTrue(response["ok"])
        self.assertGreater(response["result"]["counts"]["nodes"], 0)

    def test_query(self):
        response = rpc(self.socket_path, "drivers",
                       {"target": {"path": "top.u_mid.o0"}})
        self.assertTrue(response["ok"])
        self.assertGreaterEqual(len(response["result"]["bits"]), 1)

    def test_unknown_method(self):
        response = rpc(self.socket_path, "no_such_method")
        self.assertFalse(response["ok"])
        self.assertEqual(response["error"]["code"], "invalid_params")

    def test_bad_json(self):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.connect(self.socket_path)
            sock.sendall(b"{not json\n")
            reader = sock.makefile("rb")
            response = json.loads(reader.readline())
        self.assertFalse(response["ok"])
        self.assertIsNone(response["id"])

    def test_eval_disabled_by_default(self):
        response = rpc(self.socket_path, "eval", {"expr": "1 + 1"})
        self.assertFalse(response["ok"])
        self.assertEqual(response["error"]["code"], "eval_disabled")

    def test_oversized_line_rejected(self):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.connect(self.socket_path)
            sock.sendall(b"{" + b" " * (16 * 1024 * 1024) + b"}\n")
            reader = sock.makefile("rb")
            response = json.loads(reader.readline())
        self.assertFalse(response["ok"])
        self.assertEqual(response["error"]["code"], "invalid_params")
        response = rpc(self.socket_path, "status")
        self.assertTrue(response["ok"])

    def test_socket_path_not_a_socket(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "not_a_socket")
            Path(path).write_text("keep me")
            result = subprocess.run(
                [sys.executable, "-m", "slang_mhdlc_py",
                 str(FIXTURES / "basic.sv"),
                 "--server", "--socket", path],
                capture_output=True, text=True, timeout=180)
            self.assertEqual(result.returncode, 1)
            self.assertEqual(Path(path).read_text(), "keep me")

    def test_drivers_range_wire(self):
        response = rpc(self.socket_path, "drivers",
                       {"target": {"path": "top.u_mid.o0"},
                        "range": [7, 0]})
        self.assertTrue(response["ok"])
        self.assertGreaterEqual(len(response["result"]["bits"]), 1)

    def test_concurrent_clients(self):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as first, \
                socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as second:
            first.connect(self.socket_path)
            second.connect(self.socket_path)
            first_reader = first.makefile("rb")
            second_reader = second.makefile("rb")
            first.sendall(json.dumps(
                {"id": 1, "method": "status", "params": {}}).encode() + b"\n")
            second.sendall(json.dumps(
                {"id": 2, "method": "drivers",
                 "params": {"target": {"path": "top.u_mid.o0"}}}).encode()
                + b"\n")
            first_response = json.loads(first_reader.readline())
            second_response = json.loads(second_reader.readline())
        self.assertTrue(first_response["ok"])
        self.assertEqual(first_response["id"], 1)
        self.assertTrue(second_response["ok"])
        self.assertEqual(second_response["id"], 2)

    def test_sigterm_cleanup(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "term.sock")
            proc = subprocess.Popen(
                [sys.executable, "-m", "slang_mhdlc_py",
                 str(FIXTURES / "basic.sv"),
                 "--server", "--socket", path],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            try:
                ready = json.loads(proc.stdout.readline())
                self.assertEqual(ready["event"], "ready")
                time.sleep(0.2)
                proc.terminate()
                proc.wait(timeout=15)
                self.assertEqual(proc.returncode, 0)
                self.assertFalse(os.path.exists(path))
            finally:
                if proc.poll() is None:
                    proc.kill()
                proc.stdout.close()
                proc.stderr.close()

    def test_zz_shutdown(self):
        response = rpc(self.socket_path, "shutdown")
        self.assertTrue(response["ok"])
        deadline = time.time() + 15
        while time.time() < deadline and self.proc.poll() is None:
            time.sleep(0.1)
        self.assertIsNotNone(self.proc.poll())
        self.assertFalse(os.path.exists(self.socket_path))


if __name__ == "__main__":
    unittest.main()
