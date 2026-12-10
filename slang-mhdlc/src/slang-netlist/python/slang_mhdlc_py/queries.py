"""Query implementations shared by shell, server and client."""

import pyslang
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


def _instances_under(scope):
    for symbol in scope:
        if symbol.kind == pyslang.ast.SymbolKind.Instance:
            yield symbol
        elif symbol.kind in (pyslang.ast.SymbolKind.GenerateBlock,
                             pyslang.ast.SymbolKind.GenerateBlockArray):
            yield from _instances_under(symbol)


def _walk_instances(instances):
    for instance in instances:
        yield instance
        yield from _walk_instances(_instances_under(instance.body))


def _find_instance(session, path=None):
    compilation = session.require_ast()
    root = compilation.getRoot()
    tops = list(root.topInstances)
    if path is None:
        if len(tops) != 1:
            raise RpcError(
                "invalid_params",
                f"design has {len(tops)} top instances; pass an instance path")
        return tops[0]
    for instance in _walk_instances(tops):
        if str(instance.hierarchicalPath) == path:
            return instance
    raise RpcError("not_found", f"instance not found: {path}")


def _type_text(type_obj):
    if type_obj is None:
        return None
    printer = pyslang.ast.TypePrinter()
    printer.append(type_obj)
    return printer.toString()


def _syntax_text(syntax_node):
    printer = pyslang.syntax.SyntaxPrinter()
    printer.setIncludeTrivia(False)
    printer.print(syntax_node)
    return printer.str()


def _is_empty_expression(expression):
    return expression is None or kind_name(expression.kind) == "EmptyArgument"


def _connection_actual(expression):
    """Expression written at the instantiation site for a port connection.

    Output and inout connections are modelled as an assignment from the
    port to the actual, and elaboration inserts implicit conversions; both
    wrappers have no syntax of their own, so the text must come from the
    expression they hide.
    """
    if kind_name(expression.kind) == "Assignment":
        expression = expression.left
    while (kind_name(expression.kind) == "Conversion"
           and expression.syntax is None):
        expression = expression.operand
    return expression


def ports(session, instance=None):
    if not session.ast_available:
        return _graph_ports(session, instance)
    graph = session.graph
    inst = _find_instance(session, instance)
    inst_path = str(inst.hierarchicalPath)
    connections_by_port = {}
    for connection in inst.portConnections:
        connections_by_port.setdefault(str(connection.port.name), connection)
    nodes_by_path = {}
    for node_obj in graph.find_nodes(f"{inst_path}.*"):
        if kind_name(node_obj.kind) == "Port":
            nodes_by_path[node_obj.path] = node_obj
    items = []
    for port in inst.body.portList:
        connection = connections_by_port.get(str(port.name))
        expression = None if connection is None else connection.expression
        path = f"{inst_path}.{port.name}"
        port_node = nodes_by_path.get(path)
        bounds = None
        width = None
        if port_node is not None:
            port_bounds = port_node.bounds
            bounds = [port_bounds.upper, port_bounds.lower]
            width = port_bounds.upper - port_bounds.lower + 1
        items.append({
            "name": str(port.name),
            "path": path,
            "direction": kind_name(port.direction),
            "width": width,
            "bounds": bounds,
            "type": _type_text(port.type),
            "connected": not _is_empty_expression(expression),
            "node": None if port_node is None else node_ref(graph, port_node),
        })
    return {"ports": items}


def _graph_ports(session, instance):
    graph = session.graph
    if instance is None:
        paths = sorted(node.path for node in graph if node.path)
        if not paths:
            return {"ports": []}
        instance = paths[0].split(".", 1)[0]
    items = []
    for node_obj in graph.find_nodes(f"{instance}.*"):
        if kind_name(node_obj.kind) != "Port":
            continue
        bounds = node_obj.bounds
        items.append({
            "name": str(node_obj.name),
            "path": node_obj.path,
            "direction": kind_name(node_obj.direction),
            "width": bounds.upper - bounds.lower + 1,
            "bounds": [bounds.upper, bounds.lower],
            "type": None,
            "connected": bool(node_obj.in_edges) or bool(node_obj.out_edges),
            "node": node_ref(graph, node_obj),
        })
    items.sort(key=lambda item: item["name"])
    return {"ports": items}


def params(session, instance=None):
    inst = _find_instance(session, instance)
    items = []
    for parameter in inst.body.parameters:
        items.append({
            "name": str(parameter.name),
            "value": str(parameter.value),
            "type": _type_text(parameter.type),
            "is_overridden": bool(parameter.isOverridden),
            "is_local": bool(parameter.isLocalParam),
            "is_port_param": bool(parameter.isPortParam),
            "is_body_param": bool(parameter.isBodyParam),
        })
    return {"params": items}


def connections(session, instance=None):
    inst = _find_instance(session, instance)
    sm = session.require_ast().sourceManager
    items = []
    for connection in inst.portConnections:
        expression = connection.expression
        if not _is_empty_expression(expression):
            expression = _connection_actual(expression)
        actual = None
        location = None
        if not _is_empty_expression(expression):
            actual = _syntax_text(expression.syntax)
            start = expression.sourceRange.start
            location = {
                "file": str(sm.getFileName(start)),
                "line": sm.getLineNumber(start),
                "column": sm.getColumnNumber(start),
            }
        iface_symbol = connection.ifaceConn[0]
        items.append({
            "port": str(connection.port.name),
            "direction": kind_name(connection.port.direction),
            "actual": actual,
            "location": location,
            "iface": None if iface_symbol is None else str(iface_symbol.name),
        })
    return {"connections": items}


def hierarchy(session, scope=None, depth=None, include_interfaces=True,
              limit=DEFAULT_LIMIT, offset=0):
    compilation = session.require_ast()
    if scope is None:
        starts = list(compilation.getRoot().topInstances)
    else:
        starts = [_find_instance(session, scope)]
    instances = []

    def walk(inst, level):
        instances.append({
            "path": str(inst.hierarchicalPath),
            "definition": str(inst.definition.name),
            "is_interface": bool(inst.isInterface),
            "depth": level,
        })
        if depth is not None and level >= depth:
            return
        for symbol in _instances_under(inst.body):
            if not include_interfaces and symbol.isInterface:
                continue
            walk(symbol, level + 1)

    for inst in starts:
        walk(inst, 0)
    window, truncated = _window(instances, limit, offset)
    return {"instances": window, "truncated": truncated}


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
    "ports": ports,
    "params": params,
    "connections": connections,
    "hierarchy": hierarchy,
}
