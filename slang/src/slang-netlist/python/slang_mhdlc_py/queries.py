"""Query implementations shared by shell, server and client."""

import re
from fnmatch import fnmatchcase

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


def _tool_version():
    from importlib.metadata import PackageNotFoundError, version
    try:
        return version("slang-netlist")
    except PackageNotFoundError:
        return "unknown"


def status(session):
    return {
        "protocol": PROTOCOL_VERSION,
        "tool_version": _tool_version(),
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
        "elapsed_seconds": round(sum(session.timings.values()), 3),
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


def drivers(session, target, range=None, dedup=False, limit=DEFAULT_LIMIT,
            offset=0):
    graph = session.graph
    path = target.get("path")
    if path is None and "id" in target:
        node_obj = graph.find_node_by_id(int(target["id"]))
        if node_obj is None:
            raise RpcError("not_found", f"no node with id {target['id']}")
        path = node_obj.path
        if not path:
            raise RpcError("invalid_params",
                           "target node has no hierarchical path")
    if not path:
        raise RpcError("invalid_params", "drivers needs a named target")
    if graph.lookup(path) is None:
        raise RpcError("not_found", f"no node matching {path}")
    bit_range = range if range is not None else target.get("range")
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


def _direction_name(port):
    direction = getattr(port, "direction", None)
    return None if direction is None else kind_name(direction)


def _port_type_text(port):
    type_obj = getattr(port, "type", None)
    if type_obj is not None:
        return _type_text(type_obj)
    interface_def = getattr(port, "interfaceDef", None)
    return None if interface_def is None else str(interface_def.name)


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
            "direction": _direction_name(port),
            "width": width,
            "bounds": bounds,
            "type": _port_type_text(port),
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
            syntax = expression.syntax
            if syntax is not None:
                actual = _syntax_text(syntax)
                start = expression.sourceRange.start
                if start:
                    location = {
                        "file": str(sm.getFileName(start)),
                        "line": sm.getLineNumber(start),
                        "column": sm.getColumnNumber(start),
                    }
        iface_symbol = connection.ifaceConn[0]
        if actual is None and iface_symbol is not None:
            actual = str(iface_symbol.name)
        items.append({
            "port": str(connection.port.name),
            "direction": _direction_name(connection.port),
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


def _loc_dict(sm, loc):
    if loc is None or not loc:
        return None
    return {
        "file": str(sm.getFileName(loc)),
        "line": sm.getLineNumber(loc),
        "column": sm.getColumnNumber(loc),
    }


def _range_text(sm, source_range):
    start = source_range.start
    end = source_range.end
    text = str(sm.getSourceText(start.buffer))
    piece = text[start.offset:end.offset]
    if piece:
        return piece
    orig_start = sm.getFullyOriginalLoc(start)
    orig_end = sm.getFullyOriginalLoc(end)
    text = str(sm.getSourceText(orig_start.buffer))
    return text[orig_start.offset:orig_end.offset]


def _offset_of(text, line, column):
    if line < 1:
        raise RpcError("invalid_params", "line is 1-based")
    offset = 0
    current = 1
    while current < line:
        newline = text.find("\n", offset)
        if newline < 0:
            raise RpcError("invalid_params", "line out of range")
        offset = newline + 1
        current += 1
    return offset + column


def _macro_definitions(session):
    sm = session.require_ast().sourceManager
    definitions = {}
    for tree in session.syntax_trees:
        for macro in tree.get_defined_macros():
            location = macro.directive.location
            if not sm.isFileLoc(location):
                continue
            name = str(macro.name.valueText)
            definitions.setdefault(name, []).append(location)
    return definitions


def _definition_before(sm, definitions, name, call_site):
    found = None
    for loc in definitions.get(name, ()):
        try:
            before = sm.isBeforeInCompilationUnit(loc, call_site)
        except Exception:
            before = None
        if before:
            found = loc
    return _loc_dict(sm, sm.getFullyOriginalLoc(found)) if found else None


def _macro_chain(session, loc):
    sm = session.require_ast().sourceManager
    definitions = _macro_definitions(session)
    chain = []
    current = loc
    for _ in range(64):
        if not (sm.isMacroLoc(current) or sm.isMacroArgLoc(current)):
            break
        if sm.isMacroArgLoc(current):
            current = sm.getExpansionLoc(current)
            continue
        name = str(sm.getMacroName(current))
        call_range = sm.getExpansionRange(current)
        written = sm.getFullyOriginalLoc(call_range.start)
        expanded = sm.getFullyExpandedLoc(call_range.start)
        chain.append({
            "macro": name,
            "call_site": _loc_dict(sm, written),
            "expanded_at": _loc_dict(sm, expanded),
            "call_text": _range_text(sm, call_range),
            "definition": _definition_before(sm, definitions, name,
                                             call_range.start),
        })
        current = sm.getExpansionLoc(current)
    return chain


def _expanded_definitions(session):
    sm = session.source_manager
    keys = set()
    for tree in session.syntax_trees:
        for ref in tree.get_macro_refs():
            loc = ref.definition.directive.location
            keys.add((str(loc.buffer), loc.offset))
    return keys


def _body_call_text(body, start):
    text = str(body[start].rawText)
    depth = 0
    for token in body[start + 1:]:
        raw = str(token.rawText)
        text += raw
        if raw == "(":
            depth += 1
        elif raw == ")":
            depth -= 1
            if depth == 0:
                break
    return text


def _nested_uses(session, definitions, expanded_defs):
    sm = session.source_manager
    for tree in session.syntax_trees:
        for macro in tree.get_defined_macros():
            def_loc = macro.directive.location
            if not sm.isFileLoc(def_loc):
                continue
            if (str(def_loc.buffer), def_loc.offset) not in expanded_defs:
                continue
            body = list(macro.body)
            for index, token in enumerate(body):
                if token.kind != pyslang.parsing.TokenKind.Directive:
                    continue
                name = _usage_macro_name(token)
                if name not in definitions:
                    continue
                yield {
                    "name": name,
                    "token": token,
                    "enclosing": str(macro.name.valueText),
                    "call_text": _body_call_text(body, index),
                }


def _usage_ref_at(session, buffer_id, offset):
    for tree in session.syntax_trees:
        for ref in tree.get_macro_refs():
            if ref.syntax.kind != pyslang.syntax.SyntaxKind.MacroUsage:
                continue
            source_range = ref.syntax.sourceRange
            if source_range.start.buffer != buffer_id:
                continue
            if source_range.start.offset <= offset < source_range.end.offset:
                return ref
    return None


def macros(session, file=None):
    session.require_ast()
    sm = session.source_manager
    items = []
    seen = set()
    for tree in session.syntax_trees:
        for macro in tree.get_defined_macros():
            loc = macro.directive.location
            if not sm.isFileLoc(loc):
                continue
            name = str(macro.name.valueText)
            path = str(sm.getFileName(loc))
            if file is not None and not fnmatchcase(path, file):
                continue
            key = (name, path, sm.getLineNumber(loc))
            if key in seen:
                continue
            seen.add(key)
            items.append({
                "name": name,
                "file": path,
                "line": sm.getLineNumber(loc),
                "column": sm.getColumnNumber(loc),
                "text": _syntax_text(macro),
            })
    items.sort(key=lambda item: (item["file"], item["line"]))
    return {"macros": items}


def _matcher(pattern, match):
    if match == "wildcard":
        return lambda name: fnmatchcase(name, pattern)
    if match == "regex":
        compiled = re.compile(pattern)
        return lambda name: compiled.fullmatch(name) is not None
    raise RpcError("invalid_params", "match must be 'wildcard' or 'regex'")


def _usage_macro_name(token):
    # Macro-usage tokens keep the leading backtick in valueText
    # (Preprocessor::findMacro strips it the same way).
    name = str(token.valueText)
    if name.startswith("`"):
        name = name[1:]
    if name.startswith("\\"):
        name = name[1:]
    return name


def scan_macro_uses(session, pattern, match="wildcard", file=None,
                    nested="exclude", limit=DEFAULT_LIMIT, offset=0):
    if nested not in ("exclude", "only", "include"):
        raise RpcError("invalid_params",
                       "nested must be 'exclude', 'only' or 'include'")
    session.require_ast()
    sm = session.source_manager
    matches = _matcher(pattern, match)
    items = []
    seen = set()

    def add(name, written, definition, call_text, is_nested, enclosing):
        path = str(sm.getFileName(written))
        if file is not None and not fnmatchcase(path, file):
            return
        key = (name, path, sm.getLineNumber(written),
               sm.getColumnNumber(written),
               None if definition is None else definition["line"])
        if key in seen:
            return
        seen.add(key)
        items.append({
            "name": name,
            "call_site": {
                "file": path,
                "line": sm.getLineNumber(written),
                "column": sm.getColumnNumber(written),
            },
            "definition": definition,
            "call_text": call_text,
            "nested": is_nested,
            "enclosing_macro": enclosing,
        })

    for tree in session.syntax_trees:
        for ref in tree.get_macro_refs():
            if ref.syntax.kind != pyslang.syntax.SyntaxKind.MacroUsage:
                continue
            usage = ref.syntax.directive.location
            name = _usage_macro_name(ref.syntax.directive)
            if not matches(name):
                continue
            is_nested = bool(sm.isMacroLoc(usage) or sm.isMacroArgLoc(usage))
            if nested == "exclude" and is_nested:
                continue
            if nested == "only" and not is_nested:
                continue
            written = sm.getFullyOriginalLoc(usage)
            definition = ref.definition.directive.location
            definition_dict = _loc_dict(
                sm, sm.getFullyOriginalLoc(definition))
            add(name, written, definition_dict, _syntax_text(ref.syntax),
                is_nested,
                str(sm.getMacroName(usage)) if is_nested else None)

    if nested != "exclude":
        definitions = _macro_definitions(session)
        expanded = _expanded_definitions(session)
        for use in _nested_uses(session, definitions, expanded):
            if not matches(use["name"]):
                continue
            written = use["token"].location
            definition = _definition_before(sm, definitions, use["name"],
                                            written)
            add(use["name"], written, definition, use["call_text"], True,
                use["enclosing"])

    items.sort(key=lambda item: (item["call_site"]["file"],
                                 item["call_site"]["line"],
                                 item["call_site"]["column"]))
    window, truncated = _window(items, limit, offset)
    return {"uses": window, "truncated": truncated}


def macro_expansion_at(session, file, line, column=0):
    sm = session.source_manager
    buffer_id = session.buffer_id_for_path(file)
    text = str(sm.getSourceText(buffer_id))
    offset = _offset_of(text, line, column)
    ref = _usage_ref_at(session, buffer_id, offset)
    if ref is None:
        return {"is_macro": False, "chain": []}
    definitions = _macro_definitions(session)
    name = _usage_macro_name(ref.syntax.directive)
    loc = ref.syntax.directive.location
    chain = [{
        "macro": name,
        "call_site": _loc_dict(sm, sm.getFullyOriginalLoc(loc)),
        "expanded_at": _loc_dict(sm, sm.getFullyExpandedLoc(loc)),
        "call_text": _syntax_text(ref.syntax),
        "definition": _definition_before(sm, definitions, name, loc),
    }]
    return {"is_macro": True, "chain": chain}


def where(session, target):
    graph = session.graph
    node_obj = resolve_target(graph, target)[0]
    ref = node_ref(graph, node_obj)
    if not session.ast_available:
        return {"node": ref, "source": ref["location"], "macro": None}
    sm = session.source_manager
    loc = node_obj.get_source_location()
    if loc is None or not loc:
        return {"node": ref, "source": ref["location"], "macro": None}
    chain = _macro_chain(session, loc)
    source = _loc_dict(sm, sm.getFullyExpandedLoc(loc) if chain else loc)
    return {"node": ref, "source": source, "macro": chain or None}


def source_at(session, file, line, column=0, radius=0):
    sm = session.source_manager
    buffer_id = session.buffer_id_for_path(file)
    text = str(sm.getSourceText(buffer_id))
    lines = text.splitlines()
    if line < 1 or line > len(lines) + 1:
        raise RpcError("invalid_params", "line out of range")
    low = max(0, line - 1 - radius)
    high = min(len(lines), line + radius)
    return {"text": "\n".join(lines[low:high])}


def print_syntax(session, scope=None, expand_macros=True):
    session.require_ast()
    printer = pyslang.syntax.SyntaxPrinter(session.source_manager)
    printer.setExpandMacros(bool(expand_macros))
    printer.setIncludeTrivia(True)
    node = None
    if scope is not None:
        inst = _find_instance(session, scope)
        node = inst.definition.syntax
        if node is None:
            node = inst.syntax
    if node is not None:
        printer.print(node)
    else:
        for tree in session.syntax_trees:
            printer.print(tree)
    return {"text": printer.str()}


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
    "macros": macros,
    "scan_macro_uses": scan_macro_uses,
    "macro_expansion_at": macro_expansion_at,
    "where": where,
    "source_at": source_at,
    "print_syntax": print_syntax,
}
