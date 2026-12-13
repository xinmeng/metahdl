"""Tiny table renderer for the interactive shell."""

import json

NODE_LIST_METHODS = {"find", "fan_in", "fan_out", "registers"}


def _ref_line(ref):
    location = ref.get("location") or {}
    where = ""
    if location:
        where = f"{location.get('file', '')}:{location.get('line', '')}"
    bounds = ref.get("bounds")
    bits = f" [{bounds[0]}:{bounds[1]}]" if bounds else ""
    return f"{ref.get('kind', ''):<12} {ref.get('path') or '(anon)'}{bits}  (id={ref.get('id')}) {where}"


def render(method, result):
    if method in NODE_LIST_METHODS:
        return "\n".join(_ref_line(ref) for ref in result.get("nodes", [])) or "(empty)"
    if method == "drivers":
        if "bits" in result:
            lines = []
            for item in result["bits"]:
                hi, lo = item["bounds"]
                lines.append(f"[{hi}:{lo}]  {_ref_line(item['driver'])}")
            return "\n".join(lines) or "(empty)"
        return "\n".join(_ref_line(ref) for ref in result.get("drivers", [])) or "(empty)"
    if method == "loads":
        lines = []
        for item in result.get("loads", []):
            lines.append(_ref_line(item["node"]))
        return "\n".join(lines) or "(empty)"
    return json.dumps(result, indent=2)
