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
