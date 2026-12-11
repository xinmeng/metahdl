#pragma once

#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include "mhdlc/input_resolver.hh"
#include "mhdlc/module_db.hh"
#include "slang/parsing/Parser.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/text/SourceManager.h"
#include "slang/util/Bag.h"
#include "slang/util/BumpAllocator.h"

namespace mhdlc::test {

/// Parses MetaHDL source text in memory with the .mhdl dialect enabled.
class MetaHDLParser {
public:
  explicit MetaHDLParser(std::string_view text, std::string_view name = "infer.mhdl") {
    buffer_ = sourceManager_.assignText(name, text);
    preprocessor_ = std::make_unique<slang::parsing::Preprocessor>(
        sourceManager_, alloc_, diagnostics_, slang::Bag{});
    preprocessor_->pushSource(buffer_);
    slang::Bag options;
    options.set(slang::parsing::ParserOptions{.metaHDLMode = true});
    parser_ = std::make_unique<slang::parsing::Parser>(*preprocessor_, options);
  }

  /// Parses the text once and returns its single MetaHDL module body.
  slang::syntax::MetaHDLModuleSyntax& module() {
    if (!parsed_)
      parse();
    if (!module_)
      throw std::runtime_error("source text did not produce a MetaHDL module");
    return *module_;
  }

  slang::syntax::CompilationUnitSyntax& compilationUnit() {
    if (!parsed_)
      parse();
    return *unit_;
  }

  const slang::Diagnostics& diagnostics() const { return diagnostics_; }
  bool hasErrors() const {
    for (const auto& diag : diagnostics_) {
      if (diag.isError())
        return true;
    }
    return false;
  }

  std::string diagnosticSummary() const {
    std::string result;
    for (const auto& diag : diagnostics_) {
      result += slang::toString(diag.code);
      result += "@";
      result += std::to_string(diag.location.offset());
      result += " ";
    }
    return result;
  }

  MetaHDLParser(const MetaHDLParser&) = delete;
  MetaHDLParser& operator=(const MetaHDLParser&) = delete;

private:
  void parse() {
    parsed_ = true;
    unit_ = &parser_->parseMetaHDLCompilationUnit();
    if (unit_->members.size() == 1 &&
        unit_->members[0]->kind == slang::syntax::SyntaxKind::MetaHDLModule)
      module_ = &unit_->members[0]->as<slang::syntax::MetaHDLModuleSyntax>();
  }

  slang::SourceManager sourceManager_;
  slang::BumpAllocator alloc_;
  slang::Diagnostics diagnostics_;
  slang::SourceBuffer buffer_;
  std::unique_ptr<slang::parsing::Preprocessor> preprocessor_;
  std::unique_ptr<slang::parsing::Parser> parser_;
  slang::syntax::CompilationUnitSyntax* unit_ = nullptr;
  slang::syntax::MetaHDLModuleSyntax* module_ = nullptr;
  bool parsed_ = false;
};

/// Parses an expression by wrapping it in `assign __mhdlc_probe = <expr>;`.
class ExpressionParser {
public:
  explicit ExpressionParser(std::string_view expression) :
      parser_("assign __mhdlc_probe = " + std::string(expression) + ";\n",
              "expr.mhdl") {
    auto& module = parser_.module();
    if (module.members.empty() ||
        module.members[0]->kind != slang::syntax::SyntaxKind::ContinuousAssign) {
      throw std::runtime_error("expression did not parse as a continuous assign");
    }
    auto& assign = module.members[0]->as<slang::syntax::ContinuousAssignSyntax>();
    if (assign.assignments.empty())
      throw std::runtime_error("expression produced no assignment");
    auto& assignment =
        assign.assignments[0]->as<slang::syntax::BinaryExpressionSyntax>();
    expr_ = assignment.right;
  }

  const slang::syntax::ExpressionSyntax& expression() const { return *expr_; }
  const slang::Diagnostics& diagnostics() const { return parser_.diagnostics(); }

private:
  MetaHDLParser parser_;
  const slang::syntax::ExpressionSyntax* expr_ = nullptr;
};

/// Owns an InputResolver + ModuleDB indexed over the test fixtures.
class InferFixture {
public:
  InferFixture() :
      resolver_(MHDLC_FIXTURE_DIR, {}, {}, /* firstWins */ false),
      db_(resolver_) {
    resolver_.scan();
  }

  mhdlc::ModuleDB& db() { return db_; }

private:
  mhdlc::InputResolver resolver_;
  mhdlc::ModuleDB db_;
};

inline std::string fixturePath(std::string_view relative) {
  return std::string(MHDLC_FIXTURE_DIR) + "/" + std::string(relative);
}

} // namespace mhdlc::test
