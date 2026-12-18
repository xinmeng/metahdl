# AGENTS.md

本 worktree（`slang_mhdlc` 分支，基于 slang 的 MetaHDL 编译器）的开发规则。
目录结构与构建方式见 `mhdlc/README.md`、`build/README.md`；开发记录在
`docs/workbook.org`；上级目录的 `AGENTS.md` 仍适用。

## 强制规则：commit 前更新用户手册

**功能更新后、commit 之前，必须更新用户手册。** 功能更新包括：新增特性、
新增命令行选项、命令语义变化、用户可见的行为或诊断变化。未同步更新用户
手册的功能变更不得提交。

- 手册源文件：`docs/user_manual/org/metahdl_doc.org`
- 构建：在 `docs/user_manual/org` 下 `make metahdl_doc.pdf`（org → tex →
  xelatex），并把产物同步到 `docs/user_manual/metahdl_doc.pdf`，三份文件
  （org、tex、pdf）一并提交。
- 对照检查点（按改动性质选择）：
  - 新选项/新用法 → Compiler Usage 一章的选项表与说明；
  - 语法/语义变化 → Syntax 章对应小节；
  - 退化或不再支持的行为 → Known Limitations。
- 同时在 `docs/workbook.org` 追加开发记录（改了什么、如何验证、PDF 页数）。

提示：本机 Emacs 导出需要 TTY，无 TTY 会话用
`python3 -c 'import pty,sys; sys.exit(pty.spawn(["make","metahdl_doc.pdf"]))'`
在 `docs/user_manual/org` 下执行。

## 强制规则：定向测试、问题跟踪与执行分工

1. **功能开发必须补齐定向测试并纳入回归。** 每项新功能/行为变更必须增加
   对应的定向测试用例，并按语法尽可能生成 3–5 个变体用例覆盖不同语法
   形态与边界组合，全部纳入现有回归 runner 与 `ctest`（`tests/` 下对应
   测试目录及其 `CMakeLists.txt` 的 `add_test`），不得跳过。生成的
   SystemVerilog 必须通过 Verilator gate（复用
   `tests/slang-mhdlc/scripts/verilator_lint.sh` 的 `verilator --lint-only --sv`
   检查），未通过者不得提交。代码必须交由独立于实现者的 `@dev-executor`
   Agent 完成 Review，Review 意见未处理完不得提交，不得跳过或由实现者
   自行替代。
2. **问题必须先记录待办，再排计划实施，完成后更新状态。** 开发过程中
   遇到的问题必须先记录到 `docs/workbook.org` 的待办，然后排定计划再
   实施；实施完成后必须回写并更新该待办的状态（完成、搁置及原因等），
   不得只做不记或只记不更新。
3. **开发执行、测试生成与过程管理分工。**
   - **后台开发、Code Review 与 Bug 分析：** 功能实现、缺陷根因分析和代码
     Review 必须派 `@dev-executor` 在后台执行；实现者与 Reviewer 使用不同
     的 `@dev-executor` 实例，保证 Review 独立。
   - **后台测试生成：** 定向测试、3–5 个变体用例及 fixtures 的编写与接入，
     必须派 `@tests-generator` 在后台执行；生成结果仍需实际运行验证、纳入
     runner/`ctest`，并通过 Verilator gate。
   - **主会话职责：** 主会话只负责管理 sub-agent（任务拆解、上下文传递、
     后台调度、进度与状态收集、验收汇总），不直接承担开发、Review、Bug
     分析或测试生成。
4. **每个功能开发必须先创建 superpowers 计划再实施。** 每项功能开发先
   使用 superpowers 的计划类 SKILL（如 `superpowers:writing-plans`；
   需求或设计不明确时先用 `superpowers:brainstorming`）产出开发与测试
   计划，明确改动范围、定向测试变体、验证步骤与验收标准；随后按计划
   执行开发、测试与验收，并在实施过程中跟踪、更新计划状态，不得跳过
   计划直接开发。
