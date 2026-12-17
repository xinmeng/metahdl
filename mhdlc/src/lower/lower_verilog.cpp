// Verilog-2001 lowering (W4b2, Task 32).
//
// The module skeleton, ff/fsm blocks, instances and declarations are produced
// by the shared emitter (lower.cpp and friends) with a Dialect tag. This file
// owns the two Verilog-only responsibilities:
//   1. rejecting constructs that Verilog-2001 cannot represent, before any
//      output is produced (`mhdl::verilog-unsupported`), and
//   2. re-printing unmodified CST members with the SV-only constructs
//      translated (`always_comb`, `always_ff`, local `logic`, case modifiers).
//
// Nothing here changes the SystemVerilog path.

#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/infer/ir.hh"
#include "mhdlc/lower/lower.hh"
#include "mhdlc/lower/lower_internal.hh"
#include "slang/parsing/TokenKind.h"
#include "slang/syntax/AllSyntax.h"

namespace mhdlc::lower {

namespace {

using namespace slang::syntax;

/// Reports input that has no Verilog-2001 spelling. Lowering returns text, so
/// a throw is what "no output emitted" means to the caller.
[[noreturn]] void unsupported(std::string message, slang::SourceLocation location) {
  throw LowerError(
      Diagnostic{"mhdl::verilog-unsupported", std::move(message), location});
}

std::string describe(const SyntaxNode& node) { return infer::printCompact(node); }

/// True when @a type is a packed vector declaration that Verilog-2001 can spell
/// with `wire`/`reg` plus the dimensions width inference carries.
///
/// Accepted: implicit types and `logic`/`reg` with any number of packed
/// dimensions; the emitter prints every dimension. Everything else - `bit`,
/// `int`, `integer`, named/struct/enum/union types - either has no exact
/// Verilog-2001 equivalent or would be silently truncated, so it is rejected
/// instead.
bool isVerilogVectorType(const DataTypeSyntax& type) {
  if (type.kind == SyntaxKind::ImplicitType)
    return true;
  if (!IntegerTypeSyntax::isKind(type.kind))
    return false;
  const auto& integer = type.as<IntegerTypeSyntax>();
  const std::string_view keyword = integer.keyword.valueText();
  return keyword == "logic" || keyword == "reg";
}

/// Types that can stay verbatim inside an unmodified member. Verilog-2001 has
/// integer/time/real/realtime and the 4-state vector types; SV-only atoms
/// (`bit`, `byte`, `int`, `string`, ...) are rejected.
bool isVerilogNativeType(const DataTypeSyntax& type) {
  if (type.kind == SyntaxKind::ImplicitType)
    return true;
  if (IntegerTypeSyntax::isKind(type.kind)) {
    const auto& integer = type.as<IntegerTypeSyntax>();
    const std::string_view keyword = integer.keyword.valueText();
    if (keyword != "logic" && keyword != "reg" && keyword != "integer" &&
        keyword != "time")
      return false;
    return true;
  }
  if (KeywordTypeSyntax::isKind(type.kind)) {
    const std::string_view keyword = type.as<KeywordTypeSyntax>().keyword.valueText();
    return keyword == "real" || keyword == "realtime";
  }
  return false;
}

bool isUnnamedBlockDeclaration(const SyntaxNode& node) {
  const SyntaxNode* parent = node.parent;
  if (!parent || !BlockStatementSyntax::isKind(parent->kind))
    return false;
  return parent->as<BlockStatementSyntax>().blockName == nullptr;
}

bool hasDeclaratorInitializer(const DataDeclarationSyntax& declaration) {
  for (const auto* declarator : declaration.declarators) {
    if (declarator && declarator->initializer)
      return true;
  }
  return false;
}

/// Rejects SV-only syntax nested anywhere inside a member that would otherwise
/// be printed as-is. Called for unmodified members and for the synthesized
/// blocks' expressions, so nothing invalid reaches the output.
void scanVerilogSyntax(const SyntaxNode& node) {
  // `KeywordType` and `IntegerType` are groups of SyntaxKinds, so they are
  // checked through their isKind predicates rather than a switch.
  if (KeywordTypeSyntax::isKind(node.kind)) {
    if (!isVerilogNativeType(node.as<DataTypeSyntax>()))
      unsupported("type '" + describe(node) + "' cannot be represented in Verilog-2001",
                  node.getFirstToken().location());
    return;
  }
  if (IntegerTypeSyntax::isKind(node.kind)) {
    if (!isVerilogNativeType(node.as<DataTypeSyntax>()))
      unsupported("type '" + describe(node) + "' cannot be represented in Verilog-2001",
                  node.getFirstToken().location());
    // Packed dimensions are expressions and still need scanning.
    for (uint32_t i = 0; i < node.getChildCount(); ++i) {
      if (const SyntaxNode* child = node.childNode(i))
        scanVerilogSyntax(*child);
    }
    return;
  }

  switch (node.kind) {
    case SyntaxKind::TypedefDeclaration:
      unsupported("typedef '" + describe(node) + "' cannot be represented in Verilog-2001",
                  node.getFirstToken().location());
    case SyntaxKind::StructType:
    case SyntaxKind::UnionType:
      unsupported("struct/union type cannot be represented in Verilog-2001",
                  node.getFirstToken().location());
    case SyntaxKind::EnumType:
      unsupported("enum type cannot be represented in Verilog-2001",
                  node.getFirstToken().location());
    case SyntaxKind::NamedType:
      unsupported("user-defined type '" + describe(node) +
                      "' cannot be represented in Verilog-2001",
                  node.getFirstToken().location());
    case SyntaxKind::ClassDeclaration:
    case SyntaxKind::InterfaceDeclaration:
    case SyntaxKind::ModportDeclaration:
    case SyntaxKind::PackageImportDeclaration:
    case SyntaxKind::PackageExportDeclaration:
    case SyntaxKind::VirtualInterfaceType:
    case SyntaxKind::TypeReference:
    case SyntaxKind::ConcurrentAssertionMember:
    case SyntaxKind::ImmediateAssertionMember:
    case SyntaxKind::PropertyDeclaration:
    case SyntaxKind::SequenceDeclaration:
    case SyntaxKind::CovergroupDeclaration:
    case SyntaxKind::AssertPropertyStatement:
    case SyntaxKind::ExpectPropertyStatement:
    case SyntaxKind::RestrictPropertyStatement:
    case SyntaxKind::AssumePropertyStatement:
    case SyntaxKind::CoverPropertyStatement:
    case SyntaxKind::CoverSequenceStatement:
    case SyntaxKind::ImmediateAssertStatement:
    case SyntaxKind::ImmediateAssumeStatement:
    case SyntaxKind::ImmediateCoverStatement:
    case SyntaxKind::RandCaseStatement:
    case SyntaxKind::RandSequenceStatement:
    case SyntaxKind::ForeachLoopStatement:
    case SyntaxKind::DoWhileStatement:
    case SyntaxKind::JumpStatement:
    case SyntaxKind::ReturnStatement:
    case SyntaxKind::AssignmentPatternExpression:
    case SyntaxKind::SimpleAssignmentPattern:
    case SyntaxKind::StructuredAssignmentPattern:
    case SyntaxKind::ReplicatedAssignmentPattern:
    case SyntaxKind::StreamingConcatenationExpression:
    case SyntaxKind::InsideExpression:
    case SyntaxKind::TaggedUnionExpression:
    case SyntaxKind::NewArrayExpression:
    case SyntaxKind::NewClassExpression:
    case SyntaxKind::ArrayOrRandomizeMethodExpression:
    case SyntaxKind::CopyClassExpression:
    case SyntaxKind::NullLiteralExpression:
      unsupported("'" + std::string(node.getFirstToken().valueText()) +
                      "' cannot be represented in Verilog-2001",
                  node.getFirstToken().location());
    case SyntaxKind::ImplicitType:
      // Implicit `logic` vectors are Verilog-native, including every packed
      // dimension: the declaration emitter prints all of them.
      break;
    case SyntaxKind::CastExpression:
    case SyntaxKind::SignedCastExpression:
      unsupported("a type cast has no Verilog-2001 spelling", node.getFirstToken().location());
    case SyntaxKind::MemberAccessExpression:
      // A value member select (`s.field`) is a struct/union/class selector.
      // Hierarchical references (`u.sig`) use ScopedName with a dot separator
      // and stay legal Verilog, so they are not caught here.
      unsupported("a member select has no Verilog-2001 spelling",
                  node.getFirstToken().location());
    case SyntaxKind::UnbasedUnsizedLiteralExpression:
      unsupported("the unbased unsized literal '" +
                      std::string(node.getFirstToken().valueText()) +
                      "' has no Verilog-2001 spelling",
                  node.getFirstToken().location());
    case SyntaxKind::ScopedName: {
      auto& scoped = node.as<ScopedNameSyntax>();
      if (scoped.separator.kind == slang::parsing::TokenKind::DoubleColon)
        unsupported("a package/class scoped name has no Verilog-2001 spelling",
                    scoped.separator.location());
      break;
    }
    case SyntaxKind::ConditionalStatement: {
      auto& conditional = node.as<ConditionalStatementSyntax>();
      const auto modifier = conditional.uniqueOrPriority.kind;
      if (modifier == slang::parsing::TokenKind::UniqueKeyword ||
          modifier == slang::parsing::TokenKind::Unique0Keyword ||
          modifier == slang::parsing::TokenKind::PriorityKeyword) {
        unsupported("a 'unique'/'unique0'/'priority' if modifier has no "
                    "Verilog-2001 spelling",
                    conditional.uniqueOrPriority.location());
      }
      break;
    }
    case SyntaxKind::CaseStatement: {
      auto& statement = node.as<CaseStatementSyntax>();
      if (statement.uniqueOrPriority.kind ==
          slang::parsing::TokenKind::Unique0Keyword) {
        unsupported("a 'unique0' case modifier has no Verilog-2001 spelling",
                    statement.uniqueOrPriority.location());
      }
      if (statement.matchesOrInside.kind == slang::parsing::TokenKind::InsideKeyword ||
          statement.matchesOrInside.kind == slang::parsing::TokenKind::MatchesKeyword) {
        unsupported("a 'case ... " +
                        std::string(statement.matchesOrInside.valueText()) +
                        "' statement has no Verilog-2001 spelling",
                    statement.matchesOrInside.location());
      }
      break;
    }
    case SyntaxKind::FunctionPort:
      // A Verilog-2001 subroutine declares its ports in the body; an ANSI
      // header port has no spelling in any direction.
      unsupported("an ANSI-style subroutine port list has no Verilog-2001 "
                  "spelling; declare the ports in the subroutine body",
                  node.getFirstToken().location());
    case SyntaxKind::ForVariableDeclaration:
      // Verilog-2001 has no declaration (and therefore no initializer) in a
      // for loop initializer; the loop variable must be declared before it.
      unsupported("a declaration in a for loop initializer is not legal "
                  "Verilog-2001; declare the loop variable before the loop",
                  node.getFirstToken().location());
    case SyntaxKind::PortDeclaration: {
      // Non-ANSI subroutine ports are the only port declarations that survive
      // into the output (module port declarations are synthesized). A Verilog
      // function can only take inputs.
      auto& port = node.as<PortDeclarationSyntax>();
      const slang::parsing::Token direction =
          port.header->kind == SyntaxKind::VariablePortHeader
              ? port.header->as<VariablePortHeaderSyntax>().direction
              : port.header->kind == SyntaxKind::NetPortHeader
                    ? port.header->as<NetPortHeaderSyntax>().direction
                    : slang::parsing::Token{};
      if (direction.kind == slang::parsing::TokenKind::OutputKeyword ||
          direction.kind == slang::parsing::TokenKind::InOutKeyword) {
        for (const SyntaxNode* parent = node.parent; parent; parent = parent->parent) {
          if (parent->kind != SyntaxKind::FunctionDeclaration)
            continue;
          if (parent->as<FunctionDeclarationSyntax>().prototype->keyword.kind ==
              slang::parsing::TokenKind::FunctionKeyword) {
            unsupported("a function output/inout port cannot be represented in "
                        "Verilog-2001",
                        direction.location());
          }
          break;
        }
      }
      break;
    }
    case SyntaxKind::DataDeclaration:
      if (isUnnamedBlockDeclaration(node)) {
        unsupported("a declaration inside an unnamed procedural block is not legal "
                    "Verilog-2001; name the block",
                    node.getFirstToken().location());
      }
      // Initialized declarations are an M1 limitation, not a Verilog-2001
      // restriction: Verilog-2001 allows reg declaration assignments, but M1's
      // Verilog output does not implement them at any scope.
      if (hasDeclaratorInitializer(node.as<DataDeclarationSyntax>())) {
        unsupported("initialized declarations are not supported in M1's "
                    "Verilog-2001 output (declaration initializer)",
                    node.getFirstToken().location());
      }
      break;
    default:
      break;
  }

  for (uint32_t i = 0; i < node.getChildCount(); ++i) {
    if (const SyntaxNode* child = node.childNode(i))
      scanVerilogSyntax(*child);
  }
}

/// Location of a typed declaration, falling back to the module start so the
/// diagnostic is never location-less.
slang::SourceLocation firstTypedLocation(const infer::InferredModule& inferred,
                                         const MetaHDLModuleSyntax& unit) {
  for (const auto& decl : inferred.ir.decls) {
    if (decl.isTyped && decl.location.valid())
      return decl.location;
  }
  for (const auto& signal : inferred.signals) {
    if (signal.location.valid())
      return signal.location;
  }
  return unit.getFirstToken().location();
}

/// Verilog-2001 has no package imports and no named/inline struct/union/enum
/// declarations. Reject the whole typed model before the declaration emitter
/// can rewrite it into a same-width vector (Task 3).
void validateVerilogTypedConstructs(const infer::InferredModule& inferred,
                                    const MetaHDLModuleSyntax& unit) {
  auto report = [](std::string name, slang::SourceLocation location) {
    if (name.empty())
      name = "an unnamed type";
    unsupported("struct/union/enum/named type '" + name +
                    "' is not supported in Verilog-2001; use SystemVerilog",
                location);
  };

  for (const auto& port : inferred.ports) {
    if (!port.info.isTyped)
      continue;
    const infer::InferredSignal* signal = inferred.findSignal(port.name);
    report(port.info.typeText.empty() ? port.info.typeName : port.info.typeText,
           signal ? signal->location : firstTypedLocation(inferred, unit));
  }
  for (const auto& signal : inferred.signals) {
    if (!signal.isTyped)
      continue;
    report(signal.typeText.empty() ? signal.typeName : signal.typeText,
           signal.location);
  }

  // Package imports are synthesized only for typed declarations, so this is a
  // consistency guard: if the model still asks for an import, fail at the
  // first typed declaration rather than emitting a package import in Verilog.
  if (!inferred.packageImports.empty()) {
    unsupported("package import '" + inferred.packageImports.front() +
                    "::*' is not supported in Verilog-2001; use SystemVerilog",
                firstTypedLocation(inferred, unit));
  }
}

void validateVerilogDeclarations(const infer::InferredModule& inferred) {
  for (const auto& signal : inferred.signals) {
    const infer::DeclIR* decl = inferred.ir.findDecl(signal.name);
    if (signal.direction == mhdlc::PortDir::Interface || (decl && decl->isInterface)) {
      unsupported("interface port '" + signal.name +
                      "' cannot be represented in Verilog-2001",
                  signal.location);
    }
    if (decl && decl->type && !isVerilogVectorType(*decl->type)) {
      unsupported("signal '" + signal.name + "' has type '" + describe(*decl->type) +
                      "' that Verilog-2001 cannot represent exactly",
                  decl->location);
    }
    if (decl && decl->declarator) {
      // Unpacked declarator dimensions are preserved verbatim after the name
      // (M2-B); only the initializer and type forms stay unsupported.
      if (decl->declarator->initializer) {
        unsupported("signal '" + signal.name +
                        "' has a declaration initializer; initialized declarations are "
                        "not supported in M1's Verilog-2001 output",
                    decl->location);
      }
    }
    if (signal.driverKind == infer::DriverKind::Mixed) {
      unsupported("net '" + signal.name +
                      "' is driven both procedurally and continuously; Verilog-2001 "
                      "cannot declare it as wire or reg",
                  signal.location);
    }
    const bool proceduralInput =
        (signal.direction == mhdlc::PortDir::Input ||
         signal.direction == mhdlc::PortDir::Inout) &&
        signal.driverKind == infer::DriverKind::Procedural;
    if (proceduralInput) {
      unsupported("port '" + signal.name + "' is driven procedurally but is an " +
                      (signal.direction == mhdlc::PortDir::Input ? "input" : "inout") +
                      " port; Verilog-2001 cannot declare it",
                  signal.location);
    }
  }
}

void validateVerilogParameters(const MetaHDLModuleSyntax& unit,
                               const EmitContext& ctx) {
  for (const auto* member : unit.members) {
    if (!member || includedMember(*member, ctx) ||
        member->kind != SyntaxKind::ParameterDeclarationStatement)
      continue;
    auto& statement = member->as<ParameterDeclarationStatementSyntax>();
    if (statement.parameter->kind != SyntaxKind::TypeParameterDeclaration) {
      // Values are re-printed from their default expressions; SV-only literals
      // (`'0`/`'1`, casts, ...) or types would reach the output verbatim.
      scanVerilogSyntax(*statement.parameter);
      continue;
    }
    const auto& typeParams =
        statement.parameter->as<TypeParameterDeclarationSyntax>();
    slang::SourceLocation location = statement.parameter->getFirstToken().location();
    for (const auto* declarator : typeParams.declarators) {
      if (declarator && !declarator->name.isMissing()) {
        location = declarator->name.location();
        break;
      }
    }
    unsupported("type parameter '" + describe(*statement.parameter) +
                    "' cannot be represented in Verilog-2001",
                location);
  }
}

/// Scans the expressions that the emitter synthesizes from ff/fsm blocks and
/// instances. Their text does not pass through the unmodified-member printer,
/// so the same unsupported-syntax rules are applied here.
void validateVerilogBodies(const infer::InferredModule& inferred) {
  for (const auto& block : inferred.ir.blocks) {
    if (!block.syntax)
      continue;
    if (block.kind == infer::BlockIR::Kind::FF) {
      auto& ff = block.syntax->as<MetaHDLFFStatementSyntax>();
      for (const auto* item : ff.items) {
        if (!item)
          continue;
        if (item->target)
          scanVerilogSyntax(*item->target);
        if (item->expr)
          scanVerilogSyntax(*item->expr);
        if (item->resetValue)
          scanVerilogSyntax(*item->resetValue);
      }
    }
    else if (block.kind == infer::BlockIR::Kind::FSM) {
      auto& fsm = block.syntax->as<MetaHDLFSMStatementSyntax>();
      for (const auto* statement : fsm.statements) {
        if (statement)
          scanVerilogSyntax(*statement);
      }
      for (const auto* state : fsm.states) {
        if (state && state->body)
          scanVerilogSyntax(*state->body);
      }
    }
  }

  for (const auto& instance : inferred.instances) {
    for (const auto& connection : instance.connections) {
      if (connection.expr)
        scanVerilogSyntax(*connection.expr);
    }
    if (instance.parameters)
      scanVerilogSyntax(*instance.parameters);
  }
}

/// Verilog-2001 has no interfaces at all. Reject every interface instance and
/// every interface port connection (scalar or arrayed) before the shared
/// emitter can print them (M2 Task 4).
void validateVerilogInterfaces(const infer::InferredModule& inferred) {
  for (const auto& instance : inferred.interfaceInstances) {
    unsupported("interface instance '" + instance.instanceName + "' of '" +
                    instance.interfaceName +
                    "' is not supported in Verilog-2001; use SystemVerilog",
                instance.location);
  }
  // Interface instances flattened out of a bare generate region print verbatim
  // there, so they bypass @c interfaceInstances but are just as unsupported.
  for (const auto& instance : inferred.verbatimInterfaceInstances) {
    unsupported("interface instance '" + instance.instanceName + "' of '" +
                    instance.interfaceName +
                    "' is not supported in Verilog-2001; use SystemVerilog",
                instance.location);
  }
  for (const auto& instance : inferred.instances) {
    for (const auto& connection : instance.connections) {
      if (connection.direction != mhdlc::PortDir::Interface &&
          !connection.isInterface)
        continue;
      unsupported("interface connection '" + instance.moduleName + "." +
                      connection.portName +
                      "' cannot be represented in Verilog-2001",
                  connection.location);
    }
  }
}

/// Generate construct owned by @a member, or null for a plain body member.
const infer::GenerateNodeIR* generateNodeOfMember(
    const infer::InferredModule& inferred,
    const slang::syntax::MemberSyntax& member) {
  for (const auto& entry : inferred.ir.body) {
    if (entry.syntax == &member)
      return entry.node;
  }
  return nullptr;
}

/// True when @a node is synthesized by lowering instead of printed verbatim.
bool isSynthesizedGenerate(const infer::GenerateNodeIR& node) {
  return node.planned || node.containsMetaHDL;
}

/// Scans the synthesized form of one generate scope (M2 A3).
///
/// Active generate constructs are removed from the CST path: the loop header
/// and the MetaHDL members never reach the output. Their replacements are
/// checked here instead, on the inference tables lowering consumes. Functions
/// and tasks are plain Verilog-2001 subroutines and are checked exactly like
/// module-level ones by `scanVerilogSyntax`.
void scanGeneratedScope(const infer::InferredModule& inferred,
                        const infer::GenerateScopeIR& scope, bool loopBody);

void scanGeneratedNode(const infer::InferredModule& inferred,
                       const infer::GenerateNodeIR& node) {
  if (const auto gap = infer::findGenerateGap(node)) {
    const slang::SourceLocation location =
        gap->member ? gap->member->getFirstToken().location()
                    : node.syntax->getFirstToken().location();
    unsupported("MetaHDL '" + gap->label +
                    "' inside an active generate construct cannot be translated "
                    "to Verilog-2001",
                location);
  }
  if (node.kind == infer::GenerateKind::If ||
      node.kind == infer::GenerateKind::Case) {
    if (node.symbolic) {
      for (const auto& branch : node.branches)
        scanGeneratedScope(inferred, branch.scope, /* loopBody */ true);
    }
    else if (node.plannedBranch < node.branches.size()) {
      scanGeneratedScope(inferred, node.branches[node.plannedBranch].scope,
                         /* loopBody */ true);
    }
    return;
  }
  for (const auto& branch : node.branches)
    scanGeneratedScope(inferred, branch.scope, node.kind == infer::GenerateKind::Loop);
}

void scanGeneratedScope(const infer::InferredModule& inferred,
                        const infer::GenerateScopeIR& scope, bool loopBody) {
  if (scope.interfaceInstance) {
    unsupported("an interface instance inside an active generate construct is "
                "not supported in Verilog-2001",
                scope.interfaceInstance->getFirstToken().location());
  }
  for (const auto& decl : scope.decls) {
    if (decl.isPort || decl.kind == infer::DeclIR::Kind::Port)
      unsupported("a port declaration inside an active generate construct is "
                  "not legal Verilog-2001",
                  decl.location);
    if (decl.type && !isVerilogVectorType(*decl.type)) {
      unsupported("declaration '" + decl.name + "' has type '" + describe(*decl.type) +
                      "' that Verilog-2001 cannot represent exactly",
                  decl.location);
    }
  }

  for (const auto& member : scope.members) {
    if (!member.syntax)
      continue;
    if (member.node) {
      const infer::GenerateNodeIR& nested = *member.node;
      if (nested.kind == infer::GenerateKind::Region && isSynthesizedGenerate(nested)) {
        scanGeneratedNode(inferred, nested);
        continue;
      }
      if (nested.kind == infer::GenerateKind::Loop && nested.planned) {
        scanGeneratedNode(inferred, nested);
        continue;
      }
      if (nested.containsMetaHDL)
        unsupported("an active generate construct nested in a generate loop "
                    "cannot be translated to Verilog-2001",
                    member.syntax->getFirstToken().location());
      scanVerilogSyntax(*member.syntax);
      continue;
    }

    switch (member.syntax->kind) {
      case SyntaxKind::MetaHDLNonPortDeclaration:
      case SyntaxKind::MetaHDLForcePortDeclaration:
        if (!loopBody)
          unsupported("a MetaHDL declaration inside a generate construct cannot "
                      "be translated to Verilog-2001",
                      member.syntax->getFirstToken().location());
        break;
      case SyntaxKind::MetaHDLInstance:
        // A plain SystemVerilog instance inside a bare generate region is
        // checked like a module-level plain instance; MetaHDL-only instance
        // forms are already rejected by `findGenerateGap` before this scan.
        scanVerilogSyntax(*member.syntax);
        break;
      case SyntaxKind::MetaHDLRawCode:
      case SyntaxKind::MetaHDLControlStatement:
      case SyntaxKind::MetaHDLMessageStatement:
      case SyntaxKind::MetaHDLExitStatement:
      case SyntaxKind::MetaHDLParseStatement:
        unsupported("MetaHDL '" +
                        std::string(member.syntax->getFirstToken().valueText()) +
                        "' inside an active generate construct cannot be "
                        "translated to Verilog-2001",
                    member.syntax->getFirstToken().location());
      case SyntaxKind::MetaHDLFFStatement: {
        if (!loopBody)
          unsupported("an ff block inside a generate construct cannot be "
                      "translated to Verilog-2001",
                      member.syntax->getFirstToken().location());
        auto& ff = member.syntax->as<MetaHDLFFStatementSyntax>();
        for (const auto* item : ff.items) {
          if (!item)
            continue;
          if (item->target)
            scanVerilogSyntax(*item->target);
          if (item->expr)
            scanVerilogSyntax(*item->expr);
          if (item->resetValue)
            scanVerilogSyntax(*item->resetValue);
        }
        break;
      }
      case SyntaxKind::MetaHDLFSMStatement:
      case SyntaxKind::MetaHDLFSMNCStatement: {
        if (!loopBody)
          unsupported("an fsm block inside a generate construct cannot be "
                      "translated to Verilog-2001",
                      member.syntax->getFirstToken().location());
        auto& fsm = member.syntax->as<MetaHDLFSMStatementSyntax>();
        for (const auto* statement : fsm.statements) {
          if (statement)
            scanVerilogSyntax(*statement);
        }
        for (const auto* state : fsm.states) {
          if (state && state->body)
            scanVerilogSyntax(*state->body);
        }
        break;
      }
      default:
        // Pass-through members, including functions and tasks (plain
        // Verilog-2001 subroutines), are checked like module-level members;
        // `scanVerilogSyntax` rejects only the shapes Verilog-2001 cannot
        // spell (ANSI ports, SV-only types, ...).
        scanVerilogSyntax(*member.syntax);
        break;
    }
  }
}

/// Validates the lowered form of every active generate construct (M2 A3).
void validateVerilogGenerates(const infer::InferredModule& inferred) {
  for (const auto& generate : inferred.generates) {
    for (const auto& signal : generate.signals) {
      if (signal.isTyped) {
        unsupported("generated signal '" + signal.name + "' has type '" +
                        (signal.typeText.empty() ? signal.typeName : signal.typeText) +
                        "' that Verilog-2001 cannot represent exactly",
                    signal.location);
      }
      if (signal.driverKind == infer::DriverKind::Mixed) {
        unsupported("generated net '" + signal.name +
                        "' is driven both procedurally and continuously; "
                        "Verilog-2001 cannot declare it as wire or reg",
                    signal.location);
      }
    }
  }
  for (const auto& member : inferred.ir.body) {
    if (!member.node)
      continue;
    if (isSynthesizedGenerate(*member.node))
      scanGeneratedNode(inferred, *member.node);
  }
}

void validateVerilogSupport(const MetaHDLModuleSyntax& unit,
                            const infer::InferredModule& inferred,
                            const EmitContext& ctx) {
  validateVerilogInterfaces(inferred);
  validateVerilogTypedConstructs(inferred, unit);
  validateVerilogDeclarations(inferred);
  validateVerilogParameters(unit, ctx);
  validateVerilogBodies(inferred);
  validateVerilogGenerates(inferred);

  for (const auto* member : unit.members) {
    if (!member || includedMember(*member, ctx))
      continue;
    // Packages are hoisted to file scope in SystemVerilog mode; Verilog-2001
    // has no package spelling at all. Check before the synthesized-member skip
    // because PackageDeclaration is synthesized.
    if (member->kind == SyntaxKind::PackageDeclaration) {
      unsupported("package '" +
                      std::string(member->as<ModuleDeclarationSyntax>()
                                      .header->name.valueText()) +
                      "' has no Verilog-2001 spelling",
                  member->getFirstToken().location());
    }
    // Imports are hoisted inside the module in SV mode; Verilog has no
    // package import at all.
    if (member->kind == SyntaxKind::PackageImportDeclaration) {
      unsupported("a package import has no Verilog-2001 spelling",
                  member->getFirstToken().location());
    }
    // A module-body typedef is hoisted into the SV declaration section; it has
    // no Verilog-2001 spelling at all (the local type table is SV-only).
    if (member->kind == SyntaxKind::TypedefDeclaration ||
        member->kind == SyntaxKind::ForwardTypedefDeclaration) {
      unsupported("typedef '" + describe(*member) +
                      "' cannot be represented in Verilog-2001",
                  member->getFirstToken().location());
    }
    if (isSynthesizedMember(*member, inferred.ir) ||
        isInstanceMember(inferred, *member))
      continue;

    switch (member->kind) {
      case SyntaxKind::MetaHDLFFStatement:
      case SyntaxKind::MetaHDLFSMStatement:
      case SyntaxKind::MetaHDLFSMNCStatement:
      case SyntaxKind::MetaHDLRawCode:
        // Synthesized or explicitly raw output: checked above / user-owned.
        continue;
      case SyntaxKind::GenerateRegion:
      case SyntaxKind::LoopGenerate:
      case SyntaxKind::IfGenerate:
      case SyntaxKind::CaseGenerate:
      case SyntaxKind::GenerateBlock: {
        // An active construct is removed from the CST output; its lowered form
        // is validated by validateVerilogGenerates() instead. A pass-through
        // construct still reaches the output verbatim.
        const infer::GenerateNodeIR* node =
            generateNodeOfMember(inferred, *member);
        if (node && isSynthesizedGenerate(*node))
          continue;
        scanVerilogSyntax(*member);
        continue;
      }
      case SyntaxKind::FinalBlock:
        unsupported("a 'final' block has no Verilog-2001 spelling",
                    member->getFirstToken().location());
      case SyntaxKind::ContinuousAssign:
      case SyntaxKind::AlwaysBlock:
      case SyntaxKind::AlwaysCombBlock:
      case SyntaxKind::AlwaysFFBlock:
      case SyntaxKind::AlwaysLatchBlock:
      case SyntaxKind::InitialBlock:
      case SyntaxKind::FunctionDeclaration:
      case SyntaxKind::TaskDeclaration:
      case SyntaxKind::HierarchyInstantiation:
      case SyntaxKind::GenvarDeclaration:
      case SyntaxKind::DataDeclaration:
        scanVerilogSyntax(*member);
        continue;
      default:
        unsupported("module member '" +
                        std::string(member->getFirstToken().valueText()) +
                        "' cannot be translated to Verilog-2001",
                    member->getFirstToken().location());
    }
  }
}

// ---------------------------------------------------------------------------
// CST re-printing
// ---------------------------------------------------------------------------

/// Where a `logic`/`reg` keyword appears. Local variables become `reg`;
/// function return types and subroutine ports are variables already and must
/// not carry a type keyword in Verilog-2001.
enum class TypeContext { Variable, FunctionReturn, SubroutinePort };

std::string tokenText(const slang::parsing::Token& token, const EmitContext& ctx,
                      TypeContext typeContext) {
  if (!ctx.verilog())
    return std::string(token.rawText());

  switch (token.kind) {
    case slang::parsing::TokenKind::AlwaysCombKeyword:
      return "always @*";
    case slang::parsing::TokenKind::AlwaysFFKeyword:
      return "always";
    case slang::parsing::TokenKind::AlwaysLatchKeyword:
      // Level-sensitive: `always @*` has the same simulation/synthesis
      // behaviour as `always_latch`.
      return "always @*";
    case slang::parsing::TokenKind::LogicKeyword:
      if (typeContext != TypeContext::Variable)
        return {};
      return "reg";
    case slang::parsing::TokenKind::RegKeyword:
      if (typeContext != TypeContext::Variable)
        return {};
      return std::string(token.rawText());
    default:
      return std::string(token.rawText());
  }
}

void appendToken(std::string& out, const slang::parsing::Token& token,
                 const EmitContext& ctx, TypeContext typeContext,
                 MacroAnnotator& annotator) {
  for (const auto& trivia : token.trivia())
    out += trivia.getRawText();
  out += annotator.commentFor(token);
  if (token.isMissing())
    return;
  // Generate substitution is a token-level rename: only real identifier tokens
  // are mapped, so literals, comments, escaped identifiers and keywords are
  // never touched.
  if (ctx.generateSubst &&
      token.kind == slang::parsing::TokenKind::Identifier) {
    out += mapGeneratedName(ctx, token.valueText());
    return;
  }
  out += tokenText(token, ctx, typeContext);
}

void appendNode(std::string& out, const SyntaxNode& node, const EmitContext& ctx,
                TypeContext typeContext, std::string_view nsName,
                MacroAnnotator& annotator);

/// Prints a `goto T;` statement as `<nsName> = T;`, keeping the goto keyword's
/// leading trivia so the replacement stays on its original line. The target
/// state label is mapped through the generate substitution like every other
/// identifier of a synthesized chunk.
void appendGotoReplacement(std::string& out, const MetaHDLGotoStatementSyntax& go,
                           std::string_view nsName, const EmitContext& ctx,
                           MacroAnnotator& annotator) {
  for (const auto& trivia : go.keyword.trivia())
    out += trivia.getRawText();
  out += annotator.commentFor(go.keyword);
  out += nsName;
  out += " = ";
  out += mapGeneratedName(ctx, go.target.valueText());
  out += ";";
}

/// Splits the leading trivia of @a token into the text that precedes the
/// token's line (up to the last non-whitespace character) and the indentation
/// that follows it.
void splitLineIndent(const slang::parsing::Token& token, std::string& prefix,
                     std::string& indent) {
  std::string trivia;
  for (const auto& item : token.trivia())
    trivia += item.getRawText();
  size_t begin = trivia.size();
  while (begin > 0 && (trivia[begin - 1] == ' ' || trivia[begin - 1] == '\t'))
    --begin;
  prefix.assign(trivia, 0, begin);
  indent.assign(trivia, begin, std::string::npos);
}

bool isCaseModifier(const slang::parsing::Token& token) {
  return token.kind == slang::parsing::TokenKind::UniqueKeyword ||
         token.kind == slang::parsing::TokenKind::PriorityKeyword;
}

/// Prints a case statement under the Macro policy. The whole header, including
/// the modifier token and the case expression, is replaced by the legacy
/// multi-line `ifdef block; the case items and `endcase` follow unchanged.
void appendMacroCaseStatement(std::string& out, const CaseStatementSyntax& statement,
                              const EmitContext& ctx, std::string_view nsName,
                              MacroAnnotator& annotator) {
  const slang::parsing::Token modifier = statement.uniqueOrPriority;
  std::string prefix;
  std::string indent;
  splitLineIndent(modifier, prefix, indent);
  out += prefix;
  out += macroCaseHeaderText(modifier.rawText(), statement.caseKeyword.rawText(),
                             expressionText(*statement.expr), indent);

  bool afterModifier = false;
  bool headerDone = false;
  for (uint32_t i = 0; i < statement.getChildCount(); ++i) {
    if (const SyntaxNode* child = statement.childNode(i)) {
      if (!afterModifier || headerDone)
        appendNode(out, *child, ctx, TypeContext::Variable, nsName, annotator);
      continue;
    }
    const slang::parsing::Token token = statement.childToken(i);
    if (!afterModifier) {
      if (token.kind == modifier.kind && token.location() == modifier.location())
        afterModifier = true;
      else
        appendToken(out, token, ctx, TypeContext::Variable, annotator);
      continue;
    }
    if (!headerDone) {
      if (token.kind == slang::parsing::TokenKind::CloseParenthesis)
        headerDone = true;
      continue;
    }
    appendToken(out, token, ctx, TypeContext::Variable, annotator);
  }
}

/// Prints a case statement, applying the configured modifier policy to its
/// optional `unique`/`priority` token.
void appendCaseStatement(std::string& out, const CaseStatementSyntax& statement,
                         const EmitContext& ctx, std::string_view nsName,
                         MacroAnnotator& annotator) {
  const slang::parsing::Token modifier = statement.uniqueOrPriority;
  if (isCaseModifier(modifier) && ctx.caseModifier() == CaseModifier::Macro) {
    appendMacroCaseStatement(out, statement, ctx, nsName, annotator);
    return;
  }

  for (uint32_t i = 0; i < statement.getChildCount(); ++i) {
    if (const SyntaxNode* child = statement.childNode(i)) {
      appendNode(out, *child, ctx, TypeContext::Variable, nsName, annotator);
      continue;
    }
    const slang::parsing::Token token = statement.childToken(i);
    if (isCaseModifier(modifier) && token.kind == modifier.kind &&
        token.location() == modifier.location()) {
      for (const auto& trivia : token.trivia())
        out += trivia.getRawText();
      out += annotator.commentFor(token);
      out += caseModifierText(token.rawText(), ctx.caseModifier());
      continue;
    }
    appendToken(out, token, ctx, TypeContext::Variable, annotator);
  }
}

void appendNode(std::string& out, const SyntaxNode& node, const EmitContext& ctx,
                TypeContext typeContext, std::string_view nsName,
                MacroAnnotator& annotator) {
  // FSM state bodies replace `goto` with a next-state assignment (Task 29).
  if (!nsName.empty() && node.kind == SyntaxKind::MetaHDLGotoStatement) {
    appendGotoReplacement(out, node.as<MetaHDLGotoStatementSyntax>(), nsName, ctx,
                          annotator);
    return;
  }

  if (ctx.verilog()) {
    if (node.kind == SyntaxKind::CaseStatement) {
      appendCaseStatement(out, node.as<CaseStatementSyntax>(), ctx, nsName,
                          annotator);
      return;
    }
    if (node.kind == SyntaxKind::FunctionPrototype) {
      // The return type is a variable declaration without a `logic`/`reg`
      // keyword in Verilog-2001; its own tokens are printed with that context.
      auto& prototype = node.as<FunctionPrototypeSyntax>();
      for (uint32_t i = 0; i < node.getChildCount(); ++i) {
        if (const SyntaxNode* child = node.childNode(i)) {
          appendNode(out, *child, ctx,
                     child == prototype.returnType ? TypeContext::FunctionReturn
                                                   : typeContext,
                     nsName, annotator);
          continue;
        }
        appendToken(out, node.childToken(i), ctx, typeContext, annotator);
      }
      return;
    }
    if (node.kind == SyntaxKind::PortDeclaration) {
      // Non-ANSI subroutine port: `logic`/`reg` have no Verilog-2001 spelling
      // in a task/function port declaration, so drop the variable keyword.
      auto& port = node.as<PortDeclarationSyntax>();
      for (uint32_t i = 0; i < node.getChildCount(); ++i) {
        if (const SyntaxNode* child = node.childNode(i)) {
          appendNode(out, *child, ctx,
                     child == port.header ? TypeContext::SubroutinePort
                                          : typeContext,
                     nsName, annotator);
          continue;
        }
        appendToken(out, node.childToken(i), ctx, typeContext, annotator);
      }
      return;
    }
  }

  for (uint32_t i = 0; i < node.getChildCount(); ++i) {
    if (const SyntaxNode* child = node.childNode(i)) {
      appendNode(out, *child, ctx, typeContext, nsName, annotator);
      continue;
    }
    appendToken(out, node.childToken(i), ctx, typeContext, annotator);
  }
}

} // namespace

std::string caseModifierText(std::string_view modifier, CaseModifier policy) {
  // The Macro policy has no one-line phrase; callers handle it with
  // macroCaseHeaderText before reaching this function.
  if (policy == CaseModifier::Eliminate)
    return {};
  return std::string(modifier);
}

std::string macroCaseHeaderText(std::string_view modifier,
                                std::string_view caseKeyword,
                                std::string_view expr, std::string_view indent) {
  std::string out;
  // Legacy CStmtCASE::Print puts the directives in column 0 and indents only
  // the two case lines. The "sysnthesis" typo is intentional: it is in the
  // checked-in legacy source and must be reproduced for output parity.
  out += "`ifdef USE_UNIQUE\n";
  out += indent;
  out += modifier;
  out += " ";
  out += caseKeyword;
  out += " ( ";
  out += expr;
  out += " )\n";
  out += "`else\n";
  out += indent;
  out += caseKeyword;
  out += " ( ";
  out += expr;
  out += " ) // sysnthesis parallel_case\n";
  out += "`endif";
  return out;
}

namespace {

MacroAnnotator makeMacroAnnotator(const EmitContext& ctx) {
  if (ctx.sourceManager)
    return MacroAnnotator(*ctx.sourceManager, ctx.module, ctx.options.annotateMacros);
  return MacroAnnotator();
}

} // namespace

std::string dialectText(const SyntaxNode& node, const EmitContext& ctx) {
  // Byte-identical pass-through when no generate substitution is active; the
  // token printer is only needed to rename generate-local identifiers or to
  // insert macro-annotation comments.
  if (!ctx.verilog() && ctx.generateSubst == nullptr) {
    if (ctx.sourceManager)
      return annotatedSyntaxText(node, *ctx.sourceManager, ctx.module,
                                 ctx.options.annotateMacros);
    return syntaxText(node);
  }
  MacroAnnotator annotator = makeMacroAnnotator(ctx);
  std::string out;
  appendNode(out, node, ctx, TypeContext::Variable, {}, annotator);
  return out;
}

std::string dialectTextWithGoto(const SyntaxNode& node, std::string_view nsName,
                                const EmitContext& ctx) {
  MacroAnnotator annotator = makeMacroAnnotator(ctx);
  std::string out;
  appendNode(out, node, ctx, TypeContext::Variable, nsName, annotator);
  return out;
}

std::string lowerToVerilog(const slang::syntax::MetaHDLModuleSyntax& unit,
                           const infer::InferredModule& inferred,
                           const Options& opt,
                           const slang::SourceManager* sourceManager,
                           const IncludeLayout* includeLayout) {
  EmitContext ctx{Dialect::Verilog2001, opt, sourceManager};
  ctx.module = &inferred.ir;
  ctx.includeLayout = includeLayout;
  configureIncludeMode(ctx, inferred.ir, opt);
  validateVerilogSupport(unit, inferred, ctx);
  return lowerModule(unit, inferred, ctx);
}

} // namespace mhdlc::lower
