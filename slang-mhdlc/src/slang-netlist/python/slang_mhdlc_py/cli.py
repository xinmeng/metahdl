"""Command line front end and mode dispatch."""

import sys
from dataclasses import dataclass, field

USAGE = """\
usage:
  slang-mhdlc-py <compile args> --interactive
  slang-mhdlc-py <compile args> --server --socket PATH [--listen HOST:PORT] [--allow-eval]
  slang-mhdlc-py --attach PATH --interactive [--plain]
  slang-mhdlc-py --attach PATH <method> ['{json params}']

All other arguments are forwarded to the slang driver (file lists, +define,
+incdir+, -j/--threads, ...).
"""


@dataclass
class Options:
    interactive: bool = False
    server: bool = False
    attach: str | None = None
    socket: str | None = None
    listen: str | None = None
    allow_eval: bool = False
    plain: bool = False
    history: str | None = None
    load_netlist: str | None = None
    resolve_assign_bits: bool = True
    prop_cuts_across_ports: bool = True
    expand_operations: bool = False
    black_boxes: list = field(default_factory=list)


_ZERO_FLAGS = {
    "--interactive": ("interactive", True),
    "--server": ("server", True),
    "--allow-eval": ("allow_eval", True),
    "--plain": ("plain", True),
    "--no-resolve-assign-bits": ("resolve_assign_bits", False),
    "--no-prop-cuts-across-ports": ("prop_cuts_across_ports", False),
    "--expand-operations": ("expand_operations", True),
}

_VALUE_FLAGS = {
    "--attach": "attach",
    "--socket": "socket",
    "--listen": "listen",
    "--history": "history",
    "--load-netlist": "load_netlist",
}


def split_argv(argv):
    opts = Options()
    rest = []
    index = 0
    while index < len(argv):
        arg = argv[index]
        name, has_value, inline = arg.partition("=")
        if name in _ZERO_FLAGS:
            attribute, value = _ZERO_FLAGS[name]
            setattr(opts, attribute, value)
            index += 1
        elif name in _VALUE_FLAGS:
            if has_value:
                setattr(opts, _VALUE_FLAGS[name], inline)
                index += 1
            else:
                if index + 1 >= len(argv):
                    raise SystemExit(f"error: {name} requires a value")
                setattr(opts, _VALUE_FLAGS[name], argv[index + 1])
                index += 2
        elif name == "--black-box":
            if has_value:
                opts.black_boxes.append(inline)
                index += 1
            else:
                if index + 1 >= len(argv):
                    raise SystemExit("error: --black-box requires a value")
                opts.black_boxes.append(argv[index + 1])
                index += 2
        else:
            rest.append(arg)
            index += 1
    return opts, rest


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    opts, rest = split_argv(argv)

    if "--help" in rest or "-h" in rest:
        print(USAGE)
        if not rest or rest == ["--help"] or rest == ["-h"]:
            return 0

    if opts.attach is not None:
        if opts.interactive:
            if rest:
                print("error: --attach --interactive takes no source arguments",
                      file=sys.stderr)
                return 1
            from . import shell
            return shell.run_remote(opts.attach, opts)
        if not rest:
            print("error: --attach needs a method name", file=sys.stderr)
            return 1
        from .client import one_shot
        return one_shot(opts.attach, rest[0], rest[1] if len(rest) > 1 else "{}")

    if opts.interactive and opts.server:
        print("error: --interactive and --server are mutually exclusive",
              file=sys.stderr)
        return 1
    if not opts.interactive and not opts.server:
        print(USAGE, file=sys.stderr)
        return 1
    if opts.server and not opts.socket:
        print("error: --server requires --socket PATH", file=sys.stderr)
        return 1

    from .session import BuildError, DesignSession

    try:
        session = DesignSession.build(
            rest,
            load_netlist=opts.load_netlist,
            resolve_assign_bits=opts.resolve_assign_bits,
            prop_cuts_across_ports=opts.prop_cuts_across_ports,
            expand_operations=opts.expand_operations,
            black_boxes=opts.black_boxes)
    except BuildError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1

    if opts.server:
        from .server import serve
        return serve(session, opts)

    from . import shell
    return shell.run_local(session, opts)
