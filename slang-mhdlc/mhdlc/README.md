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

## 当前状态（M0）

已完成 M0 脚手架：

| 能力 | 入口 |
|---|---|
| CMake 工程、`mhdlc_core` 静态库、`slang-mhdlc` 可执行 | `CMakeLists.txt` |
| mhdlc 兼容命令行（`-I -o -D -f -l -mb -ib -C -CL -E -F -L -verilog ...`） | `src/options.cpp` |
| `design-analysis-mode` 子进程派发（`--python` > `SLANG_MHDLC_PYTHON` > `python3`） | `src/analysis_dispatch.cpp` |
| `-mb`/`-ib` 目录索引与文件名/模块名解析 | `src/input_resolver.cpp` |
| `.v/.sv` 模块接口提取（ANSI/non-ANSI 端口、参数） | `src/ib_parser.cpp` |
| 模块接口惰性加载与缓存 | `src/module_db.cpp` |
| 编译器驱动骨架与退出码（0 成功 / 1 编译错误 / 2 用法错误） | `src/driver.cpp` |

M0 限制：

- `.mhdl` 文件尚未解析，编译器对其报
  `slang-mhdlc: MetaHDL parsing is not implemented yet (M1)` 并返回 1。
- IB 解析只提取 module 端口/参数，不做 body-skip 优化（见 M1 Task 22）。
- 例化依赖的自动加载、推断、降级与代码生成均在 M1+。

## 测试

- Catch2 单测：`mhdlc_tests`（`ctest -R 'options|input-resolver|ib-parser|module-db'`）。
- 集成测试：`analysis-dispatch`（桩 Python 验证 argv/退出码透传）、
  `driver`（SV 成功 0、`.mhdl` 报未实现 1、缺 `-mb` 用法错误 2、`-l` 日志）。
