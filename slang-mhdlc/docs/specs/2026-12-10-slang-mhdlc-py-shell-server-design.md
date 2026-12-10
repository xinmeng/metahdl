# slang-mhdlc-py:slang-netlist 交互 Shell 与常驻 Server 设计

- 日期:2026-12-10
- 状态:待评审
- 适用仓库:`slang-mhdlc`(vendored `slang-netlist` + 本地补丁 `slang`)

## 1. 背景与动机

`slang-netlist` CLI 是纯一次性进程:每个查询(`--drivers`、`--fan-in`、`--find` 等)
都要重新 parse + elaborate + analysis,或者通过 `--load-netlist` 反序列化整个 JSON
图。对真实设计(DWC PCIe,942MB netlist JSON)反复查询的代价不可接受。

同时,netlist JSON 不包含 AST 层信息(参数、端口连接、宏展开),而这些正是
RTL 阅读与 agent 分析最常查询的内容。pyslang 与 pyslang_netlist 绑定已经覆盖了
完整管道与绝大部分查询能力,但缺少一个"进程内保持 elaborate 结果、多次查询"的形态。

本设计在 `slang-netlist` 仓新增一个 Python 入口 `slang-mhdlc-py`,提供两种模式:

1. **交互模式**:编译完成后进入 Python REPL,所有设计内容(netlist 图、AST、
   宏展开、参数、连接)可直接访问。
2. **server/client 模式**:编译一次后常驻内存,通过 Unix socket 上的 JSON-RPC
   接受查询,client(含 agent 的 shell 调用)免去重复编译/反序列化。

## 2. 目标与非目标

### 目标

- `--interactive`:elaboration/analysis/netlist build 后进入 Python REPL。
- `--server`:同一管道构建后常驻,NDJSON over Unix socket 提供查询。
- 查询覆盖面:driver/load、fan-in/fan-out、path、sensitivity、constant drivers、
  comb loops、port、parameter、connection、hierarchy、macro 定义/使用/展开链。
- 本地 shell 与远程 client 返回同一套 JSON 化结构,语义与现有 CLI 查询一致。
- `--load-netlist` 兼容(仅图查询)。

### 非目标(v1)

- 不做 MCP 桥接(协议为核心,后续可加 stdio MCP 适配层)。
- 不做 client 自动拉起 daemon;server 手动前台启动。
- 不做多设计/多版本同进程;一个 server 进程一个设计。
- 不做 `reload`/增量重构;重启 server 即为重建。
- 不在 Python 入口复刻 C++ CLI 的一次性查询参数(`--drivers` 等);批量查询仍用
  `slang-netlist`。
- 不嵌入 CPython 到 C++ 二进制。

## 3. 总体架构

```
                 slang-mhdlc-py (Python 进程)
 ┌──────────────────────────────────────────────────────────┐
 │ cli.py       解析自有参数,其余透传 pyslang.driver.Driver │
 │                                                          │
 │ session.py   DesignSession:                              │
 │              Driver → parse → elaborate → VisitAll →     │
 │              freeze → AnalysisManager → unfreeze →       │
 │              NetlistGraph.build                          │
 │              持有 driver/compilation/analysis_manager/   │
 │              graph 引用,进程内唯一事实来源               │
 │                                                          │
 │ queries.py   netlist + AST + macro 查询,返回 JSON 化 dict│
 │                                                          │
 │  ┌────────────┐    ┌─────────────┐    ┌───────────────┐  │
 │  │ shell.py   │    │ server.py   │    │ client.py     │  │
 │  │ code/IPython│   │ NDJSON over │◄───│ RemoteSession │  │
 │  │ REPL       │    │ Unix socket │    │ + 一次性 CLI  │  │
 │  └────────────┘    └─────────────┘    └───────────────┘  │
 └──────────────────────────────────────────────────────────┘
```

- 查询实现只写一遍(`queries.py`),本地 shell、server、远程 client 复用。
- AST/宏查询依赖同一进程内的 `pyslang.ast.Compilation`;图查询只依赖
  `pyslang_netlist.NetlistGraph`。

## 4. 入口与命令行

新增 console script `slang-mhdlc-py`(pyproject `[project.scripts]`;包名
`slang_mhdlc_py`,开发期可 `python -m slang_mhdlc_py`)。

```
slang-mhdlc-py <编译参数> --interactive
slang-mhdlc-py <编译参数> --server --socket PATH [--listen HOST:PORT] [--allow-eval]
slang-mhdlc-py --attach PATH --interactive [--plain] [--history FILE]
slang-mhdlc-py --attach PATH <method> ['{json params}']
```

自有参数(在透传给 `Driver` 之前剥离):

| 参数 | 说明 |
|---|---|
| `--interactive` | 构建完成后进入 REPL |
| `--server` | 构建完成后启动 server(需 `--socket`) |
| `--attach PATH` | 连接已有 server;与 `--interactive` 组合进入远程 REPL,或独立作为一次性 RPC client |
| `--socket PATH` | server 监听路径 |
| `--listen HOST:PORT` | 可选 TCP 监听(默认关闭) |
| `--allow-eval` | server 开放 `eval` 方法(默认关闭) |
| `--plain` | 禁用 IPython,强制 stdlib REPL |
| `--history FILE` | REPL 历史文件(默认 `~/.slang-mhdlc-py_history`) |
| `--load-netlist FILE` | 跳过编译,反序列化图 |
| `--no-resolve-assign-bits` | 同 CLI,透传 `BuilderOptions` |
| `--no-prop-cuts-across-ports` | 同上 |
| `--expand-operations` | 同上 |
| `--black-box PATTERN` | 可重复,同上 |

其余参数(文件列表、`+define`、`+incdir+`、`-j/--threads`、语言选项等)
整体交给 `pyslang.driver.Driver`;不自行实现选项解析。`-j/--threads` 是
slang 标准参数(`SourceOptions.numThreads`),netlist build 线程数复用之
(见 §5)。

互斥规则:`--interactive` 与 `--server` 互斥;`--attach` 与构建参数互斥
(`--attach` 时出现源文件参数报错);无模式时报错并打印用法。

## 5. 会话构建(DesignSession)

严格对齐 `tools/driver/driver.cpp` 的管道,并在进程内保留全部对象:

```python
driver = pyslang.driver.Driver()
driver.addStandardArgs()
driver.parseCommandLine(rest_args)          # list 形式,见 §9 绑定增补
driver.processOptions()
driver.parseAllSources()

compilation = driver.createCompilation()
driver.reportCompilation(compilation, True) # quiet
pyslang_netlist.VisitAll().run(compilation)
compilation.freeze()

ok = driver.reportDiagnostics(True)         # 有 error 则退出(同 CLI)
if not ok: ...

analysis_manager = pyslang.analysis.AnalysisManager(driver.analysisOptions)
analysis_manager.analyze(compilation)
ok = driver.reportDiagnostics(True)
if not ok: ...

compilation.unfreeze()
graph = pyslang_netlist.NetlistGraph()
graph.build(compilation, analysis_manager,
            parallel=True,
            num_threads=driver.options.numThreads.value_or(0),
            resolve_assign_bits=not args.no_resolve_assign_bits,
            prop_cuts_across_ports=not args.no_prop_cuts_across_ports,
            black_boxes=args.black_boxes,
            expand_operations=args.expand_operations)
```

说明:

- 不使用 `Driver.runAnalysis()` 绑定:其返回裸 `slang::analysis::AnalysisManager`,
  Python 侧未注册该类型;用 `AnalysisManager(driver.analysisOptions)` +
  `analyze()` 等价实现(见 §9 的可选修复)。
- `DesignSession` 持有 `driver/compilation/analysis_manager/graph` 引用,
  防止 nanobind 生命周期问题;记录各阶段耗时、节点/边数,供 `status`。
- `--load-netlist`:`NetlistSerializer.deserialize(text, graph)` 装载;
  `compilation=None`,`ast_available=False`,AST 类查询返回 `unavailable` 错误。

## 6. 查询 API

### 6.1 通用约定

**NodeRef**(节点引用,协议与本地一致):

```json
{"id": 123, "kind": "Port", "path": "top.u.sig", "bounds": [7, 0],
 "location": {"file": "src/a.sv", "file_index": 3, "line": 42, "column": 5}}
```

- `id` 是 `NetlistNode.ID`(进程内唯一、图生命周期内稳定),用于回查节点;
  服务端经 `NetlistGraph.find_node_by_id(id)` 解析。
- `path` 可能为 null(匿名节点);`location` 可能为 null。
- `location.line` 为 1 基,`column` 为 0 基(slang 约定)。

**EdgeRef**:

```json
{"source": NodeRef, "target": NodeRef,
 "symbol": {"name": "sig", "path": "top.u.sig"} | null,
 "bounds": [7, 0], "edge_kind": "None", "disabled": false}
```

**Target**(方法入参):`{"id": 123}` 或 `{"path": "top.u.sig", "range": [7, 0]}`
(`range` 为可选 `[hi, lo]`)。path 按精确路径匹配;多个节点同路径时全部命中。

**limit/offset**:所有列表查询接受 `limit`(默认 1000)与 `offset`;
超限返回 `"truncated": true`。

### 6.2 方法清单

| 方法 | 参数 | 返回 |
|---|---|---|
| `status` | — | `{protocol, tool_version, top, ast_available, counts:{nodes,edges}, build_options, timings, elapsed_seconds}` |
| `find` | `pattern` 或 `regex`;`scope?`、`kind?`、`limit?`、`offset?` | `{nodes:[NodeRef]}` |
| `node` | `target` | `{node:NodeRef, in_edges:[EdgeRef], out_edges:[EdgeRef]}` |
| `drivers` | `target`, `range?`, `dedup?=false` | dedup 时 `{drivers:[NodeRef]}`;否则 `{bits:[{bounds,driver:NodeRef}]}` |
| `loads` | `target`, `cone?=false` | 直接消费者:`{loads:[{node:NodeRef, edges:[EdgeRef]}]}`;`cone=true` 等价 `fan_out` |
| `fan_in` / `fan_out` | `target`, `scope?`, `limit?` | `{nodes:[NodeRef]}` |
| `path` | `from:Target`, `to:Target`, `comb_only?=false` | `{path:[{node:NodeRef, edge:EdgeRef|null}]}`,无路径为空数组 |
| `sensitivity` | `target` | `{sources:[{node:NodeRef, edge_kind}]}`(多节点聚合去重,同 CLI) |
| `constant_drivers` | `target` | `{constants:[{value, width, node:NodeRef}]}` |
| `comb_loops` | `limit?` | `{loops:[[NodeRef]]}` |
| `registers` | `scope?`, `name?`, `limit?` | `{nodes:[NodeRef]}` |
| `ports` | `instance?`(缺省为顶层) | `{ports:[{name, path, direction, width, bounds, type, connected, node:NodeRef}]}` |
| `params` | `instance` | `{params:[{name, value, type, is_overridden, is_local, is_port_param, is_body_param}]}` |
| `connections` | `instance` | `{connections:[{port, direction, actual, location, iface}]}` |
| `hierarchy` | `scope?`, `depth?`, `include_interfaces?=true`, `limit?` | `{instances:[{path, definition, is_interface, depth}]}` |
| `macros` | `file?` | `{macros:[{name, file, line, column, text}]}` |
| `scan_macro_uses` | `pattern`, `match?=wildcard\|regex`, `file?`, `nested?=exclude\|include\|only`, `limit?` | `{uses:[{name, call_site, definition, call_text, nested, enclosing_macro}]}` |
| `macro_expansion_at` | `file`, `line`, `column` | `{is_macro, chain:[{macro, call_site, definition, call_text}]}` |
| `where` | `target` | `{node:NodeRef, source:{file,line,column}, macro:chain\|null}` |
| `source_at` | `file`, `line`, `column?`, `radius?` | `{text}` |
| `print_syntax` | `scope?`, `expand_macros?=true` | `{text}` |
| `eval` | `expr` | `{result}`:表达式求值结果;可 JSON 化的类型(dict/list/str/number/bool/None)原样返回,否则返回 `repr()` 字符串。仅 `--allow-eval` |
| `shutdown` | — | `{ok:true}` |

语义要点:

- `drivers` 逐位结果直接对应 CLI `--drivers`(内部 `getBitDrivers`);
  `dedup=true` 走 `getDrivers`。
- `loads` 的"直接消费者" = 目标节点出边指向的节点(逐边分组);
  `cone=true` 返回完整组合 fan-out(对应 `getCombFanOut`,State 截止)。
- `ports` 优先用 AST(`InstanceBodySymbol.portList`)补方向/类型与
  `connected`:AST 模式下 `connected` = 该 formal 的
  `PortConnection.expression` 非空(未出现在连接表的端口视为未连接);
  `type` 用 `TypePrinter.toString`。仅图模式(`--load-netlist`)时退回图
  信息:`direction`/`width` 来自 Port 节点,`type` 为 null,`connected`
  近似为"该 Port 节点存在任一入边或出边"。
- `params`/`connections`/`hierarchy` 需要 AST;`--load-netlist` 下返回
  `unavailable`。
- `comb_loops` 输出每条环的节点序列(与 CLI 的 loop 报告一致)。
- `print_syntax` 用 `SyntaxPrinter`,`expand_macros=true` 时展开宏打印 CST。

### 6.3 宏查询细节

**数据源**:`SyntaxTree.getMacroRefs()`(新增绑定)。slang 在解析时已把每次宏
使用记录在 `preprocessorMetadata.macroRefs`
(`MacroRefMetadata{syntax: MacroUsageSyntax*, definition: DefineDirectiveSyntax*}`),
无需重新预处理或全量扫描 token,成本 O(每次宏使用)。

**语义边界**:

- 记录的是"实际参与编译并展开"的使用;`` `ifdef `` 未选中分支中的调用不会出现。
- intrinsic(`` `__LINE__ ``/`` `__FILE__ ``)不记录。
- 宏体内部的嵌套调用在展开时也会记录,usage 位置位于宏 buffer
  (`nested=true`,并给出 `enclosing_macro` 定义)。
- 同一嵌套 usage 在多次展开中会重复记录;按
  `(name, call_site, definition)` 去重。

**过滤**:

- `match=wildcard`(默认):`fnmatch` 风格 `*`、`?`、`[]`;
- `match=regex`:`re.fullmatch` 语义;
- `file`:按调用点文件路径 glob 过滤;
- `nested`:排除/包含/仅嵌套。

**展开链**(`macro_expansion_at` / `where`):基于
`SourceManager.isMacroLoc` / `getMacroName` / `getExpansionRange` /
`getFullyOriginalRange` / `getSourceText`,从位置逐层上溯到 file loc,
每层给出宏名、调用点、定义点与调用原文(`SyntaxPrinter` 打印
`MacroUsageSyntax`,如 `` `FOO(a, b) ``)。

**`where` 闭环**:netlist 节点的 `TextLocation.sourceLocation` 是构建期
transient 数据;`where` 将节点位置映射回源码,并在处于宏展开内时附展开链——
宏生成逻辑的定位入口。`--load-netlist` 下仅返回 file/line/column。

## 7. Shell REPL

- 本地模式命名空间:`s`(DesignSession)、`graph`、`compilation`、
  `analysis_manager`、`driver`,以及 §6 全部方法同名 helper 函数。
- helper 行为:调用查询 → 以表格打印(复用 `fmt.py` 的简单表格渲染)→
  返回原始 JSON 化结构,便于进一步组合。
- 远程模式(`--attach --interactive`):命名空间仅含 `s`(RemoteSession)与
  helper 代理;不暴露原始 C++ 对象。
- REPL 选择:默认尝试 `IPython.embed(user_ns=ns)`;`--plain` 或导入失败时
  使用 `code.interact`,配 readline 历史(`--history` 指定路径)。
- Banner 列出 helper 一览与 `help()` 提示。

## 8. Server / Client

### 8.1 传输与生命周期

- 默认仅 Unix domain socket;`--listen HOST:PORT` 可选开放 TCP。
- socket 文件权限 0600;若父目录由 server 创建则权限 0700。
- 启动完成后向 stdout 打印一行:
  `{"event":"ready","socket":"/path.sock","pid":123,"protocol":1}`。
- SIGINT/SIGTERM 优雅退出并删除 socket 文件;`shutdown` 方法同效。
- 并发:`socketserver.ThreadingUnixStreamServer`(或等价物)+ 全局锁;
  图在 build 后只读,锁保证请求串行进入 pyslang 调用。
- 单行请求上限 16MB;超限或坏 JSON 返回错误响应,不断连。

### 8.2 协议

按行 NDJSON,UTF-8,一请求一响应:

```json
→ {"id": 1, "method": "drivers", "params": {"target": {"path": "top.sig"}, "range": [3,0]}}
← {"id": 1, "ok": true, "result": {"bits": [...]}}
← {"id": 2, "ok": false, "error": {"code": "not_found", "message": "..."}}
```

- `id` 由客户端生成(整数或字符串),响应原样回带;坏 JSON 时 `id=null`。
- 错误码:`invalid_params`、`not_found`、`unavailable`、`eval_disabled`、
  `internal`。
- 不支持批量请求(v1)。
- 协议版本 `1`,通过 `status` 暴露;client 启动时校验。

### 8.3 客户端

- `client.py` 提供 `RemoteSession`(标准库 socket、同步请求-响应),
  方法集合与本地查询一致。
- 一次性 CLI:`slang-mhdlc-py --attach PATH <method> ['{json}']`,
  打印格式化 JSON,`ok=false` 时退出码 1——agent 在 shell 中直接使用。
- `--attach --interactive` 使用同一 `RemoteSession` 驱动 REPL。

### 8.4 安全

- `eval` 默认禁用;`--allow-eval` 显式开启(注入会话命名空间)。
- 默认无网络监听;socket 权限限制为当前用户。
- server 不读取 stdin 命令,仅响应 socket。

## 9. C++ 绑定增补

全部为本地 vendored 补丁(经 `scripts/vendor.py` 流程维护,并在
workbook 记录)。

### pyslang_netlist(`src/slang-netlist/bindings/python/pyslang_netlist.cpp`)

1. `NetlistGraph.find_node_by_id(id)` → `NetlistNode*`(按 `NetlistNode.ID`
   线性查找,可空)。
2. `NetlistGraph.get_bit_drivers(name[, lower, upper])` →
   逐位 `(DriverBitRange, NetlistNode*)` 列表。
3. `NetlistGraph.file_table` → `FileTable&`;`FileTable.get_filename(index)`、
   `FileTable.size`。
4. `NetlistGraph.filter_nodes(kind)` → 指定 `NodeKind` 的节点列表。
5. `NetlistNode.path` → `optional<string>`(`getHierarchicalPath`)。
6. `NetlistNode.get_source_location` → `SourceLocation | None`
   (`TextLocation.sourceLocation`,`where` 的宏展开链使用)。
7. `NetlistNode.out_edges` / `in_edges` 列表;`NetlistEdge.source` /
   `.target` / `.edge_kind`。
8. `CombLoops(graph)` + `get_all_loops()`。
9. `NetlistSerializer.serialize(graph)`(静态,返回 str)、
   `NetlistSerializer.deserialize(text, graph)`(静态)。

### slang 本地补丁(`src/slang/bindings/python/`)

10. `SyntaxTree.get_macro_refs` → `[MacroRef]`;`MacroRef` 暴露
    `syntax`(`MacroUsageSyntax`)与 `definition`(`DefineDirectiveSyntax`)。
    两类节点已由生成绑定暴露(token 的 `location`/`valueText`、
    `SyntaxPrinter` 均可直接使用;文件/行/列在 Python 侧经
    `compilation.sourceManager` 转换)。
11. `SyntaxTree.get_defined_macros` → `[DefineDirectiveSyntax]`
    (供 `macros`)。
12. `PreprocessOutputFlags.AnnotateMacros`(本地 `--annotate-macros` 补丁的
    枚举值,当前 Python 绑定缺失)。
13. `Driver.parseCommandLine(list[str])` 重载(包装现有
    `parseCommandLine(int argc, argv)`),避免字符串拼接的引号问题。
14. `Driver.options` 只读属性(`SourceOptions`,取 `numThreads`;
    `SourceOptions` 类已绑定)。

可选修复(不在 v1 必需):`Driver.runAnalysis` 绑定返回未注册的裸
`slang::analysis::AnalysisManager`,可改为返回 `PyAnalysisManager`;
v1 用 §5 的等价替代路径。

已具备、无需新增的绑定:`Expression.syntax` + `SyntaxPrinter.print`
(actual 表达式与宏调用原文)、`TypePrinter.toString`(端口/参数类型文本)、
`PortConnection.expression`、`InstanceBodySymbol.parameters/portList`。

预估:C++ 约 150–250 行;Python 约 800–1200 行。

## 10. 文件布局与打包

```
src/slang-netlist/
  python/slang_mhdlc_py/
    __init__.py
    __main__.py          # python -m slang_mhdlc_py
    cli.py               # 参数拆分、模式分派
    session.py           # DesignSession
    noderef.py           # NodeRef/EdgeRef/Target 解析与序列化
    queries.py           # 全部查询实现(唯一事实来源)
    fmt.py               # shell 表格渲染
    shell.py             # REPL(stdlib/IPython)
    server.py            # NDJSON server
    client.py            # RemoteSession + 一次性 client
    protocol.py          # 协议版本、错误码、编解码
  tests/python/shell/
    fixtures/*.sv
    test_queries.py
    test_macro_queries.py
    test_server.py
    test_load_netlist.py
```

`pyproject.toml`:

```toml
[project.scripts]
slang-mhdlc-py = "slang_mhdlc_py.cli:main"

[tool.scikit-build]
wheel.packages = ["python/slang_mhdlc_py"]
```

CMake:沿用 `tests/driver` 的 ctest 模式注册 Python 集成测试,
`PYTHONPATH` 指向构建目录的绑定输出 + `python/`。

## 11. 测试计划

Python 集成测试(标准库 unittest,经 ctest 注册):

1. **基础查询**:小设计上验证 drivers(逐位/去重)、loads、fan_in/out、
   path、sensitivity、constant_drivers、find、registers。
2. **AST 查询**:ports(方向/宽度/连接标记)、params(覆盖值、
   isOverridden)、connections(actual 表达式文本)、hierarchy(含/不含
   interface)。
3. **宏查询**:宏生成 assign 的设计上验证 `macros`、`scan_macro_uses`
   (wildcard 与 regex、file 过滤、nested 过滤、去重)、
   `macro_expansion_at` 链,以及 `where(node)` 得到调用点原文的闭环。
4. **server**:ready 行、并发两客户端查询、未知方法与坏 JSON 的错误响应、
   `shutdown` 后 socket 清理、SIGTERM 清理。
5. **`--load-netlist`**:图查询可用;`params`/`connections`/`macros` 返回
   `unavailable`。
6. **回归**:同一设计的 `drivers` 结果与 CLI `--drivers` 输出一致(抽样比对)。

手工验收:DWC PCIe 设计(workbook 记录的 filelist)测量启动耗时、常驻
RSS、典型查询延迟,对比"每次 CLI 重新编译 / 942MB JSON 反序列化"。

## 12. 风险与限制

- **内存**:server 常驻 = Compilation + AnalysisManager + NetlistGraph,
  与 CLI 进程峰值同量级;这是换取免编译查询的代价,属预期。
- **节点寻址**:`id`(`NetlistNode.ID`)仅在进程内稳定,不能持久化;客户端
  跨重启应使用 `path`;匿名节点只能用同一次查询返回的 `id` 在本次会话内回查。
- **大结果集**:`limit/truncated` 兜底;巨型 cone 查询仍可能慢,后续可加
  分页或流式响应。
- **并发**:全局锁串行执行查询;长查询阻塞其他客户端,可接受(v1)。
- **宏扫描语义**:见 §6.3(未参与编译的分支、intrinsic 不出现)。
- **绑定维护**:`slang` 本地补丁需随上游同步(vendor.py 流程已覆盖)。
- **运行环境**:需 `ENABLE_PY_BINDINGS=ON` 构建与 Python ≥ 3.12
  (现有 pyproject 约束)。
- **Driver 参数传递**:`parseCommandLine(list)` 绑定缺失前,退化为
  字符串拼接;含空格路径建议用 `-f` 文件列表。

## 13. 决策记录

| 决策 | 选择 | 备选与否决理由 |
|---|---|---|
| 实现载体 | 纯 Python 层(pyslang + pyslang_netlist) | C++ server:AST/宏查询需全部重写;嵌入 CPython:ABI/GIL/部署复杂 |
| Agent 接口 | NDJSON over Unix socket + CLI client | MCP:留作后续薄适配层;MCP-only:stdio 单客户端模型不适合常驻复用 |
| 生命周期 | server 前台手动启动,socket 显式路径 | 自动 daemon:守护/日志/清理/竞争复杂度不值 |
| 入口 | 新 console script `slang-mhdlc-py` | C++ `slang-netlist` 加旗标 exec 转发:多一层 PATH 依赖,职责混杂 |
| 节点寻址 | 图下标 + 路径 | 全局 `NetlistNode.ID`(原子计数)与图下标无关,不做持久 ID |
| 多设计 | 一进程一设计 | 设计规模大、参数集不同;多 socket 多进程即可 |
| eval | 默认关闭,`--allow-eval` 开启 | 远程任意代码执行需显式授权 |
| scan_macro_uses | v1 包含,wildcard + regex | 数据已在 `macroRefs`,成本 O(使用次数),无需推迟 |

## 附录 A:命令示例

```bash
# 交互
slang-mhdlc-py -f DWC_pcie_ctl.local.f --top pex16_DWC_pcie_ctl \
    --ignore-unknown-modules --interactive

# server
slang-mhdlc-py -f DWC_pcie_ctl.local.f --top pex16_DWC_pcie_ctl \
    --server --socket /tmp/dwc.sock

# agent 一次性查询
slang-mhdlc-py --attach /tmp/dwc.sock drivers '{"target":{"path":"pex16_DWC_pcie_ctl.hwif_out"},"range":[3,0]}'
slang-mhdlc-py --attach /tmp/dwc.sock scan_macro_uses \
    '{"pattern":"PCIe_*","match":"wildcard","file":"src/*.sv"}'
```
