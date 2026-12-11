#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "slang/diagnostics/PreprocessorDiags.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/text/SourceManager.h"
#include "slang/util/BumpAllocator.h"

namespace {

using slang::BumpAllocator;
using slang::Diagnostics;
using slang::SourceManager;
using slang::parsing::Preprocessor;
using slang::parsing::Token;
using slang::parsing::TokenKind;

/// Owns the slang objects needed to preprocess one in-memory buffer.
class PreprocessFixture {
public:
  PreprocessFixture(std::string_view text, std::string_view name, bool useLineDirective = false) {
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
