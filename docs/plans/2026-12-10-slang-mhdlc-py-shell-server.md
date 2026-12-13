# slang-mhdlc-py(slang-netlist 交互 Shell + 常驻 Server)实施计划

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 在 slang-netlist 仓新增 Python 入口 `slang-mhdlc-py`:编译完成后进入交互 REPL(`--interactive`),或常驻为 Unix socket 上的 NDJSON RPC server(`--server`),提供 netlist/AST/宏查询。

**Architecture:** 纯 Python 层实现:pyslang(`Driver`/`Compilation`/`SourceManager`)+ pyslang_netlist(`NetlistGraph`)在单进程内完成 parse → elaborate → analysis → netlist build,并持有全部对象。`queries.py` 是唯一查询实现,shell、server、client 共用同一套 JSON 化返回结构。C++ 侧只新增少量 nanobind 绑定。

**Tech Stack:** C++20 / CMake / Ninja / nanobind / pyslang / pyslang_netlist / Python 3.12 / unittest / Unix domain socket / NDJSON。

**Spec:** `docs/specs/2026-12-10-slang-mhdlc-py-shell-server-design.md`(执行前必读;本计划按该 spec 展开)

## Global Constraints

- 所有 C++ 绑定改动位于 vendored 源码:`src/slang/bindings/python/`(本地补丁 fork)与 `src/slang-netlist/bindings/python/`;不触碰上游行为。C++ 风格:LLVM,80 列,lowerCamelCase,`#pragma once`,不用异常做控制流。
- Python ≥ 3.12(`/opt/homebrew/bin/python3.12`);Python 代码黑盒测试用 stdlib `unittest`,不新增第三方依赖。
- 协议版本固定 `1`;错误码固定:`invalid_params`、`not_found`、`unavailable`、`eval_disabled`、`internal`。
- 查询方法名与 spec §6.2 一致;本地与远程返回结构一致。
- 入口名 `slang-mhdlc-py`;server 开关是完整拼写 `--server`(不是 `--serve`)。
- 构建必须设置 `-DENABLE_PY_BINDINGS=ON` 且 `-DFETCHCONTENT_SOURCE_DIR_SLANG=<repo>/src/slang`,保证使用本地补丁 fork。
- 每个任务结束提交一次(若用户明确要求不提交则跳过提交步骤,但不跳过测试)。

## 构建与测试环境(所有任务共用)

工作目录:`src/slang-netlist`(`<repo>` = `src/slang-mhdlc` 目录)。

```bash
# 一次性离线配置(在 src/slang-netlist 下;所有依赖均使用 src/ 下的本地副本,
# 无需网络。BUILD_DOCS=OFF 跳过 doxygen-awesome-css;SLANG_USE_MIMALLOC=OFF
# 因为 mimalloc 未本地 vendored)
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DENABLE_PY_BINDINGS=ON \
  -DSLANG_INCLUDE_TOOLS=ON \
  -DBUILD_DOCS=OFF \
  -DSLANG_USE_MIMALLOC=OFF \
  -DPython_EXECUTABLE=/opt/homebrew/bin/python3.12 \
  -DFETCHCONTENT_SOURCE_DIR_SLANG=$(cd ../slang && pwd) \
  -DFETCHCONTENT_SOURCE_DIR_FMT=$(cd ../fmt && pwd) \
  -DFETCHCONTENT_SOURCE_DIR_CATCH2=$(cd ../catch2 && pwd) \
  -DFETCHCONTENT_SOURCE_DIR_JSON=$(cd ../json && pwd) \
  -DFETCHCONTENT_SOURCE_DIR_NANOBIND=$(cd ../nanobind && pwd) \
  -DFETCHCONTENT_SOURCE_DIR_BOOST_REGEX=$(cd ../boost_regex && pwd) \
  -DFETCHCONTENT_SOURCE_DIR_TOMLPLUSPLUS=$(cd ../tomlplusplus && pwd)
```

```bash
# 绑定与 CLI 构建
cmake --build build --target pyslang pyslang_netlist slang-netlist -j 8
```

```bash
# 手工运行测试所需的 Python 路径(写入 shell 环境;pyslang 产物在 lib/ 下)
export MHDL_PYTHONPATH="$(pwd)/build/bindings/python:$(pwd)/build/_deps/slang-build/lib:$(pwd)/build/_deps/slang-build/bindings/nanobind_backend:$(pwd)/python"
export PYTHONPATH="$MHDL_PYTHONPATH"
```

单测运行方式(示例):

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_bindings_driver.py" -v
```

ctest(全量 Python shell 测试):

```bash
ctest --test-dir build -R python-shell-tests --output-on-failure
```

---

### Task 1: 测试夹具、目录脚手架与构建基线

**Files:**
- Create: `tests/python/CMakeLists.txt`
- Create: `tests/python/shell/test_imports.py`
- Create: `tests/python/shell/fixtures/basic.sv`
- Create: `tests/python/shell/fixtures/macros.sv`
- Modify: `tests/CMakeLists.txt`(末尾加 `if(ENABLE_PY_BINDINGS) add_subdirectory(python) endif()`)

**Interfaces:**
- Consumes: 现有构建系统。
- Produces: ctest 测试名 `python-shell-tests`;夹具路径约定 `tests/python/shell/fixtures/`;环境变量 `SLANG_NETLIST_BIN` 指向构建出的 CLI。

- [ ] **Step 1: 写夹具 `tests/python/shell/fixtures/basic.sv`**

```systemverilog
module leaf #(parameter int WIDTH = 4) (
    input  logic [WIDTH-1:0] a,
    input  logic [WIDTH-1:0] b,
    output logic [WIDTH-1:0] y
);
  assign y = a & b;
endmodule

module mid #(parameter int W = 8) (
    input  logic [W-1:0] i0,
    input  logic [W-1:0] i1,
    output logic [W-1:0] o0
);
  logic [W-1:0] t;
  assign t = i0 | i1;
  leaf #(.WIDTH(W)) u_leaf (.a(t), .b(i1), .y(o0));
endmodule

module top(input logic clk, output logic [7:0] q);
  logic [7:0] x;
  logic [7:0] z;
  logic [7:0] y;
  mid #(.W(8)) u_mid (.i0(x), .i1(z), .o0(y));
  always_ff @(posedge clk) q <= y;
endmodule
```

- [ ] **Step 2: 写夹具 `tests/python/shell/fixtures/macros.sv`**

```systemverilog
`define MAKE_ASSIGN(dst, src) assign dst = src;
`define NESTED_ASSIGN(dst, src) `MAKE_ASSIGN(dst, src)

module mtop(output logic [7:0] b);
  logic [7:0] a;
  `MAKE_ASSIGN(b, a)
  `NESTED_ASSIGN(b, a)
endmodule
```

- [ ] **Step 3: 写冒烟测试 `tests/python/shell/test_imports.py`**

```python
"""Verify that the pyslang extensions and the fixtures are reachable."""

import unittest
from pathlib import Path

import pyslang
import pyslang_netlist

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class ImportTest(unittest.TestCase):
    def test_extensions_import(self):
        self.assertTrue(hasattr(pyslang, "driver"))
        self.assertTrue(hasattr(pyslang, "syntax"))
        self.assertTrue(hasattr(pyslang_netlist, "NetlistGraph"))

    def test_fixtures_exist(self):
        self.assertTrue((FIXTURES / "basic.sv").is_file())
        self.assertTrue((FIXTURES / "macros.sv").is_file())


if __name__ == "__main__":
    unittest.main()
```

- [ ] **Step 4: 写 `tests/python/CMakeLists.txt`**

```cmake
add_test(
  NAME python-shell-tests
  COMMAND ${Python_EXECUTABLE} -m unittest discover -s
          ${CMAKE_CURRENT_LIST_DIR}/shell -p "test_*.py")

set_tests_properties(
  python-shell-tests
  PROPERTIES
    ENVIRONMENT
    "PYTHONPATH=${CMAKE_SOURCE_DIR}/python:${CMAKE_SOURCE_DIR}/tests/python/shell:${PY_BINDINGS_PATH};SLANG_NETLIST_BIN=$<TARGET_FILE:slang-netlist>"
)
```

- [ ] **Step 5: 注册测试目录**

`tests/CMakeLists.txt` 末尾追加:

```cmake
if(ENABLE_PY_BINDINGS)
  add_subdirectory(python)
endif()
```

- [ ] **Step 6: 配置并构建基线,验证冒烟测试通过**

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug \
  -DENABLE_PY_BINDINGS=ON -DSLANG_INCLUDE_TOOLS=ON \
  -DBUILD_DOCS=OFF -DSLANG_USE_MIMALLOC=OFF \
  -DPython_EXECUTABLE=/opt/homebrew/bin/python3.12 \
  -DFETCHCONTENT_SOURCE_DIR_SLANG=$(cd ../slang && pwd) \
  -DFETCHCONTENT_SOURCE_DIR_FMT=$(cd ../fmt && pwd) \
  -DFETCHCONTENT_SOURCE_DIR_CATCH2=$(cd ../catch2 && pwd) \
  -DFETCHCONTENT_SOURCE_DIR_JSON=$(cd ../json && pwd) \
  -DFETCHCONTENT_SOURCE_DIR_NANOBIND=$(cd ../nanobind && pwd) \
  -DFETCHCONTENT_SOURCE_DIR_BOOST_REGEX=$(cd ../boost_regex && pwd) \
  -DFETCHCONTENT_SOURCE_DIR_TOMLPLUSPLUS=$(cd ../tomlplusplus && pwd)
cmake --build build --target pyslang pyslang_netlist slang-netlist -j 8
ctest --test-dir build -R python-shell-tests --output-on-failure
```

Expected: PASS。

- [ ] **Step 7: 提交**

```bash
git add tests/CMakeLists.txt tests/python
git commit -m "test(slang-netlist): add python shell test scaffolding and fixtures"
```

---

### Task 2: slang 绑定——`Driver.parseCommandLine(list)`、`numThreads`、`AnnotateMacros`

**Files:**
- Modify: `src/slang/bindings/python/CompBindings.cpp`(约 154-160 行枚举块;约 340-390 行 Driver 绑定块)
- Create: `tests/python/shell/test_bindings_driver.py`

**Interfaces:**
- Consumes: `pyslang.driver.Driver`。
- Produces: `Driver.parseCommandLine(list[str])`、`Driver.numThreads`(`int | None`)、`pyslang.PreprocessOutputFlags.AnnotateMacros`。

- [ ] **Step 1: 写失败测试 `tests/python/shell/test_bindings_driver.py`**

```python
"""Bindings needed by the session pipeline: list-form CLI parsing and flags."""

import unittest
from pathlib import Path

import pyslang

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class DriverBindingTest(unittest.TestCase):
    def test_parse_command_line_accepts_list(self):
        driver = pyslang.driver.Driver()
        driver.addStandardArgs()
        self.assertTrue(driver.parseCommandLine([str(FIXTURES / "basic.sv")]))
        self.assertTrue(driver.processOptions())
        self.assertTrue(driver.parseAllSources())
        self.assertGreaterEqual(len(driver.syntaxTrees), 1)

    def test_num_threads_property(self):
        driver = pyslang.driver.Driver()
        driver.addStandardArgs()
        driver.parseCommandLine(["-j", "2", str(FIXTURES / "basic.sv")])
        self.assertEqual(driver.numThreads, 2)

    def test_annotate_macros_flag_exists(self):
        self.assertTrue(hasattr(pyslang.PreprocessOutputFlags, "AnnotateMacros"))


if __name__ == "__main__":
    unittest.main()
```

- [ ] **Step 2: 运行测试确认失败**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_bindings_driver.py" -v
```

Expected: FAIL(`parseCommandLine` list 形式不匹配 或 `numThreads`/`AnnotateMacros` 不存在)。若 bindings 尚未构建,先执行构建再看到失败。

- [ ] **Step 3: 实现枚举值**

`CompBindings.cpp` 中 `PreprocessOutputFlags` 绑定块追加一行(放在最后一个 `.value` 之后):

```cpp
        .value("AnnotateMacros", PreprocessOutputFlags::AnnotateMacros);
```

- [ ] **Step 4: 实现 Driver 绑定**

在 `driverClass` 的 `.def("parseCommandLine", ...)`(string_view 版本)之后追加:

```cpp
        .def(
            "parseCommandLine",
            [](Driver& self, std::vector<std::string> args,
               CommandLine::ParseOptions parseOptions) {
                parseOptions.ignoreProgramName = true;
                std::vector<const char*> argv;
                argv.reserve(args.size());
                for (auto const& arg : args)
                    argv.push_back(arg.c_str());
                return self.parseCommandLine(static_cast<int>(argv.size()),
                                             argv.data(), parseOptions);
            },
            "args"_a, "parseOptions"_a = CommandLine::ParseOptions{})
        .def_prop_ro(
            "numThreads",
            [](Driver const& self) { return self.options.numThreads; })
```

注意:list 形式没有 argv[0] 程序名,必须设置
`parseOptions.ignoreProgramName = true`,否则首个参数会被当作程序名丢弃
(`processOptions` 报 no input files、`-j` 不生效)。

若文件顶部缺少 `#include <string>` / `#include <vector>`,补齐。

- [ ] **Step 5: 重新构建并运行测试**

```bash
cmake --build build --target pyslang pyslang_netlist -j 8
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_bindings_driver.py" -v
```

Expected: PASS(3 项)。

- [ ] **Step 6: 提交**

```bash
git add src/slang/bindings/python/CompBindings.cpp tests/python/shell/test_bindings_driver.py
git commit -m "feat(pyslang): bind Driver option list parsing, numThreads, AnnotateMacros"
```

---

### Task 3: slang 绑定——宏元数据(`get_macro_refs` / `get_defined_macros`)

**Files:**
- Modify: `src/slang/bindings/python/SyntaxBindings.cpp`(SyntaxTree 绑定块,约 426-520 行;文件顶部 include)
- Create: `tests/python/shell/test_bindings_macros.py`

**Interfaces:**
- Consumes: `pyslang.syntax.SyntaxTree.fromFile`、生成绑定的 `DefineDirectiveSyntax.name` / `MacroUsageSyntax.directive`(均为 `Token`)。
- Produces:
  - `SyntaxTree.get_macro_refs() -> list[MacroRef]`;`MacroRef.syntax: SyntaxNode`、`MacroRef.definition: DefineDirectiveSyntax`。
  - `SyntaxTree.get_defined_macros() -> list[DefineDirectiveSyntax]`。

- [ ] **Step 1: 写失败测试 `tests/python/shell/test_bindings_macros.py`**

```python
"""Macro metadata bindings used by the macros/scan_macro_uses queries."""

import unittest
from pathlib import Path

import pyslang

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class MacroBindingTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tree = pyslang.syntax.SyntaxTree.fromFile(str(FIXTURES / "macros.sv"))

    def test_defined_macros(self):
        defs = self.tree.get_defined_macros()
        names = {str(d.name.valueText()) for d in defs}
        self.assertEqual(names, {"MAKE_ASSIGN", "NESTED_ASSIGN"})

    def test_macro_refs(self):
        refs = self.tree.get_macro_refs()
        names = set()
        for ref in refs:
            kind = ref.syntax.kind
            if kind != pyslang.syntax.SyntaxKind.MacroUsage:
                continue
            names.add(str(ref.syntax.directive.valueText()))
            self.assertTrue(ref.definition.directive.location().valid())
        self.assertIn("MAKE_ASSIGN", names)
        self.assertIn("NESTED_ASSIGN", names)


if __name__ == "__main__":
    unittest.main()
```

- [ ] **Step 2: 运行确认失败**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_bindings_macros.py" -v
```

Expected: FAIL(`get_defined_macros` / `get_macro_refs` 不存在)。

- [ ] **Step 3: 实现绑定**

`SyntaxBindings.cpp` 顶部 include 区追加:

```cpp
#include "slang/parsing/PreprocessorMetadata.h"
```

`registerSyntax` 内(`nb::class_<SyntaxTree>` 之后、`CommentHandler` 之前)加入:

```cpp
    nb::class_<parsing::MacroRefMetadata>(m, "MacroRef")
        .def_ro("syntax", &parsing::MacroRefMetadata::syntax, byrefint)
        .def_ro("definition", &parsing::MacroRefMetadata::definition, byrefint);
```

`SyntaxTree` 绑定链上(`.def("getIncludeDirectives", ...)` 之后)追加:

```cpp
        .def("get_macro_refs",
             [](const SyntaxTree& self) {
                 nb::list result;
                 for (auto const& ref : self.getMacroRefs())
                     result.append(nb::cast(ref));
                 return result;
             })
        .def("get_defined_macros",
             [](const SyntaxTree& self) {
                 nb::list result;
                 for (auto const* def : self.getDefinedMacros())
                     result.append(nb::cast(def, byrefint, nb::cast(&self)));
                 return result;
             })
```

说明:`MacroRefMetadata.syntax` 类型是 `const SyntaxNode*`(可能为 `UndefDirective`),nanobind 的 `Symbol/SyntaxNode` type hook 会按 kind 下转为具体语法类;测试中按 `SyntaxKind.MacroUsage` 过滤。

- [ ] **Step 4: 重新构建并运行测试**

```bash
cmake --build build --target pyslang pyslang_netlist -j 8
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_bindings_macros.py" -v
```

Expected: PASS(2 项)。

- [ ] **Step 5: 提交**

```bash
git add src/slang/bindings/python/SyntaxBindings.cpp tests/python/shell/test_bindings_macros.py
git commit -m "feat(pyslang): expose macro refs and defined macros on SyntaxTree"
```

---

### Task 4: pyslang_netlist 绑定——节点/边/文件表/组合环/序列化

**Files:**
- Modify: `src/slang-netlist/bindings/python/pyslang_netlist.cpp`(include 区;`NetlistGraph`/`NetlistNode`/`NetlistEdge` 绑定块;模块级新增类)
- Create: `tests/python/shell/test_bindings_netlist.py`

**Interfaces:**
- Consumes: 现有 `NetlistGraph`/`NetlistNode`/`NetlistEdge`、pyslang 的 `SourceLocation`。
- Produces:
  - `NetlistGraph.find_node_by_id(id) -> NetlistNode | None`
  - `NetlistGraph.get_bit_drivers(name[, lower, upper]) -> list[(DriverBitRange, NetlistNode)]`
  - `NetlistGraph.file_table -> FileTable`;`FileTable.get_filename(index) -> str`、`FileTable.size`
  - `NetlistGraph.filter_nodes(kind) -> list[NetlistNode]`
  - `NetlistNode.path -> str | None`、`NetlistNode.get_source_location() -> SourceLocation | None`
  - `NetlistNode.out_edges / in_edges -> list[NetlistEdge]`
  - `NetlistEdge.source / target / edge_kind`
  - `CombLoops(graph).get_all_loops() -> list[list[NetlistNode]]`
  - `NetlistSerializer.serialize(graph) -> str`、`NetlistSerializer.deserialize(json, graph)`

- [ ] **Step 1: 写失败测试 `tests/python/shell/test_bindings_netlist.py`**

```python
"""Bindings required by the shell/server query layer."""

import unittest
from pathlib import Path

import pyslang
import pyslang_netlist

FIXTURES = Path(__file__).resolve().parent / "fixtures"


def build_graph():
    tree = pyslang.syntax.SyntaxTree.fromFile(str(FIXTURES / "basic.sv"))
    compilation = pyslang.ast.Compilation()
    compilation.addSyntaxTree(tree)
    assert not any(d.isError() for d in compilation.getAllDiagnostics())
    pyslang_netlist.VisitAll().run(compilation)
    compilation.freeze()
    manager = pyslang.analysis.AnalysisManager()
    manager.analyze(compilation)
    compilation.unfreeze()
    graph = pyslang_netlist.NetlistGraph()
    graph.build(compilation, manager)
    return compilation, graph


class NetlistBindingTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.compilation, cls.graph = build_graph()

    def test_find_node_by_id(self):
        nodes = self.graph.find_nodes("top.u_mid.o0")
        self.assertGreaterEqual(len(nodes), 1)
        node = nodes[0]
        again = self.graph.find_node_by_id(node.ID)
        self.assertIsNotNone(again)
        self.assertEqual(again.ID, node.ID)

    def test_node_path_and_source_location(self):
        nodes = self.graph.find_nodes("top.u_mid.o0")
        node = nodes[0]
        self.assertEqual(node.path, "top.u_mid.o0")

        drivers = self.graph.get_bit_drivers("top.u_mid.o0")
        self.assertGreaterEqual(len(drivers), 1)
        bounds, driver = drivers[0]
        self.assertLessEqual(bounds.lower, bounds.upper)
        self.assertTrue(driver.out_edges)
        edge = driver.out_edges[0]
        self.assertIsNotNone(edge.source)
        self.assertIsNotNone(edge.target)
        self.assertTrue(hasattr(edge, "edge_kind"))

    def test_file_table(self):
        self.assertGreaterEqual(self.graph.file_table.size, 1)
        names = {
            self.graph.file_table.get_filename(i)
            for i in range(self.graph.file_table.size)
        }
        self.assertTrue(any(name.endswith("basic.sv") for name in names))

    def test_filter_nodes_and_source_location(self):
        states = self.graph.filter_nodes(pyslang_netlist.NodeKind.State)
        self.assertTrue(any(n.path == "top.q" for n in states))
        for node in states:
            if node.path == "top.q":
                self.assertIsNotNone(node.get_source_location())
                break

    def test_comb_loops_empty(self):
        self.assertEqual(pyslang_netlist.CombLoops(self.graph).get_all_loops(), [])

    def test_serializer_roundtrip(self):
        text = pyslang_netlist.NetlistSerializer.serialize(self.graph)
        graph2 = pyslang_netlist.NetlistGraph()
        pyslang_netlist.NetlistSerializer.deserialize(text, graph2)
        self.assertEqual(graph2.num_nodes(), self.graph.num_nodes())
        self.assertEqual(graph2.num_edges(), self.graph.num_edges())


if __name__ == "__main__":
    unittest.main()
```

- [ ] **Step 2: 运行确认失败**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_bindings_netlist.py" -v
```

Expected: FAIL(`AttributeError`/`RuntimeError`,缺绑定)。

- [ ] **Step 3: 实现绑定**

`pyslang_netlist.cpp` 顶部追加 include:

```cpp
#include "netlist/CombLoops.hpp"
#include "netlist/NetlistSerializer.hpp"
```

在 `NetlistGraph` 绑定链上(`find_nodes_regex` 之后)追加:

```cpp
      .def(
          "find_node_by_id",
          [](netlist::NetlistGraph const& self,
             size_t id) -> netlist::NetlistNode* {
            for (size_t i = 0; i < self.numNodes(); ++i) {
              auto& node = self.getNode(i);
              if (node.ID == id)
                return &node;
            }
            return nullptr;
          },
          nb::arg("id"), nb::rv_policy::reference_internal)
      .def(
          "get_bit_drivers",
          [](netlist::NetlistGraph const& self, std::string_view name) {
            nb::list result;
            for (auto const& bitDriver : self.getBitDrivers(name)) {
              result.append(
                  nb::make_tuple(bitDriver.bounds,
                                 nb::cast(bitDriver.driver,
                                          nb::rv_policy::reference)));
            }
            return result;
          },
          nb::arg("name"))
      .def(
          "get_bit_drivers",
          [](netlist::NetlistGraph const& self, std::string_view name,
             int32_t lower, int32_t upper) {
            nb::list result;
            for (auto const& bitDriver : self.getBitDrivers(
                     name, netlist::DriverBitRange(lower, upper))) {
              result.append(
                  nb::make_tuple(bitDriver.bounds,
                                 nb::cast(bitDriver.driver,
                                          nb::rv_policy::reference)));
            }
            return result;
          },
          nb::arg("name"), nb::arg("lower"), nb::arg("upper"))
      .def_prop_ro(
          "file_table",
          [](netlist::NetlistGraph const& self) -> netlist::FileTable& {
            return self.fileTable;
          },
          nb::rv_policy::reference_internal)
      .def(
          "filter_nodes",
          [](netlist::NetlistGraph const& self, netlist::NodeKind kind) {
            nb::list result;
            for (auto const& node : self.filterNodes(kind))
              result.append(nb::cast(node.get(), nb::rv_policy::reference));
            return result;
          },
          nb::arg("kind"))
```

在 `NetlistNode` 绑定链上(`get_location` 之后)追加:

```cpp
      .def_prop_ro("path",
                   [](netlist::NetlistNode const& self)
                       -> std::optional<std::string> {
                     if (auto path = self.getHierarchicalPath())
                       return std::string(*path);
                     return std::nullopt;
                   })
      .def("get_source_location",
           [](netlist::NetlistNode const& self)
               -> std::optional<SourceLocation> {
             if (auto location = self.getLocation())
               return location->sourceLocation;
             return std::nullopt;
           })
      .def_prop_ro("out_edges",
                   [](netlist::NetlistNode& self) {
                     nb::list result;
                     for (auto& edge : self)
                       result.append(
                           nb::cast(edge.get(), nb::rv_policy::reference));
                     return result;
                   })
      .def_prop_ro("in_edges",
                   [](netlist::NetlistNode& self) {
                     nb::list result;
                     for (auto it = self.inBegin(); it != self.inEnd(); ++it)
                       result.append(nb::cast(*it, nb::rv_policy::reference));
                     return result;
                   })
```

在 `NetlistEdge` 绑定链上(末尾)追加:

```cpp
      .def_prop_ro(
          "source",
          [](netlist::NetlistEdge& self) -> netlist::NetlistNode& {
            return self.getSourceNode();
          },
          nb::rv_policy::reference_internal)
      .def_prop_ro(
          "target",
          [](netlist::NetlistEdge& self) -> netlist::NetlistNode& {
            return self.getTargetNode();
          },
          nb::rv_policy::reference_internal)
      .def_prop_ro("edge_kind",
                   [](netlist::NetlistEdge const& self) {
                     return self.edgeKind;
                   })
```

在模块级(与 `NetlistGraph` 同层)新增:

```cpp
  nb::class_<netlist::FileTable>(m, "FileTable")
      .def("get_filename",
           [](netlist::FileTable const& self, uint32_t index) {
             return std::string(self.getFilename(index));
           },
           nb::arg("index"))
      .def_prop_ro("size", &netlist::FileTable::size);

  nb::class_<netlist::CombLoops>(m, "CombLoops")
      .def(nb::init<netlist::NetlistGraph const&>(), nb::keep_alive<1, 2>(),
           nb::arg("graph"))
      .def("get_all_loops", [](netlist::CombLoops& self) {
        nb::list loops;
        for (auto const& loop : self.getAllLoops()) {
          nb::list nodes;
          for (auto const* node : loop)
            nodes.append(nb::cast(const_cast<netlist::NetlistNode*>(node),
                                  nb::rv_policy::reference));
          loops.append(nodes);
        }
        return loops;
      });

  nb::class_<netlist::NetlistSerializer>(m, "NetlistSerializer")
      .def_static(
          "serialize",
          [](netlist::NetlistGraph const& graph) {
            return netlist::NetlistSerializer::serialize(graph);
          },
          nb::arg("graph"))
      .def_static(
          "deserialize",
          [](std::string_view json, netlist::NetlistGraph& graph) {
            netlist::NetlistSerializer::deserialize(json, graph);
          },
          nb::arg("json"), nb::arg("graph"));
```

`DriverBitRange` 的 `lower`/`upper` 是**属性**(实测 `type(bounds.lower) == int`,不是方法);`NodeKind` 枚举已绑定。

- [ ] **Step 4: 重新构建并运行测试**

```bash
cmake --build build --target pyslang pyslang_netlist -j 8
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_bindings_netlist.py" -v
```

Expected: PASS(6 项)。`bounds.lower`/`bounds.upper` 按属性访问(实测已确认)。

- [ ] **Step 5: 提交**

```bash
git add src/slang-netlist/bindings/python/pyslang_netlist.cpp tests/python/shell/test_bindings_netlist.py
git commit -m "feat(pyslang_netlist): bind bit drivers, node edges, file table, comb loops, serializer"
```

---

### Task 5: Python 包骨架——协议、节点引用、会话管道、`status`

**Files:**
- Create: `python/slang_mhdlc_py/__init__.py`
- Create: `python/slang_mhdlc_py/__main__.py`
- Create: `python/slang_mhdlc_py/protocol.py`
- Create: `python/slang_mhdlc_py/noderef.py`
- Create: `python/slang_mhdlc_py/session.py`
- Create: `python/slang_mhdlc_py/queries.py`(仅 `status` + `METHODS` 骨架)
- Create: `tests/python/shell/test_session.py`

**Interfaces:**
- Consumes: Task 2/3/4 的绑定。
- Produces(后续任务依赖,签名必须一致):
  - `session.DesignSession.build(driver_args, *, load_netlist=None, resolve_assign_bits=True, prop_cuts_across_ports=True, expand_operations=False, black_boxes=()) -> DesignSession`
  - `DesignSession` 属性:`driver`、`compilation`、`analysis_manager`、`graph`、`timings: dict[str,float]`、`ast_available: bool`、`source_manager`、`syntax_trees`、`buffer_id_for_path(path)`
  - `noderef.node_ref(graph, node) -> dict`、`noderef.edge_ref(graph, edge) -> dict`、`noderef.resolve_target(graph, target) -> list[node]`、`noderef.enum_name(enum) -> str`、`noderef.kind_name(kind) -> str`
  - `queries.METHODS: dict[str, callable]`;`queries.status(session)`
  - `protocol.PROTOCOL_VERSION = 1`、`protocol.RpcError(code, message)`

- [ ] **Step 1: 写失败测试 `tests/python/shell/test_session.py`**

```python
"""The in-process pipeline: build, retain, and report status."""

import unittest
from pathlib import Path

from slang_mhdlc_py import queries
from slang_mhdlc_py.session import DesignSession

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class SessionTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = DesignSession.build([str(FIXTURES / "basic.sv")])

    def test_status(self):
        result = queries.status(self.session)
        self.assertEqual(result["protocol"], 1)
        self.assertTrue(result["ast_available"])
        self.assertGreater(result["counts"]["nodes"], 0)
        self.assertIn("netlist", result["timings"])

    def test_session_keeps_objects_alive(self):
        self.assertIsNotNone(self.session.driver)
        self.assertIsNotNone(self.session.compilation)
        self.assertIsNotNone(self.session.analysis_manager)
        self.assertGreater(self.session.graph.num_nodes(), 0)
        self.assertGreaterEqual(len(self.session.syntax_trees), 1)


if __name__ == "__main__":
    unittest.main()
```

- [ ] **Step 2: 运行确认失败**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_session.py" -v
```

Expected: FAIL(`ModuleNotFoundError: slang_mhdlc_py`)。

- [ ] **Step 3: 写 `protocol.py`**

```python
"""Wire protocol constants and the RPC error type."""

PROTOCOL_VERSION = 1

ERROR_INVALID_PARAMS = "invalid_params"
ERROR_NOT_FOUND = "not_found"
ERROR_UNAVAILABLE = "unavailable"
ERROR_EVAL_DISABLED = "eval_disabled"
ERROR_INTERNAL = "internal"


class RpcError(Exception):
    def __init__(self, code, message):
        super().__init__(message)
        self.code = code
        self.message = message
```

- [ ] **Step 4: 写 `noderef.py`**

```python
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
```

(说明:`_overlaps` 里 `upper, lower = target["range"]` 表示 range 按 `[hi, lo]` 传入;变量命名按此顺序。)

- [ ] **Step 5: 写 `session.py`**

```python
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
```

- [ ] **Step 6: 写 `queries.py` 骨架(`status` + `METHODS`)**

```python
"""Query implementations shared by shell, server and client."""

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


def status(session):
    return {
        "protocol": PROTOCOL_VERSION,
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
    }


METHODS = {
    "status": status,
}
```

- [ ] **Step 7: 写 `__init__.py` 与 `__main__.py`**

`__init__.py`:

```python
"""Interactive shell and RPC server for slang-netlist."""
```

`__main__.py`:

```python
from .cli import main

raise SystemExit(main())
```

(此时 `cli.py` 尚不存在;`__main__.py` 的验证推迟到 Task 9。为避免本任务 import 失败,`test_session.py` 不 import `__main__`。)

- [ ] **Step 8: 运行测试至通过**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_session.py" -v
```

Expected: PASS(2 项)。

- [ ] **Step 9: 提交**

```bash
git add python/slang_mhdlc_py tests/python/shell/test_session.py
git commit -m "feat(slang-mhdlc-py): add pipeline session, node refs, protocol skeleton"
```

---

### Task 6: Netlist 查询——find/node/drivers/loads/fan/path/sensitivity/constant/loops/registers

**Files:**
- Modify: `python/slang_mhdlc_py/queries.py`
- Create: `tests/python/shell/test_netlist_queries.py`

**Interfaces:**
- Consumes: Task 5 的 `node_ref`/`edge_ref`/`resolve_target`/`enum_name`。
- Produces(METHODS 新增):`find`、`node`、`drivers`、`loads`、`fan_in`、`fan_out`、`path`、`sensitivity`、`constant_drivers`、`comb_loops`、`registers`。

- [ ] **Step 1: 写失败测试 `tests/python/shell/test_netlist_queries.py`**

```python
"""Graph-level queries over a small design."""

import unittest
from pathlib import Path

from slang_mhdlc_py import queries
from slang_mhdlc_py.session import DesignSession

FIXTURES = Path(__file__).resolve().parent / "fixtures"


def paths(refs):
    return {ref.get("path") for ref in refs}


class NetlistQueryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = DesignSession.build([str(FIXTURES / "basic.sv")])

    def test_find(self):
        result = queries.find(self.session, pattern="top.u_mid.*")
        self.assertGreaterEqual(len(result["nodes"]), 3)
        self.assertIn("top.u_mid.o0", paths(result["nodes"]))

    def test_drivers_per_bit(self):
        result = queries.drivers(self.session, {"path": "top.u_mid.o0"})
        self.assertGreaterEqual(len(result["bits"]), 1)
        kinds = {item["driver"]["kind"] for item in result["bits"]}
        self.assertIn("Port", kinds)
        self.assertTrue(any((item["driver"]["path"] or "").endswith("u_leaf.y")
                            for item in result["bits"]))
        for item in result["bits"]:
            hi, lo = item["bounds"]
            self.assertGreaterEqual(hi, lo)

    def test_drivers_dedup(self):
        result = queries.drivers(self.session, {"path": "top.u_mid.o0"},
                                 dedup=True)
        self.assertGreaterEqual(len(result["drivers"]), 1)
        ids = [ref["id"] for ref in result["drivers"]]
        self.assertEqual(len(ids), len(set(ids)))

    def test_loads_direct(self):
        result = queries.loads(self.session, {"path": "top.u_mid.i1"})
        loaded_paths = {item["node"]["path"] for item in result["loads"]}
        self.assertTrue(
            any(path and "u_leaf" in path for path in loaded_paths))

    def test_fan_in_fan_out(self):
        fan_out = queries.fan_out(self.session, {"path": "top.u_mid.i0"})
        self.assertGreaterEqual(len(fan_out["nodes"]), 1)
        fan_in = queries.fan_in(self.session, {"path": "top.u_mid.o0"})
        self.assertGreaterEqual(len(fan_in["nodes"]), 1)

    def test_path(self):
        result = queries.path(self.session,
                              **{"from": {"path": "top.u_mid.i0"},
                                 "to": {"path": "top.u_mid.o0"}})
        self.assertGreaterEqual(len(result["path"]), 2)
        self.assertIsNone(result["path"][0]["edge"])
        self.assertTrue(all(step["edge"] is not None
                            for step in result["path"][1:]))

    def test_sensitivity(self):
        result = queries.sensitivity(self.session, {"path": "top.q"})
        sources = paths([item["node"] for item in result["sources"]])
        self.assertIn("top.clk", sources)

    def test_constant_drivers_empty(self):
        result = queries.constant_drivers(self.session, {"path": "top.u_mid.o0"})
        self.assertEqual(result["constants"], [])

    def test_comb_loops_empty(self):
        self.assertEqual(queries.comb_loops(self.session)["loops"], [])

    def test_registers(self):
        result = queries.registers(self.session)
        self.assertIn("top.q", paths(result["nodes"]))

    def test_node_detail(self):
        found = queries.find(self.session, pattern="top.u_mid.i1")
        node_id = found["nodes"][0]["id"]
        detail = queries.node(self.session, target={"id": node_id})
        self.assertEqual(detail["node"]["path"], "top.u_mid.i1")
        self.assertGreaterEqual(len(detail["out_edges"]), 1)


if __name__ == "__main__":
    unittest.main()
```

- [ ] **Step 2: 运行确认失败**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_netlist_queries.py" -v
```

Expected: FAIL(`queries.find` 不存在等)。

- [ ] **Step 3: 在 `queries.py` 中实现查询**

在 imports 区追加:

```python
import pyslang_netlist

from .noderef import edge_ref, kind_name, node_ref, resolve_target
```

在 `status` 之后追加实现:

```python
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


def drivers(session, target, dedup=False, limit=DEFAULT_LIMIT, offset=0):
    graph = session.graph
    path = target.get("path")
    if not path:
        raise RpcError("invalid_params",
                       "drivers needs a named target with 'path'")
    if graph.lookup(path) is None:
        raise RpcError("not_found", f"no node matching {path}")
    bit_range = target.get("range")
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


def _glob(text, pattern):
    from fnmatch import fnmatchcase
    return fnmatchcase(text, pattern)
```

`METHODS` 更新为:

```python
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
}
```

注意:`path` 的请求参数含 Python 关键字 `from`,server 分发用 `func(session, **params)` 会触发 `TypeError`;因此 `path` 的签名用 `**params`,测试也用 `**{"from": ...}` 调用。server 端在 Task 10 对 `TypeError` 统一映射为 `invalid_params`。

- [ ] **Step 4: 运行测试至通过**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_netlist_queries.py" -v
```

Expected: PASS(11 项)。若某路径名(如 `top.clk`)在图中的实际节点路径不同,用 `queries.find` 打印实际路径后修正断言(宏/层次名以实际图为准,不改实现)。

- [ ] **Step 5: 提交**

```bash
git add python/slang_mhdlc_py/queries.py tests/python/shell/test_netlist_queries.py
git commit -m "feat(slang-mhdlc-py): add netlist graph queries"
```

---

### Task 7: AST 查询——ports / params / connections / hierarchy

**Files:**
- Modify: `python/slang_mhdlc_py/queries.py`
- Create: `tests/python/shell/test_ast_queries.py`
- Create: `tests/python/shell/fixtures/generate.sv`(generate 场景,fix round 增补)

**Interfaces:**
- Consumes: `DesignSession.require_ast()`、`pyslang.ast` 符号绑定。
- Produces(METHODS 新增):`ports`、`params`、`connections`、`hierarchy`;内部 `_find_instance(session, path=None)`、`_instances_under`、`_walk_instances`、`_graph_ports`。

- [ ] **Step 1: 写失败测试 `tests/python/shell/test_ast_queries.py`**

```python
"""AST-level queries: ports, parameters, connections, hierarchy."""

import tempfile
import unittest
from pathlib import Path

import pyslang_netlist

from slang_mhdlc_py import queries
from slang_mhdlc_py.session import DesignSession

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class AstQueryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = DesignSession.build([str(FIXTURES / "basic.sv")])

    def test_params(self):
        result = queries.params(self.session, instance="top.u_mid")
        by_name = {item["name"]: item for item in result["params"]}
        self.assertIn("W", by_name)
        self.assertEqual(str(by_name["W"]["value"]), "8")
        self.assertTrue(by_name["W"]["is_overridden"])

    def test_ports(self):
        result = queries.ports(self.session, instance="top.u_mid")
        by_name = {item["name"]: item for item in result["ports"]}
        self.assertEqual(set(by_name), {"i0", "i1", "o0"})
        self.assertTrue(by_name["i0"]["connected"])
        self.assertEqual(by_name["o0"]["width"], 8)
        self.assertIn("logic", by_name["i0"]["type"])

    def test_connections(self):
        result = queries.connections(self.session, instance="top.u_mid")
        by_name = {item["port"]: item for item in result["connections"]}
        self.assertEqual(by_name["i0"]["actual"], "x")
        self.assertEqual(by_name["i1"]["actual"], "z")
        self.assertEqual(by_name["o0"]["actual"], "y")

    def test_hierarchy(self):
        result = queries.hierarchy(self.session)
        found = {item["path"] for item in result["instances"]}
        self.assertIn("top", found)
        self.assertIn("top.u_mid", found)
        self.assertIn("top.u_mid.u_leaf", found)
        leaf = next(item for item in result["instances"]
                    if item["path"] == "top.u_mid.u_leaf")
        self.assertEqual(leaf["definition"], "leaf")

    def test_ports_include_node_ref(self):
        result = queries.ports(self.session, instance="top.u_mid")
        for item in result["ports"]:
            self.assertIsNotNone(item["node"])
            self.assertEqual(item["node"]["path"], item["path"])
            self.assertEqual(item["node"]["kind"], "Port")

    def test_params_is_local(self):
        result = queries.params(self.session, instance="top.u_mid")
        by_name = {item["name"]: item for item in result["params"]}
        self.assertFalse(by_name["W"]["is_local"])
        self.assertNotIn("is_local_param", by_name["W"])

    def test_ports_graph_only(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "netlist.json"
            path.write_text(
                pyslang_netlist.NetlistSerializer.serialize(self.session.graph))
            session = DesignSession.build([], load_netlist=str(path))
            result = queries.ports(session)
            by_name = {item["name"]: item for item in result["ports"]}
            self.assertEqual(set(by_name), {"clk", "q"})
            self.assertEqual(by_name["q"]["width"], 8)
            self.assertIsNone(by_name["q"]["type"])
            self.assertIsNotNone(by_name["q"]["node"])
            self.assertFalse(session.ast_available)

    def test_hierarchy_includes_generate(self):
        session = DesignSession.build([str(FIXTURES / "generate.sv")])
        result = queries.hierarchy(session)
        found = {item["path"] for item in result["instances"]}
        self.assertIn("gtop", found)
        self.assertIn("gtop.g[0].u", found)
        self.assertIn("gtop.g[1].u", found)
        entry = next(item for item in result["instances"]
                     if item["path"] == "gtop.g[0].u")
        self.assertEqual(entry["definition"], "gleaf")
        self.assertEqual(entry["depth"], 1)

    def test_generate_instance_queries(self):
        session = DesignSession.build([str(FIXTURES / "generate.sv")])
        ports = queries.ports(session, instance="gtop.g[0].u")
        self.assertEqual({item["name"] for item in ports["ports"]},
                         {"a", "b", "y"})
        conns = queries.connections(session, instance="gtop.g[0].u")
        by_port = {item["port"]: item for item in conns["connections"]}
        self.assertEqual(by_port["a"]["actual"], "x")
        params = queries.params(session, instance="gtop.g[0].u")
        by_name = {item["name"]: item for item in params["params"]}
        self.assertIn("WIDTH", by_name)


if __name__ == "__main__":
    unittest.main()
```

- [ ] **Step 1b: 写夹具 `tests/python/shell/fixtures/generate.sv`**

```systemverilog
module gleaf #(parameter int WIDTH = 4) (
    input  logic [WIDTH-1:0] a,
    input  logic [WIDTH-1:0] b,
    output logic [WIDTH-1:0] y
);
  assign y = a & b;
endmodule

module gtop(input logic clk, output logic [7:0] q);
  logic [7:0] x;
  logic [7:0] z;
  for (genvar i = 0; i < 2; i++) begin : g
    gleaf #(.WIDTH(8)) u (.a(x), .b(z), .y());
  end
  always_ff @(posedge clk) q <= z;
endmodule
```

- [ ] **Step 2: 运行确认失败**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_ast_queries.py" -v
```

Expected: FAIL。

- [ ] **Step 3: 在 `queries.py` 中实现**

imports 追加:

```python
import pyslang
```

在 `registers` 之后追加:

```python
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
            "direction": kind_name(port.direction),
            "width": width,
            "bounds": bounds,
            "type": _type_text(port.type),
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
            actual = _syntax_text(expression.syntax)
            start = expression.sourceRange.start
            location = {
                "file": str(sm.getFileName(start)),
                "line": sm.getLineNumber(start),
                "column": sm.getColumnNumber(start),
            }
        iface_symbol = connection.ifaceConn[0]
        items.append({
            "port": str(connection.port.name),
            "direction": kind_name(connection.port.direction),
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
```

`METHODS` 增加:

```python
    "ports": ports,
    "params": params,
    "connections": connections,
    "hierarchy": hierarchy,
```

- [ ] **Step 4: 运行测试至通过**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_ast_queries.py" -v
```

Expected: PASS(9 项,含 fix round 增补的 ports node/is_local/graph-only、generate 层次与 generate 实例查询)。已实证:`ParameterSymbol` 的 `isOverridden/isLocalParam/isPortParam/isBodyParam` 是 camelCase **bool 属性**;`TypePrinter` 需 `append(type)` 后 `toString()`;`parameter.declaredType` 是 `DeclaredType` 包装(不是 `ast.Type`),类型文本用 `parameter.type`;`connection.ifaceConn` 是 `(symbol, modport)` 二元组(非接口连接时为 `(None, None)`);实例符号的接口标志是 `isInterface` 属性;GenerateBlock/GenerateBlockArray 是可迭代 Scope,generate 实例路径形如 `gtop.g[0].u`;`find_nodes` 的 `*` 不跨越 `.`。

- [ ] **Step 5: 提交**

```bash
git add python/slang_mhdlc_py/queries.py tests/python/shell/test_ast_queries.py tests/python/shell/fixtures/generate.sv
git commit -m "feat(slang-mhdlc-py): add ports, params, connections, hierarchy queries"
```

---

### Task 8: 宏查询——macros / scan_macro_uses / macro_expansion_at / where / source_at / print_syntax

**Files:**
- Modify: `python/slang_mhdlc_py/queries.py`
- Modify: `tests/python/shell/fixtures/macros.sv`(`b` 改为 output 端口,宏驱动的 driver 节点才可见)
- Create: `tests/python/shell/test_macro_queries.py`

**Interfaces:**
- Consumes: `session.buffer_id_for_path`、`session.require_ast()`、Task 3 的绑定、`pyslang.SourceManager` 宏 API。
- Produces(METHODS 新增):`macros`、`scan_macro_uses`、`macro_expansion_at`、`where`、`source_at`、`print_syntax`;内部 `_macro_chain`、`_offset_of`、`_loc_dict`、`_macro_definitions`、`_definition_before`、`_expanded_definitions`、`_body_call_text`、`_nested_uses`、`_usage_ref_at`。

- [ ] **Step 1: 写失败测试 `tests/python/shell/test_macro_queries.py`**

```python
"""Macro definition, usage scan and expansion-chain queries."""

import unittest
from pathlib import Path

from slang_mhdlc_py import queries
from slang_mhdlc_py.session import DesignSession

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class MacroQueryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.session = DesignSession.build([str(FIXTURES / "macros.sv")])
        cls.macros_file = str(FIXTURES / "macros.sv")

    def test_macros_list(self):
        names = {m["name"] for m in queries.macros(self.session)["macros"]}
        self.assertEqual(names, {"MAKE_ASSIGN", "NESTED_ASSIGN"})

    def test_scan_wildcard_top_level(self):
        result = queries.scan_macro_uses(self.session, pattern="MAKE_*")
        self.assertEqual(len(result["uses"]), 1)
        use = result["uses"][0]
        self.assertEqual(use["name"], "MAKE_ASSIGN")
        self.assertFalse(use["nested"])
        self.assertIn("MAKE_ASSIGN", use["call_text"])

    def test_scan_regex_and_nested(self):
        regex = queries.scan_macro_uses(self.session, pattern="MAKE_.*",
                                        match="regex", nested="only")
        self.assertEqual(len(regex["uses"]), 1)
        self.assertTrue(regex["uses"][0]["nested"])
        self.assertEqual(regex["uses"][0]["enclosing_macro"], "NESTED_ASSIGN")

        both = queries.scan_macro_uses(self.session, pattern="MAKE_*",
                                       nested="include")
        self.assertEqual(len(both["uses"]), 2)

    def test_macro_expansion_at_call_site(self):
        result = queries.macro_expansion_at(
            self.session, file=self.macros_file, line=6, column=2)
        self.assertTrue(result["is_macro"])
        self.assertEqual(result["chain"][0]["macro"], "MAKE_ASSIGN")
        self.assertIn("MAKE_ASSIGN", result["chain"][0]["call_text"])

    def test_macro_expansion_at_nested_call_site(self):
        result = queries.macro_expansion_at(
            self.session, file=self.macros_file, line=7, column=2)
        self.assertTrue(result["is_macro"])
        names = [step["macro"] for step in result["chain"]]
        self.assertIn("NESTED_ASSIGN", names)

    def test_where_on_macro_generated_node(self):
        drivers = queries.drivers(self.session, {"path": "mtop.b"})
        assignment_ids = [item["driver"]["id"] for item in drivers["bits"]
                          if item["driver"]["kind"] == "Assignment"]
        self.assertTrue(assignment_ids)
        result = queries.where(self.session, {"id": assignment_ids[0]})
        self.assertIn("source", result)
        self.assertIn("macro", result)

    def test_source_at(self):
        result = queries.source_at(self.session, file=self.macros_file,
                                   line=1)
        self.assertIn("MAKE_ASSIGN", result["text"])

    def test_print_syntax_expands_macros(self):
        result = queries.print_syntax(self.session, scope="mtop",
                                      expand_macros=True)
        self.assertIn("assign", result["text"])


if __name__ == "__main__":
    unittest.main()
```

- [ ] **Step 1b: 更新夹具 `tests/python/shell/fixtures/macros.sv`**

把 `mtop` 的 `b` 改成 output 端口(去掉内部的 `logic [7:0] b;`):

```systemverilog
`define MAKE_ASSIGN(dst, src) assign dst = src;
`define NESTED_ASSIGN(dst, src) `MAKE_ASSIGN(dst, src)

module mtop(output logic [7:0] b);
  logic [7:0] a;
  `MAKE_ASSIGN(b, a)
  `NESTED_ASSIGN(b, a)
endmodule
```

原因:`where` 测试要取到"宏生成的 Assignment driver";普通变量不建网表节点,只有端口节点可见。改后 `mtop.b` 的逐位 driver 为两个宏生成的 Assignment。注意:删除内部 `logic [7:0] b;` 行使宏调用行号前移一行——`MAKE_ASSIGN` 调用在第 6 行、`NESTED_ASSIGN` 调用在第 7 行(测试常量已按此设定)。

- [ ] **Step 2: 运行确认失败**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_macro_queries.py" -v
```

Expected: FAIL。

- [ ] **Step 3: 在 `queries.py` 中实现**

imports 追加:

```python
import re
from fnmatch import fnmatchcase
```

在 `hierarchy` 之后追加:

```python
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
    return text[start.offset:end.offset]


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
            if source_range.start.offset <= offset <= source_range.end.offset:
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
```

`METHODS` 增加:

```python
    "macros": macros,
    "scan_macro_uses": scan_macro_uses,
    "macro_expansion_at": macro_expansion_at,
    "where": where,
    "source_at": source_at,
    "print_syntax": print_syntax,
```

- [ ] **Step 4: 运行测试至通过**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_macro_queries.py" -v
```

Expected: PASS(8 项)。已实证/裁决:
- `Token.location`/`valueText`/`rawText`、`DefineDirectiveSyntax.directive.location`/`name.valueText`、`SourceLocation.buffer`/`offset` 均为**属性**(不是方法);`SourceRange.end.offset` 为开区间,`text[start.end:end.offset]` 即原文。
- 本仓库 vendored slang 的 `MacroRefMetadata` **只记录顶层宏使用**(宏体内的嵌套调用在 `expandReplacementList` 中展开,不再记录)。因此 `scan_macro_uses` 的 nested 结果由"已展开宏的定义体 token"推导:定义体里 kind==Directive 且名字是已知宏的 token 即嵌套使用;`enclosing_macro` 取定义名,`call_site` 取定义体内 token 位置(而非 spec 所写的展开 buffer 位置);对未展开宏不报告,语义上仍满足"仅实际展开的使用"。
- 文件调用点位置的 `isMacroLoc` 为 False、`getExpansionRange` 会抛 bad_variant_access;故 `macro_expansion_at` 改为在 `get_macro_refs()` 中按文件 buffer/offset 匹配 usage(测试 line 7 column 2 即反引号起点),返回该 usage 的单步链;`where`/`_macro_chain` 仍然只从宏 buffer 位置向上溯(节点位置已实证是宏 loc)。
- `print_syntax(scope=...)`:顶层隐式实例的 `inst.syntax` 为 None,改用 `inst.definition.syntax`(ModuleDeclarationSyntax,展开宏后含 `assign`),仍有 None 时回退打印所有 syntax tree。
- 测试常量按约定:line 1 基、column 0 基。

- [ ] **Step 5: 提交**

```bash
git add python/slang_mhdlc_py/queries.py tests/python/shell/test_macro_queries.py tests/python/shell/fixtures/macros.sv
git commit -m "feat(slang-mhdlc-py): add macro definition, usage, expansion queries"
```

---

### Task 9: Shell REPL 与 CLI(`--interactive`)

**Files:**
- Create: `python/slang_mhdlc_py/fmt.py`
- Create: `python/slang_mhdlc_py/shell.py`
- Create: `python/slang_mhdlc_py/cli.py`
- Create: `tests/python/shell/test_shell.py`

**Interfaces:**
- Consumes: `queries.METHODS`、`DesignSession.build`。
- Produces:
  - `cli.main(argv=None) -> int`;`cli.Options`(字段:`interactive/server/attach/socket/listen/allow_eval/plain/history/load_netlist/resolve_assign_bits/prop_cuts_across_ports/expand_operations/black_boxes`)
  - `cli.split_argv(argv) -> (Options, rest: list[str])`
  - `shell.run_local(session, opts)`、`shell.run_remote(socket_path, opts)`(远程在 Task 11 接线,本任务先实现 `run_local`)

- [ ] **Step 1: 写失败测试 `tests/python/shell/test_shell.py`**

```python
"""Drive the local REPL through stdin."""

import subprocess
import sys
import unittest
from pathlib import Path

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class ShellTest(unittest.TestCase):
    def test_interactive_status(self):
        result = subprocess.run(
            [sys.executable, "-m", "slang_mhdlc_py",
             str(FIXTURES / "basic.sv"), "--interactive", "--plain"],
            input="status()\n",
            capture_output=True, text=True, timeout=180)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("slang-mhdlc-py", result.stderr)


if __name__ == "__main__":
    unittest.main()
```

- [ ] **Step 2: 运行确认失败**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_shell.py" -v
```

Expected: FAIL(`cli` 模块不存在 / 参数不支持)。

- [ ] **Step 3: 写 `fmt.py`**

```python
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
```

- [ ] **Step 4: 写 `shell.py`**

```python
"""Interactive REPL front end (local or remote)."""

import contextlib
import json
import os

from . import fmt, queries

HELPER_NAMES = tuple(queries.METHODS)


def _make_helpers(call):
    def make(name):
        def helper(**params):
            result = call(name, **params)
            print(fmt.render(name, result))
            return result

        helper.__name__ = name
        helper.__doc__ = f"Run the {name!r} query and print the result."
        return helper

    return {name: make(name) for name in HELPER_NAMES}


def _banner(session):
    counts = f"nodes={session.graph.num_nodes()} edges={session.graph.num_edges()}"
    return (
        "slang-mhdlc-py interactive shell\n"
        f"design: {counts}, ast={'yes' if session.ast_available else 'no'}\n"
        "helpers: " + ", ".join(HELPER_NAMES) + "\n"
        "objects: s (session), graph, compilation, analysis_manager, driver\n"
    )


def _repl(namespace, opts, banner):
    if not getattr(opts, "plain", False):
        try:
            from IPython import embed
        except ImportError:
            pass
        else:
            embed(user_ns=namespace, banner1=banner, exit_msg="")
            return 0

    import code
    import readline

    history = os.path.expanduser(
        getattr(opts, "history", None) or "~/.slang-mhdlc-py_history")
    with contextlib.suppress(OSError):
        readline.read_history_file(history)
    try:
        code.interact(banner=banner, local=namespace, exitmsg="")
    finally:
        with contextlib.suppress(OSError):
            readline.write_history_file(history)
    return 0


def run_local(session, opts):
    def call(name, **params):
        return queries.METHODS[name](session, **params)

    namespace = {
        "s": session,
        "graph": session.graph,
        "compilation": session.compilation,
        "analysis_manager": session.analysis_manager,
        "driver": session.driver,
    }
    namespace.update(_make_helpers(call))
    return _repl(namespace, opts, _banner(session))


def run_remote(socket_path, opts):
    from .client import RemoteSession

    remote = RemoteSession(socket_path)

    def call(name, **params):
        return remote.call(name, **params)

    namespace = {"s": remote}
    namespace.update(_make_helpers(call))
    banner = ("slang-mhdlc-py remote shell\n"
              f"socket: {socket_path}\n"
              "helpers: " + ", ".join(HELPER_NAMES) + "\n")
    try:
        return _repl(namespace, opts, banner)
    finally:
        remote.close()
```

(说明:本任务 `run_remote` 引用 Task 11 的 `client.py`;本任务只测 `run_local`,`run_remote` 在 Task 11 验收。)

- [ ] **Step 5: 写 `cli.py`**

```python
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
```

- [ ] **Step 6: 运行测试至通过**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_shell.py" -v
```

Expected: PASS。若 stdin EOF 后 `code.interact` 的退出码非 0,改用 `code.InteractiveConsole(namespace)` + `interact(banner, exitmsg="")` 同样在 EOF 结束;以实际行为为准保持返回 0。

- [ ] **Step 7: 提交**

```bash
git add python/slang_mhdlc_py/{fmt.py,shell.py,cli.py} tests/python/shell/test_shell.py
git commit -m "feat(slang-mhdlc-py): add interactive REPL and CLI dispatch"
```

---

### Task 10: Server——NDJSON over Unix socket

**Files:**
- Create: `python/slang_mhdlc_py/server.py`
- Create: `tests/python/shell/test_server.py`

**Interfaces:**
- Consumes: `queries.METHODS`、`DesignSession`、`protocol`。
- Produces:`server.serve(session, opts) -> int`;启动后 stdout 打印
  `{"event":"ready","socket":...,"pid":...,"protocol":1}`;支持 `shutdown`、可选 `eval`。

- [ ] **Step 1: 写失败测试 `tests/python/shell/test_server.py`**

```python
"""Start a real server process and speak NDJSON to it."""

import json
import os
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

FIXTURES = Path(__file__).resolve().parent / "fixtures"


def rpc(socket_path, method, params=None, req_id=1):
    payload = json.dumps({"id": req_id, "method": method,
                          "params": params or {}})
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.connect(socket_path)
        sock.sendall(payload.encode() + b"\n")
        reader = sock.makefile("rb")
        return json.loads(reader.readline())


class ServerTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.socket_path = os.path.join(cls.tmp.name, "design.sock")
        env = os.environ.copy()
        cls.proc = subprocess.Popen(
            [sys.executable, "-m", "slang_mhdlc_py",
             str(FIXTURES / "basic.sv"),
             "--server", "--socket", cls.socket_path],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
        line = cls.proc.stdout.readline()
        cls.ready = json.loads(line)
        assert cls.ready["event"] == "ready", line

    @classmethod
    def tearDownClass(cls):
        if cls.proc.poll() is None:
            cls.proc.terminate()
            try:
                cls.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                cls.proc.kill()
        cls.proc.stdout.close()
        cls.proc.stderr.close()
        cls.tmp.cleanup()

    def test_ready_line(self):
        self.assertEqual(self.ready["protocol"], 1)
        self.assertTrue(os.path.exists(self.socket_path))

    def test_status(self):
        response = rpc(self.socket_path, "status")
        self.assertTrue(response["ok"])
        self.assertGreater(response["result"]["counts"]["nodes"], 0)

    def test_query(self):
        response = rpc(self.socket_path, "drivers",
                       {"target": {"path": "top.u_mid.o0"}})
        self.assertTrue(response["ok"])
        self.assertGreaterEqual(len(response["result"]["bits"]), 1)

    def test_unknown_method(self):
        response = rpc(self.socket_path, "no_such_method")
        self.assertFalse(response["ok"])
        self.assertEqual(response["error"]["code"], "invalid_params")

    def test_bad_json(self):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.connect(self.socket_path)
            sock.sendall(b"{not json\n")
            reader = sock.makefile("rb")
            response = json.loads(reader.readline())
        self.assertFalse(response["ok"])
        self.assertIsNone(response["id"])

    def test_eval_disabled_by_default(self):
        response = rpc(self.socket_path, "eval", {"expr": "1 + 1"})
        self.assertFalse(response["ok"])
        self.assertEqual(response["error"]["code"], "eval_disabled")

    def test_zz_shutdown(self):
        response = rpc(self.socket_path, "shutdown")
        self.assertTrue(response["ok"])
        deadline = time.time() + 15
        while time.time() < deadline and self.proc.poll() is None:
            time.sleep(0.1)
        self.assertIsNotNone(self.proc.poll())
        self.assertFalse(os.path.exists(self.socket_path))

    def test_oversized_line_rejected(self):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.connect(self.socket_path)
            sock.sendall(b"{" + b" " * (16 * 1024 * 1024) + b"}\n")
            reader = sock.makefile("rb")
            response = json.loads(reader.readline())
        self.assertFalse(response["ok"])
        self.assertEqual(response["error"]["code"], "invalid_params")
        response = rpc(self.socket_path, "status")
        self.assertTrue(response["ok"])

    def test_socket_path_not_a_socket(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "not_a_socket")
            Path(path).write_text("keep me")
            result = subprocess.run(
                [sys.executable, "-m", "slang_mhdlc_py",
                 str(FIXTURES / "basic.sv"),
                 "--server", "--socket", path],
                capture_output=True, text=True, timeout=180)
            self.assertEqual(result.returncode, 1)
            self.assertEqual(Path(path).read_text(), "keep me")


if __name__ == "__main__":
    unittest.main()
```

注意:unittest 按方法名排序执行;`shutdown` 会终止 server,因此其测试命名为
`test_zz_shutdown` 以保证最后执行。

- [ ] **Step 2: 运行确认失败**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_server.py" -v
```

Expected: FAIL(`server` 模块不存在 / 进程启动失败)。

- [ ] **Step 3: 写 `server.py`**

```python
"""NDJSON RPC server over a Unix domain socket (optional TCP)."""

import contextlib
import json
import os
import signal
import socketserver
import stat
import sys
import threading

from . import queries
from .protocol import PROTOCOL_VERSION, RpcError

MAX_LINE_BYTES = 16 * 1024 * 1024


class _State:
    def __init__(self, session, allow_eval):
        self.session = session
        self.allow_eval = allow_eval
        self.lock = threading.Lock()
        self.servers = []


def _eval_namespace(session):
    return {
        "s": session,
        "graph": session.graph,
        "compilation": session.compilation,
        "analysis_manager": session.analysis_manager,
        "driver": session.driver,
        "queries": queries,
    }


def _dispatch(state, request):
    method = request.get("method")
    params = request.get("params") or {}
    if not isinstance(params, dict):
        raise RpcError("invalid_params", "params must be an object")
    if method == "shutdown":
        return {"ok": True, "__shutdown": True}
    if method == "eval":
        if not state.allow_eval:
            raise RpcError("eval_disabled",
                           "eval is disabled; start with --allow-eval")
        expression = params.get("expr", "")
        with state.lock:
            value = eval(expression, _eval_namespace(state.session))  # noqa: S307
        try:
            json.dumps(value)
            return {"result": value}
        except TypeError:
            return {"result": repr(value)}
    func = queries.METHODS.get(method)
    if func is None:
        raise RpcError("invalid_params", f"unknown method: {method}")
    with state.lock:
        return {"result": func(state.session, **params)}


class _Handler(socketserver.StreamRequestHandler):
    def handle(self):
        while True:
            line = self.rfile.readline(MAX_LINE_BYTES + 1)
            if not line:
                return
            if len(line) > MAX_LINE_BYTES:
                if not line.endswith(b"\n"):
                    while True:
                        chunk = self.rfile.readline(MAX_LINE_BYTES)
                        if not chunk or chunk.endswith(b"\n"):
                            break
                response = {"id": None, "ok": False,
                            "error": {"code": "invalid_params",
                                      "message": "request line exceeds 16MB limit"}}
                self.wfile.write(json.dumps(response).encode() + b"\n")
                self.wfile.flush()
                continue
            if not line.strip():
                continue
            req_id = None
            shutdown = False
            try:
                request = json.loads(line)
                req_id = request.get("id")
                payload = _dispatch(self.server.state, request)
                shutdown = payload.pop("__shutdown", False)
                response = {"id": req_id, "ok": True, **payload}
            except RpcError as error:
                response = {"id": req_id, "ok": False,
                            "error": {"code": error.code,
                                      "message": error.message}}
            except (json.JSONDecodeError, TypeError, ValueError) as error:
                response = {"id": req_id, "ok": False,
                            "error": {"code": "invalid_params",
                                      "message": str(error)}}
            except Exception as error:  # noqa: BLE001
                response = {"id": req_id, "ok": False,
                            "error": {"code": "internal",
                                      "message": str(error)}}
            self.wfile.write(json.dumps(response).encode() + b"\n")
            self.wfile.flush()
            if shutdown:
                for server in self.server.state.servers:
                    threading.Timer(0.1, server.shutdown).start()


class _UnixServer(socketserver.ThreadingUnixStreamServer):
    daemon_threads = True

    def __init__(self, path, state):
        self.state = state
        super().__init__(path, _Handler)


class _TcpServer(socketserver.ThreadingTCPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address, state):
        self.state = state
        super().__init__(address, _Handler)


def _socket_is_live(path):
    import socket
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.connect(path)
        return True
    except OSError:
        return False


def _prepare_socket_path(path):
    directory = os.path.dirname(os.path.abspath(path))
    os.makedirs(directory, mode=0o700, exist_ok=True)
    if not os.path.lexists(path):
        return
    if _socket_is_live(path):
        raise RuntimeError(f"another server is already listening on {path}")
    try:
        mode = os.lstat(path).st_mode
    except OSError as error:
        raise RuntimeError(f"cannot inspect {path}: {error}") from error
    if not stat.S_ISSOCK(mode):
        raise RuntimeError(f"{path} exists and is not a socket")
    os.unlink(path)


def serve(session, opts):
    path = opts.socket
    if not path:
        print("error: --server requires --socket PATH", file=sys.stderr)
        return 1
    try:
        _prepare_socket_path(path)
    except RuntimeError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    state = _State(session, opts.allow_eval)
    unix_server = _UnixServer(path, state)
    state.servers.append(unix_server)

    if opts.listen:
        host, _, port = opts.listen.rpartition(":")
        tcp_server = _TcpServer((host or "127.0.0.1", int(port)), state)
        state.servers.append(tcp_server)
        threading.Thread(target=tcp_server.serve_forever,
                         daemon=True).start()

    os.chmod(path, 0o600)
    print(json.dumps({
        "event": "ready",
        "socket": os.path.abspath(path),
        "pid": os.getpid(),
        "protocol": PROTOCOL_VERSION,
    }), flush=True)

    def stop(signum, frame):
        raise KeyboardInterrupt

    signal.signal(signal.SIGTERM, stop)

    try:
        unix_server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        for server in state.servers:
            server.server_close()
        with contextlib.suppress(FileNotFoundError):
            os.unlink(path)
    return 0
```

(说明:`shutdown` 的响应先写出,再由 `threading.Timer` 在后台触发 `server.shutdown()`;不能在 handler 线程内同步调用,否则会阻塞在 `serve_forever` 的退出等待上。)

- [ ] **Step 4: 运行测试至通过**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_server.py" -v
```

Expected: PASS(9 项,含 fix round 增补的 16MB 超限行与非 socket 路径拒绝)。

- [ ] **Step 5: 提交**

```bash
git add python/slang_mhdlc_py/server.py tests/python/shell/test_server.py
git commit -m "feat(slang-mhdlc-py): add NDJSON unix-socket server"
```

---

### Task 11: Client——RemoteSession、一次性调用、远程 REPL

**Files:**
- Create: `python/slang_mhdlc_py/client.py`
- Create: `tests/python/shell/test_client.py`
- Modify: `python/slang_mhdlc_py/cli.py`(已在本计划中写好 attach 分支,无需再改)

**Interfaces:**
- Consumes: 协议、server。
- Produces:`client.RemoteSession(path)`(`.call(method, **params)`、动态方法属性、`.close()`)、`client.one_shot(path, method, params_json) -> int`;`shell.run_remote` 可用。

- [ ] **Step 1: 写失败测试 `tests/python/shell/test_client.py`**

```python
"""Client library and one-shot CLI against a live server."""

import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path

from slang_mhdlc_py.client import RemoteSession
from slang_mhdlc_py.protocol import RpcError

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class ClientTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.socket_path = os.path.join(cls.tmp.name, "design.sock")
        env = os.environ.copy()
        cls.proc = subprocess.Popen(
            [sys.executable, "-m", "slang_mhdlc_py",
             str(FIXTURES / "basic.sv"),
             "--server", "--socket", cls.socket_path],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
        cls.ready = json.loads(cls.proc.stdout.readline())

    @classmethod
    def tearDownClass(cls):
        if cls.proc.poll() is None:
            cls.proc.terminate()
            try:
                cls.proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                cls.proc.kill()
        cls.proc.stdout.close()
        cls.proc.stderr.close()
        cls.tmp.cleanup()

    def test_remote_session(self):
        remote = RemoteSession(self.socket_path)
        try:
            result = remote.status()
            self.assertEqual(result["protocol"], 1)
            drivers = remote.drivers(target={"path": "top.u_mid.o0"})
            self.assertGreaterEqual(len(drivers["bits"]), 1)
        finally:
            remote.close()

    def test_one_shot_cli(self):
        result = subprocess.run(
            [sys.executable, "-m", "slang_mhdlc_py",
             "--attach", self.socket_path, "status"],
            capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        payload = json.loads(result.stdout)
        self.assertGreater(payload["counts"]["nodes"], 0)

    def test_remote_shell(self):
        result = subprocess.run(
            [sys.executable, "-m", "slang_mhdlc_py",
             "--attach", self.socket_path, "--interactive", "--plain"],
            input="status()\n", capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("remote shell", result.stderr)

    def test_protocol_mismatch(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "fake.sock")
            server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            server.bind(path)
            server.listen(1)

            def serve_once():
                conn, _ = server.accept()
                with conn:
                    reader = conn.makefile("rb")
                    request = json.loads(reader.readline())
                    conn.sendall(json.dumps({
                        "id": request["id"],
                        "ok": True,
                        "result": {"protocol": 999},
                    }).encode() + b"\n")

            thread = threading.Thread(target=serve_once, daemon=True)
            thread.start()
            try:
                with self.assertRaises(RpcError) as caught:
                    RemoteSession(path)
                self.assertIn("protocol", str(caught.exception))
            finally:
                server.close()


if __name__ == "__main__":
    unittest.main()
```

- [ ] **Step 2: 运行确认失败**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_client.py" -v
```

Expected: FAIL(`client` 模块不存在)。

- [ ] **Step 3: 写 `client.py`**

```python
"""Synchronous RPC client for the slang-mhdlc-py server."""

import json
import socket

from .protocol import PROTOCOL_VERSION, RpcError


class RemoteSession:
    def __init__(self, socket_path):
        self._socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self._socket.connect(socket_path)
        self._reader = self._socket.makefile("rb")
        self._next_id = 0
        status = self.call("status")
        version = status.get("protocol") if isinstance(status, dict) else None
        if version != PROTOCOL_VERSION:
            self.close()
            raise RpcError(
                "internal",
                f"protocol mismatch: server={version} "
                f"client={PROTOCOL_VERSION}")

    def call(self, method, **params):
        self._next_id += 1
        request = {"id": self._next_id, "method": method, "params": params}
        self._socket.sendall(json.dumps(request).encode() + b"\n")
        line = self._reader.readline()
        if not line:
            raise RpcError("internal", "server closed the connection")
        response = json.loads(line)
        if not response.get("ok"):
            error = response.get("error") or {}
            raise RpcError(error.get("code", "internal"),
                           error.get("message", "unknown error"))
        return response.get("result")

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        return lambda **params: self.call(name, **params)

    def close(self):
        self._reader.close()
        self._socket.close()


def one_shot(socket_path, method, params_json):
    import sys
    try:
        params = json.loads(params_json) if params_json else {}
    except json.JSONDecodeError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    remote = RemoteSession(socket_path)
    try:
        result = remote.call(method, **params)
    except RpcError as error:
        print(json.dumps({"ok": False,
                          "error": {"code": error.code,
                                    "message": error.message}},
                         indent=2), file=sys.stderr)
        return 1
    finally:
        remote.close()
    print(json.dumps(result, indent=2))
    return 0
```

- [ ] **Step 4: 运行测试至通过**

```bash
/opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_client.py" -v
```

Expected: PASS(4 项,含 fix round 增补的 test_protocol_mismatch)。

- [ ] **Step 5: 提交**

```bash
git add python/slang_mhdlc_py/client.py tests/python/shell/test_client.py
git commit -m "feat(slang-mhdlc-py): add RPC client, one-shot CLI, remote shell"
```

---

### Task 12: `--load-netlist`、打包、CMake 集成与文档

**Files:**
- Create: `tests/python/shell/test_load_netlist.py`
- Modify: `pyproject.toml`(console script 与 wheel 包声明)
- Modify: `README.md`(新增 Interactive shell / Server 简短章节)
- Modify: `docs/workbook.org` 无需改动(项目记录在 slang-mhdlc 工作流中更新;本任务只在 README 记录用法)

**Interfaces:**
- Consumes: `SLANG_NETLIST_BIN` 环境变量(ctest 注入)、`DesignSession.build(..., load_netlist=...)`。
- Produces: 安装入口 `slang-mhdlc-py`;全量 ctest 通过。

- [ ] **Step 1: 写失败测试 `tests/python/shell/test_load_netlist.py`**

```python
"""--load-netlist sessions serve graph queries but reject AST queries."""

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

from slang_mhdlc_py import queries
from slang_mhdlc_py.protocol import RpcError
from slang_mhdlc_py.session import DesignSession

FIXTURES = Path(__file__).resolve().parent / "fixtures"


class LoadNetlistTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.netlist_path = os.path.join(cls.tmp.name, "design.json")
        binary = os.environ["SLANG_NETLIST_BIN"]
        subprocess.run([binary, str(FIXTURES / "basic.sv"),
                        "--save-netlist", cls.netlist_path],
                       check=True, capture_output=True, text=True)
        cls.session = DesignSession.build([], load_netlist=cls.netlist_path)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_graph_queries_work(self):
        self.assertFalse(self.session.ast_available)
        result = queries.status(self.session)
        self.assertGreater(result["counts"]["nodes"], 0)
        drivers = queries.drivers(self.session, {"path": "top.u_mid.o0"})
        self.assertGreaterEqual(len(drivers["bits"]), 1)

    def test_ast_queries_unavailable(self):
        with self.assertRaises(RpcError) as caught:
            queries.params(self.session, instance="top.u_mid")
        self.assertEqual(caught.exception.code, "unavailable")

    def test_where_returns_location_only(self):
        drivers = queries.drivers(self.session, {"path": "top.u_mid.o0"})
        node_id = drivers["bits"][0]["driver"]["id"]
        result = queries.where(self.session, {"id": node_id})
        self.assertIn("source", result)
        self.assertIsNone(result["macro"])


if __name__ == "__main__":
    unittest.main()
```

- [ ] **Step 2: 运行确认失败**

```bash
SLANG_NETLIST_BIN=$(find build -type f -name slang-netlist | head -1) \
  /opt/homebrew/bin/python3.12 -m unittest discover -s tests/python/shell -p "test_load_netlist.py" -v
```

Expected: FAIL(若 `NetlistSerializer` 或 deserialize 路径未接好;Task 5 已接入,此处主要用于锁定行为)。若此处已通过,直接进入打包步骤(测试先写后实现的要求由 Task 4/5 覆盖)。

- [ ] **Step 3: 打包声明**

`pyproject.toml` 增加(放在 `[tool.scikit-build.cmake.define]` 之前或之后均可,注意 TOML 表不重复):

```toml
[project.scripts]
slang-mhdlc-py = "slang_mhdlc_py.cli:main"

[tool.scikit-build]
wheel.packages = ["python/slang_mhdlc_py"]
```

- [ ] **Step 4: README 增补**

`README.md` 末尾追加:

```markdown
## Interactive shell and RPC server

Build with Python bindings (`-DENABLE_PY_BINDINGS=ON`), then:

    # Interactive REPL (uses the same compile arguments as slang-netlist)
    slang-mhdlc-py -f design.f --top top --interactive

    # Resident server; queries skip re-elaboration
    slang-mhdlc-py -f design.f --top top --server --socket /tmp/design.sock

    # Query from agents or scripts
    slang-mhdlc-py --attach /tmp/design.sock drivers '{"target": {"path": "top.sig"}}'
```

Shell helpers mirror the RPC methods: `drivers`, `loads`, `fan_in`,
`fan_out`, `path`, `sensitivity`, `constant_drivers`, `comb_loops`,
`registers`, `find`, `node`, `ports`, `params`, `connections`,
`hierarchy`, `macros`, `scan_macro_uses`, `macro_expansion_at`, `where`,
`source_at`, `print_syntax`, `status`.
```

- [ ] **Step 5: 全量测试**

```bash
cmake --build build --target pyslang pyslang_netlist slang-netlist -j 8
ctest --test-dir build -R python-shell-tests --output-on-failure
```

Expected: 所有 `test_*.py` PASS(包括 Task 1-11 的全部测试)。

补充:确认其他既有测试未回归:

```bash
ctest --test-dir build -R "pyslang_netlist_tests|python-driver-tests" --output-on-failure
```

Expected: PASS。

- [ ] **Step 6: 提交**

```bash
git add tests/python/shell/test_load_netlist.py pyproject.toml README.md
git commit -m "feat(slang-mhdlc-py): package entry point, load-netlist tests, docs"
```

---

## Self-Review 收尾检查

- Spec §4 入口/模式 → Task 9/10/11(cli 分派、server、attach)。
- Spec §5 管道 → Task 5(session)。
- Spec §6.1/6.2 查询 → Task 6(netlist)、Task 7(AST)、Task 8(宏)。
- Spec §6.3 宏数据源/语义 → Task 3(绑定)、Task 8(查询与过滤/去重/嵌套)。
- Spec §7 Shell → Task 9(表格、命名空间、IPython 可选)。
- Spec §8 协议/生命周期/安全 → Task 10(NDJSON、ready 行、信号、权限、eval 开关)、Task 11(client)。
- Spec §9 绑定清单 → Task 2/3/4(逐项对应;`find_node_by_id`、`get_bit_drivers`、`file_table`、`filter_nodes`、`path`、`get_source_location`、`out_edges/in_edges`、`CombLoops`、`NetlistSerializer`、`get_macro_refs`、`get_defined_macros`、`AnnotateMacros`、`parseCommandLine(list)`、`numThreads`)。
- Spec §10 布局/打包 → Task 1/12。
- Spec §11 测试计划 → Task 1-12 的测试文件与 ctest。
- Spec §12 风险 → 已在实现选择中体现(limit/truncated、锁、eval 默认关、load-netlist AST unavailable)。

已知偏差(以本计划为准,可回填 spec):`NodeRef` 使用 `id`(`NetlistNode.ID`)寻址;`Driver.options` 改为只绑定 `numThreads`(Driver 的 options 是匿名 struct,不能整体绑定)。
