# M2 剩余任务路线图

> **For agentic workers:** 每个 R 任务执行前，把本节扩写成独立 task brief，再交由
> `@dev-executor` 逐任务实现；每个任务以完整 `ctest` 全绿为结束条件。
> 已写好的第一个增量计划见
> `docs/plans/2026-12-12-slang-mhdlc-m2b-unpacked-dimensions.md`。

**Spec:** `docs/specs/2026-12-11-slang-mhdlc-rewrite-design.md`（§5.5、§7、§11 M2）

**当前基线（2026-12-12，commit `da83a9a`）**

- `ctest --test-dir mhdlc/build --output-on-failure`：32/32 通过。
- real-mhdl：75 文件，26 ok / 49 error；主要阻塞为 missing-module (23)、
  UnknownDirective (13)、ib-parse-error (7)。
- top-integration 95P：50 文件，27 ok / 23 error；主要阻塞为
  ExpectedIdentifier (8)、unused-signal (6)、unknown-port (3)、ExpectedToken (3)、
  UnknownDirective (2)、ib-parse-error (1)。
- M2-A（类型化连接/package/interface）、M2-B（多维 packed MDA、增量形状校验、
  backtick 变量与 legacy `foreach`）已完成。

## 全局约束

- 不改变 M1 纯向量、`-CL`、CST 保真输出和既有诊断的字节级行为；每个任务结束
  必须跑完整 `ctest`。
- 不修改外部 DWC/design 源树；真实语料基线通过测试目录内 runner 的
  `--update` 刷新，更新前逐条确认不是 ok 回退。
- `tests/` 树 git-ignored，只提交产品代码和文档。
- `-verilog` 对无法无损表示的构造继续 fail-closed，诊断带源位置和稳定 code。
- 生成物确定：不得含绝对路径、输出路径或临时目录。

## 任务总览

| 任务 | 内容 | 依赖 | 主要验收 |
|---|---|---|---|
| R1 | unpacked/declarator 维度的推断与输出 | 无 | `logic [7:0] mem [3:0]` 不再报 m2-unsupported，内部网/数据端口/typed 网保留维度，real-mhdl `pcie_reg_slice` 推进 |
| R2 | IB 仅头解析、interface-only 源与源解析健壮性 | R1 | module body 不可解析时 header/端口仍可用；只有 interface 的文件可按 interface 名解析；real/top 的 ib-parse-error 减少 |
| R3 | generate 常量展开与参数符号边界 | R1、R2 | 常量 for/if/case 完全展开；符号边界单次展开；generate 内 MetaHDL 构造可推断并输出；正反例通过 |
| R4 | 类型/表达式推断收口 | R1、R2 | struct 成员/package/cast/aggregate 宽度、named type packed selector、inline struct 多维、interface 多维数组、typed net/variable 均有正反例 |
| R5 | `metahdl parse` 与剩余方言缺口 | R3 | parse 语句实现；95P 的 `::::` 名字、连接表达式中的嵌套 `for/if`、bare connection item 等阻断项消除或精确定位 |
| R6 | IB 大库性能基线与 M2 特性矩阵 | R1–R5 | IB header 解析有可重复基线/阈值；generate、struct/MDA/interface、`-verilog` 报错矩阵全部有自动化用例 |

---

## R1：Unpacked / declarator 维度

已细化为 `2026-12-12-slang-mhdlc-m2b-unpacked-dimensions.md`，按其中 Task 1–3
执行。补充验收：

- `declarationWidth` 不再因 `declarator->dimensions` 提前返回 unknown；
  `mhdl::infer.m2-unsupported` 仅对真正无法表示的形态保留。
- `DeclIR`/`InferredSignal` 记录 bracket-inclusive 维度文本，内部声明、数据端口、
  typed 端口按源顺序输出（`frame_s buf [N:0];`）。
- `.mhdl` 显式声明与 IB 数据端口两条路径使用同一维度约定，避免接口/数据端口
  再次分叉。
- golden 增加源码级用例；real-mhdl 的 `pcie_reg_slice.mhdl` 从标量网推进；
  DWC 942 端口快照不变。

## R2：IB 仅头解析与 interface-only 源

**问题**

- `parseIbInterfaces` 解析完整 `.sv` 文件，module body 中 slang 不接受的宏/语法
  会让整份 IB 以 `ib-parse-error` 失败（real 的 `*_ram_parity_check.sv`、top 的
  `cmn_ppu.mhdl` 都是这个模式）。
- ModuleDB 只按“文件含 module”建立索引；只有 `interface` 声明、没有 module 的
  独立源无法按 interface 名加载，报 `mhdl::driver.missing-module`。
- 只应从 header、package、typedef、interface 声明建符号；module/interface body
  不参与端口/类型抽取。

**改动**

- Modify: `mhdlc/src/ib_parser.cpp`（header/类型区解析与 body 诊断隔离）
- Modify: `mhdlc/src/module_db.cpp`、`mhdlc/include/mhdlc/module_db.hh`
  （interface-only 条目与按 interface 名的查找）
- Modify: `mhdlc/src/input_resolver.cpp` / `driver.cpp`（需要时把 interface 名加入
  依赖解析候选）
- Test: `../tests/slang-mhdlc/ib_parser_test.cpp`、`module_db_test.cpp`、
  `e2e_compile_test.cpp`；fixture：合法 header + 不可解析 body；interface-only
  `.sv`

**实现要点**

- 对 `SyntaxTree` 的 parse diagnostics 按源区间过滤：module header（`module` 到
  端口表/`;`）、package 成员、typedef、interface 声明区的错误仍致命；module body
  或 interface body 的非 modport 区错误降级为 warning 或忽略。
- `buildInterface` 只读取 header/端口声明；不得依赖 body 成员。interface 的
  modport 仍需解析 interface 声明区，保持现状。
- interface-only 文件按其中声明的 interface 名注册；同一名字有多个不同定义时
  保持“歧义即查找失败”的现有规则。
- 不新增 permissive fallback：header 缺端口/缺关键字时仍报 `ib-parse-error`。

**验收**

- 新增 fixture 的 body 含 slang 不支持的 token，但 header 端口/参数、package
  typedef、interface modport 全部正确解析。
- interface-only fixture 能在 `.mhdl` 中声明实例并完成同类型 + modport 校验，
  生成的 SV 可 elaborate。
- real-mhdl 中 `pcie_x*_ram_parity_check` 的 IB 错误消失或推进到真实 MHDL 层；
  top-integration 的 `cmn_ppu.mhdl` ib-parse-error 消除/推进。manifest 更新前
  确认没有原本 ok 的文件回退。
- 完整 `ctest` 全绿。

## R3：generate 常量展开与符号边界

**问题**

M1 只把 generate 区域原样输出，`GenerateIR` 只有 region 语法指针；generate 内的
`ff`/`fsm`/`metahdl`/`nonport`/MetaHDL instance 统一报
`mhdl::infer.generate-unsupported`。spec §5.5 要求的常量展开、符号循环单次分析、
分支类型一致性都还没有实现。

**改动**

- Modify: `mhdlc/include/mhdlc/infer/ir.hh`、`src/infer/ir.cpp`
  （`GenerateIR` 记录 loop/if/case、genvar、边界表达式与嵌套成员）
- Modify: `mhdlc/src/infer/infer.cpp`、`net_graph.cpp`、`params.cpp`
  （genvar 环境、迭代体推断、跨边界名字）
- Modify: `mhdlc/src/lower/lower.cpp`、`lower_inst.cpp`、`decl_emit.cpp`
  （生成声明/实例放入对应 generate 块，常量分支裁剪）
- Test: 新增 `../tests/slang-mhdlc/infer_generate_test.cpp`、
  `lower_generate_test.cpp`；golden `generate_const` / `generate_symbolic` /
  `generate_error`；DWC/top 语料回归

**实现要点**

- for-generate：边界与步进必须折叠为常量或 Parameter/Localparam；常量边界逐
  迭代展开，genvar 替换为整数；参数符号边界只分析一次，genvar 以符号参与宽度
  和名字。非参数符号边界报稳定诊断（沿用/新增 `mhdl::infer.generate-unsupported`
  或专门 code）。
- if/case-generate：常量条件选一个分支；符号条件要求各分支推断出的连接类型/
  宽度一致，否则报错。
- generate 内声明的网按迭代独立推断；迭代名带 genvar 替换后的后缀，跨块引用只
  允许模块级显式数组或推断出的模块级数组。
- 纯 SV generate（assign/always/层次例化）保持原样输出；MetaHDL 构造不再一律
  报 unsupported。
- maxGenerateSteps/深度上限沿用 slang 兜底，超限报错而不是截断。

**验收**

- 正例：常量 for 生成 N 组实例/网，每组宽度独立；符号 for 单次生成，genvar 出现
  在名字和宽度表达式中；常量 if/case 只输出选中分支。
- 负例：非参数边界、符号分支类型不一致、generate 内跨块非法引用均报错并带位置。
- 生成 SV 对 DWC/95P 语料 parse/elaborate 通过；完整 `ctest` 全绿。

## R4：类型与表达式推断收口

按三个可独立提交的增量执行。

### R4a：struct 布局、scoped/member/cast/aggregate 宽度

- 扩展 IB 类型元数据：除总宽度外记录 packed struct/union 成员名、成员宽度和
  enum 基类型，供 `bus.field`、`pkg::TYPE` 成员访问查询；同一类型多次定义仍按
  现有去重/歧义规则处理。
- `width.cpp`：实现 `ScopedName` 的 package 常量/类型引用、`MemberAccessExpression`
  的成员宽度、`CastExpression`/`SignedCastExpression` 的宽度、assignment pattern
  的宽度（上下文可折叠时取目标类型，否则按元素宽度和）。
- 无法确定成员布局时仍报明确 `mhdl::infer.m2-unsupported`（消息改为具体构造），
  不得猜测同宽 logic。
- Test: `infer_width_test.cpp`、`infer_oracle_test.cpp`、`lower_skeleton_test.cpp`；
  正反例覆盖 package 常量、嵌套 struct 成员、cast、`'{...}` 聚合。

### R4b：named type packed selector、inline struct 多维、interface 多维数组

- `width.cpp`/`infer.cpp`：`namedSelectorCount` 目前只用于判断“有 selector 即
  不支持”；改为把 `type_t [3:0]`、`type_t [N-1:0][M-1:0]` 的 selector 维度与
  基础类型宽度相乘，并在 lowering 保留 selector 原文（不重复输出类型宽度）。
- inline struct/union/enum 的多维 packed 声明：`typeWidth` 去掉
  `m2-unsupported`，按维度乘积计算总宽；unpacked 成员按 R1 的维度规则保留。
- interface 数组：端口上的多个 unpacked range 逐维折叠，生成
  `if_inst [A-1:0][B-1:0]();`；任一维不可折叠、标量/数组混用、不同维冲突都报
  `mhdl::infer.interface-array-unresolved`。`.mhdl` 自定义数组语法不在本任务。
- Test: `infer_width_test.cpp`、`infer_direction_test.cpp`、`lower_inst_test.cpp`、
  golden；正例均需 elaborate。

### R4c：局部 `.mhdl` typedef 与 typed net/variable

- 局部 typedef：在 `ModuleIR`/`Scope` 建文件内类型表，支持 module body 内
  `typedef struct/union/enum ...;` 及别名；同名与 IB 类型冲突时按显式局部定义
  优先，未知/递归/自引用报 `mhdl::infer.unknown-type` 或专门诊断。
- typed net/variable：`DeclIR`/`InferredSignal` 记录声明种类；内部 typed 网接到
  实例 `inout` 或连续赋值时输出 `wire <type>`（而不是 variable），纯过程赋值保持
  variable。显式 `input/output/inout` 端口语义不变。
- Test: `ib_parser_test.cpp`/`infer_direction_test.cpp`/`lower_skeleton_test.cpp`；
  正例必须对生成 SV 做完整 elaborate（覆盖 `InOutVarPortConn`）。
- `-verilog`：局部 typedef/typed net 仍走现有 `mhdl::verilog-unsupported`，
  unpacked 数组不额外拒绝。

## R5：`metahdl parse` 与剩余方言缺口

**改动**

- `src/slang/scripts/syntax.txt`、`Parser_metahdl.cpp`、`Parser_members.cpp`：
  `metahdl parse` 已识别为 `MetaHDLParseStatement`，M2 将其 verbatim 文本作为
  MHDL 代码解析并注入当前模块（不执行外部命令）；解析失败带源位置。
- `mhdlc/src/infer/ir.cpp`/`infer.cpp`/`lower.cpp`：不再报
  `MetaHDLParseNotSupported`，把解析结果按普通成员参与推断/输出。
- 方言缺口逐项定位（以 top-integration 当前 manifest 为准）：
  - `n2core_136*.mhdl` 的 `::::` 多冒号层次名；
  - `gic_ss.mhdl`/`naqu.mhdl` 中连接表达式内的嵌套 `for`/`if`/`endfor`；
  - `ace_to_native_if.mhdl` 的 bare connection-list item（若仍失败）；
  - `cmn_ppu.mhdl` 的 IB 错误先由 R2 处理，剩余 MHDL 阻塞单独定位。
- 每项先补最小 parser/预处理用例，再改产品代码；不得用“跳过 token”掩盖错误。

**验收**

- `metahdl parse` 正例生成与直接书写等价的 SV；嵌套/畸形 parse 文本报错。
- top-integration 中对应文件的 ExpectedIdentifier/ExpectedToken 消除或推进到
  unrelated 的真实推断/缺模块问题；manifest 更新前确认无 ok 回退。
- 完整 `ctest` 全绿。

## R6：IB 大库性能基线与 M2 特性矩阵

- 用 DWC/PCIe/95P 的 IB 根目录建立可重复的 header 解析基准：记录文件数、module/
  interface/typedef 数、wall time、峰值 RSS；在 `dwc` 或新增 runner 中断言上限
  （相对基线留 2–3 倍余量，避免机器波动）。
- 把 spec §7 的特性矩阵落为自动化用例：
  - generate：常量/符号/错误；
  - struct/MDA/interface：正例推断互连与负例诊断；
  - `-verilog`：typed/interface/package/cast/aggregate 的 fail-closed 矩阵。
- 将 regex connrule 性能 TODO（workbook 编译器节）纳入同一基准或独立 case，
  统计规则数 × 连接数，设置可重复阈值。
- 验收：完整 `ctest` 全绿；基准输出记录在 workbook；M2 验收条件逐项可追溯到
  测试用例。

## 执行顺序

1. R1（已细化，立即执行）
2. R2
3. R3
4. R4a → R4b → R4c
5. R5
6. R6
