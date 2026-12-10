"""Build and retain the full slang pipeline in one Python process."""

import time
from dataclasses import dataclass, field

import pyslang
import pyslang_netlist

from .protocol import RpcError


class BuildError(RuntimeError):
    pass


@dataclass
class BuildOptions:
    resolve_assign_bits: bool = True
    prop_cuts_across_ports: bool = True
    expand_operations: bool = False
    black_boxes: tuple = field(default_factory=tuple)


class DesignSession:
    def __init__(self, driver, compilation, analysis_manager, graph,
                 options, timings):
        self.driver = driver
        self.compilation = compilation
        self.analysis_manager = analysis_manager
        self.graph = graph
        self.options = options
        self.timings = timings
        self._buffer_ids = None

    @classmethod
    def build(cls, driver_args, *, load_netlist=None,
              resolve_assign_bits=True, prop_cuts_across_ports=True,
              expand_operations=False, black_boxes=()):
        options = BuildOptions(resolve_assign_bits, prop_cuts_across_ports,
                               expand_operations, tuple(black_boxes))
        timings = {}
        graph = pyslang_netlist.NetlistGraph()

        if load_netlist is not None:
            start = time.perf_counter()
            with open(load_netlist, "r", encoding="utf-8") as handle:
                pyslang_netlist.NetlistSerializer.deserialize(
                    handle.read(), graph)
            timings["load_netlist"] = time.perf_counter() - start
            return cls(None, None, None, graph, options, timings)

        driver = pyslang.driver.Driver()
        driver.addStandardArgs()

        start = time.perf_counter()
        if not driver.parseCommandLine(list(driver_args)):
            raise BuildError("command line parsing failed")
        if not driver.processOptions():
            raise BuildError("option processing failed")
        timings["options"] = time.perf_counter() - start

        start = time.perf_counter()
        if not driver.parseAllSources():
            raise BuildError("parse failed")
        timings["parsing"] = time.perf_counter() - start

        start = time.perf_counter()
        compilation = driver.createCompilation()
        driver.reportCompilation(compilation, True)
        pyslang_netlist.VisitAll().run(compilation)
        compilation.freeze()
        timings["elaboration"] = time.perf_counter() - start

        if not driver.reportDiagnostics(True):
            raise BuildError("elaboration failed with errors")

        start = time.perf_counter()
        analysis_manager = pyslang.analysis.AnalysisManager(
            driver.analysisOptions)
        analysis_manager.analyze(compilation)
        timings["analysis"] = time.perf_counter() - start

        if not driver.reportDiagnostics(True):
            raise BuildError("analysis failed with errors")

        compilation.unfreeze()

        start = time.perf_counter()
        graph.build(
            compilation, analysis_manager,
            parallel=True,
            num_threads=driver.numThreads or 0,
            resolve_assign_bits=options.resolve_assign_bits,
            prop_cuts_across_ports=options.prop_cuts_across_ports,
            black_boxes=list(options.black_boxes),
            expand_operations=options.expand_operations)
        timings["netlist"] = time.perf_counter() - start

        return cls(driver, compilation, analysis_manager, graph, options,
                   timings)

    @property
    def ast_available(self):
        return self.compilation is not None

    @property
    def source_manager(self):
        return None if self.compilation is None else self.compilation.sourceManager

    @property
    def syntax_trees(self):
        return [] if self.driver is None else list(self.driver.syntaxTrees)

    def require_ast(self):
        if not self.ast_available:
            raise RpcError(
                "unavailable",
                "AST queries require a compiled design (not --load-netlist)")
        return self.compilation

    def buffer_id_for_path(self, path):
        import os
        sm = self.require_ast().sourceManager
        if self._buffer_ids is None:
            mapping = {}
            file_kinds = (pyslang.BufferKind.DesignFile,
                          pyslang.BufferKind.IncludeFile)
            for buffer_id in sm.getAllBuffers():
                if sm.getBufferKind(buffer_id) not in file_kinds:
                    continue
                try:
                    full = os.path.realpath(str(sm.getFullPath(buffer_id)))
                except (ValueError, IndexError):
                    continue
                mapping[full] = buffer_id
            self._buffer_ids = mapping
        target = os.path.realpath(path)
        buffer_id = self._buffer_ids.get(target)
        if buffer_id is None:
            raise RpcError("not_found", f"source file not in compilation: {path}")
        return buffer_id
