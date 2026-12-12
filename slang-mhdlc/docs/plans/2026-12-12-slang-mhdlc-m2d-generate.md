# M2-D: Generate Support Implementation Plan

> **For agentic workers:** 按 A1 → A2 → A3 → B → C 顺序执行；每个 commit 都必须
> `ctest` 全绿。测试树 git-ignored，只提交产品代码/文档。

**Goal:** 支持 MetaHDL 在 generate 构造内的声明、实例、ff/fsm，并覆盖常量
for/if/case 与参数符号边界。

**Architecture:** `ModuleIR` 增加 generate 树和成员保序表；每个常量迭代或
符号迭代建立独立 `Scope`，局部跑现有推断管线，宽度/名字仍保持源码符号。
lowering 在原 generate 成员位置合成输出，用 token 级 genvar 替换打印 CST，
保留注释、trivia、`-CL` 行锚。纯 SV generate 继续原样输出。

**Spec:** `docs/specs/2026-12-11-slang-mhdlc-rewrite-design.md` §5.5、§11 M2

## 现状

- `ModuleIR` 只记录 `GenerateIR { GenerateRegionSyntax* }`；
- `GenerateRegion` 内成员被摊平进 `ir.decls/blocks/instances`，裸
  `if/case/for` generate 没有递归；
- `collectGenerateDiagnostics()` 对 generate 内 `ff/fsm/nonport/instance`
  一律报 `mhdl::infer.generate-unsupported`；
- lowering 将 GenerateRegion 原样打印，纯 SV generate 的推断边仍来自摊平
  成员。

## 设计模型

1. **树而非摊平改名**：新增 `GenerateNodeIR`/`GenerateBranchIR`/
   `GenerateScopeIR`/`GenerateMemberIR`，镜像 CST 顺序；`ModuleIR` 增加
   `generateNodes` 与 `body` 成员顺序表。
2. **active vs pass-through**：
   - 子树含 MetaHDL `ff/fsm/fsm_nc/nonport` 或 MetaHDL/`moda` instance：
     active，进入局部推断/lowering；
   - 其他（assign/always/initial/final/普通声明/genvar/层次实例/rawcode）：
     pass-through，沿用现有 CST 原样输出与网图摊平；这些声明标记
     `DeclIR::inGenerate`，不再作为模块端口或模块级声明重复发射。
3. **每迭代独立 Scope**：常量循环每个值、符号循环单个符号实例各建一个
   `Scope`（parent=module scope），注册 genvar/localparam 与局部声明；
   局部跑 `resolveInstances`、声明宽度、`NetGraph`、宽度定点。局部名在推断
   期间不改名；改名只在输出阶段做。
4. **名字替换**：`GenerateSubst` 只替换标识符 token：
   - 独立 genvar token → 十进制值；
   - 标识符中 `_<genvar>` 段（边界为 `_` 或结尾）→ `_<value>`，嵌套循环可
     组合 `q_i_j` → `q_0_1`；
   - 符号循环不改名；
   - 常量循环里局部名没有 genvar 段是 error
     `mhdl::infer.generate-name-not-parameterized`，不做隐式下标。
5. **输出**：active generate 在原成员槽位合成；pass-through 仍走 verbatim。
   替换通过打印原 CST 的 token hook 完成（`lower_verilog.cpp` 的
   `appendToken`/新 `dialectTextSubst`），不重新解析整模块。`-CL` 锚点：
   construct 首 token + 每个合成成员/迭代的源行（重复迭代允许同一行）。
6. **符号 if/case**：输出整个构造和两个分支；共享名字的推断类型/宽必须
   一致，否则报 `mhdl::infer.generate-branch-mismatch`。常量 if/case 只
   发射选中分支（未选分支的注释被丢弃，文档记录）。

## 数据结构（建议签名）

```cpp
enum class GenerateKind { Region, Loop, If, Case };

struct GenerateMemberIR {
  enum class Kind { Verbatim, Nested, Decl, Block, Instance, Parameter, Subroutine };
  Kind kind;
  const slang::syntax::MemberSyntax* syntax;
  size_t index;
};

struct GenerateScopeIR {
  const slang::syntax::MemberSyntax* block;
  std::vector<DeclIR> decls;
  std::vector<BlockIR> blocks;
  std::vector<InstanceIR> instances;
  std::vector<ParamIR> params;
  std::vector<SubroutineIR> subroutines;
  std::vector<ControlIR> controls;
  std::vector<GenerateMemberIR> members;
};

struct GenerateBranchIR {
  const slang::syntax::SyntaxNode* body;
  const slang::syntax::CaseItemSyntax* item;  // case only
  GenerateScopeIR scope;
};

struct GenerateNodeIR {
  GenerateKind kind;
  const slang::syntax::MemberSyntax* syntax;
  std::string genvarName;
  const slang::syntax::ExpressionSyntax *initExpr, *stopExpr, *stepExpr, *condition;
  std::vector<GenerateBranchIR> branches;
  bool containsMetaHDL = false;
  size_t order = 0;
};
```

`ModuleIR`：`std::vector<std::unique_ptr<GenerateNodeIR>> generateNodes;`
`std::vector<GenerateMemberIR> body;`，`DeclIR::inGenerate`。

新增 `mhdlc/include/mhdlc/infer/generate.hh`：

```cpp
class GenerateSubst {
public:
  std::string mapIdentifier(std::string_view) const;
  std::string mapNetName(std::string_view) const;
  bool owns(std::string_view) const;
};

struct GeneratePlan {
  enum class Mode { ConstLoop, SymLoop, SelectedIf, SelectedCase, SymIf, SymCase };
  Mode mode;
  std::vector<int64_t> values;
  size_t branch = 0;
};

GeneratePlan planGenerate(const GenerateNodeIR&, const Scope&,
                          std::vector<Diagnostic>&);
InferredGenerate inferGenerate(const GenerateNodeIR&, const GeneratePlan&,
                               const ModuleIR&, const ParamEnv&, const ModuleDB&,
                               NetGraph& moduleGraph,
                               std::vector<WidthConstraint>& moduleConstraints,
                               std::vector<Diagnostic>&);
```

`InferredSignal/InferredInstance/FsmInfo` 增加 `const GenerateNodeIR* scope`
与 `int64_t iteration`；`InferredModule::generates` 存扁平结果。
`WidthConstraint` 增加 `const Scope* scope`。

## 任务拆分

### Task A1：generate 树与 pass-through 保真

**Files:** `infer/ir.hh`, `infer/ir.cpp`, 相关 tests/golden。

- 建树、成员保序、active/pass-through 分类；pass-through 声明标
  `inGenerate`，不再作为模块端口/模块声明发射。
- `collectGenerateDiagnostics` 改为树遍历；active 构造仍报
  `generate-unsupported`，pass-through 不受影响。
- 测试：现有 `infer_ir_test` 的 generate 负例更新；`golden/sv_mix.mhdl`
  字节不变；无重复 pass-through 声明。
- 验收：完整 ctest；sv_mix golden 逐字节一致。

### Task A2：常量 for 的局部推断

**Files:** `infer/generate.hh`, `infer/generate.cpp`, `infer/infer.cpp`,
`infer/net_graph.cpp`, 新 `tests/slang-mhdlc/infer_generate_test.cpp`。

- 常量边界求值（参数/常量），生成迭代值；每迭代建 Scope，注册 genvar；
  局部声明/实例/ff/fsm 走现有管线。
- 外层网图：局部驱动/负载合并到模块 NetGraph；外层目标赋值转成模块
  WidthConstraint，RHS 在迭代 scope 求宽。
- 上限沿用 slang `maxGenerateSteps` 或等价 cap，超限报错。
- 测试：`nonport [k:0] w_k` 每迭代宽度 1..N；`q_i_j` 嵌套；实例 `u_k`；
  信号依赖边界负例；无 genvar 的局部名负例；零次循环；超限负例。
- 验收：targeted + full ctest。

### Task A3：常量 for 的 lowering

**Files:** `lower/lower_generate.cpp`（新）, `lower/lower.cpp`,
`lower/lower_internal.hh`, `lower/lower_verilog.cpp`, 新
`tests/slang-mhdlc/lower_generate_test.cpp`, goldens。

- 原位置合成 generate chunk；token 级 genvar 替换打印 CST；
  `appendInstanceBlock` 增加缩进参数；局部声明在块内，不能进入模块声明区。
- FSM 状态加 `<fsm>_` 前缀避免跨迭代冲突；active generate 内的 interface
  instance 暂不支持（明确诊断）。
- `-CL` 锚点与注释保真；`-verilog` 路径跳过 active CST，校验 lowered form。
- 测试：每迭代 `always_ff` 位于正确位置；`u_3` 连接名；注释/`-CL`；
  无模块级重复声明；`-verilog` 输出。
- 验收：新增 `generate_const`/`generate_passthrough` golden 通过 elaborate；
  完整 ctest。

### Task B：常量 if/case

- `planGenerate` 选择分支；lowering 只发射选中分支；无匹配 case 报错。
- 测试：`if (1)/if (0)`、case 命中/default/无匹配；pass-through golden
  不变。

### Task C：符号循环与符号 if/case

- 参数边界循环单次符号展开，genvar 以 `WidthExpr::symbol` 参与宽度；
  局部声明用符号范围；符号 if/case 两分支都发射，共享名字类型/宽必须
  一致，否则 `mhdl::infer.generate-branch-mismatch`。
- 跨块引用 `mhdl::infer.generate-cross-block-reference`；active generate
  内 rawcode/metahdl control/port decl/interface instance 报明确 unsupported。
- 测试：parameter-bound loop 单次；符号 if 分支 [3:0] vs [7:0] 负例；
  顶层 `assign o = q_k` 跨块负例；symbolic golden 在两个参数值下 elaborate；
  `-verilog` parse。
- 验收：完整 ctest；real/top manifest 更新前确认无 ok 回退。

## 风险

- 不要重构 `inferModule` 时破坏 M1：A1 必须是 parity-only commit，用
  sv_mix 字节比较兜底。
- pass-through 声明去重会改变 generate region 中声明只存在于语料的情况；
  manifest 逐条 review。
- 常量循环未参数化局部名直接报错，不做隐式下标；避免跨块语义歧义。
- 重复迭代的注释/`-CL` 行会重复，确定性且便于 grep，文档记录。
