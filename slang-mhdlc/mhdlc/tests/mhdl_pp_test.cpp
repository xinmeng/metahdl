#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "slang/diagnostics/PreprocessorDiags.h"
#include "slang/parsing/MetaHDLDirectives.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/text/SourceManager.h"
#include "slang/util/Bag.h"
#include "slang/util/BumpAllocator.h"

#include "test_util.hh"

namespace {

using mhdlctest::TempTree;
using slang::Bag;
using slang::BumpAllocator;
using slang::Diagnostics;
using slang::SourceManager;
using slang::parsing::Preprocessor;
using slang::parsing::PreprocessorOptions;
using slang::parsing::Token;
using slang::parsing::TokenKind;

/// Owns the slang objects needed to preprocess one in-memory buffer.
class PreprocessFixture {
public:
  PreprocessFixture(std::string_view text, std::string_view name, const Bag& options = {}) {
    preprocessor_ = std::make_unique<Preprocessor>(sourceManager_, alloc_, diagnostics_, options);
    buffer_ = sourceManager_.assignText(name, text);
    preprocessor_->pushSource(buffer_);
  }

  PreprocessFixture(std::string_view text, std::string_view name, bool useLineDirective) {
    preprocessor_ = std::make_unique<Preprocessor>(sourceManager_, alloc_, diagnostics_);
    if (useLineDirective) {
      preprocessor_->pushSource(text, name);
    } else {
      buffer_ = sourceManager_.assignText(name, text);
      preprocessor_->pushSource(buffer_);
    }
  }

  std::vector<Token> tokens() {
    std::vector<Token> result;
    while (true) {
      Token token = preprocessor_->next();
      if (token.kind == TokenKind::EndOfFile)
        break;
      result.push_back(token);
    }
    return result;
  }

  std::vector<std::string> rawTexts() {
    std::vector<std::string> result;
    for (const Token& token : tokens())
      result.emplace_back(token.rawText());
    return result;
  }

  bool hasDiag(slang::DiagCode code) const {
    for (const auto& diag : diagnostics_) {
      if (diag.code == code)
        return true;
    }
    return false;
  }

  SourceManager& sourceManager() { return sourceManager_; }
  Diagnostics& diagnostics() { return diagnostics_; }

private:
  SourceManager sourceManager_;
  BumpAllocator alloc_;
  Diagnostics diagnostics_;
  slang::SourceBuffer buffer_;
  std::unique_ptr<Preprocessor> preprocessor_;
};

} // namespace

//------------------------------------------------------------------------------
// Task 9: MetaHDL dialect detection
//------------------------------------------------------------------------------

TEST_CASE(".mhdl buffers accept MetaHDL directives", "[mhdl-pp]") {
  PreprocessFixture fixture("`let x = 2\n", "dialect.mhdl");
  auto tokens = fixture.tokens();
  CHECK(tokens.empty());
  CHECK_FALSE(fixture.hasDiag(slang::diag::UnknownDirective));
}

TEST_CASE(".sv buffers reject MetaHDL directives", "[mhdl-pp]") {
  PreprocessFixture fixture("`let x = 2\n", "dialect.sv");
  auto texts = fixture.rawTexts();
  // The directive itself is unknown, so the rest of the line is ordinary text.
  CHECK(texts == std::vector<std::string>{"x", "=", "2"});
  CHECK(fixture.hasDiag(slang::diag::UnknownDirective));
}

TEST_CASE("dialect can be selected by the display name", "[mhdl-pp]") {
  PreprocessFixture fixture("`let x = 2\n", "dialect2.mhdl", /*useLineDirective=*/true);
  auto tokens = fixture.tokens();
  CHECK(tokens.empty());
  CHECK_FALSE(fixture.hasDiag(slang::diag::UnknownDirective));
}

//------------------------------------------------------------------------------
// Task 10: `let and `:: macro value concatenation
//------------------------------------------------------------------------------

TEST_CASE("manual `let and `:: example", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`define x 2
`let y = `x ** 10
`let z = LOG2(`y)
`let a = CEIL(LOG2(4))
assign cat_`z::k = 1'b0;
)",
                            "let.mhdl");
  CHECK(fixture.rawTexts() ==
        std::vector<std::string>{"assign", "cat_10k", "=", "1", "'b", "0", ";"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`let arithmetic operators", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`let a = 2 + 3 * 4
`let b = (2 + 3) * 4
`let c = 2 ** 10
`let d = 10 / 4
`let e = 10 % 4
`let f = 7 & 3
`let g = 1 << 4
`let h = !0
`let i = 1 && 0
`let j = 1 || 0
`let k = 3 ^ 1
`let l = 5 > 2
`let m = 5 <= 5
a=`a; b=`b; c=`c;
d=`d; e=`e; f=`f; g=`g;
h=`h; i=`i; j=`j; k=`k; l=`l; m=`m;
)",
                            "let_math.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{
                                  "a", "=", "14", ";", "b", "=", "20", ";", "c", "=", "1024", ";",
                                  "d", "=", "2.500000", ";", "e", "=", "2", ";", "f", "=", "3", ";",
                                  "g", "=", "16", ";", "h", "=", "1", ";", "i", "=", "0", ";",
                                  "j", "=", "1", ";", "k", "=", "2", ";", "l", "=", "1", ";",
                                  "m", "=", "1", ";"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`let numeric functions", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`let a = LOG2(10)
`let b = CEIL(`a)
`let c = FLOOR(`a)
`let d = ROUND(`a)
`let e = ODD(3)
`let f = EVEN(4)
`let g = ABS(-7)
`let h = MAX(2, 5)
`let i = MIN(2, 5)
a = `a ;
b = `b ;
c = `c ;
d = `d ;
e = `e ;
f = `f ;
g = `g ;
h = `h ;
i = `i ;
)",
                            "let_funcs.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"a", "=", "3.321928", ";", "b", "=", "4",
                                                       ";", "c", "=", "3", ";", "d", "=", "3", ";",
                                                       "e", "=", "1", ";", "f", "=", "1", ";",
                                                       "g", "=", "7", ";", "h", "=", "5", ";",
                                                       "i", "=", "2", ";"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`:: does not paste ordinary SystemVerilog scope", "[mhdl-pp]") {
  PreprocessFixture fixture("pkg::type_t x;\n", "scope.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"pkg", "::", "type_t", "x", ";"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`let reports undefined variables and bad expressions", "[mhdl-pp]") {
  PreprocessFixture fixture("`let a = `nope + 1\n", "let_err.mhdl");
  CHECK(fixture.tokens().empty());
  CHECK(fixture.hasDiag(slang::diag::MetaHDLInvalidExpression));
}

TEST_CASE("evalMetaHDLNumber public API", "[mhdl-pp]") {
  slang::parsing::MacroMap macros;
  macros.emplace("x", "2");
  std::string err;

  CHECK(slang::parsing::evalMetaHDLNumber("`x ** 10", macros, &err) == 1024);
  CHECK(slang::parsing::evalMetaHDLNumber("LOG2(1024)", macros, &err) == 10);
  // vpp.y gives shifts higher precedence than power and bitwise ops higher
  // precedence than shifts.
  CHECK(slang::parsing::evalMetaHDLNumber("2**3<<1", macros, &err) == 64);
  CHECK(slang::parsing::evalMetaHDLNumber("1<<2&3", macros, &err) == 4);
  CHECK_FALSE(slang::parsing::evalMetaHDLNumber("1 +", macros, &err));
  CHECK_FALSE(slang::parsing::evalMetaHDLNumber("`undefined + 1", macros, &err));
}

//------------------------------------------------------------------------------
// Task 11: `if / `else / `endif expression conditionals
//------------------------------------------------------------------------------

TEST_CASE("`if chooses branches from macro values", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`define WIDTH 64
`if `WIDTH > 64
big
`else
small
`endif
)",
                            "if_else.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"small"});
  CHECK(fixture.diagnostics().empty());

  PreprocessFixture wide(R"(`define WIDTH 128
`if `WIDTH > 64
big
`else
small
`endif
)",
                         "if_wide.mhdl");
  CHECK(wide.rawTexts() == std::vector<std::string>{"big"});
  CHECK(wide.diagnostics().empty());
}

TEST_CASE("`if nests", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`if 1
A
`if 0
B
`else
C
`endif
D
`endif
)",
                            "if_nested.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"A", "C", "D"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`if nests with slang `ifdef", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`define FOO
`if 1
`ifdef FOO
X
`endif
`else
Y
`endif
)",
                            "if_ifdef.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"X"});
  CHECK(fixture.diagnostics().empty());

  PreprocessFixture skipped(R"(`ifdef UNDEFINED
`if 1
SHOULD_NOT_APPEAR
`endif
`endif
VISIBLE
)",
                            "if_ifdef_skip.mhdl");
  CHECK(skipped.rawTexts() == std::vector<std::string>{"VISIBLE"});
  CHECK(skipped.diagnostics().empty());
}

TEST_CASE("`if supports expression functions", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`if CEIL(LOG2(4)) == 2
yes
`endif
`if MAX(2, 3) != 3
no
`endif
)",
                            "if_funcs.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"yes"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`if reports a missing `endif", "[mhdl-pp]") {
  PreprocessFixture fixture("`if 1\nA\n", "if_unclosed.mhdl");
  // The unterminated construct is reported and its body is discarded.
  CHECK(fixture.rawTexts().empty());
  CHECK(fixture.hasDiag(slang::diag::MetaHDLMissingEndDirective));
}

TEST_CASE("`if reports invalid expressions", "[mhdl-pp]") {
  PreprocessFixture fixture("`if `nope > 1\nA\n`endif\n", "if_badexpr.mhdl");
  // The failing expression evaluates to false, matching vpp's behavior of
  // treating an undefined variable as zero.
  CHECK(fixture.rawTexts().empty());
  CHECK(fixture.hasDiag(slang::diag::MetaHDLInvalidExpression));
}

TEST_CASE("`ifdef directives in a replayed `if body stay in order", "[mhdl-pp]") {
  // The terminating `endif of the disabled branch is buffered in
  // Preprocessor::currentToken by the skip loop; it must be processed before
  // the next replayed body token or the second `ifdef is treated as nested in
  // the disabled branch and its taken branch is silently skipped.
  PreprocessFixture fixture(R"(`define DEFINED
`if 1
`ifdef UNDEF
A
`endif
`ifdef DEFINED
B
`endif
C
`endif
)",
                            "replay_ifdef_order.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"B", "C"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("disabled `ifdef in a replayed loop body does not leak branches", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`for (i=1; i<=3; i++)
`ifdef UNDEFINED
skipped
`endif
K`i;
`endfor
)",
                            "replay_loop_ifdef.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"K1", ";", "K2", ";", "K3", ";"});
  // A leaked BranchEntry per iteration would surface as a missing `endif at EOF.
  CHECK_FALSE(fixture.hasDiag(slang::diag::MissingEndIfDirective));
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("nested `if inside `ifdef in a replayed loop body", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`define DEFINED
`for (i=1; i<=2; i++)
`ifdef UNDEFINED
`if 1
inner_skipped
`endif
`endif
`if 1
`ifdef DEFINED
M`i
`endif
`endif
`endfor
)",
                            "replay_loop_nested_if.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"M1", "M2"});
  CHECK_FALSE(fixture.hasDiag(slang::diag::MissingEndIfDirective));
  CHECK(fixture.diagnostics().empty());
}



//------------------------------------------------------------------------------
// Task 12: `for / `while
//------------------------------------------------------------------------------

TEST_CASE("`for replays the body for each value", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`for (i=1; `i<=3; i++)
A_`i;
`endfor
)",
                            "for_basic.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"A_1", ";", "A_2", ";", "A_3", ";"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`for supports compound and expression steps", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`for (i=0; i<8; i+=2)
B`i
`endfor
`for (j=2; `j>0; j=j-1)
C`j
`endfor
)",
                            "for_steps.mhdl");
  CHECK(fixture.rawTexts() ==
        std::vector<std::string>{"B0", "B2", "B4", "B6", "C2", "C1"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("nested `for loops", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`for (i=1; `i<=2; i++)
`for (j=1; `j<=2; j++)
X`i`j
`endfor
`endfor
)",
                            "for_nested.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"X11", "X12", "X21", "X22"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`for and `let match the manual arbiter pattern", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`define SLV_NUM 3
`for (i=1; `i<=`SLV_NUM; i++)
`let j = `i + 1
`if `i != `SLV_NUM
SLAVE_`i -> SLAVE_`j;
`else
SLAVE_`i -> SLAVE_1;
`endif
`endfor
)",
                            "for_arb.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{
                                  "SLAVE_1", "->", "SLAVE_2", ";",
                                  "SLAVE_2", "->", "SLAVE_3", ";",
                                  "SLAVE_3", "->", "SLAVE_1", ";"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`while loops with a decrementing counter", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`let n = 3
`while (`n > 0)
W`n
`let n = `n - 1
`endwhile
)",
                            "while_basic.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"W3", "W2", "W1"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`for keeps body token source locations", "[mhdl-pp]") {
  std::string text = "`for (i=1; `i<=3; i++)\nmarker\n`endfor\n";
  PreprocessFixture fixture(text, "for_locs.mhdl");
  auto tokens = fixture.tokens();
  REQUIRE(tokens.size() == 3);
  const size_t expectedOffset = text.find("marker");
  for (const auto& token : tokens) {
    CHECK(token.rawText() == "marker");
    CHECK(token.location().offset() == expectedOffset);
  }
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`while enforces the iteration limit", "[mhdl-pp]") {
  PreprocessFixture fixture("`while (1)\n`endwhile\n", "while_limit.mhdl");
  CHECK(fixture.tokens().empty());
  CHECK(fixture.hasDiag(slang::diag::MetaHDLLoopLimit));
}

TEST_CASE("unbalanced loop directives are diagnosed", "[mhdl-pp]") {
  PreprocessFixture fixture("`endfor\n`endwhile\n", "loop_unbalanced.mhdl");
  CHECK(fixture.tokens().empty());
  CHECK(fixture.hasDiag(slang::diag::MetaHDLUnbalancedDirective));
}

TEST_CASE("`include in a replayed `if body appears in place", "[mhdl-pp]") {
  TempTree tree({{"if_inc.mh", "FROM_INCLUDE\n"}});
  Bag options;
  PreprocessorOptions ppOptions;
  ppOptions.additionalIncludePaths.push_back(tree.root());
  options.set(ppOptions);

  PreprocessFixture fixture(R"(`if 1
`include "if_inc.mh"
after
`endif
)",
                            "include_if.mhdl", options);
  CHECK(fixture.rawTexts() == std::vector<std::string>{"FROM_INCLUDE", "after"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`include in a replayed loop body appears in iteration order", "[mhdl-pp]") {
  TempTree tree({{"loop_inc.mh", "INC\n"}});
  Bag options;
  PreprocessorOptions ppOptions;
  ppOptions.additionalIncludePaths.push_back(tree.root());
  options.set(ppOptions);

  PreprocessFixture fixture(R"(`for (i=1; i<=3; i++)
`include "loop_inc.mh"
ITER`i
`endfor
)",
                            "include_loop.mhdl", options);
  CHECK(fixture.rawTexts() ==
        std::vector<std::string>{"INC", "ITER1", "INC", "ITER2", "INC", "ITER3"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("macros from `include are visible to the rest of the loop body", "[mhdl-pp]") {
  TempTree tree({{"macro_inc.mh", "`define FROM_INCLUDE 42\nINC\n"}});
  Bag options;
  PreprocessorOptions ppOptions;
  ppOptions.additionalIncludePaths.push_back(tree.root());
  options.set(ppOptions);

  PreprocessFixture fixture(R"(`for (i=1; i<=2; i++)
`include "macro_inc.mh"
VAL`i = `FROM_INCLUDE;
`endfor
)",
                            "include_loop_macro.mhdl", options);
  CHECK(fixture.rawTexts() ==
        std::vector<std::string>{"INC", "VAL1", "=", "42", ";", "INC", "VAL2", "=", "42", ";"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`include with MetaHDL directives inside a replayed loop", "[mhdl-pp]") {
  // The include pushes a source while the loop frame is replaying; the
  // directives in the included .mhdl file push their own frames at the deeper
  // lexer depth and must not disturb the loop frame.
  TempTree tree(
      {{"body.mhdl", "`if `i == 1\nFIRST\n`else\nSECOND\n`endif\n"}});
  Bag options;
  PreprocessorOptions ppOptions;
  ppOptions.additionalIncludePaths.push_back(tree.root());
  options.set(ppOptions);

  PreprocessFixture fixture(R"(`for (i=1; i<=2; i++)
`include "body.mhdl"
AFTER`i
`endfor
)",
                            "include_loop_mhdl.mhdl", options);
  CHECK(fixture.rawTexts() ==
        std::vector<std::string>{"FIRST", "AFTER1", "SECOND", "AFTER2"});
  CHECK(fixture.diagnostics().empty());
}


//------------------------------------------------------------------------------
// Task 13: `switch / `case / `default / `breaksw / `endswitch
//------------------------------------------------------------------------------

TEST_CASE("`switch selects the matching case", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`let sel = 2
`switch (`sel)
`case 0:
ZERO
`breaksw
`case 1:
ONE
`breaksw
`case 2:
TWO
`breaksw
`default:
OTHER
`breaksw
`endswitch
)",
                            "switch_basic.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"TWO"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`switch falls back to default", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`let sel = 7
`switch (`sel)
`case 0:
ZERO
`breaksw
`default:
OTHER
`breaksw
`endswitch
)",
                            "switch_default.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"OTHER"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`switch falls through without `breaksw", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`switch (1)
`case 0:
ZERO
`breaksw
`case 1:
ONE
`case 2:
TWO
`breaksw
`default:
OTHER
`endswitch
)",
                            "switch_fallthrough.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"ONE", "TWO"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`switch stops after `breaksw", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`switch (1)
`case 1:
ONE
`breaksw
`case 2:
TWO
`breaksw
`default:
OTHER
`endswitch
)",
                            "switch_break.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"ONE"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("nested `switch statements", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`switch (1)
`case 1:
outer
`switch (0)
`case 0:
inner
`breaksw
`default:
inner_default
`endswitch
after
`breaksw
`default:
nope
`endswitch
)",
                            "switch_nested.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"outer", "inner", "after"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`switch evaluates macro case values", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`define A 3
`switch (`A)
`case `A:
matched
`breaksw
`default:
nope
`endswitch
)",
                            "switch_macros.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"matched"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`case outside `switch is diagnosed", "[mhdl-pp]") {
  PreprocessFixture fixture("`case 1:\nA\n", "switch_unbalanced.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"A"});
  CHECK(fixture.hasDiag(slang::diag::MetaHDLUnbalancedDirective));
}

TEST_CASE("`breaksw inside a MetaHDL `if does not desynchronize `switch", "[mhdl-pp]") {
  // Slicing has to track MetaHDL `if nesting: otherwise the `breaksw truncates
  // the case body in the middle of the `if, and the replayed `if runs past the
  // `endswitch looking for its `endif and discards the rest of the file.
  PreprocessFixture fixture(R"(`let X = 1
`switch (1)
`case 1:
ONE
`if `X
`breaksw
`endif
AFTER_IF
`breaksw
`default:
OTHER
`endswitch
CODE_AFTER_SWITCH
)",
                            "switch_if_break.mhdl");
  CHECK(fixture.rawTexts() ==
        std::vector<std::string>{"ONE", "AFTER_IF", "CODE_AFTER_SWITCH"});
  CHECK_FALSE(fixture.hasDiag(slang::diag::MetaHDLMissingEndDirective));
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("nested `if `case labels stay inside the `switch body", "[mhdl-pp]") {
  PreprocessFixture fixture(R"(`switch (1)
`case 1:
`if 0
`case 99:
NOPE
`endif
MATCHED
`breaksw
`default:
OTHER
`endswitch
AFTER
)",
                            "switch_if_case.mhdl");
  // The nested label is not a switch label and is dropped with the untaken `if.
  CHECK(fixture.rawTexts() == std::vector<std::string>{"MATCHED", "AFTER"});
  CHECK(fixture.diagnostics().empty());
}

TEST_CASE("`let expansion locations point back to the definition", "[mhdl-pp]") {
  std::string text = "`let x = 5\nvalue = `x;\n";
  PreprocessFixture fixture(text, "loc.mhdl");
  auto tokens = fixture.tokens();
  REQUIRE(tokens.size() == 4);
  REQUIRE(tokens[2].rawText() == "5");

  auto& sm = fixture.sourceManager();
  CHECK(sm.isMacroLoc(tokens[2].location()));
  CHECK(sm.getExpansionRange(tokens[2].location()).start().offset() == text.find("`x"));
  CHECK(sm.getFullyOriginalLoc(tokens[2].location()).offset() == text.find("5"));
}

TEST_CASE("negative `let values expand as minus plus magnitude", "[mhdl-pp]") {
  PreprocessFixture fixture("`let n = -3\nv = `n ;\n", "let_negative.mhdl");
  CHECK(fixture.rawTexts() == std::vector<std::string>{"v", "=", "-", "3", ";"});
  CHECK(fixture.diagnostics().empty());
}
