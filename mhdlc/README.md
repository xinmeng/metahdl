# mhdlc

`mhdlc` 是以 vendored [slang](https://github.com/MikePopoloski/slang) 为唯一
Lexer/Parser 的 MetaHDL 编译器重写。本目录（`mhdlc/`）是 C++ 主程序工程。

- 设计：`../docs/specs/2026-12-11-slang-mhdlc-rewrite-design.md`
- 计划：`../docs/plans/2026-12-11-slang-mhdlc-rewrite.md`
- 开发记录：`../docs/workbook.org`

## 目录

```
mhdlc/
├── CMakeLists.txt         # 独立工程；add_subdirectory(../slang/src/slang)
├── include/mhdlc/         # 公共头（options/input_resolver/ib_parser/module_db/driver/…）
└── src/                   # 实现
```

测试不在工程树内（不入库）：本地测试位于 worktree 根目录的 `tests/`，
按模式分为 `tests/slang-mhdlc/`（编译模式）与 `tests/slang-analysis/`
（交互/design-analysis 模式）。CMake 仅在检测到该目录时才构建测试目标。

## 构建（离线）

依赖已 vendored 到 `slang/src/`，构建时用 `FETCHCONTENT_SOURCE_DIR_*`
指向本地副本，不联网：

```bash
cd <worktree 根目录>
cmake -S mhdlc -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DSLANG_INCLUDE_TOOLS=OFF -DSLANG_INCLUDE_TESTS=OFF \
  -DSLANG_INCLUDE_PYLIB=OFF -DSLANG_INCLUDE_INSTALL=OFF \
  -DSLANG_USE_MIMALLOC=OFF \
  -DFETCHCONTENT_SOURCE_DIR_FMT="$PWD/slang/src/fmt" \
  -DFETCHCONTENT_SOURCE_DIR_BOOST_REGEX="$PWD/slang/src/boost_regex" \
  -DFETCHCONTENT_SOURCE_DIR_TOMLPLUSPLUS="$PWD/slang/src/tomlplusplus"
cmake --build build -j 8
ctest --test-dir build --output-on-failure
```

可执行文件：`build/mhdlc`。

## 当前状态（M0 + M1 编译器模式）

已完成 M0 脚手架与 M1 编译器端到端接线：

| 能力 | 入口 |
|---|---|
| CMake 工程、`mhdlc_core` 静态库、`mhdlc` 可执行 | `CMakeLists.txt` |
| mhdlc 兼容命令行（`-I -o -D -f -l -mb -ib -C -CL -E -F -L -verilog ...`） | `src/options.cpp` |
| `design-analysis-mode` 子进程派发（`--python` > `SLANG_MHDLC_PYTHON` > `python3`） | `src/analysis_dispatch.cpp` |
| `-mb`/`-ib` 目录索引与文件名/模块名解析 | `src/input_resolver.cpp` |
| `.v/.sv` 模块接口提取（ANSI/non-ANSI 端口、参数） | `src/ib_parser.cpp` |
| 模块接口惰性加载与缓存 | `src/module_db.cpp` |
| `.mhdl` 预处理器 + 方言 Parser，推断/降级/代码生成，依赖调度与输出镜像 | `src/frontend/`、`src/driver.cpp` |
| `metahdl` MVAR/EVAR、`message`/`exit` 控制 | `src/driver/metahdl_vars.cpp` |
| 编译器驱动与退出码（0 成功 / 1 编译错误 / 2 用法错误） | `src/driver.cpp` |

M1 编译器模式限制：

- 被例化模块按 `<module>.mhdl/.sv/.v` 文件名自动加载；无法从文件名推断的模块报
  `mhdl::driver.missing-module`。
- `` `line `` 指令由 `-CL` 开启（默认关闭，`-L` 覆盖关闭）：声明区锚定到
  源文件第 1 行，每个合成成员（`ff`/`fsm`/例化）锚定到其首 token 所在行，
  合成块之后的未修改成员按自身首 token 重新锚定。
- `-C` 复制原始 `.v/.sv` 源文件（旧工具复制的是预处理后的 token 流）。
- IB 解析只提取 module 端口/参数，不做 body-skip 优化（见 spec §4.4）。

## 测试

测试树为本地目录 `<worktree>/tests/`（`.gitignore` 中的 `/tests/`，不入库）：

- `tests/slang-mhdlc/`：Catch2 单测、fixtures、golden、DWC、driver/e2e。
  测试二进制位于 `build/tests/slang-mhdlc/`。
- `tests/slang-analysis/`：`analysis_dispatch_test.sh` 与
  `run_python_tests.sh`（运行 vendored `slang_mhdlc_py` 的
  `python-shell-tests`）。

- Catch2 单测：`mhdlc_tests`，按 26 个过滤组注册（完整列表见
  `ctest --test-dir build -N`）：`options`、`input-resolver`、
  `ib-parser`、`module-db`、`mhdl-pp`、`mhdl-parser`、`infer-ir`、
  `infer-direction`、`regex-syntax`、`infer-width`、`infer-oracle`、
  `infer-params`、`parameter-domain`、`infer-fsm`、`infer-control`、
  `infer-generate`、`lower-skeleton`、`lower-ff`、`lower-fsm`、
  `lower-inst`、`lower-generate`、`lower-fidelity`、`lower-verilog`、
  `metahdl-vars`、`e2e-compile`、`dwc-macros`。
- 集成测试：`analysis-dispatch`（桩 Python 验证 argv/退出码透传）、
  `driver`（SV/MHDL 编译、`-f`、`-l`、用法错误、M1 fail-closed 诊断）、
  `e2e-basic`（输出镜像、`-verilog`、`-CL/-L`、`-C`、`-f`、message/exit、
  循环/缺失依赖、`-mb`/`-ib` 子目录与 `METAHDL_SEARCH_PATH` include 搜索）、
  `e2e-compile`（生成代码 slang parse+elaborate）、`golden`（49 条 manifest：
  44 个逐字节快照 + 5 个 `@error` 负例，全部带 `-CL` 并固定 `` `line `` 指令；
  覆盖 ff/fsm/fsm_nc、预处理 `for/while/switch/let/::`、例化规则与 instance-array、
  interface/arrayed interface、generate、metahdl 变量、nonport/rawcode、
  package/import、初始化声明、packed/unpacked struct/union、SV 直通、
  注释/缩进保真（`verbatim`）与指令锚点（`line_directives`））、
  `autogen`（98 个正例编译并做 Verilator lint，另有 Verilog-2001 子集）、
  `svug`（82 个 Synopsys 用户指南用例，72 PASS / 10 SKIP，含 Verilator lint）、
  `dwc`（外部 DWC PCIe 集成，无源码时 SKIP）。
- Verilator gate：`golden`、`autogen`、`svug`、`e2e-basic`、`driver`、
  preprocessor 套件，以及 `dwc`、`real-mhdl`、`top-integration`、
  `security-smmu`、`perf` 等 realproj 套件通过
  `tests/slang-mhdlc/verilator_lint.sh` 对生成的 SV 输出做 lint；
  `wx-compare` 仅做与 wx 的差分对比，不做 lint；`e2e-compile` 仅做
  slang parse+elaborate。负例必须非零退出、命中预期诊断且不产生输出文件。

