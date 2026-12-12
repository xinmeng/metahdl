# slang-mhdlc 重写设计：以 slang 为唯一前端

- 日期: 2026-12-11
- 状态: 已评审通过
- 适用仓库: slang-mhdlc（vendored slang + slang-netlist）
- 替代对象: `../mhdlc`（flex/bison 实现，作为行为参考）

## 1. 背景与目标

### 1.1 背景

现有 mhdlc 基于 flex/bison，包含 mhdl 与 SystemVerilog 两套独立
lexer/parser 以及自研预处理器。其优点：

1. 在 SV 可综合语法子集上定义扩展语法（ff/fsm/metahdl/例化规则），简化 RTL 描述。
2. 端口推断、类型/位宽推断、参数追踪，自动生成端口与声明。
3. 扩展模块例化端口互连语法（默认同名、前后缀、正则），便于大型设计集成。
4. 扩展预处理语法（`` `for/`case/`let `` 等），便于基于宏的代码配置。

其不足限制了现代设计中的使用：

1. 预处理能力有限，无法处理复杂宏展开。
2. 不支持 SV 高级可综合语法（struct/interface/package/generate，MDA 支持弱，
   always 块内局部声明干扰端口推断）。
3. 两套 lexer/parser，语法演进需双份维护。

### 1.2 目标

以 slang 的 preprocessor 与 parser 为唯一前端重写 mhdlc：

1. 新可执行文件 `slang-mhdlc`，两种模式：
   - 编译器模式（默认）：继承 mhdlc 工作方式与命令行参数，读取 .mhdl，
     在 mb/ib 中自动搜索依赖，完成端口/类型/位宽推断与例化，生成 SV/Verilog。
   - `design-analysis-mode`：现有 slang-mhdlc-py 模式更名，读入完整 SV 设计，
     提供设计分析与 Server/Client 查询。
2. 支持 slang 全部语法识别，mhdl 中可用全部可综合 SV 语法。
3. 在新语法上完成 mhdlc 原有推断能力；支持 generate 中的位宽/端口推断；
   支持 MDA、struct、interface 的端口类型推断与自动互连。
4. mhdl 与 SV 共用同一 Lexer/Parser，按文件后缀区分：
   - `.mhdl`：slang 全语法 + mhdl 方言扩展。
   - `.v/.sv`：仅解析 module 头、端口、参数与类型声明（package/typedef/
     interface 完整解析），module/interface 体跳过。
5. 在 slang 预处理器之上实现 mhdlc 预处理指令。

### 1.3 非目标（Out of Scope）

- 增量构建/watch 模式、MCP 桥接、Windows 一等支持。
- Verilog-2001 无法表达构造的有损降级（interface/package/struct 端口等）。
- 符号化 generate 超出第 5.5 节已定义模式的推断。
- 一个 .mhdl 多模块（沿用 mhdlc 单模块/文件）。
- mhdl 中非可综合 SV 的推断与生成（parser 能识别，编译器按可综合子集诊断拒绝）。

## 2. 关键决策记录

| ID | 决策 | 选择 | 理由 |
|----|------|------|------|
| D1 | 可执行文件承载 | C++ 主程序 + `design-analysis-mode` 以子进程调 Python 包 | 编译器前端必须 C++；分析模式复用成熟实现 |
| D2 | IB 解析边界 | module/interface 体跳过；package/typedef/interface 声明完整解析并建符号 | struct/interface 端口类型需要真实类型系统 |
| D3 | 推断引擎 | 混合：自研 net 图 + tentative 声明后借 slang elaboration 回填 | 方向推断必须在声明补齐前完成；类型/宽度借力 slang |
| D4 | generate | 循环保留 generate 语义：常量/参数边界均单次符号化，genvar 不替换为常数；常量迭代数只用于诊断与重复驱动计数；if/case 常量选分支、符号条件双分支；边界不可归约报错 | genvar 常量替换不是 generate 语义，且会掩盖跨迭代多驱动 |
| D5 | 输出保真 | CST 保真打印（未修改子树按原文 trivia 输出） | 保留注释与格式，diff 最小 |
| D6 | `-verilog` | 保留；不可表达构造报错 | 兼容老流程，不做有损降级 |
| D7 | 阶段划分 | M1 兼容 mhdlc → M2 新 SV 语法 → M3 入口整合发布 | 先拿回存量能力，再扩展 |

## 3. 总体架构

### 3.1 编译器模式流水线

```
argv（mhdlc 兼容参数）
  → Driver: 选项解析、mb/ib/include 路径、filelist、环境变量、模式分派
  → InputResolver: 源文件搜索 + 模块→文件索引
  → ModuleDB: 模块接口表，按例化依赖惰性加载
        ├─ .v/.sv: header+types 模式解析 → 端口/参数/包/typedef/interface 符号
        └─ .mhdl: MHDL 推断管线（自底向上调度，hierachydepth 限制）
  → 每模块:
       Preprocess（slang pp + mhdl 指令扩展）
       → Parse（slang parser，.mhdl 方言 / IB header 模式）
       → Infer（net 图 + tentative 声明 + slang elaboration 回填）
       → Lower（CST 变换：插声明、ff/fsm 降级、例化规则展开）
       → Emit（SyntaxPrinter CST 保真输出，mirror 至 -o 目录）
  → 汇总报告 / 日志 / 诊断退出码
```

### 3.2 分词法/语法接入方式（方案 A）

在 vendored slang 内增加文件级方言开关（`.mhdl` 后缀启用），全部扩展行为
由该开关门控；`.v/.sv` 行为与上游 slang 完全一致。标准 SV 产生式零改动，
mhdl 文件天然支持全部 slang 语法。

## 4. 前端设计

### 4.1 文件类型与方言开关

- `.mhdl` → MetaHDL 方言：关键字 `ff/endff/fsm/fsm_nc/endfsm/goto/metahdl/
  nonport/rawcode/endrawcode` 生效；预处理扩展指令生效。
- `.v/.sv` → 标准 SV，IB header+types 模式（见 4.4）。
- 方言由文件后缀决定，不引入新的命令行语言选项。

### 4.2 预处理器扩展

在 slang Preprocessor 之上新增指令（仅方言模式），保留 slang 原有
`` `define/`undef/`ifdef/`ifndef/`elsif/`include `` 语义：

| 指令 | 语义 |
|------|------|
| `` `if <expr> / `else / `endif `` | 数值表达式条件编译；表达式可使用宏、参数、算术/逻辑/位运算 |
| `` `for (init; cond; step) / `endfor `` | C 风格循环，循环变量写作 `` `i ``；条件与步进在预处理期求值 |
| `` `while (cond) / `endwhile `` | 条件循环 |
| `` `switch (expr) / `case v: / `default: / `breaksw / `endswitch `` | 多分支选择 |
| `` `let <name> = <expr> `` | 数值变量定义；支持 `+ - * / % **`、`&& \|\| !`、`^ & \| >> <<`；函数 `LOG2/CEIL/FLOOR/ROUND/MAX/MIN/ODD/EVEN/ABS` |
| `` `:: `` | 宏值拼接运算符，如 `cat_`f::k → `cat_3k` |

- 指令按行首（允许前导空白）识别，与 vpp 行为一致；`ifdef` 系列允许行尾注释。
- 展开生成的 token 保留源位置映射：错误定位指回指令/循环体原文，
  多次迭代以 expansion location 区分。
- 宏展开与指令求值顺序：先展开指令参数中的宏，再求值指令表达式；
  `let` 结果可作为后续宏值参与拼接。
- `include` 搜索顺序：slang 先搜索 include 语句所在文件自身的目录；随后依次搜索
  去重后的扩展列表：`-I` 路径（命令行顺序）→ `-mb` 根及全部递归子目录（排序）→
  每个 `-ib` 根及全部递归子目录（排序）→ `METAHDL_SEARCH_PATH`（空白分隔目录；
  不存在时警告并跳过）。该列表同时用于 `.mhdl` 预处理器与 IB 解析/ModuleDB；
  `-I` 仍单独用于输入文件解析。旧 mhdlc 的差异见第 13 节。

### 4.3 Parser 扩展（.mhdl 方言）

`.mhdl` 文件整体视为一个模块体（无 `module/endmodule`），模块名默认取
文件 basename，可被 `metahdl modname = ...` 覆盖。新增产生式：

1. `ff-endff` 块：`ff [clk[, rst_n]];` 后每行一个 FF：
   `target, expr [, reset_value];`，`endff` 结束。复位值为空的 FF 不进入复位分支。
2. `fsm/fsm_nc-endfsm` 块：`fsm <name> [, clk [, rst_n]];`，状态标签
   `LABEL: begin ... goto LABEL; ... end`，`endfsm` 结束；`fsm_nc` 不生成
   时序块（供用户手写同步复位时序）。
3. `metahdl` 控制：`metahdl <var>;`、`metahdl + <var>;`、`metahdl - <var>;`、
   `metahdl <var> = <num|id>;`、`metahdl message "text";`、`metahdl exit;`。
4. `nonport` 声明：强制名字为内部网，不参与端口推断。
5. `rawcode ... endrawcode`：原样透传到输出。
6. 例化连接规则扩展：`mod u (...)` 支持默认同名、`x_ +`、`+ _22`、
   `"s/o/out/g"` 正则规则、显式 `.port(net)` 混用；实例名可省略（默认 `x_<mod>`）。
7. 参数声明 `parameter A = 4;` 等沿用 SV 语法。

新增 mhdl 专用 SyntaxKind（经 slang `syntax.txt`+`syntax_gen.py` 生成），
其余全部复用标准 SV 语法节点。

### 4.4 IB 文件（.v/.sv）header+types 模式

- **完整解析并建符号**：package 全部内容、`$unit` 的 typedef/enum/struct/
  union/parameter、interface 声明（含信号与 modport）。
- **模块体跳过**：module/interface 的端口/参数声明（含 non-ANSI 风格 body
  内端口/参数声明）被捕获，其余 item 以 token 级跳过至 `endmodule/
  endinterface`，避免解析非综合内容与性能浪费。
- 产出统一 `ModuleInterface`：端口名/方向/类型/位宽表达式、参数默认值与
  依赖、interface 端口 modport 引用、package 依赖。
- 类型通过 slang 符号表解析，struct/enum/typedef 宽度参与参数追踪。

### 4.5 CLI 兼容面

保留有语义的参数：`-I -o -D -f -l -mb -ib -C -CL -E -F -L -verilog
--force-width-output --propagate-case-modifier --macro-case-modifier
--eliminate-case-modifier --no-sanity-check --preserve-postpp-file -env
--version -h` 及环境变量 `METAHDL_SEARCH_PATH/METAHDL_OUTPUT_PATH`。

- `-dml/-dmp/-dsl/-dsp`（旧 flex/bison 调试）废弃，改为 `-d pp|parse|infer|emit`。
- `design-analysis-mode` 为子命令（见第 9 节）。
- 输出目录布局：`-o` 下镜像 mb 目录结构，`.mhdl → .sv/.v`；`-C` 拷贝被
  引用的 SV/IP 源文件；`-l` 追加模块汇总日志；`-CL` 输出 `` `line ``
  指令（默认关闭）；`-L` 强制关闭 `` `line `` 指令（覆盖 `-CL`）。
- 退出码：0 成功；1 编译/诊断错误；2 用法错误。

### 4.6 输入解析与依赖调度

- 索引：递归扫描 `-mb`（模块基目录）与全部 `-ib`（IP 基目录）建立
  模块名→文件映射；`-F` 时先找到者胜，否则重复定义报错。
- 被例化但未列入 filelist 的模块自动加载（延续 mhdlc 行为）；层级深度受
  `hierachydepth`（默认 300）限制。
- 调度顺序：被例化模块先于例化者完成接口推断；同一模块的多个参数覆盖
  实例不触发重推断（宽度按符号参数表达式进行）。
- include 依赖由 slang pp 处理；include 文件修改不涉及增量（一次性编译）。

## 5. 推断引擎

### 5.1 模块 IR 与作用域

- 从 CST 构建每模块流模型：显式声明、参数、代码块（assign、always_comb/
  always_ff、ff、fsm、例化、generate、rawcode）。
- 作用域感知名字解析：always/function/task/for 块内局部变量（含块内声明与
  循环迭代变量）仅本作用域可见，不进入模块级 net 图、不参与端口推断。
- 模块级名字按名字合并（mhdlc 语义）；跨作用域同名按 SV 遮蔽规则处理。

### 5.2 端口方向推断

- Net 图：节点为信号（含 select 路径）；边由代码块产生。
  - 源：assign LHS、always/ff 过程赋值、fsm 输出赋值、例化 output/inout。
  - 汇：RHS 读取、条件表达式、敏感表、例化 input/inout。
- 规则：无源有汇 → input；有源无汇 → output；有源有汇 → 内部网；
  全无 → 错误；显式 `input/output/nonport` 覆盖推断。
- `portchk` 开启时，推断端口与显式声明逐一比对，增/缺均报错。
- 多驱动、未使用输出等为 lint 警告，受 `exitonlintwarning` 控制。
- interface 端口不参与方向推断，方向由 modport 声明决定。

### 5.3 类型/位宽推断（混合路线）

迭代至不动点（上限 N 轮，超限报内部错误）：

1. Phase A（本地宽度规则）：字面量、参数表达式、算术/比较/移位/位运算、
   拼接/复制、位选/分片、三元 join、`$clog2` 等系统函数、cast、聚合字面量
   `'{...}`、struct 成员宽度（typedef 解析）、MDA 元素宽度与维数。
2. Phase B（slang 类型 oracle）：补齐 tentative 声明的模块片段重新
   parse+elaborate，读回表达式类型/宽度/struct 布局，回填；与 Phase A 冲突
   报 mhdl 诊断（映射回 .mhdl 位置）。
   - 参数全部具体时可借 slang 常量折叠。
   - 参数符号化时不依赖 elaboration 结果，以本地规则符号表达式为准，
     elaboration 仅作一致性检查。

类型推断能力边界：

- 标量/向量网：完全隐式推断（默认 `logic` + 推断位宽）。
- struct：显式 typedef 优先；未声明但字段访问模式与作用域内唯一 typedef
  吻合时可推断，歧义报错。
- MDA：显式维数优先；未声明时仅当所有索引可归一为常量/参数边界时推断
  维数，否则报错要求显式声明。
- interface：端口必须显式声明接口类型（如 `if_type.mp port;`），推断负责
  方向校验、modport 校验与互连展开。

### 5.4 参数追踪

- mhdl 模块 `parameter` 参与端口/网/声明宽度表达式，生成时按符号表达式输出。
- 例化覆盖（命名/位置）代入被例化模块端口宽度表达式，得到本层网宽
  （mhdlc modc 示例语义）。
- IB 模块的参数/localparam/包内常量可求值时用 slang 常量求值折叠，否则
  保留符号。
- 同模块不同覆盖值的多实例独立追踪；网宽冲突报诊断。

### 5.5 generate 支持

- 边界检查：for/if/case-generate 的条件与循环边界必须可归约为编译期常量
  或 Parameter/Localparam，否则报错；沿用 slang `maxGenerateSteps` 兜底。
- 常量边界：循环体单次符号化推断并原样重发
  `for (genvar ... ) begin : label`；genvar 不替换为迭代常数，名字与
  位宽保留符号形式。常量迭代数仅用于边界检查与重复驱动计数：
  循环内对同一外层整网的 N 次驱动报告 `mhdl::infer.multi-driver`
  （`net 'out' has N drivers`）；genvar 索引的位片不算重复。
- 参数符号边界：循环体单次符号化分析，genvar 参与宽度表达式；generate 内
  例化推断出的连接信号同步参数化，声明随 generate 块输出。符号边界无法
  确定迭代数时重复驱动 lint 保持静默。
- generate 内声明网按循环块作用域独立存在，不在模块级展开为迭代数组。
- 纯 SV generate 构造（无 MetaHDL 成员）整体透传，不进入推断；其重复
  驱动由独立的 CST 计数补报：常量循环乘迭代数、if/case 符号分支取最大、
  零次/符号边界跳过，只报告解析为模块级信号的整网左值（循环块局部名与
  genvar 除外），诊断同为 `mhdl::infer.multi-driver`。
- 跨边界名字：generate 内推断名是块局部名，块外引用报
  `mhdl::infer.generate-cross-block-reference`；只有模块级显式声明
  （含数组）可以跨块使用。
- if/case-generate：常量条件选分支；符号条件要求各分支推断类型一致，
  否则报错。

### 5.6 FSM 检查

- 状态图检查：死状态、不可达状态；`relaxedfsm=true` 仅警告，false 报错。
- one-hot 状态宽度 = 状态数；状态名冲突、重复标签报错。
- `goto` 目标必须为已定义状态；`fsm_nc` 不做时序生成但做同样检查。

## 6. 降级与代码生成

### 6.1 模块骨架合成

```
module <modname> (<ports>);
  parameters/localparams;
  declarations;
  items;
endmodule
```

推断端口/声明按确定性排序（对齐 mhdlc 的字母序分组；M1 以旧产物排序为准）。

### 6.2 CST 变换

- `ff` → `always_ff`：默认或 `metahdl clock/reset` 指定的时钟复位；无复位值
  的行不进入复位分支；行序保留。
- `fsm` → one-hot 常量定义（`const logic [N-1:0] STATE`）+ `_cs/_ns` +
  `always_ff`（复位到首个状态）+ `always_comb` unique case(1'b1)；
  `goto` → `_ns` 赋值；default 分支 `_ns = N'hX`；`fsm_nc` 省略时序块。
- 例化规则 → 显式 `.port(net)`；interface 端口按接口实例连接并校验 modport。
- `rawcode` 原样透传；`metahdl` 控制语句消费后不输出；`nonport` 仅生成
  内部声明。
- 未修改子树按原文 trivia 输出；合成/降级节点用统一缩进风格打印，尽量
  携带原注释（leading trivia）。

### 6.3 CST 保真打印

- 基于 slang SyntaxPrinter 与 trivia：未修改节点保留原注释/换行/对齐。
- 合成声明、模块头、降级块使用统一格式；注释在降级块处保留。
- 提供 `metahdl` 用户变量作为 per-module 回退开关（整体重排版）——
  M2 实现，默认关闭。

### 6.4 `-verilog`（Verilog-2001）模式

- M1：复刻 mhdlc 基础构造输出：`logic`→wire/reg、`always_comb/ff`→
  `always @*`/`always @(posedge...)`、case modifier 三选项。
- M2 起：interface/package/struct 端口/union/enum 端口/MDA 端口等
  Verilog-2001 不可表达构造报错（含源位置），不做有损降级；
  Verilog-2001 合法的 generate/genvar 正常输出。

## 7. 诊断与用户控制

- 基于 slang DiagnosticEngine；位置经预处理映射回原 `.mhdl`。
- 自定义诊断族：port/infer/fsm/generate/verilog-unsupported；lint 类警告
  与普通警告分离。
- 用户控制变量（MVAR/EVAR）语义沿用手册：

| 名称 | 作用域 | 类型 | 默认 | 说明 |
|------|--------|------|------|------|
| modname | MVAR | string | 文件名 | 生成模块名 |
| outfile | MVAR | string | 文件名 | 输出文件基名 |
| portchk | MVAR | boolean | false | 端口校验 |
| hierachydepth | MVAR | int | 300 | 最大例化层级 |
| clock | EVAR | string | clock | ff/fsm 默认时钟 |
| reset | EVAR | string | reset_n | ff/fsm 默认复位 |
| relaxedfsm | EVAR | boolean | true | FSM 连通性检查宽松模式 |
| exitonwarning | EVAR | boolean | false | 警告即退出 |
| exitonlintwarning | EVAR | boolean | false | lint 警告即退出 |

- `metahdl message` 输出到 stderr；`metahdl exit` 立即以错误码退出；
  `metahdl parse`：将紧随的 verbatim 文本作为 mhdl 代码解析（M1 报未支持错误，
  M2 实现）。

## 8. 目录布局与构建

```
slang-mhdlc/
├── mhdlc/                     # C++ 编译器工程（新增）
│   ├── CMakeLists.txt         # 独立工程；add_subdirectory(../src/slang)
│   ├── include/mhdlc/
│   ├── src/
│   │   ├── driver.cpp         # CLI、模式分派、退出码
│   │   ├── input_resolver.*   # mb/ib 索引、filelist、include 路径
│   │   ├── module_db.*        # ModuleInterface 表、惰性加载、调度
│   │   ├── frontend/          # 预处理/解析封装（方言、IB header）
│   │   ├── infer/             # net 图、方向、宽度、参数、generate
│   │   ├── lower/             # ff/fsm/例化/声明降级
│   │   ├── emit/              # 骨架合成、SyntaxPrinter、Verilog 降级
│   │   └── diag/
│   └── tests/                 # Catch2 + golden runner + 迁移样例
├── src/slang/                 # vendored，方言 patch 在此
├── vendor/patches/slang/local.patch
├── src/slang-netlist/python/slang_mhdlc_py/   # 分析模式（不改动）
└── src/slang-netlist/pyproject.toml
```

- 构建复用现有离线依赖方式（`FETCHCONTENT_SOURCE_DIR_*` / 已构建 `_deps`）；
  产物 `slang-mhdlc` 单二进制。
- 方言修改纳入 vendor 流程：`scripts/vendor.py snapshot slang` 更新
  `vendor/patches/slang/local.patch`。patch 面清单：
  - 新增文件：方言词法关键字表、pp 指令实现、parser 扩展、mhdl syntax 生成项。
  - 挂接点（最小化）：Lexer 关键字识别、Preprocessor 指令分派、Parser
    成员/语句入口、SyntaxFacts、Parser 选项（方言/IB header）。

## 9. design-analysis-mode 集成

- 入口：`slang-mhdlc design-analysis-mode <原 slang-mhdlc-py 全部参数>`。
- C++ 侧 `execvp` 派发：解释器优先级 `--python PATH` > `SLANG_MHDLC_PYTHON`
  环境变量 > `PATH` 中 `python3`；执行 `python3 -m slang_mhdlc_py <args...>`。
  POSIX 用 exec 直接继承信号与退出码；Windows 用 spawn+等待并透传退出码。
- Python 包未安装时报错并提示安装方式。
- `slang-mhdlc-py` console script 保留为弃用别名（stderr 提示），一个发布
  周期后移除；Python 包内部名不变，现有 shell/server/client 行为与协议不变。

## 10. 测试与验收

| 层 | 内容 | 验收标准 |
|---|------|---------|
| 单测 (Catch2) | pp 指令、宽度规则表、方向规则、连接规则、fsm 图、诊断映射 | 用例全过 |
| Golden | 迁移 mhdlc/test 样例 + 手册示例（pp_arb） | 快照稳定；生成 SV 经 slang parse+elaborate 0 error；端口/参数集合与旧 mhdlc 一致 |
| 特性矩阵 | generate 常量/符号/错误；struct/MDA/interface 推断互连；-verilog 报错矩阵 | 每项正反例 |
| 回归 | design-analysis-mode 原 66 用例；DWC 级 IB 库 header 解析性能 | 不回归；耗时记录 |
| 端到端 | .mhdl → 可 elaborate 的 SV/Verilog | 各里程碑验收 |

语义对比不以文本一致为准（CST 保真带来格式差异），以"可 elaborate + 接口/
结构等价"为准；文本快照以新工具评审通过的输出为准。

## 11. 里程碑

### M0 脚手架

- 目录/CMake、方言开关骨架、CLI + InputResolver、IB header+types 解析、
  ModuleDB、design-analysis dispatch 雏形。
- 验收：`slang-mhdlc -h/--version` 正常；IB 样例提取端口/参数正确；
  `design-analysis-mode --interactive` 可拉起旧 shell。

### M1 兼容 mhdlc

- pp 扩展；方言语法全集；方向/标量宽度/参数推断；降级与 CST 保真输出；
  SV 与 Verilog 输出；依赖调度；portchk；日志。
- 验收：迁移测试集全过；手册示例结构等价；生成 SV elaborate 0 error。

### M2 现代 SV

- mhdl 全量 slang 语法；generate（常量+符号）；struct/MDA/interface 推断与
  自动互连；局部变量作用域；-verilog 不兼容报错。
- 验收：特性矩阵全过；IB 大型库 header 解析基线达标。

M2 类型化连接与参数规则（2026-12-12 补充）：

- **struct/union/enum 端口**：与端口相连的网必须使用同一种类型定义（保留
  package 限定名或等价 import），不得退化为同宽的 `logic` 向量。类型宽度由
  typedef 解析；类型带参数时宽度保持符号化，不得按实例值折叠丢失参数。
- **interface 端口**：连接必须是同一 interface 类型的实例，并校验 modport；
  `.mhdl` 支持 interface 实例声明。类型不匹配、modport 不匹配或未连接时报错
  （M2 窄规则，不做猜测性互连）。interface 数组实例的维度只来自模块端口的
  unpacked 维度（`.mhdl` 无显式数组语法）：代入实例参数覆盖后必须折叠为
  常量 range，否则报 `mhdl::infer.interface-array-unresolved`；同一实例的
  标量/数组混用或不同维冲突同样报错。
- **参数传递**：模块例化与 interface 实例的参数覆盖都要输出到生成的 SV；
  影响 struct/interface 定义宽度的参数随实例传递并保持参数化。
- **package 依赖**：struct/参数/类型定义位于 package 时，生成的 SV 必须
  `import` 对应 package（去重、位于使用之前），或使用等价的限定名；
  `-verilog` 模式下 package 相关类型报 `mhdl::verilog-unsupported`。
- **验收**：DWC `dllp_struct`（33 bit，`pex16_cx_pl_pkg`）与 Ordrb interface
  用例在无需手工向量、无需名称透传的情况下完成类型化推断并 elaborate；
  类型/modport/参数不一致的负例必须报错并带源位置。

M2 实现边界（2026-12-12 实测补充，M2-A 不做）：

- 类型名只从已解析 IP 模块/package 的 IB 元数据解析；`.mhdl` 文件内
  `typedef` 声明不进入类型表，以其声明网报 `mhdl::infer.unknown-type`。
- 只有 interface 声明、没有模块的文件（或文件名 stem 与 interface 名不一致）
  无法按名解析，报 `mhdl::driver.missing-module`；DWC 的 interface 定义经
  引用模块的 include 链进入类型表。
- typed 内部网按 variable 输出（`frame_s bus;`）；把它接到实例 `inout` 端口
  会在 elaboration 报 `InOutVarPortConn`。显式 typed `inout` 顶部端口输出为
  `inout wire <type>`，可正常 elaborate。M2-A 不做 net/variable 区分。

### M3 整合与发布

- design-analysis-mode 正式命名与别名弃用流程、文档更新（metahdl_doc.org）、
  打包安装、全量回归与性能基线。
- 验收：两种模式在同一二进制可用；文档一致；回归全绿。

## 12. 风险与缓解

| 风险 | 缓解 |
|------|------|
| vendor patch 面大、slang 升级冲突 | 行为全部由方言开关门控；修改集中新文件；patch 面清单 + 方言回归 |
| 混合推断不动点振荡/发散 | 宽度格单调、迭代上限、冲突确定性诊断 |
| CST 保真打印合成节点排版差/注释重复 | 保留注释 trivia、快照测试、per-module 回退重排版开关 |
| 符号化 generate 复杂 | 明确受限模式，超界报错；后续扩展 |
| interface 互连语义歧义 | M2 窄规则；未覆盖形态报错 |
| 大型 IP 库解析性能 | token 级跳体、惰性加载、接口缓存、DWC 基线 |
| 与旧 mhdlc 行为漂移 | 迁移测试集 + golden；已知差异清单 |

## 13. 已知差异与约束

- 文本输出不保证与旧 mhdlc 一致（CST 保真打印）；语义与接口等价。
- IB 文件 module 体不解析：端口宽度依赖 module 体内 localparam 的写法需能
  在 header/non-ANSI 端口声明区求出；否则报错提示。
- interface 端口必须显式声明接口类型；不支持从使用方式反推接口类型。
- struct 未声明时按唯一 typedef 匹配；MDA 未声明时按可归一索引推断维数。
- `include` 搜索顺序：M1 为“include 所在文件目录 → `-I`（命令行顺序）→
  `-mb` 根及递归子目录（排序）→ 每个 `-ib` 根及递归子目录（排序）→
  `METAHDL_SEARCH_PATH`（空白分隔，非法目录警告并跳过）”，去重后同时用于
  `.mhdl` 预处理器与 IB 解析。与旧 mhdlc 有两处有意的优先级差异：
  (1) 旧工具对 `.mhdl` include 先搜索 `-mb` 子目录、对其他 include 先搜索
  `-ib` 子目录，之后才搜索 `-I`/环境变量；M1 统一把 `-I` 放在 mb/ib 子目录
  之前。(2) 旧工具还会搜索输出镜像目录，M1 不表示这些目录。此外旧工具对
  `.mhdl` 与其他 include 使用不同列表且非法环境变量项直接退出；M1 用统一
  列表（也包含 `-mb`/`-ib` 根目录本身）并警告跳过非法项。

## 14. 附录：mhdlc 语法与能力清单

### 14.1 代码块

1. 组合逻辑：`assign`、`always_comb`（不接受 `always @*`/`always @(...)`）。
2. 时序逻辑：`always_ff @(...)`、`ff-endff`。
3. 例化：默认同名/前缀/后缀/正则/显式连接。
4. FSM：`fsm/fsm_nc-endfsm`，符号状态 + goto。

### 14.2 声明与推断

- 可选声明：`input/output/nonport`、`reg/logic/wire [packed] name [unpacked]`、
  2D packed/unpacked 数组。
- 参数：`parameter` 声明 + 例化覆盖 + 参数追踪。
- 端口推断：源-汇规则；portchk 校验。

### 14.3 预处理指令

见 4.2；兼容 vpp 指令集：`` `ifdef `ifndef `if `else `endif `for `endfor
`while `endwhile `switch `case `default `breaksw `endswitch `let `define
`undef `include ``。

### 14.4 用户控制

见第 7 节表格；`metahdl message/exit`。
