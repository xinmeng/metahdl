#include <catch2/catch_test_macros.hpp>

#include <memory>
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
    ParseFixture sv("ff endff fsm fsm_nc endfsm goto metahdl nonport\n", "keywords.sv");
    CHECK(sv.tokenKinds() == std::vector<TokenKind>(8, TokenKind::Identifier));
    CHECK(sv.diagnostics().empty());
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
