# slang-mhdlc 重写实现计划（M0–M1）

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking. Executor: `dev-executor` subagent.

**Goal:** 以 vendored slang 为唯一 Lexer/Parser，重写 mhdlc 为 `slang-mhdlc`：M0 交付脚手架与 IB 接口解析，M1 交付 mhdlc 兼容的编译器模式（预处理扩展、方言语法、推断、CST 保真生成、Verilog 输出）。

**Architecture:** C++ 主程序（`slang-mhdlc/mhdlc/`）链接 vendored slang；`.mhdl` 由文件后缀启用方言（关键字/pp 指令/parser 扩展），`.v/.sv` 走 header+types 模式。推断采用自研 net 图 + tentative 声明 + slang elaboration 回填。输出用 slang SyntaxPrinter 保真打印。`design-analysis-mode` 以子进程调 Python 包。

**Tech Stack:** C++20、CMake ≥3.28、Ninja、vendored slang 11.x、Catch2 3.14、Python 3.12（仅 design-analysis-mode）。

**Spec:** `slang-mhdlc/docs/specs/2026-12-11-slang-mhdlc-rewrite-design.md`

## Global Constraints

- 工作目录：`/Users/zh0019/.data/works/m/metahdl/src/wt/slang_mhdlc`（git worktree，分支 `slang_mhdlc`）。
- 只在工作树内做本地 commit，**禁止 push**。
- `.v/.sv` 行为必须与上游 slang 完全一致；所有方言行为仅在 `.mhdl` 文件启用（按 SourceManager 中 buffer 名后缀判定）。
- 不得改动 `src/slang-netlist/python/slang_mhdlc_py/` 的现有行为（M3 才做入口更名）。
- 构建离线进行：所有 FetchContent 依赖指向仓库内 `src/<dep>`。
- 生成代码必须能被 slang parse+elaborate（0 error）。
- 不重排无关 vendored 代码；补丁面尽量小。
- 每个任务结束前必须构建通过、测试通过，并 `git status` 确认只包含本任务文件。

### 统一构建命令

```bash
cd /Users/zh0019/.data/works/m/metahdl/src/wt/slang_mhdlc/slang-mhdlc
cmake -S mhdlc -B mhdlc/build -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DSLANG_INCLUDE_TOOLS=OFF -DSLANG_INCLUDE_TESTS=OFF \
  -DSLANG_INCLUDE_PYLIB=OFF -DSLANG_INCLUDE_INSTALL=OFF \
  -DSLANG_USE_MIMALLOC=OFF \
  -DFETCHCONTENT_SOURCE_DIR_FMT="$PWD/src/fmt" \
  -DFETCHCONTENT_SOURCE_DIR_BOOST_REGEX="$PWD/src/boost_regex" \
  -DFETCHCONTENT_SOURCE_DIR_TOMLPLUSPLUS="$PWD/src/tomlplusplus"
cmake --build mhdlc/build -j 8
ctest --test-dir mhdlc/build --output-on-failure
```

### 共享接口（M0 定义，后续任务只允许扩展、不允许改名）

```cpp
// mhdlc/include/mhdlc/options.hh
namespace mhdlc {
enum class CaseModifier { Propagate, Macro, Eliminate };
struct Options {
  std::vector<std::string> files;
  std::vector<std::string> fileLists;      // -f
  std::vector<std::string> includePaths;   // -I
  std::vector<std::string> ipBases;        // -ib
  std::string mhdlBase;                    // -mb
  std::string outputBase = ".";
  std::vector<std::string> defines;        // -D
  std::string logFile;                     // -l
  bool copySources = false;                // -C
  bool codeLocation = false;               // -CL
  bool preserveIfdef = false;              // -E
  bool fastDepend = false;                 // -F
  bool noLineDirective = false;            // -L
  bool verilog = false;                    // -verilog
  bool forceWidthOutput = false;
  CaseModifier caseModifier = CaseModifier::Propagate;
  std::string debug;                       // -d pp|parse|infer|emit
  std::string python;                      // design-analysis-mode: --python
  bool help = false;
  bool version = false;
  bool showEnv = false;
};
struct UsageError : std::runtime_error { using std::runtime_error::runtime_error; };
Options parseCommandLine(int argc, char** argv); // throws UsageError
} // namespace mhdlc
```

```cpp
// mhdlc/include/mhdlc/module_db.hh
namespace mhdlc {
enum class PortDir { Input, Output, Inout, Interface, NonPort };
struct PortInfo {
  std::string name;
  PortDir dir = PortDir::Input;
  std::string typeText;     // 类型原文；空表示逻辑网
  std::string widthExpr;    // 原文宽度表达式，不含 []；空表示 1bit
  std::string modport;      // interface 端口使用
};
struct ParamInfo { std::string name; std::string defaultExpr; };
struct ModuleInterface {
  std::string name;
  std::string sourcePath;
  std::vector<PortInfo> ports;
  std::vector<ParamInfo> params;
};
class ModuleDB {
public:
  explicit ModuleDB(class InputResolver& resolver);
  const ModuleInterface* find(std::string_view name); // 惰性加载
  void add(ModuleInterface iface);
private:
  class InputResolver& resolver_;
  std::unordered_map<std::string, ModuleInterface> cache_;
};
} // namespace mhdlc
```

```cpp
// mhdlc/include/mhdlc/input_resolver.hh
namespace mhdlc {
class InputResolver {
public:
  InputResolver(std::string mhdlBase, std::vector<std::string> ipBases,
                std::vector<std::string> includePaths, bool firstWins);
  void scan();                       // 递归索引 .mhdl/.v/.sv
  std::optional<std::string> findFile(std::string_view name) const;
  std::optional<std::string> findModuleFile(std::string_view module) const;
  const std::vector<std::string>& allFiles() const;
private:
  // 实现细节自定
};
} // namespace mhdlc
```

---

# Part A — M0 脚手架

### Task 1: CMake 工程与可执行骨架

**Files:**
- Create: `slang-mhdlc/mhdlc/CMakeLists.txt`
- Create: `slang-mhdlc/mhdlc/src/main.cpp`
- Create: `slang-mhdlc/mhdlc/.gitignore`（内容：`build/`）

**Interfaces:**
- Produces: 目标 `slang-mhdlc`（可执行）、目标 `mhdlc_core`（静态库，后续任务挂接）。

- [ ] **Step 1: 写 CMakeLists.txt**

```cmake
cmake_minimum_required(VERSION 3.28)
project(slang-mhdlc LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(SLANG_INCLUDE_TOOLS OFF CACHE BOOL "" FORCE)
set(SLANG_INCLUDE_TESTS OFF CACHE BOOL "" FORCE)
set(SLANG_INCLUDE_PYLIB OFF CACHE BOOL "" FORCE)
set(SLANG_INCLUDE_INSTALL OFF CACHE BOOL "" FORCE)
set(SLANG_USE_MIMALLOC OFF CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../src/slang" slang-build)

option(MHDLC_BUILD_TESTS "Build mhdlc tests" ON)

# Task 2 起 mhdlc_core 转为 STATIC 并加入 src/options.cpp。
add_library(mhdlc_core INTERFACE)
target_include_directories(mhdlc_core INTERFACE include)
target_link_libraries(mhdlc_core INTERFACE slang::slang)

add_executable(slang-mhdlc src/main.cpp)
target_link_libraries(slang-mhdlc PRIVATE mhdlc_core)
```

- [ ] **Step 2: 写最小 main.cpp**

```cpp
#include <cstdio>
int main(int argc, char** argv) {
  if (argc > 1 && std::string(argv[1]) == "--version") {
    std::puts("slang-mhdlc 0.1.0");
    return 0;
  }
  std::puts("slang-mhdlc: compiler mode not implemented yet");
  return 2;
}
```

- [ ] **Step 3: 构建并验证**

Run: 统一构建命令。
Expected: 构建成功；`mhdlc/build/slang-mhdlc --version` 输出 `slang-mhdlc 0.1.0`。

- [ ] **Step 4: Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): add CMake scaffold for slang-mhdlc"
```

---

### Task 2: 命令行解析（mhdlc 兼容）

**Files:**
- Create: `slang-mhdlc/mhdlc/include/mhdlc/options.hh`（共享接口定义）
- Create: `slang-mhdlc/mhdlc/src/options.cpp`
- Modify: `slang-mhdlc/mhdlc/src/main.cpp`
- Modify: `slang-mhdlc/mhdlc/CMakeLists.txt`（mhdlc_core 转 STATIC、接入 Catch2 与 tests 子目录）
- Create: `slang-mhdlc/mhdlc/tests/CMakeLists.txt`
- Create: `slang-mhdlc/mhdlc/tests/options_test.cpp`

**Interfaces:**
- Produces: `mhdlc::Options parseCommandLine(int, char**)`；`main` 对 `-h/--version/-env` 直接处理。
- 规则：编译器模式下 `-mb` 必填；`design-analysis-mode` 子命令必须作为 argv[1] 精确匹配。

- [ ] **Step 1: 写失败测试**

```cpp
#include <catch2/catch_test_macros.hpp>
#include "mhdlc/options.hh"

TEST_CASE("parses mhdlc-compatible options") {
  const char* argv[] = {"slang-mhdlc", "-mb", "m", "-ib", "p1", "-ib", "p2",
                        "-I", "inc", "-o", "out", "-D", "WIDTH=8",
                        "-f", "files.lst", "-verilog", "top.mhdl"};
  auto o = mhdlc::parseCommandLine(17, const_cast<char**>(argv));
  REQUIRE(o.mhdlBase == "m");
  REQUIRE(o.ipBases == std::vector<std::string>{"p1", "p2"});
  REQUIRE(o.includePaths == std::vector<std::string>{"inc"});
  REQUIRE(o.outputBase == "out");
  REQUIRE(o.defines == std::vector<std::string>{"WIDTH=8"});
  REQUIRE(o.fileLists == std::vector<std::string>{"files.lst"});
  REQUIRE(o.files == std::vector<std::string>{"top.mhdl"});
  REQUIRE(o.verilog);
}

TEST_CASE("design-analysis-mode captures remaining args") {
  const char* argv[] = {"slang-mhdlc", "design-analysis-mode", "--interactive"};
  auto o = mhdlc::parseCommandLine(3, const_cast<char**>(argv));
  REQUIRE(o.analysisMode);
  REQUIRE(o.analysisArgs == std::vector<std::string>{"--interactive"});
}

TEST_CASE("unknown option throws UsageError") {
  const char* argv[] = {"slang-mhdlc", "--bogus"};
  REQUIRE_THROWS_AS(mhdlc::parseCommandLine(2, const_cast<char**>(argv)),
                    mhdlc::UsageError);
}
```

（同步在 `options.hh` 增加 `bool analysisMode = false; std::vector<std::string> analysisArgs;`。）

- [ ] **Step 2: 运行确认失败**

Run: 配置后 `cmake --build mhdlc/build -j 8`。
Expected: 编译失败（parseCommandLine 未定义）。

- [ ] **Step 3: 实现 options.cpp，并改造 CMakeLists.txt**

```cmake
# 将 Task 1 的 INTERFACE 库替换为：
add_library(mhdlc_core STATIC src/options.cpp)
target_include_directories(mhdlc_core PUBLIC include)
target_link_libraries(mhdlc_core PUBLIC slang::slang)

# 追加测试支持：
if(MHDLC_BUILD_TESTS)
  set(CATCH_INSTALL_DOCS OFF CACHE BOOL "" FORCE)
  set(CATCH_INSTALL_EXTRAS OFF CACHE BOOL "" FORCE)
  add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../src/catch2" catch2-build)
  enable_testing()
  add_subdirectory(tests)
endif()
```

`tests/CMakeLists.txt`：

```cmake
add_executable(mhdlc_tests options_test.cpp)
target_link_libraries(mhdlc_tests PRIVATE mhdlc_core Catch2::Catch2WithMain)
add_test(NAME options COMMAND mhdlc_tests)
```

按共享接口实现全部参数：`-I -C -o -l -f -D -E -CL -L -F --propagate-case-modifier --macro-case-modifier --eliminate-case-modifier --preserve-postpp-file -mb -ib --no-sanity-check -h --version -env -d +dump2D+ --force-width-output -verilog`。
`-mb` 值为空报 UsageError；`-d` 仅接受 `pp|parse|infer|emit`。
`main.cpp`：`UsageError` → stderr + exit 2；`-h` 打印用法摘要（从 mhdlc.cc:579-618 移植文案并标注新选项）；`--version` → 打印版本；`-env` 打印两个环境变量。

- [ ] **Step 4: 测试通过**

Run: `ctest --test-dir mhdlc/build --output-on-failure`。
Expected: 3 个用例 PASS。

- [ ] **Step 5: Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): parse mhdlc-compatible command line"
```

---

### Task 3: design-analysis-mode 子进程派发

**Files:**
- Create: `slang-mhdlc/mhdlc/src/analysis_dispatch.cpp`
- Create: `slang-mhdlc/mhdlc/include/mhdlc/analysis_dispatch.hh`
- Modify: `slang-mhdlc/mhdlc/src/main.cpp`
- Create: `slang-mhdlc/mhdlc/tests/analysis_dispatch_test.sh`（CMake add_test 注册）

**Interfaces:**
- Produces: `int mhdlc::runDesignAnalysis(const Options&)`；返回子进程退出码。
- 解释器优先级：`--python` > `SLANG_MHDLC_PYTHON` > `python3`。
- 执行：`python3 -m slang_mhdlc_py <analysisArgs...>`（POSIX `execvp`）。

- [ ] **Step 1: 写 shell 集成测试（用桩 Python）**

```bash
#!/usr/bin/env bash
set -euo pipefail
BIN="$1"; TMP="$(mktemp -d)"; trap 'rm -rf "$TMP"' EXIT
cat > "$TMP/python3" <<'EOF'
#!/usr/bin/env bash
printf '%s\n' "$@" > "${FAKE_LOG}"
exit 7
EOF
chmod +x "$TMP/python3"
export PATH="$TMP:$PATH"
export FAKE_LOG="$TMP/log"
set +e
"$BIN" design-analysis-mode --interactive --plain >/dev/null 2>&1
rc=$?
set -e
test "$rc" -eq 7
grep -q '^-m$' "$TMP/log"
grep -q 'slang_mhdlc_py' "$TMP/log"
grep -q -- '--interactive' "$TMP/log"
```

CMake：`add_test(NAME analysis-dispatch COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/analysis_dispatch_test.sh $<TARGET_FILE:slang-mhdlc>)`，并在测试环境 PATH 前置桩目录（脚本内用 `PATH="$TMP:$PATH"` 导出后 exec）。

- [ ] **Step 2: 实现派发**

```cpp
int runDesignAnalysis(const Options& opt) {
  std::vector<std::string> args{"-m", "slang_mhdlc_py"};
  args.insert(args.end(), opt.analysisArgs.begin(), opt.analysisArgs.end());
  std::vector<char*> cargs;
  for (auto& a : args) cargs.push_back(a.data());
  cargs.push_back(nullptr);
  std::string py = opt.python;
  if (py.empty()) py = getenv("SLANG_MHDLC_PYTHON") ?: "python3";
  execvp(py.c_str(), cargs.data());
  std::fprintf(stderr, "slang-mhdlc: cannot exec '%s': %s\n", py.c_str(), strerror(errno));
  return 127;
}
```

main 在 `analysisMode` 时直接调用。注意 `Options` 需增加 `analysisMode/analysisArgs/python` 字段（Task 2 已加 analysisMode/analysisArgs；本任务加 `--python` 解析）。

- [ ] **Step 3: 运行测试**

Run: `ctest --test-dir mhdlc/build -R analysis-dispatch --output-on-failure`。
Expected: PASS（退出码 7 透传，argv 正确）。

- [ ] **Step 4: Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): dispatch design-analysis-mode to python package"
```

---

### Task 4: InputResolver（目录索引与搜索）

**Files:**
- Create: `slang-mhdlc/mhdlc/include/mhdlc/input_resolver.hh`
- Create: `slang-mhdlc/mhdlc/src/input_resolver.cpp`
- Create: `slang-mhdlc/mhdlc/tests/input_resolver_test.cpp`

**Interfaces:** 见共享接口。行为：
- `scan()` 递归 `-mb` 与所有 `-ib`，按扩展名收集 `.mhdl/.v/.sv`。
- `findFile(name)`：先绝对/相对直接存在，再依次搜索 `includePaths`、mb 子目录、ib 子目录、文件名索引。
- `findModuleFile(module)`：文件名 `<module>.mhdl/.v/.sv` 命中者；多个命中且 `-F` 时第一个胜，否则报 UsageError。
- 目录不存在 → UsageError。

- [ ] **Step 1: 写失败测试**（用 `std::filesystem::temp_directory_path` 建临时树：`m/top.mhdl`、`p/sub/leaf.v`）

```cpp
TEST_CASE("indexes directories and finds modules") {
  auto dir = makeTempTree({{"m/top.mhdl", ""}, {"p/sub/leaf.v", ""}});
  mhdlc::InputResolver r((dir / "m").string(), {(dir / "p").string()}, {}, false);
  r.scan();
  REQUIRE(r.findModuleFile("top").has_value());
  REQUIRE(r.findModuleFile("leaf").has_value());
  REQUIRE_FALSE(r.findModuleFile("missing").has_value());
}
```

- [ ] **Step 2: 实现并跑测试**（`ctest -R input-resolver`）。

- [ ] **Step 3: Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): index mhdl/ip source trees"
```

---

### Task 5: IB 接口解析（header+types）

**Files:**
- Create: `slang-mhdlc/mhdlc/include/mhdlc/ib_parser.hh`
- Create: `slang-mhdlc/mhdlc/src/ib_parser.cpp`
- Create: `slang-mhdlc/mhdlc/tests/ib_parser_test.cpp`
- Create: `slang-mhdlc/mhdlc/tests/fixtures/basic_ip.sv`

**Interfaces:**
- Produces: `ModuleInterface parseIbInterface(const std::string& path)`。
- 用 `slang::syntax::SyntaxTree::fromFile(path, sourceManager, bag)`，遍历 `CompilationUnitSyntax` 的 `ModuleDeclarationSyntax`，取 `header->ports` 与 `parameters`；non-ANSI 端口从模块体 `PortDeclarationSyntax` 提取。
- M0 允许完整解析（body-skip 优化见 Task 22）；解析错误抛 `std::runtime_error` 带 diag 文本。

fixture：

```systemverilog
module basic_ip #(parameter int W = 8) (
  input  logic        clk,
  input  logic [W-1:0] din,
  output logic [W-1:0] dout
);
endmodule

module legacy_ip(a, b, y);
  parameter N = 4;
  input  [N-1:0] a;
  input  b;
  output [N-1:0] y;
  assign y = a & {N{b}};
endmodule
```

- [ ] **Step 1: 写失败测试**

```cpp
TEST_CASE("extracts ANSI and non-ANSI interfaces") {
  auto ansi = mhdlc::parseIbInterface(fixture("basic_ip.sv"), "basic_ip");
  REQUIRE(ansi.ports.size() == 3);
  REQUIRE(ansi.ports[1].name == "din");
  REQUIRE(ansi.ports[1].dir == mhdlc::PortDir::Input);
  REQUIRE(ansi.ports[1].widthExpr == "W-1:0");
  REQUIRE(ansi.params.at(0).name == "W");

  auto legacy = mhdlc::parseIbInterface(fixture("basic_ip.sv"), "legacy_ip");
  REQUIRE(legacy.ports.size() == 3);
  REQUIRE(legacy.ports[0].widthExpr == "N-1:0");
  REQUIRE(legacy.ports[1].dir == mhdlc::PortDir::Input);
}
```

（`parseIbInterface(path, moduleName)` 增加模块名参数；多模块文件只提取指定模块。同步修改接口声明。）

- [ ] **Step 2: 实现并跑测试**（期望 `widthExpr` 取源码原文区间，去掉方括号与空白）。

- [ ] **Step 3: Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): extract module interfaces from SystemVerilog IP"
```

---

### Task 6: ModuleDB 惰性加载与例化依赖

**Files:**
- Create: `slang-mhdlc/mhdlc/include/mhdlc/module_db.hh`
- Create: `slang-mhdlc/mhdlc/src/module_db.cpp`
- Create: `slang-mhdlc/mhdlc/tests/module_db_test.cpp`

**Interfaces:** 见共享接口；`find()` 未命中缓存时经 `InputResolver::findModuleFile` 定位并 `parseIbInterface`（M0 仅 SV/IP）；`.mhdl` 文件在 M0 返回 nullptr。

- [ ] **Step 1: 写测试**：top.v 例化 leaf；`db.find("leaf")` 自动加载；重复 `find` 命中缓存（用计数解析次数验证）。
- [ ] **Step 2: 实现并跑测试。**
- [ ] **Step 3: Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): lazy-load module interfaces"
```

---

### Task 7: 编译器驱动骨架与退出码

**Files:**
- Create: `slang-mhdlc/mhdlc/include/mhdlc/driver.hh`
- Create: `slang-mhdlc/mhdlc/src/driver.cpp`
- Modify: `slang-mhdlc/mhdlc/src/main.cpp`
- Create: `slang-mhdlc/mhdlc/tests/driver_test.sh`

**Interfaces:**
- Produces: `int mhdlc::runCompiler(const Options&)`。
- M0 行为：构建 InputResolver/ModuleDB；对每个位置参数：`.v/.sv` 提取接口并计入日志；`.mhdl` 打印 `"slang-mhdlc: MetaHDL parsing is not implemented yet (M1)"` 到 stderr，最终返回 1；`.v/.sv` 全部成功返回 0。
- 退出码：0 成功；1 编译错误；2 用法错误。

- [ ] **Step 1: 写 shell 测试**：`slang-mhdlc -mb <tmp> ok.sv` → 0；`... top.mhdl` → 1 且 stderr 含 `not implemented`。
- [ ] **Step 2: 实现 driver 与 main 接线。**
- [ ] **Step 3: 全量测试 + Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): wire compiler driver skeleton"
```

---

### Task 8: M0 收尾（README、workbook、marker）

**Files:**
- Create: `slang-mhdlc/mhdlc/README.md`（构建命令、目录说明、M0 状态）
- Modify: `slang-mhdlc/docs/workbook.org`（新增一级标题 `* slang-mhdlc 编译器重写（M0–M1）`，记录 M0 完成项与验证命令）

- [ ] **Step 1: 写 README 与 workbook 小节。**
- [ ] **Step 2: 全量构建+测试通过。**
- [ ] **Step 3: Commit**

```bash
git add slang-mhdlc/mhdlc/README.md slang-mhdlc/docs/workbook.org
git commit -m "docs(mhdlc): record M0 scaffold status"
```

---

# Part B — M1 兼容 mhdlc

> M1 起点：M0 全绿。M1 的所有 slang 修改都在 `src/slang/`，最终由 Task 37 统一 snapshot 进 vendor patch。

## W1 预处理器扩展

### Task 9: 方言判定与 pp 扩展挂接点

**Files:**
- Modify: `src/slang/include/slang/parsing/Preprocessor.h`（新增私有方法声明）
- Modify: `src/slang/source/parsing/Preprocessor.cpp`（`handleDirective` 分派）
- Create: `src/slang/tests/unittests/parsing/MetaHDLDirectivesTests.cpp`（或加入现有 pp 测试文件，按 slang 测试目录现状）
- Modify: `src/slang/tests/unittests/CMakeLists.txt`（登记新测试文件）

**Interfaces:**
- 判定：`bool Preprocessor::isMetaHDLBuffer() const`，取当前 `currentBufferID` 对应 buffer 的 name，后缀 `.mhdl` 为 true；测试用 `fromFileInMemory(text, "<test>.mhdl")`。
- 挂接：`handleDirective` 在未知指令报错前插入 `if (isMetaHDLBuffer() && handleMetaHDLDirective(text)) return;`。

- [ ] **Step 1: 写失败测试**：`.mhdl` 内存 buffer 中 `` `let x = 2 `` 不产生 "unknown directive" 诊断（先只验证不报错，指令语义在 Task 10 实现）。
- [ ] **Step 2: 实现判定与空分派，测试通过。**
- [ ] **Step 3: Commit**

```bash
git add src/slang
git commit -m "feat(slang): add metahdl preprocessor hook"
```

### Task 10: `` `let `` 与 `` `:: `` 拼接

**Files:**
- Create: `src/slang/include/slang/parsing/MetaHDLDirectives.h`
- Create: `src/slang/source/parsing/MetaHDLDirectives.cpp`
- Modify: `src/slang/source/parsing/CMakeLists.txt`
- Modify: `src/slang/source/parsing/Preprocessor.cpp`
- Test: `src/slang/tests/unittests/parsing/MetaHDLDirectivesTests.cpp`

**Interfaces:**
- `std::optional<int64_t> evalMetaHDLNumber(std::string_view expr, const MacroMap& macros, std::string* err)`：支持 `+ - * / % **`、`&& || !`、`^ & | >> <<`、括号、整数、宏值引用；函数 `LOG2 CEIL FLOOR ROUND MAX MIN ODD EVEN ABS`（LOG2 返回 double 用于取整链，按 mhdlc 示例：`LOG2(1024)=10`）。
- `` `let name = expr `` 存入 pp 的宏表（作为对象宏）；`` `x::y `` 在宏体展开时把 `` `x `` 的值与后续文本拼接（实现点：`expandMacro` 处理 ``` `` `` / `` `(...)`` / `` `:: `` 的分支，参考 mhdlc vpp.l 的拼接行为）。

- [ ] **Step 1: 失败测试**（照手册示例）：

```cpp
// input:
// `define x 2
// `let y = `x ** 10
// `let z = LOG2(`y)
// `let a = CEIL(LOG2(4))
// assign cat_`z::k = 1'b0;
// expect tokens: assign cat_10k = 1'b0 ;
```

- [ ] **Step 2: 实现数值求值与拼接，测试通过。**
- [ ] **Step 3: Commit**

```bash
git add src/slang
git commit -m "feat(slang): support metahdl let and macro concatenation"
```

### Task 11: `` `if/`else/`endif `` 表达式条件

**Files:**
- Modify: `src/slang/include/slang/parsing/MetaHDLDirectives.h`
- Modify: `src/slang/source/parsing/MetaHDLDirectives.cpp`
- Modify: `src/slang/source/parsing/Preprocessor.cpp`（条件栈）
- Test: 同 Task 10 测试文件

**Interfaces:** 指令形态 `` `if <expr> ``、`` `else ``、`` `endif ``；可与 slang `ifdef 嵌套；条件为 0 → 跳过分支；诊断未闭合/多余 endif。表达式求值复用 `evalMetaHDLNumber`（先展开宏）。

- [ ] **Step 1: 失败测试**：嵌套 if/else、宏参与条件（`` `if WIDTH > 64 ``）、未闭合 endif 报错。
- [ ] **Step 2: 实现并测试通过。**
- [ ] **Step 3: Commit**

```bash
git add src/slang
git commit -m "feat(slang): support metahdl expression conditionals"
```

### Task 12: `` `for/`endfor `` 与 `` `while/`endwhile ``

**Files:**
- Modify: `src/slang/.../MetaHDLDirectives.*`
- Modify: `src/slang/.../Preprocessor.cpp`（循环 token 重放）
- Test: 同 Task 10 测试文件

**Interfaces:**
- `` `for (init; cond; step) `` 与 `` `while (cond) ``：指令以整行识别；循环体为指令行到匹配 `` `endfor/`endwhile `` 之间的 token 序列；每次迭代把循环变量的值写入宏表（循环体中以 `` `i `` 引用）；支持嵌套；迭代上限 1,000,000 超限报错。
- 实现方式：在 Preprocessor 中缓存循环体 token（含 raw text），迭代时把 token 重新注入 token 流，并给每个 token 打 expansion location（指向原循环体 token）。

- [ ] **Step 1: 失败测试**：`` `for (i=1; `i<=3; i++) A_`i; `endfor `` 展开为 `A_1; A_2; A_3;`；嵌套 for；`` `while `` 递减计数。
- [ ] **Step 2: 实现并测试通过。**
- [ ] **Step 3: Commit**

```bash
git add src/slang
git commit -m "feat(slang): support metahdl for and while directives"
```

### Task 13: `` `switch/`case/`default/`breaksw/`endswitch ``

**Files:** 同上。

**Interfaces:** `` `switch (expr) `` 后跟若干 `` `case v: ``、`` `default: ``、`` `breaksw ``、`` `endswitch ``；仅展开匹配分支；无 breaksw 落入下一分支（C 语义，mhdlc vpp 语义）；case 值用 `evalMetaHDLNumber`。

- [ ] **Step 1: 失败测试**：4 值映射、default、fallthrough。
- [ ] **Step 2: 实现并测试通过。**
- [ ] **Step 3: Commit**

```bash
git add src/slang
git commit -m "feat(slang): support metahdl switch directive"
```

## W2 方言语法与 CST

### Task 14: 方言关键字与 SyntaxKind 骨架

**Files:**
- Modify: `src/slang/scripts/syntax.txt`（新增 MetaHDL 语法节点，见后续任务）
- Modify: `src/slang/include/slang/parsing/TokenKind.h` / `SyntaxKind.h`（由代码生成脚本产出，按现有机制）
- Modify: `src/slang/source/parsing/Lexer.cpp` / `SyntaxFacts.cpp`（关键字表）
- Modify: `src/slang/source/parsing/Parser.cpp`（`ParserOptions` 增加 `bool metaHDLMode = false;`，`Parser.h`）
- Test: `src/slang/tests/unittests/parsing/MetaHDLParserTests.cpp`

**Interfaces:**
- 关键字只在 `ParserOptions.metaHDLMode` 且文件后缀 `.mhdl` 时识别：`ff endff fsm fsm_nc endfsm goto metahdl nonport rawcode endrawcode`。
- `Parser::parseMetaHDLCompilationUnit()`：新增入口，返回 `CompilationUnitSyntax&`，成员允许标准 SV item + 方言 item。

- [ ] **Step 1: 失败测试**：`.mhdl` 中 token `ff` 为 Keyword 而非 Identifier；`.sv` 中 `ff` 仍为 Identifier。
- [ ] **Step 2: 按 slang 的 syntax_gen 流程新增 SyntaxKind（可先注册空节点），实现关键字门控。**
- [ ] **Step 3: 测试通过 + Commit**

```bash
git add src/slang
git commit -m "feat(slang): gate metahdl keywords by file dialect"
```

### Task 15: 隐式模块体与模块名

**Files:**
- Modify: `src/slang/.../MetaHDL*` 与 `Parser.cpp`
- Test: 同 Task 14

**Interfaces:** `parseMetaHDLCompilationUnit` 把文件成员包进 `MetaHDLModuleSyntax`（新节点：`members`），不要求 `module/endmodule`；模块名由调用方（编译器前端）用文件 basename 覆盖（节点不存名字）。

- [ ] **Step 1: 失败测试**：`.mhdl` 中直接写 `assign o = i;` 能解析为单个 MetaHDLModuleSyntax，含 1 个成员。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add src/slang
git commit -m "feat(slang): parse implicit metahdl module body"
```

### Task 16: `ff-endff` 语法

**Files:**
- Modify: `src/slang/scripts/syntax.txt` + 重新生成
- Modify: `src/slang/source/parsing/Parser*.cpp`
- Test: `MetaHDLParserTests.cpp`

**Interfaces:** 新节点 `MetaHDLFFStatementSyntax`：可选 `clock`、`reset` 标识符；`items` 列表，每项 `target`（lvalue 表达式）、`expr`（表达式）、可选 `resetValue`（表达式）。
语法：`ff [id [, id]] ; { lvalue , expr [, expr] ; } endff`。

- [ ] **Step 1: 失败测试**（含无时钟/复位、带时钟复位、无复位值三类）。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add src/slang
git commit -m "feat(slang): parse metahdl ff blocks"
```

### Task 17: `fsm/fsm_nc-endfsm` 语法

**Files:** 同上。

**Interfaces:** 新节点 `MetaHDLFSMStatementSyntax`：`name`（必选标识符）、可选 `clock`、`reset`、`nc` 布尔；`states` 列表，每项 `label`（标识符）、`body`（语句）。`goto LABEL;` 解析为新语句节点 `MetaHDLGotoStatementSyntax { label }`，仅在 FSM 体内合法。

- [ ] **Step 1: 失败测试**：`fsm f, clk, rst_n; IDLE: begin goto IDLE; end endfsm`；`fsm_nc` 标志；FSM 外 `goto` 报错。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add src/slang
git commit -m "feat(slang): parse metahdl fsm blocks"
```

### Task 18: `metahdl` 控制、`rawcode`、`nonport`、`metahdl parse`

**Files:** 同上。

**Interfaces:**
- `MetaHDLControlStatementSyntax`：`var`、`op`（None/Plus/Minus/Assign）、值（数字或标识符/字符串）。
- `MetaHDLMessageStatementSyntax`、`MetaHDLExitStatementSyntax`、`MetaHDLParseStatementSyntax`（verbatim 文本，M1 报 "not supported" 诊断）。
- `MetaHDLRawCodeSyntax`：保留原文 token/trivia；打印时原样输出。
- `nonport` 声明：`MetaHDLNonPortDeclarationSyntax { name }`。

- [ ] **Step 1: 失败测试**：`metahdl + portchk;`、`metahdl clock = clk_125M;`、`rawcode ... endrawcode`、`nonport c;`、`metahdl message "hi";`。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add src/slang
git commit -m "feat(slang): parse metahdl control, rawcode and nonport"
```

### Task 19: 例化连接规则扩展

**Files:**
- Modify: `src/slang/scripts/syntax.txt`（`MetaHDLConnectionRuleSyntax` 等）
- Modify: `Parser*.cpp`（模块例化/实例化成员的语法入口）
- Test: `MetaHDLParserTests.cpp`

**Interfaces:** 在 `modname [inst] ( ... )` 的支持中新增：
- `+ <prefix>`（前缀规则，如 `x_ +`）、`+ <suffix>`（后缀规则，如 `+ _22`）；
- 字符串字面量（正则规则，如 `"s/o/out/g"`）；
- 与显式 `.port(expr)` 混用。
解析为 `MetaHDLInstanceSyntax { moduleName, instanceName(optional), params, items }`，items 为显式连接或规则。

- [ ] **Step 1: 失败测试**：手册 `moda` 示例的四种写法全部可解析。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add src/slang
git commit -m "feat(slang): parse metahdl instance connection rules"
```

### Task 20: 方言解析回归样例

**Files:**
- Create: `src/slang/tests/unittests/parsing/fixtures/MetaHDL/*.mhdl`（ff、fsm、rawcode、metahdl、inst、含 struct/package/always 局部声明的混合样例）
- Test: `MetaHDLParserTests.cpp`

- [ ] **Step 1: 写样例与"全部可解析且诊断为空"测试。**
- [ ] **Step 2: 修复暴露的 parser 缺口。**
- [ ] **Step 3: Commit**

```bash
git add src/slang
git commit -m "test(slang): cover metahdl dialect parsing"
```

## W3 推断引擎

> 本章代码位于 `slang-mhdlc/mhdlc/src/infer/`，接口如下（后续任务共享）：
>
> ```cpp
> // infer/infer.hh
> struct InferredPort { std::string name; mhdlc::PortInfo info; std::vector<std::string> drivers, sinks; };
> struct InferredModule { ModuleInterface iface; /* + CST 变换所需附带信息 */ };
> InferredModule inferModule(const slang::syntax::MetaHDLModuleSyntax& unit,
>                            const std::string& moduleName,
>                            const mhdlc::ModuleDB& db);
> ```

### Task 21: CST→IR 与作用域解析

**Files:**
- Create: `slang-mhdlc/mhdlc/include/mhdlc/infer/ir.hh`
- Create: `slang-mhdlc/mhdlc/src/infer/ir.cpp`
- Create: `slang-mhdlc/mhdlc/tests/infer_ir_test.cpp`

**Interfaces:** 从 MetaHDLModuleSyntax 提取 `ModuleIR { decls, params, blocks, instances, generates }`；每个 `ProcedureRef` 记录局部声明集合；名字解析 API `resolveName(name, at)` 返回 `{Local, ModuleSignal, Param, Unknown}`。
局部变量：`always_comb/always_ff/initial/function/task/for` 内声明与循环变量不算模块信号。

- [ ] **Step 1: 失败测试**：always_comb 内 `logic tmp; tmp = i; o = tmp;` → `tmp` 为 Local、`i/o` 为 ModuleSignal。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): build module IR with scope-aware names"
```

### Task 22: net 图与方向推断

**Files:**
- Create: `slang-mhdlc/mhdlc/include/mhdlc/infer/net_graph.hh`
- Create: `slang-mhdlc/mhdlc/src/infer/net_graph.cpp`
- Create: `slang-mhdlc/mhdlc/tests/infer_direction_test.cpp`

**Interfaces:**
- `NetGraph { addDriver(name, loc), addSink(name, loc), inferDirections(decls) -> map<string, PortDir> }`。
- 规则（spec §5.2）：无源有汇 input；有源无汇 output；都有 → 内部；都无 → 诊断错误；显式声明覆盖；`nonport` 强制内部；portchk 比对显式声明。
- lint：多驱动、未使用输出。

- [ ] **Step 1: 失败测试**：assign/always/ff/fsm/inst 组合用例；显式 input 冲突 portchk 报错。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): infer port directions from net graph"
```

### Task 23: Phase A 宽度规则

**Files:**
- Create: `slang-mhdlc/mhdlc/include/mhdlc/infer/width.hh`
- Create: `slang-mhdlc/mhdlc/src/infer/width.cpp`
- Create: `slang-mhdlc/mhdlc/tests/infer_width_test.cpp`

**Interfaces:** `WidthExpr`（符号表达式：整数/参数名/二元运算/拼接和/复制/函数）+ `WidthExpr inferWidth(ExpressionSyntax&, Scope&)`；规则表至少覆盖：整数→自带宽度；参数→参数宽度（默认 32bit 语义按 mhdlc 规则）；算术→max(operand)；比较/逻辑→1；拼接→sum；复制→count*width；位选→1；常量分片→len；移位→左操作数宽度；三元→max；`$clog2`→32（参数化时保留符号）；cast/MDA/struct 报 "M2" 诊断（M1 不展开）。

- [ ] **Step 1: 失败测试**：20+ 表驱动用例（对齐 mhdlc Expression.hh 规则；从 `mhdlc/src/Expression.hh` 迁移可验证规则）。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): infer expression widths (phase A)"
```

### Task 24: tentative 声明与 slang oracle（Phase B）

**Files:**
- Create: `slang-mhdlc/mhdlc/include/mhdlc/infer/type_oracle.hh`
- Create: `slang-mhdlc/mhdlc/src/infer/type_oracle.cpp`
- Create: `slang-mhdlc/mhdlc/tests/infer_oracle_test.cpp`

**Interfaces:** `TypeOracle::query(moduleText, tentativeDecls) -> elaborated member types/widths`：
- 输入：已降级为基础 SV 的模块文本（ff/fsm 暂不降级时跳过对应块）+ tentative 声明（`logic [W-1:0] name;`）。
- 实现：拼装临时 module 文本 → `SyntaxTree::fromFileInMemory` → `Compilation`（`--ignore-unknown-modules` 等价选项）→ elaborate → 读取 `InstanceBodySymbol` 成员类型宽度文本。
- 固定点：Phase A 与 oracle 结果合并；宽度只放宽不收窄；上限 8 轮；冲突报 `mhdl::infer` 诊断。

- [ ] **Step 1: 失败测试**：`assign o = a + b;` 无声明时 oracle 得出 o/a/b=32；显式 `[7:0]` 时冲突诊断；参数化 `[W-1:0]` 时不依赖 oracle。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): use slang elaboration as type oracle"
```

### Task 25: 参数追踪与例化覆盖

**Files:**
- Create: `slang-mhdlc/mhdlc/include/mhdlc/infer/params.hh`
- Create: `slang-mhdlc/mhdlc/src/infer/params.cpp`
- Create: `slang-mhdlc/mhdlc/tests/infer_params_test.cpp`

**Interfaces:** `ParamEnv` 映射参数名→WidthExpr/常量；例化覆盖（命名/位置）生成被例化模块的 `ParamEnv`，代入端口宽度表达式得到本层网宽；IB 模块参数用 slang 常量求值（全部具体时），否则保留符号；冲突诊断。

- [ ] **Step 1: 失败测试**：手册 modc 示例：modc(A=2)、modc(A=SETA,B=SETB)、modc(A=SETA) 三个实例的端口宽度分别为 `2/5/7`、`SETA/SETB/SETA+SETB`、`SETA/5/SETA+5`。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): trace parameters through instantiations"
```

### Task 26: FSM 图检查

**Files:**
- Create: `slang-mhdlc/mhdlc/include/mhdlc/infer/fsm_check.hh`
- Create: `slang-mhdlc/mhdlc/src/infer/fsm_check.cpp`
- Create: `slang-mhdlc/mhdlc/tests/infer_fsm_test.cpp`

**Interfaces:** 有向图死状态/不可达状态检查；`relaxedfsm=true` 警告、false 错误；重复标签、未知 goto 目标错误；one-hot 宽度=状态数。

- [ ] **Step 1: 失败测试**：三状态环 + 不可达状态；未知目标。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): check fsm reachability"
```

## W4 降级与输出

> 本章共享接口：
> ```cpp
> // lower/lower.hh
> std::string lowerToSystemVerilog(const slang::syntax::MetaHDLModuleSyntax& unit,
>                                  const InferredModule& inferred,
>                                  const mhdlc::Options& opt);
> std::string lowerToVerilog(const slang::syntax::MetaHDLModuleSyntax& unit,
>                            const InferredModule& inferred,
>                            const mhdlc::Options& opt);
> ```

### Task 27: 模块骨架与声明输出

**Files:**
- Create: `slang-mhdlc/mhdlc/include/mhdlc/lower/lower.hh`
- Create: `slang-mhdlc/mhdlc/src/lower/lower.cpp`
- Create: `slang-mhdlc/mhdlc/src/lower/decl_emit.cpp`
- Create: `slang-mhdlc/mhdlc/tests/lower_skeleton_test.cpp`

**Interfaces:** 生成 `module <name> (<ports>);` + 参数 + 声明 + 原始 body（逐成员）；端口按名称排序、按方向分组（对齐 mhdlc 产物顺序：input→output→inout→interface 各自字母序）；`forceWidthOutput` 对所有信号输出宽度。

- [ ] **Step 1: 失败测试**：两个输入一个输出；期望端口表文本。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): emit module skeleton and declarations"
```

### Task 28: `ff` 降级

**Files:**
- Create: `slang-mhdlc/mhdlc/src/lower/lower_ff.cpp`
- Test: `lower_ff_test.cpp`

**Interfaces:** 按 spec §6.2：无时钟/复位用 `metahdl clock/reset` 或默认 `clock/reset_n`；有复位值的行进复位分支；无复位值行只在 else 分支；输出 `always_ff @(posedge clk or negedge rst_n)`。

- [ ] **Step 1: 失败测试**：手册 ff 示例逐字比对生成片段（允许缩进差异用规范化比较）。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): lower ff blocks to always_ff"
```

### Task 29: `fsm` 降级

**Files:**
- Create: `slang-mhdlc/mhdlc/src/lower/lower_fsm.cpp`
- Test: `lower_fsm_test.cpp`

**Interfaces:** 生成 `const logic [N-1:0] S = N'b...`、`const int _S_`、`name_cs/_ns`、`always_ff`（复位首个状态）、`always_comb` unique case(1'b1)、`default: _ns = N'hX`；`fsm_nc` 省略 always_ff；`goto`→`_ns`。
- [ ] **Step 1: 失败测试**：手册 cmdrx 示例结构比对。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): lower fsm blocks to one-hot always blocks"
```

### Task 30: 例化规则展开

**Files:**
- Create: `slang-mhdlc/mhdlc/src/lower/lower_inst.cpp`
- Test: `lower_inst_test.cpp`

**Interfaces:** 默认同名连接；`x_ +` 前缀；`+ _22` 后缀；正则 `"s/o/out/g"`；显式连接保留；实例名默认 `x_<module>`；参数覆盖输出 `#(.A(...))`；interface 端口连接接口实例（M1 至少支持显式 `.port(if_inst)`，modport 校验 M2 完整化）。

- [ ] **Step 1: 失败测试**：手册 moda 四种写法与期望输出。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): expand instantiation connection rules"
```

### Task 31: CST 保真打印接线

**Files:**
- Modify: `slang-mhdlc/mhdlc/src/lower/*.cpp`（使用 SyntaxPrinter）
- Test: `lower_fidelity_test.cpp`

**Interfaces:** 未修改成员用 `slang::syntax::SyntaxPrinter` 按原 trivia 打印；被降级块保留其 leading comment trivia；合成声明使用统一缩进（3 空格，对齐 mhdlc 风格）。
- [ ] **Step 1: 失败测试**：原文件带行内注释与空行，输出中注释保留、未修改语句原文保留。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): print unmodified CST with original trivia"
```

### Task 32: `-verilog` 与 case modifier

**Files:**
- Create: `slang-mhdlc/mhdlc/src/lower/lower_verilog.cpp`
- Test: `lower_verilog_test.cpp`

**Interfaces:** `logic→wire/reg`（按驱动方式）；`always_comb→always @*`；`always_ff→always @(posedge... )`；case modifier 按 `CaseModifier::{Propagate,Macro,Eliminate}` 输出（Macro 模式包 `NO_UNIQUE` 宏）。M1 不支持的 SV 构造报 `mhdl::verilog-unsupported` 错误。
- [ ] **Step 1: 失败测试**：同一输入的三种 case modifier 输出；`-verilog` 下 fsm/ff 输出可 elaborate。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): emit Verilog 2001 output"
```

## W5 集成、诊断与收尾

### Task 33: 编译器端到端接线

**Files:**
- Modify: `slang-mhdlc/mhdlc/src/driver.cpp`
- Create: `slang-mhdlc/mhdlc/src/frontend/frontend.cpp`（pp+parser 调用、方言模式）
- Test: `e2e_basic_test.sh`

**Interfaces:** `.mhdl` 输入 → Preprocessor（方言）→ Parser（`metaHDLMode`）→ infer → lower → 写 `<outputBase>/<mirror>/<name>.sv|.v`；mb 目录镜像；`-C` 拷贝 IB 源文件；`-l` 日志追加；`-CL/-L` 行记指令/位置注释；失败的模块聚合诊断并以 1 退出。

- [ ] **Step 1: 失败测试**：`a.mhdl`（assign + ff + 子模块例化）→ 生成 SV → 用 slang 命令行可 elaborate。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): run full mhdl compilation pipeline"
```

### Task 34: metahdl 用户变量与诊断控制

**Files:**
- Create: `slang-mhdlc/mhdlc/src/driver/metahdl_vars.cpp`
- Modify: infer/driver 诊断出口
- Test: `metahdl_vars_test.cpp`

**Interfaces:** MVAR（modname/outfile/portchk/hierachydepth）与 EVAR（clock/reset/relaxedfsm/exitonwarning/exitonlintwarning）赋值语义；`metahdl message` 输出 stderr；`metahdl exit` 以 1 退出；`portchk` 开启时端口比对；`exitonwarning` 控制警告升级。
- [ ] **Step 1: 失败测试**：modname/outfile 覆盖、clock/reset 生效、exitonwarning 触发退出码。
- [ ] **Step 2: 实现 + 测试通过 + Commit**

```bash
git add slang-mhdlc/mhdlc
git commit -m "feat(mhdlc): implement metahdl control variables"
```

### Task 35: Golden 回归集与手册示例

**Files:**
- Create: `slang-mhdlc/mhdlc/tests/golden/`（输入 + 期望输出）
- Create: `slang-mhdlc/mhdlc/tests/golden_runner.cpp`（或 bash runner + `git diff --no-index`）
- Create: `slang-mhdlc/mhdlc/tests/fixtures/`（迁移 `mhdlc/test/inputs` 中 mhdl 相关样例、手册 arbiter/cmdrx/modc/moda 示例）

**Interfaces:** runner 对每个输入运行 `slang-mhdlc`，与 golden 比较；golden 首次由评审后的输出冻结；同时每个 golden 产物用 slang `-E`+parse（可用 `SyntaxTree::fromFile`）验证 0 error。
- [ ] **Step 1: 建立 runner 与初始 golden（M1 新工具输出，人工核对）。**
- [ ] **Step 2: 全部通过 + Commit**

```bash
git add slang-mhdlc/mhdlc/tests
git commit -m "test(mhdlc): add golden regression suite"
```

### Task 36: 复杂 SV 例化集成测试（DWC PCIe pex16_DWC_pcie_ctl）

**Files:**
- Create: `slang-mhdlc/mhdlc/tests/dwc/README.md`
- Create: `slang-mhdlc/mhdlc/tests/dwc/top_pcie.mhdl`
- Create: `slang-mhdlc/mhdlc/tests/dwc/run_dwc_test.sh`
- Create: `slang-mhdlc/mhdlc/tests/dwc/expected/`（接口摘要与生成代码快照）

**外部依赖（不在仓库内）：**
- DWC 源码：`/Users/zh0019/works/h/naqu/src/naqu/design/pcie/x16/i_DWC_pcie_ctl_X16/src`
- filelist：`DWC_pcie_ctl.lst`（673 个文件）；顶层 `pex16_DWC_pcie_ctl`。
- 测试以环境变量 `DWC_SRC` 提供源码目录；未设置或目录不存在时打印 `SKIP` 并以 0 退出（CI 友好）。

**测试内容：**
1. `top_pcie.mhdl` 同时覆盖 mhdl 语法、端口推断与代码生成：
   - 以 prefix/suffix 或显式连接例化 `pex16_DWC_pcie_ctl`（先读其 module 头，
     选 clock/reset 与少量 IO 端口做连接）；
   - 含 `assign`、`ff-endff`、`fsm-endfsm` 各至少一例，且其端口由与
     DWC 实例的连接反推（input/output 方向正确）；
   - 对含 `struct`/`interface`/MDA/typedef 的端口，验证 interface 提取不崩溃
     且宽度/类型原文保留（完整类型推断在 M2 扩展，M1 记录能力边界）。
2. 运行：`slang-mhdlc -mb tests/dwc -ib "$DWC_SRC" -o <tmp> top_pcie.mhdl`。
3. 验证：
   - `pex16_DWC_pcie_ctl` 接口被提取（端口数 > 0、参数表非空，统计写入
     `expected/` 快照并断言）；
   - 生成的 SV 含展开后的 `.port(net)` 连接与推断端口声明；
   - 用 slang 对生成文件做 parse（0 error）；若全库 elaborate 在 5 分钟内可完成，
     则附加 `--ignore-unknown-modules --allow-hierarchical-const
     --allow-use-before-declare` 做 elaborate 验证，否则记录 parse-only 及原因。
4. 性能：记录接口提取与生成耗时到 README（不设硬门槛，偏离记录即可）。

- [ ] **Step 1: 读 DWC 顶层 module 头，写 `top_pcie.mhdl` 与 runner。**
- [ ] **Step 2: 运行（`DWC_SRC=... ctest -R dwc` 或直接脚本），冻结 `expected/`。**
- [ ] **Step 3: Commit**

```bash
git add slang-mhdlc/mhdlc/tests/dwc
git commit -m "test(mhdlc): integrate pex16_DWC_pcie_ctl complex-SV instantiation"
```

### Task 37: vendor snapshot 与 M1 收尾

**Files:**
- Modify: `slang-mhdlc/vendor/vendor.lock.json`、`slang-mhdlc/vendor/patches/slang/local.patch`（由脚本生成）
- Modify: `slang-mhdlc/docs/workbook.org`

- [ ] **Step 1: 全量构建与测试**（含 design-analysis 回归：现有 python 测试）。
- [ ] **Step 2: 快照 vendored slang**

```bash
cd slang-mhdlc
python3 scripts/vendor.py snapshot slang
python3 scripts/vendor.py check slang
```

- [ ] **Step 3: 更新 workbook（M0–M1 记录、验证数据、已知差异）。**
- [ ] **Step 4: Commit**

```bash
git add slang-mhdlc/vendor slang-mhdlc/docs/workbook.org
git commit -m "chore(vendor): snapshot slang metahdl dialect; record M1 status"
```

---

# Part C — M2/M3（后续独立计划）

M1 验收后基于 spec 新写两份计划，不在本计划执行范围：

- **M2 计划**：generate（常量展开+参数符号化）、struct/MDA/interface 推断与自动互连、`metahdl parse`、per-module 重排版开关、IB body-skip 性能模式、MDA/struct 宽度规则扩展。
- **M3 计划**：design-analysis-mode 正式更名与别名弃用、`slang-mhdlc-py` 包装调整、metahdl_doc.org 更新、安装打包、全量回归与性能基线。

## 计划自审记录

- Spec 覆盖：M0（§8 构建、§9 入口雏形）、M1（§4 前端、§5 推断、§6 生成、§7 诊断、§10 测试、§11 M1）均有任务映射；M2/M3 明确划入后续计划。Task 36 覆盖用户要求的 DWC `pex16_DWC_pcie_ctl` 复杂例化与语法测试。
- 无 TBD/TODO 占位；所有任务含文件、接口、测试与验收命令。
- 接口一致性：`Options/ModuleInterface/InputResolver/ModuleDB` 在 Task 2–7 定义，后续任务只扩展字段；`inferModule/lowerToSystemVerilog/lowerToVerilog` 签名固定。
