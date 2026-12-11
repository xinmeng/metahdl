#include "mhdlc/ib_parser.hh"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "slang/diagnostics/DiagnosticEngine.h"
#include "slang/parsing/Preprocessor.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang/text/SourceManager.h"
#include "slang/util/Bag.h"

namespace mhdlc {
namespace {

using namespace slang;
using namespace slang::syntax;

std::string stripWhitespace(std::string text) {
  text.erase(std::remove_if(text.begin(), text.end(),
                            [](unsigned char c) { return std::isspace(c) != 0; }),
             text.end());
  return text;
}

std::string trim(std::string text) {
  auto notSpace = [](unsigned char c) { return std::isspace(c) == 0; };
  auto begin = std::find_if(text.begin(), text.end(), notSpace);
  auto end = std::find_if(text.rbegin(), text.rend(), notSpace).base();
  if (begin >= end)
    return {};
  return std::string(begin, end);
}

/// Returns the raw source text of a range; empty for macro or multi-buffer ranges.
std::string rawText(const SourceManager& sourceManager, SourceRange range) {
  auto start = range.start();
  auto end = range.end();
  if (!start.valid() || start.buffer() != end.buffer())
    return {};

  std::string_view buffer = sourceManager.getSourceText(start.buffer());
  const size_t begin = start.offset();
  const size_t last = end.offset();
  if (begin > buffer.size() || last > buffer.size() || last < begin)
    return {};
  return std::string(buffer.substr(begin, last - begin));
}

/// Concatenates the raw text of every token below @a node. Used when a syntax
/// range spans preprocessor buffers (macro-expanded widths): there is no single
/// source substring to copy, so the expanded token text is rebuilt instead.
std::string tokenText(const SyntaxNode& node) {
  std::string text;
  for (uint32_t i = 0; i < node.getChildCount(); ++i) {
    if (const SyntaxNode* child = node.childNode(i)) {
      text += tokenText(*child);
      continue;
    }
    const parsing::Token token = node.childToken(i);
    if (!token.isMissing())
      text += token.rawText();
  }
  return text;
}

std::string rawText(const SourceManager& sourceManager, const SyntaxNode& node) {
  std::string text = rawText(sourceManager, node.sourceRange());
  if (text.empty())
    text = tokenText(node);
  return text;
}

PortDir directionOf(const parsing::Token& token) {
  switch (token.kind) {
    case parsing::TokenKind::InputKeyword:
      return PortDir::Input;
    case parsing::TokenKind::OutputKeyword:
      return PortDir::Output;
    case parsing::TokenKind::InOutKeyword:
    case parsing::TokenKind::RefKeyword:
      return PortDir::Inout;
    default:
      return PortDir::Input;
  }
}

std::string dimensionText(const SourceManager& sourceManager,
                          const VariableDimensionSyntax& dim) {
  if (!dim.specifier)
    return {};
  return stripWhitespace(rawText(sourceManager, *dim.specifier));
}

std::string firstDimensionText(const SourceManager& sourceManager,
                               const SyntaxList<VariableDimensionSyntax>& dims) {
  if (dims.empty())
    return {};
  return dimensionText(sourceManager, **dims.begin());
}

/// Extracted packed width of one IB port.
struct PackedWidthInfo {
  /// Range text without brackets. Multiple simple ranges are joined as
  /// `a:b][c:d` so the caller can wrap the whole thing in one `[ ... ]`.
  std::string text;
  /// True when the declared type (or one of its dimensions) cannot be reduced
  /// to simple ranges; the connection width is then unknown, not 1 bit.
  bool unknown = false;
};

PackedWidthInfo packedDimensions(const SourceManager& sourceManager,
                                 const SyntaxList<VariableDimensionSyntax>& dims) {
  PackedWidthInfo result;
  if (dims.empty())
    return result;

  std::string joined;
  for (const auto* dim : dims) {
    if (!dim || !dim->specifier ||
        dim->specifier->kind != SyntaxKind::RangeDimensionSpecifier) {
      result.unknown = true;
      return result;
    }
    const SelectorSyntax* selector =
        dim->specifier->as<RangeDimensionSpecifierSyntax>().selector;
    if (!selector || !RangeSelectSyntax::isKind(selector->kind)) {
      result.unknown = true;
      return result;
    }
    if (!joined.empty())
      joined += "][";
    joined += dimensionText(sourceManager, *dim);
  }
  result.text = std::move(joined);
  return result;
}

/// Packed range text of a predefined integer keyword without packed
/// dimensions. `logic`/`bit`/`reg` stay scalar (empty text); the sized
/// keywords carry their real width so instance connections are not silently
/// narrowed to 1 bit.
std::string predefinedIntegerRange(parsing::TokenKind keyword) {
  switch (keyword) {
    case parsing::TokenKind::ByteKeyword:
      return "7:0";
    case parsing::TokenKind::ShortIntKeyword:
      return "15:0";
    case parsing::TokenKind::IntKeyword:
    case parsing::TokenKind::IntegerKeyword:
      return "31:0";
    case parsing::TokenKind::LongIntKeyword:
    case parsing::TokenKind::TimeKeyword:
      return "63:0";
    default:
      return {};
  }
}

/// Width of an IB port declaration.
///
/// Every simple packed dimension is kept (multi-dimensional packed arrays are
/// multiplied by evalRangeText); a non-simple dimension or an unresolved type
/// marks the width unknown instead of silently keeping only the first
/// dimension.
PackedWidthInfo packedWidth(const SourceManager& sourceManager, const DataTypeSyntax& type) {
  if (IntegerTypeSyntax::isKind(type.kind)) {
    const auto& integer = type.as<IntegerTypeSyntax>();
    PackedWidthInfo result = packedDimensions(sourceManager, integer.dimensions);
    if (integer.dimensions.empty())
      result.text = predefinedIntegerRange(integer.keyword.kind);
    return result;
  }

  switch (type.kind) {
    case SyntaxKind::ImplicitType:
      return packedDimensions(sourceManager, type.as<ImplicitTypeSyntax>().dimensions);
    case SyntaxKind::StructType:
    case SyntaxKind::UnionType: {
      PackedWidthInfo result;
      result.unknown = true;
      result.text = firstDimensionText(sourceManager,
                                       type.as<StructUnionTypeSyntax>().dimensions);
      return result;
    }
    case SyntaxKind::EnumType: {
      PackedWidthInfo result;
      result.unknown = true;
      result.text = firstDimensionText(sourceManager, type.as<EnumTypeSyntax>().dimensions);
      return result;
    }
    case SyntaxKind::NamedType: {
      // A packed dimension on a named type is parsed as part of the type name,
      // e.g. `byte_t [3:0] x`. The type itself is unresolved in M1.
      PackedWidthInfo result;
      result.unknown = true;
      auto& name = *type.as<NamedTypeSyntax>().name;
      if (name.kind != SyntaxKind::IdentifierSelectName)
        return result;
      auto& selectName = name.as<IdentifierSelectNameSyntax>();
      if (selectName.selectors.empty())
        return result;
      const auto* select = *selectName.selectors.begin();
      if (!select->selector)
        return result;
      result.text = stripWhitespace(rawText(sourceManager, *select->selector));
      return result;
    }
    default: {
      PackedWidthInfo result;
      result.unknown = true;
      return result;
    }
  }
}

std::string typeTextOf(const SourceManager& sourceManager, const DataTypeSyntax& type) {
  switch (type.kind) {
    case SyntaxKind::ImplicitType: {
      auto& implicit = type.as<ImplicitTypeSyntax>();
      return implicit.signing ? std::string(implicit.signing.valueText()) : std::string();
    }
    case SyntaxKind::NamedType: {
      auto& name = *type.as<NamedTypeSyntax>().name;
      if (name.kind == SyntaxKind::IdentifierSelectName)
        return std::string(name.as<IdentifierSelectNameSyntax>().identifier.valueText());
      return stripWhitespace(rawText(sourceManager, name));
    }
    default:
      break;
  }

  if (IntegerTypeSyntax::isKind(type.kind))
    return std::string(type.as<IntegerTypeSyntax>().keyword.valueText());
  if (KeywordTypeSyntax::isKind(type.kind))
    return std::string(type.as<KeywordTypeSyntax>().keyword.valueText());

  // Struct / union / enum / virtual interface and friends: keep the source
  // text but drop the trailing packed dimensions (reported via widthExpr).
  if (type.kind == SyntaxKind::StructType || type.kind == SyntaxKind::UnionType ||
      type.kind == SyntaxKind::EnumType) {
    const SyntaxList<VariableDimensionSyntax>* dims = nullptr;
    if (type.kind == SyntaxKind::EnumType)
      dims = &type.as<EnumTypeSyntax>().dimensions;
    else
      dims = &type.as<StructUnionTypeSyntax>().dimensions;
    if (!dims->empty()) {
      SourceRange range{type.sourceRange().start(), (*dims->begin())->sourceRange().start()};
      return trim(rawText(sourceManager, range));
    }
  }
  return trim(rawText(sourceManager, type));
}

bool isEmptyImplicitType(const DataTypeSyntax& type) {
  if (type.kind != SyntaxKind::ImplicitType)
    return false;
  auto& implicit = type.as<ImplicitTypeSyntax>();
  return !implicit.signing && implicit.dimensions.empty();
}

struct PortHeaderInfo {
  const DataTypeSyntax* dataType = nullptr;
  bool hasDirection = false;
  bool hasVarKeyword = false;
  PortDir direction = PortDir::Input;
  bool isInterface = false;
  std::string interfaceName;
  std::string modport;
};

PortHeaderInfo analyzeHeader(const PortHeaderSyntax& header) {
  PortHeaderInfo info;
  switch (header.kind) {
    case SyntaxKind::NetPortHeader: {
      auto& net = header.as<NetPortHeaderSyntax>();
      info.hasDirection = static_cast<bool>(net.direction);
      info.direction = directionOf(net.direction);
      info.dataType = net.dataType;
      break;
    }
    case SyntaxKind::VariablePortHeader: {
      auto& var = header.as<VariablePortHeaderSyntax>();
      info.hasDirection = static_cast<bool>(var.direction);
      info.hasVarKeyword = static_cast<bool>(var.varKeyword);
      info.direction = directionOf(var.direction);
      info.dataType = var.dataType;
      break;
    }
    case SyntaxKind::InterfacePortHeader: {
      auto& intf = header.as<InterfacePortHeaderSyntax>();
      info.isInterface = true;
      if (intf.nameOrKeyword.kind != parsing::TokenKind::InterfaceKeyword)
        info.interfaceName = std::string(intf.nameOrKeyword.valueText());
      if (intf.modport)
        info.modport = std::string(intf.modport->member.valueText());
      break;
    }
    default:
      break;
  }
  return info;
}

void appendParams(const SourceManager& sourceManager,
                  const ParameterDeclarationBaseSyntax& parameter,
                  std::vector<ParamInfo>& params) {
  if (parameter.kind == SyntaxKind::ParameterDeclaration) {
    for (auto declarator : parameter.as<ParameterDeclarationSyntax>().declarators) {
      ParamInfo info;
      info.name = std::string(declarator->name.valueText());
      if (declarator->initializer)
        info.defaultExpr = trim(rawText(sourceManager, *declarator->initializer->expr));
      params.push_back(std::move(info));
    }
  }
  else if (parameter.kind == SyntaxKind::TypeParameterDeclaration) {
    for (auto assignment : parameter.as<TypeParameterDeclarationSyntax>().declarators) {
      ParamInfo info;
      info.name = std::string(assignment->name.valueText());
      if (assignment->assignment)
        info.defaultExpr = trim(rawText(sourceManager, *assignment->assignment->type));
      params.push_back(std::move(info));
    }
  }
}

void appendPortExpression(const PortExpressionSyntax& expr, std::vector<PortInfo>& ports) {
  switch (expr.kind) {
    case SyntaxKind::PortReference: {
      PortInfo port;
      port.name = std::string(expr.as<PortReferenceSyntax>().name.valueText());
      ports.push_back(std::move(port));
      break;
    }
    case SyntaxKind::PortConcatenation:
      for (auto reference : expr.as<PortConcatenationSyntax>().references)
        appendPortExpression(*reference, ports);
      break;
    default:
      break;
  }
}

void appendAnsiPort(const SourceManager& sourceManager, const MemberSyntax& member,
                    PortDir& currentDirection, std::string& lastTypeText,
                    std::string& lastWidth, bool& lastWidthUnknown,
                    std::vector<PortInfo>& ports) {
  PortInfo port;
  switch (member.kind) {
    case SyntaxKind::ImplicitAnsiPort: {
      auto& ansiPort = member.as<ImplicitAnsiPortSyntax>();
      port.name = std::string(ansiPort.declarator->name.valueText());
      auto header = analyzeHeader(*ansiPort.header);
      if (header.isInterface) {
        port.dir = PortDir::Interface;
        port.typeText = std::move(header.interfaceName);
        port.modport = std::move(header.modport);
        break;
      }
      if (header.hasDirection)
        currentDirection = header.direction;
      port.dir = currentDirection;

      const DataTypeSyntax& type = *header.dataType;
      if (isEmptyImplicitType(type) && !header.hasDirection && !header.hasVarKeyword) {
        // A port inherits the previous port's kind and type only when direction,
        // `var`, and the data type are all omitted; otherwise it is 1-bit logic.
        port.typeText = lastTypeText;
        port.widthExpr = lastWidth;
        port.widthUnknown = lastWidthUnknown;
      }
      else {
        port.typeText = typeTextOf(sourceManager, type);
        const PackedWidthInfo width = packedWidth(sourceManager, type);
        port.widthExpr = width.text;
        port.widthUnknown = width.unknown;
        lastTypeText = port.typeText;
        lastWidth = port.widthExpr;
        lastWidthUnknown = port.widthUnknown;
      }
      break;
    }
    case SyntaxKind::ExplicitAnsiPort: {
      auto& explicitPort = member.as<ExplicitAnsiPortSyntax>();
      port.name = std::string(explicitPort.name.valueText());
      if (explicitPort.direction)
        currentDirection = directionOf(explicitPort.direction);
      port.dir = currentDirection;
      break;
    }
    default:
      return;
  }
  ports.push_back(std::move(port));
}

void applyPortDeclarations(const SourceManager& sourceManager, const ModuleDeclarationSyntax& module,
                           std::vector<PortInfo>& ports) {
  struct DeclaredPort {
    PortDir dir = PortDir::Input;
    std::string typeText;
    std::string width;
    bool widthUnknown = false;
  };
  std::unordered_map<std::string, DeclaredPort> declared;
  for (auto member : module.members) {
    if (member->kind != SyntaxKind::PortDeclaration)
      continue;
    auto& declaration = member->as<PortDeclarationSyntax>();
    auto header = analyzeHeader(*declaration.header);
    if (header.isInterface) {
      for (auto declarator : declaration.declarators) {
        declared[std::string(declarator->name.valueText())] = {
            PortDir::Interface, header.interfaceName, {}, false};
      }
      continue;
    }
    if (!header.dataType)
      continue;
    const std::string typeText = typeTextOf(sourceManager, *header.dataType);
    const PackedWidthInfo width = packedWidth(sourceManager, *header.dataType);
    for (auto declarator : declaration.declarators) {
      declared[std::string(declarator->name.valueText())] = {
          header.direction, typeText, width.text, width.unknown};
    }
  }

  for (auto& port : ports) {
    auto it = declared.find(port.name);
    if (it == declared.end())
      continue;
    port.dir = it->second.dir;
    port.typeText = it->second.typeText;
    port.widthExpr = it->second.width;
    port.widthUnknown = it->second.widthUnknown;
  }
}

ModuleInterface buildInterface(const SourceManager& sourceManager,
                               const ModuleDeclarationSyntax& module, const std::string& path) {
  ModuleInterface result;
  result.name = std::string(module.header->name.valueText());
  result.sourcePath = path;

  if (module.header->parameters) {
    for (auto declaration : module.header->parameters->declarations)
      appendParams(sourceManager, *declaration, result.params);
  }
  for (auto member : module.members) {
    if (member->kind == SyntaxKind::ParameterDeclarationStatement)
      appendParams(sourceManager,
                   *member->as<ParameterDeclarationStatementSyntax>().parameter, result.params);
  }

  const PortListSyntax* portList = module.header->ports;
  const bool ansi = portList && portList->kind == SyntaxKind::AnsiPortList;
  if (ansi) {
    PortDir currentDirection = PortDir::Input;
    std::string lastTypeText;
    std::string lastWidth;
    bool lastWidthUnknown = false;
    for (auto port : portList->as<AnsiPortListSyntax>().ports)
      appendAnsiPort(sourceManager, *port, currentDirection, lastTypeText, lastWidth,
                     lastWidthUnknown, result.ports);
  }
  else if (portList && portList->kind == SyntaxKind::NonAnsiPortList) {
    for (auto port : portList->as<NonAnsiPortListSyntax>().ports) {
      if (port->kind == SyntaxKind::ImplicitNonAnsiPort)
        appendPortExpression(*port->as<ImplicitNonAnsiPortSyntax>().expr, result.ports);
      else if (port->kind == SyntaxKind::ExplicitNonAnsiPort) {
        PortInfo info;
        info.name = std::string(port->as<ExplicitNonAnsiPortSyntax>().name.valueText());
        result.ports.push_back(std::move(info));
      }
    }
    applyPortDeclarations(sourceManager, module, result.ports);
  }
  else {
    // No port list at all (`module foo;`): only body declarations exist.
    applyPortDeclarations(sourceManager, module, result.ports);
  }

  return result;
}

} // namespace

std::vector<ModuleInterface> parseIbInterfaces(
    const std::string& path, const std::vector<std::string>& includePaths,
    const std::vector<std::string>& defines) {
  SourceManager sourceManager;
  Bag options;
  parsing::PreprocessorOptions preprocessorOptions;
  preprocessorOptions.predefines = defines;
  for (const auto& include : includePaths)
    preprocessorOptions.additionalIncludePaths.emplace_back(include);
  options.set(preprocessorOptions);

  auto treeOrError = SyntaxTree::fromFile(path, sourceManager, options);
  if (!treeOrError) {
    throw std::runtime_error("cannot read source file '" + path +
                             "': " + treeOrError.error().first.message());
  }
  auto tree = *treeOrError;

  std::string errors;
  DiagnosticEngine engine(sourceManager);
  for (const auto& diagnostic : tree->diagnostics()) {
    if (diagnostic.isError())
      errors += engine.formatMessage(diagnostic);
  }
  if (!errors.empty())
    throw std::runtime_error(errors);

  std::vector<ModuleInterface> result;
  for (auto member : tree->root().as<CompilationUnitSyntax>().members) {
    if (member->kind != SyntaxKind::ModuleDeclaration)
      continue;
    result.push_back(
        buildInterface(sourceManager, member->as<ModuleDeclarationSyntax>(), path));
  }
  return result;
}

ModuleInterface parseIbInterface(const std::string& path, std::string_view moduleName,
                                 const std::vector<std::string>& includePaths,
                                 const std::vector<std::string>& defines) {
  for (auto& interface : parseIbInterfaces(path, includePaths, defines)) {
    if (interface.name == moduleName)
      return std::move(interface);
  }
  throw std::runtime_error("module '" + std::string(moduleName) + "' not found in '" +
                           path + "'");
}

} // namespace mhdlc
