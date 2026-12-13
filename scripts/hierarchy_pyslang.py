#!/usr/bin/env python3
"""Report the elaborated instance hierarchy of a filelist-based design with pyslang.

Usage:
  python3.12 hierarchy_pyslang.py <src_root> <filelist> [--top NAME] [--depth N]
                                   [--json out.json]

All files are concatenated into one syntax tree, mirroring `--single-unit`, so
include guards and macros behave exactly as in a single simulator compilation
unit. Elaboration is restricted to --top.
"""
import argparse
import json
import pathlib
import sys
from collections import Counter

import pyslang


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("src_root")
    ap.add_argument("filelist")
    ap.add_argument("--top", default="pex16_DWC_pcie_ctl")
    ap.add_argument("--depth", type=int, default=2)
    ap.add_argument("--json")
    args = ap.parse_args()

    src = pathlib.Path(args.src_root).resolve()
    flist = pathlib.Path(args.filelist).resolve()
    files = [line.strip() for line in flist.read_text().splitlines()
             if line.strip() and not line.startswith("//")]
    print(f"merging {len(files)} files ...", flush=True)
    text = "\n".join(pathlib.Path(f).read_text(errors="replace") for f in files)

    po = pyslang.parsing.PreprocessorOptions()
    po.additionalIncludePaths = [str(src)]
    co = pyslang.ast.CompilationOptions()
    flags = (int(pyslang.ast.CompilationFlags.AllowHierarchicalConst)
             | int(pyslang.ast.CompilationFlags.IgnoreUnknownModules)
             | int(pyslang.ast.CompilationFlags.AllowUseBeforeDeclare))
    co.setFlagsBits(flags)
    try:
        co.topModules = {args.top}
    except Exception as exc:  # noqa: BLE001 - binding variant
        print(f"warning: cannot set topModules: {exc}", file=sys.stderr)
    bag = pyslang.Bag([po])

    sm = pyslang.SourceManager()
    tree = pyslang.syntax.SyntaxTree.fromText(text, sm, "merged.sv", str(flist), bag)
    comp = pyslang.ast.Compilation(pyslang.Bag([co]))
    comp.addSyntaxTree(tree)

    diags = list(comp.getAllDiagnostics())
    errors = [d for d in diags if d.isError()]
    print(f"diagnostics: {len(diags)} total, {len(errors)} errors")
    if errors:
        engine = pyslang.DiagnosticEngine(sm)
        client = pyslang.TextDiagnosticClient()
        client.showColors(False)
        client.showLocation(True)
        engine.addClient(client)
        for d in errors[:10]:
            engine.issue(d)
        sys.stderr.write(client.getString())
        return 1

    root = comp.getRoot()
    tops = list(root.topInstances)
    print(f"top instances: {[t.hierarchicalPath for t in tops]}")

    skipped_interfaces = 0

    def child_instances(scope):
        nonlocal skipped_interfaces
        for member in scope:
            if isinstance(member, pyslang.ast.InstanceSymbol):
                if member.isInterface:
                    skipped_interfaces += 1
                    continue
                yield member
            elif isinstance(member, pyslang.ast.Scope):
                yield from child_instances(member)

    rows = []

    def walk(inst, depth):
        body = inst.body
        rows.append({
            "path": inst.hierarchicalPath,
            "module": inst.definition.name,
            "depth": depth,
            "ports": len(list(body.portList)),
            "array_path": str(inst.arrayPath),
        })
        for child in child_instances(body):
            walk(child, depth + 1)

    for top in tops:
        walk(top, 0)

    max_depth = max(r["depth"] for r in rows) if rows else 0
    mods = Counter(r["module"] for r in rows)
    print(f"instances: {len(rows)}, max depth: {max_depth}, "
          f"distinct modules: {len(mods)}")
    print(f"skipped interface instances: {skipped_interfaces}")
    print("top modules by instance count:")
    for mod, count in mods.most_common(10):
        print(f"  {count:5d}  {mod}")
    print(f"\ntree (depth <= {args.depth}):")

    by_path = {r["path"]: r for r in rows}
    for r in rows:
        if r["depth"] > args.depth:
            continue
        indent = "  " * r["depth"]
        print(f"{indent}{r['path'].split('.')[-1]} : {r['module']} "
              f"[{r['ports']} ports]")

    if args.json:
        pathlib.Path(args.json).write_text(json.dumps(rows, indent=2))
        print(f"wrote {args.json}")
    return 0


if __name__ == "__main__":
    sys.exit(main())