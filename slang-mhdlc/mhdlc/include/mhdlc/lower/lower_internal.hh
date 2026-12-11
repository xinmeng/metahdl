#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/infer/infer.hh"
#include "mhdlc/lower/lower.hh"
#include "slang/syntax/AllSyntax.h"

namespace mhdlc::lower {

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

/// Appends the `always_ff` generated for an `ff-endff` block (Task 28).
void appendFfBlock(std::string& out, const slang::syntax::MetaHDLFFStatementSyntax& ff,
                   const infer::ModuleIR& ir, size_t order);

/// Appends the synthesized declarations of an FSM block: one-hot state
/// constants, `_STATE_` indices and the `<name>_cs` / `<name>_ns` registers.
void collectFsmDeclarations(const slang::syntax::MetaHDLFSMStatementSyntax& fsm,
                            std::vector<DeclEntry>& out);

/// Appends the sequential (unless `fsm_nc`) and combinational parts of an FSM
/// block (Task 29).
void appendFsmBlock(std::string& out, const slang::syntax::MetaHDLFSMStatementSyntax& fsm,
                    const infer::ModuleIR& ir, size_t order);

/// Appends one MetaHDL instance with every port connection expanded to an
/// explicit `.port(expr)` (Task 30). Throws `LowerError` with
/// `mhdl::lower.unknown-module` when the module was not resolved by ModuleDB.
void appendInstanceBlock(std::string& out, const infer::InferredInstance& instance,
                         std::string_view instanceName);

/// Appends parameters, port declarations and internal net declarations.
void appendDeclarations(std::string& out, const infer::InferredModule& inferred,
                        const slang::syntax::MetaHDLModuleSyntax& unit,
                        const Options& opt, const std::vector<DeclEntry>& extraDecls);

} // namespace mhdlc::lower
