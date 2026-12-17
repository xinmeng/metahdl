"""Node, edge and target helpers shared by all query front ends."""

import struct

from .protocol import RpcError

NO_FILE = 0xFFFFFFFF


def enum_name(value):
    return getattr(value, "name", str(value).rsplit(".", 1)[-1])


kind_name = enum_name


def file_name(graph, file_index):
    if file_index is None or file_index == NO_FILE:
        return None
    return str(graph.file_table.get_filename(file_index))


def node_location(graph, node):
    pair = node.get_location()
    if pair is None:
        return None
    file_index, line, column = pair
    return {
        "file": file_name(graph, file_index),
        "file_index": file_index,
        "line": line,
        "column": column,
    }


def node_bounds(node):
    bounds = getattr(node, "bounds", None)
    if bounds is None:
        return None
    return [bounds.upper, bounds.lower]


def node_ref(graph, node):
    return {
        "id": node.ID,
        "kind": kind_name(node.kind),
        "path": node.path,
        "bounds": node_bounds(node),
        "location": node_location(graph, node),
    }


def edge_ref(graph, edge):
    symbol = None
    if edge.symbol_path:
        symbol = {"name": edge.symbol_name, "path": edge.symbol_path}
    bounds = edge.bounds
    return {
        "source": node_ref(graph, edge.source),
        "target": node_ref(graph, edge.target),
        "symbol": symbol,
        "bounds": [bounds.upper, bounds.lower] if bounds is not None else None,
        "edge_kind": enum_name(edge.edge_kind),
        "disabled": bool(edge.disabled),
    }


def _overlaps(node, lower, upper):
    bounds = getattr(node, "bounds", None)
    if bounds is None:
        return True
    return bounds.lower <= upper and bounds.upper >= lower


def resolve_target(graph, target):
    if "id" in target:
        node = graph.find_node_by_id(int(target["id"]))
        if node is None:
            raise RpcError("not_found", f"no node with id {target['id']}")
        return [node]
    path = target.get("path")
    if not path:
        raise RpcError("invalid_params", "target needs 'id' or 'path'")
    nodes = graph.find_nodes(path)
    if "range" in target:
        upper, lower = target["range"]
        nodes = [node for node in nodes if _overlaps(node, lower, upper)]
    if not nodes:
        raise RpcError("not_found", f"no node matching {path}")
    return nodes
