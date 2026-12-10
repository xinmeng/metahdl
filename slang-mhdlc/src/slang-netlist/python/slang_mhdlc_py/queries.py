"""Query implementations shared by shell, server and client."""

from .protocol import PROTOCOL_VERSION, RpcError

DEFAULT_LIMIT = 1000


def _window(items, limit, offset=0):
    window = items[offset:offset + limit]
    return window, offset + len(window) < len(items)


def _top_names(session):
    if not session.ast_available:
        return None
    return [str(instance.name)
            for instance in session.compilation.getRoot().topInstances]


def status(session):
    return {
        "protocol": PROTOCOL_VERSION,
        "top": _top_names(session),
        "ast_available": session.ast_available,
        "counts": {
            "nodes": session.graph.num_nodes(),
            "edges": session.graph.num_edges(),
        },
        "build_options": {
            "resolve_assign_bits": session.options.resolve_assign_bits,
            "prop_cuts_across_ports": session.options.prop_cuts_across_ports,
            "expand_operations": session.options.expand_operations,
            "black_boxes": list(session.options.black_boxes),
        },
        "timings": {name: round(seconds, 3)
                    for name, seconds in session.timings.items()},
    }


METHODS = {
    "status": status,
}
