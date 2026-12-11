#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "slang/diagnostics/ParserDiags.h"
#include "slang/parsing/Lexer.h"
#include "slang/parsing/Parser.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxPrinter.h"
#include "slang/text/SourceManager.h"
#include "slang/util/Bag.h"
#include "slang/util/BumpAllocator.h"

namespace {

using slang::Bag;
using slang::BumpAllocator;
using slang::Diagnostics;
using slang::SourceManager;
using slang::parsing::Parser;
using slang::parsing::ParserOptions;
using slang::parsing::Preprocessor;
using slang::parsing::Token;
using slang::parsing::TokenKind;
using namespace slang::syntax;

std::string diagSummary(const Diagnostics& diagnostics) {
    std::string result;
    for (const auto& diag : diagnostics) {
        result += std::string(slang::toString(diag.code));
        result += "@";
        result += std::to_string(diag.location.offset());
        result += " ";
    }
    return result;
}

/// Owns the slang objects needed to parse one in-memory buffer.
class ParseFixture {
public:
    ParseFixture(std::string_view text, std::string_view name, bool metaHDLMode = true) {
        buffer_ = sourceManager_.assignText(name, text);
        preprocessor_ = std::make_unique<Preprocessor>(sourceManager_, alloc_, diagnostics_, Bag{});
        preprocessor_->pushSource(buffer_);

        Bag parserOptions;
        parserOptions.set(ParserOptions{.metaHDLMode = metaHDLMode});
        parser_ = std::make_unique<Parser>(*preprocessor_, parserOptions);
    }

    CompilationUnitSyntax& parseMetaHDL() { return parser_->parseMetaHDLCompilationUnit(); }
    CompilationUnitSyntax& parseStandard() { return parser_->parseCompilationUnit(); }

    std::vector<TokenKind> tokenKinds() {
        std::vector<TokenKind> result;
        while (true) {
            Token token = preprocessor_->next();
            if (token.kind == TokenKind::EndOfFile)
                break;
            result.push_back(token.kind);
        }
        return result;
    }

    std::string print(const SyntaxNode& node) {
        SyntaxPrinter printer(sourceManager_);
        printer.setIncludeTrivia(true)
            .setIncludeDirectives(true)
            .setIncludeMissing(true)
            .setIncludeSkipped(true);
        printer.print(node);
        return printer.str();
    }

    Diagnostics& diagnostics() { return diagnostics_; }
    std::string diagSummary() const { return ::diagSummary(diagnostics_); }
    bool hasDiag(slang::DiagCode code) const {
        for (const auto& diag : diagnostics_) {
            if (diag.code == code)
                return true;
        }
        return false;
    }

    ParseFixture(const ParseFixture&) = delete;
    ParseFixture& operator=(const ParseFixture&) = delete;

private:
    SourceManager sourceManager_;
    BumpAllocator alloc_;
    Diagnostics diagnostics_;
    slang::SourceBuffer buffer_;
    std::unique_ptr<Preprocessor> preprocessor_;
    std::unique_ptr<Parser> parser_;
};

} // namespace

TEST_CASE("MetaHDL keywords are gated by the .mhdl file suffix", "[mhdl-parser][keywords]") {
    ParseFixture mhdl("ff endff fsm fsm_nc endfsm goto metahdl nonport\n", "keywords.mhdl");
    CHECK(mhdl.tokenKinds() ==
          std::vector<TokenKind>{TokenKind::FFKeyword, TokenKind::EndFFKeyword,
                                 TokenKind::FSMKeyword, TokenKind::FSMNCKeyword,
                                 TokenKind::EndFSMKeyword, TokenKind::GotoKeyword,
                                 TokenKind::MetaHDLKeyword, TokenKind::NonPortKeyword});
    CHECK(mhdl.diagnostics().empty());

    // The same text in a .sv buffer must lex every word as an identifier.
    ParseFixture sv("ff endff fsm fsm_nc endfsm goto metahdl nonport\n", "keywords.sv",
                    /* metaHDLMode */ false);
    CHECK(sv.tokenKinds() == std::vector<TokenKind>(8, TokenKind::Identifier));
    CHECK(sv.diagnostics().empty());
}

TEST_CASE("MetaHDL dialect is selected by the display name", "[mhdl-parser][keywords]") {
    SourceManager sourceManager;
    BumpAllocator alloc;
    Diagnostics diagnostics;
    Preprocessor preprocessor(sourceManager, alloc, diagnostics, Bag{});
    preprocessor.pushSource(std::string_view("ff clk;\n  q, d;\nendff\n"),
                            std::string_view("display.mhdl"));

    Bag parserOptions;
    parserOptions.set(ParserOptions{.metaHDLMode = true});
    Parser parser(preprocessor, parserOptions);
    auto& cu = parser.parseMetaHDLCompilationUnit();
    INFO(::diagSummary(diagnostics));

    REQUIRE(diagnostics.empty());
    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 1);
    REQUIRE(module.members[0]->kind == SyntaxKind::MetaHDLFFStatement);
    auto& ff = module.members[0]->as<MetaHDLFFStatementSyntax>();
    CHECK(ff.clock.valueText() == "clk");
}

TEST_CASE("MetaHDL file body is parsed as a single implicit module", "[mhdl-parser][module]") {
    std::string text = "input i;\noutput o;\nassign o = i;\n";
    ParseFixture f(text, "body.mhdl");
    auto& cu = f.parseMetaHDL();

    REQUIRE(f.diagnostics().empty());
    REQUIRE(cu.kind == SyntaxKind::CompilationUnit);
    REQUIRE(cu.members.size() == 1);
    REQUIRE(cu.members[0]->kind == SyntaxKind::MetaHDLModule);

    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 3);
    CHECK(module.members[0]->kind == SyntaxKind::PortDeclaration);
    CHECK(module.members[1]->kind == SyntaxKind::PortDeclaration);
    CHECK(module.members[2]->kind == SyntaxKind::ContinuousAssign);

    // The implicit module has no name in the syntax tree; printing round-trips
    // the original file contents.
    CHECK(f.print(cu) == text);
}

TEST_CASE("MetaHDL ff blocks parse items with and without reset values",
          "[mhdl-parser][ff]") {
    std::string text =
        "ff;\n"
        "  a_ff, a;\n"
        "  b_ff, b, 1'b0;\n"
        "endff\n";
    ParseFixture f(text, "ff.mhdl");
    auto& cu = f.parseMetaHDL();

    REQUIRE(f.diagnostics().empty());
    REQUIRE(cu.members.size() == 1);
    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 1);
    REQUIRE(module.members[0]->kind == SyntaxKind::MetaHDLFFStatement);

    auto& ff = module.members[0]->as<MetaHDLFFStatementSyntax>();
    CHECK(ff.keyword.kind == TokenKind::FFKeyword);
    CHECK(!ff.clock);
    CHECK(!ff.reset);
    REQUIRE(ff.items.size() == 2);
    CHECK(ff.items[0]->target->kind == SyntaxKind::IdentifierName);
    CHECK(ff.items[0]->expr->kind == SyntaxKind::IdentifierName);
    CHECK(ff.items[0]->resetValue == nullptr);
    CHECK(ff.items[1]->resetValue != nullptr);
    CHECK(f.print(cu) == text);
}

TEST_CASE("MetaHDL ff blocks parse explicit clock and reset", "[mhdl-parser][ff]") {
    std::string text =
        "ff clk_a, clk_a_rst_n;\n"
        "  a_ff, a, 1'b0;\n"
        "  b_ff, b;\n"
        "  c_ff, a_ff & b_ff, 1'b0;\n"
        "endff\n";
    ParseFixture f(text, "ff_clock.mhdl");
    auto& cu = f.parseMetaHDL();

    REQUIRE(f.diagnostics().empty());
    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 1);
    auto& ff = module.members[0]->as<MetaHDLFFStatementSyntax>();
    CHECK(ff.clock.valueText() == "clk_a");
    CHECK(ff.reset.valueText() == "clk_a_rst_n");
    REQUIRE(ff.items.size() == 3);
    CHECK(ff.items[0]->resetValue != nullptr);
    CHECK(ff.items[1]->resetValue == nullptr);
    CHECK(ff.items[2]->expr->kind == SyntaxKind::BinaryAndExpression);
    CHECK(ff.items[2]->resetValue != nullptr);
    CHECK(f.print(cu) == text);

    // A clock without a reset is also valid.
    ParseFixture clockOnly("ff clk_a;\n  a_ff, a;\nendff\n", "ff_clk_only.mhdl");
    auto& clockCu = clockOnly.parseMetaHDL();
    REQUIRE(clockOnly.diagnostics().empty());
    auto& clockFf = clockCu.members[0]
                        ->as<MetaHDLModuleSyntax>()
                        .members[0]
                        ->as<MetaHDLFFStatementSyntax>();
    CHECK(clockFf.clock.valueText() == "clk_a");
    CHECK(!clockFf.reset);
}

TEST_CASE("MetaHDL ff items replayed by a `for directive are all kept",
          "[mhdl-parser][ff][replay]") {
    // Every iteration of a preprocessor-replayed loop reuses the body tokens
    // and therefore their source locations. The item list progress guard must
    // not treat the second replayed item as a non-consuming parse.
    std::string text =
        "ff;\n"
        "`for (i=1; `i<=3; i++)\n"
        "  a_`i, a_`i;\n"
        "`endfor\n"
        "endff\n";
    ParseFixture f(text, "ff_replay.mhdl");
    auto& cu = f.parseMetaHDL();
    INFO(f.diagSummary());

    REQUIRE(f.diagnostics().empty());
    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 1);
    auto& ff = module.members[0]->as<MetaHDLFFStatementSyntax>();
    REQUIRE(ff.items.size() == 3);
    for (size_t i = 0; i < ff.items.size(); i++) {
        std::string name = "a_" + std::to_string(i + 1);
        REQUIRE(ff.items[i]->target->kind == SyntaxKind::IdentifierName);
        REQUIRE(ff.items[i]->expr->kind == SyntaxKind::IdentifierName);
        CHECK(ff.items[i]->target->as<IdentifierNameSyntax>().identifier.valueText() == name);
        CHECK(ff.items[i]->expr->as<IdentifierNameSyntax>().identifier.valueText() == name);
    }
    CHECK(!ff.endKeyword.isMissing());
}

TEST_CASE("MetaHDL fsm blocks parse states and goto transitions", "[mhdl-parser][fsm]") {
    std::string text =
        "fsm cmdrx, clk, rst_n;\n"
        "IDLE: begin\n"
        "   if (req) goto DATA;\n"
        "   else goto IDLE;\n"
        "end\n"
        "DATA: begin\n"
        "   goto IDLE;\n"
        "end\n"
        "endfsm\n";
    ParseFixture f(text, "fsm.mhdl");
    auto& cu = f.parseMetaHDL();
    INFO(f.diagSummary());

    REQUIRE(f.diagnostics().empty());
    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 1);
    REQUIRE(module.members[0]->kind == SyntaxKind::MetaHDLFSMStatement);

    auto& fsm = module.members[0]->as<MetaHDLFSMStatementSyntax>();
    CHECK(fsm.keyword.kind == TokenKind::FSMKeyword);
    CHECK(fsm.name.valueText() == "cmdrx");
    CHECK(fsm.clock.valueText() == "clk");
    CHECK(fsm.reset.valueText() == "rst_n");
    CHECK(fsm.statements.empty());
    REQUIRE(fsm.states.size() == 2);
    CHECK(fsm.states[0]->label.valueText() == "IDLE");
    CHECK(fsm.states[1]->label.valueText() == "DATA");
    CHECK(fsm.states[0]->body->kind == SyntaxKind::SequentialBlockStatement);

    auto& idle = fsm.states[0]->body->as<BlockStatementSyntax>();
    REQUIRE(idle.items.size() == 1);
    REQUIRE(idle.items[0]->kind == SyntaxKind::ConditionalStatement);
    auto& cond = idle.items[0]->as<ConditionalStatementSyntax>();
    REQUIRE(cond.statement->kind == SyntaxKind::MetaHDLGotoStatement);
    CHECK(cond.statement->as<MetaHDLGotoStatementSyntax>().target.valueText() == "DATA");

    CHECK(f.print(cu) == text);
}

TEST_CASE("MetaHDL fsm_nc sets the nc flag and allows a prologue", "[mhdl-parser][fsm]") {
    std::string text =
        "fsm_nc f;\n"
        "ack = 1'b0;\n"
        "S1: begin\n"
        "  goto S1;\n"
        "end\n"
        "endfsm\n";
    ParseFixture f(text, "fsm_nc.mhdl");
    auto& cu = f.parseMetaHDL();
    INFO(f.diagSummary());

    REQUIRE(f.diagnostics().empty());
    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 1);
    REQUIRE(module.members[0]->kind == SyntaxKind::MetaHDLFSMNCStatement);

    auto& fsm = module.members[0]->as<MetaHDLFSMStatementSyntax>();
    CHECK(fsm.keyword.kind == TokenKind::FSMNCKeyword);
    CHECK(!fsm.clock);
    CHECK(!fsm.reset);
    REQUIRE(fsm.statements.size() == 1);
    REQUIRE(fsm.states.size() == 1);
    CHECK(fsm.states[0]->label.valueText() == "S1");
    CHECK(f.print(cu) == text);
}

TEST_CASE("MetaHDL fsm prologue statements replayed by a `for directive are all kept",
          "[mhdl-parser][fsm][replay]") {
    // The inner loop replays a single-statement body, so consecutive replayed
    // statements start at the same source location; the outer body has more
    // than one statement and is replayed for several iterations. A progress
    // guard that compares source locations reports ExpectedStatement here and
    // drops replayed statements.
    std::string text =
        "fsm f;\n"
        "`for (i=1; `i<=3; i++)\n"
        "`for (j=1; `j<=2; j++)\n"
        "gnt_`i`j = 1'b0;\n"
        "`endfor\n"
        "req_`i = 1'b1;\n"
        "ack_`i = 1'b1;\n"
        "`endfor\n"
        "IDLE: begin\n"
        "  goto IDLE;\n"
        "end\n"
        "endfsm\n";
    ParseFixture f(text, "fsm_replay.mhdl");
    auto& cu = f.parseMetaHDL();
    INFO(f.diagSummary());

    REQUIRE(f.diagnostics().empty());
    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 1);
    auto& fsm = module.members[0]->as<MetaHDLFSMStatementSyntax>();
    REQUIRE(fsm.statements.size() == 12);
    CHECK(!fsm.endKeyword.isMissing());
    REQUIRE(fsm.states.size() == 1);
    CHECK(fsm.states[0]->label.valueText() == "IDLE");

    std::vector<std::string> expected = {"gnt_11", "gnt_12", "req_1",  "ack_1", "gnt_21", "gnt_22",
                                         "req_2",  "ack_2",  "gnt_31", "gnt_32", "req_3", "ack_3"};
    for (size_t i = 0; i < expected.size(); i++) {
        REQUIRE(fsm.statements[i]->kind == SyntaxKind::ExpressionStatement);
        auto& stmt = fsm.statements[i]->as<ExpressionStatementSyntax>();
        REQUIRE(stmt.expr->kind == SyntaxKind::AssignmentExpression);
        auto& assign = stmt.expr->as<BinaryExpressionSyntax>();
        REQUIRE(assign.left->kind == SyntaxKind::IdentifierName);
        CHECK(assign.left->as<IdentifierNameSyntax>().identifier.valueText() == expected[i]);
    }
}

TEST_CASE("MetaHDL goto is only allowed inside an fsm block", "[mhdl-parser][fsm]") {
    ParseFixture f(
        "always_comb begin\n"
        "  goto IDLE;\n"
        "end\n",
        "goto_outside.mhdl");
    f.parseMetaHDL();
    CHECK(f.hasDiag(slang::diag::MetaHDLGotoOutsideFSM));

    // Standard SV has no `goto` keyword: the same text is just identifiers.
    ParseFixture sv(
        "module m;\n"
        "  logic [3:0] goto;\n"
        "  assign goto = 4'd0;\n"
        "endmodule\n",
        "goto_ident.sv", /* metaHDLMode */ false);
    sv.parseStandard();
    CHECK(sv.diagnostics().empty());
}

TEST_CASE("MetaHDL ff recovers from a bad token in the item list", "[mhdl-parser][ff][malformed]") {
    std::string text =
        "ff;\n"
        "  a_ff, a;\n"
        "  )\n"
        "  b_ff, b;\n"
        "endff\n"
        "assign x = 1'b1;\n";
    ParseFixture f(text, "ff_bad_item.mhdl");
    auto& cu = f.parseMetaHDL();
    INFO(f.diagSummary());

    // The stray `)` is diagnosed and skipped; the next item still parses and
    // the block recovers at `endff` instead of looping forever.
    REQUIRE(f.hasDiag(slang::diag::ExpectedExpression));

    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 2);
    REQUIRE(module.members[0]->kind == SyntaxKind::MetaHDLFFStatement);
    auto& ff = module.members[0]->as<MetaHDLFFStatementSyntax>();
    CHECK(!ff.endKeyword.isMissing());
    REQUIRE(ff.items.size() == 2);
    CHECK(ff.items[0]->target->as<IdentifierNameSyntax>().identifier.valueText() == "a_ff");
    CHECK(ff.items[1]->target->as<IdentifierNameSyntax>().identifier.valueText() == "b_ff");
    CHECK(module.members[1]->kind == SyntaxKind::ContinuousAssign);

    // A bad token right before `endff` also terminates.
    ParseFixture trailing("ff;\n  )\nendff\n", "ff_bad_item_only.mhdl");
    auto& trailingCu = trailing.parseMetaHDL();
    INFO(trailing.diagSummary());
    CHECK(trailing.hasDiag(slang::diag::ExpectedExpression));
    auto& trailingFf = trailingCu.members[0]
                           ->as<MetaHDLModuleSyntax>()
                           .members[0]
                           ->as<MetaHDLFFStatementSyntax>();
    CHECK(!trailingFf.endKeyword.isMissing());
    CHECK(trailingFf.items.empty());
}

TEST_CASE("MetaHDL ff stops the item list at an outer end keyword",
          "[mhdl-parser][ff][malformed]") {
    ParseFixture f("ff;\n  end\n", "ff_missing_endff.mhdl");
    auto& cu = f.parseMetaHDL();
    INFO(f.diagSummary());

    // `end` belongs to an enclosing construct: it must not be swallowed as an
    // item, and the missing `endff` is reported instead. The standard member
    // loop then reports the dangling `end`.
    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 1);
    REQUIRE(module.members[0]->kind == SyntaxKind::MetaHDLFFStatement);
    auto& ff = module.members[0]->as<MetaHDLFFStatementSyntax>();
    CHECK(ff.items.empty());
    CHECK(ff.endKeyword.isMissing());
    CHECK(f.hasDiag(slang::diag::ExpectedToken));
    CHECK(f.hasDiag(slang::diag::UnexpectedEndDelim));

    // The exact malformed shape from the review (`ff;\n end endff`) terminates.
    ParseFixture both("ff;\n  end\nendff\n", "ff_end_then_endff.mhdl");
    auto& bothCu = both.parseMetaHDL();
    INFO(both.diagSummary());
    CHECK(!both.diagnostics().empty());
    auto& bothModule = bothCu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(bothModule.members.size() == 1);
    CHECK(bothModule.members[0]->kind == SyntaxKind::MetaHDLFFStatement);
}

TEST_CASE("MetaHDL fsm recovers from a bad token in the prologue",
          "[mhdl-parser][fsm][malformed]") {
    std::string text =
        "fsm f;\n"
        "  )\n"
        "ack = 1'b0;\n"
        "IDLE: begin\n"
        "  goto IDLE;\n"
        "end\n"
        "endfsm\n";
    ParseFixture f(text, "fsm_bad_prologue.mhdl");
    auto& cu = f.parseMetaHDL();
    INFO(f.diagSummary());

    // The stray `)` is diagnosed and skipped; the remaining prologue statement
    // and the state list still parse and the block recovers at `endfsm`.
    CHECK(f.hasDiag(slang::diag::ExpectedStatement));

    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 1);
    REQUIRE(module.members[0]->kind == SyntaxKind::MetaHDLFSMStatement);
    auto& fsm = module.members[0]->as<MetaHDLFSMStatementSyntax>();
    CHECK(!fsm.endKeyword.isMissing());
    REQUIRE(fsm.statements.size() == 1);
    CHECK(fsm.statements[0]->kind == SyntaxKind::ExpressionStatement);
    REQUIRE(fsm.states.size() == 1);
    CHECK(fsm.states[0]->label.valueText() == "IDLE");

    // A bad token directly before `endfsm` also terminates.
    ParseFixture bare("fsm f;\n  )\nendfsm\n", "fsm_bad_prologue_only.mhdl");
    auto& bareCu = bare.parseMetaHDL();
    INFO(bare.diagSummary());
    CHECK(bare.hasDiag(slang::diag::ExpectedStatement));
    auto& bareFsm = bareCu.members[0]
                        ->as<MetaHDLModuleSyntax>()
                        .members[0]
                        ->as<MetaHDLFSMStatementSyntax>();
    CHECK(!bareFsm.endKeyword.isMissing());
    CHECK(bareFsm.statements.empty());
    CHECK(bareFsm.states.empty());

    // The malformed shape from the review (`fsm f;\n always_comb ...`) also
    // terminates: the non-statement token is reported and skipped.
    ParseFixture keyword(
        "fsm f;\n"
        "always_comb begin end\n"
        "endfsm\n",
        "fsm_bad_prologue_keyword.mhdl");
    auto& keywordCu = keyword.parseMetaHDL();
    INFO(keyword.diagSummary());
    CHECK(keyword.hasDiag(slang::diag::ExpectedStatement));
    auto& keywordFsm = keywordCu.members[0]
                           ->as<MetaHDLModuleSyntax>()
                           .members[0]
                           ->as<MetaHDLFSMStatementSyntax>();
    CHECK(!keywordFsm.endKeyword.isMissing());
    CHECK(keywordFsm.states.empty());
}

TEST_CASE("MetaHDL fsm stops the prologue at an outer end keyword",
          "[mhdl-parser][fsm][malformed]") {
    ParseFixture f("fsm f;\n  end\n", "fsm_missing_endfsm.mhdl");
    auto& cu = f.parseMetaHDL();
    INFO(f.diagSummary());

    // `end` belongs to an enclosing construct: it must not be consumed as a
    // prologue statement, and the missing `endfsm` is reported instead.
    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 1);
    REQUIRE(module.members[0]->kind == SyntaxKind::MetaHDLFSMStatement);
    auto& fsm = module.members[0]->as<MetaHDLFSMStatementSyntax>();
    CHECK(fsm.statements.empty());
    CHECK(fsm.states.empty());
    CHECK(fsm.endKeyword.isMissing());
    CHECK(f.hasDiag(slang::diag::ExpectedToken));
    CHECK(f.hasDiag(slang::diag::UnexpectedEndDelim));
}

TEST_CASE("MetaHDL control statements parse all forms", "[mhdl-parser][metahdl]") {
    std::string text =
        "metahdl portchk;\n"
        "metahdl + portchk;\n"
        "metahdl - portchk;\n"
        "metahdl clock = clk_125M;\n"
        "metahdl width = 32;\n"
        "metahdl message \"hi\";\n"
        "metahdl exit;\n";
    ParseFixture f(text, "metahdl.mhdl");
    auto& cu = f.parseMetaHDL();
    INFO(f.diagSummary());

    REQUIRE(f.diagnostics().empty());
    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 7);

    auto& bare = module.members[0]->as<MetaHDLControlStatementSyntax>();
    CHECK(!bare.op);
    CHECK(bare.name.valueText() == "portchk");
    CHECK(bare.value == nullptr);

    auto& plus = module.members[1]->as<MetaHDLControlStatementSyntax>();
    CHECK(plus.op.kind == TokenKind::Plus);
    CHECK(plus.name.valueText() == "portchk");

    auto& minus = module.members[2]->as<MetaHDLControlStatementSyntax>();
    CHECK(minus.op.kind == TokenKind::Minus);

    auto& identAssign = module.members[3]->as<MetaHDLControlStatementSyntax>();
    CHECK(identAssign.name.valueText() == "clock");
    REQUIRE(identAssign.value);
    CHECK(identAssign.value->kind == SyntaxKind::IdentifierName);
    CHECK(identAssign.value->as<IdentifierNameSyntax>().identifier.valueText() == "clk_125M");

    auto& numAssign = module.members[4]->as<MetaHDLControlStatementSyntax>();
    CHECK(numAssign.name.valueText() == "width");
    REQUIRE(numAssign.value);
    CHECK(numAssign.value->kind == SyntaxKind::IntegerLiteralExpression);

    auto& message = module.members[5]->as<MetaHDLMessageStatementSyntax>();
    CHECK(message.message.valueText() == "message");
    CHECK(message.text.rawText() == "\"hi\"");

    auto& exit = module.members[6]->as<MetaHDLExitStatementSyntax>();
    CHECK(exit.exitKeyword.valueText() == "exit");

    CHECK(f.print(cu) == text);
}

TEST_CASE("MetaHDL rawcode is preserved verbatim", "[mhdl-parser][metahdl]") {
    std::string text =
        "rawcode\n"
        "// passed through verbatim\n"
        "`ifdef FOO\n"
        "  assign x = 1'b1;\n"
        "`endif\n"
        "endrawcode\n";
    ParseFixture f(text, "rawcode.mhdl");
    auto& cu = f.parseMetaHDL();
    INFO(f.diagSummary());

    REQUIRE(f.diagnostics().empty());
    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 1);
    REQUIRE(module.members[0]->kind == SyntaxKind::MetaHDLRawCode);

    auto& raw = module.members[0]->as<MetaHDLRawCodeSyntax>();
    REQUIRE(raw.content.size() == 1);
    CHECK(raw.content[0].kind == TokenKind::MetaHDLRawText);
    CHECK(raw.content[0].rawText() ==
          "\n// passed through verbatim\n`ifdef FOO\n  assign x = 1'b1;\n`endif\n");
    CHECK(raw.endKeyword.kind == TokenKind::EndRawCodeKeyword);

    // The preprocessor must not expand directives inside the raw block, and
    // printing must reproduce the original text exactly.
    CHECK(f.print(cu) == text);
}

TEST_CASE("MetaHDL nonport declares an internal net", "[mhdl-parser][metahdl]") {
    std::string text = "nonport c;\n";
    ParseFixture f(text, "nonport.mhdl");
    auto& cu = f.parseMetaHDL();
    INFO(f.diagSummary());

    REQUIRE(f.diagnostics().empty());
    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 1);
    REQUIRE(module.members[0]->kind == SyntaxKind::MetaHDLNonPortDeclaration);

    auto& nonport = module.members[0]->as<MetaHDLNonPortDeclarationSyntax>();
    CHECK(nonport.name.valueText() == "c");
    CHECK(f.print(cu) == text);
}

TEST_CASE("MetaHDL parse statement reports not supported", "[mhdl-parser][metahdl]") {
    std::string text = "metahdl parse \"mkhdl -o out\";\n";
    ParseFixture f(text, "parse_stmt.mhdl");
    auto& cu = f.parseMetaHDL();
    INFO(f.diagSummary());

    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 1);
    REQUIRE(module.members[0]->kind == SyntaxKind::MetaHDLParseStatement);

    auto& parse = module.members[0]->as<MetaHDLParseStatementSyntax>();
    CHECK(parse.parseKeyword.valueText() == "parse");
    CHECK(parse.command.rawText() == "\"mkhdl -o out\"");
    CHECK(f.hasDiag(slang::diag::MetaHDLParseNotSupported));
}

TEST_CASE("MetaHDL instances parse implicit and extended connections", "[mhdl-parser][inst]") {
    std::string text =
        "moda;\n"
        "moda x1_moda ( x1_ +);\n"
        "moda x2_moda ( x2_ + , + _22);\n"
        "moda x3_moda ( \"s/o/out/g\", \"s/i/in/g\" );\n"
        "moda x4_moda ( .i1(a), .o1(b), x_ +, + _y );\n"
        "modc #( .A(2) ) x0_modc ( x0_ + );\n"
        "modc #( SETA, SETB ) x1_modc;\n";
    ParseFixture f(text, "inst.mhdl");
    auto& cu = f.parseMetaHDL();
    INFO(f.diagSummary());

    REQUIRE(f.diagnostics().empty());
    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 7);

    for (size_t i = 0; i < module.members.size(); i++)
        REQUIRE(module.members[i]->kind == SyntaxKind::MetaHDLInstance);

    auto& bare = module.members[0]->as<MetaHDLInstanceSyntax>();
    CHECK(bare.moduleName.valueText() == "moda");
    CHECK(!bare.instanceName);
    CHECK(bare.parameters == nullptr);
    CHECK(bare.items.empty());
    CHECK(!bare.openParen);

    auto& x1 = module.members[1]->as<MetaHDLInstanceSyntax>();
    CHECK(x1.instanceName.valueText() == "x1_moda");
    REQUIRE(x1.items.size() == 1);
    REQUIRE(x1.items[0]->kind == SyntaxKind::MetaHDLConnectionRule);
    auto& x1rule = x1.items[0]->as<MetaHDLConnectionRuleSyntax>();
    CHECK(x1rule.prefix.valueText() == "x1_");
    CHECK(x1rule.plus.kind == TokenKind::Plus);
    CHECK(!x1rule.suffix);
    CHECK(!x1rule.regex);

    auto& x2 = module.members[2]->as<MetaHDLInstanceSyntax>();
    REQUIRE(x2.items.size() == 2);
    auto& x2prefix = x2.items[0]->as<MetaHDLConnectionRuleSyntax>();
    CHECK(x2prefix.prefix.valueText() == "x2_");
    auto& x2suffix = x2.items[1]->as<MetaHDLConnectionRuleSyntax>();
    CHECK(!x2suffix.prefix);
    CHECK(x2suffix.suffix.valueText() == "_22");

    auto& x3 = module.members[3]->as<MetaHDLInstanceSyntax>();
    REQUIRE(x3.items.size() == 2);
    auto& x3out = x3.items[0]->as<MetaHDLConnectionRuleSyntax>();
    CHECK(x3out.regex.valueText() == "s/o/out/g");
    CHECK(!x3out.plus);
    auto& x3in = x3.items[1]->as<MetaHDLConnectionRuleSyntax>();
    CHECK(x3in.regex.valueText() == "s/i/in/g");

    auto& x4 = module.members[4]->as<MetaHDLInstanceSyntax>();
    REQUIRE(x4.items.size() == 4);
    REQUIRE(x4.items[0]->kind == SyntaxKind::MetaHDLInstanceConnection);
    auto& i1 = x4.items[0]->as<MetaHDLInstanceConnectionSyntax>();
    CHECK(i1.portName.valueText() == "i1");
    REQUIRE(i1.expr);
    CHECK(i1.expr->kind == SyntaxKind::IdentifierName);
    auto& o1 = x4.items[1]->as<MetaHDLInstanceConnectionSyntax>();
    CHECK(o1.portName.valueText() == "o1");
    CHECK(x4.items[2]->kind == SyntaxKind::MetaHDLConnectionRule);
    CHECK(x4.items[3]->kind == SyntaxKind::MetaHDLConnectionRule);

    auto& x0 = module.members[5]->as<MetaHDLInstanceSyntax>();
    CHECK(x0.moduleName.valueText() == "modc");
    CHECK(x0.instanceName.valueText() == "x0_modc");
    REQUIRE(x0.parameters);
    CHECK(x0.parameters->parameters.size() == 1);
    REQUIRE(x0.items.size() == 1);

    auto& x1m = module.members[6]->as<MetaHDLInstanceSyntax>();
    CHECK(x1m.moduleName.valueText() == "modc");
    CHECK(x1m.instanceName.valueText() == "x1_modc");
    REQUIRE(x1m.parameters);
    CHECK(x1m.parameters->parameters.size() == 2);
    CHECK(!x1m.openParen);
    CHECK(x1m.items.empty());

    CHECK(f.print(cu) == text);
}

TEST_CASE("MetaHDL bare module name with instance name parses as a declaration",
          "[mhdl-parser][inst][fallback]") {
    // Parser-level disambiguation is impossible: `moda u;` is indistinguishable
    // from `Type var;` (`pair_t p;` in the mixed fixture must stay a
    // declaration). W3 ModuleIR resolves a single-declarator data declaration
    // whose type name matches a known module as an instance with default
    // connections. This test pins the current parser fallback for that work.
    ParseFixture f("moda u;\n", "inst_bare_name.mhdl");
    auto& cu = f.parseMetaHDL();
    INFO(f.diagSummary());

    REQUIRE(f.diagnostics().empty());
    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();
    REQUIRE(module.members.size() == 1);
    REQUIRE(module.members[0]->kind == SyntaxKind::DataDeclaration);

    auto& decl = module.members[0]->as<DataDeclarationSyntax>();
    REQUIRE(decl.type->kind == SyntaxKind::NamedType);
    CHECK(decl.type->as<NamedTypeSyntax>().name->getFirstToken().valueText() == "moda");
    REQUIRE(decl.declarators.size() == 1);
    CHECK(decl.declarators[0]->name.valueText() == "u");
    CHECK(f.print(cu) == "moda u;\n");
}

namespace {

std::string readFixture(std::string_view name) {
    namespace fs = std::filesystem;
    fs::path path = fs::path(MHDLC_FIXTURE_DIR) / "metahdl" / name;
    std::ifstream file(path, std::ios::binary);
    if (!file)
        throw std::runtime_error("failed to open fixture " + path.string());
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

} // namespace

TEST_CASE("MetaHDL dialect fixtures parse without diagnostics", "[mhdl-parser][fixtures]") {
    for (std::string_view name : {"ff.mhdl", "fsm.mhdl", "rawcode.mhdl", "metahdl.mhdl",
                                  "inst.mhdl", "mixed.mhdl"}) {
        std::string text = readFixture(name);
        ParseFixture f(text, name);
        auto& cu = f.parseMetaHDL();
        INFO(std::string(name));
        INFO(f.diagSummary());

        CHECK(f.diagnostics().empty());
        REQUIRE(cu.members.size() == 1);
        CHECK(cu.members[0]->kind == SyntaxKind::MetaHDLModule);
        CHECK(f.print(cu) == text);
    }
}

TEST_CASE("MetaHDL parse directive fixture reports not supported", "[mhdl-parser][fixtures]") {
    std::string text = readFixture("parse.mhdl");
    ParseFixture f(text, "parse.mhdl");
    f.parseMetaHDL();
    INFO(f.diagSummary());

    CHECK(f.hasDiag(slang::diag::MetaHDLParseNotSupported));
}

TEST_CASE("MetaHDL mixed fixture contains standard SV and dialect members",
          "[mhdl-parser][fixtures]") {
    std::string text = readFixture("mixed.mhdl");
    ParseFixture f(text, "mixed.mhdl");
    auto& cu = f.parseMetaHDL();
    INFO(f.diagSummary());

    REQUIRE(f.diagnostics().empty());
    auto& module = cu.members[0]->as<MetaHDLModuleSyntax>();

    auto hasKind = [&](SyntaxKind kind) {
        for (auto* member : module.members) {
            if (member->kind == kind)
                return true;
        }
        return false;
    };

    CHECK(hasKind(SyntaxKind::PackageDeclaration));
    CHECK(hasKind(SyntaxKind::PackageImportDeclaration));
    CHECK(hasKind(SyntaxKind::ParameterDeclarationStatement));
    CHECK(hasKind(SyntaxKind::PortDeclaration));
    CHECK(hasKind(SyntaxKind::DataDeclaration));
    CHECK(hasKind(SyntaxKind::AlwaysCombBlock));
    CHECK(hasKind(SyntaxKind::MetaHDLFFStatement));
    CHECK(hasKind(SyntaxKind::MetaHDLInstance));

    // The always_comb body has a block-local declaration followed by statements.
    const MemberSyntax* alwaysMember = nullptr;
    for (auto* member : module.members) {
        if (member->kind == SyntaxKind::AlwaysCombBlock)
            alwaysMember = member;
    }
    REQUIRE(alwaysMember);
    auto& alwaysComb = alwaysMember->as<ProceduralBlockSyntax>();
    REQUIRE(alwaysComb.statement->kind == SyntaxKind::SequentialBlockStatement);
    auto& block = alwaysComb.statement->as<BlockStatementSyntax>();
    REQUIRE(block.items.size() == 3);
    CHECK(block.items[0]->kind == SyntaxKind::DataDeclaration);
    CHECK(block.items[1]->kind == SyntaxKind::ExpressionStatement);
    CHECK(block.items[2]->kind == SyntaxKind::ConditionalStatement);
}

TEST_CASE("MetaHDL keywords remain identifiers in .sv files", "[mhdl-parser][keywords]") {
    // `ff` and `goto` are ordinary identifiers in standard SV, both as
    // declarations and as expressions.
    ParseFixture sv(R"(
module m;
    logic ff;
    logic [3:0] goto;
    assign ff = goto[0];
endmodule
)",
                    "standard.sv", /* metaHDLMode */ false);
    auto& cu = sv.parseStandard();
    REQUIRE(sv.diagnostics().empty());
    REQUIRE(cu.members.size() == 1);
    CHECK(cu.members[0]->kind == SyntaxKind::ModuleDeclaration);
}
