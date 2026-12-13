#!/usr/bin/env python3
"""Generate deps.mk (MODULES + per-module prerequisite stamps and RTL files)
from the complete module dependency CSV (upper_module -> lower_module).

A module's stamp depends on:
  * the stamps of every module it instantiates (lower_module), so `make -j`
    runs the analysis bottom-up, and
  * the RTL source file that defines the module plus every file reachable
    through `include, so touching RTL refreshes that module and its parents.

Module definitions are located by scanning the filelist (comment-stripped,
module names filtered against the dependency graph).
"""
import argparse
import csv
import os
import pathlib
import re
import sys

NAME_RE = re.compile(r"[A-Za-z0-9_.-]+")
DEF_RE = re.compile(
    r"^\s*(?:macro)?module\s+(?:automatic\s+|static\s+)?"
    r"([A-Za-z_][A-Za-z0-9_$]*)", re.M)
INCLUDE_RE = re.compile(r'^\s*`include\s+"([^"]+)"', re.M)
MAKE_UNSAFE = re.compile(r"[\s$#:]")


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def read_filelist(filelist, src_root):
    base = pathlib.Path(src_root) if src_root else filelist.parent
    files = []
    for line in filelist.read_text().splitlines():
        entry = line.strip()
        if not entry or entry.startswith("//"):
            continue
        path = pathlib.Path(entry)
        if not path.is_absolute():
            path = base / path
        path = path.resolve()
        if not path.exists():
            sys.exit(f"filelist entry does not exist: {path}")
        if MAKE_UNSAFE.search(str(path)):
            sys.exit(f"path not usable as a make prerequisite: {path}")
        files.append(path)
    return files


def scan_module_sources(files, known_modules):
    sources = {}
    for path in files:
        text = strip_comments(path.read_text(errors="replace"))
        for name in DEF_RE.findall(text):
            if name in known_modules:
                sources.setdefault(name, []).append(path)
    missing = sorted(known_modules - sources.keys())
    if missing:
        sys.exit(f"{len(missing)} module(s) have no definition in the "
                 f"filelist, e.g. {missing[:5]}")
    return sources


def include_closure(path, search_roots):
    seen = set()
    unresolved = set()
    stack = [path]
    while stack:
        current = stack.pop()
        if current in seen:
            continue
        seen.add(current)
        text = strip_comments(current.read_text(errors="replace"))
        for include in INCLUDE_RE.findall(text):
            for root in (current.parent, *search_roots):
                candidate = (root / include).resolve()
                if candidate.exists():
                    stack.append(candidate)
                    break
            else:
                unresolved.add((current, include))
    return seen, unresolved


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--deps", default="../out/module_dep_records.csv")
    ap.add_argument("--filelist", default="../DWC_pcie_ctl.local.f")
    ap.add_argument("--src-root",
                    help="base for relative filelist entries / includes "
                         "(default: common parent of the listed files)")
    ap.add_argument("--out", default="deps.mk")
    args = ap.parse_args()

    modules = set()
    children = {}
    n_edges = 0
    with open(args.deps, newline="") as f:
        for row in csv.DictReader(f):
            upper, lower = row["upper_module"], row["lower_module"]
            for name in (upper, lower):
                if not NAME_RE.fullmatch(name):
                    sys.exit(f"module name not usable as a make target: {name!r}")
                modules.add(name)
            children.setdefault(upper, set()).add(lower)
            n_edges += 1

    indegree = {m: 0 for m in modules}
    for lowers in children.values():
        for lower in lowers:
            indegree[lower] += 1
    ready = [m for m, d in indegree.items() if d == 0]
    visited = 0
    while ready:
        module = ready.pop()
        visited += 1
        for lower in children.get(module, ()):
            indegree[lower] -= 1
            if indegree[lower] == 0:
                ready.append(lower)
    if visited != len(modules):
        cyclic = sorted(m for m, d in indegree.items() if d > 0)
        sys.exit(f"module graph has a cycle ({len(cyclic)} modules, "
                 f"e.g. {cyclic[:5]}); make cannot schedule it")

    filelist = pathlib.Path(args.filelist).resolve()
    if not filelist.exists():
        sys.exit(f"filelist not found: {filelist}")
    files = read_filelist(filelist, args.src_root)
    src_root = (pathlib.Path(args.src_root).resolve() if args.src_root
                else pathlib.Path(os.path.commonpath([str(p) for p in files])))
    search_roots = [src_root]

    sources = scan_module_sources(files, modules)
    unresolved = set()
    source_deps = {}
    for module, definition_files in sources.items():
        deps = set()
        for definition_file in definition_files:
            closure, missing = include_closure(definition_file, search_roots)
            deps.update(closure)
            unresolved.update(missing)
        source_deps[module] = sorted(deps)

    if unresolved:
        print(f"warning: {len(unresolved)} unresolved include(s), "
              f"e.g. {sorted(unresolved)[:3]}", file=sys.stderr)

    lines = [
        f"# Generated by gen_deps_mk.py from {args.deps} - do not edit.",
        f"# RTL files: {len(files)} filelist entries, "
        f"{len({p for ps in source_deps.values() for p in ps})} prerequisites.",
        "MODULES := " + " ".join(sorted(modules)),
        "",
        "# bottom-up: lower-module stamps, then the module's RTL sources",
    ]
    for module in sorted(modules):
        prereqs = [f".stamps/{lower}.done"
                   for lower in sorted(children.get(module, ()))]
        prereqs += [str(p) for p in source_deps[module]]
        lines.append(f".stamps/{module}.done: " + " ".join(prereqs))
    pathlib.Path(args.out).write_text("\n".join(lines) + "\n")
    print(f"{args.out}: {len(modules)} modules, {n_edges} edges, "
          f"{len(files)} filelist entries, "
          f"{sum(len(v) for v in source_deps.values())} source prerequisites")


if __name__ == "__main__":
    main()