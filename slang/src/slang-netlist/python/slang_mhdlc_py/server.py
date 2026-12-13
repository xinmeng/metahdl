"""NDJSON RPC server over a Unix domain socket (optional TCP)."""

import contextlib
import json
import os
import signal
import socketserver
import stat
import sys
import threading

from . import queries
from .protocol import PROTOCOL_VERSION, RpcError

MAX_LINE_BYTES = 16 * 1024 * 1024


class _State:
    def __init__(self, session, allow_eval):
        self.session = session
        self.allow_eval = allow_eval
        self.lock = threading.Lock()
        self.servers = []


def _eval_namespace(session):
    return {
        "s": session,
        "graph": session.graph,
        "compilation": session.compilation,
        "analysis_manager": session.analysis_manager,
        "driver": session.driver,
        "queries": queries,
    }


def _dispatch(state, request):
    method = request.get("method")
    params = request.get("params") or {}
    if not isinstance(params, dict):
        raise RpcError("invalid_params", "params must be an object")
    if method == "shutdown":
        return {"ok": True, "__shutdown": True}
    if method == "eval":
        if not state.allow_eval:
            raise RpcError("eval_disabled",
                           "eval is disabled; start with --allow-eval")
        expression = params.get("expr", "")
        with state.lock:
            value = eval(expression, _eval_namespace(state.session))  # noqa: S307
        try:
            json.dumps(value)
            return {"result": value}
        except TypeError:
            return {"result": repr(value)}
    func = queries.METHODS.get(method)
    if func is None:
        raise RpcError("invalid_params", f"unknown method: {method}")
    with state.lock:
        return {"result": func(state.session, **params)}


class _Handler(socketserver.StreamRequestHandler):
    def handle(self):
        while True:
            line = self.rfile.readline(MAX_LINE_BYTES + 1)
            if not line:
                return
            if len(line) > MAX_LINE_BYTES:
                if not line.endswith(b"\n"):
                    while True:
                        chunk = self.rfile.readline(MAX_LINE_BYTES)
                        if not chunk or chunk.endswith(b"\n"):
                            break
                response = {"id": None, "ok": False,
                            "error": {"code": "invalid_params",
                                      "message": "request line exceeds 16MB limit"}}
                self.wfile.write(json.dumps(response).encode() + b"\n")
                self.wfile.flush()
                continue
            if not line.strip():
                continue
            req_id = None
            shutdown = False
            try:
                request = json.loads(line)
                req_id = request.get("id")
                payload = _dispatch(self.server.state, request)
                shutdown = payload.pop("__shutdown", False)
                response = {"id": req_id, "ok": True, **payload}
            except RpcError as error:
                response = {"id": req_id, "ok": False,
                            "error": {"code": error.code,
                                      "message": error.message}}
            except (json.JSONDecodeError, TypeError, ValueError) as error:
                response = {"id": req_id, "ok": False,
                            "error": {"code": "invalid_params",
                                      "message": str(error)}}
            except Exception as error:  # noqa: BLE001
                response = {"id": req_id, "ok": False,
                            "error": {"code": "internal",
                                      "message": str(error)}}
            self.wfile.write(json.dumps(response).encode() + b"\n")
            self.wfile.flush()
            if shutdown:
                for server in self.server.state.servers:
                    threading.Timer(0.1, server.shutdown).start()


class _UnixServer(socketserver.ThreadingUnixStreamServer):
    daemon_threads = True

    def __init__(self, path, state):
        self.state = state
        super().__init__(path, _Handler)


class _TcpServer(socketserver.ThreadingTCPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address, state):
        self.state = state
        super().__init__(address, _Handler)


def _socket_is_live(path):
    import socket
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.connect(path)
        return True
    except OSError:
        return False


def _prepare_socket_path(path):
    directory = os.path.dirname(os.path.abspath(path))
    os.makedirs(directory, mode=0o700, exist_ok=True)
    if not os.path.lexists(path):
        return
    if _socket_is_live(path):
        raise RuntimeError(f"another server is already listening on {path}")
    try:
        mode = os.lstat(path).st_mode
    except OSError as error:
        raise RuntimeError(f"cannot inspect {path}: {error}") from error
    if not stat.S_ISSOCK(mode):
        raise RuntimeError(f"{path} exists and is not a socket")
    os.unlink(path)


def serve(session, opts):
    path = opts.socket
    if not path:
        print("error: --server requires --socket PATH", file=sys.stderr)
        return 1
    try:
        _prepare_socket_path(path)
    except RuntimeError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    state = _State(session, opts.allow_eval)
    unix_server = _UnixServer(path, state)
    state.servers.append(unix_server)

    if opts.listen:
        host, _, port = opts.listen.rpartition(":")
        tcp_server = _TcpServer((host or "127.0.0.1", int(port)), state)
        state.servers.append(tcp_server)
        threading.Thread(target=tcp_server.serve_forever,
                         daemon=True).start()

    os.chmod(path, 0o600)
    print(json.dumps({
        "event": "ready",
        "socket": os.path.abspath(path),
        "pid": os.getpid(),
        "protocol": PROTOCOL_VERSION,
    }), flush=True)

    def stop(signum, frame):
        raise KeyboardInterrupt

    signal.signal(signal.SIGTERM, stop)

    try:
        unix_server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        for server in state.servers:
            server.server_close()
        with contextlib.suppress(FileNotFoundError):
            os.unlink(path)
    return 0
