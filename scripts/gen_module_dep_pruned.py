#!/usr/bin/env python3
"""Module dependency graph with building blocks pruned from the drawing.

A module is treated as a reusable building block when either its in-degree
(number of distinct parent modules) or its total instantiation count is high.
Such modules are omitted from the rendered graph and all their incident edges
are dropped, but every edge and both metrics stay recorded in CSV output.
Subtrees that lose their only path from the top module as a result are omitted
too, so the drawing keeps the top module as its single root.

The drawing aspect ratio (width:height) is chosen by the script inside the
requested range and rank separation is calibrated automatically via
`dot -Tplain` (width is fixed by the layered layout).

Usage:
  python3 gen_module_dep_pruned.py [--min-indeg 4] [--min-inst 20]
                                  [--min-ratio 2.0] [--max-ratio 2.5]
                                  [--dpi 72]
"""
import argparse
import collections
import csv
import json
import pathlib
import subprocess

ap = argparse.ArgumentParser()
ap.add_argument("--min-indeg", type=int, default=4)
ap.add_argument("--min-inst", type=int, default=20)
ap.add_argument("--min-ratio", type=float, default=2.0)
ap.add_argument("--max-ratio", type=float, default=2.5)
ap.add_argument("--dpi", type=int, default=72)
args = ap.parse_args()

if not (0 < args.min_ratio < args.max_ratio):
    raise SystemExit("invalid aspect-ratio range")

rows = json.load(open("out/hierarchy.json"))

edges = collections.Counter()          # (upper_module, lower_module) -> instance count
stack = []
for row in rows:
    depth = row["depth"]
    if depth > 0:
        edges[(stack[depth - 1]["module"], row["module"])] += 1
    del stack[depth:]
    stack.append(row)

parents = collections.defaultdict(set)
instances = collections.Counter()
for (upper, lower), count in edges.items():
    parents[lower].add(upper)
    instances[lower] += count
indegree = {module: len(ps) for module, ps in parents.items()}
all_modules = sorted(set(indegree) | {u for u, _ in edges})
root = rows[0]["module"]


def is_block(module):
    return (indegree.get(module, 0) >= args.min_indeg
            or instances.get(module, 0) >= args.min_inst)


blocks = {m for m in all_modules if is_block(m)}

# Complete dependency records: building blocks are retained here.
with open("out/module_dep_records.csv", "w", newline="") as f:
    w = csv.writer(f)
    w.writerow(["upper_module", "lower_module", "instances",
                "lower_in_degree", "lower_total_instances",
                "lower_is_building_block"])
    for (upper, lower), count in sorted(edges.items()):
        w.writerow([upper, lower, count, indegree.get(lower, 0),
                    instances.get(lower, 0), int(lower in blocks)])

with open("out/module_dep_building_blocks.csv", "w", newline="") as f:
    w = csv.writer(f)
    w.writerow(["module", "in_degree", "total_instances", "reason"])
    for module in sorted(blocks, key=lambda m: (-instances.get(m, 0),
                                                -indegree.get(m, 0))):
        reasons = []
        if indegree.get(module, 0) >= args.min_indeg:
            reasons.append(f"in_degree>={args.min_indeg}")
        if instances.get(module, 0) >= args.min_inst:
            reasons.append(f"instances>={args.min_inst}")
        w.writerow([module, indegree.get(module, 0), instances.get(module, 0),
                    ";".join(reasons)])

pruned_edges = {edge: c for edge, c in edges.items()
                if edge[0] not in blocks and edge[1] not in blocks}
connected = {m for edge in pruned_edges for m in edge}

# Pruning a module severs the only path to its subtree, which would surface
# as extra roots (e.g. lcrc_unit when pex16_lcrc is pruned). Keep only nodes
# reachable from the top module; the drawing must have exactly one root.
children = collections.defaultdict(set)
for upper, lower in pruned_edges:
    children[upper].add(lower)
reachable = {root}
frontier = [root]
while frontier:
    for child in children[frontier.pop()]:
        if child not in reachable:
            reachable.add(child)
            frontier.append(child)
orphaned = connected - reachable
connected -= orphaned
pruned_edges = {edge: c for edge, c in pruned_edges.items()
                if edge[0] in reachable and edge[1] in reachable}
draw_nodes = sorted(connected | {root})


def display(module):
    return module[len("pex16_"):] if module.startswith("pex16_") else module


def make_dot(ranksep, size=None):
    lines = ["digraph module_deps_pruned {", "  rankdir=TB;"]
    graph_attrs = ["bgcolor=\"white\"", "fontname=\"Helvetica\"",
                   "nodesep=0.12", f"ranksep={ranksep:.4f}",
                   "splines=polyline"]
    if size:
        graph_attrs.append(f"size=\"{size}\"")
    lines.append("  graph [" + ", ".join(graph_attrs) + "];")
    lines += [
        '  node [shape=box, style="rounded,filled", fillcolor="#EAF2FB",'
        ' color="#5B7894", fontname="Helvetica", fontsize=8,'
        ' margin="0.05,0.03"];',
        '  edge [color="#6B7B8C", arrowsize=0.6];',
        "  // building blocks omitted from drawing (kept in"
        " module_dep_records.csv):",
    ]
    for module in sorted(blocks, key=lambda m: (-instances.get(m, 0), m)):
        lines.append(f"  //   {module} (in_degree={indegree.get(module, 0)},"
                     f" instances={instances.get(module, 0)})")
    lines.append("  // unreachable after pruning (omitted from drawing,"
                 " kept in module_dep_records.csv):")
    for module in sorted(orphaned):
        lines.append(f"  //   {module}")
    for node in draw_nodes:
        attrs = [f'label="{display(node)}"']
        if node == root:
            attrs += ['fillcolor="#2F5D8A"', 'fontcolor="white"']
        lines.append(f'  "{node}" [{", ".join(attrs)}];')
    for (upper, lower), count in sorted(pruned_edges.items()):
        if count > 1:
            lines.append(f'  "{upper}" -> "{lower}" [label="x{count}",'
                         ' fontsize=7, fontcolor="#7A8794"];')
        else:
            lines.append(f'  "{upper}" -> "{lower}";')
    lines.append("}")
    return "\n".join(lines) + "\n"


def measure(dot_path):
    first = subprocess.check_output(["dot", "-Tplain", dot_path],
                                    text=True).splitlines()[0]
    parts = first.split()
    return float(parts[2]), float(parts[3])


# Calibrate ranksep -> height on two samples; width is ranksep-independent.
base = pathlib.Path("/tmp/md_base.dot")
cal = pathlib.Path("/tmp/md_cal.dot")
base.write_text(make_dot(0.38))
cal.write_text(make_dot(2.0))
width_in, base_height = measure(base)
_, cal_height = measure(cal)
slope = (cal_height - base_height) / (2.0 - 0.38)

target_ratio = (args.min_ratio + args.max_ratio) / 2.0
target_height = width_in / target_ratio
ranksep = 0.38 + (target_height - base_height) / slope
ranksep = max(ranksep, 0.05)

# Keep the PDF page under common viewer limits (PDF max = 200 in).
page_width = min(180.0, width_in)
page_height = page_width / target_ratio
ratio_tag = f"{target_ratio:.2f}".replace(".", "p")
stem = pathlib.Path(f"out/module_dep_pruned_{ratio_tag}x1")
dot_path = pathlib.Path(str(stem) + ".dot")
dot_path.write_text(make_dot(ranksep, f"{page_width:.2f},{page_height:.2f}"))

final_width, final_height = measure(dot_path)
actual_ratio = final_width / final_height
subprocess.run(["dot", "-Tjpg", f"-Gdpi={args.dpi}", str(dot_path),
                "-o", str(stem) + ".jpg"], check=True)
subprocess.run(["dot", "-Tpdf", str(dot_path), "-o", str(stem) + ".pdf"],
               check=True)

print(f"criteria: in_degree >= {args.min_indeg} OR instances >= {args.min_inst}")
print(f"modules: {len(all_modules)} -> drawn {len(draw_nodes)} "
      f"(building blocks omitted: {len(blocks)}; orphaned subtrees omitted:"
      f" {len(orphaned)})")
print(f"edges: {len(edges)} -> drawn {len(pruned_edges)}")
print(f"aspect range: {args.min_ratio:g}:1 .. {args.max_ratio:g}:1;"
      f" script picked {target_ratio:.2f}:1")
print(f"ranksep: 0.38 -> {ranksep:.3f} in; drawing:"
      f" {width_in:.1f} x {target_height:.1f} in"
      f" (final ratio {actual_ratio:.3f})")
print(f"outputs: {stem}.jpg, {stem}.pdf, {stem}.dot")