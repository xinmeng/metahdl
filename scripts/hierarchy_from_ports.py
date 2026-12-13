#!/usr/bin/env python3
"""Derive an instance hierarchy summary from `slang-report --ports --format json`.

Port hierarchical paths look like `top.u_a.u_b.port_name`; stripping the last
segment yields the owning instance path. The script prints aggregate stats and
a shallow project tree (names only; module types are not present in this
report).
"""
import json
import sys
from collections import defaultdict

if len(sys.argv) < 2:
    sys.exit("usage: hierarchy_from_ports.py <ports.json> [max_depth]")

max_depth = int(sys.argv[2]) if len(sys.argv) > 2 else 2
ports = json.load(open(sys.argv[1]))

inst_ports = defaultdict(int)
for p in ports:
    parts = p["name"].split(".")
    if len(parts) < 2:
        continue
    inst_ports[".".join(parts[:-1])] += 1

children = defaultdict(list)
for path in inst_ports:
    if "." in path:
        children[path.rsplit(".", 1)[0]].append(path)

all_children = {c for cs in children.values() for c in cs}
roots = sorted(p for p in inst_ports if p not in all_children)

depths = {p: p.count(".") for p in inst_ports}
print(f"total instances with ports: {len(inst_ports)}")
print(f"total ports: {len(ports)}")
print(f"max depth: {max(depths.values()) if depths else 0}")
print(f"root instances: {', '.join(roots) or '(none)'}")
print()
print(f"tree (depth <= {max_depth}):")
for root in roots:
    print(root)
    stack = [(c, 1) for c in sorted(children.get(root, []), reverse=True)]
    while stack:
        node, depth = stack.pop()
        if depth > max_depth:
            continue
        print("  " * depth + f"{node.rsplit('.', 1)[-1]}  [{inst_ports[node]} ports, "
              f"{len(children.get(node, []))} children]")
        for c in sorted(children.get(node, []), reverse=True):
            stack.append((c, depth + 1))