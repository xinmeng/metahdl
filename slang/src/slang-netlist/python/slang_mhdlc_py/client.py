"""Synchronous RPC client for the slang-mhdlc-py server."""

import json
import socket

from .protocol import PROTOCOL_VERSION, RpcError


class RemoteSession:
    def __init__(self, socket_path):
        self._socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self._socket.connect(socket_path)
        self._reader = self._socket.makefile("rb")
        self._next_id = 0
        status = self.call("status")
        version = status.get("protocol") if isinstance(status, dict) else None
        if version != PROTOCOL_VERSION:
            self.close()
            raise RpcError(
                "internal",
                f"protocol mismatch: server={version} "
                f"client={PROTOCOL_VERSION}")

    def call(self, method, **params):
        self._next_id += 1
        request = {"id": self._next_id, "method": method, "params": params}
        self._socket.sendall(json.dumps(request).encode() + b"\n")
        line = self._reader.readline()
        if not line:
            raise RpcError("internal", "server closed the connection")
        response = json.loads(line)
        if not response.get("ok"):
            error = response.get("error") or {}
            raise RpcError(error.get("code", "internal"),
                           error.get("message", "unknown error"))
        return response.get("result")

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        return lambda **params: self.call(name, **params)

    def close(self):
        self._reader.close()
        self._socket.close()


def one_shot(socket_path, method, params_json):
    import sys
    try:
        params = json.loads(params_json) if params_json else {}
    except json.JSONDecodeError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    remote = RemoteSession(socket_path)
    try:
        result = remote.call(method, **params)
    except RpcError as error:
        print(json.dumps({"ok": False,
                          "error": {"code": error.code,
                                    "message": error.message}},
                         indent=2), file=sys.stderr)
        return 1
    finally:
        remote.close()
    print(json.dumps(result, indent=2))
    return 0
