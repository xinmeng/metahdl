#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/infer/infer.hh"
#include "mhdlc/lower/lower.hh"
#include "slang/syntax/AllSyntax.h"

namespace slang {
class SourceManager;
} // namespace slang

namespace mhdlc::lower {

/// Output language. W4a-W4b1 implemented the SystemVerilog dialect; W4b2 adds
/// Verilog-2001. The emitter is shared: every dialect difference is selected
/// from this value so the SV output stays byte-identical.
enum class Dialect { SystemVerilog, Verilog2001 };

/// Emission settings shared by the whole emitter. @c options must outlive the
/// emission (it carries the case-modifier policy).
struct EmitContext {
  Dialect dialect = Dialect::SystemVerilog;
  const Options& options;
  /// Optional source manager for opt-in `-CL` `line directives.
  /// `Options::noLineDirective` (`-L`) overrides and suppresses them.
  const slang::SourceManager* sourceManager = nullptr;

  bool verilog() const { return dialect == Dialect::Verilog2001; }
  CaseModifier caseModifier() const { return options.caseModifier; }
};

/// One synthesized declaration line. Declarations are emitted sorted by
/// @c sortKey, which mirrors mhdlc's alphabetical symbol table.
struct DeclEntry {
  std::string sortKey;
  std::string text;
};

/// Ports in mhdlc order: one global alphabetical list by name. Both the module
/// header and the port declaration section use it, because legacy mhdlc keeps
/// ports in a std::map (spec §6.1: M1 follows the legacy output order).
std::vector<const infer::InferredPort*> orderedPorts(const infer::InferredModule& inferred);

/// Appends @a indent spaces followed by @a text and a newline.
void appendLine(std::string& out, int indent, std::string_view text);

/// Appends an empty line.
void appendBlankLine(std::string& out);

/// Re-emits @a text at @a indent: the common leading indentation of the
/// non-empty lines is removed, relative indentation is preserved, trailing
/// whitespace is stripped and leading/trailing empty lines are dropped.
void appendReindented(std::string& out, int indent, std::string_view text);

/// Prints an expression using the original token text and spacing, with
/// leading/trailing whitespace trimmed. Token-internal whitespace (including
/// based-literal adjacency such as `1'b0`) is preserved exactly. Leading trivia
/// of the expression (comments and newlines that belong to the surrounding
/// construct) is excluded so it is never duplicated into a synthesized line.
std::string expressionText(const slang::syntax::ExpressionSyntax& expr);

/// Prints a syntax node with its tokens and trivia. No SourceManager is
/// available to the lowering entry point, so tokens are printed with their
/// raw text (the same result as SyntaxPrinter without a SourceManager).
std::string syntaxText(const slang::syntax::SyntaxNode& node);

/// Prints @a node for @a ctx.dialect, preserving trivia.
///
/// SystemVerilog delegates to `syntaxText` (the W4a-W4b1 byte-identical path).
/// Verilog-2001 prints the same tokens with the SV-only constructs translated:
/// `always_comb`/`always_latch` -> `always @*`, `always_ff` -> `always`, local
/// `logic` -> `reg` (dropped for function return types and non-ANSI subroutine
/// port headers) and `unique`/`priority` case modifiers per the case-modifier
/// policy.
std::string dialectText(const slang::syntax::SyntaxNode& node, const EmitContext& ctx);

/// Like dialectText, but replaces every `goto T;` with `<nsName> = T;`
/// (Task 29 FSM lowering). Used for FSM prologue statements and state bodies.
std::string dialectTextWithGoto(const slang::syntax::SyntaxNode& node,
                                std::string_view nsName, const EmitContext& ctx);

/// Applies the case-modifier policy to one `unique`/`priority` modifier:
/// Propagate keeps it, Eliminate drops it. Returns the modifier phrase without
/// a trailing space (empty for Eliminate); callers add the separation from the
/// following `case` keyword. Macro mode has no one-line phrase: it wraps the
/// whole case header in the legacy `` `ifdef USE_UNIQUE `` block, see
/// macroCaseHeaderText.
std::string caseModifierText(std::string_view modifier, CaseModifier policy);

/// Legacy Macro-policy case header (mhdlc/src/Statement.hh, CStmtCASE::Print):
///
///     `ifdef USE_UNIQUE
///     <indent><modifier> <caseKeyword> ( <expr> )
///     `else
///     <indent><caseKeyword> ( <expr> ) // sysnthesis parallel_case
///     `endif
///
/// @a caseKeyword is `case`, `casez` or `casex` (legacy appends `z`/`x` to
/// the keyword). The preprocessor directives start in column 0 and @a indent
/// prefixes the two case lines, matching the legacy PUT_SPACE placement. The
/// returned text ends with `` `endif `` and has no trailing newline, so the
/// following token's leading trivia supplies the line break. The `sysnthesis`
/// typo is preserved verbatim for output parity with the checked-in legacy
/// source.
std::string macroCaseHeaderText(std::string_view modifier,
                                std::string_view caseKeyword,
                                std::string_view expr, std::string_view indent);

/// True when @a member is consumed by synthesized declarations/controls and
/// must not be printed again (ports, nets, internal declarations and `metahdl`
/// control/message/exit/parse statements). MetaHDL ff/fsm/rawcode/instance
/// members are replaced by dedicated paths and are not covered here.
bool isSynthesizedMember(const slang::syntax::MemberSyntax& member,
                         const infer::ModuleIR& ir);

/// True when @a member is an instance (dialect instance or a single-declarator
/// data declaration naming a known module). Instances are expanded by Task 30
/// rather than printed verbatim.
bool isInstanceMember(const infer::InferredModule& inferred,
                      const slang::syntax::MemberSyntax& member);

/// True when @a member declares an interface instance (M2 Task 4). Such
/// members are emitted from @c InferredModule::interfaceInstances before the
/// first module instance, never at their source position.
bool isInterfaceInstanceMember(const infer::InferredModule& inferred,
                               const slang::syntax::MemberSyntax& member);

/// Appends one interface instance declaration (`if_type #(...) name();`) at
/// the module body indentation (M2 Task 4).
void appendInterfaceInstance(std::string& out,
                             const infer::InferredInterfaceInstance& instance,
                             const EmitContext& ctx);

/// Raw text of a token's leading trivia (comments, whitespace and newlines).
std::string leadingTriviaText(const slang::parsing::Token& token);

/// Returns @a text without its leading newline characters (and carriage
/// returns). Spaces and tabs are kept so the original alignment of the first
/// comment or member line survives the normalization of the first body chunk.
std::string_view stripLeadingNewlines(std::string_view text);

/// Returns the comments that follow the previous token on the same line as
/// @a token (the token that carries the trivia), including their leading
/// spacing, or an empty string. Trivia stops at the first EndOfLine.
std::string sameLineTrailingComment(const slang::parsing::Token& token);

/// Appends the comments of @a token's leading trivia, one comment per line at
/// @a indent. With @a skipFirstLine, trivia up to and including the first
/// EndOfLine is ignored; callers use that when the same-line part was already
/// emitted as a trailing comment.
void appendLeadingComments(std::string& out, int indent,
                           const slang::parsing::Token& token, bool skipFirstLine);

/// Inserts @a comment before the final newline of @a out (appending it when
/// @a out does not end with a newline). Empty comments are ignored.
void appendTrailingComment(std::string& out, std::string_view comment);

/// Resolves `metahdl <name> = <identifier>;` as of @a order.
///
/// This deliberately duplicates the private W3 rule in net_graph.cpp
/// (`effectiveControlName`): the last assignment at or before the block's
/// source position wins and assignments never apply retroactively. Keeping the
/// two copies in sync is required for the `always_ff` sensitivity list to
/// agree with the inferred ports (see the W3 Fix B report, I6).
std::string effectiveControlName(const infer::ModuleIR& ir, std::string_view name,
                                 size_t order, std::string_view fallback);

std::string ffClockName(const infer::ModuleIR& ir,
                        const slang::syntax::MetaHDLFFStatementSyntax& ff, size_t order);
std::string ffResetName(const infer::ModuleIR& ir,
                        const slang::syntax::MetaHDLFFStatementSyntax& ff, size_t order);
std::string fsmClockName(const infer::ModuleIR& ir,
                         const slang::syntax::MetaHDLFSMStatementSyntax& fsm, size_t order);
std::string fsmResetName(const infer::ModuleIR& ir,
                         const slang::syntax::MetaHDLFSMStatementSyntax& fsm, size_t order);

/// Appends the `always_ff` (SV) or `always` (Verilog) block generated for an
/// `ff-endff` block (Task 28).
void appendFfBlock(std::string& out, const slang::syntax::MetaHDLFFStatementSyntax& ff,
                   const infer::ModuleIR& ir, size_t order, const EmitContext& ctx);

/// Appends the synthesized declarations of an FSM block: one-hot state
/// constants, `_STATE_` indices and the `<name>_cs` / `<name>_ns` registers.
/// Verilog-2001 uses `localparam` constants and `reg` state registers.
void collectFsmDeclarations(const slang::syntax::MetaHDLFSMStatementSyntax& fsm,
                            std::vector<DeclEntry>& out, const EmitContext& ctx);

/// Appends the sequential (unless `fsm_nc`) and combinational parts of an FSM
/// block (Task 29).
void appendFsmBlock(std::string& out, const slang::syntax::MetaHDLFSMStatementSyntax& fsm,
                    const infer::ModuleIR& ir, size_t order, const EmitContext& ctx);

/// Appends one MetaHDL instance with every port connection expanded to an
/// explicit `.port(expr)` (Task 30). Throws `LowerError` with
/// `mhdl::lower.unknown-module` when the module was not resolved by ModuleDB,
/// and with `mhdl::verilog-unsupported` for interface connections in
/// Verilog-2001 mode.
void appendInstanceBlock(std::string& out, const infer::InferredInstance& instance,
                         std::string_view instanceName, const EmitContext& ctx);

/// Appends parameters, port declarations and internal net declarations.
void appendDeclarations(std::string& out, const infer::InferredModule& inferred,
                        const slang::syntax::MetaHDLModuleSyntax& unit,
                        const Options& opt, const std::vector<DeclEntry>& extraDecls,
                        const EmitContext& ctx);

/// Shared module emitter used by both public entry points.
std::string lowerModule(const slang::syntax::MetaHDLModuleSyntax& unit,
                        const infer::InferredModule& inferred,
                        const EmitContext& ctx);

} // namespace mhdlc::lower
