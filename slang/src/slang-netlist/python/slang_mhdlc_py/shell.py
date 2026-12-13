"""Interactive REPL front end (local or remote)."""

import contextlib
import json
import os

from . import fmt, queries

HELPER_NAMES = tuple(queries.METHODS)


def _make_helpers(call):
    def make(name):
        def helper(**params):
            result = call(name, **params)
            print(fmt.render(name, result))
            return result

        helper.__name__ = name
        helper.__doc__ = f"Run the {name!r} query and print the result."
        return helper

    return {name: make(name) for name in HELPER_NAMES}


def _banner(session):
    counts = f"nodes={session.graph.num_nodes()} edges={session.graph.num_edges()}"
    return (
        "slang-mhdlc-py interactive shell\n"
        f"design: {counts}, ast={'yes' if session.ast_available else 'no'}\n"
        "helpers: " + ", ".join(HELPER_NAMES) + "\n"
        "objects: s (session), graph, compilation, analysis_manager, driver\n"
    )


def _repl(namespace, opts, banner):
    if not getattr(opts, "plain", False):
        try:
            from IPython import embed
        except ImportError:
            pass
        else:
            embed(user_ns=namespace, banner1=banner, exit_msg="")
            return 0

    import code
    import readline

    history = os.path.expanduser(
        getattr(opts, "history", None) or "~/.slang-mhdlc-py_history")
    with contextlib.suppress(OSError):
        readline.read_history_file(history)
    try:
        code.interact(banner=banner, local=namespace, exitmsg="")
    finally:
        with contextlib.suppress(OSError):
            readline.write_history_file(history)
    return 0


def run_local(session, opts):
    def call(name, **params):
        return queries.METHODS[name](session, **params)

    namespace = {
        "s": session,
        "graph": session.graph,
        "compilation": session.compilation,
        "analysis_manager": session.analysis_manager,
        "driver": session.driver,
    }
    namespace.update(_make_helpers(call))
    return _repl(namespace, opts, _banner(session))


def run_remote(socket_path, opts):
    from .client import RemoteSession

    remote = RemoteSession(socket_path)

    def call(name, **params):
        return remote.call(name, **params)

    namespace = {"s": remote}
    namespace.update(_make_helpers(call))
    banner = ("slang-mhdlc-py remote shell\n"
              f"socket: {socket_path}\n"
              "helpers: " + ", ".join(HELPER_NAMES) + "\n")
    try:
        return _repl(namespace, opts, banner)
    finally:
        remote.close()
