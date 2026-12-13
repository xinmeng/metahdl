#!/usr/bin/env python3
"""Build module-dependency DOT graphs from the elaborated instance hierarchy.

Edges are derived from parent-module -> child-module instantiations and
deduplicated; a label xN records how many instantiations collapsed into the
edge. Layout is top-down (`rankdir=TB`) with Graphviz dot.
"""
import collections
import json
import pathlib
import subprocess

ROWS = json.load(open("out/hierarchy.json"))

edges = collections.Counter()
min_depth = {}
stack = []
for row in ROWS:
    depth = row["depth"]
    if depth > 0:
        parent = stack[depth - 1]
        edges[(parent["module"], row["module"])] += 1
    min_depth[row["module"]] = min(min_depth.get(row["module"], 99), depth)
    del stack[depth:]
    stack.append(row)

root = ROWS[0]["module"]
all_nodes = sorted({module for edge in edges for module in edge} | {root})


def write_dot(path, nodes, selected_edges, with_counts, compact=False):
    def display(node):
        if compact and node.startswith("pex16_"):
            return node[len("pex16_"):]
        return node

    lines = [
        "digraph module_deps {",
        "  rankdir=TB;",
        '  graph [bgcolor="white", fontname="Helvetica", nodesep=0.22,'
        ' ranksep=0.55, splines=polyline];',
        '  node [shape=box, style="rounded,filled", fillcolor="#EAF2FB",'
        ' color="#5B7894", fontname="Helvetica", fontsize=10,'
        ' margin="0.08,0.04"];',
        '  edge [color="#6B7B8C", arrowsize=0.6];',
    ]
    for node in nodes:
        attrs = []
        if compact:
            attrs.append(f'label="{display(node)}"')
        if node == root:
            attrs += ['fillcolor="#2F5D8A"', 'fontcolor="white"']
        if attrs:
            lines.append(f'  "{node}" [{", ".join(attrs)}];')
        else:
            lines.append(f'  "{node}";')
    selected_edges = sorted(selected_edges)
    for (upper, lower), count in selected_edges:
        if with_counts and count > 1:
            lines.append(f'  "{upper}" -> "{lower}" [label="x{count}", fontsize=8,'
                         ' fontcolor="#7A8794"];')
        else:
            lines.append(f'  "{upper}" -> "{lower}";')
    lines.append("}")
    pathlib.Path(path).write_text("\n".join(lines) + "\n")


def render(dot_path, jpg_path, dpi):
    subprocess.run(["dot", "-Tjpg", f"-Gdpi={dpi}", dot_path, "-o", jpg_path],
                   check=True)


# Full module dependency graph (437 modules).
write_dot("out/module_dep_full.dot", all_nodes, edges.items(), with_counts=False)
render("out/module_dep_full.dot", "out/module_dep_full.jpg", 96)

# Full graph with compact labels (pex16_ prefix stripped) for readability.
write_dot("out/module_dep_full_compact.dot", all_nodes, edges.items(),
          with_counts=False, compact=True)
subprocess.run(["dot", "-Tjpg", "-Gdpi=110", "-Gnodesep=0.10",
                "-Granksep=0.32", "-Nfontsize=7",
                "out/module_dep_full_compact.dot",
                "-o", "out/module_dep_full_compact.jpg"], check=True)
subprocess.run(["dot", "-Tsvg", "out/module_dep_full_compact.dot",
                "-o", "out/module_dep_full_compact.svg"], check=True)

# Depth-limited top-down views for readability.
for limit in (2, 3):
    nodes = sorted(n for n, d in min_depth.items() if d <= limit)
    node_set = set(nodes)
    sel = {edge: c for edge, c in edges.items()
           if edge[0] in node_set and edge[1] in node_set}
    dot = f"out/module_dep_top{limit}.dot"
    jpg = f"out/module_dep_top{limit}.jpg"
    write_dot(dot, nodes, sel.items(), with_counts=True)
    render(dot, jpg, 150)
    print(f"top{limit}: {len(nodes)} modules, {len(sel)} edges")

print(f"full: {len(all_nodes)} modules, {len(edges)} edges")