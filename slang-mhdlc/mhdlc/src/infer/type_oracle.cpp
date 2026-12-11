#include "mhdlc/infer/type_oracle.hh"

#include <algorithm>
#include <exception>
#include <memory>
#include <string>

#include "slang/ast/Compilation.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/InstanceSymbols.h"
#include "slang/ast/symbols/ValueSymbol.h"
#include "slang/ast/types/Type.h"
#include "slang/diagnostics/Diagnostics.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"
#include "slang/util/Bag.h"

namespace mhdlc::infer {
namespace {

using namespace slang;

std::string rangeOf(const WidthExpr& width) {
  if (width.isUnknown())
    return "31:0";
  if (width.isConstant() && width.value == 1)
    return {};
  return widthRangeText(width);
}

std::string tentativeText(const TentativeDecl& decl) {
  const std::string range = rangeOf(decl.width);
  if (range.empty())
    return "  logic " + decl.name + ";\n";
  return "  logic [" + range + "] " + decl.name + ";\n";
}

OracleResult elaborate(std::string_view text, const std::vector<std::string>& names) {
  OracleResult result;

  auto sourceManager = std::make_shared<SourceManager>();
  auto tree = syntax::SyntaxTree::fromFileInMemory(text, *sourceManager,
                                                   "mhdlc_oracle.sv");
  if (!tree) {
    result.error = "failed to create syntax tree";
    return result;
  }

  for (const auto& diagnostic : tree->diagnostics()) {
    if (diagnostic.isError()) {
      result.error = std::string(toString(diagnostic.code));
      return result;
    }
  }

  ast::CompilationOptions options;
  options.flags = ast::CompilationFlags::IgnoreUnknownModules |
                  ast::CompilationFlags::AllowTopLevelIfacePorts |
                  ast::CompilationFlags::AllowUseBeforeDeclare;
  options.errorLimit = 32;
  ast::Compilation compilation(options);
  compilation.addSyntaxTree(tree);

  const ast::RootSymbol& root = compilation.getRoot();
  for (const auto& diagnostic : compilation.getAllDiagnostics()) {
    if (diagnostic.isError()) {
      result.error = std::string(toString(diagnostic.code));
      return result;
    }
  }

  const std::vector<std::string> wanted(names.begin(), names.end());
  auto isWanted = [&](std::string_view name) {
    return std::find(wanted.begin(), wanted.end(), name) != wanted.end();
  };

  for (const auto* instance : root.topInstances) {
    if (!instance)
      continue;
    for (const auto& member : instance->body.members()) {
      if (!isWanted(member.name))
        continue;
      const auto* value = member.as_if<ast::ValueSymbol>();
      if (!value)
        continue;
      const ast::Type& type = value->getType();
      const auto width = type.getBitWidth();
      if (width != 0)
        result.widths[std::string(member.name)] = static_cast<int64_t>(width);
    }
  }

  result.ok = true;
  return result;
}

} // namespace

OracleResult TypeOracle::query(std::string_view moduleBody,
                               const std::vector<TentativeDecl>& tentative) const {
  std::string text;
  text += "module __mhdlc_oracle;\n";
  text += moduleBody;
  if (!text.empty() && text.back() != '\n')
    text += '\n';

  std::vector<TentativeDecl> sorted = tentative;
  std::sort(sorted.begin(), sorted.end(),
            [](const TentativeDecl& lhs, const TentativeDecl& rhs) {
              return lhs.name < rhs.name;
            });
  for (const auto& decl : sorted)
    text += tentativeText(decl);
  text += "endmodule\n";

  std::vector<std::string> names;
  names.reserve(sorted.size());
  for (const auto& decl : sorted)
    names.push_back(decl.name);
  return elaborate(text, names);
}

OracleResult TypeOracle::elaborateWidths(std::string_view moduleText,
                                         const std::vector<std::string>& names) {
  return elaborate(moduleText, names);
}

OracleResult TypeOracle::probeWidths(const std::vector<ProbeParam>& params,
                                     const std::vector<ProbeDecl>& decls) {
  std::string text = "module __mhdlc_probe;\n";
  for (const auto& param : params)
    text += "  parameter " + param.name + " = " + param.valueExpr + ";\n";

  std::vector<std::string> names;
  for (const auto& decl : decls) {
    const std::string probeName = "__mhdlc_probe_" + decl.name;
    if (decl.rangeText.empty())
      text += "  logic " + probeName + ";\n";
    else
      text += "  logic [" + decl.rangeText + "] " + probeName + ";\n";
    names.push_back(probeName);
  }
  text += "endmodule\n";

  OracleResult result = elaborate(text, names);
  if (!result.ok)
    return result;

  // Map the probe member names back to the caller's names.
  std::map<std::string, int64_t> widths;
  for (size_t i = 0; i < decls.size(); ++i) {
    auto it = result.widths.find(names[i]);
    if (it != result.widths.end())
      widths[decls[i].name] = it->second;
  }
  result.widths = std::move(widths);
  return result;
}

} // namespace mhdlc::infer
