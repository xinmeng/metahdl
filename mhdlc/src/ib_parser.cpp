#include "mhdlc/ib_parser.hh"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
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

/// True when a token below @a node was produced in a buffer other than
/// @a buffer, i.e. the node contains a macro expansion.
bool tokenLeavesBuffer(const SyntaxNode& node, slang::BufferID buffer) {
  for (uint32_t i = 0; i < node.getChildCount(); ++i) {
    if (const SyntaxNode* child = node.childNode(i)) {
      if (tokenLeavesBuffer(*child, buffer))
        return true;
      continue;
    }
    const parsing::Token token = node.childToken(i);
    if (!token.isMissing() && token.location().buffer() != buffer)
      return true;
  }
  return false;
}

std::string rawText(const SourceManager& sourceManager, const SyntaxNode& node) {
  const SourceRange range = node.sourceRange();
  std::string text;
  // A range can start and end in the source file and still hold the tokens of
  // a macro expansion in between. Its raw substring would keep the unexpanded
  // macro usage, so such a node is rebuilt from the expanded tokens.
  if (range.start().valid() && !tokenLeavesBuffer(node, range.start().buffer()))
    text = rawText(sourceManager, range);
  if (text.empty())
    text = tokenText(node);
  return text;
}

/// A source region whose parse errors make the extracted interface unreliable.
///
/// IB extraction needs the module header (name, parameters, ports), package
/// declarations (typedefs), typedef declarations, and interface declarations
/// (ports and modports). Errors outside these regions belong to a module or
/// interface body: vendors ship concatenated RTL files and bodies with macros
/// the parser cannot handle, but those bodies do not contribute to the
/// interface, so their errors are ignored.
struct ProtectedRange {
  SourceRange range;
  /// Syntax node that owns @a range. Parser recovery inserts missing tokens
  /// into the owning node; that is used to tell a malformed declaration from a
  /// diagnostic that merely points at the next declaration's first token.
  const SyntaxNode* owner = nullptr;
};

bool hasMissingTokens(const SyntaxNode& node) {
  for (uint32_t i = 0; i < node.getChildCount(); ++i) {
    if (const SyntaxNode* child = node.childNode(i)) {
      if (hasMissingTokens(*child))
        return true;
      continue;
    }
    if (node.childToken(i).isMissing())
      return true;
  }
  return false;
}

void collectProtectedRanges(const CompilationUnitSyntax& root,
                            std::vector<ProtectedRange>& ranges) {
  auto addTypedefs = [&ranges](const SyntaxList<MemberSyntax>& members) {
    for (auto member : members) {
      if (member->kind == SyntaxKind::TypedefDeclaration ||
          member->kind == SyntaxKind::ForwardTypedefDeclaration)
        ranges.push_back(ProtectedRange{member->sourceRange(), member});
    }
  };

  for (auto member : root.members) {
    switch (member->kind) {
      case SyntaxKind::ModuleDeclaration: {
        // Only the header is protected. Body parameters are still read when
        // the body happens to parse, but a broken body must not invalidate the
        // header ports.
        const auto& declaration = member->as<ModuleDeclarationSyntax>();
        ranges.push_back(
            ProtectedRange{declaration.header->sourceRange(), declaration.header.get()});
        addTypedefs(declaration.members);
        break;
      }
      case SyntaxKind::InterfaceDeclaration:
      case SyntaxKind::PackageDeclaration:
        // Interfaces carry ports and modports in their body; packages carry
        // the typedefs type resolution relies on. Their whole declaration is
        // therefore as load-bearing as a module header.
        ranges.push_back(ProtectedRange{member->sourceRange(), member});
        break;
      case SyntaxKind::TypedefDeclaration:
      case SyntaxKind::ForwardTypedefDeclaration:
        ranges.push_back(ProtectedRange{member->sourceRange(), member});
        break;
      default:
        break;
    }
  }
}

/// Returns true when @a location is inside @a range, including its first
/// character. Preprocessor buffers (includes and macro expansions) are mapped
/// back into the compilation-unit space so an error in a header include stays
/// attributed to the header.
bool rangeContains(const SourceManager& sourceManager, SourceRange range,
                   SourceLocation location) {
  if (!location.valid() || !range.start().valid() || !range.end().valid())
    return false;
  const auto beforeStart =
      sourceManager.isBeforeInCompilationUnit(location, range.start());
  if (!beforeStart || *beforeStart)
    return false;
  const auto beforeEnd =
      sourceManager.isBeforeInCompilationUnit(location, range.end());
  return !beforeEnd || *beforeEnd;
}

bool isProtectedDiagnostic(const SourceManager& sourceManager,
                           const std::vector<ProtectedRange>& ranges,
                           SourceLocation location) {
  // A diagnostic without a source location cannot be attributed to a body;
  // keep it fatal rather than silently dropping a possible header error.
  if (!location.valid())
    return true;
  for (const auto& entry : ranges) {
    if (!rangeContains(sourceManager, entry.range, location))
      continue;
    // A diagnostic exactly at the first token is the recovery point for the
    // preceding bad member (slang anchors a missing token at the next token it
    // does not consume). When the declaration itself has no missing tokens the
    // error belongs to that junk, e.g. the `==ttar==` separators in
    // vendor-concatenated IP that immediately precede the next `module`. Keep
    // it fatal when the declaration is genuinely incomplete.
    if (location == entry.range.start() && entry.owner &&
        !hasMissingTokens(*entry.owner))
      continue;
    return true;
  }
  return false;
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

constexpr int MaxResolveDepth = 32;
constexpr int MaxConstDepth = 32;

/// Parses unsigned literal digits in @a base, skipping `_` separators.
std::optional<int64_t> parseDigits(std::string_view text, int base) {
  std::string digits;
  for (char c : text) {
    if (c != '_')
      digits.push_back(c);
  }
  if (digits.empty())
    return std::nullopt;
  if (base == 10) {
    try {
      return std::stoll(digits);
    }
    catch (...) {
      return std::nullopt;
    }
  }

  int64_t value = 0;
  for (char c : digits) {
    int digit = 0;
    if (c >= '0' && c <= '9')
      digit = c - '0';
    else if (c >= 'a' && c <= 'f')
      digit = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F')
      digit = c - 'A' + 10;
    else
      return std::nullopt; // x, z, ?
    if (digit >= base)
      return std::nullopt;
    if (value > (std::numeric_limits<int64_t>::max() - digit) / base)
      return std::nullopt;
    value = value * base + digit;
  }
  return value;
}

std::optional<int64_t> literalInteger(const ExpressionSyntax& expr) {
  switch (expr.kind) {
    case SyntaxKind::IntegerLiteralExpression:
      return parseDigits(expr.as<LiteralExpressionSyntax>().literal.rawText(), 10);
    case SyntaxKind::IntegerVectorExpression: {
      auto& literal = expr.as<IntegerVectorExpressionSyntax>();
      const std::string_view baseText = literal.base.rawText();
      if (baseText.empty())
        return std::nullopt;
      int base = 10;
      switch (std::tolower(static_cast<unsigned char>(baseText.back()))) {
        case 'b':
          base = 2;
          break;
        case 'o':
          base = 8;
          break;
        case 'd':
          base = 10;
          break;
        case 'h':
          base = 16;
          break;
        default:
          return std::nullopt;
      }
      return parseDigits(literal.value.rawText(), base);
    }
    case SyntaxKind::UnbasedUnsizedLiteralExpression: {
      const std::string_view text =
          expr.as<LiteralExpressionSyntax>().literal.rawText();
      return text.find('1') != std::string_view::npos ? 1 : 0;
    }
    default:
      return std::nullopt;
  }
}

/// Folds an expression made only of integer literals and arithmetic operators.
/// Identifiers, macros, and calls stay unresolved: a symbolic endpoint must
/// never be guessed (spec §11 M2).
std::optional<int64_t> evalConstant(const ExpressionSyntax& expr, int depth) {
  if (depth > MaxConstDepth)
    return std::nullopt;
  if (auto literal = literalInteger(expr))
    return literal;

  switch (expr.kind) {
    case SyntaxKind::ParenthesizedExpression:
      return evalConstant(*expr.as<ParenthesizedExpressionSyntax>().expression,
                          depth + 1);
    case SyntaxKind::UnaryPlusExpression:
      return evalConstant(*expr.as<PrefixUnaryExpressionSyntax>().operand, depth + 1);
    case SyntaxKind::UnaryMinusExpression: {
      auto value =
          evalConstant(*expr.as<PrefixUnaryExpressionSyntax>().operand, depth + 1);
      if (!value || *value == std::numeric_limits<int64_t>::min())
        return std::nullopt;
      return -*value;
    }
    case SyntaxKind::UnaryBitwiseNotExpression: {
      auto value =
          evalConstant(*expr.as<PrefixUnaryExpressionSyntax>().operand, depth + 1);
      if (!value)
        return std::nullopt;
      return ~*value;
    }
    default:
      break;
  }

  if (!BinaryExpressionSyntax::isKind(expr.kind))
    return std::nullopt;
  auto& binary = expr.as<BinaryExpressionSyntax>();
  auto left = evalConstant(*binary.left, depth + 1);
  auto right = evalConstant(*binary.right, depth + 1);
  if (!left || !right)
    return std::nullopt;

  int64_t result = 0;
  switch (expr.kind) {
    case SyntaxKind::AddExpression:
      if (__builtin_add_overflow(*left, *right, &result))
        return std::nullopt;
      return result;
    case SyntaxKind::SubtractExpression:
      if (__builtin_sub_overflow(*left, *right, &result))
        return std::nullopt;
      return result;
    case SyntaxKind::MultiplyExpression:
      if (__builtin_mul_overflow(*left, *right, &result))
        return std::nullopt;
      return result;
    case SyntaxKind::DivideExpression:
      if (*right == 0 ||
          (*left == std::numeric_limits<int64_t>::min() && *right == -1))
        return std::nullopt;
      return *left / *right;
    case SyntaxKind::ModExpression:
      if (*right == 0 ||
          (*left == std::numeric_limits<int64_t>::min() && *right == -1))
        return std::nullopt;
      return *left % *right;
    case SyntaxKind::PowerExpression: {
      if (*right < 0)
        return std::nullopt;
      result = 1;
      int64_t factor = *left;
      int64_t exponent = *right;
      while (exponent > 0) {
        if (exponent & 1) {
          if (__builtin_mul_overflow(result, factor, &result))
            return std::nullopt;
        }
        exponent >>= 1;
        if (exponent > 0 && __builtin_mul_overflow(factor, factor, &factor))
          return std::nullopt;
      }
      return result;
    }
    default:
      return std::nullopt;
  }
}

/// Width of one `[a:b]` packed dimension; `[a+:b]`/`[a-:b]` and any
/// non-constant endpoint stay unresolved.
std::optional<int64_t> rangeWidth(const SelectorSyntax& selector) {
  if (selector.kind != SyntaxKind::SimpleRangeSelect)
    return std::nullopt;
  auto& range = selector.as<RangeSelectSyntax>();
  auto left = evalConstant(*range.left, 0);
  auto right = evalConstant(*range.right, 0);
  if (!left || !right)
    return std::nullopt;

  // Guard against absurd/overflowing bounds before computing the difference.
  constexpr int64_t Limit = int64_t{1} << 40;
  if (*left > Limit || *left < -Limit || *right > Limit || *right < -Limit)
    return std::nullopt;
  const int64_t width = (*left >= *right ? *left - *right : *right - *left) + 1;
  if (width <= 0 || width > Limit)
    return std::nullopt;
  return width;
}

std::optional<int64_t> dimensionWidth(const VariableDimensionSyntax& dim) {
  if (!dim.specifier ||
      dim.specifier->kind != SyntaxKind::RangeDimensionSpecifier)
    return std::nullopt;
  const SelectorSyntax* selector =
      dim.specifier->as<RangeDimensionSpecifierSyntax>().selector;
  if (!selector)
    return std::nullopt;
  return rangeWidth(*selector);
}

/// Packed range text of a data type, without brackets and with multiple
/// dimensions joined by `][` (the PortInfo.widthExpr convention).
///
/// Built from token text so macro-expanded ranges stay deterministic. An
/// unsupported dimension form yields empty text; callers keep the numeric
/// width unknown instead of inventing a range.
std::string packedRangeText(const DataTypeSyntax& type) {
  const SyntaxList<VariableDimensionSyntax>* dims = nullptr;
  if (IntegerTypeSyntax::isKind(type.kind))
    dims = &type.as<IntegerTypeSyntax>().dimensions;
  else {
    switch (type.kind) {
      case SyntaxKind::ImplicitType:
        dims = &type.as<ImplicitTypeSyntax>().dimensions;
        break;
      case SyntaxKind::StructType:
      case SyntaxKind::UnionType:
        dims = &type.as<StructUnionTypeSyntax>().dimensions;
        break;
      case SyntaxKind::EnumType:
        dims = &type.as<EnumTypeSyntax>().dimensions;
        break;
      case SyntaxKind::NamedType: {
        const NameSyntax& name = *type.as<NamedTypeSyntax>().name;
        if (name.kind != SyntaxKind::IdentifierSelectName)
          return {};
        std::string joined;
        for (const ElementSelectSyntax* select :
             name.as<IdentifierSelectNameSyntax>().selectors) {
          if (!select || !select->selector)
            return {};
          if (!joined.empty())
            joined += "][";
          joined += tokenText(*select->selector);
        }
        return joined;
      }
      default:
        return {};
    }
  }

  std::string joined;
  for (const VariableDimensionSyntax* dim : *dims) {
    if (!dim || !dim->specifier ||
        dim->specifier->kind != SyntaxKind::RangeDimensionSpecifier)
      return {};
    const SelectorSyntax* selector =
        dim->specifier->as<RangeDimensionSpecifierSyntax>().selector;
    if (!selector)
      return {};
    if (!joined.empty())
      joined += "][";
    joined += tokenText(*selector);
  }
  return joined;
}

int64_t keywordWidth(parsing::TokenKind keyword) {
  switch (keyword) {
    case parsing::TokenKind::ByteKeyword:
      return 8;
    case parsing::TokenKind::ShortIntKeyword:
      return 16;
    case parsing::TokenKind::IntKeyword:
    case parsing::TokenKind::IntegerKeyword:
      return 32;
    case parsing::TokenKind::LongIntKeyword:
    case parsing::TokenKind::TimeKeyword:
      return 64;
    default:
      return 1;
  }
}

/// Resolved packed width and kind of one type reference.
struct ResolvedWidth {
  std::string expr;
  bool unknown = true;
  IbTypeKind kind = IbTypeKind::Unknown;
  int64_t width = 0;
  /// Base-type width of an enum; 0 for every other kind.
  int64_t baseWidth = 0;
  /// Typedef name/package for a named type (empty for inline/keyword types).
  std::string typeName;
  std::string typePackage;
  /// Packed struct/union member layout in source order.
  std::vector<IbTypeMemberInfo> members;
  /// True when the resolved type is an unpacked struct/union (or an alias).
  bool unpacked = false;
  /// Canonical type identity: a non-alias typedef is itself; an alias resolves
  /// to its ultimate base; an inline record uses an identity relative to its
  /// owning type (`outer.field` or a declaration identity).
  std::string canonicalName;
  std::string canonicalPackage;
  /// True when packed dimensions/selectors are applied to an unpacked type.
  bool packedSelectorsOnUnpacked = false;
};

ResolvedWidth makeResolved(int64_t width, IbTypeKind kind) {
  ResolvedWidth result;
  result.kind = kind;
  if (width <= 0)
    return result;
  result.width = width;
  result.unknown = false;
  if (width > 1)
    result.expr = std::to_string(width - 1) + ":0";
  return result;
}

ResolvedWidth unknownOfKind(IbTypeKind kind) {
  ResolvedWidth result;
  result.kind = kind;
  return result;
}

/// Name resolution context: the owning package or module plus its imports.
struct ResolveScope {
  std::string package;
  std::string module;
  std::vector<std::string> wildcardImports;
  std::vector<std::pair<std::string, std::string>> itemImports;
};

struct TypeEntry {
  std::string name;
  std::string package;
  std::string module;
  const TypedefDeclarationSyntax* syntax = nullptr;
  ResolveScope scope;
  mutable int state = 0; // 0 unresolved, 1 resolving, 2 resolved
  mutable ResolvedWidth resolved;
};

class TypeTable {
public:
  void add(std::string name, std::string package, std::string module,
           const TypedefDeclarationSyntax& syntax, ResolveScope scope) {
    const size_t index = entries_.size();
    TypeEntry entry;
    entry.name = std::move(name);
    entry.package = std::move(package);
    entry.module = std::move(module);
    entry.syntax = &syntax;
    entry.scope = std::move(scope);
    entries_.push_back(std::move(entry));

    byName_[entries_.back().name].push_back(index);
    std::string key;
    if (!entries_.back().package.empty())
      key = entries_.back().package + "::" + entries_.back().name;
    else if (!entries_.back().module.empty())
      key = entries_.back().module + "::" + entries_.back().name;
    else
      key = "::" + entries_.back().name;
    byQualified_[std::move(key)].push_back(index);
  }

  size_t size() const { return entries_.size(); }
  const TypeEntry& entry(size_t index) const { return entries_[index]; }

  const std::vector<size_t>* findByName(std::string_view name) const {
    auto it = byName_.find(std::string(name));
    return it == byName_.end() ? nullptr : &it->second;
  }

  const std::vector<size_t>* findByQualified(std::string_view key) const {
    auto it = byQualified_.find(std::string(key));
    return it == byQualified_.end() ? nullptr : &it->second;
  }

private:
  std::vector<TypeEntry> entries_;
  std::unordered_map<std::string, std::vector<size_t>> byName_;
  std::unordered_map<std::string, std::vector<size_t>> byQualified_;
};

ResolvedWidth resolveDataType(const DataTypeSyntax& type, const TypeTable& table,
                              const ResolveScope& scope, int depth,
                              std::string_view ownerCanonical = {},
                              std::string_view ownerPackage = {});
size_t finalSelectorCount(const NameSyntax& name);

std::optional<size_t> uniqueIndex(const std::vector<size_t>* indices) {
  if (!indices || indices->size() != 1)
    return std::nullopt;
  return (*indices)[0];
}

/// Like uniqueIndex, but drops module-local typedefs owned by other modules:
/// an unqualified name in module A must not resolve through module B's local
/// typedefs.
std::optional<size_t> uniqueVisibleIndex(const std::vector<size_t>* indices,
                                         const TypeTable& table,
                                         const ResolveScope& scope) {
  if (!indices)
    return std::nullopt;
  std::optional<size_t> found;
  for (size_t index : *indices) {
    const TypeEntry& entry = table.entry(index);
    if (!entry.module.empty() && entry.module != scope.module)
      continue;
    if (found)
      return std::nullopt;
    found = index;
  }
  return found;
}

std::optional<size_t> findTypeEntry(const TypeTable& table, const ResolveScope& scope,
                                    std::string_view package, std::string_view name) {
  auto qualified = [&](std::string_view pkg) -> std::optional<size_t> {
    if (pkg.empty())
      return std::nullopt;
    std::string key(pkg);
    key += "::";
    key += name;
    return uniqueIndex(table.findByQualified(key));
  };

  // An explicit package qualifier is authoritative.
  if (!package.empty())
    return qualified(package);
  if (!scope.package.empty()) {
    if (auto found = qualified(scope.package))
      return found;
  }
  for (const auto& item : scope.itemImports) {
    if (item.second != name)
      continue;
    if (auto found = qualified(item.first))
      return found;
  }
  for (const auto& pkg : scope.wildcardImports) {
    if (auto found = qualified(pkg))
      return found;
  }
  if (!scope.module.empty()) {
    if (auto found = qualified(scope.module))
      return found;
  }
  return uniqueVisibleIndex(table.findByName(name), table, scope);
}

ResolvedWidth resolveEntry(const TypeTable& table, size_t index, int depth) {
  if (index >= table.size() || depth > MaxResolveDepth)
    return {};
  const TypeEntry& entry = table.entry(index);
  if (entry.state == 2)
    return entry.resolved;
  if (entry.state == 1)
    return {}; // typedef cycle

  entry.state = 1;
  // A bare alias (`typedef base_t alias_t;`) keeps the base's canonical
  // identity; any nominal definition (record, enum, vector, an alias with
  // packed selectors) owns its own identity and gives nested inline members
  // identities relative to it.
  const auto& bodyType = *entry.syntax->type;
  const bool bareAlias =
      bodyType.kind == SyntaxKind::NamedType &&
      finalSelectorCount(*bodyType.as<NamedTypeSyntax>().name) == 0 &&
      entry.syntax->dimensions.empty();
  // A module-local unpacked type is nominal per declaring module: the bare
  // spelling is not an identity, because another module may define the same
  // name with a different layout. Namespace it exactly like the local typedef
  // table does in the MetaHDL module. Package typedefs keep their package
  // identity; packed local typedefs keep the historical bare spelling.
  const bool unpackedRecord =
      !bareAlias &&
      (bodyType.kind == SyntaxKind::StructType ||
       bodyType.kind == SyntaxKind::UnionType) &&
      bodyType.as<StructUnionTypeSyntax>().packed.kind ==
          parsing::TokenKind::Unknown;
  const std::string ownerCanonical =
      bareAlias ? std::string()
                : (!entry.package.empty() || entry.module.empty() ||
                           !unpackedRecord
                       ? std::string(entry.name)
                       : "module:" + entry.module + "::" + entry.name);
  const std::string ownerPackage = bareAlias ? std::string() : entry.package;
  ResolvedWidth result =
      resolveDataType(bodyType, table, entry.scope, depth + 1, ownerCanonical,
                      ownerPackage);
  if (!bareAlias) {
    result.canonicalName = ownerCanonical;
    result.canonicalPackage = entry.package;
  }
  // Trailing typedef dimensions declare an unpacked type; M2 keeps those
  // symbolic instead of flattening them into a packed width.
  if (!entry.syntax->dimensions.empty()) {
    result.expr.clear();
    result.width = 0;
    result.unknown = true;
  }
  entry.resolved = result;
  entry.state = 2;
  return result;
}

struct NamedTypeParts {
  std::string package;
  std::string name;
  size_t selectorCount = 0;
  bool valid = false;
};

std::string finalIdentifier(const NameSyntax& name) {
  switch (name.kind) {
    case SyntaxKind::IdentifierName:
      return std::string(name.as<IdentifierNameSyntax>().identifier.valueText());
    case SyntaxKind::IdentifierSelectName:
      return std::string(
          name.as<IdentifierSelectNameSyntax>().identifier.valueText());
    case SyntaxKind::ScopedName:
      return finalIdentifier(*name.as<ScopedNameSyntax>().right);
    default:
      return {};
  }
}

size_t finalSelectorCount(const NameSyntax& name) {
  switch (name.kind) {
    case SyntaxKind::IdentifierName:
      return 0;
    case SyntaxKind::IdentifierSelectName:
      return name.as<IdentifierSelectNameSyntax>().selectors.size();
    case SyntaxKind::ScopedName:
      return finalSelectorCount(*name.as<ScopedNameSyntax>().right);
    default:
      return 1; // unknown name form: never treat it as dimensionless
  }
}

/// Packed selectors attached to the final identifier of a named type
/// (`byte_t [3:0]`); every selector multiplies the typedef width.
const SyntaxList<ElementSelectSyntax>* namedTypeSelectors(const NameSyntax& name) {
  switch (name.kind) {
    case SyntaxKind::IdentifierSelectName:
      return &name.as<IdentifierSelectNameSyntax>().selectors;
    case SyntaxKind::ScopedName:
      return namedTypeSelectors(*name.as<ScopedNameSyntax>().right);
    default:
      return nullptr;
  }
}

std::string leftmostIdentifier(const NameSyntax& name) {
  switch (name.kind) {
    case SyntaxKind::IdentifierName:
      return std::string(name.as<IdentifierNameSyntax>().identifier.valueText());
    case SyntaxKind::IdentifierSelectName:
      return std::string(
          name.as<IdentifierSelectNameSyntax>().identifier.valueText());
    case SyntaxKind::ScopedName:
      return leftmostIdentifier(*name.as<ScopedNameSyntax>().left);
    default:
      return {};
  }
}

NamedTypeParts splitNamedType(const NamedTypeSyntax& named) {
  NamedTypeParts parts;
  const NameSyntax& name = *named.name;
  parts.name = finalIdentifier(name);
  if (parts.name.empty())
    return parts;
  if (name.kind == SyntaxKind::ScopedName)
    parts.package = leftmostIdentifier(*name.as<ScopedNameSyntax>().left);
  parts.selectorCount = finalSelectorCount(name);
  parts.valid = true;
  return parts;
}

ResolvedWidth resolveStructUnion(const StructUnionTypeSyntax& type, IbTypeKind kind,
                                 const TypeTable& table, const ResolveScope& scope,
                                 int depth, std::string_view ownerCanonical,
                                 std::string_view ownerPackage) {
  ResolvedWidth result = unknownOfKind(kind);
  result.canonicalName = std::string(ownerCanonical);
  result.canonicalPackage = std::string(ownerPackage);
  // An unpacked struct/union has no packed layout, but the compiler still uses
  // the packed width rules (struct sum, union max) for inference; the unpacked
  // flag keeps packed-style selects and whole assignments rejected.
  result.unpacked = type.packed.kind == parsing::TokenKind::Unknown;
  bool anyUnpacked = result.unpacked;

  const bool hasPackedDimensions = !type.dimensions.empty();
  if (result.unpacked && hasPackedDimensions) {
    // Packed dimensions on an unpacked record are invalid SystemVerilog.
    result.packedSelectorsOnUnpacked = true;
    result.unpacked = anyUnpacked;
    return result;
  }
  int64_t total = 0;
  bool allKnown = true;
  bool invalidPacked = false;
  size_t groupIndex = 0;
  for (auto member : type.members) {
    if (!member || !member->type) {
      allKnown = false;
      ++groupIndex;
      continue;
    }
    std::string segment = "#" + std::to_string(groupIndex);
    for (auto declarator : member->declarators) {
      if (declarator && !declarator->name.isMissing() &&
          !declarator->name.valueText().empty()) {
        segment = std::string(declarator->name.valueText());
        break;
      }
    }
    std::string memberCanonical;
    if (!ownerCanonical.empty())
      memberCanonical = std::string(ownerCanonical) + "." + segment;
    const ResolvedWidth memberWidth =
        resolveDataType(*member->type, table, scope, depth + 1, memberCanonical,
                        ownerPackage);
    if (memberWidth.unpacked)
      anyUnpacked = true;
    if (memberWidth.packedSelectorsOnUnpacked)
      invalidPacked = true;
    bool unpackedMember = false;
    for (auto declarator : member->declarators) {
      if (declarator && !declarator->dimensions.empty()) {
        unpackedMember = true;
        break;
      }
    }

    const std::string rangeText = packedRangeText(*member->type);
    auto appendMember = [&](const DeclaratorSyntax* declarator) {
      IbTypeMemberInfo info;
      if (declarator)
        info.name = std::string(declarator->name.valueText());
      info.width = memberWidth.width;
      info.widthUnknown = memberWidth.unknown || unpackedMember;
      info.widthExpr = rangeText;
      if (info.widthExpr.empty() && !info.widthUnknown && info.width != 1)
        info.widthExpr = std::to_string(info.width - 1) + ":0";
      info.typeName = memberWidth.typeName;
      info.typePackage = memberWidth.typePackage;
      info.typeKind = memberWidth.kind;
      info.members = memberWidth.members;
      info.unpacked = memberWidth.unpacked;
      info.canonicalName = memberWidth.canonicalName;
      info.canonicalPackage = memberWidth.canonicalPackage;
      result.members.push_back(std::move(info));
    };
    const size_t declaratorCount = member->declarators.size();
    for (size_t i = 0; i < declaratorCount; ++i)
      appendMember(member->declarators[i]);
    if (declaratorCount == 0) {
      // A member without a declarator (malformed source) still contributes one
      // unnamed slot so the recorded layout never silently loses bits.
      appendMember(nullptr);
    }
    ++groupIndex;

    if (memberWidth.unknown || unpackedMember ||
        memberWidth.packedSelectorsOnUnpacked) {
      allKnown = false;
      continue;
    }
    if (kind == IbTypeKind::Union) {
      // A packed union is as wide as its widest member, not the sum.
      total = std::max(total, memberWidth.width);
      continue;
    }
    const int64_t count =
        declaratorCount == 0 ? 1 : static_cast<int64_t>(declaratorCount);
    int64_t product = 0;
    if (__builtin_mul_overflow(memberWidth.width, count, &product)) {
      allKnown = false;
      continue;
    }
    if (__builtin_add_overflow(total, product, &total)) {
      allKnown = false;
      continue;
    }
  }
  result.unpacked = anyUnpacked;
  result.packedSelectorsOnUnpacked = invalidPacked;
  if (hasPackedDimensions || !allKnown || total <= 0 || invalidPacked) {
    if (invalidPacked)
      result.members.clear();
    return result;
  }
  ResolvedWidth resolved = makeResolved(total, kind);
  resolved.members = std::move(result.members);
  resolved.unpacked = anyUnpacked;
  resolved.canonicalName = std::move(result.canonicalName);
  resolved.canonicalPackage = std::move(result.canonicalPackage);
  return resolved;
}

ResolvedWidth resolveNamedType(const NamedTypeSyntax& named, const TypeTable& table,
                               const ResolveScope& scope, int depth) {
  const NamedTypeParts parts = splitNamedType(named);
  if (!parts.valid)
    return {};
  auto index = findTypeEntry(table, scope, parts.package, parts.name);
  if (!index)
    return {};
  const TypeEntry& entry = table.entry(*index);
  ResolvedWidth result = resolveEntry(table, *index, depth + 1);
  result.typeName = entry.name;
  result.typePackage = entry.package;
  auto unknownResult = [&]() {
    ResolvedWidth unknown = unknownOfKind(result.kind);
    unknown.unpacked = result.unpacked;
    unknown.typeName = result.typeName;
    unknown.typePackage = result.typePackage;
    unknown.packedSelectorsOnUnpacked = result.packedSelectorsOnUnpacked;
    return unknown;
  };
  if (result.unknown) {
    result.expr.clear();
    result.width = 0;
    return result;
  }
  if (parts.selectorCount > 0) {
    if (result.unpacked) {
      // Packed dimensions/selectors on an unpacked struct/union are invalid
      // SystemVerilog; fail closed and record the reason for the consumer.
      ResolvedWidth invalid = unknownResult();
      invalid.expr.clear();
      invalid.width = 0;
      invalid.unknown = true;
      invalid.members.clear();
      invalid.canonicalName.clear();
      invalid.canonicalPackage.clear();
      invalid.packedSelectorsOnUnpacked = true;
      return invalid;
    }
    // Packed selectors on a named type declare a packed array of the typedef:
    // every selector multiplies the base width. Only constant range selectors
    // are resolvable here, and the element layout no longer describes the whole
    // reference, so the member table is dropped.
    const SyntaxList<ElementSelectSyntax>* selectors = namedTypeSelectors(*named.name);
    if (!selectors)
      return unknownResult();
    int64_t total = result.width;
    for (const ElementSelectSyntax* select : *selectors) {
      if (!select || !select->selector)
        return unknownResult();
      const std::optional<int64_t> width = rangeWidth(*select->selector);
      if (!width)
        return unknownResult();
      int64_t product = 0;
      if (__builtin_mul_overflow(total, *width, &product))
        return unknownResult();
      total = product;
    }
    ResolvedWidth scaled = makeResolved(total, result.kind);
    scaled.typeName = std::move(result.typeName);
    scaled.typePackage = std::move(result.typePackage);
    scaled.baseWidth = result.baseWidth;
    scaled.unpacked = result.unpacked;
    // Keep the element layout for member access on a selected element.
    scaled.members = std::move(result.members);
    // A packed array of a typedef has its own anonymous shape; it is not the
    // canonical identity of the base typedef.
    return scaled;
  }
  return result;
}

ResolvedWidth resolveDataType(const DataTypeSyntax& type, const TypeTable& table,
                              const ResolveScope& scope, int depth,
                              std::string_view ownerCanonical,
                              std::string_view ownerPackage) {
  if (depth > MaxResolveDepth)
    return {};

  if (IntegerTypeSyntax::isKind(type.kind)) {
    auto& integer = type.as<IntegerTypeSyntax>();
    if (integer.dimensions.empty())
      return makeResolved(keywordWidth(integer.keyword.kind), IbTypeKind::Integer);
    if (integer.dimensions.size() > 1)
      return unknownOfKind(IbTypeKind::Integer);
    auto width = dimensionWidth(**integer.dimensions.begin());
    if (!width)
      return unknownOfKind(IbTypeKind::Integer);
    return makeResolved(*width, IbTypeKind::Integer);
  }

  switch (type.kind) {
    case SyntaxKind::ImplicitType: {
      auto& implicit = type.as<ImplicitTypeSyntax>();
      if (implicit.dimensions.empty())
        return makeResolved(1, IbTypeKind::Integer);
      if (implicit.dimensions.size() > 1)
        return unknownOfKind(IbTypeKind::Integer);
      auto width = dimensionWidth(**implicit.dimensions.begin());
      if (!width)
        return unknownOfKind(IbTypeKind::Integer);
      return makeResolved(*width, IbTypeKind::Integer);
    }
    case SyntaxKind::StructType:
      return resolveStructUnion(type.as<StructUnionTypeSyntax>(), IbTypeKind::Struct,
                                table, scope, depth, ownerCanonical, ownerPackage);
    case SyntaxKind::UnionType:
      return resolveStructUnion(type.as<StructUnionTypeSyntax>(), IbTypeKind::Union,
                                table, scope, depth, ownerCanonical, ownerPackage);
    case SyntaxKind::EnumType: {
      auto& enumType = type.as<EnumTypeSyntax>();
      if (!enumType.dimensions.empty())
        return unknownOfKind(IbTypeKind::Enum);
      ResolvedWidth result;
      if (!enumType.baseType) {
        result = makeResolved(32, IbTypeKind::Enum);
        result.baseWidth = 32;
      }
      else {
        ResolvedWidth base =
            resolveDataType(*enumType.baseType, table, scope, depth + 1);
        if (base.unknown)
          return unknownOfKind(IbTypeKind::Enum);
        result = makeResolved(base.width, IbTypeKind::Enum);
        result.baseWidth = base.width;
      }
      result.canonicalName = std::string(ownerCanonical);
      result.canonicalPackage = std::string(ownerPackage);
      return result;
    }
    case SyntaxKind::NamedType:
      return resolveNamedType(type.as<NamedTypeSyntax>(), table, scope, depth);
    default:
      return {};
  }
}

void appendImportItems(const PackageImportDeclarationSyntax& declaration,
                       ResolveScope& scope) {
  for (auto item : declaration.items) {
    const std::string package(item->package.valueText());
    if (package.empty())
      continue;
    if (item->item.kind == parsing::TokenKind::Star) {
      scope.wildcardImports.push_back(package);
      continue;
    }
    const std::string name(item->item.valueText());
    if (!name.empty())
      scope.itemImports.emplace_back(package, name);
  }
}

void appendImports(const SyntaxList<PackageImportDeclarationSyntax>& imports,
                   ResolveScope& scope) {
  for (auto declaration : imports)
    appendImportItems(*declaration, scope);
}

void appendBodyImports(const SyntaxList<MemberSyntax>& members, ResolveScope& scope) {
  for (auto member : members) {
    if (member->kind == SyntaxKind::PackageImportDeclaration)
      appendImportItems(member->as<PackageImportDeclarationSyntax>(), scope);
  }
}

ResolveScope packageScope(const ModuleDeclarationSyntax& package) {
  ResolveScope scope;
  scope.package = std::string(package.header->name.valueText());
  appendImports(package.header->imports, scope);
  appendBodyImports(package.members, scope);
  return scope;
}

ResolveScope moduleScope(const ModuleDeclarationSyntax& module) {
  ResolveScope scope;
  scope.module = std::string(module.header->name.valueText());
  appendImports(module.header->imports, scope);
  appendBodyImports(module.members, scope);
  return scope;
}

void addPackageTypes(TypeTable& table, const ModuleDeclarationSyntax& package) {
  const ResolveScope scope = packageScope(package);
  for (auto member : package.members) {
    if (member->kind != SyntaxKind::TypedefDeclaration)
      continue;
    auto& declaration = member->as<TypedefDeclarationSyntax>();
    const std::string name(declaration.name.valueText());
    if (name.empty())
      continue;
    table.add(name, scope.package, {}, declaration, scope);
  }
}

void addModuleTypes(TypeTable& table, const ModuleDeclarationSyntax& module) {
  const ResolveScope scope = moduleScope(module);
  for (auto member : module.members) {
    if (member->kind != SyntaxKind::TypedefDeclaration)
      continue;
    auto& declaration = member->as<TypedefDeclarationSyntax>();
    const std::string name(declaration.name.valueText());
    if (name.empty())
      continue;
    table.add(name, {}, scope.module, declaration, scope);
  }
}

IbTypeInfo typeInfoOf(const TypeTable& table, size_t index) {
  const TypeEntry& entry = table.entry(index);
  const ResolvedWidth resolved = resolveEntry(table, index, 0);
  IbTypeInfo info;
  info.name = entry.name;
  info.package = entry.package;
  info.widthExpr = resolved.expr;
  info.widthUnknown = resolved.unknown;
  info.kind = resolved.kind;
  info.width = resolved.width;
  info.unpacked = resolved.unpacked;
  if (resolved.kind == IbTypeKind::Enum)
    info.baseWidth = resolved.baseWidth != 0 ? resolved.baseWidth : resolved.width;
  info.members = resolved.members;
  info.canonicalName =
      resolved.canonicalName.empty() ? info.name : resolved.canonicalName;
  info.canonicalPackage = resolved.canonicalPackage;
  info.packedSelectorsOnUnpacked = resolved.packedSelectorsOnUnpacked;
  return info;
}

void appendParams(const SourceManager& sourceManager,
                  const ParameterDeclarationBaseSyntax& parameter,
                  std::vector<ParamInfo>& params);

/// Declared data type of a data/net port header; null for an interface port.
const DataTypeSyntax* portHeaderDataType(const PortHeaderSyntax& header) {
  switch (header.kind) {
    case SyntaxKind::NetPortHeader:
      return header.as<NetPortHeaderSyntax>().dataType;
    case SyntaxKind::VariablePortHeader:
      return header.as<VariablePortHeaderSyntax>().dataType;
    default:
      return nullptr;
  }
}

/// Deterministic identity of an inline record/enum declared in a module or
/// interface port/signal list: tied to the owning declaration and the type
/// syntax offset, so one declaration shares it and separate ones differ.
std::string inlineIbTypeIdentity(const ResolveScope& scope,
                                 const DataTypeSyntax& type) {
  const slang::SourceLocation location = type.getFirstToken().location();
  const std::string owner =
      !scope.module.empty() ? scope.module : scope.package;
  return "#ib:" + owner + ":" +
         std::to_string(location.valid() ? location.offset() : 0);
}

/// Records the interface signals of one data/net/port declaration. The packed
/// width is resolved through the same type table as module ports; a type this
/// parser cannot reduce keeps @c widthUnknown so inference never invents a
/// width for `iface.member`.
void appendInterfaceSignals(const TypeTable& table, const ResolveScope& scope,
                            const DataTypeSyntax& type,
                            const SeparatedSyntaxList<DeclaratorSyntax>& declarators,
                            std::vector<IbInterfaceSignal>& signals) {
  const bool inlineRecord =
      type.kind == SyntaxKind::StructType || type.kind == SyntaxKind::UnionType ||
      type.kind == SyntaxKind::EnumType;
  const std::string inlineIdentity =
      inlineRecord ? inlineIbTypeIdentity(scope, type) : std::string();
  const bool namedRecord = type.kind == SyntaxKind::NamedType;
  const ResolvedWidth resolved =
      inlineRecord ? resolveDataType(type, table, scope, 0, inlineIdentity, {})
                   : resolveDataType(type, table, scope, 0);
  for (const auto* declarator : declarators) {
    if (!declarator)
      continue;
    const std::string name(declarator->name.valueText());
    if (name.empty())
      continue;
    IbInterfaceSignal signal;
    signal.name = name;
    signal.width = resolved.unknown ? 0 : resolved.width;
    signal.widthUnknown = resolved.unknown || signal.width <= 0;
    if (!signal.widthUnknown)
      signal.widthExpr = resolved.expr;
    signal.isTyped = namedRecord || inlineRecord;
    if (namedRecord) {
      const NamedTypeParts parts = splitNamedType(type.as<NamedTypeSyntax>());
      signal.typeName = resolved.typeName.empty() ? parts.name : resolved.typeName;
      signal.typePackage = resolved.typePackage;
    }
    signal.typeKind = resolved.kind;
    signal.unpacked = resolved.unpacked;
    signal.canonicalName = resolved.canonicalName;
    signal.canonicalPackage = resolved.canonicalPackage;
    if (inlineRecord && signal.canonicalName.empty())
      signal.canonicalName = inlineIdentity;
    signal.members = resolved.members;
    signal.packedSelectorsOnUnpacked = resolved.packedSelectorsOnUnpacked;
    signals.push_back(std::move(signal));
  }
}

/// Records the simple ports of one modport item. Clocking and import/export
/// subroutine lists are not signal accesses and are ignored.
IbModportInfo collectModport(const ModportItemSyntax& item) {
  IbModportInfo modport;
  modport.name = std::string(item.name.valueText());
  if (!item.ports)
    return modport;
  for (const auto* member : item.ports->ports) {
    if (!member || member->kind != SyntaxKind::ModportSimplePortList)
      continue;
    auto& list = member->as<ModportSimplePortListSyntax>();
    const PortDir dir = directionOf(list.direction);
    for (const auto* port : list.ports) {
      if (!port)
        continue;
      std::string name;
      if (port->kind == SyntaxKind::ModportNamedPort)
        name = std::string(port->as<ModportNamedPortSyntax>().name.valueText());
      else if (port->kind == SyntaxKind::ModportExplicitPort)
        name = std::string(port->as<ModportExplicitPortSyntax>().name.valueText());
      else
        continue;
      if (name.empty())
        continue;
      modport.ports.push_back(IbModportPortInfo{std::move(name), dir});
    }
  }
  return modport;
}

std::vector<IbInterfaceInfo> collectInterfaceInfos(
    const SourceManager& sourceManager,
    const std::vector<const ModuleDeclarationSyntax*>& declarations,
    const TypeTable& table, const std::string& path) {
  std::vector<IbInterfaceInfo> result;
  for (const auto* declaration : declarations) {
    IbInterfaceInfo info;
    info.name = std::string(declaration->header->name.valueText());
    // Interfaces pulled in through `include report the header file that
    // declares them; declarations in the root file keep the caller's path.
    const SourceLocation start = declaration->sourceRange().start();
    std::string_view headerPath;
    if (start.valid() &&
        sourceManager.getIncludedFrom(start.buffer()).valid())
      headerPath = sourceManager.getFileName(start);
    info.sourcePath = headerPath.empty() ? path : std::string(headerPath);
    if (declaration->header->parameters) {
      for (auto parameter : declaration->header->parameters->declarations)
        appendParams(sourceManager, *parameter, info.params);
    }
    const ResolveScope scope = moduleScope(*declaration);
    for (auto member : declaration->members) {
      switch (member->kind) {
        case SyntaxKind::ParameterDeclarationStatement:
          appendParams(
              sourceManager,
              *member->as<ParameterDeclarationStatementSyntax>().parameter,
              info.params);
          break;
        case SyntaxKind::DataDeclaration: {
          auto& decl = member->as<DataDeclarationSyntax>();
          if (decl.type)
            appendInterfaceSignals(table, scope, *decl.type, decl.declarators,
                                   info.signals);
          break;
        }
        case SyntaxKind::NetDeclaration: {
          auto& decl = member->as<NetDeclarationSyntax>();
          if (decl.type)
            appendInterfaceSignals(table, scope, *decl.type, decl.declarators,
                                   info.signals);
          break;
        }
        case SyntaxKind::PortDeclaration: {
          auto& decl = member->as<PortDeclarationSyntax>();
          if (const DataTypeSyntax* type = portHeaderDataType(*decl.header))
            appendInterfaceSignals(table, scope, *type, decl.declarators,
                                   info.signals);
          break;
        }
        case SyntaxKind::ModportDeclaration:
          for (auto item : member->as<ModportDeclarationSyntax>().items) {
            if (item)
              info.modports.push_back(collectModport(*item));
          }
          break;
        default:
          break;
      }
    }
    result.push_back(std::move(info));
  }
  return result;
}

/// Port type metadata extracted from one declared data type.
struct PortTypeMetadata {
  std::string typeText;
  std::string widthExpr;
  bool widthUnknown = false;
  bool isTyped = false;
  std::string typeName;
  std::string typePackage;
  IbTypeKind typeKind = IbTypeKind::Unknown;
  bool unpacked = false;
  std::string canonicalName;
  std::string canonicalPackage;
  std::vector<IbTypeMemberInfo> members;
  bool packedSelectorsOnUnpacked = false;
};

PortTypeMetadata resolvePortType(const SourceManager& sourceManager,
                                 const DataTypeSyntax& type, const TypeTable& table,
                                 const ResolveScope& scope) {
  PortTypeMetadata meta;
  meta.typeText = typeTextOf(sourceManager, type);

  switch (type.kind) {
    case SyntaxKind::NamedType: {
      const NamedTypeParts parts = splitNamedType(type.as<NamedTypeSyntax>());
      meta.isTyped = true;
      meta.typeName = parts.name;
      meta.typePackage = parts.package;
      if (!parts.valid) {
        meta.widthUnknown = true;
        return meta;
      }
      auto index = findTypeEntry(table, scope, parts.package, parts.name);
      if (!index) {
        meta.typeKind = IbTypeKind::Unknown;
        meta.widthUnknown = true;
        return meta;
      }
      // Resolve the whole type, including any packed selectors on the type
      // name: `byte_t [3:0]` is four copies of the typedef's packed width.
      const ResolvedWidth resolved = resolveDataType(type, table, scope, 0);
      meta.typePackage = table.entry(*index).package;
      meta.typeName = resolved.typeName.empty() ? parts.name : resolved.typeName;
      meta.typeKind = resolved.kind;
      meta.widthExpr = resolved.expr;
      meta.widthUnknown = resolved.unknown;
      meta.unpacked = resolved.unpacked;
      meta.canonicalName = resolved.canonicalName;
      meta.canonicalPackage = resolved.canonicalPackage;
      meta.members = resolved.members;
      meta.packedSelectorsOnUnpacked = resolved.packedSelectorsOnUnpacked;
      return meta;
    }
    case SyntaxKind::StructType:
    case SyntaxKind::UnionType:
    case SyntaxKind::EnumType: {
      const std::string inlineIdentity = inlineIbTypeIdentity(scope, type);
      const ResolvedWidth resolved =
          resolveDataType(type, table, scope, 0, inlineIdentity, {});
      meta.isTyped = true;
      meta.typeKind = resolved.kind;
      meta.widthExpr = resolved.expr;
      meta.widthUnknown = resolved.unknown;
      meta.unpacked = resolved.unpacked;
      meta.canonicalName =
          resolved.canonicalName.empty() ? inlineIdentity : resolved.canonicalName;
      meta.canonicalPackage = resolved.canonicalPackage;
      meta.members = resolved.members;
      meta.packedSelectorsOnUnpacked = resolved.packedSelectorsOnUnpacked;
      return meta;
    }
    default:
      break;
  }

  const PackedWidthInfo width = packedWidth(sourceManager, type);
  meta.widthExpr = width.text;
  meta.widthUnknown = width.unknown;
  return meta;
}

/// Unpacked dimensions after a declarator: inner range text without brackets.
///
/// Multiple simple ranges join exactly like packed dimensions, e.g.
/// `[3:0][7:0]` becomes `3:0][7:0`; emission wraps the whole run in one
/// bracket pair. An unsupported dimension (unsized/dynamic, associative, ...)
/// fails closed: no text is recorded and @a unknown is set.
void unpackedDimensions(const SourceManager& sourceManager,
                        const SyntaxList<VariableDimensionSyntax>& dims,
                        std::string& expr, bool& unknown) {
  if (dims.empty())
    return;
  std::string joined;
  for (const auto* dim : dims) {
    if (!dim || !dim->specifier ||
        dim->specifier->kind != SyntaxKind::RangeDimensionSpecifier) {
      unknown = true;
      return;
    }
    const SelectorSyntax* selector =
        dim->specifier->as<RangeDimensionSpecifierSyntax>().selector;
    if (!selector || selector->kind != SyntaxKind::SimpleRangeSelect) {
      unknown = true;
      return;
    }
    std::string text = stripWhitespace(rawText(sourceManager, *selector));
    if (text.empty()) {
      unknown = true;
      return;
    }
    if (!joined.empty())
      joined += "][";
    joined += std::move(text);
  }
  expr = std::move(joined);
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
                    const TypeTable& table, const ResolveScope& scope,
                    PortDir& currentDirection, PortTypeMetadata& lastType,
                    std::vector<PortInfo>& ports) {
  PortInfo port;
  switch (member.kind) {
    case SyntaxKind::ImplicitAnsiPort: {
      auto& ansiPort = member.as<ImplicitAnsiPortSyntax>();
      port.name = std::string(ansiPort.declarator->name.valueText());
      port.hasDefaultValue = static_cast<bool>(ansiPort.declarator->initializer);
      auto header = analyzeHeader(*ansiPort.header);
      if (header.isInterface) {
        port.dir = PortDir::Interface;
        port.typeText = header.interfaceName;
        port.typeName = header.interfaceName;
        port.modport = std::move(header.modport);
        unpackedDimensions(sourceManager, ansiPort.declarator->dimensions,
                           port.arrayDimExpr, port.arrayDimUnknown);
        break;
      }
      if (header.hasDirection)
        currentDirection = header.direction;
      port.dir = currentDirection;

      const DataTypeSyntax& type = *header.dataType;
      if (isEmptyImplicitType(type) && !header.hasDirection && !header.hasVarKeyword) {
        // A port inherits the previous port's kind and type only when direction,
        // `var`, and the data type are all omitted; otherwise it is 1-bit logic.
        port.typeText = lastType.typeText;
        port.widthExpr = lastType.widthExpr;
        port.widthUnknown = lastType.widthUnknown;
        port.isTyped = lastType.isTyped;
        port.typeName = lastType.typeName;
        port.typePackage = lastType.typePackage;
        port.typeKind = lastType.typeKind;
        port.typeUnpacked = lastType.unpacked;
        port.typeCanonicalName = lastType.canonicalName;
        port.typeCanonicalPackage = lastType.canonicalPackage;
        port.members = lastType.members;
        port.packedSelectorsOnUnpacked = lastType.packedSelectorsOnUnpacked;
      }
      else {
        PortTypeMetadata meta = resolvePortType(sourceManager, type, table, scope);
        port.typeText = meta.typeText;
        port.widthExpr = meta.widthExpr;
        port.widthUnknown = meta.widthUnknown;
        port.isTyped = meta.isTyped;
        port.typeName = meta.typeName;
        port.typePackage = meta.typePackage;
        port.typeKind = meta.typeKind;
        port.typeUnpacked = meta.unpacked;
        port.typeCanonicalName = meta.canonicalName;
        port.typeCanonicalPackage = meta.canonicalPackage;
        port.members = meta.members;
        port.packedSelectorsOnUnpacked = meta.packedSelectorsOnUnpacked;
        lastType = std::move(meta);
      }
      unpackedDimensions(sourceManager, ansiPort.declarator->dimensions,
                         port.arrayDimExpr, port.arrayDimUnknown);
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
                           const TypeTable& table, const ResolveScope& scope,
                           std::vector<PortInfo>& ports) {
  struct DeclaredPort {
    PortDir dir = PortDir::Input;
    PortTypeMetadata type;
    std::string modport;
    std::string arrayDimExpr;
    bool arrayDimUnknown = false;
    bool hasDefaultValue = false;
  };
  std::unordered_map<std::string, DeclaredPort> declared;
  for (auto member : module.members) {
    if (member->kind != SyntaxKind::PortDeclaration)
      continue;
    auto& declaration = member->as<PortDeclarationSyntax>();
    auto header = analyzeHeader(*declaration.header);
    if (header.isInterface) {
      for (auto declarator : declaration.declarators) {
        DeclaredPort info;
        info.dir = PortDir::Interface;
        info.type.typeText = header.interfaceName;
        info.type.typeName = header.interfaceName;
        info.modport = header.modport;
        unpackedDimensions(sourceManager, declarator->dimensions,
                           info.arrayDimExpr, info.arrayDimUnknown);
        declared[std::string(declarator->name.valueText())] = std::move(info);
      }
      continue;
    }
    if (!header.dataType)
      continue;
    PortTypeMetadata type =
        resolvePortType(sourceManager, *header.dataType, table, scope);
    for (auto declarator : declaration.declarators) {
      DeclaredPort info;
      info.dir = header.direction;
      info.type = type;
      info.hasDefaultValue = static_cast<bool>(declarator->initializer);
      unpackedDimensions(sourceManager, declarator->dimensions,
                         info.arrayDimExpr, info.arrayDimUnknown);
      declared[std::string(declarator->name.valueText())] = std::move(info);
    }
  }

  for (auto& port : ports) {
    auto it = declared.find(port.name);
    if (it == declared.end())
      continue;
    port.dir = it->second.dir;
    port.typeText = it->second.type.typeText;
    port.widthExpr = it->second.type.widthExpr;
    port.widthUnknown = it->second.type.widthUnknown;
    port.isTyped = it->second.type.isTyped;
    port.typeName = it->second.type.typeName;
    port.typePackage = it->second.type.typePackage;
    port.typeKind = it->second.type.typeKind;
    port.typeUnpacked = it->second.type.unpacked;
    port.typeCanonicalName = it->second.type.canonicalName;
    port.typeCanonicalPackage = it->second.type.canonicalPackage;
    port.members = it->second.type.members;
    port.packedSelectorsOnUnpacked =
        it->second.type.packedSelectorsOnUnpacked;
    port.modport = it->second.modport;
    port.hasDefaultValue = it->second.hasDefaultValue;
    port.arrayDimExpr = it->second.arrayDimExpr;
    port.arrayDimUnknown = it->second.arrayDimUnknown;
  }
}

ModuleInterface buildInterface(const SourceManager& sourceManager,
                               const ModuleDeclarationSyntax& module, const std::string& path,
                               const TypeTable& table,
                               const std::vector<IbInterfaceInfo>& interfaceDefs) {
  ModuleInterface result;
  result.name = std::string(module.header->name.valueText());
  result.sourcePath = path;
  result.interfaces = interfaceDefs;

  // Every package typedef in this compilation unit is visible to the module
  // (through imports); module-local typedefs stay scoped to their own module.
  for (size_t i = 0; i < table.size(); ++i) {
    const TypeEntry& entry = table.entry(i);
    if (!entry.package.empty())
      result.types.push_back(typeInfoOf(table, i));
  }
  for (size_t i = 0; i < table.size(); ++i) {
    const TypeEntry& entry = table.entry(i);
    if (entry.package.empty() && entry.module == result.name)
      result.types.push_back(typeInfoOf(table, i));
  }

  if (module.header->parameters) {
    for (auto declaration : module.header->parameters->declarations)
      appendParams(sourceManager, *declaration, result.params);
  }
  for (auto member : module.members) {
    if (member->kind == SyntaxKind::ParameterDeclarationStatement)
      appendParams(sourceManager,
                   *member->as<ParameterDeclarationStatementSyntax>().parameter, result.params);
  }

  const ResolveScope scope = moduleScope(module);
  const PortListSyntax* portList = module.header->ports;
  const bool ansi = portList && portList->kind == SyntaxKind::AnsiPortList;
  if (ansi) {
    PortDir currentDirection = PortDir::Input;
    PortTypeMetadata lastType;
    for (auto port : portList->as<AnsiPortListSyntax>().ports)
      appendAnsiPort(sourceManager, *port, table, scope, currentDirection, lastType,
                     result.ports);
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
    applyPortDeclarations(sourceManager, module, table, scope, result.ports);
  }
  else {
    // No port list at all (`module foo;`): only body declarations exist.
    applyPortDeclarations(sourceManager, module, table, scope, result.ports);
  }

  return result;
}

} // namespace

PackageTypes collectPackageTypes(const MetaHDLModuleSyntax& unit) {
  TypeTable table;
  for (auto* member : unit.members) {
    if (!member || member->kind != SyntaxKind::PackageDeclaration)
      continue;
    const auto& package = member->as<ModuleDeclarationSyntax>();
    if (package.header->name.valueText().empty())
      continue;
    addPackageTypes(table, package);
  }

  PackageTypes result;
  for (size_t i = 0; i < table.size(); ++i) {
    const TypeEntry& entry = table.entry(i);
    if (entry.package.empty())
      continue;
    result[entry.package][entry.name] = typeInfoOf(table, i);
  }
  return result;
}

std::vector<IbInterfaceInfo> collectUnitInterfaces(
    const MetaHDLModuleSyntax& unit, const SourceManager& sourceManager,
    const std::string& path) {
  TypeTable table;
  for (auto* member : unit.members) {
    if (!member || member->kind != SyntaxKind::PackageDeclaration)
      continue;
    const auto& package = member->as<ModuleDeclarationSyntax>();
    if (package.header->name.valueText().empty())
      continue;
    addPackageTypes(table, package);
  }

  // Compilation-unit-scope typedefs from included headers are visible to
  // interface signal widths (matching collectUnitTypes); typedefs declared by
  // the root `.mhdl` file itself stay module-local.
  ResolveScope scope;
  appendBodyImports(unit.members, scope);
  const std::string_view rootName(path);
  for (auto* member : unit.members) {
    if (!member || member->kind != SyntaxKind::TypedefDeclaration)
      continue;
    if (hasMissingTokens(*member))
      continue;
    const SourceLocation start = member->sourceRange().start();
    if (!start.valid() ||
        sourceManager.getRawFileName(start.buffer()) == rootName)
      continue;
    auto& declaration = member->as<TypedefDeclarationSyntax>();
    const std::string name(declaration.name.valueText());
    if (name.empty())
      continue;
    table.add(name, {}, {}, declaration, scope);
  }

  std::vector<const ModuleDeclarationSyntax*> interfaceDecls;
  for (auto* member : unit.members) {
    if (!member || member->kind != SyntaxKind::InterfaceDeclaration)
      continue;
    const auto& declaration = member->as<ModuleDeclarationSyntax>();
    if (declaration.header->name.valueText().empty() ||
        hasMissingTokens(*member))
      continue;
    interfaceDecls.push_back(&declaration);
  }
  for (const auto* interfaceDecl : interfaceDecls)
    addModuleTypes(table, *interfaceDecl);

  return collectInterfaceInfos(sourceManager, interfaceDecls, table, path);
}

std::vector<IbTypeInfo> collectUnitTypes(const MetaHDLModuleSyntax& unit,
                                         BufferID rootBuffer) {
  TypeTable table;
  for (auto* member : unit.members) {
    if (!member || member->kind != SyntaxKind::PackageDeclaration)
      continue;
    const auto& package = member->as<ModuleDeclarationSyntax>();
    if (package.header->name.valueText().empty())
      continue;
    addPackageTypes(table, package);
  }

  // Top-level imports from the included headers are visible to the global
  // typedefs, matching the compilation-unit scope they are declared in.
  ResolveScope scope;
  appendBodyImports(unit.members, scope);
  for (auto* member : unit.members) {
    if (!member || member->kind != SyntaxKind::TypedefDeclaration)
      continue;
    if (hasMissingTokens(*member))
      continue;
    const SourceLocation start = member->sourceRange().start();
    if (!start.valid() || start.buffer() == rootBuffer)
      continue;
    auto& declaration = member->as<TypedefDeclarationSyntax>();
    const std::string name(declaration.name.valueText());
    if (name.empty())
      continue;
    table.add(name, {}, {}, declaration, scope);
  }

  std::vector<IbTypeInfo> result;
  for (size_t i = 0; i < table.size(); ++i) {
    const TypeEntry& entry = table.entry(i);
    if (!entry.package.empty())
      continue;
    result.push_back(typeInfoOf(table, i));
  }
  return result;
}

IbFileContents parseIbFile(const std::string& path,
                           const std::vector<std::string>& includePaths,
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

  std::vector<const ModuleDeclarationSyntax*> modules;
  std::vector<const ModuleDeclarationSyntax*> interfaceDecls;
  for (auto member : tree->root().as<CompilationUnitSyntax>().members) {
    switch (member->kind) {
      case SyntaxKind::InterfaceDeclaration:
        interfaceDecls.push_back(&member->as<ModuleDeclarationSyntax>());
        break;
      case SyntaxKind::ModuleDeclaration:
        modules.push_back(&member->as<ModuleDeclarationSyntax>());
        break;
      default:
        break;
    }
  }

  std::vector<ProtectedRange> protectedRanges;
  collectProtectedRanges(tree->root().as<CompilationUnitSyntax>(), protectedRanges);

  std::string errors;
  DiagnosticEngine engine(sourceManager);
  for (const auto& diagnostic : tree->diagnostics()) {
    if (!diagnostic.isError())
      continue;
    if (isProtectedDiagnostic(sourceManager, protectedRanges, diagnostic.location))
      errors += engine.formatMessage(diagnostic);
  }
  // A header that recovery turned into a partial syntax node is unusable for
  // IB construction even if its diagnostic landed on the recovery token at the
  // declaration boundary. Do not silently return a truncated port list.
  for (const auto* module : modules) {
    if (module->header->name.isMissing() || hasMissingTokens(*module->header)) {
      errors += "malformed header for module '";
      errors += module->header->name.valueText();
      errors += "'";
    }
  }
  if (!errors.empty())
    throw std::runtime_error(errors);

  TypeTable table;
  std::vector<std::string> packageNames;
  for (auto member : tree->root().as<CompilationUnitSyntax>().members) {
    if (member->kind != SyntaxKind::PackageDeclaration)
      continue;
    const auto& package = member->as<ModuleDeclarationSyntax>();
    const std::string name(package.header->name.valueText());
    if (!name.empty())
      packageNames.push_back(name);
    addPackageTypes(table, package);
  }
  for (const auto* module : modules)
    addModuleTypes(table, *module);
  // Interface-local typedefs resolve like module-local ones; the entries stay
  // scoped to the interface name and never leak into a module.
  for (const auto* interfaceDecl : interfaceDecls)
    addModuleTypes(table, *interfaceDecl);

  const std::vector<IbInterfaceInfo> interfaceDefs =
      collectInterfaceInfos(sourceManager, interfaceDecls, table, path);

  IbFileContents result;
  result.interfaces = interfaceDefs;
  result.packages = std::move(packageNames);
  for (size_t i = 0; i < table.size(); ++i) {
    if (!table.entry(i).package.empty())
      result.types.push_back(typeInfoOf(table, i));
  }
  for (const auto* module : modules)
    result.modules.push_back(
        buildInterface(sourceManager, *module, path, table, interfaceDefs));
  return result;
}

std::vector<ModuleInterface> parseIbInterfaces(
    const std::string& path, const std::vector<std::string>& includePaths,
    const std::vector<std::string>& defines) {
  return parseIbFile(path, includePaths, defines).modules;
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
