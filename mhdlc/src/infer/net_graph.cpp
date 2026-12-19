#include "mhdlc/infer/net_graph.hh"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <utility>

#include <boost_regex.hpp>

#include "mhdlc/module_db.hh"
#include "mhdlc/infer/width.hh"
#include "slang/text/SourceManager.h"

namespace mhdlc::infer {
namespace {

using namespace slang;
using namespace slang::syntax;

ConnectionRuleStats gConnectionRuleStats;

const ModuleInterface* lookupModule(const ModuleDB& db, std::string_view name) {
  return const_cast<ModuleDB&>(db).find(name);
}

bool isAssignmentKind(SyntaxKind kind) {
  switch (kind) {
    case SyntaxKind::AssignmentExpression:
    case SyntaxKind::NonblockingAssignmentExpression:
    case SyntaxKind::AddAssignmentExpression:
    case SyntaxKind::SubtractAssignmentExpression:
    case SyntaxKind::MultiplyAssignmentExpression:
    case SyntaxKind::DivideAssignmentExpression:
    case SyntaxKind::ModAssignmentExpression:
    case SyntaxKind::AndAssignmentExpression:
    case SyntaxKind::OrAssignmentExpression:
    case SyntaxKind::XorAssignmentExpression:
    case SyntaxKind::LogicalLeftShiftAssignmentExpression:
    case SyntaxKind::LogicalRightShiftAssignmentExpression:
    case SyntaxKind::ArithmeticLeftShiftAssignmentExpression:
    case SyntaxKind::ArithmeticRightShiftAssignmentExpression:
      return true;
    default:
      return false;
  }
}

bool isCompoundAssignmentKind(SyntaxKind kind) {
  return isAssignmentKind(kind) && kind != SyntaxKind::AssignmentExpression &&
         kind != SyntaxKind::NonblockingAssignmentExpression;
}

bool isIncDecKind(SyntaxKind kind) {
  return kind == SyntaxKind::UnaryPreincrementExpression ||
         kind == SyntaxKind::UnaryPredecrementExpression ||
         kind == SyntaxKind::PostincrementExpression ||
         kind == SyntaxKind::PostdecrementExpression;
}

std::string tokenText(const parsing::Token& token) { return std::string(token.valueText()); }

/// Returns the source spelling of a MetaHDL rule token with the quotes removed
/// and `\"` unescaped.
///
/// `Token::valueText()` decodes Verilog escape sequences and silently drops the
/// backslash of an unknown one: the rule `"s/(.*)/\U$1/"` arrives as
/// `s/(.*)/U$1/` and a regex class such as `"s/foo_s\d//"` degrades to a
/// literal `d`. MetaHDL rules are not Verilog strings there: the legacy
/// frontend kept every escape except `\"` and the rules rely on that (case
/// markers and regex classes), so the rule text is taken from the raw token.
std::string ruleText(const parsing::Token& token) {
  std::string_view raw = token.rawText();
  // Unquoted tokens and triple-quoted (SV-2023) strings keep slang's decoded
  // text; MetaHDL rules are plain quoted strings.
  if (raw.size() < 2 || raw.front() != '"' || raw.back() != '"' ||
      raw.rfind("\"\"\"", 0) == 0)
    return tokenText(token);
  raw = raw.substr(1, raw.size() - 2);
  std::string result;
  result.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == '"') {
      result += '"';
      ++i;
      continue;
    }
    result += raw[i];
  }
  return result;
}

/// Extracts the base net of an lvalue-ish expression.
struct NetTarget {
  std::string name;
  bool plain = false;
  bool hasSlice = false;
};

NetTarget baseNet(const ExpressionSyntax& expr) {
  switch (expr.kind) {
    case SyntaxKind::IdentifierName:
      return {std::string(expr.as<IdentifierNameSyntax>().identifier.valueText()), true,
              false};
    case SyntaxKind::ParenthesizedExpression: {
      auto& paren = expr.as<ParenthesizedExpressionSyntax>();
      return baseNet(*paren.expression);
    }
    case SyntaxKind::IdentifierSelectName: {
      // slang parses `v[3:0]` as a select name rather than an element select.
      auto& selectName = expr.as<IdentifierSelectNameSyntax>();
      NetTarget target;
      target.name = std::string(selectName.identifier.valueText());
      target.hasSlice = !selectName.selectors.empty();
      target.plain = !target.hasSlice;
      return target;
    }
    case SyntaxKind::ElementSelectExpression: {
      auto& select = expr.as<ElementSelectExpressionSyntax>();
      NetTarget target = baseNet(*select.left);
      target.hasSlice = true;
      // A select on a non-identifier expression is not a plain net.
      return target;
    }
    case SyntaxKind::MemberAccessExpression: {
      auto& member = expr.as<MemberAccessExpressionSyntax>();
      NetTarget target = baseNet(*member.left);
      target.plain = false;
      target.hasSlice = true;
      return target;
    }
    default:
      return {};
  }
}

/// Builds the typed state recorded for one declaration.
TypeState declarationTypeState(const DeclIR& decl, const ModuleDB* db = nullptr) {
  TypeState state;
  state.isTyped = true;
  state.typeName = decl.typeName;
  state.typePackage = decl.typePackage;
  state.typeText = decl.typeText;
  state.typeKind = decl.typeKind;
  state.unpacked = decl.typeUnpacked;
  state.canonicalName = decl.typeCanonicalName;
  state.canonicalPackage = decl.typeCanonicalPackage;
  if (state.canonicalName.empty() && db && !decl.typeName.empty() &&
      !decl.typePackage.empty()) {
    if (const IbTypeInfo* info = db->findType(decl.typeName, decl.typePackage)) {
      state.typeKind = info->kind;
      state.unpacked = info->unpacked;
      state.canonicalName =
          info->canonicalName.empty() ? info->name : info->canonicalName;
      state.canonicalPackage =
          info->canonicalPackage.empty() ? info->package : info->canonicalPackage;
    }
  }
  return state;
}

/// Resolves a declared typed array selected by @a expr to its element type.
///
/// Only a chain of single-element bit selects consuming every declared packed
/// named selector and declarator unpacked dimension names one complete element.
/// Partial/range/member selects, scalar bases and undeclared bases return
/// nullopt.
std::optional<TypeState> declaredElementTypeImpl(const DeclIR& decl,
                                                 const ExpressionSyntax& expr,
                                                 const ModuleDB* db) {
  if (!decl.isTyped || decl.name.empty())
    return std::nullopt;

  std::vector<const ElementSelectSyntax*> selects;
  std::string baseName;
  if (expr.kind == SyntaxKind::IdentifierSelectName) {
    const auto& name = expr.as<IdentifierSelectNameSyntax>();
    baseName = std::string(name.identifier.valueText());
    for (const ElementSelectSyntax* select : name.selectors) {
      if (!select)
        return std::nullopt;
      selects.push_back(select);
    }
  }
  else if (expr.kind == SyntaxKind::ElementSelectExpression) {
    const ExpressionSyntax* base = &expr;
    while (base->kind == SyntaxKind::ElementSelectExpression) {
      const auto& select = base->as<ElementSelectExpressionSyntax>();
      if (!select.select)
        return std::nullopt;
      selects.push_back(select.select);
      base = select.left;
    }
    std::reverse(selects.begin(), selects.end());
    if (base->kind == SyntaxKind::IdentifierSelectName) {
      const auto& name = base->as<IdentifierSelectNameSyntax>();
      baseName = std::string(name.identifier.valueText());
      std::vector<const ElementSelectSyntax*> inner;
      for (const ElementSelectSyntax* select : name.selectors) {
        if (!select)
          return std::nullopt;
        inner.push_back(select);
      }
      selects.insert(selects.begin(), inner.begin(), inner.end());
    }
    else if (base->kind == SyntaxKind::IdentifierName) {
      baseName =
          std::string(base->as<IdentifierNameSyntax>().identifier.valueText());
    }
    else {
      return std::nullopt;
    }
  }
  else {
    return std::nullopt;
  }

  if (baseName != decl.name || selects.empty())
    return std::nullopt;
  for (const ElementSelectSyntax* select : selects) {
    if (!select || !select->selector ||
        select->selector->kind != SyntaxKind::BitSelect)
      return std::nullopt;
  }

  size_t dimensions = 0;
  if (decl.type) {
    if (const auto* packed = namedTypePackedSelectors(*decl.type))
      dimensions += packed->size();
  }
  if (decl.declarator) {
    dimensions += decl.declarator->dimensions.size();
  }
  else if (!decl.unpackedDimsText.empty()) {
    dimensions += static_cast<size_t>(std::count(decl.unpackedDimsText.begin(),
                                                 decl.unpackedDimsText.end(), '['));
  }
  if (dimensions == 0 || selects.size() != dimensions)
    return std::nullopt;

  return declarationTypeState(decl, db);
}

std::optional<TypeState> declaredElementType(const DeclIR& decl,
                                             const ExpressionSyntax& expr) {
  return declaredElementTypeImpl(decl, expr, nullptr);
}

[[maybe_unused]] std::optional<TypeState> declaredElementType(
    const DeclIR& decl, const ExpressionSyntax& expr, const ModuleDB& db) {
  return declaredElementTypeImpl(decl, expr, &db);
}

/// Returns true when the connection expression is a literal-like value.
bool isLiteralLike(const ExpressionSyntax& expr) {
  switch (expr.kind) {
    case SyntaxKind::IntegerLiteralExpression:
    case SyntaxKind::IntegerVectorExpression:
    case SyntaxKind::RealLiteralExpression:
    case SyntaxKind::TimeLiteralExpression:
    case SyntaxKind::StringLiteralExpression:
    case SyntaxKind::UnbasedUnsizedLiteralExpression:
    case SyntaxKind::NullLiteralExpression:
      return true;
    default:
      return false;
  }
}

bool startsWithDigit(std::string_view text) {
  return !text.empty() && std::isdigit(static_cast<unsigned char>(text.front())) != 0;
}

// Replacement strings use Boost.Regex Perl format syntax, which implements
// `$n`/`$&` capture references and the `\U`/`\L`/`\E` case markers natively.
/// Outcome of parsing one `s<delim>pattern<delim>replacement<delim>` rule.
enum class RegexRuleStatus { Ok, BadRule, BadRegex };

/// Parses and compiles a connection regex rule once per rule.
///
/// The regex is deliberately not built per connection: a large IP module can
/// have thousands of ports and a top can apply hundreds of rules, so compiling
/// here keeps the cost at rules + rule x connections instead of
/// rules x connections regex compilations.
RegexRuleStatus compileRegexRule(std::string_view rule, std::string& pattern,
                                 std::string& replacement, boost::regex& regex) {
  // Rules have the form s<delim>pattern<delim>replacement<delim>flags.
  if (rule.size() < 4 || rule[0] != 's')
    return RegexRuleStatus::BadRule;
  const char delim = rule[1];
  const size_t patternEnd = rule.find(delim, 2);
  if (patternEnd == std::string_view::npos)
    return RegexRuleStatus::BadRule;
  const size_t replacementEnd = rule.find(delim, patternEnd + 1);
  pattern = std::string(rule.substr(2, patternEnd - 2));
  replacement =
      std::string(rule.substr(patternEnd + 1, replacementEnd == std::string_view::npos
                                                   ? std::string_view::npos
                                                   : replacementEnd - patternEnd - 1));
  try {
    // `optimize` pays off because a rule is applied to every connection of an
    // instance: a large IP module can have thousands of ports while a top has
    // hundreds of rules.
    regex = boost::regex(pattern, boost::regex_constants::optimize);
  }
  catch (const boost::regex_error&) {
    return RegexRuleStatus::BadRegex;
  }
  return RegexRuleStatus::Ok;
}

void applyRegexRule(InstanceConnection& connection, const boost::regex& regex,
                    const std::string& replacement) {
  // `match_not_null` keeps a rule like `s/(.*)/.../` from also replacing the
  // empty match at the end of the name, which would append the replacement
  // text a second time (legacy did the same).
  // Most rules do not match most connection names on a large interface; the
  // search avoids building a replacement string for every non-match.
  if (!boost::regex_search(connection.netName, regex,
                           boost::regex_constants::match_not_null))
    return;
  const std::string replaced =
      boost::regex_replace(connection.netName, regex, replacement,
                           boost::regex_constants::match_not_null);
  if (replaced.empty()) {
    // Legacy drops the net when the rewrite is empty: the port stays
    // unconnected.
    connection.netName.clear();
    connection.constantText.clear();
    connection.plainNet = false;
    connection.explicitSlice = false;
    connection.unconnected = true;
    return;
  }
  if (startsWithDigit(replaced)) {
    // Numeric rewrites become constants instead of nets; keep the replaced
    // text so lowering prints `.port(1'b0)` rather than losing the connection.
    connection.netName.clear();
    connection.constantText = replaced;
    connection.plainNet = false;
    connection.explicitSlice = false;
    connection.unconnected = false;
    return;
  }
  connection.netName = replaced;
  connection.constantText.clear();
}

void applyRule(std::vector<InstanceConnection>& connections,
               const MetaHDLConnectionRuleSyntax& rule,
               std::vector<Diagnostic>& diagnostics,
               std::set<std::string>& reportedInvalidRules) {
  ++gConnectionRuleStats.rules;
  if (rule.regex) {
    const std::string text = ruleText(rule.regex);
    std::string pattern;
    std::string replacement;
    boost::regex regex;
    const RegexRuleStatus status =
        compileRegexRule(text, pattern, replacement, regex);
    if (status == RegexRuleStatus::Ok) {
      ++gConnectionRuleStats.regexCompiles;
    }
    else {
      // A malformed rule or bad pattern is a property of the rule, not of the
      // connections it would apply to: report it once per rule.
      if (reportedInvalidRules.insert(text).second) {
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.bad-connection-rule",
            status == RegexRuleStatus::BadRule
                ? "invalid connection regex rule '" + text + "'"
                : "invalid connection regex '" + pattern + "'",
            rule.regex.location()));
      }
      return;
    }
    for (auto& connection : connections) {
      if (connection.unconnected || connection.netName.empty() ||
          connection.direction == PortDir::Interface)
        continue;
      ++gConnectionRuleStats.applications;
      try {
        applyRegexRule(connection, regex, replacement);
      }
      catch (const boost::regex_error&) {
        // Compilation succeeded, but a runtime complexity/stack error can
        // still surface; report it at this connection and keep going like
        // the per-connection implementation did.
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.bad-connection-rule",
            "invalid connection regex '" + pattern + "'", connection.location));
      }
    }
    return;
  }
  const bool isPrefix = static_cast<bool>(rule.prefix);
  const std::string affix = isPrefix ? ruleText(rule.prefix) : ruleText(rule.suffix);
  for (auto& connection : connections) {
    if (connection.unconnected || connection.netName.empty() ||
        connection.direction == PortDir::Interface)
      continue;
    ++gConnectionRuleStats.applications;
    connection.netName = isPrefix ? affix + connection.netName
                                  : connection.netName + affix;
  }
}

} // namespace

ConnectionRuleStats connectionRuleStats() { return gConnectionRuleStats; }

void resetConnectionRuleStats() { gConnectionRuleStats = {}; }

const InterfaceReference* InterfaceAccessContext::find(std::string_view name) const {
  auto it = references.find(std::string(name));
  return it == references.end() ? nullptr : &it->second;
}

void InterfaceAccessContext::addInstance(std::string_view name,
                                         std::string_view interfaceType) {
  if (name.empty() || interfaceType.empty())
    return;
  references[std::string(name)] =
      InterfaceReference{std::string(interfaceType), std::string()};
}

void InterfaceAccessContext::addPort(std::string_view name,
                                     std::string_view interfaceType,
                                     std::string_view modport) {
  if (name.empty() || interfaceType.empty())
    return;
  references[std::string(name)] =
      InterfaceReference{std::string(interfaceType), std::string(modport)};
}

const IbInterfaceInfo* InterfaceAccessContext::definition(
    std::string_view interfaceType) const {
  if (!db || interfaceType.empty())
    return nullptr;
  const IbInterfaceInfo* found = db->findInterface(interfaceType);
  if (!found) {
    // Interface-only sources are indexed by their file stem; load the
    // definition on first use instead of guessing the member set.
    const_cast<ModuleDB&>(*db).find(interfaceType);
    found = db->findInterface(interfaceType);
  }
  return found;
}

void NetGraph::addDriver(std::string_view name, SourceLocation location,
                         const void* site, std::vector<BitInterval> bits) {
  Node& node = nodes_[std::string(name)];
  node.drivers.push_back(location);
  node.driverSites.push_back(site);
  node.driverBits.push_back(std::move(bits));
}

void NetGraph::addSink(std::string_view name, SourceLocation location) {
  Node& node = nodes_[std::string(name)];
  node.sinks.push_back(location);
}

const NetGraph::Node* NetGraph::find(std::string_view name) const {
  auto it = nodes_.find(std::string(name));
  return it == nodes_.end() ? nullptr : &it->second;
}

std::vector<ResolvedInstance> resolveInstances(const ModuleIR& ir, const ModuleDB& db,
                                               std::vector<Diagnostic>& diagnostics,
                                               const slang::SourceManager* sourceManager) {
  std::vector<ResolvedInstance> result;
  result.reserve(ir.instances.size());
  // Interface instances are not signals in the module scope; collect their
  // names so `.name` and `.*` can resolve a matching interface declaration.
  std::set<std::string> interfaceInstanceNames;
  for (const auto& candidate : ir.instances) {
    if (candidate.instanceName.empty())
      continue;
    if (!lookupModule(db, candidate.moduleName) &&
        db.findInterface(candidate.moduleName) != nullptr)
      interfaceInstanceNames.insert(candidate.instanceName);
  }
  const Scope* scope = ir.moduleScope.get();
  const auto hasDeclaration = [&](std::string_view name, PortDir direction) {
    if (direction == PortDir::Interface &&
        interfaceInstanceNames.contains(std::string(name)))
      return true;
    if (!scope)
      return false;
    const NameClass kind = scope->resolve(name);
    return kind == NameClass::ModuleSignal || kind == NameClass::Param;
  };
  const auto findPortInfo = [](const mhdlc::ModuleInterface& moduleInterface,
                               std::string_view portName) -> const mhdlc::PortInfo* {
    for (const auto& port : moduleInterface.ports) {
      if (port.name == portName)
        return &port;
    }
    return nullptr;
  };
  const auto tokenPresent = [](const slang::parsing::Token& token) {
    return !token.isMissing() && !token.rawText().empty();
  };
  const auto isImplicitNamed = [&](const MetaHDLInstanceConnectionSyntax& named) {
    return tokenPresent(named.dot) && !tokenPresent(named.openParen) &&
           !tokenPresent(named.closeParen) && named.expr == nullptr;
  };

  // Invalid rules are reported once per rule text within the module, however
  // many connections or instances encounter them.
  std::set<std::string> reportedInvalidRules;
  for (const auto& instance : ir.instances) {
    ResolvedInstance resolved;
    resolved.instance = &instance;
    resolved.interface = lookupModule(db, instance.moduleName);
    if (!resolved.interface) {
      // An interface instance resolves to no module; inference classifies it
      // separately (M2 Task 4) instead of reporting an unknown module.
      if (db.findInterface(instance.moduleName) == nullptr) {
        diagnostics.push_back(Diagnostic::warning(
            "mhdl::infer.unknown-module",
            "module '" + instance.moduleName + "' is not in the module database; "
            "instance connections are not inferred",
            instance.location));
      }
      result.push_back(std::move(resolved));
      continue;
    }

    for (const auto& port : resolved.interface->ports) {
      InstanceConnection connection;
      connection.portName = port.name;
      connection.direction = port.dir;
      connection.location = instance.location;
      if (instance.inGenerate) {
        // The instance was flattened out of a bare `generate ... endgenerate`
        // region that lowering prints verbatim, so it keeps SystemVerilog
        // connection semantics: only the connections written in the source
        // exist and every omitted port stays unconnected (no MetaHDL implicit
        // same-name connection). `ExplicitNamed` keeps interface ports out of
        // the legacy default-connection path as well.
        connection.unconnected = true;
        connection.usesDefault = port.hasDefaultValue;
        connection.kind = ConnectionKind::ExplicitNamed;
      }
      else if (port.dir == PortDir::Interface) {
        connection.unconnected = true;
      }
      else {
        connection.netName = port.name;
        connection.plainNet = true;
      }
      resolved.connections.push_back(std::move(connection));
    }

    if (instance.syntax) {
      // Validate the list shape before applying any item: mixing ordered and
      // named connections (including MetaHDL connection rules) or using `.*`
      // twice is illegal for the whole instance. Repeated named connections
      // (explicit `.port(...)` / `.port()` and implicit `.name`) are checked
      // below: identical actuals are benign and keep one connection, while
      // conflicting actuals invalidate the whole instance.
      bool hasOrdered = false;
      bool hasNamed = false;
      bool hasRule = false;
      size_t orderedItemCount = 0;
      size_t wildcardCount = 0;
      const MetaHDLWildcardConnectionSyntax* secondWildcard = nullptr;
      std::map<std::string, std::vector<const MetaHDLInstanceConnectionSyntax*>>
          namedOccurrences;
      std::vector<std::string> duplicatePortOrder;
      slang::SourceLocation mixLocation = instance.location;
      bool mixLocationSet = false;
      for (auto* item : instance.syntax->items) {
        if (!item)
          continue;
        if (!mixLocationSet) {
          const slang::SourceLocation location =
              item->getFirstToken().location();
          if (location.valid()) {
            mixLocation = location;
            mixLocationSet = true;
          }
        }
        if (item->kind == SyntaxKind::MetaHDLOrderedConnection) {
          hasOrdered = true;
          ++orderedItemCount;
        }
        else if (item->kind == SyntaxKind::MetaHDLInstanceConnection) {
          hasNamed = true;
          const auto& named = item->as<MetaHDLInstanceConnectionSyntax>();
          const std::string portName(named.portName.valueText());
          if (!portName.empty()) {
            auto& occurrences = namedOccurrences[portName];
            occurrences.push_back(&named);
            if (occurrences.size() == 2)
              duplicatePortOrder.push_back(portName);
          }
        }
        else if (item->kind == SyntaxKind::MetaHDLWildcardConnection) {
          hasNamed = true;
          ++wildcardCount;
          if (wildcardCount == 2)
            secondWildcard = &item->as<MetaHDLWildcardConnectionSyntax>();
        }
        else if (item->kind == SyntaxKind::MetaHDLConnectionRule) {
          hasRule = true;
        }
      }
      const std::string instanceLabel =
          instance.instanceName.empty() ? instance.moduleName : instance.instanceName;
      if (hasOrdered && (hasNamed || hasRule)) {
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.mixed-connections",
            "ordered and named port connections cannot be mixed in one instance: "
            "ordered connections cannot be combined with named connections or "
            "connection rules (instance '" +
                instanceLabel + "' of module '" + instance.moduleName + "')",
            mixLocation));
        // Leave the instance without resolved connections so the illegal
        // spelling produces no downstream net, type, width or lowering
        // effects (especially no defaults seeded for omitted ports).
        resolved.connections.clear();
        result.push_back(std::move(resolved));
        continue;
      }
      if (wildcardCount > 1) {
        const slang::SourceLocation location =
            secondWildcard && secondWildcard->star.location().valid()
                ? secondWildcard->star.location()
                : instance.location;
        diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.duplicate-wildcard",
            "duplicate wildcard port connection '.*': it may appear at most "
            "once in one instance (instance '" +
                instanceLabel + "' of module '" + instance.moduleName + "')",
            location));
        resolved.connections.clear();
        result.push_back(std::move(resolved));
        continue;
      }
      // Repeated named connections to one port are benign only when every
      // occurrence has the same actual text (including repeated empty
      // `.port()` and repeated implicit `.name`). Keep the first occurrence
      // and drop the rest; differing actuals stay an error for the instance.
      const auto connectionForm = [&](const MetaHDLInstanceConnectionSyntax& named) {
        if (isImplicitNamed(named))
          return std::string("implicit");
        if (named.expr == nullptr)
          return std::string("empty");
        return "expr:" + printCompact(*named.expr);
      };
      std::set<const MetaHDLInstanceConnectionSyntax*> duplicateItemsToSkip;
      bool hasConflictingDuplicates = false;
      for (const auto& portName : duplicatePortOrder) {
        auto& occurrences = namedOccurrences[portName];
        if (occurrences.size() < 2)
          continue;
        const std::string firstForm = connectionForm(*occurrences.front());
        bool identical = true;
        for (size_t i = 1; i < occurrences.size(); ++i) {
          if (connectionForm(*occurrences[i]) != firstForm) {
            identical = false;
            break;
          }
        }
        const auto& duplicate = *occurrences[1];
        const slang::SourceLocation location =
            duplicate.portName.location().valid()
                ? duplicate.portName.location()
                : (duplicate.getFirstToken().location().valid()
                       ? duplicate.getFirstToken().location()
                       : instance.location);
        if (identical) {
          diagnostics.push_back(Diagnostic::warning(
              "mhdl::infer.duplicate-port",
              "port '" + portName + "' of module '" + instance.moduleName +
                  "' is connected more than once with the identical actual in "
                  "instance '" + instanceLabel + "'; keeping one connection",
              location));
          for (size_t i = 1; i < occurrences.size(); ++i)
            duplicateItemsToSkip.insert(occurrences[i]);
        }
        else {
          hasConflictingDuplicates = true;
          diagnostics.push_back(Diagnostic::error(
              "mhdl::infer.duplicate-port",
              "port '" + portName + "' of module '" + instance.moduleName +
                  "' is connected more than once in instance '" + instanceLabel +
                  "'",
              location));
        }
      }
      if (hasConflictingDuplicates) {
        resolved.connections.clear();
        result.push_back(std::move(resolved));
        continue;
      }

      // Ordered connections follow the child module's port declaration order.
      // Unlike the legacy omitted-port defaults, an ordered list leaves every
      // trailing port unconnected (using its declared default if present).
      if (hasOrdered) {
        for (auto& connection : resolved.connections) {
          const mhdlc::PortInfo* portInfo =
              findPortInfo(*resolved.interface, connection.portName);
          connection.kind = ConnectionKind::Ordered;
          connection.expr = nullptr;
          connection.netName.clear();
          connection.constantText.clear();
          connection.plainNet = false;
          connection.explicitSlice = false;
          connection.unconnected = true;
          connection.fromWildcard = false;
          connection.usesDefault = portInfo && portInfo->hasDefaultValue;
          connection.location = instance.location;
        }
      }

      // Explicit named items override `.*` regardless of their source order,
      // so pre-scan their port names before expanding a wildcard.
      std::set<std::string> explicitNamedPorts;
      for (auto* item : instance.syntax->items) {
        if (!item || item->kind != SyntaxKind::MetaHDLInstanceConnection)
          continue;
        const auto& named = item->as<MetaHDLInstanceConnectionSyntax>();
        explicitNamedPorts.insert(std::string(named.portName.valueText()));
      }

      size_t orderedIndex = 0;
      bool reportedTooManyOrdered = false;
      for (auto* item : instance.syntax->items) {
        if (!item)
          continue;
        if (item->kind == SyntaxKind::MetaHDLInstanceConnection) {
          auto& named = item->as<MetaHDLInstanceConnectionSyntax>();
          if (duplicateItemsToSkip.contains(&named))
            continue;
          const std::string portName(named.portName.valueText());
          const bool implicitNamed = isImplicitNamed(named);
          if (implicitNamed) {
            diagnostics.push_back(Diagnostic::warning(
                "mhdl::infer.implicit-named-port",
                "implicit named port connection detected: '." + portName +
                    "' connects to '" + portName +
                    "'; this syntax can hide a missing signal",
                named.portName.location()));
          }
          auto it = std::find_if(resolved.connections.begin(), resolved.connections.end(),
                                 [&](const InstanceConnection& connection) {
                                   return connection.portName == portName;
                                 });
          if (it == resolved.connections.end()) {
            std::string message =
                "module '" + instance.moduleName + "' has no port '" + portName + "'";
            const slang::SourceLocation location = named.portName.location();
            if (sourceManager && location.valid())
              message += " (" + std::to_string(sourceManager->getLineNumber(location)) +
                         ":" + std::to_string(sourceManager->getColumnNumber(location)) + ")";
            diagnostics.push_back(
                Diagnostic::error("mhdl::infer.unknown-port", std::move(message), location));
            continue;
          }
          const mhdlc::PortInfo* portInfo =
              findPortInfo(*resolved.interface, portName);
          it->fromWildcard = false;
          it->location = named.portName.location();
          it->constantText.clear();
          it->explicitSlice = false;
          it->plainNet = false;
          it->netName.clear();
          it->unconnected = true;
          it->usesDefault = false;
          if (implicitNamed) {
            it->kind = ConnectionKind::ImplicitNamed;
            it->expr = nullptr;
            if (hasDeclaration(portName, it->direction)) {
              it->netName = portName;
              it->plainNet = it->direction != PortDir::Interface;
              it->unconnected = false;
            }
            else {
              diagnostics.push_back(Diagnostic::error(
                  "mhdl::infer.implicit-named-port-undeclared",
                  "implicit named port connection '." + portName +
                      "' requires an existing declaration of '" + portName +
                      "' in the instantiation scope",
                  named.portName.location()));
            }
            continue;
          }
          it->kind = ConnectionKind::ExplicitNamed;
          it->expr = named.expr;
          it->unconnected = named.expr == nullptr;
          if (named.expr) {
            NetTarget target = baseNet(*named.expr);
            it->netName = target.name;
            it->plainNet = target.plain;
            it->explicitSlice = target.hasSlice;
            if (isLiteralLike(*named.expr))
              it->unconnected = true;
          }
          else {
            it->usesDefault = portInfo && portInfo->hasDefaultValue;
          }
        }
        else if (item->kind == SyntaxKind::MetaHDLConnectionRule) {
          applyRule(resolved.connections, item->as<MetaHDLConnectionRuleSyntax>(),
                    diagnostics, reportedInvalidRules);
        }
        else if (item->kind == SyntaxKind::MetaHDLOrderedConnection) {
          auto& ordered = item->as<MetaHDLOrderedConnectionSyntax>();
          if (orderedIndex >= resolved.connections.size()) {
            if (!reportedTooManyOrdered) {
              const slang::SourceLocation location =
                  ordered.expr->sourceRange().start().valid()
                      ? ordered.expr->sourceRange().start()
                      : instance.location;
              diagnostics.push_back(Diagnostic::error(
                  "mhdl::infer.ordered-port-count",
                  "too many ordered port connections for module '" +
                      instance.moduleName + "': " +
                      std::to_string(orderedItemCount) + " provided, " +
                      std::to_string(resolved.connections.size()) + " port(s)",
                  location));
              reportedTooManyOrdered = true;
            }
            continue;
          }
          InstanceConnection& target = resolved.connections[orderedIndex++];
          const ExpressionSyntax* expr = ordered.expr;
          const slang::SourceLocation location =
              expr && expr->sourceRange().start().valid()
                  ? expr->sourceRange().start()
                  : instance.location;
          target.kind = ConnectionKind::Ordered;
          target.fromWildcard = false;
          target.expr = expr;
          target.location = location;
          target.constantText.clear();
          target.plainNet = false;
          target.explicitSlice = false;
          target.netName.clear();
          target.unconnected = expr == nullptr;
          target.usesDefault =
              expr == nullptr && target.usesDefault;
          if (expr) {
            NetTarget net = baseNet(*expr);
            target.netName = net.name;
            target.plainNet = net.plain;
            target.explicitSlice = net.hasSlice;
            if (isLiteralLike(*expr))
              target.unconnected = true;
            target.usesDefault = false;
          }
        }
        else if (item->kind == SyntaxKind::MetaHDLWildcardConnection) {
          auto& wildcard = item->as<MetaHDLWildcardConnectionSyntax>();
          const slang::SourceLocation location =
              wildcard.star.location().valid() ? wildcard.star.location()
                                               : instance.location;
          for (auto& connection : resolved.connections) {
            if (explicitNamedPorts.contains(connection.portName))
              continue;
            const mhdlc::PortInfo* portInfo =
                findPortInfo(*resolved.interface, connection.portName);
            connection.kind = ConnectionKind::Wildcard;
            connection.fromWildcard = true;
            connection.expr = nullptr;
            connection.constantText.clear();
            connection.explicitSlice = false;
            connection.location = location;
            if (hasDeclaration(connection.portName, connection.direction)) {
              connection.netName = connection.portName;
              connection.plainNet = connection.direction != PortDir::Interface;
              connection.unconnected = false;
              connection.usesDefault = false;
            }
            else {
              connection.netName.clear();
              connection.plainNet = false;
              connection.unconnected = true;
              connection.usesDefault = portInfo && portInfo->hasDefaultValue;
            }
          }
        }
      }
    }

    result.push_back(std::move(resolved));
  }
  return result;
}
namespace {

/// Removes all whitespace so inline type spellings that differ only in layout
/// compare equal.
std::string normalizeTypeText(std::string_view text) {
  std::string result;
  result.reserve(text.size());
  for (char c : text) {
    if (!std::isspace(static_cast<unsigned char>(c)))
      result.push_back(c);
  }
  return result;
}

/// True when two type states describe the same type.
///
/// Named types compare by canonical name. Unpacked types have nominal
/// per-declaration identity, so a package identity is exact: a package-less
/// local type never matches a package-qualified type with the same spelling.
/// Packed typed declarations keep the existing local-shadowing match rule.
/// Inline types have no name and compare by normalized source text.
bool sameTypeState(const TypeState& lhs, const TypeState& rhs) {
  if (!lhs.isTyped || !rhs.isTyped)
    return false;
  if (lhs.unpacked != rhs.unpacked)
    return false;
  // Canonical identity resolves alias chains (and distinguishes separate
  // anonymous inline declarations); fall back to the legacy name/text rules
  // when either side has no canonical identity (e.g. a packed array of a
  // named typedef keeps its source name only).
  if (!lhs.canonicalName.empty() && !rhs.canonicalName.empty()) {
    if (lhs.canonicalName != rhs.canonicalName)
      return false;
    if (lhs.unpacked) {
      if (!lhs.canonicalPackage.empty() || !rhs.canonicalPackage.empty())
        return lhs.canonicalPackage == rhs.canonicalPackage;
      return true;
    }
    return lhs.canonicalPackage.empty() || rhs.canonicalPackage.empty() ||
           lhs.canonicalPackage == rhs.canonicalPackage;
  }
  if (!lhs.typeName.empty() || !rhs.typeName.empty()) {
    if (lhs.typeName.empty() || rhs.typeName.empty())
      return false;
    if (lhs.typeName != rhs.typeName)
      return false;
    if (lhs.unpacked) {
      if (!lhs.typePackage.empty() || !rhs.typePackage.empty())
        return lhs.typePackage == rhs.typePackage;
      return true;
    }
    return lhs.typePackage.empty() || rhs.typePackage.empty() ||
           lhs.typePackage == rhs.typePackage;
  }
  return !lhs.typeText.empty() &&
         normalizeTypeText(lhs.typeText) == normalizeTypeText(rhs.typeText);
}

std::string typeStateLabel(const TypeState& state) {
  if (!state.typeName.empty()) {
    if (!state.typePackage.empty())
      return state.typePackage + "::" + state.typeName;
    return state.typeName;
  }
  return state.typeText.empty() ? std::string("an inline type") : state.typeText;
}

const mhdlc::PortInfo* findPortInfo(const ResolvedInstance& instance,
                                    std::string_view name) {
  if (!instance.interface)
    return nullptr;
  for (const auto& port : instance.interface->ports) {
    if (port.name == name)
      return &port;
  }
  return nullptr;
}

TypeState typeStateOf(const mhdlc::PortInfo& port) {
  TypeState state;
  state.isTyped = true;
  state.typeName = port.typeName;
  state.typePackage = port.typePackage;
  state.typeText = port.typeText;
  state.typeKind = port.typeKind;
  state.unpacked = port.typeUnpacked;
  state.canonicalName = port.typeCanonicalName;
  state.canonicalPackage = port.typeCanonicalPackage;
  state.members = port.members;
  return state;
}

/// Location of the connection expression, falling back to the port/instance
/// location for rule-derived or unconnected connections.
slang::SourceLocation connectionLocation(const InstanceConnection& connection) {
  if (connection.expr) {
    const slang::SourceLocation start = connection.expr->sourceRange().start();
    if (start.valid())
      return start;
  }
  return connection.location;
}

} // namespace

TypeResult inferNetTypes(const std::vector<DeclIR>& decls,
                         const std::vector<ResolvedInstance>& instances,
                         const std::vector<DeclIR>* outerDecls) {
  TypeResult result;

  // Explicit declarations: a typed declaration carries the net's type state;
  // every other declaration is a plain logic/integer net, which no typed port
  // may connect to. Enclosing-module declarations are visible inside generate
  // iterations, with local declarations shadowing them.
  std::map<std::string, TypeState> declared;
  std::set<std::string> declaredPlain;
  std::map<std::string, const DeclIR*> declaredDecls;
  if (outerDecls) {
    for (const auto& decl : *outerDecls) {
      if (decl.name.empty() || decl.isInterface)
        continue;
      declaredDecls.try_emplace(decl.name, &decl);
      if (!decl.isTyped) {
        declaredPlain.insert(decl.name);
        continue;
      }
      declared.emplace(decl.name, declarationTypeState(decl));
    }
  }

  std::set<std::string> shadowedOuter;
  for (const auto& decl : decls) {
    if (decl.name.empty() || decl.isInterface)
      continue;
    if (shadowedOuter.insert(decl.name).second) {
      declared.erase(decl.name);
      declaredPlain.erase(decl.name);
      declaredDecls.erase(decl.name);
    }
    if (!decl.isTyped) {
      declaredPlain.insert(decl.name);
      declaredDecls.insert_or_assign(decl.name, &decl);
      continue;
    }
    const TypeState state = declarationTypeState(decl);
    auto [it, inserted] = declared.emplace(decl.name, state);
    if (inserted) {
      declaredDecls.insert_or_assign(decl.name, &decl);
      continue;
    }
    // Repeated declarations of one net must use the same type.
    if (sameTypeState(it->second, state))
      continue;
    result.diagnostics.push_back(Diagnostic::error(
        "mhdl::infer.type-mismatch",
        "net '" + decl.name + "' is declared with conflicting types '" +
            typeStateLabel(it->second) + "' and '" + typeStateLabel(state) + "'",
        decl.location));
  }

  auto reportMismatch = [&result](slang::SourceLocation location, std::string message) {
    Diagnostic diagnostic =
        Diagnostic::error("mhdl::infer.type-mismatch", std::move(message), location);
    if (std::find(result.diagnostics.begin(), result.diagnostics.end(), diagnostic) ==
        result.diagnostics.end()) {
      result.diagnostics.push_back(std::move(diagnostic));
    }
  };

  for (const auto& resolved : instances) {
    if (!resolved.interface)
      continue;
    for (const auto& connection : resolved.connections) {
      const mhdlc::PortInfo* port = findPortInfo(resolved, connection.portName);
      if (!port || !port->isTyped || port->dir == mhdlc::PortDir::Interface)
        continue;
      const TypeState portState = typeStateOf(*port);
      const slang::SourceLocation location = connectionLocation(connection);

      // An explicit select may still name exactly one array element of a typed
      // declaration. Resolve that element's type before the non-plain check
      // rejects the connection; any other explicit slice keeps the rejection
      // path below.
      bool unsupportedExplicitSlice = false;
      if (connection.explicitSlice && !connection.netName.empty() &&
          !declaredPlain.contains(connection.netName)) {
        if (connection.expr) {
          if (const auto declIt = declaredDecls.find(connection.netName);
              declIt != declaredDecls.end() && declIt->second) {
            if (const std::optional<TypeState> elementState =
                    declaredElementType(*declIt->second, *connection.expr)) {
              if (!sameTypeState(*elementState, portState)) {
                reportMismatch(
                    location,
                    "net '" + connection.netName + "' is declared as type '" +
                        typeStateLabel(*elementState) +
                        "' but is connected to port '" + connection.portName +
                        "' of type '" + typeStateLabel(portState) + "'");
              }
              // Keep the declared array TypeState in result.types; the result
              // loop below inserts it unchanged.
              continue;
            }
          }
        }
        unsupportedExplicitSlice = true;
      }

      // Typed ports only accept a matching net, never a constant, a
      // concatenation or a part-select.
      if (!connection.plainNet || connection.netName.empty()) {
        if (!connection.unconnected || connection.expr != nullptr ||
            !connection.constantText.empty()) {
          reportMismatch(location,
                         "typed port '" + connection.portName + "' of module '" +
                             resolved.interface->name +
                             "' requires a matching net");
        }
        continue;
      }

      const std::string& net = connection.netName;
      if (declaredPlain.contains(net)) {
        reportMismatch(location, "net '" + net +
                                     "' is declared as plain logic but is connected to "
                                     "typed port '" +
                                     connection.portName + "' of type '" +
                                     typeStateLabel(portState) + "'");
        continue;
      }

      if (unsupportedExplicitSlice) {
        reportMismatch(location,
                       "typed port '" + connection.portName + "' of module '" +
                           resolved.interface->name +
                           "' requires a matching net");
        continue;
      }

      if (auto declaredIt = declared.find(net); declaredIt != declared.end()) {
        if (!sameTypeState(declaredIt->second, portState)) {
          reportMismatch(location, "net '" + net + "' is declared as type '" +
                                       typeStateLabel(declaredIt->second) +
                                       "' but is connected to port '" +
                                       connection.portName + "' of type '" +
                                       typeStateLabel(portState) + "'");
        }
        continue;
      }

      // Undeclared nets adopt the port type; every later typed connection they
      // receive must agree.
      auto [it, inserted] = result.types.emplace(net, portState);
      if (inserted)
        continue;
      if (!sameTypeState(it->second, portState)) {
        reportMismatch(location, "net '" + net +
                                     "' is connected to typed ports with incompatible "
                                     "types '" +
                                     typeStateLabel(it->second) + "' and '" +
                                     typeStateLabel(portState) + "'");
      }
    }
  }

  for (const auto& [name, state] : declared)
    result.types.emplace(name, state);

  return result;
}

namespace {

/// Returns the constant value of a selector bound, or nullopt when symbolic.
std::optional<int64_t> constantBitIndex(const ExpressionSyntax& expr,
                                        const Scope& scope) {
  return evalConstant(expr, scope).constantValue();
}

/// Normalizes two constant bounds into a closed [msb, lsb] interval.
BitInterval closedBitInterval(int64_t lhs, int64_t rhs) {
  return BitInterval{std::max(lhs, rhs), std::min(lhs, rhs)};
}

/// Bit coverage of the selectors on an lvalue base name.
///
/// A single constant bit select or simple range select maps to one closed
/// interval. Multiple dimensions, indexed part-selects (`+:`/`-:`) and
/// symbolic bounds return an empty set (whole net) so the overlap lint fails
/// closed.
std::vector<BitInterval> selectorBitIntervals(
    const SyntaxList<ElementSelectSyntax>& selectors, const Scope& scope) {
  if (selectors.size() != 1)
    return {};
  const ElementSelectSyntax* select = selectors[0];
  if (!select || !select->selector)
    return {};
  const SelectorSyntax& selector = *select->selector;
  if (selector.kind == SyntaxKind::BitSelect) {
    const auto& bit = selector.as<BitSelectSyntax>();
    if (const auto index = constantBitIndex(*bit.expr, scope))
      return {BitInterval{*index, *index}};
    return {};
  }
  if (selector.kind == SyntaxKind::SimpleRangeSelect) {
    const auto& range = selector.as<RangeSelectSyntax>();
    const auto left = constantBitIndex(*range.left, scope);
    const auto right = constantBitIndex(*range.right, scope);
    if (!left || !right)
      return {};
    return {closedBitInterval(*left, *right)};
  }
  return {};
}

/// Walks a module body and populates a NetGraph. Locals are resolved through
/// lexical scopes; only module signals (declared or implicit) become nodes.
class Walker {
public:
  Walker(const ModuleIR& ir, NetGraph& graph, const AssignmentCallback* onAssignment,
         const SelectChainCallback* onSelectChain,
         const InterfaceAccessContext* interfaces,
         const InitializerCallback* onInitializer) :
      ir_(ir), graph_(graph), onAssignment_(onAssignment),
      onSelectChain_(onSelectChain), interfaces_(interfaces),
      onInitializer_(onInitializer) {}

  void run() {
    // A net declaration initializer (`wire w = a & b;`) is a continuous net
    // assignment: it drives the declared net and reads its operands. The
    // declaration itself is printed verbatim by lowering, so inference must
    // contribute the edges here. Variable initializers are time-zero variable
    // initializations, not continuous drivers, and stay untouched.
    //
    // The same walk runs for a generate scope (the local ModuleIR owns the
    // branch declarations): the generated net itself stays block-local while
    // reads of enclosing signals merge into the module graph.
    for (const auto& decl : ir_.decls) {
      if (!decl.declarator || !decl.declarator->initializer)
        continue;
      if (onInitializer_) {
        (*onInitializer_)(decl.type, declarationDims(decl), decl.name,
                          *decl.declarator->initializer->expr, *ir_.moduleScope,
                          decl.location);
      }
      if (decl.kind != DeclIR::Kind::Net)
        continue;
      graph_.addDriver(decl.name, decl.location, &decl);
      readExpression(*decl.declarator->initializer->expr, *ir_.moduleScope);
    }

    for (const auto& block : ir_.blocks)
      walkBlock(block);

    // Subroutine bodies are walked unconditionally: every read/write of a
    // module signal inside a function/task contributes, whether or not the
    // subroutine is called. A call site additionally maps its actual arguments
    // to the formal directions, so an `output`/`ref` actual is recorded as a
    // write of that expression.
    for (const auto& subroutine : ir_.subroutines)
      walkSubroutine(subroutine);

    if (!instances_)
      return;
    for (const auto& instance : *instances_) {
      const void* site = instance.instance;
      for (const auto& connection : instance.connections) {
        if (connection.direction == PortDir::Interface || connection.unconnected ||
            !connection.constantText.empty())
          continue;
        const bool input = connection.direction == PortDir::Input ||
                           connection.direction == PortDir::Inout;
        const bool output = connection.direction == PortDir::Output ||
                            connection.direction == PortDir::Inout;
        if (connection.plainNet && !connection.netName.empty()) {
          // A parameter, localparam or genvar is a constant expression, not a
          // net: it cannot sink into or be driven from a module signal.
          if (ir_.moduleScope->resolve(connection.netName) == NameClass::Param)
            continue;
          if (input)
            graph_.addSink(connection.netName, connection.location);
          if (output)
            graph_.addDriver(connection.netName, connection.location, site);
        }
        else if (connection.expr) {
          if (input)
            readExpression(*connection.expr, *ir_.moduleScope);
          if (output)
            writeTarget(*connection.expr, *ir_.moduleScope, site);
        }
      }
    }
  }

  void setInstances(const std::vector<ResolvedInstance>* instances) {
    instances_ = instances;
  }

private:
  static size_t declarationDims(const DeclIR& decl) {
    if (decl.declarator)
      return decl.declarator->dimensions.size();
    size_t count = 0;
    for (char c : decl.unpackedDimsText) {
      if (c == '[')
        ++count;
    }
    return count;
  }

  /// Validates every declarator initializer of a local data/net declaration.
  template<typename TDecl>
  void walkLocalDeclaration(const TDecl& decl, const Scope& scope) {
    if (!onInitializer_ || !decl.type)
      return;
    for (auto* declarator : decl.declarators) {
      if (!declarator || !declarator->initializer)
        continue;
      const std::string name(declarator->name.valueText());
      (*onInitializer_)(decl.type, declarator->dimensions.size(), name,
                        *declarator->initializer->expr, scope,
                        declarator->name.location());
    }
  }

  /// Resolves an EVAR-like control (`metahdl clock = X;`) as of @a blockOrder.
  /// Assignments take effect from their source position onward, so a block only
  /// sees assignments that precede it. Without one, @a fallback applies.
  std::string effectiveControlName(std::string_view name, size_t blockOrder,
                                   std::string_view fallback) const {
    const ControlIR* selected = nullptr;
    for (const auto& control : ir_.controls) {
      if (std::string_view(control.name) != name || control.order > blockOrder ||
          !controlStringValue(control))
        continue;
      if (!selected || control.order >= selected->order)
        selected = &control;
    }
    if (!selected)
      return std::string(fallback);
    // `metahdl clock default;` returns to the built-in name.
    if (controlIsDefaultReset(*selected))
      return std::string(fallback);
    return std::string(*controlStringValue(*selected));
  }

  void walkBlock(const BlockIR& block) {
    if (!block.syntax)
      return;
    // Driver site of call-argument writes; a statement walk belongs to exactly
    // one block, so a member is enough to classify the write as procedural.
    statementSite_ = block.syntax;
    switch (block.kind) {
      case BlockIR::Kind::ContinuousAssign: {
        auto& assign = block.syntax->as<ContinuousAssignSyntax>();
        for (auto* assignment : assign.assignments) {
          if (!assignment)
            continue;
          handleExpression(*assignment, *ir_.moduleScope, assignment);
        }
        return;
      }
      case BlockIR::Kind::Always:
      case BlockIR::Kind::Initial:
      case BlockIR::Kind::Final: {
        auto& procedural = block.syntax->as<ProceduralBlockSyntax>();
        const Scope* scope = block.scope ? block.scope.get() : ir_.moduleScope.get();
        walkStatement(*procedural.statement, *scope, block.syntax);
        return;
      }
      case BlockIR::Kind::FF: {
        auto& ff = block.syntax->as<MetaHDLFFStatementSyntax>();
        const auto keyword = ff.keyword.location();
        if (ff.clock)
          graph_.addSink(std::string(ff.clock.valueText()), ff.clock.location());
        else
          graph_.addSink(effectiveControlName("clock", block.order, "clock"),
                         keyword);
        if (ff.reset)
          graph_.addSink(std::string(ff.reset.valueText()), ff.reset.location());
        else
          graph_.addSink(effectiveControlName("reset", block.order, "reset_n"),
                         keyword);
        for (auto* item : ff.items) {
          if (!item)
            continue;
          writeTarget(*item->target, *ir_.moduleScope, block.syntax);
          if (onAssignment_)
            (*onAssignment_)(*item->target, *item->expr, *ir_.moduleScope,
                             AssignmentKind::Blocking);
          readExpression(*item->expr, *ir_.moduleScope);
          if (item->resetValue)
            readExpression(*item->resetValue, *ir_.moduleScope);
        }
        return;
      }
      case BlockIR::Kind::FSM: {
        auto& fsm = block.syntax->as<MetaHDLFSMStatementSyntax>();
        const auto kind = block.syntax->kind;
        (void)kind;
        const auto keyword = fsm.keyword.location();
        if (fsm.clock)
          graph_.addSink(std::string(fsm.clock.valueText()), fsm.clock.location());
        else
          graph_.addSink(effectiveControlName("clock", block.order, "clock"),
                         keyword);
        if (fsm.reset)
          graph_.addSink(std::string(fsm.reset.valueText()), fsm.reset.location());
        else
          graph_.addSink(effectiveControlName("reset", block.order, "reset_n"),
                         keyword);
        for (auto* statement : fsm.statements) {
          if (statement)
            walkStatement(*statement, *ir_.moduleScope, block.syntax);
        }
        for (auto* state : fsm.states) {
          if (!state || !state->body)
            continue;
          auto scope = createStatementScope(*state->body, *ir_.moduleScope);
          const Scope& stateScope = scope ? *scope : *ir_.moduleScope;
          walkStatement(*state->body, stateScope, block.syntax);
        }
        return;
      }
      case BlockIR::Kind::RawCode:
      case BlockIR::Kind::Control:
        return;
    }
  }

  /// Walks a function/task body with its own scope, so subroutine locals,
  /// arguments and the function return variable never become module signals.
  void walkSubroutine(const SubroutineIR& subroutine) {
    if (!subroutine.syntax)
      return;
    const Scope& scope =
        subroutine.scope ? *subroutine.scope : *ir_.moduleScope;
    const void* site = subroutine.syntax;
    statementSite_ = site;
    for (auto* item : subroutine.syntax->items) {
      if (!item)
        continue;
      switch (item->kind) {
        case SyntaxKind::DataDeclaration:
          walkLocalDeclaration(item->as<DataDeclarationSyntax>(), scope);
          continue;
        case SyntaxKind::NetDeclaration:
          walkLocalDeclaration(item->as<NetDeclarationSyntax>(), scope);
          continue;
        case SyntaxKind::TypedefDeclaration:
        case SyntaxKind::ParameterDeclarationStatement:
          continue;
        default:
          break;
      }
      if (ExpressionSyntax::isKind(item->kind))
        handleExpression(item->as<ExpressionSyntax>(), scope, site);
      else if (StatementSyntax::isKind(item->kind))
        walkStatement(item->as<StatementSyntax>(), scope, site);
    }
  }

  void walkStatement(const StatementSyntax& stmt, const Scope& scope, const void* site) {
    switch (stmt.kind) {
      case SyntaxKind::SequentialBlockStatement:
      case SyntaxKind::ParallelBlockStatement: {
        auto& block = stmt.as<BlockStatementSyntax>();
        auto inner = createStatementScope(stmt, scope);
        const Scope& blockScope = inner ? *inner : scope;
        for (auto* item : block.items) {
          if (!item)
            continue;
          if (item->kind == SyntaxKind::DataDeclaration) {
            walkLocalDeclaration(item->as<DataDeclarationSyntax>(), blockScope);
            continue;
          }
          if (item->kind == SyntaxKind::NetDeclaration) {
            walkLocalDeclaration(item->as<NetDeclarationSyntax>(), blockScope);
            continue;
          }
          if (item->kind == SyntaxKind::TypedefDeclaration)
            continue;
          if (ExpressionSyntax::isKind(item->kind))
            handleExpression(item->as<ExpressionSyntax>(), blockScope, site);
          else
            walkStatement(item->as<StatementSyntax>(), blockScope, site);
        }
        return;
      }
      case SyntaxKind::ExpressionStatement: {
        auto& expr = stmt.as<ExpressionStatementSyntax>();
        handleExpression(*expr.expr, scope, site);
        return;
      }
      case SyntaxKind::ConditionalStatement: {
        auto& cond = stmt.as<ConditionalStatementSyntax>();
        readPredicate(*cond.predicate, scope);
        walkStatement(*cond.statement, scope, site);
        if (cond.elseClause)
          walkStatement(cond.elseClause->clause->as<StatementSyntax>(), scope, site);
        return;
      }
      case SyntaxKind::CaseStatement: {
        auto& caseStmt = stmt.as<CaseStatementSyntax>();
        readExpression(*caseStmt.expr, scope);
        for (auto* item : caseStmt.items) {
          if (!item)
            continue;
          if (item->kind == SyntaxKind::StandardCaseItem) {
            auto& standard = item->as<StandardCaseItemSyntax>();
            for (auto* expr : standard.expressions) {
              if (expr)
                readExpression(*expr, scope);
            }
            walkClause(*standard.clause, scope, site);
          }
          else if (item->kind == SyntaxKind::DefaultCaseItem) {
            auto& defaultItem = item->as<DefaultCaseItemSyntax>();
            walkClause(*defaultItem.clause, scope, site);
          }
        }
        return;
      }
      case SyntaxKind::ForLoopStatement: {
        auto& loop = stmt.as<ForLoopStatementSyntax>();
        auto inner = createStatementScope(stmt, scope);
        const Scope& loopScope = inner ? *inner : scope;
        for (auto* initializer : loop.initializers) {
          if (!initializer)
            continue;
          if (initializer->kind == SyntaxKind::ForVariableDeclaration) {
            auto& decl = initializer->as<ForVariableDeclarationSyntax>();
            if (decl.declarator->initializer) {
              if (onInitializer_ && decl.type) {
                (*onInitializer_)(
                    decl.type, decl.declarator->dimensions.size(),
                    decl.declarator->name.valueText(),
                    *decl.declarator->initializer->expr, loopScope,
                    decl.declarator->name.location());
              }
              readExpression(*decl.declarator->initializer->expr, loopScope);
            }
          }
          else if (ExpressionSyntax::isKind(initializer->kind)) {
            handleExpression(initializer->as<ExpressionSyntax>(), loopScope, site);
          }
        }
        if (loop.stopExpr)
          readExpression(*loop.stopExpr, loopScope);
        for (auto* step : loop.steps) {
          if (step)
            handleExpression(*step, loopScope, site);
        }
        walkStatement(*loop.statement, loopScope, site);
        return;
      }
      case SyntaxKind::LoopStatement: {
        auto& loop = stmt.as<LoopStatementSyntax>();
        readExpression(*loop.expr, scope);
        walkStatement(*loop.statement, scope, site);
        return;
      }
      case SyntaxKind::DoWhileStatement: {
        auto& loop = stmt.as<DoWhileStatementSyntax>();
        walkStatement(*loop.statement, scope, site);
        readExpression(*loop.expr, scope);
        return;
      }
      case SyntaxKind::ForeachLoopStatement: {
        auto& loop = stmt.as<ForeachLoopStatementSyntax>();
        readExpression(*loop.loopList->arrayName, scope);
        walkStatement(*loop.statement, scope, site);
        return;
      }
      case SyntaxKind::TimingControlStatement: {
        auto& timing = stmt.as<TimingControlStatementSyntax>();
        readTimingControl(*timing.timingControl, scope);
        walkStatement(*timing.statement, scope, site);
        return;
      }
      case SyntaxKind::ReturnStatement: {
        auto& ret = stmt.as<ReturnStatementSyntax>();
        if (ret.returnValue)
          readExpression(*ret.returnValue, scope);
        return;
      }
      case SyntaxKind::MetaHDLGotoStatement:
      case SyntaxKind::EmptyStatement:
      case SyntaxKind::DisableStatement:
        return;
      default:
        // Unknown statement forms are ignored rather than guessed at; this
        // keeps declarations out of the read set.
        return;
    }
  }

  void walkClause(const SyntaxNode& clause, const Scope& scope, const void* site) {
    if (ExpressionSyntax::isKind(clause.kind)) {
      handleExpression(clause.as<ExpressionSyntax>(), scope, site);
      return;
    }
    walkStatement(clause.as<StatementSyntax>(), scope, site);
  }

  void readPredicate(const ConditionalPredicateSyntax& predicate, const Scope& scope) {
    for (auto* condition : predicate.conditions) {
      if (!condition)
        continue;
      readExpression(*condition->expr, scope);
    }
  }

  void readTimingControl(const TimingControlSyntax& timing, const Scope& scope) {
    for (uint32_t i = 0; i < timing.getChildCount(); i++) {
      if (auto* child = timing.childNode(i)) {
        if (ExpressionSyntax::isKind(child->kind))
          readExpression(child->as<ExpressionSyntax>(), scope);
        else
          readTimingControlNode(*child, scope);
      }
    }
  }

  void readTimingControlNode(const SyntaxNode& node, const Scope& scope) {
    for (uint32_t i = 0; i < node.getChildCount(); i++) {
      if (auto* child = node.childNode(i)) {
        if (ExpressionSyntax::isKind(child->kind))
          readExpression(child->as<ExpressionSyntax>(), scope);
        else
          readTimingControlNode(*child, scope);
      }
    }
  }

  void handleExpression(const ExpressionSyntax& expr, const Scope& scope,
                        const void* site) {
    // A parenthesized assignment `(a = b);` is still an assignment: unwrap the
    // parentheses before classifying the expression.
    const ExpressionSyntax* current = &expr;
    while (current->kind == SyntaxKind::ParenthesizedExpression) {
      current = current->as<ParenthesizedExpressionSyntax>().expression;
      if (!current)
        return;
    }
    const ExpressionSyntax& inner = *current;
    if (BinaryExpressionSyntax::isKind(inner.kind)) {
      auto& binary = inner.as<BinaryExpressionSyntax>();
      if (isAssignmentKind(inner.kind)) {
        writeTarget(*binary.left, scope, site);
        if (onAssignment_) {
          const AssignmentKind kind =
              inner.kind == SyntaxKind::NonblockingAssignmentExpression
                  ? AssignmentKind::Nonblocking
                  : (isCompoundAssignmentKind(inner.kind)
                         ? AssignmentKind::Compound
                         : AssignmentKind::Blocking);
          (*onAssignment_)(*binary.left, *binary.right, scope, kind);
        }
        if (isCompoundAssignmentKind(inner.kind))
          readExpression(*binary.left, scope);
        readExpression(*binary.right, scope);
        return;
      }
    }
    if (isIncDecKind(inner.kind)) {
      const ExpressionSyntax* operand = nullptr;
      if (inner.kind == SyntaxKind::PostincrementExpression ||
          inner.kind == SyntaxKind::PostdecrementExpression) {
        operand = inner.as<PostfixUnaryExpressionSyntax>().operand;
      }
      else {
        operand = inner.as<PrefixUnaryExpressionSyntax>().operand;
      }
      writeTarget(*operand, scope, site);
      if (onAssignment_)
        (*onAssignment_)(*operand, *operand, scope, AssignmentKind::Increment);
      readExpression(*operand, scope);
      return;
    }
    readExpression(inner, scope);
  }

  void readSelector(const ElementSelectSyntax& select, const Scope& scope) {
    if (!select.selector)
      return;
    const SelectorSyntax& selector = *select.selector;
    if (selector.kind == SyntaxKind::BitSelect) {
      readExpression(*selector.as<BitSelectSyntax>().expr, scope);
    }
    else if (RangeSelectSyntax::isKind(selector.kind)) {
      auto& range = selector.as<RangeSelectSyntax>();
      readExpression(*range.left, scope);
      readExpression(*range.right, scope);
    }
  }

  /// Handles `base.member` when @a base names an interface reference. Returns
  /// true (and keeps the base out of the data net graph) after validating the
  /// access; selectors on an array interface reference are still read.
  bool interfaceMember(const ExpressionSyntax& base, std::string_view member,
                       slang::SourceLocation location, bool write,
                       const Scope& scope) {
    if (!interfaces_ || interfaces_->empty() || member.empty())
      return false;
    std::string_view baseName;
    switch (base.kind) {
      case SyntaxKind::IdentifierName:
        baseName = base.as<IdentifierNameSyntax>().identifier.valueText();
        break;
      case SyntaxKind::IdentifierSelectName: {
        // `bus[0].req` on an arrayed interface instance: the index is an
        // ordinary read, the member is still an interface member.
        auto& selectName = base.as<IdentifierSelectNameSyntax>();
        baseName = selectName.identifier.valueText();
        for (auto* select : selectName.selectors) {
          if (select)
            readSelector(*select, scope);
        }
        break;
      }
      default:
        return false;
    }
    const InterfaceReference* reference = interfaces_->find(baseName);
    if (!reference)
      return false;
    validateInterfaceMember(*reference, baseName, member, location, write);
    return true;
  }

  /// Reports one interface-member diagnostic once per access location. A
  /// compound assignment walks its target as both write and read; the same
  /// invalid member access must not be reported twice.
  void reportInterfaceAccess(std::string_view code, std::string message,
                             slang::SourceLocation location,
                             std::string_view baseName, std::string_view member) {
    std::string key(code);
    key += '\n';
    key += baseName;
    key += '\n';
    key += member;
    key += '\n';
    key += std::to_string(location.valid() ? location.offset() : 0);
    if (!reportedInterfaceAccess_.insert(std::move(key)).second)
      return;
    interfaces_->diagnostics->push_back(
        Diagnostic::error(std::string(code), std::move(message), location));
  }

  void validateInterfaceMember(const InterfaceReference& reference,
                               std::string_view baseName, std::string_view member,
                               slang::SourceLocation location, bool write) {
    if (!interfaces_->diagnostics)
      return;
    const IbInterfaceInfo* definition =
        interfaces_->definition(reference.interfaceType);
    // An interface whose signal table the IB parser could not model stays
    // unchecked: guessing would reject valid accesses in real IP.
    if (!definition || definition->signals.empty())
      return;

    const IbInterfaceSignal* signal = nullptr;
    for (const auto& candidate : definition->signals) {
      if (candidate.name == member) {
        signal = &candidate;
        break;
      }
    }
    if (!signal) {
      reportInterfaceAccess(
          "mhdl::infer.interface-member-unknown",
          "interface '" + reference.interfaceType + "' has no member '" +
              std::string(member) + "' (accessed through '" +
              std::string(baseName) + "')",
          location, baseName, member);
      return;
    }
    // An unpacked interface signal is supported with packed-rule width
    // inference; recommend a packed type once per underlying type on the first
    // access in this module.
    if (signal->unpacked && interfaces_->diagnostics) {
      std::string key;
      const auto scopedKey = [&](std::string_view name, std::string_view package) {
        if (!package.empty())
          return std::string(package) + "::" + std::string(name);
        // An interface-local typedef already carries its owning interface.
        if (name.starts_with("module:"))
          return std::string(name);
        if (!reference.interfaceType.empty())
          return "module:" + std::string(reference.interfaceType) + "::" +
                 std::string(name);
        return std::string(name);
      };
      if (!signal->canonicalName.empty())
        key = scopedKey(signal->canonicalName, signal->canonicalPackage);
      else if (!signal->typeName.empty())
        key = scopedKey(signal->typeName, signal->typePackage);
      else
        key = "inline:" + std::string(baseName) + "." + std::string(member);
      if (interfaces_->warnedUnpackedSignals.insert(key).second) {
        const std::string label =
            signal->typeName.empty()
                ? std::string("struct/union")
                : ((signal->typePackage.empty()
                        ? std::string()
                        : signal->typePackage + "::") +
                   signal->typeName);
        interfaces_->diagnostics->push_back(Diagnostic::warning(
            "mhdl::infer.unpacked-type",
            "unpacked struct/union type '" + label +
                "' is supported with packed-rule width inference; use a packed "
                "struct/union type instead",
            location));
      }
      // Nested inline records inside the signal type warn once per canonical
      // member path, matching the module-level warning deduplication.
      const auto warnNested =
          [&](const auto& members, auto&& self) -> void {
        for (const auto& nested : members) {
          if (nested.typeName.empty() && nested.unpacked &&
              !nested.canonicalName.empty()) {
            const std::string key =
                scopedKey(nested.canonicalName, nested.canonicalPackage);
            if (interfaces_->warnedUnpackedSignals.insert(key).second) {
              interfaces_->diagnostics->push_back(Diagnostic::warning(
                  "mhdl::infer.unpacked-type",
                  "unpacked struct/union type is supported with packed-rule "
                  "width inference; use a packed struct/union type instead",
                  location));
            }
          }
          if (!nested.members.empty())
            self(nested.members, self);
        }
      };
      warnNested(signal->members, warnNested);
    }

    // A declared interface instance is a hierarchical reference: SV 25.10
    // makes the modport irrelevant, so only existence is checked.
    if (reference.modport.empty())
      return;

    const IbModportInfo* modport = nullptr;
    for (const auto& candidate : definition->modports) {
      if (candidate.name == reference.modport) {
        modport = &candidate;
        break;
      }
    }
    // A missing modport is reported while the interface connection is
    // resolved; do not report every member access on top of it.
    if (!modport)
      return;

    const IbModportPortInfo* port = nullptr;
    for (const auto& candidate : modport->ports) {
      if (candidate.name == member) {
        port = &candidate;
        break;
      }
    }
    const std::string qualified =
        std::string(baseName) + "." + std::string(member);
    if (!port) {
      reportInterfaceAccess(
          "mhdl::infer.interface-member-not-accessible",
          "member '" + qualified + "' is not accessible through modport '" +
              modport->name + "' of interface '" + reference.interfaceType + "'",
          location, baseName, member);
      return;
    }
    if (write && port->dir == PortDir::Input) {
      reportInterfaceAccess(
          "mhdl::infer.interface-member-direction",
          "write to interface member '" + qualified +
              "' is not allowed: modport '" + modport->name +
              "' declares it as input",
          location, baseName, member);
    }
  }

  void writeTarget(const ExpressionSyntax& expr, const Scope& scope,
                   const void* site, bool forceWholeNet = false) {
    switch (expr.kind) {
      case SyntaxKind::IdentifierName: {
        const std::string name(expr.as<IdentifierNameSyntax>().identifier.valueText());
        const NameClass kind = scope.resolve(name);
        if (kind == NameClass::ModuleSignal || kind == NameClass::Unknown)
          graph_.addDriver(name, expr.getFirstToken().location(), site);
        return;
      }
      case SyntaxKind::IdentifierSelectName: {
        auto& name = expr.as<IdentifierSelectNameSyntax>();
        if (onSelectChain_)
          (*onSelectChain_)(expr, scope);
        const std::string text(name.identifier.valueText());
        const NameClass kind = scope.resolve(text);
        if (kind == NameClass::ModuleSignal || kind == NameClass::Unknown) {
          std::vector<BitInterval> bits;
          if (!forceWholeNet)
            bits = selectorBitIntervals(name.selectors, scope);
          graph_.addDriver(text, name.identifier.location(), site,
                           std::move(bits));
        }
        for (auto* select : name.selectors) {
          if (select)
            readSelector(*select, scope);
        }
        return;
      }
      case SyntaxKind::ScopedName: {
        auto& scoped = expr.as<ScopedNameSyntax>();
        if (scoped.separator.kind == parsing::TokenKind::Dot) {
          if (scoped.right->kind == SyntaxKind::IdentifierName) {
            auto& member = scoped.right->as<IdentifierNameSyntax>();
            if (interfaceMember(*scoped.left, member.identifier.valueText(),
                                member.identifier.location(), /*write=*/true, scope))
              return;
          }
          else if (scoped.right->kind == SyntaxKind::IdentifierSelectName) {
            auto& member = scoped.right->as<IdentifierSelectNameSyntax>();
            if (interfaceMember(*scoped.left, member.identifier.valueText(),
                                member.identifier.location(), /*write=*/true,
                                scope)) {
              for (auto* select : member.selectors) {
                if (select)
                  readSelector(*select, scope);
              }
              return;
            }
          }
          writeTarget(*scoped.left, scope, site, /*forceWholeNet=*/true);
        }
        return;
      }
      case SyntaxKind::ElementSelectExpression: {
        auto& select = expr.as<ElementSelectExpressionSyntax>();
        if (onSelectChain_)
          (*onSelectChain_)(expr, scope);
        writeTarget(*select.left, scope, site, /*forceWholeNet=*/true);
        if (select.select->selector) {
          if (select.select->selector->kind == SyntaxKind::BitSelect) {
            readExpression(*select.select->selector->as<BitSelectSyntax>().expr, scope);
          }
          else if (RangeSelectSyntax::isKind(select.select->selector->kind)) {
            auto& range = select.select->selector->as<RangeSelectSyntax>();
            readExpression(*range.left, scope);
            readExpression(*range.right, scope);
          }
        }
        return;
      }
      case SyntaxKind::MemberAccessExpression: {
        auto& access = expr.as<MemberAccessExpressionSyntax>();
        if (interfaceMember(*access.left, access.name.valueText(),
                            access.name.location(), /*write=*/true, scope))
          return;
        writeTarget(*access.left, scope, site, /*forceWholeNet=*/true);
        return;
      }
      case SyntaxKind::ParenthesizedExpression:
        writeTarget(*expr.as<ParenthesizedExpressionSyntax>().expression, scope,
                    site, forceWholeNet);
        return;
      case SyntaxKind::ConcatenationExpression:
        for (auto* element : expr.as<ConcatenationExpressionSyntax>().expressions) {
          if (element)
            writeTarget(*element, scope, site, forceWholeNet);
        }
        return;
      case SyntaxKind::StreamingConcatenationExpression:
        for (auto* element :
             expr.as<StreamingConcatenationExpressionSyntax>().expressions) {
          if (element && element->expression)
            writeTarget(*element->expression, scope, site, forceWholeNet);
        }
        return;
      default:
        // Not an lvalue: collect reads instead of inventing a driver.
        readExpression(expr, scope);
        return;
    }
  }

  /// How a called subroutine uses one actual argument.
  enum class ArgumentFlow { Read, Write, ReadWrite };

  /// Formal argument directions of one function/task, in declaration order.
  struct FormalArgument {
    std::string_view name;
    ArgumentFlow flow = ArgumentFlow::Read;
  };

  const SubroutineIR* findSubroutine(std::string_view name) const {
    for (const auto& subroutine : ir_.subroutines) {
      if (subroutine.name == name)
        return &subroutine;
    }
    return nullptr;
  }

  std::vector<FormalArgument> formalArguments(const SubroutineIR& subroutine) const {
    std::vector<FormalArgument> result;
    if (!subroutine.syntax)
      return result;
    const FunctionPortListSyntax* ports = subroutine.syntax->prototype->portList;
    if (!ports)
      return result;

    for (const auto* port : ports->ports) {
      if (!port)
        continue;
      if (port->kind != SyntaxKind::FunctionPort) {
        // A non-ANSI default port supplies no name or direction; keep the
        // positional slot read-only.
        result.push_back(FormalArgument{});
        continue;
      }
      const auto& functionPort = port->as<FunctionPortSyntax>();
      FormalArgument formal;
      if (functionPort.declarator && !functionPort.declarator->name.isMissing())
        formal.name = functionPort.declarator->name.valueText();
      if (functionPort.direction) {
        switch (functionPort.direction.kind) {
          case parsing::TokenKind::OutputKeyword:
            formal.flow = ArgumentFlow::Write;
            break;
          case parsing::TokenKind::InOutKeyword:
          case parsing::TokenKind::RefKeyword:
            formal.flow = ArgumentFlow::ReadWrite;
            break;
          default:
            break;
        }
      }
      result.push_back(formal);
    }
    return result;
  }

  /// Unwraps the expression of an actual argument. Call arguments are property
  /// expressions; an ordinary expression arrives wrapped in a simple sequence.
  static const ExpressionSyntax* expressionOfProperty(const PropertyExprSyntax& property) {
    if (property.kind != SyntaxKind::SimplePropertyExpr)
      return nullptr;
    const auto& simple = property.as<SimplePropertyExprSyntax>();
    if (!simple.expr || simple.expr->kind != SyntaxKind::SimpleSequenceExpr)
      return nullptr;
    return simple.expr->as<SimpleSequenceExprSyntax>().expr;
  }

  void readExpression(const ExpressionSyntax& expr, const Scope& scope) {
    switch (expr.kind) {
      case SyntaxKind::IdentifierName: {
        const std::string name(expr.as<IdentifierNameSyntax>().identifier.valueText());
        const NameClass kind = scope.resolve(name);
        if (kind == NameClass::ModuleSignal || kind == NameClass::Unknown)
          graph_.addSink(name, expr.getFirstToken().location());
        return;
      }
      case SyntaxKind::IdentifierSelectName: {
        auto& name = expr.as<IdentifierSelectNameSyntax>();
        if (onSelectChain_)
          (*onSelectChain_)(expr, scope);
        const std::string text(name.identifier.valueText());
        const NameClass kind = scope.resolve(text);
        if (kind == NameClass::ModuleSignal || kind == NameClass::Unknown)
          graph_.addSink(text, name.identifier.location());
        for (auto* select : name.selectors) {
          if (select)
            readSelector(*select, scope);
        }
        return;
      }
      case SyntaxKind::ScopedName: {
        auto& scoped = expr.as<ScopedNameSyntax>();
        // `struct.field` reads the base; `pkg::name` is not a signal read.
        if (scoped.separator.kind == parsing::TokenKind::Dot) {
          if (scoped.right->kind == SyntaxKind::IdentifierName) {
            auto& member = scoped.right->as<IdentifierNameSyntax>();
            if (interfaceMember(*scoped.left, member.identifier.valueText(),
                                member.identifier.location(), /*write=*/false,
                                scope))
              return;
          }
          else if (scoped.right->kind == SyntaxKind::IdentifierSelectName) {
            auto& member = scoped.right->as<IdentifierSelectNameSyntax>();
            if (interfaceMember(*scoped.left, member.identifier.valueText(),
                                member.identifier.location(), /*write=*/false,
                                scope)) {
              for (auto* select : member.selectors) {
                if (select)
                  readSelector(*select, scope);
              }
              return;
            }
          }
          readExpression(*scoped.left, scope);
        }
        return;
      }
      case SyntaxKind::ParenthesizedExpression:
        readExpression(*expr.as<ParenthesizedExpressionSyntax>().expression, scope);
        return;
      case SyntaxKind::ElementSelectExpression: {
        auto& select = expr.as<ElementSelectExpressionSyntax>();
        if (onSelectChain_)
          (*onSelectChain_)(expr, scope);
        readExpression(*select.left, scope);
        if (select.select->selector) {
          if (select.select->selector->kind == SyntaxKind::BitSelect) {
            readExpression(*select.select->selector->as<BitSelectSyntax>().expr, scope);
          }
          else if (RangeSelectSyntax::isKind(select.select->selector->kind)) {
            auto& range = select.select->selector->as<RangeSelectSyntax>();
            readExpression(*range.left, scope);
            readExpression(*range.right, scope);
          }
        }
        return;
      }
      case SyntaxKind::MemberAccessExpression: {
        auto& access = expr.as<MemberAccessExpressionSyntax>();
        if (interfaceMember(*access.left, access.name.valueText(),
                            access.name.location(), /*write=*/false, scope))
          return;
        readExpression(*access.left, scope);
        return;
      }
      case SyntaxKind::InvocationExpression: {
        auto& invocation = expr.as<InvocationExpressionSyntax>();
        // Do not treat the callee name as a signal; function/task names are
        // registered in the module scope but user functions may not be.
        std::string calleeText;
        if (invocation.left->kind == SyntaxKind::IdentifierName) {
          calleeText = std::string(
              invocation.left->as<IdentifierNameSyntax>().identifier.valueText());
        }
        else if (invocation.left->kind != SyntaxKind::SystemName &&
                 invocation.left->kind != SyntaxKind::ScopedName &&
                 invocation.left->kind != SyntaxKind::IdentifierSelectName) {
          readExpression(*invocation.left, scope);
        }
        // Map actual arguments to the formal directions of a known
        // function/task: an output/ref actual is written, an input actual is
        // read. Without a formal (unknown callee or non-ANSI ports) every
        // argument keeps the historical read-only treatment.
        const SubroutineIR* subroutine =
            calleeText.empty() ? nullptr : findSubroutine(calleeText);
        std::vector<FormalArgument> formals;
        if (subroutine)
          formals = formalArguments(*subroutine);

        auto applyArgument = [&](const ExpressionSyntax* actual, ArgumentFlow flow) {
          if (!actual)
            return;
          if (flow != ArgumentFlow::Read)
            writeTarget(*actual, scope, statementSite_);
          if (flow != ArgumentFlow::Write)
            readExpression(*actual, scope);
        };

        if (invocation.arguments) {
          size_t orderedIndex = 0;
          for (auto* argument : invocation.arguments->parameters) {
            if (!argument)
              continue;
            if (argument->kind == SyntaxKind::OrderedArgument) {
              const PropertyExprSyntax& property =
                  *argument->as<OrderedArgumentSyntax>().expr;
              const ExpressionSyntax* actual = expressionOfProperty(property);
              const ArgumentFlow flow =
                  orderedIndex < formals.size() ? formals[orderedIndex].flow
                                                : ArgumentFlow::Read;
              ++orderedIndex;
              if (actual)
                applyArgument(actual, flow);
              else
                readPropertyExpr(property, scope);
            }
            else if (argument->kind == SyntaxKind::NamedArgument) {
              auto& named = argument->as<NamedArgumentSyntax>();
              ArgumentFlow flow = ArgumentFlow::Read;
              for (const auto& formal : formals) {
                if (formal.name == named.name.valueText()) {
                  flow = formal.flow;
                  break;
                }
              }
              const ExpressionSyntax* actual =
                  named.expr ? expressionOfProperty(*named.expr) : nullptr;
              if (actual)
                applyArgument(actual, flow);
              else if (named.expr)
                readPropertyExpr(*named.expr, scope);
            }
          }
        }
        return;
      }
      case SyntaxKind::ConcatenationExpression:
        for (auto* element : expr.as<ConcatenationExpressionSyntax>().expressions) {
          if (element)
            readExpression(*element, scope);
        }
        return;
      case SyntaxKind::MultipleConcatenationExpression: {
        auto& concat = expr.as<MultipleConcatenationExpressionSyntax>();
        readExpression(*concat.expression, scope);
        for (auto* element : concat.concatenation->expressions) {
          if (element)
            readExpression(*element, scope);
        }
        return;
      }
      case SyntaxKind::StreamingConcatenationExpression: {
        auto& stream = expr.as<StreamingConcatenationExpressionSyntax>();
        if (stream.sliceSize)
          readExpression(*stream.sliceSize, scope);
        for (auto* element : stream.expressions) {
          if (element && element->expression)
            readExpression(*element->expression, scope);
        }
        return;
      }
      case SyntaxKind::ConditionalExpression: {
        auto& conditional = expr.as<ConditionalExpressionSyntax>();
        readPredicate(*conditional.predicate, scope);
        readExpression(*conditional.left, scope);
        readExpression(*conditional.right, scope);
        return;
      }
      default:
        if (PrefixUnaryExpressionSyntax::isKind(expr.kind)) {
          readExpression(*expr.as<PrefixUnaryExpressionSyntax>().operand, scope);
          return;
        }
        if (PostfixUnaryExpressionSyntax::isKind(expr.kind)) {
          readExpression(*expr.as<PostfixUnaryExpressionSyntax>().operand, scope);
          return;
        }
        break;
      case SyntaxKind::CastExpression:
        readExpression(
            *expr.as<CastExpressionSyntax>().right->expression, scope);
        return;
      case SyntaxKind::SignedCastExpression:
        readExpression(*expr.as<SignedCastExpressionSyntax>().inner->expression, scope);
        return;
      case SyntaxKind::BadExpression:
        readExpression(*expr.as<BadExpressionSyntax>().expr, scope);
        return;
      case SyntaxKind::MinTypMaxExpression: {
        auto& mtm = expr.as<MinTypMaxExpressionSyntax>();
        readExpression(*mtm.min, scope);
        readExpression(*mtm.typ, scope);
        readExpression(*mtm.max, scope);
        return;
      }
      case SyntaxKind::InsideExpression: {
        auto& inside = expr.as<InsideExpressionSyntax>();
        readExpression(*inside.expr, scope);
        for (auto* range : inside.ranges->valueRanges) {
          if (range)
            readExpression(*range, scope);
        }
        return;
      }
      case SyntaxKind::ValueRangeExpression: {
        auto& range = expr.as<ValueRangeExpressionSyntax>();
        readExpression(*range.left, scope);
        readExpression(*range.right, scope);
        return;
      }
      case SyntaxKind::IntegerLiteralExpression:
      case SyntaxKind::IntegerVectorExpression:
      case SyntaxKind::RealLiteralExpression:
      case SyntaxKind::TimeLiteralExpression:
      case SyntaxKind::StringLiteralExpression:
      case SyntaxKind::UnbasedUnsizedLiteralExpression:
      case SyntaxKind::NullLiteralExpression:
      case SyntaxKind::EmptyQueueExpression:
      case SyntaxKind::EmptyArgument:
        return;
    }

    if (NameSyntax::isKind(expr.kind)) {
      // Non-identifier names (system names, scoped names, class names) are not
      // module signals. IdentifierSelectName is a select on a name and is
      // handled by its parent expression.
      return;
    }

    // Generic expression fallback: recurse into expression children only, so
    // declarations and field/type names are never read as signals.
    for (uint32_t i = 0; i < expr.getChildCount(); i++) {
      if (auto* child = expr.childNode(i)) {
        if (ExpressionSyntax::isKind(child->kind))
          readExpression(child->as<ExpressionSyntax>(), scope);
      }
    }
  }

  void readPropertyExpr(const PropertyExprSyntax& property, const Scope& scope) {
    if (property.kind == SyntaxKind::SimplePropertyExpr) {
      auto& simple = property.as<SimplePropertyExprSyntax>();
      if (simple.expr && simple.expr->kind == SyntaxKind::SimpleSequenceExpr) {
        auto& sequence = simple.expr->as<SimpleSequenceExprSyntax>();
        readExpression(*sequence.expr, scope);
        return;
      }
    }
    for (uint32_t i = 0; i < property.getChildCount(); i++) {
      if (auto* child = property.childNode(i)) {
        if (child->kind == SyntaxKind::SimplePropertyExpr ||
            child->kind == SyntaxKind::ParenthesizedPropertyExpr)
          readPropertyExpr(child->as<PropertyExprSyntax>(), scope);
      }
    }
  }

  const ModuleIR& ir_;
  NetGraph& graph_;
  const AssignmentCallback* onAssignment_ = nullptr;
  const SelectChainCallback* onSelectChain_ = nullptr;
  const InterfaceAccessContext* interfaces_ = nullptr;
  const InitializerCallback* onInitializer_ = nullptr;
  const std::vector<ResolvedInstance>* instances_ = nullptr;
  /// Diagnostics already reported for each interface member access location.
  std::set<std::string> reportedInterfaceAccess_;
  /// Driver site of the currently walked block; used by call-argument writes.
  const void* statementSite_ = nullptr;
};

/// Merged bit coverage of all drivers that share one site.
struct SiteBitCoverage {
  const void* site = nullptr;
  bool wholeNet = false;
  std::vector<BitInterval> intervals;
};

/// Sorts and merges overlapping closed intervals in place.
void mergeBitIntervals(std::vector<BitInterval>& intervals) {
  if (intervals.empty())
    return;
  std::sort(intervals.begin(), intervals.end(),
            [](const BitInterval& lhs, const BitInterval& rhs) {
              return lhs.lsb != rhs.lsb ? lhs.lsb < rhs.lsb
                                        : lhs.msb < rhs.msb;
            });
  std::vector<BitInterval> merged;
  merged.reserve(intervals.size());
  for (const BitInterval& interval : intervals) {
    if (!merged.empty() && interval.lsb <= merged.back().msb)
      merged.back().msb = std::max(merged.back().msb, interval.msb);
    else
      merged.push_back(interval);
  }
  intervals = std::move(merged);
}

/// True when two sites drive at least one common bit. A site with unknown
/// (whole-net) coverage overlaps every other site.
bool siteCoverageOverlaps(const SiteBitCoverage& lhs,
                          const SiteBitCoverage& rhs) {
  if (lhs.wholeNet || rhs.wholeNet)
    return true;
  for (const BitInterval& left : lhs.intervals) {
    for (const BitInterval& right : rhs.intervals) {
      if (left.msb >= right.lsb && right.msb >= left.lsb)
        return true;
    }
  }
  return false;
}

} // namespace

void collectNetGraph(const ModuleIR& ir, const std::vector<ResolvedInstance>& instances,
                     NetGraph& graph, const AssignmentCallback* onAssignment,
                     const SelectChainCallback* onSelectChain,
                     const InterfaceAccessContext* interfaces,
                     const InitializerCallback* onInitializer) {
  Walker walker(ir, graph, onAssignment, onSelectChain, interfaces, onInitializer);
  walker.setInstances(&instances);
  walker.run();
}

NetGraph::DirectionResult NetGraph::inferDirections(const std::vector<DeclIR>& decls,
                                                    bool portCheck) const {
  DirectionResult result;
  std::map<std::string, const DeclIR*> explicitInfo;
  std::map<std::string, bool> declared;
  for (const auto& decl : decls) {
    declared.emplace(decl.name, true);
    auto it = explicitInfo.find(decl.name);
    if (it == explicitInfo.end() ||
        (it->second->inGenerate && !decl.inGenerate) ||
        (it->second->inGenerate == decl.inGenerate &&
         !it->second->hasExplicitDirection && decl.hasExplicitDirection)) {
      explicitInfo[decl.name] = &decl;
    }
  }

  std::vector<std::string> names;
  names.reserve(nodes_.size() + explicitInfo.size());
  for (const auto& [name, node] : nodes_) {
    (void)node;
    names.push_back(name);
  }
  for (const auto& [name, decl] : explicitInfo) {
    (void)decl;
    if (!nodes_.contains(name))
      names.push_back(name);
  }
  std::sort(names.begin(), names.end());

  for (const auto& name : names) {
    const Node* node = find(name);
    const bool hasDriver = node && !node->drivers.empty();
    const bool hasSink = node && !node->sinks.empty();
    const DeclIR* decl = explicitInfo.count(name) ? explicitInfo[name] : nullptr;

    PortDir direction = PortDir::NonPort;
    if (decl && decl->hasInitializer && !decl->hasExplicitDirection) {
      // A declarator initializer gives the variable its own storage: it is
      // internal regardless of reads/drives and must never become a port. A
      // port declaration with a default value keeps its declared direction
      // and is emitted on purpose (the default is part of the port).
      direction = PortDir::NonPort;
    }
    else if (decl && decl->inGenerate) {
      // A pass-through declaration inside a generate construct is local to
      // that construct, which is printed verbatim: it never becomes a module
      // port, whatever its driver/load pattern suggests.
      direction = PortDir::NonPort;
    }
    else if (decl && decl->hasExplicitDirection) {
      direction = decl->direction;
      if (decl->isInterface)
        direction = PortDir::Interface;
    }
    else if (hasDriver && hasSink) {
      direction = PortDir::NonPort;
    }
    else if (hasDriver) {
      direction = PortDir::Output;
    }
    else if (hasSink) {
      direction = PortDir::Input;
    }
    else {
      // Declared but never used: keep the signal and warn, like a lint.
      result.diagnostics.push_back(Diagnostic::warning(
          "mhdl::infer.unused-signal",
          "signal '" + name + "' has no driver and no load", decl ? decl->location
                                                                  : SourceLocation()));
      direction = PortDir::NonPort;
    }
    result.directions[name] = direction;

    if (!portCheck || direction == PortDir::Interface ||
        direction == PortDir::NonPort)
      continue;

    if (decl && decl->hasExplicitDirection) {
      // Explicit direction: check that the declared usage exists and that an
      // input is not driven.
      if (direction == PortDir::Input && hasDriver) {
        result.diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.portchk",
            "port '" + name + "' is declared input but is driven", decl->location));
      }
      if (direction == PortDir::Input && !hasSink) {
        result.diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.portchk",
            "missing input '" + name + "' (no load)", decl->location));
      }
      if (direction == PortDir::Output && !hasDriver) {
        result.diagnostics.push_back(Diagnostic::error(
            "mhdl::infer.portchk",
            "missing output '" + name + "' (no driver)", decl->location));
      }
      if (direction == PortDir::Inout) {
        if (!hasDriver) {
          result.diagnostics.push_back(Diagnostic::error(
              "mhdl::infer.portchk",
              "missing driver for inout '" + name + "'", decl->location));
        }
        if (!hasSink) {
          result.diagnostics.push_back(Diagnostic::error(
              "mhdl::infer.portchk",
              "missing load for inout '" + name + "'", decl->location));
        }
      }
    }
    else {
      const char* kind = direction == PortDir::Input ? "input" : "output";
      result.diagnostics.push_back(Diagnostic::error(
          "mhdl::infer.portchk",
          std::string("new ") + kind + " '" + name + "'", decl ? decl->location
                                                               : SourceLocation()));
    }
  }

  // Lint findings.
  for (const auto& [name, node] : nodes_) {
    std::vector<SiteBitCoverage> coverage;
    // Coverage entry of each driver, parallel to node.drivers.
    std::vector<size_t> driverCoverage(node.drivers.size(), 0);
    for (size_t index = 0; index < node.drivers.size(); ++index) {
      const void* site =
          index < node.driverSites.size() ? node.driverSites[index] : nullptr;
      auto entry = std::find_if(
          coverage.begin(), coverage.end(),
          [site](const SiteBitCoverage& candidate) {
            return candidate.site == site;
          });
      if (entry == coverage.end()) {
        coverage.push_back(SiteBitCoverage{site, false, {}});
        entry = std::prev(coverage.end());
      }
      driverCoverage[index] =
          static_cast<size_t>(entry - coverage.begin());
      if (entry->wholeNet)
        continue;
      if (index >= node.driverBits.size() || node.driverBits[index].empty()) {
        entry->wholeNet = true;
        entry->intervals.clear();
      }
      else {
        entry->intervals.insert(entry->intervals.end(),
                                node.driverBits[index].begin(),
                                node.driverBits[index].end());
      }
    }
    for (SiteBitCoverage& entry : coverage) {
      if (!entry.wholeNet)
        mergeBitIntervals(entry.intervals);
    }

    std::vector<bool> participating(coverage.size(), false);
    for (size_t lhs = 0; lhs < coverage.size(); ++lhs) {
      for (size_t rhs = lhs + 1; rhs < coverage.size(); ++rhs) {
        if (siteCoverageOverlaps(coverage[lhs], coverage[rhs])) {
          participating[lhs] = true;
          participating[rhs] = true;
        }
      }
    }
    const size_t participantCount = static_cast<size_t>(
        std::count(participating.begin(), participating.end(), true));
    if (participantCount > 1) {
      // Report at the first participating driver in source order and evaluate
      // exit-style EVARs (exitonlintwarning) at the last participating driver.
      // Drivers of disjoint sites must not move either location.
      SourceLocation primaryLocation;
      SourceLocation controlLocation;
      for (size_t index = 0; index < node.drivers.size(); ++index) {
        if (!participating[driverCoverage[index]])
          continue;
        const SourceLocation driver = node.drivers[index];
        if (!driver.valid())
          continue;
        if (!primaryLocation.valid() || driver < primaryLocation)
          primaryLocation = driver;
        if (!controlLocation.valid() || controlLocation < driver)
          controlLocation = driver;
      }
      Diagnostic diagnostic = Diagnostic::warning(
          "mhdl::infer.multi-driver",
          "net '" + name + "' has " + std::to_string(participantCount) +
              " drivers",
          primaryLocation);
      if (diagnostic.location.valid())
        diagnostic.controlLocation = controlLocation;
      result.diagnostics.push_back(std::move(diagnostic));
    }
  }
  // Outputs are roots of the module boundary; having no internal load is
  // normal, so no unused-output lint is reported.

  sortDiagnostics(result.diagnostics);
  return result;
}

} // namespace mhdlc::infer
