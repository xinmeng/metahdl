"""Query implementations shared by shell, server and client."""

import pyslang_netlist

from .noderef import edge_ref, kind_name, node_ref, resolve_target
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


def _sorted_refs(graph, nodes):
    refs = [node_ref(graph, node) for node in nodes]
    refs.sort(key=lambda ref: (ref["path"] or "", ref["id"]))
    return refs


def _in_scope(path, scope):
    return path == scope or path.startswith(scope + ".")


def find(session, pattern=None, regex=None, scope=None, kind=None,
         limit=DEFAULT_LIMIT, offset=0):
    if (pattern is None) == (regex is None):
        raise RpcError("invalid_params",
                       "exactly one of pattern or regex is required")
    graph = session.graph
    candidates = (graph.find_nodes(pattern) if pattern is not None
                  else graph.find_nodes_regex(regex))
    refs = []
    for node in candidates:
        ref = node_ref(graph, node)
        if kind is not None and ref["kind"] != kind:
            continue
        if scope is not None and not _in_scope(ref["path"] or "", scope):
            continue
        refs.append(ref)
    refs.sort(key=lambda ref: (ref["path"] or "", ref["id"]))
    window, truncated = _window(refs, limit, offset)
    return {"nodes": window, "truncated": truncated}


def node(session, target):
    graph = session.graph
    node_obj = resolve_target(graph, target)[0]
    return {
        "node": node_ref(graph, node_obj),
        "in_edges": [edge_ref(graph, edge) for edge in node_obj.in_edges],
        "out_edges": [edge_ref(graph, edge) for edge in node_obj.out_edges],
    }


def drivers(session, target, dedup=False, limit=DEFAULT_LIMIT, offset=0):
    graph = session.graph
    path = target.get("path")
    if not path:
        raise RpcError("invalid_params",
                       "drivers needs a named target with 'path'")
    if graph.lookup(path) is None:
        raise RpcError("not_found", f"no node matching {path}")
    bit_range = target.get("range")
    if dedup:
        if bit_range is not None:
            upper, lower = bit_range
            found = graph.get_drivers(path, lower, upper)
        else:
            found = []
            for node_obj in resolve_target(graph, target):
                found.extend(graph.get_drivers(node_obj))
        unique = {}
        for node_obj in found:
            unique.setdefault(node_obj.ID, node_obj)
        refs = sorted(
            (node_ref(graph, node_obj) for node_obj in unique.values()),
            key=lambda ref: (ref["path"] or "", ref["id"]))
        window, truncated = _window(refs, limit, offset)
        return {"drivers": window, "truncated": truncated}
    if bit_range is not None:
        upper, lower = bit_range
        pairs = graph.get_bit_drivers(path, lower, upper)
    else:
        pairs = graph.get_bit_drivers(path)
    items = [
        {"bounds": [bounds.upper, bounds.lower],
         "driver": node_ref(graph, driver)}
        for bounds, driver in pairs
    ]
    window, truncated = _window(items, limit, offset)
    return {"bits": window, "truncated": truncated}


def fan_out(session, target, scope=None, limit=DEFAULT_LIMIT, offset=0):
    graph = session.graph
    nodes = []
    for node_obj in resolve_target(graph, target):
        nodes.extend(graph.get_comb_fan_out(node_obj))
    unique = {}
    for node_obj in nodes:
        unique.setdefault(node_obj.ID, node_obj)
    refs = _sorted_refs(graph, unique.values())
    if scope is not None:
        refs = [ref for ref in refs if _in_scope(ref["path"] or "", scope)]
    window, truncated = _window(refs, limit, offset)
    return {"nodes": window, "truncated": truncated}


def fan_in(session, target, scope=None, limit=DEFAULT_LIMIT, offset=0):
    graph = session.graph
    nodes = []
    for node_obj in resolve_target(graph, target):
        nodes.extend(graph.get_comb_fan_in(node_obj))
    unique = {}
    for node_obj in nodes:
        unique.setdefault(node_obj.ID, node_obj)
    refs = _sorted_refs(graph, unique.values())
    if scope is not None:
        refs = [ref for ref in refs if _in_scope(ref["path"] or "", scope)]
    window, truncated = _window(refs, limit, offset)
    return {"nodes": window, "truncated": truncated}


def loads(session, target, cone=False, limit=DEFAULT_LIMIT, offset=0):
    if cone:
        return fan_out(session, target, limit=limit, offset=offset)
    graph = session.graph
    grouped = {}
    for node_obj in resolve_target(graph, target):
        for edge in node_obj.out_edges:
            target_node = edge.target
            entry = grouped.setdefault(
                target_node.ID,
                {"node": node_ref(graph, target_node), "edges": []})
            entry["edges"].append(edge_ref(graph, edge))
    items = sorted(grouped.values(),
                   key=lambda item: (item["node"]["path"] or "",
                                     item["node"]["id"]))
    window, truncated = _window(items, limit, offset)
    return {"loads": window, "truncated": truncated}


def _edge_between(graph, source_node, target_node):
    for edge in source_node.out_edges:
        if edge.target.ID == target_node.ID:
            return edge_ref(graph, edge)
    return None


def path(session, **params):
    graph = session.graph
    from_target = params.get("from")
    to_target = params.get("to")
    if from_target is None or to_target is None:
        raise RpcError("invalid_params", "path needs 'from' and 'to'")
    start = resolve_target(graph, from_target)[0]
    end = resolve_target(graph, to_target)[0]
    finder = pyslang_netlist.PathFinder()
    found = (finder.find_comb(start, end)
             if params.get("comb_only") else finder.find(start, end))
    steps = []
    previous = None
    for node_obj in found:
        steps.append({
            "node": node_ref(graph, node_obj),
            "edge": None if previous is None else _edge_between(
                graph, previous, node_obj),
        })
        previous = node_obj
    return {"path": steps}


def sensitivity(session, target):
    graph = session.graph
    seen = set()
    sources = []
    for node_obj in resolve_target(graph, target):
        for source, edge_kind in graph.get_sensitivity(node_obj):
            key = (source.ID, kind_name(edge_kind))
            if key in seen:
                continue
            seen.add(key)
            sources.append({"node": node_ref(graph, source),
                            "edge_kind": kind_name(edge_kind)})
    return {"sources": sources}


def constant_drivers(session, target):
    graph = session.graph
    items = []
    seen = set()
    for node_obj in resolve_target(graph, target):
        for constant in graph.get_constant_drivers(node_obj):
            if constant.ID in seen:
                continue
            seen.add(constant.ID)
            items.append({
                "value": str(constant.value),
                "width": constant.width,
                "node": node_ref(graph, constant),
            })
    return {"constants": items}


def comb_loops(session, limit=DEFAULT_LIMIT, offset=0):
    graph = session.graph
    found = pyslang_netlist.CombLoops(graph).get_all_loops()
    loops = [[node_ref(graph, node_obj) for node_obj in loop]
             for loop in found]
    window, truncated = _window(loops, limit, offset)
    return {"loops": window, "truncated": truncated}


def registers(session, scope=None, name=None, limit=DEFAULT_LIMIT, offset=0):
    graph = session.graph
    refs = []
    for node_obj in graph.filter_nodes(pyslang_netlist.NodeKind.State):
        ref = node_ref(graph, node_obj)
        if scope is not None and not _in_scope(ref["path"] or "", scope):
            continue
        if name is not None and not _glob(ref["path"] or "", name):
            continue
        refs.append(ref)
    refs.sort(key=lambda ref: (ref["path"] or "", ref["id"]))
    window, truncated = _window(refs, limit, offset)
    return {"nodes": window, "truncated": truncated}


def _glob(text, pattern):
    from fnmatch import fnmatchcase
    return fnmatchcase(text, pattern)


METHODS = {
    "status": status,
    "find": find,
    "node": node,
    "drivers": drivers,
    "loads": loads,
    "fan_in": fan_in,
    "fan_out": fan_out,
    "path": path,
    "sensitivity": sensitivity,
    "constant_drivers": constant_drivers,
    "comb_loops": comb_loops,
    "registers": registers,
}
