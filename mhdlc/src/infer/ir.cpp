#include "mhdlc/infer/ir.hh"

#include <algorithm>
#include <cctype>
#include <set>
#include <utility>

#include "mhdlc/infer/width.hh"
#include "mhdlc/lower/lower_internal.hh"
#include "mhdlc/module_db.hh"

namespace mhdlc::infer {
namespace {

using namespace slang;
using namespace slang::syntax;

/// ModuleDB::find lazily fills a cache, so a const reference is still logically
/// mutable from the inference engine's point of view.
const ModuleInterface* lookupModule(const ModuleDB& db, std::string_view name) {
  return const_cast<ModuleDB&>(db).find(name);
}

const DataTypeSyntax* headerDataType(const PortHeaderSyntax& header) {
  switch (header.kind) {
    case SyntaxKind::NetPortHeader:
      return header.as<NetPortHeaderSyntax>().dataType;
    case SyntaxKind::VariablePortHeader:
      return header.as<VariablePortHeaderSyntax>().dataType;
    default:
      return nullptr;
  }
}

PortDir headerDirection(const PortHeaderSyntax& header, bool& hasDirection) {
  hasDirection = false;
  switch (header.kind) {
    case SyntaxKind::NetPortHeader: {
      auto& net = header.as<NetPortHeaderSyntax>();
      hasDirection = static_cast<bool>(net.direction);
      return hasDirection ? portDirOf(net.direction) : PortDir::Input;
    }
    case SyntaxKind::VariablePortHeader: {
      auto& var = header.as<VariablePortHeaderSyntax>();
      hasDirection = static_cast<bool>(var.direction);
      return hasDirection ? portDirOf(var.direction) : PortDir::Input;
    }
    case SyntaxKind::InterfacePortHeader:
      hasDirection = true;
      return PortDir::Interface;
    default:
      return PortDir::Input;
  }
}

/// How a `Type name;` data declaration is interpreted. A module or interface
/// wins over a type of the same name; an unknown name stays a declaration,
/// preserving the M1 fallback for `Type var;`.
enum class NamedDeclarationKind {
  /// A data declaration: a known typedef or an unresolved type name.
  Data,
  /// A module instance; the enclosing module body infers its connections.
  ModuleInstance,
  /// An interface instance declared without parentheses (`bus_if bus;`),
  /// MetaHDL sugar for `bus_if bus();` (D1). Lowering always emits the
  /// parenthesized form.
  InterfaceInstance,
};

NamedDeclarationKind classifyNamedDeclaration(const DataDeclarationSyntax& decl,
                                               const ModuleDB& db) {
  if (!decl.modifiers.empty() || decl.declarators.size() != 1)
    return NamedDeclarationKind::Data;
  if (decl.type->kind != SyntaxKind::NamedType)
    return NamedDeclarationKind::Data;
  auto& named = decl.type->as<NamedTypeSyntax>();
  if (named.name->kind != SyntaxKind::IdentifierName)
    return NamedDeclarationKind::Data;
  if (decl.declarators[0]->initializer)
    return NamedDeclarationKind::Data;
  auto name = named.name->as<IdentifierNameSyntax>().identifier.valueText();
  if (lookupModule(db, name) != nullptr)
    return NamedDeclarationKind::ModuleInstance;
  if (db.findType(name) != nullptr)
    return NamedDeclarationKind::Data;
  if (db.findInterface(name) != nullptr)
    return NamedDeclarationKind::InterfaceInstance;
  // Interface-only sources are indexed by their file stem, so a module that
  // never instantiates a module of this name has not loaded the definition
  // yet. The lazy lookup registers an interface-only source; `find` throws for
  // a located file that declares neither, matching the module lookup above.
  const_cast<ModuleDB&>(db).find(name);
  if (db.findInterface(name) != nullptr)
    return NamedDeclarationKind::InterfaceInstance;
  return NamedDeclarationKind::Data;
}

bool isInstanceDeclaration(const DataDeclarationSyntax& decl, const ModuleDB& db) {
  return classifyNamedDeclaration(decl, db) != NamedDeclarationKind::Data;
}

const SyntaxNode* caseItemClause(const CaseItemSyntax& item) {
  switch (item.kind) {
    case SyntaxKind::StandardCaseItem:
      return item.as<StandardCaseItemSyntax>().clause;
    case SyntaxKind::DefaultCaseItem:
      return item.as<DefaultCaseItemSyntax>().clause;
    default:
      return nullptr;
  }
}

/// Builds the source-order generate tree that ModuleIR exposes.
///
/// Every `generate ... endgenerate` region and every bare if/case/for generate
/// at module level becomes a GenerateNodeIR; nested constructs and
/// `begin ... end` generate blocks become child scopes. Task A1 only records
/// the tree, so the per-scope inference tables stay empty; the historical
/// flattening of region members into the module IR is unchanged.
class GenerateTreeBuilder {
public:
  explicit GenerateTreeBuilder(const ModuleDB& db) : db_(db) {}

  /// Classifies every module member (ModuleIR::body) and builds the top-level
  /// generate constructs. @a nodes owns constructs pointed to by Nested body
  /// entries.
  void buildModuleBody(const SyntaxList<MemberSyntax>& members,
                       std::vector<GenerateMemberIR>& body,
                       std::vector<std::unique_ptr<GenerateNodeIR>>& nodes) {
    size_t index = 0;
    for (const auto* member : members) {
      if (member)
        body.push_back(makeMember(*member, index, nodes, /* moduleLevel */ true));
      ++index;
    }
  }

private:
  GenerateMemberIR makeMember(const MemberSyntax& member, size_t index,
                              std::vector<std::unique_ptr<GenerateNodeIR>>& owner,
                              bool moduleLevel) {
    GenerateMemberIR result;
    result.syntax = &member;
    result.index = index;
    switch (member.kind) {
      case SyntaxKind::GenerateRegion:
      case SyntaxKind::IfGenerate:
      case SyntaxKind::CaseGenerate:
      case SyntaxKind::LoopGenerate:
        result.kind = GenerateMemberIR::Kind::Nested;
        owner.push_back(buildNode(member));
        result.node = owner.back().get();
        result.containsMetaHDL = result.node->containsMetaHDL;
        return result;
      case SyntaxKind::GenerateBlock:
        // A standalone generate block is not a generate root at module level
        // (M1 only diagnoses constructs), but it is a member scope inside a
        // construct and keeps its nested members visible to the tree walk.
        if (!moduleLevel) {
          result.kind = GenerateMemberIR::Kind::Nested;
          owner.push_back(buildNode(member));
          result.node = owner.back().get();
          result.containsMetaHDL = result.node->containsMetaHDL;
        }
        return result;
      case SyntaxKind::MetaHDLFFStatement:
      case SyntaxKind::MetaHDLFSMStatement:
      case SyntaxKind::MetaHDLFSMNCStatement:
        result.kind = GenerateMemberIR::Kind::Block;
        result.containsMetaHDL = true;
        return result;
      case SyntaxKind::MetaHDLNonPortDeclaration:
        result.kind = GenerateMemberIR::Kind::Decl;
        result.containsMetaHDL = true;
        return result;
      case SyntaxKind::MetaHDLInstance:
        result.kind = GenerateMemberIR::Kind::Instance;
        result.containsMetaHDL = true;
        return result;
      case SyntaxKind::DataDeclaration:
        // `moda u;` only becomes an instance once ModuleDB resolves its type,
        // exactly like the module-body flattening path.
        if (isInstanceDeclaration(member.as<DataDeclarationSyntax>(), db_)) {
          result.kind = GenerateMemberIR::Kind::Instance;
          result.containsMetaHDL = true;
          return result;
        }
        result.kind = GenerateMemberIR::Kind::Decl;
        return result;
      case SyntaxKind::NetDeclaration:
      case SyntaxKind::PortDeclaration:
      case SyntaxKind::MetaHDLForcePortDeclaration:
        result.kind = GenerateMemberIR::Kind::Decl;
        return result;
      case SyntaxKind::ContinuousAssign:
      case SyntaxKind::AlwaysBlock:
      case SyntaxKind::AlwaysCombBlock:
      case SyntaxKind::AlwaysFFBlock:
      case SyntaxKind::AlwaysLatchBlock:
      case SyntaxKind::InitialBlock:
      case SyntaxKind::FinalBlock:
      case SyntaxKind::MetaHDLControlStatement:
      case SyntaxKind::MetaHDLMessageStatement:
      case SyntaxKind::MetaHDLExitStatement:
      case SyntaxKind::MetaHDLParseStatement:
      case SyntaxKind::MetaHDLRawCode:
        result.kind = GenerateMemberIR::Kind::Block;
        return result;
      case SyntaxKind::HierarchyInstantiation:
        result.kind = GenerateMemberIR::Kind::Instance;
        return result;
      case SyntaxKind::ParameterDeclarationStatement:
        result.kind = GenerateMemberIR::Kind::Parameter;
        return result;
      case SyntaxKind::FunctionDeclaration:
      case SyntaxKind::TaskDeclaration:
        result.kind = GenerateMemberIR::Kind::Subroutine;
        return result;
      default:
        return result;
    }
  }

  std::unique_ptr<GenerateNodeIR> buildNode(const MemberSyntax& construct) {
    auto node = std::make_unique<GenerateNodeIR>();
    node->syntax = &construct;
    node->order = nextOrder_++;
    switch (construct.kind) {
      case SyntaxKind::GenerateRegion:
        node->kind = GenerateKind::Region;
        addMemberBranch(*node, construct,
                        construct.as<GenerateRegionSyntax>().members);
        break;
      case SyntaxKind::GenerateBlock:
        node->kind = GenerateKind::Region;
        addMemberBranch(*node, construct,
                        construct.as<GenerateBlockSyntax>().members);
        break;
      case SyntaxKind::LoopGenerate: {
        auto& loop = construct.as<LoopGenerateSyntax>();
        node->kind = GenerateKind::Loop;
        node->genvarName = std::string(loop.identifier.valueText());
        node->initExpr = loop.initialExpr;
        node->stopExpr = loop.stopExpr;
        node->stepExpr = loop.iterationExpr;
        addBodyBranch(*node, *loop.block);
        break;
      }
      case SyntaxKind::IfGenerate: {
        auto& ifGenerate = construct.as<IfGenerateSyntax>();
        node->kind = GenerateKind::If;
        node->condition = ifGenerate.condition;
        // Child order of IfGenerateSyntax is then-block, then else-clause.
        addBodyBranch(*node, *ifGenerate.block);
        if (ifGenerate.elseClause)
          addBodyBranch(*node, *ifGenerate.elseClause->clause);
        break;
      }
      case SyntaxKind::CaseGenerate: {
        auto& caseGenerate = construct.as<CaseGenerateSyntax>();
        node->kind = GenerateKind::Case;
        node->condition = caseGenerate.condition;
        for (const auto* item : caseGenerate.items) {
          const SyntaxNode* clause = item ? caseItemClause(*item) : nullptr;
          if (!clause)
            continue;
          node->branches.emplace_back();
          GenerateBranchIR& branch = node->branches.back();
          branch.item = item;
          branch.body = clause;
          buildBody(*clause, branch.scope);
        }
        break;
      }
      default:
        break;
    }
    for (const auto& branch : node->branches) {
      if (branch.scope.containsMetaHDL)
        node->containsMetaHDL = true;
    }
    return node;
  }

  void addBodyBranch(GenerateNodeIR& node, const SyntaxNode& body) {
    node.branches.emplace_back();
    GenerateBranchIR& branch = node.branches.back();
    branch.body = &body;
    buildBody(body, branch.scope);
  }

  /// A region body is always a member list owned by the construct itself.
  void addMemberBranch(GenerateNodeIR& node, const MemberSyntax& construct,
                       const SyntaxList<MemberSyntax>& members) {
    node.branches.emplace_back();
    GenerateBranchIR& branch = node.branches.back();
    branch.body = &construct;
    branch.scope.block = &construct;
    buildMembers(members, branch.scope);
  }

  /// Fills the scope of one branch body: a `begin ... end` block contributes
  /// its member list, a single generate item is a one-member scope (this is
  /// also how an `else if` chain is represented).
  void buildBody(const SyntaxNode& body, GenerateScopeIR& scope) {
    if (body.kind == SyntaxKind::GenerateBlock) {
      auto& block = body.as<GenerateBlockSyntax>();
      scope.block = &block;
      buildMembers(block.members, scope);
      return;
    }
    const auto* member = body.as_if<MemberSyntax>();
    if (!member)
      return;
    scope.block = member;
    scope.members.push_back(
        makeMember(*member, /* index */ 0, scope.nodes, /* moduleLevel */ false));
    if (scope.members.back().containsMetaHDL)
      scope.containsMetaHDL = true;
  }

  void buildMembers(const SyntaxList<MemberSyntax>& members, GenerateScopeIR& scope) {
    size_t index = 0;
    for (const auto* member : members) {
      if (member) {
        scope.members.push_back(
            makeMember(*member, index, scope.nodes, /* moduleLevel */ false));
        if (scope.members.back().containsMetaHDL)
          scope.containsMetaHDL = true;
      }
      ++index;
    }
  }

  const ModuleDB& db_;
  size_t nextOrder_ = 0;
};

/// Populates the inference tables of every branch scope inference may visit.
///
/// An active construct (one whose subtree contains MetaHDL) and every construct
/// nested inside it are lowered as part of the same subtree, even when a nested
/// construct is pure SystemVerilog: its assignments can still use the outer
/// iteration's locals and genvars. Populating once per branch (not per
/// iteration) keeps local names out of the module IR.
void populateActiveGenerateScopes(GenerateNodeIR& node, const ModuleDB& db,
                                  bool enclosingActive, const Scope* localScope) {
  if (!enclosingActive && !node.containsMetaHDL)
    return;
  for (auto& branch : node.branches) {
    populateGenerateScope(branch.scope, db, localScope);
    for (auto& nested : branch.scope.nodes) {
      if (nested)
        populateActiveGenerateScopes(*nested, db, /* enclosingActive */ true,
                                     localScope);
    }
  }
}

/// The three components of a named type reference: `pkg::name` plus any packed
/// selectors attached to the final identifier (`name [3:0]`).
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

/// Source text lowering prints for a named type: the final identifier plus any
/// packed selectors attached to it (`byte_t [3:0]`), without the package
/// qualifier (the synthesized `import pkg::*;` makes the unqualified name
/// resolve). Selector text is kept verbatim so the emitted declaration neither
/// loses the packed array shape nor gains the typedef's internal packed range.
std::string namedTypeSourceText(const DataTypeSyntax& type,
                                const NamedTypeParts& parts) {
  std::string text = parts.name;
  if (text.empty() || parts.selectorCount == 0)
    return text;
  const NameSyntax* name = type.as<NamedTypeSyntax>().name;
  while (name->kind == SyntaxKind::ScopedName)
    name = name->as<ScopedNameSyntax>().right;
  if (name->kind != SyntaxKind::IdentifierSelectName)
    return text;
  bool first = true;
  for (const ElementSelectSyntax* selector :
       name->as<IdentifierSelectNameSyntax>().selectors) {
    if (!selector)
      continue;
    std::string part = lower::syntaxText(*selector);
    size_t begin = 0;
    while (begin < part.size() && std::isspace(static_cast<unsigned char>(part[begin])))
      ++begin;
    size_t end = part.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(part[end - 1])))
      --end;
    // Dimensions stay adjacent as a packed-array run: one space separates the
    // type name from the first selector, the run itself is contiguous.
    if (first)
      text += ' ';
    if (begin == end)
      text += printCompact(*selector);
    else
      text.append(part, begin, end - begin);
    first = false;
  }
  return text;
}

/// Typed-declaration metadata resolved from the syntax and ModuleDB.
struct DeclaredType {
  bool isTyped = false;
  std::string typeName;
  std::string typePackage;
  std::string typeText;
  IbTypeKind typeKind = IbTypeKind::Unknown;
  bool unpacked = false;
  std::string canonicalName;
  std::string canonicalPackage;
  bool packedSelectorsOnUnpacked = false;
  bool resolved = false;
  std::string widthExpr;
  bool widthUnknown = true;
};

/// Resolves the declaration type of one declarator group.
///
/// Named types are looked up in the module database. Inline struct/union/enum
/// types are self-contained: they have no name/package but keep their source
/// text for lowering. Every other type is a plain vector and leaves the typed
/// fields empty.
///
/// @a localScope is the module scope owning the module-body typedef table. A
/// name declared there shadows an IB typedef: the declaration keeps the local
/// name and is resolved by the width engine from the local definition instead of
/// the module database (whose global table also contains other modules'
/// same-named typedefs).
DeclaredType resolveDeclaredType(const DataTypeSyntax* type, const ModuleDB& db,
                                 const Scope* localScope) {
  DeclaredType result;
  if (!type)
    return result;
  if (type->kind == SyntaxKind::NamedType) {
    const NamedTypeParts parts = splitNamedType(type->as<NamedTypeSyntax>());
    result.isTyped = true;
    result.typeName = parts.name;
    result.typePackage = parts.package;
    result.typeText = namedTypeSourceText(*type, parts);
    if (result.typeText.empty())
      result.typeText = printCompact(*type);
    // A packed selector on a named type declares a packed array of the
    // typedef; the definition still resolves, and width inference multiplies
    // the base width by every selector dimension.
    if (!parts.valid)
      return result;
    if (parts.package.empty() && localScope && localScope->hasLocalTypedef(parts.name))
      return result;
    const IbTypeInfo* info =
        parts.package.empty() ? db.findType(parts.name)
                              : db.findType(parts.name, parts.package);
    if (!info)
      return result;
    result.typeName = info->name;
    result.typePackage = info->package;
    result.typeKind = info->kind;
    result.unpacked = info->unpacked;
    result.canonicalName =
        info->canonicalName.empty() ? info->name : info->canonicalName;
    result.canonicalPackage = info->canonicalPackage;
    result.packedSelectorsOnUnpacked = info->packedSelectorsOnUnpacked;
    result.resolved = true;
    result.widthExpr = info->widthExpr;
    result.widthUnknown = info->widthUnknown;
    return result;
  }
  switch (type->kind) {
    case SyntaxKind::StructType:
      result.isTyped = true;
      result.typeKind = IbTypeKind::Struct;
      result.unpacked =
          type->as<StructUnionTypeSyntax>().packed.kind == parsing::TokenKind::Unknown;
      result.canonicalName = inlineTypeIdentity(*type);
      result.packedSelectorsOnUnpacked =
          result.unpacked &&
          !type->as<StructUnionTypeSyntax>().dimensions.empty();
      break;
    case SyntaxKind::UnionType:
      result.isTyped = true;
      result.typeKind = IbTypeKind::Union;
      result.unpacked =
          type->as<StructUnionTypeSyntax>().packed.kind == parsing::TokenKind::Unknown;
      result.canonicalName = inlineTypeIdentity(*type);
      result.packedSelectorsOnUnpacked =
          result.unpacked &&
          !type->as<StructUnionTypeSyntax>().dimensions.empty();
      break;
    case SyntaxKind::EnumType:
      result.isTyped = true;
      result.typeKind = IbTypeKind::Enum;
      result.canonicalName = inlineTypeIdentity(*type);
      break;
    default:
      return result;
  }
  result.typeText = printCompact(*type);
  return result;
}

/// Source text of a declarator's unpacked dimensions, in source order and
/// bracket-inclusive (`[N:0]`, `[3:0][7:0]`).
///
/// The trivia before the first `[` separates the name from the dimension; it is
/// trimmed so lowering joins the run to the synthesized name with one explicit
/// space. Comments inside the run are preserved verbatim.
std::string unpackedDimensionText(const DeclaratorSyntax& declarator) {
  std::string result;
  for (const auto* dimension : declarator.dimensions) {
    if (!dimension)
      continue;
    std::string text = lower::syntaxText(*dimension);
    size_t begin = 0;
    while (begin < text.size() &&
           std::isspace(static_cast<unsigned char>(text[begin])))
      ++begin;
    size_t end = text.size();
    while (end > begin &&
           std::isspace(static_cast<unsigned char>(text[end - 1])))
      --end;
    result.append(text, begin, end - begin);
  }
  return result;
}

/// Appends one `DeclIR` per declarator without registering the names anywhere.
///
/// Module bodies and generate scopes share this builder: the module body
/// registers the names in its module scope afterwards, while a generate scope
/// keeps them pending until a concrete iteration creates its local scope.
void appendDeclarators(std::vector<DeclIR>& out, DeclIR::Kind kind,
                       const MemberSyntax& member, const DataTypeSyntax* type,
                       const SeparatedSyntaxList<DeclaratorSyntax>& declarators,
                       bool isPort, bool hasDirection, PortDir direction,
                       const ModuleDB& db, bool inGenerate,
                       const Scope* localScope = nullptr) {
  // One initialized declarator makes the whole member a verbatim declaration:
  // lowering prints the member once, so every declarator of it is internal and
  // skipped by the declaration synthesizer.
  bool anyInitializer = false;
  for (auto* declarator : declarators) {
    if (declarator && declarator->initializer) {
      anyInitializer = true;
      break;
    }
  }
  const DeclaredType declaredType = resolveDeclaredType(type, db, localScope);
  for (auto* declarator : declarators) {
    if (!declarator || declarator->name.isMissing())
      continue;
    DeclIR decl;
    decl.kind = kind;
    decl.name = std::string(declarator->name.valueText());
    decl.isPort = isPort;
    decl.hasExplicitDirection = hasDirection;
    decl.direction = direction;
    decl.type = type;
    decl.isTyped = declaredType.isTyped;
    decl.typeName = declaredType.typeName;
    decl.typePackage = declaredType.typePackage;
    decl.typeText = declaredType.typeText;
    decl.typeKind = declaredType.typeKind;
    decl.typeUnpacked = declaredType.unpacked;
    decl.typeCanonicalName = declaredType.canonicalName;
    decl.typeCanonicalPackage = declaredType.canonicalPackage;
    decl.typePackedSelectorsOnUnpacked = declaredType.packedSelectorsOnUnpacked;
    decl.typeResolved = declaredType.resolved;
    decl.typeWidthExpr = declaredType.widthExpr;
    decl.typeWidthUnknown = declaredType.widthUnknown;
    decl.declarator = declarator;
    decl.member = &member;
    decl.hasInitializer = anyInitializer;
    decl.inGenerate = inGenerate;
    decl.unpackedDimsText = unpackedDimensionText(*declarator);
    decl.location = declarator->name.location();
    out.push_back(std::move(decl));
  }
}

void addDeclarators(ModuleIR& ir, DeclIR::Kind kind, const MemberSyntax& member,
                    const DataTypeSyntax* type,
                    const SeparatedSyntaxList<DeclaratorSyntax>& declarators,
                    bool isPort, bool hasDirection, PortDir direction,
                    const ModuleDB& db, bool inGenerate) {
  const size_t begin = ir.decls.size();
  appendDeclarators(ir.decls, kind, member, type, declarators, isPort, hasDirection,
                    direction, db, inGenerate, ir.moduleScope.get());
  for (size_t index = begin; index < ir.decls.size(); ++index) {
    const DeclIR& decl = ir.decls[index];
    size_t dims = 0;
    if (decl.declarator)
      dims = decl.declarator->dimensions.size();
    else
      dims = static_cast<size_t>(std::count(
          decl.unpackedDimsText.begin(), decl.unpackedDimsText.end(), '['));
    ir.moduleScope->addSignal(decl.name, decl.type, dims);
  }
}

void appendPortDeclarations(std::vector<DeclIR>& out, const PortDeclarationSyntax& decl,
                            const ModuleDB& db, bool inGenerate,
                            const Scope* localScope) {
  bool hasDirection = false;
  const PortDir direction = headerDirection(*decl.header, hasDirection);
  const bool isInterface = decl.header->kind == SyntaxKind::InterfacePortHeader;
  if (isInterface) {
    auto& header = decl.header->as<InterfacePortHeaderSyntax>();
    std::string modport;
    if (header.modport)
      modport = std::string(header.modport->member.valueText());
    for (auto* declarator : decl.declarators) {
      if (!declarator || declarator->name.isMissing())
        continue;
      DeclIR info;
      info.kind = DeclIR::Kind::Port;
      info.name = std::string(declarator->name.valueText());
      info.isPort = true;
      info.hasExplicitDirection = true;
      info.isInterface = true;
      info.direction = PortDir::Interface;
      info.modport = modport;
      if (header.nameOrKeyword.kind != parsing::TokenKind::InterfaceKeyword)
        info.typeText = std::string(header.nameOrKeyword.valueText());
      info.declarator = declarator;
      info.member = &decl;
      info.inGenerate = inGenerate;
      info.unpackedDimsText = unpackedDimensionText(*declarator);
      info.location = declarator->name.location();
      out.push_back(std::move(info));
    }
    return;
  }

  const DataTypeSyntax* type = headerDataType(*decl.header);
  appendDeclarators(out, DeclIR::Kind::Port, decl, type, decl.declarators,
                    /* isPort */ true, hasDirection || direction != PortDir::Input,
                    direction, db, inGenerate, localScope);
}

void addPortDeclaration(ModuleIR& ir, const PortDeclarationSyntax& decl,
                        const ModuleDB& db, bool inGenerate) {
  const size_t begin = ir.decls.size();
  appendPortDeclarations(ir.decls, decl, db, inGenerate, ir.moduleScope.get());
  for (size_t index = begin; index < ir.decls.size(); ++index) {
    const DeclIR& decl = ir.decls[index];
    size_t dims = 0;
    if (decl.declarator)
      dims = decl.declarator->dimensions.size();
    else
      dims = static_cast<size_t>(std::count(
          decl.unpackedDimsText.begin(), decl.unpackedDimsText.end(), '['));
    ir.moduleScope->addSignal(decl.name,
                              decl.isInterface ? nullptr : decl.type, dims);
  }
}

void appendParameters(std::vector<ParamIR>& out,
                      const ParameterDeclarationStatementSyntax& stmt) {
  const ParameterDeclarationBaseSyntax& parameter = *stmt.parameter;
  const bool local = parameter.keyword.kind == parsing::TokenKind::LocalParamKeyword;
  if (parameter.kind == SyntaxKind::ParameterDeclaration) {
    auto& decl = parameter.as<ParameterDeclarationSyntax>();
    for (auto* declarator : decl.declarators) {
      if (!declarator || declarator->name.isMissing())
        continue;
      ParamIR info;
      info.name = std::string(declarator->name.valueText());
      info.type = decl.type;
      info.local = local;
      info.location = declarator->name.location();
      info.unpackedDimsText = unpackedDimensionText(*declarator);
      if (declarator->initializer)
        info.defaultValue = declarator->initializer->expr;
      out.push_back(std::move(info));
    }
  }
  else if (parameter.kind == SyntaxKind::TypeParameterDeclaration) {
    // Type parameters have no width value; record the name so it is never
    // mistaken for an implicit net.
    auto& decl = parameter.as<TypeParameterDeclarationSyntax>();
    for (auto* assignment : decl.declarators) {
      if (!assignment || assignment->name.isMissing())
        continue;
      ParamIR info;
      info.name = std::string(assignment->name.valueText());
      info.local = local;
      info.location = assignment->name.location();
      out.push_back(std::move(info));
    }
  }
}

void addParameters(ModuleIR& ir, const ParameterDeclarationStatementSyntax& stmt) {
  const size_t begin = ir.params.size();
  appendParameters(ir.params, stmt);
  for (size_t index = begin; index < ir.params.size(); ++index) {
    const ParamIR& info = ir.params[index];
    ir.moduleScope->addParam(info.name, info.defaultValue, info.type,
                             info.local);
  }
}

void addSubroutine(ModuleIR& ir, const FunctionDeclarationSyntax& fn) {
  SubroutineIR info;
  info.kind = fn.kind == SyntaxKind::TaskDeclaration ? SubroutineIR::Kind::Task
                                                     : SubroutineIR::Kind::Function;
  info.name = std::string(fn.prototype->name->getFirstToken().valueText());
  info.returnType = fn.prototype->returnType;
  info.syntax = &fn;
  info.scope = createSubroutineScope(fn, *ir.moduleScope);
  if (info.kind == SubroutineIR::Kind::Function && !info.name.empty()) {
    // A function's name is its return variable inside the body: assignments to
    // it are locals, not module-level drivers.
    info.scope->addLocal(info.name, info.returnType);
  }
  ir.moduleScope->addSubroutine(info.name, info.returnType);
  ir.subroutines.push_back(std::move(info));
}

void addControl(ModuleIR& ir, const MetaHDLControlStatementSyntax& stmt, size_t order) {
  ControlIR control;
  control.name = std::string(stmt.name.valueText());
  control.location = stmt.name.location();
  control.order = order;
  if (stmt.op) {
    control.op = stmt.op.kind == parsing::TokenKind::Plus ? ControlIR::Op::Plus : ControlIR::Op::Minus;
  }
  else if (stmt.equals || stmt.value) {
    // The legacy spelling allows the value without `=`.
    control.op = ControlIR::Op::Assign;
    control.value = stmt.value;
  }
  if (stmt.value) {
    if (stmt.value->kind == SyntaxKind::IntegerLiteralExpression) {
      const std::string text(stmt.value->as<LiteralExpressionSyntax>().literal.rawText());
      std::string digits;
      for (char c : text) {
        if (c != '_')
          digits.push_back(c);
      }
      try {
        control.number = std::stoll(digits);
      }
      catch (...) {
        control.number.reset();
      }
      control.text = digits;
    }
    else if (stmt.value->kind == SyntaxKind::IdentifierName) {
      control.text = std::string(
          stmt.value->as<IdentifierNameSyntax>().identifier.valueText());
    }
    else if (stmt.value->kind == SyntaxKind::StringLiteralExpression) {
      control.text = std::string(
          stmt.value->as<LiteralExpressionSyntax>().literal.valueText());
    }
  }
  ir.controls.push_back(std::move(control));
}

/// Coalesces a bare `nonport name;` placeholder with a plain data/net
/// declaration of the same name.
///
/// `nonport` only fixes the direction: it carries no type, packed range or
/// unpacked dimensions. A following (or preceding) `wire [7:0] name [3:0];`
/// supplies the storage shape. Keeping both entries would make direction
/// inference select the bare placeholder and drop the array dimensions, so the
/// placeholder adopts the shape declaration and the shape entry is removed.
/// Initialized declarations and instances are never merged: lowering prints
/// their original member verbatim and the net-graph walk needs the entry.
void mergeNonPortDeclarations(std::vector<DeclIR>& decls,
                              const std::vector<InstanceIR>& instances) {
  if (decls.empty())
    return;
  std::set<const MemberSyntax*> instanceMembers;
  for (const auto& instance : instances) {
    if (instance.declaration)
      instanceMembers.insert(instance.declaration);
  }

  std::vector<bool> merged(decls.size(), false);
  for (size_t i = 0; i < decls.size(); ++i) {
    DeclIR& placeholder = decls[i];
    if (merged[i] || placeholder.kind != DeclIR::Kind::NonPort)
      continue;
    if (placeholder.type ||
        (placeholder.packedDimensions && !placeholder.packedDimensions->empty()))
      continue;
    for (size_t j = 0; j < decls.size(); ++j) {
      if (i == j || merged[j])
        continue;
      const DeclIR& shape = decls[j];
      if (shape.name != placeholder.name ||
          shape.inGenerate != placeholder.inGenerate || shape.isPort ||
          shape.hasExplicitDirection || shape.hasInitializer ||
          shape.isInterface)
        continue;
      if (!shape.type &&
          !(shape.packedDimensions && !shape.packedDimensions->empty()))
        continue;
      if (shape.member && instanceMembers.contains(shape.member))
        continue;
      // The placeholder keeps its name, direction and source location; every
      // shape field comes from the declaration that spells it out.
      placeholder.type = shape.type;
      placeholder.packedDimensions = shape.packedDimensions;
      placeholder.unpackedDimsText = shape.unpackedDimsText;
      placeholder.declarator = shape.declarator;
      placeholder.isTyped = shape.isTyped;
      placeholder.typeName = shape.typeName;
      placeholder.typePackage = shape.typePackage;
      placeholder.typeText = shape.typeText;
      placeholder.typeKind = shape.typeKind;
      placeholder.typeUnpacked = shape.typeUnpacked;
      placeholder.typeCanonicalName = shape.typeCanonicalName;
      placeholder.typeCanonicalPackage = shape.typeCanonicalPackage;
      placeholder.typePackedSelectorsOnUnpacked =
          shape.typePackedSelectorsOnUnpacked;
      placeholder.typeResolved = shape.typeResolved;
      placeholder.typeWidthExpr = shape.typeWidthExpr;
      placeholder.typeWidthUnknown = shape.typeWidthUnknown;
      merged[j] = true;
      break;
    }
  }
  if (std::find(merged.begin(), merged.end(), true) == merged.end())
    return;
  std::vector<DeclIR> kept;
  kept.reserve(decls.size());
  for (size_t i = 0; i < decls.size(); ++i) {
    if (!merged[i])
      kept.push_back(std::move(decls[i]));
  }
  decls = std::move(kept);
}

template<typename TList>
void collectDirectLocals(const TList& items, Scope& scope) {
  for (auto* item : items) {
    if (!item)
      continue;
    switch (item->kind) {
      case SyntaxKind::DataDeclaration: {
        auto& decl = item->template as<DataDeclarationSyntax>();
        for (auto* declarator : decl.declarators) {
          if (declarator && !declarator->name.isMissing())
            scope.addLocal(std::string(declarator->name.valueText()), decl.type,
                           declarator->dimensions.size());
        }
        break;
      }
      case SyntaxKind::NetDeclaration: {
        auto& decl = item->template as<NetDeclarationSyntax>();
        for (auto* declarator : decl.declarators) {
          if (declarator && !declarator->name.isMissing())
            scope.addLocal(std::string(declarator->name.valueText()), decl.type,
                           declarator->dimensions.size());
        }
        break;
      }
      case SyntaxKind::PortDeclaration: {
        // A non-ANSI function/task argument (`input [31:0] value;` in the
        // body) is a PortDeclarationSyntax, not a DataDeclarationSyntax. It is
        // local to the subroutine body exactly like an ANSI argument, so it
        // must never be inferred as a module signal or port.
        auto& decl = item->template as<PortDeclarationSyntax>();
        const DataTypeSyntax* type = headerDataType(*decl.header);
        for (auto* declarator : decl.declarators) {
          if (declarator && !declarator->name.isMissing())
            scope.addLocal(std::string(declarator->name.valueText()), type,
                           declarator->dimensions.size());
        }
        break;
      }
      case SyntaxKind::ForVariableDeclaration: {
        auto& decl = item->template as<ForVariableDeclarationSyntax>();
        if (decl.declarator && !decl.declarator->name.isMissing())
          scope.addLocal(std::string(decl.declarator->name.valueText()), decl.type,
                         decl.declarator->dimensions.size());
        break;
      }
      default:
        break;
    }
  }
}

std::unique_ptr<Scope> makeEmptyScope(const Scope& parent) {
  return std::make_unique<Scope>(&parent);
}

} // namespace

PortDir portDirOf(const slang::parsing::Token& token) {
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

std::unique_ptr<Scope> Scope::createGenerateScope(const Scope& parent) {
  auto scope = std::make_unique<Scope>();
  // A module-like scope with a parent: signals and parameters added to it
  // resolve like module-level names, while anything not declared there falls
  // through to the enclosing module scope.
  scope->kind_ = Kind::Module;
  scope->generate_ = true;
  scope->parent_ = &parent;
  return scope;
}

void Scope::addLocal(std::string_view name, const DataTypeSyntax* type,
                     size_t unpackedDims) {
  const std::string key(name);
  locals_.insert(key);
  if (type)
    localTypes_.insert_or_assign(key, type);
  if (unpackedDims > 0)
    localUnpackedDims_.insert_or_assign(key, unpackedDims);
  else
    localUnpackedDims_.try_emplace(key, 0);
}

void Scope::addSignal(std::string_view name, const DataTypeSyntax* type,
                      size_t unpackedDims) {
  const std::string key(name);
  signals_.emplace(key, type);
  if (type && signals_[key] == nullptr)
    signals_[key] = type;
  auto [it, inserted] = signalUnpackedDims_.emplace(key, unpackedDims);
  if (!inserted && unpackedDims > 0 && it->second == 0)
    it->second = unpackedDims;
}

void Scope::addParam(std::string_view name, const ExpressionSyntax* defaultValue,
                     const DataTypeSyntax* type, bool local) {
  const std::string key(name);
  params_.emplace(key, defaultValue);
  if (defaultValue && params_[key] == nullptr)
    params_[key] = defaultValue;
  if (type)
    paramTypes_.insert_or_assign(key, type);
  if (local)
    localParams_.insert(key);
}

bool Scope::isLocalParam(std::string_view name) const {
  return localParams_.contains(std::string(name));
}

void Scope::addSubroutine(std::string_view name, const DataTypeSyntax* returnType) {
  subroutines_.emplace(std::string(name), returnType);
}

void Scope::addTypedef(std::string_view name, const TypedefDeclarationSyntax& syntax,
                       size_t order) {
  if (name.empty())
    return;
  LocalTypedefIR info;
  info.name = std::string(name);
  info.syntax = &syntax;
  info.order = order;
  info.location = syntax.name.location();
  // A repeated local definition shadows the earlier one (last definition wins).
  // It replaces the existing entry so lowering emits exactly one declaration
  // per name instead of an illegal redefinition.
  auto [it, inserted] = typedefIndex_.emplace(info.name, typedefs_.size());
  if (!inserted) {
    typedefs_[it->second] = std::move(info);
    return;
  }
  typedefs_.push_back(std::move(info));
}

const LocalTypedefIR* Scope::findLocalTypedef(std::string_view name) const {
  const std::string key(name);
  for (const Scope* scope = this; scope; scope = scope->parent_) {
    auto it = scope->typedefIndex_.find(key);
    if (it != scope->typedefIndex_.end())
      return &scope->typedefs_[it->second];
  }
  return nullptr;
}

bool Scope::hasLocalTypedef(std::string_view name) const {
  return findLocalTypedef(name) != nullptr;
}

const std::vector<LocalTypedefIR>& Scope::localTypedefs() const {
  for (const Scope* scope = this; scope; scope = scope->parent_) {
    if (!scope->typedefs_.empty())
      return scope->typedefs_;
  }
  static const std::vector<LocalTypedefIR> kEmpty;
  return kEmpty;
}

const IbTypeInfo* Scope::findLocalTypeInfo(std::string_view name) const {
  const std::string key(name);
  for (const Scope* scope = this; scope; scope = scope->parent_) {
    auto it = scope->typedefInfos_.find(key);
    if (it != scope->typedefInfos_.end())
      return &it->second;
  }
  return nullptr;
}

void Scope::setLocalTypeInfo(std::string name, IbTypeInfo info) {
  typedefInfos_.insert_or_assign(std::move(name), std::move(info));
}

bool Scope::hasLocal(std::string_view name) const { return locals_.contains(std::string(name)); }
bool Scope::hasSignal(std::string_view name) const {
  return signals_.contains(std::string(name));
}
bool Scope::hasParam(std::string_view name) const { return params_.contains(std::string(name)); }
bool Scope::hasSubroutine(std::string_view name) const {
  return subroutines_.contains(std::string(name));
}

const DataTypeSyntax* Scope::localType(std::string_view name) const {
  auto it = localTypes_.find(std::string(name));
  return it == localTypes_.end() ? nullptr : it->second;
}

const DataTypeSyntax* Scope::signalType(std::string_view name) const {
  auto it = signals_.find(std::string(name));
  return it == signals_.end() ? nullptr : it->second;
}

size_t Scope::localUnpackedDims(std::string_view name) const {
  auto it = localUnpackedDims_.find(std::string(name));
  return it == localUnpackedDims_.end() ? 0 : it->second;
}

size_t Scope::signalUnpackedDims(std::string_view name) const {
  auto it = signalUnpackedDims_.find(std::string(name));
  return it == signalUnpackedDims_.end() ? 0 : it->second;
}

const ExpressionSyntax* Scope::paramDefault(std::string_view name) const {
  auto it = params_.find(std::string(name));
  return it == params_.end() ? nullptr : it->second;
}

const DataTypeSyntax* Scope::paramType(std::string_view name) const {
  auto it = paramTypes_.find(std::string(name));
  return it == paramTypes_.end() ? nullptr : it->second;
}

const DataTypeSyntax* Scope::subroutineReturnType(std::string_view name) const {
  auto it = subroutines_.find(std::string(name));
  return it == subroutines_.end() ? nullptr : it->second;
}

NameClass Scope::resolve(std::string_view name) const {
  const std::string key(name);
  for (const Scope* scope = this; scope; scope = scope->parent_) {
    if (scope->kind_ == Kind::Procedure && scope->locals_.contains(key))
      return NameClass::Local;
    if (scope->kind_ == Kind::Module) {
      if (scope->signals_.contains(key))
        return NameClass::ModuleSignal;
      if (scope->params_.contains(key))
        return NameClass::Param;
    }
  }
  return NameClass::Unknown;
}

const Scope* Scope::moduleScope() const {
  const Scope* scope = this;
  while (scope->parent_)
    scope = scope->parent_;
  return scope->kind_ == Kind::Module ? scope : nullptr;
}

const Scope::WidthLookup* Scope::widthLookup() const {
  const Scope* scope = this;
  while (scope) {
    if (scope->widthLookup_)
      return scope->widthLookup_;
    scope = scope->parent_;
  }
  return nullptr;
}

std::vector<std::string> Scope::localNames() const {
  std::vector<std::string> result(locals_.begin(), locals_.end());
  std::sort(result.begin(), result.end());
  return result;
}

std::vector<std::string> Scope::signalNames() const {
  std::vector<std::string> result;
  result.reserve(signals_.size());
  for (const auto& [name, type] : signals_) {
    (void)type;
    result.push_back(name);
  }
  std::sort(result.begin(), result.end());
  return result;
}

std::vector<std::string> Scope::paramNames() const {
  std::vector<std::string> result;
  result.reserve(params_.size());
  for (const auto& [name, value] : params_) {
    (void)value;
    result.push_back(name);
  }
  std::sort(result.begin(), result.end());
  return result;
}

NameClass ModuleIR::resolveName(std::string_view name, const Scope& at) const {
  return at.resolve(name);
}

const DeclIR* ModuleIR::findDecl(std::string_view name) const {
  for (const auto& decl : decls) {
    if (decl.name == name)
      return &decl;
  }
  return nullptr;
}

const ParamIR* ModuleIR::findParam(std::string_view name) const {
  for (const auto& param : params) {
    if (param.name == name)
      return &param;
  }
  return nullptr;
}

const BlockIR* ModuleIR::findBlock(const MemberSyntax& member) const {
  for (const auto& block : blocks) {
    if (block.syntax == &member)
      return &block;
  }
  return nullptr;
}

std::optional<bool> controlBoolValue(const ControlIR& control) {
  switch (control.op) {
    case ControlIR::Op::Plus:
      return true;
    case ControlIR::Op::Minus:
      return false;
    case ControlIR::Op::Assign:
      if (control.number)
        return *control.number != 0;
      if (control.text == "true" || control.text == "1")
        return true;
      if (control.text == "false" || control.text == "0")
        return false;
      return std::nullopt;
    case ControlIR::Op::None:
      // `metahdl name;` does nothing (legacy warns and keeps the old value).
      return std::nullopt;
  }
  return std::nullopt;
}

std::optional<std::string_view> controlStringValue(const ControlIR& control) {
  if (control.op != ControlIR::Op::Assign || !control.value || control.text.empty())
    return std::nullopt;
  switch (control.value->kind) {
    case slang::syntax::SyntaxKind::IdentifierName:
    case slang::syntax::SyntaxKind::StringLiteralExpression:
      return std::string_view(control.text);
    default:
      return std::nullopt;
  }
}

bool controlIsDefaultReset(const ControlIR& control) {
  return control.op == ControlIR::Op::Assign && control.text == "default" &&
         control.value &&
         control.value->kind == slang::syntax::SyntaxKind::IdentifierName;
}

const ControlIR* ModuleIR::findControl(std::string_view name) const {
  const ControlIR* result = nullptr;
  for (const auto& control : controls) {
    // Bare statements are no-ops, so they must not shadow an earlier
    // assignment (legacy `metahdl + portchk; metahdl portchk;` keeps checking).
    if (control.name == name && control.op != ControlIR::Op::None)
      result = &control;
  }
  return result;
}

std::optional<bool> ModuleIR::boolControlAt(std::string_view name, size_t order,
                                            std::optional<bool> resetValue) const {
  std::optional<bool> result;
  for (const auto& control : controls) {
    if (control.name != name || control.order > order)
      continue;
    // `metahdl name default;` returns to the caller's compiler default.
    if (resetValue && controlIsDefaultReset(control)) {
      result = *resetValue;
      continue;
    }
    // Bare statements and unparseable `=` values leave the state unchanged.
    if (const std::optional<bool> value = controlBoolValue(control))
      result = *value;
  }
  return result;
}

std::optional<bool> ModuleIR::boolControlAtLocation(
    std::string_view name, slang::SourceLocation location,
    std::optional<bool> resetValue) const {
  std::optional<bool> result;
  std::optional<bool> finalValue;
  bool sameBuffer = false;
  const slang::BufferID buffer = location.valid() ? location.buffer() : slang::BufferID();

  for (const auto& control : controls) {
    if (control.name != name)
      continue;
    std::optional<bool> value;
    if (resetValue && controlIsDefaultReset(control))
      value = *resetValue;
    else
      value = controlBoolValue(control);
    if (!value)
      continue;
    finalValue = value;
    if (buffer && control.location.valid() && control.location.buffer() == buffer) {
      sameBuffer = true;
      if (control.location.offset() <= location.offset())
        result = value;
    }
  }

  if (!sameBuffer)
    return finalValue;
  return result;
}

ModuleIR buildModuleIR(const MetaHDLModuleSyntax& unit, std::string_view moduleName,
                       const ModuleDB& db) {
  // Typed declarations are resolved while the IR is built, so load every
  // referenced module first: its package typedefs must already be in ModuleDB.
  for (auto* member : unit.members) {
    if (!member)
      continue;
    if (member->kind == SyntaxKind::MetaHDLInstance) {
      lookupModule(db, member->as<MetaHDLInstanceSyntax>().moduleName.valueText());
      continue;
    }
    if (member->kind != SyntaxKind::DataDeclaration)
      continue;
    auto& decl = member->as<DataDeclarationSyntax>();
    if (!decl.modifiers.empty() || decl.declarators.size() != 1 || !decl.type ||
        decl.type->kind != SyntaxKind::NamedType)
      continue;
    auto& named = decl.type->as<NamedTypeSyntax>();
    if (named.name->kind == SyntaxKind::IdentifierName)
      lookupModule(db, named.name->as<IdentifierNameSyntax>().identifier.valueText());
  }

  ModuleIR ir;
  ir.name = std::string(moduleName);
  ir.syntax = &unit;
  ir.moduleScope = std::make_unique<Scope>();
  ir.moduleScope->setModuleName(ir.name);

  // Module-body typedefs form the local type table before any declaration is
  // resolved: a local definition shadows an IB typedef with the same name, so
  // the declaration resolver must know every local name (source order does not
  // matter). Non-port forward typedefs are not definitions and are ignored.
  size_t typedefOrder = 0;
  for (auto* member : unit.members) {
    if (!member)
      continue;
    const size_t order = typedefOrder++;
    if (member->kind != SyntaxKind::TypedefDeclaration)
      continue;
    auto& declaration = member->as<TypedefDeclarationSyntax>();
    ir.moduleScope->addTypedef(declaration.name.valueText(), declaration, order);
  }

  // The generate tree mirrors the CST independently of the flattened
  // inference tables below; A2/A3 lower active constructs from it.
  GenerateTreeBuilder generateTree(db);
  generateTree.buildModuleBody(unit.members, ir.body, ir.generateNodes);
  for (auto& node : ir.generateNodes) {
    if (node)
      populateActiveGenerateScopes(*node, db, /* enclosingActive */ false,
                                   ir.moduleScope.get());
  }

  // First pass: declarations, parameters and named blocks. Procedure scopes
  // are built after the module scope knows every module-level name.
  struct PendingProcedure {
    const MemberSyntax* member;
    const StatementSyntax* body;
    BlockIR::Kind kind;
    size_t order;
  };
  std::vector<PendingProcedure> pendingProcedures;
  size_t nextOrder = 0;

  auto processMember = [&](auto&& self, const MemberSyntax& member,
                           bool inGenerate) -> void {
    const size_t order = nextOrder++;
    switch (member.kind) {
      case SyntaxKind::PortDeclaration:
        addPortDeclaration(ir, member.as<PortDeclarationSyntax>(), db, inGenerate);
        return;
      case SyntaxKind::MetaHDLForcePortDeclaration:
        // `force input|output|inout ...;` keeps the direction and range of the
        // wrapped port declaration; the enclosing module body gives it the same
        // port treatment as an unforced declaration.
        addPortDeclaration(
            ir, *member.as<MetaHDLForcePortDeclarationSyntax>().declaration, db,
            inGenerate);
        return;
      case SyntaxKind::DataDeclaration: {
        auto& decl = member.as<DataDeclarationSyntax>();
        if (isInstanceDeclaration(decl, db)) {
          InstanceIR instance;
          instance.moduleName = std::string(
              decl.type->as<NamedTypeSyntax>().name->as<IdentifierNameSyntax>()
                  .identifier.valueText());
          instance.instanceName = std::string(decl.declarators[0]->name.valueText());
          instance.declaration = &decl;
          instance.location = decl.declarators[0]->name.location();
          instance.inGenerate = inGenerate;
          ir.instances.push_back(std::move(instance));
          return;
        }
        addDeclarators(ir, DeclIR::Kind::Data, member, decl.type, decl.declarators,
                       /* isPort */ false, /* hasDirection */ false, PortDir::NonPort,
                       db, inGenerate);
        return;
      }
      case SyntaxKind::NetDeclaration: {
        auto& decl = member.as<NetDeclarationSyntax>();
        addDeclarators(ir, DeclIR::Kind::Net, member, decl.type, decl.declarators,
                       /* isPort */ false, /* hasDirection */ false, PortDir::NonPort,
                       db, inGenerate);
        return;
      }
      case SyntaxKind::MetaHDLNonPortDeclaration: {
        auto& decl = member.as<MetaHDLNonPortDeclarationSyntax>();
        if (decl.name.isMissing())
          return;
        DeclIR info;
        info.kind = DeclIR::Kind::NonPort;
        info.name = std::string(decl.name.valueText());
        info.hasExplicitDirection = true;
        info.direction = PortDir::NonPort;
        info.inGenerate = inGenerate;
        if (!decl.dimensions.empty())
          info.packedDimensions = &decl.dimensions;
        info.member = &member;
        info.location = decl.name.location();
        ir.decls.push_back(std::move(info));
        ir.moduleScope->addSignal(std::string(decl.name.valueText()), nullptr);
        return;
      }
      case SyntaxKind::MetaHDLInstance: {
        auto& inst = member.as<MetaHDLInstanceSyntax>();
        InstanceIR info;
        info.moduleName = std::string(inst.moduleName.valueText());
        if (inst.instanceName)
          info.instanceName = std::string(inst.instanceName.valueText());
        info.syntax = &inst;
        info.parameters = inst.parameters;
        info.location = inst.moduleName.location();
        info.inGenerate = inGenerate;
        ir.instances.push_back(std::move(info));
        return;
      }
      case SyntaxKind::ParameterDeclarationStatement:
        addParameters(ir, member.as<ParameterDeclarationStatementSyntax>());
        return;
      case SyntaxKind::ContinuousAssign: {
        BlockIR block;
        block.kind = BlockIR::Kind::ContinuousAssign;
        block.syntax = &member;
        block.order = order;
        ir.blocks.push_back(std::move(block));
        return;
      }
      case SyntaxKind::AlwaysBlock:
      case SyntaxKind::AlwaysCombBlock:
      case SyntaxKind::AlwaysFFBlock:
      case SyntaxKind::AlwaysLatchBlock: {
        auto& procedural = member.as<ProceduralBlockSyntax>();
        pendingProcedures.push_back(
            {&member, procedural.statement, BlockIR::Kind::Always, order});
        return;
      }
      case SyntaxKind::InitialBlock: {
        auto& procedural = member.as<ProceduralBlockSyntax>();
        pendingProcedures.push_back(
            {&member, procedural.statement, BlockIR::Kind::Initial, order});
        return;
      }
      case SyntaxKind::FinalBlock: {
        auto& procedural = member.as<ProceduralBlockSyntax>();
        pendingProcedures.push_back(
            {&member, procedural.statement, BlockIR::Kind::Final, order});
        return;
      }
      case SyntaxKind::MetaHDLFFStatement: {
        BlockIR block;
        block.kind = BlockIR::Kind::FF;
        block.syntax = &member;
        block.order = order;
        ir.blocks.push_back(std::move(block));
        return;
      }
      case SyntaxKind::MetaHDLFSMStatement:
      case SyntaxKind::MetaHDLFSMNCStatement: {
        BlockIR block;
        block.kind = BlockIR::Kind::FSM;
        block.syntax = &member;
        block.order = order;
        ir.blocks.push_back(std::move(block));
        return;
      }
      case SyntaxKind::MetaHDLControlStatement:
        addControl(ir, member.as<MetaHDLControlStatementSyntax>(), order);
        return;
      case SyntaxKind::MetaHDLMessageStatement:
      case SyntaxKind::MetaHDLExitStatement:
      case SyntaxKind::MetaHDLParseStatement:
      case SyntaxKind::MetaHDLRawCode: {
        BlockIR block;
        block.kind = BlockIR::Kind::RawCode;
        block.syntax = &member;
        block.order = order;
        ir.blocks.push_back(std::move(block));
        return;
      }
      case SyntaxKind::GenerateRegion: {
        // M1 flattens region members into the module IR so their assignments
        // keep contributing net-graph edges. The declarations they introduce
        // are marked `inGenerate`: the region itself is printed verbatim, so
        // they must not also become ports or module-level declarations.
        auto& region = member.as<GenerateRegionSyntax>();
        for (auto* nested : region.members)
          self(self, *nested, /* inGenerate */ true);
        return;
      }
      case SyntaxKind::FunctionDeclaration:
      case SyntaxKind::TaskDeclaration:
        addSubroutine(ir, member.as<FunctionDeclarationSyntax>());
        return;
      default:
        return;
    }
  };

  for (auto* member : unit.members) {
    if (member)
      processMember(processMember, *member, /* inGenerate */ false);
  }

  // Second pass: procedure scopes, now that module names are known.
  for (const auto& pending : pendingProcedures) {
    BlockIR block;
    block.kind = pending.kind;
    block.syntax = pending.member;
    block.order = pending.order;
    block.scope = createStatementScope(*pending.body, *ir.moduleScope);
    if (!block.scope)
      block.scope = std::make_unique<Scope>(ir.moduleScope.get());
    ir.blocks.push_back(std::move(block));
  }

  // `nonport` only supplies the direction; fold the matching data/net
  // declaration into it so the signal keeps its packed range and unpacked
  // dimensions (see mergeNonPortDeclarations).
  mergeNonPortDeclarations(ir.decls, ir.instances);

  return ir;
}

std::unique_ptr<Scope> createStatementScope(const StatementSyntax& stmt,
                                            const Scope& parent) {
  switch (stmt.kind) {
    case SyntaxKind::SequentialBlockStatement:
    case SyntaxKind::ParallelBlockStatement: {
      auto& block = stmt.as<BlockStatementSyntax>();
      auto scope = std::make_unique<Scope>(&parent);
      collectDirectLocals(block.items, *scope);
      return scope;
    }
    case SyntaxKind::ForLoopStatement: {
      auto& loop = stmt.as<ForLoopStatementSyntax>();
      auto scope = std::make_unique<Scope>(&parent);
      collectDirectLocals(loop.initializers, *scope);
      return scope;
    }
    default:
      return nullptr;
  }
}

std::unique_ptr<Scope> createSubroutineScope(const FunctionDeclarationSyntax& subroutine,
                                             const Scope& parent) {
  auto scope = std::make_unique<Scope>(&parent);
  collectDirectLocals(subroutine.items, *scope);
  // Function/task arguments are locals of the subroutine body too.
  if (subroutine.prototype->portList) {
    for (auto* port : subroutine.prototype->portList->ports) {
      if (port && port->kind == SyntaxKind::FunctionPort) {
        auto& functionPort = port->as<FunctionPortSyntax>();
        if (!functionPort.declarator->name.isMissing())
          scope->addLocal(std::string(functionPort.declarator->name.valueText()),
                          functionPort.dataType,
                          functionPort.declarator->dimensions.size());
      }
    }
  }
  return scope;
}

void populateGenerateScope(GenerateScopeIR& scope, const ModuleDB& db,
                           const Scope* localScope) {
  scope.decls.clear();
  scope.blocks.clear();
  scope.instances.clear();
  scope.params.clear();
  scope.subroutines.clear();
  for (const auto& member : scope.members) {
    if (!member.syntax)
      continue;
    switch (member.syntax->kind) {
      case SyntaxKind::PortDeclaration:
        appendPortDeclarations(scope.decls,
                               member.syntax->as<PortDeclarationSyntax>(), db,
                               /* inGenerate */ true, localScope);
        break;
      case SyntaxKind::MetaHDLForcePortDeclaration:
        appendPortDeclarations(
            scope.decls,
            *member.syntax->as<MetaHDLForcePortDeclarationSyntax>().declaration, db,
            /* inGenerate */ true, localScope);
        break;
      case SyntaxKind::DataDeclaration: {
        auto& decl = member.syntax->as<DataDeclarationSyntax>();
        const NamedDeclarationKind kind = classifyNamedDeclaration(decl, db);
        // Inference has no model for an interface instance declaration inside
        // a generate scope; remember the first one so the gap walker can
        // report it under its own label instead of emitting a plain net
        // declaration. Only the paren-less `bus_if bus;` declaration form
        // reaches this case: the parenthesized `bus_if bus();` form is a plain
        // SystemVerilog instantiation, parsed as a MetaHDL instance and printed
        // verbatim inside the region.
        if (kind == NamedDeclarationKind::InterfaceInstance) {
          if (scope.interfaceInstance == nullptr)
            scope.interfaceInstance = member.syntax;
          break;
        }
        if (kind == NamedDeclarationKind::ModuleInstance) {
          InstanceIR instance;
          instance.moduleName = std::string(
              decl.type->as<NamedTypeSyntax>().name->as<IdentifierNameSyntax>()
                  .identifier.valueText());
          instance.instanceName = std::string(decl.declarators[0]->name.valueText());
          instance.declaration = &decl;
          instance.location = decl.declarators[0]->name.location();
          scope.instances.push_back(std::move(instance));
          break;
        }
        appendDeclarators(scope.decls, DeclIR::Kind::Data, *member.syntax, decl.type,
                          decl.declarators, /* isPort */ false,
                          /* hasDirection */ false, PortDir::NonPort, db,
                          /* inGenerate */ true, localScope);
        break;
      }
      case SyntaxKind::NetDeclaration: {
        auto& decl = member.syntax->as<NetDeclarationSyntax>();
        appendDeclarators(scope.decls, DeclIR::Kind::Net, *member.syntax, decl.type,
                          decl.declarators, /* isPort */ false,
                          /* hasDirection */ false, PortDir::NonPort, db,
                          /* inGenerate */ true, localScope);
        break;
      }
      case SyntaxKind::MetaHDLNonPortDeclaration: {
        auto& decl = member.syntax->as<MetaHDLNonPortDeclarationSyntax>();
        if (decl.name.isMissing())
          break;
        DeclIR info;
        info.kind = DeclIR::Kind::NonPort;
        info.name = std::string(decl.name.valueText());
        info.hasExplicitDirection = true;
        info.direction = PortDir::NonPort;
        info.inGenerate = true;
        if (!decl.dimensions.empty())
          info.packedDimensions = &decl.dimensions;
        info.member = member.syntax;
        info.location = decl.name.location();
        scope.decls.push_back(std::move(info));
        break;
      }
      case SyntaxKind::MetaHDLInstance: {
        auto& inst = member.syntax->as<MetaHDLInstanceSyntax>();
        // Load a source-backed module before inference classifies module-level
        // interface instances: an interface definition may live only in the
        // compilation unit of the module instantiated inside this generate
        // construct.
        lookupModule(db, inst.moduleName.valueText());
        InstanceIR info;
        info.moduleName = std::string(inst.moduleName.valueText());
        if (inst.instanceName)
          info.instanceName = std::string(inst.instanceName.valueText());
        info.syntax = &inst;
        info.parameters = inst.parameters;
        info.location = inst.moduleName.location();
        scope.instances.push_back(std::move(info));
        break;
      }
      case SyntaxKind::ParameterDeclarationStatement:
        appendParameters(scope.params,
                         member.syntax->as<ParameterDeclarationStatementSyntax>());
        break;
      case SyntaxKind::ContinuousAssign: {
        BlockIR block;
        block.kind = BlockIR::Kind::ContinuousAssign;
        block.syntax = member.syntax;
        block.order = member.index;
        scope.blocks.push_back(std::move(block));
        break;
      }
      case SyntaxKind::AlwaysBlock:
      case SyntaxKind::AlwaysCombBlock:
      case SyntaxKind::AlwaysFFBlock:
      case SyntaxKind::AlwaysLatchBlock:
      case SyntaxKind::InitialBlock:
      case SyntaxKind::FinalBlock: {
        BlockIR block;
        block.kind = member.syntax->kind == SyntaxKind::InitialBlock
                         ? BlockIR::Kind::Initial
                         : (member.syntax->kind == SyntaxKind::FinalBlock
                                ? BlockIR::Kind::Final
                                : BlockIR::Kind::Always);
        block.syntax = member.syntax;
        block.order = member.index;
        scope.blocks.push_back(std::move(block));
        break;
      }
      case SyntaxKind::MetaHDLFFStatement: {
        BlockIR block;
        block.kind = BlockIR::Kind::FF;
        block.syntax = member.syntax;
        block.order = member.index;
        scope.blocks.push_back(std::move(block));
        break;
      }
      case SyntaxKind::MetaHDLFSMStatement:
      case SyntaxKind::MetaHDLFSMNCStatement: {
        BlockIR block;
        block.kind = BlockIR::Kind::FSM;
        block.syntax = member.syntax;
        block.order = member.index;
        scope.blocks.push_back(std::move(block));
        break;
      }
      case SyntaxKind::MetaHDLControlStatement:
      case SyntaxKind::MetaHDLMessageStatement:
      case SyntaxKind::MetaHDLExitStatement:
      case SyntaxKind::MetaHDLParseStatement:
      case SyntaxKind::MetaHDLRawCode: {
        BlockIR block;
        block.kind = BlockIR::Kind::RawCode;
        block.syntax = member.syntax;
        block.order = member.index;
        scope.blocks.push_back(std::move(block));
        break;
      }
      case SyntaxKind::FunctionDeclaration:
      case SyntaxKind::TaskDeclaration: {
        auto& fn = member.syntax->as<FunctionDeclarationSyntax>();
        SubroutineIR info;
        info.kind = fn.kind == SyntaxKind::TaskDeclaration
                        ? SubroutineIR::Kind::Task
                        : SubroutineIR::Kind::Function;
        info.name = std::string(fn.prototype->name->getFirstToken().valueText());
        info.returnType = fn.prototype->returnType;
        info.syntax = &fn;
        // The iteration owner creates the body scope with the iteration scope
        // as parent; no scope can be built before it exists.
        scope.subroutines.push_back(std::move(info));
        break;
      }
      default:
        // Verbatim members and nested constructs are handled by the tree walk.
        break;
    }
  }
  // A generate-local `nonport` placeholder and its shape declaration merge
  // exactly like module-body declarations do; the iteration scope then owns a
  // single signal with the declared dimensions.
  mergeNonPortDeclarations(scope.decls, scope.instances);
}

namespace {

void appendCompact(const SyntaxNode& node, std::string& out) {
  for (uint32_t i = 0; i < node.getChildCount(); i++) {
    if (auto* child = node.childNode(i)) {
      appendCompact(*child, out);
      continue;
    }
    const parsing::Token token = node.childToken(i);
    if (token.kind == parsing::TokenKind::Unknown || token.isMissing() ||
        token.rawText().empty())
      continue;
    if (!out.empty() && out.back() != ' ')
      out.push_back(' ');
    out += token.rawText();
  }
}

} // namespace

std::string printCompact(const SyntaxNode& node) {
  std::string result;
  appendCompact(node, result);
  return result;
}

namespace {

std::string_view generateKindLabel(const SyntaxNode& node) {
  switch (node.kind) {
    case SyntaxKind::MetaHDLFFStatement:
      return "ff";
    case SyntaxKind::MetaHDLFSMStatement:
      return "fsm";
    case SyntaxKind::MetaHDLFSMNCStatement:
      return "fsm_nc";
    case SyntaxKind::MetaHDLControlStatement:
      return "metahdl control";
    case SyntaxKind::MetaHDLMessageStatement:
      return "metahdl message";
    case SyntaxKind::MetaHDLExitStatement:
      return "metahdl exit";
    case SyntaxKind::MetaHDLParseStatement:
      return "metahdl parse";
    case SyntaxKind::MetaHDLRawCode:
      return "rawcode";
    case SyntaxKind::MetaHDLNonPortDeclaration:
      return "nonport";
    case SyntaxKind::MetaHDLForcePortDeclaration:
      return "force port";
    case SyntaxKind::MetaHDLInstance:
      return "instance";
    default:
      return {};
  }
}

void appendGenerateUnsupported(const MemberSyntax& node, std::string_view label,
                               std::vector<Diagnostic>& diagnostics) {
  diagnostics.push_back(Diagnostic::error(
      "mhdl::infer.generate-unsupported",
      "MetaHDL '" + std::string(label) +
          "' is not supported inside a generate region at this location; move it "
          "outside the generate construct or rewrite it as plain SystemVerilog",
      node.getFirstToken().location()));
}

void walkGenerateScope(const GenerateScopeIR& scope,
                       std::vector<Diagnostic>& diagnostics);

void walkGenerateNode(const GenerateNodeIR& node, std::vector<Diagnostic>& diagnostics) {
  for (const auto& branch : node.branches)
    walkGenerateScope(branch.scope, diagnostics);
}

/// Reports the MetaHDL members of one scope in source order.
///
/// The tree already classified `moda u;` declarations as MetaHDL instances, so
/// the labels and locations are the same as the historical CST walk: every
/// MetaHDL member is reported and its subtree is not entered, pass-through
/// members contribute nothing, nested constructs are walked recursively.
void walkGenerateScope(const GenerateScopeIR& scope,
                       std::vector<Diagnostic>& diagnostics) {
  for (const auto& member : scope.members) {
    if (!member.syntax)
      continue;
    std::string_view label = generateKindLabel(*member.syntax);
    if (label.empty() && member.kind == GenerateMemberIR::Kind::Instance &&
        member.containsMetaHDL) {
      // `moda u;` is a data declaration in the CST; ModuleIR resolved its type
      // to a known module and lowering cannot expand it inside a generate.
      label = "instance";
    }
    if (!label.empty()) {
      appendGenerateUnsupported(*member.syntax, label, diagnostics);
      continue;
    }
    if (member.node)
      walkGenerateNode(*member.node, diagnostics);
  }
}

} // namespace

std::vector<Diagnostic> collectGenerateDiagnostics(const ModuleIR& ir) {
  std::vector<Diagnostic> result;
  for (const auto& node : ir.generateNodes) {
    if (node)
      walkGenerateNode(*node, result);
  }
  return result;
}

std::vector<Diagnostic> collectGenerateDiagnostics(const MetaHDLModuleSyntax& unit,
                                                   const ModuleDB& db) {
  // Build the tree exactly as buildModuleIR does, then report from it, so the
  // two entry points can never disagree about which nodes exist.
  std::vector<GenerateMemberIR> body;
  std::vector<std::unique_ptr<GenerateNodeIR>> nodes;
  GenerateTreeBuilder builder(db);
  builder.buildModuleBody(unit.members, body, nodes);

  std::vector<Diagnostic> result;
  for (const auto& node : nodes) {
    if (node)
      walkGenerateNode(*node, result);
  }
  return result;
}

} // namespace mhdlc::infer
