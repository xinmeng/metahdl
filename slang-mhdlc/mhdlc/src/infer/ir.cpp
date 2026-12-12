#include "mhdlc/infer/ir.hh"

#include <algorithm>
#include <cctype>
#include <utility>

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

bool isInstanceDeclaration(const DataDeclarationSyntax& decl, const ModuleDB& db) {
  if (!decl.modifiers.empty() || decl.declarators.size() != 1)
    return false;
  if (decl.type->kind != SyntaxKind::NamedType)
    return false;
  auto& named = decl.type->as<NamedTypeSyntax>();
  if (named.name->kind != SyntaxKind::IdentifierName)
    return false;
  if (decl.declarators[0]->initializer)
    return false;
  auto name = named.name->as<IdentifierNameSyntax>().identifier.valueText();
  // A module wins over a type of the same name; a name that is only a type is
  // a declaration (M2 type-aware declarations). Unknown names stay
  // declarations, preserving the M1 fallback for `Type var;`.
  if (lookupModule(db, name) != nullptr)
    return true;
  if (db.findType(name) != nullptr)
    return false;
  return false;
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

/// Typed-declaration metadata resolved from the syntax and ModuleDB.
struct DeclaredType {
  bool isTyped = false;
  std::string typeName;
  std::string typePackage;
  std::string typeText;
  IbTypeKind typeKind = IbTypeKind::Unknown;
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
DeclaredType resolveDeclaredType(const DataTypeSyntax* type, const ModuleDB& db) {
  DeclaredType result;
  if (!type)
    return result;
  if (type->kind == SyntaxKind::NamedType) {
    const NamedTypeParts parts = splitNamedType(type->as<NamedTypeSyntax>());
    result.isTyped = true;
    result.typeName = parts.name;
    result.typePackage = parts.package;
    result.typeText = parts.name;
    if (result.typeText.empty())
      result.typeText = printCompact(*type);
    // Packed selectors on a named type form a packed array. M2 keeps those
    // unresolved instead of guessing a single typedef width.
    if (!parts.valid || parts.selectorCount > 0)
      return result;
    const IbTypeInfo* info =
        parts.package.empty() ? db.findType(parts.name)
                              : db.findType(parts.name, parts.package);
    if (!info)
      return result;
    result.typeName = info->name;
    result.typePackage = info->package;
    result.typeKind = info->kind;
    result.resolved = true;
    result.widthExpr = info->widthExpr;
    result.widthUnknown = info->widthUnknown;
    return result;
  }
  switch (type->kind) {
    case SyntaxKind::StructType:
      result.isTyped = true;
      result.typeKind = IbTypeKind::Struct;
      break;
    case SyntaxKind::UnionType:
      result.isTyped = true;
      result.typeKind = IbTypeKind::Union;
      break;
    case SyntaxKind::EnumType:
      result.isTyped = true;
      result.typeKind = IbTypeKind::Enum;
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

void addDeclarators(ModuleIR& ir, DeclIR::Kind kind, const MemberSyntax& member,
                    const DataTypeSyntax* type,
                    const SeparatedSyntaxList<DeclaratorSyntax>& declarators,
                    bool isPort, bool hasDirection, PortDir direction,
                    const ModuleDB& db) {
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
  const DeclaredType declaredType = resolveDeclaredType(type, db);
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
    decl.typeResolved = declaredType.resolved;
    decl.typeWidthExpr = declaredType.widthExpr;
    decl.typeWidthUnknown = declaredType.widthUnknown;
    decl.declarator = declarator;
    decl.member = &member;
    decl.hasInitializer = anyInitializer;
    decl.unpackedDimsText = unpackedDimensionText(*declarator);
    decl.location = declarator->name.location();
    const std::string name = decl.name;
    ir.decls.push_back(std::move(decl));
    ir.moduleScope->addSignal(name, type);
  }
}

void addPortDeclaration(ModuleIR& ir, const PortDeclarationSyntax& decl,
                        const ModuleDB& db) {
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
      info.location = declarator->name.location();
      ir.decls.push_back(std::move(info));
      ir.moduleScope->addSignal(std::string(declarator->name.valueText()), nullptr);
    }
    return;
  }

  const DataTypeSyntax* type = headerDataType(*decl.header);
  addDeclarators(ir, DeclIR::Kind::Port, decl, type, decl.declarators, /* isPort */ true,
                 hasDirection || direction != PortDir::Input, direction, db);
}

void addParameters(ModuleIR& ir, const ParameterDeclarationStatementSyntax& stmt) {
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
      if (declarator->initializer)
        info.defaultValue = declarator->initializer->expr;
      ir.moduleScope->addParam(info.name, info.defaultValue, info.type);
      ir.params.push_back(std::move(info));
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
      ir.moduleScope->addParam(info.name, nullptr, nullptr);
      ir.params.push_back(std::move(info));
    }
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
  else if (stmt.equals) {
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
  }
  ir.controls.push_back(std::move(control));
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
            scope.addLocal(std::string(declarator->name.valueText()), decl.type);
        }
        break;
      }
      case SyntaxKind::NetDeclaration: {
        auto& decl = item->template as<NetDeclarationSyntax>();
        for (auto* declarator : decl.declarators) {
          if (declarator && !declarator->name.isMissing())
            scope.addLocal(std::string(declarator->name.valueText()), decl.type);
        }
        break;
      }
      case SyntaxKind::ForVariableDeclaration: {
        auto& decl = item->template as<ForVariableDeclarationSyntax>();
        if (decl.declarator && !decl.declarator->name.isMissing())
          scope.addLocal(std::string(decl.declarator->name.valueText()), decl.type);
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

void Scope::addLocal(std::string_view name, const DataTypeSyntax* type) {
  locals_.insert(std::string(name));
  if (type)
    localTypes_.insert_or_assign(std::string(name), type);
}

void Scope::addSignal(std::string_view name, const DataTypeSyntax* type) {
  const std::string key(name);
  signals_.emplace(key, type);
  if (type && signals_[key] == nullptr)
    signals_[key] = type;
}

void Scope::addParam(std::string_view name, const ExpressionSyntax* defaultValue,
                     const DataTypeSyntax* type) {
  const std::string key(name);
  params_.emplace(key, defaultValue);
  if (defaultValue && params_[key] == nullptr)
    params_[key] = defaultValue;
  if (type)
    paramTypes_.insert_or_assign(key, type);
}

void Scope::addSubroutine(std::string_view name, const DataTypeSyntax* returnType) {
  subroutines_.emplace(std::string(name), returnType);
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

std::optional<bool> ModuleIR::boolControlAt(std::string_view name,
                                            size_t order) const {
  std::optional<bool> result;
  for (const auto& control : controls) {
    if (control.name != name || control.order > order)
      continue;
    // Bare statements and unparseable `=` values leave the state unchanged.
    if (const std::optional<bool> value = controlBoolValue(control))
      result = *value;
  }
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

  auto processMember = [&](auto&& self, const MemberSyntax& member) -> void {
    const size_t order = nextOrder++;
    switch (member.kind) {
      case SyntaxKind::PortDeclaration:
        addPortDeclaration(ir, member.as<PortDeclarationSyntax>(), db);
        return;
      case SyntaxKind::MetaHDLForcePortDeclaration:
        // `force input|output|inout ...;` keeps the direction and range of the
        // wrapped port declaration; the enclosing module body gives it the same
        // port treatment as an unforced declaration.
        addPortDeclaration(
            ir, *member.as<MetaHDLForcePortDeclarationSyntax>().declaration, db);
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
          ir.instances.push_back(std::move(instance));
          return;
        }
        addDeclarators(ir, DeclIR::Kind::Data, member, decl.type, decl.declarators,
                       /* isPort */ false, /* hasDirection */ false, PortDir::NonPort,
                       db);
        return;
      }
      case SyntaxKind::NetDeclaration: {
        auto& decl = member.as<NetDeclarationSyntax>();
        addDeclarators(ir, DeclIR::Kind::Net, member, decl.type, decl.declarators,
                       /* isPort */ false, /* hasDirection */ false, PortDir::NonPort,
                       db);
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
        auto& region = member.as<GenerateRegionSyntax>();
        GenerateIR generate;
        generate.syntax = &region;
        ir.generates.push_back(generate);
        for (auto* nested : region.members)
          self(self, *nested);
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
      processMember(processMember, *member);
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
                          functionPort.dataType);
      }
    }
  }
  return scope;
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

void walkGenerateNode(const SyntaxNode& node, const ModuleDB& db,
                      std::vector<Diagnostic>& diagnostics) {
  const std::string_view label = generateKindLabel(node);
  if (!label.empty()) {
    diagnostics.push_back(Diagnostic::error(
        "mhdl::infer.generate-unsupported",
        "MetaHDL '" + std::string(label) +
            "' inside a generate region is not supported in M1; deferred to M2",
        node.getFirstToken().location()));
    return;
  }
  // `moda u;` is parsed as a declaration; ModuleIR resolves a declaration whose
  // type names a known module as an instance. Inside a generate region lowering
  // cannot expand it, so it must fail closed as well.
  if (node.kind == SyntaxKind::DataDeclaration &&
      isInstanceDeclaration(node.as<DataDeclarationSyntax>(), db)) {
    diagnostics.push_back(Diagnostic::error(
        "mhdl::infer.generate-unsupported",
        "MetaHDL 'instance' inside a generate region is not supported in M1; "
        "deferred to M2",
        node.getFirstToken().location()));
    return;
  }
  for (uint32_t i = 0; i < node.getChildCount(); ++i) {
    if (const SyntaxNode* child = node.childNode(i))
      walkGenerateNode(*child, db, diagnostics);
  }
}

} // namespace

std::vector<Diagnostic> collectGenerateDiagnostics(const MetaHDLModuleSyntax& unit,
                                                   const ModuleDB& db) {
  std::vector<Diagnostic> result;
  for (const auto* member : unit.members) {
    if (!member)
      continue;
    // Both `generate ... endgenerate` and the bare conditional/loop generate
    // forms are module members whose bodies mhdlc prints verbatim. Bare
    // procedural if/for statements live inside always/initial blocks, which
    // are not module members, so they are not roots here.
    switch (member->kind) {
      case SyntaxKind::GenerateRegion:
      case SyntaxKind::IfGenerate:
      case SyntaxKind::CaseGenerate:
      case SyntaxKind::LoopGenerate:
        walkGenerateNode(*member, db, result);
        break;
      default:
        break;
    }
  }
  return result;
}

} // namespace mhdlc::infer
