# slang-mhdlc

`slang-mhdlc` 是以 vendored [slang](https://github.com/MikePopoloski/slang) 为唯一
Lexer/Parser 的 MetaHDL 编译器重写。本目录（`mhdlc/`）是 C++ 主程序工程。

- 设计：`docs/specs/2026-12-11-slang-mhdlc-rewrite-design.md`
- 计划：`docs/plans/2026-12-11-slang-mhdlc-rewrite.md`
- 开发记录：`docs/workbook.org`

## 目录

```
mhdlc/
├── CMakeLists.txt         # 独立工程；add_subdirectory(../src/slang)
├── include/mhdlc/         # 公共头（options/input_resolver/ib_parser/module_db/driver/…）
├── src/                   # 实现
└── tests/                 # Catch2 单测 + shell 集成测试 + fixtures
```

## 构建（离线）

依赖已 vendored 到 `slang-mhdlc/src/`，构建时用 `FETCHCONTENT_SOURCE_DIR_*`
指向本地副本，不联网：

```bash
cd slang-mhdlc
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

可执行文件：`mhdlc/build/slang-mhdlc`。

## 当前状态（M0 + M1 编译器模式）

已完成 M0 脚手架与 M1 编译器端到端接线：

| 能力 | 入口 |
|---|---|
| CMake 工程、`mhdlc_core` 静态库、`slang-mhdlc` 可执行 | `CMakeLists.txt` |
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
- 默认输出 `` `line `` 指令：声明区锚定到源文件第 1 行，每个合成成员
  （`ff`/`fsm`/例化）锚定到其首 token 所在行，`-L` 关闭这些指令。未修改的
  body 成员沿用前一条指令，不单独输出逐成员指令（该限制为 M1 已知缺口，
  逐成员指令留待 M2）。
- `-C` 复制原始 `.v/.sv` 源文件（旧工具复制的是预处理后的 token 流）。
- IB 解析只提取 module 端口/参数，不做 body-skip 优化（见 spec §4.4）。

## 测试

- Catch2 单测：`mhdlc_tests`，按 21 个过滤组注册（完整列表见
  `ctest --test-dir mhdlc/build -N`）：`options`、`input-resolver`、
  `ib-parser`、`module-db`、`mhdl-pp`、`mhdl-parser`、`infer-ir`、
  `infer-direction`、`infer-width`、`infer-oracle`、`infer-params`、
  `infer-fsm`、`infer-control`、`lower-skeleton`、`lower-ff`、`lower-fsm`、
  `lower-inst`、`lower-fidelity`、`lower-verilog`、`metahdl-vars`、
  `e2e-compile`。
- 集成测试：`analysis-dispatch`（桩 Python 验证 argv/退出码透传）、
  `driver`（SV/MHDL 编译、`-f`、`-l`、用法错误、M1 fail-closed 诊断）、
  `e2e-basic`（输出镜像、`-verilog`、`-CL/-L`、`-C`、`-f`、message/exit、
  循环/缺失依赖、`-mb`/`-ib` 子目录与 `METAHDL_SEARCH_PATH` include 搜索）、
  `e2e-compile`（生成代码 slang parse+elaborate）、`golden`（14 个逐字节
  快照，覆盖 ff/fsm/fsm_nc、预处理 `for/while/switch/let/::`、例化规则、
  metahdl 变量、nonport/rawcode、package/import、初始化声明与 SV 直通）、
  `dwc`（外部 DWC PCIe 集成，无源码时 SKIP）。

