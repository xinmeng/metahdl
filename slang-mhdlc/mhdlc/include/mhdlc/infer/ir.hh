#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "mhdlc/infer/diagnostics.hh"
#include "mhdlc/module_db.hh"
#include "slang/parsing/Token.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/text/SourceLocation.h"

namespace mhdlc {
class ModuleDB;
} // namespace mhdlc

namespace mhdlc::infer {

struct WidthExpr;

/// Result of resolving a name at a particular point in a module body.
enum class NameClass {
  /// Declared in an always/initial/final/function/task/for scope: never a
  /// module-level signal.
  Local,
  /// A declared module-level signal (port, net or data declaration).
  ModuleSignal,
  /// A module parameter or localparam.
  Param,
  /// Not declared anywhere; may be an implicit mhdlc net or a function/type
  /// name. Callers decide how to treat it.
  Unknown,
};

/// Lexical scope used for name resolution and width lookup.
///
/// A module owns one Scope of kind Module holding all module-level names.
/// Procedural blocks (always/initial/final, function/task bodies, for loops and
/// nested begin/end blocks) own Procedure scopes whose locals shadow module
/// names. The module scope address stays stable while a ModuleIR is moved
/// because it is heap allocated.
class Scope {
public:
  enum class Kind { Module, Procedure };

  Scope() = default;
  explicit Scope(const Scope* parent) : kind_(Kind::Procedure), parent_(parent) {}

  Kind kind() const { return kind_; }
  bool isModuleScope() const { return kind_ == Kind::Module; }
  const Scope* parent() const { return parent_; }

  /// Adds a procedure-local name (declaration or loop iteration variable).
  void addLocal(std::string_view name,
                const slang::syntax::DataTypeSyntax* type = nullptr);

  /// Adds a module-level signal.
  void addSignal(std::string_view name,
                 const slang::syntax::DataTypeSyntax* type = nullptr);

  /// Adds a module-level parameter.
  void addParam(std::string_view name,
                const slang::syntax::ExpressionSyntax* defaultValue = nullptr,
                const slang::syntax::DataTypeSyntax* type = nullptr);

  /// Adds a function or task name. Names of subroutines are never signals.
  void addSubroutine(std::string_view name,
                     const slang::syntax::DataTypeSyntax* returnType = nullptr);

  bool hasLocal(std::string_view name) const;
  bool hasSignal(std::string_view name) const;
  bool hasParam(std::string_view name) const;
  bool hasSubroutine(std::string_view name) const;

  const slang::syntax::DataTypeSyntax* localType(std::string_view name) const;
  const slang::syntax::DataTypeSyntax* signalType(std::string_view name) const;
  const slang::syntax::ExpressionSyntax* paramDefault(std::string_view name) const;
  const slang::syntax::DataTypeSyntax* paramType(std::string_view name) const;
  const slang::syntax::DataTypeSyntax* subroutineReturnType(std::string_view name) const;

  /// Resolves @a name starting from this scope and walking outwards.
  NameClass resolve(std::string_view name) const;

  /// Returns the outermost module scope, or nullptr for a detached scope.
  const Scope* moduleScope() const;

  /// Returns the local names declared directly in this scope (sorted).
  std::vector<std::string> localNames() const;

  /// Returns all module-level signal names (sorted).
  std::vector<std::string> signalNames() const;

  /// Width environment used by width inference. Defined in width.hh; stored
  /// here as an abstract interface so ir.hh does not depend on width.hh.
  struct WidthLookup;

  void setWidthLookup(const WidthLookup* lookup) { widthLookup_ = lookup; }
  const WidthLookup* widthLookup() const;

private:
  Kind kind_ = Kind::Module;
  const Scope* parent_ = nullptr;
  std::unordered_set<std::string> locals_;
  std::unordered_map<std::string, const slang::syntax::DataTypeSyntax*> localTypes_;
  std::unordered_map<std::string, const slang::syntax::DataTypeSyntax*> signals_;
  std::unordered_map<std::string, const slang::syntax::ExpressionSyntax*> params_;
  std::unordered_map<std::string, const slang::syntax::DataTypeSyntax*> paramTypes_;
  std::unordered_map<std::string, const slang::syntax::DataTypeSyntax*> subroutines_;
  const WidthLookup* widthLookup_ = nullptr;
};

/// Width environment attached to a module scope by the width engine.
/// Implementations live in width.cpp / infer.cpp.
struct Scope::WidthLookup {
  virtual ~WidthLookup() = default;
  /// Width in bits of module-level signal @a name, or nullptr when unknown.
  virtual const WidthExpr* findSignalWidth(std::string_view name) const = 0;
  /// Symbolic value of parameter @a name, or nullptr when not bound.
  virtual const WidthExpr* findParamValue(std::string_view name) const = 0;
  /// Packed dimension widths (outermost first) of an implicit net whose MDA
  /// shape was inferred from its select chains, or nullptr when no shape was
  /// inferred. Declared signals carry their shape in their type instead.
  virtual const std::vector<WidthExpr>* findSignalShape(std::string_view name) const {
    return nullptr;
  }
};

/// A module-level signal declaration.
struct DeclIR {
  enum class Kind { Port, Data, Net, NonPort };

  Kind kind = Kind::Data;
  std::string name;
  bool isPort = false;
  bool hasExplicitDirection = false;
  mhdlc::PortDir direction = mhdlc::PortDir::Input;
  bool isInterface = false;
  std::string modport;
  /// Type text for interface ports (the interface type name) and for typed
  /// declarations (the source type text used by lowering).
  std::string typeText;
  /// True for a named or inline struct/union/enum declaration type.
  bool isTyped = false;
  std::string typeName;    // typedef name; empty for inline types
  std::string typePackage; // package owning typeName
  IbTypeKind typeKind = IbTypeKind::Unknown;
  /// True when ModuleDB resolved @c typeName. False for inline types and for
  /// named types the database does not know; callers report
  /// `mhdl::infer.unknown-type` for the latter.
  bool typeResolved = false;
  /// Packed range text of the resolved typedef (e.g. "32:0"); empty for a
  /// scalar type or when @c typeWidthUnknown is set.
  std::string typeWidthExpr;
  bool typeWidthUnknown = true;
  const slang::syntax::DataTypeSyntax* type = nullptr;
  const slang::syntax::DeclaratorSyntax* declarator = nullptr;
  /// Packed dimensions that belong to the declaration itself rather than a
  /// data type; set for ranged `nonport [W-1:0] name;` declarations. A data
  /// type keeps its packed dimensions in @c type instead.
  const slang::syntax::SyntaxList<slang::syntax::VariableDimensionSyntax>* packedDimensions =
      nullptr;
  /// Unpacked/declarator dimension text in source order, bracket-inclusive and
  /// concatenated for multiple dimensions (`[N:0]`, `[3:0][7:0]`). This is the
  /// array/storage shape, never part of the scalar packed width. Empty when the
  /// declarator has no unpacked dimensions.
  std::string unpackedDimsText;
  const slang::syntax::MemberSyntax* member = nullptr;
  /// True when any declarator of the declaring member has an initializer. The
  /// whole declaration then provides its own storage: it is never a port and
  /// is printed verbatim (I1).
  bool hasInitializer = false;
  slang::SourceLocation location;
};

/// A module parameter or localparam.
struct ParamIR {
  std::string name;
  const slang::syntax::ExpressionSyntax* defaultValue = nullptr;
  const slang::syntax::DataTypeSyntax* type = nullptr;
  bool local = false;
  slang::SourceLocation location;
};

/// A module-level block of code.
struct BlockIR {
  enum class Kind {
    ContinuousAssign,
    Always,
    Initial,
    Final,
    FF,
    FSM,
    RawCode,
    Control,
  };

  Kind kind = Kind::ContinuousAssign;
  const slang::syntax::MemberSyntax* syntax = nullptr;
  /// Scope for the body of a procedural block (Always/Initial/Final).
  std::unique_ptr<Scope> scope;
  /// Position in the module body, monotonic in source order. Used for EVAR
  /// (`metahdl clock/reset = ...;`) position semantics.
  size_t order = 0;
};

/// A MetaHDL instance, either parsed as a dialect instance or as a
/// single-declarator data declaration whose type names a known module.
struct InstanceIR {
  std::string moduleName;
  std::string instanceName;
  const slang::syntax::MetaHDLInstanceSyntax* syntax = nullptr;
  const slang::syntax::DataDeclarationSyntax* declaration = nullptr;
  const slang::syntax::ParameterValueAssignmentSyntax* parameters = nullptr;
  slang::SourceLocation location;
};

/// A generate region. M1 records the region and flattens its members into the
/// module IR; genvar substitution is not performed yet (see spec 5.5).
struct GenerateIR {
  const slang::syntax::GenerateRegionSyntax* syntax = nullptr;
};

/// A function or task declaration.
struct SubroutineIR {
  enum class Kind { Function, Task };
  Kind kind = Kind::Function;
  std::string name;
  const slang::syntax::DataTypeSyntax* returnType = nullptr;
  std::unique_ptr<Scope> scope;
  /// Declaration syntax; the body is walked as part of the net graph.
  const slang::syntax::FunctionDeclarationSyntax* syntax = nullptr;
};

/// A `metahdl` control statement (`metahdl portchk;`,
/// `metahdl + relaxedfsm;`, `metahdl width = 32;`, ...).
struct ControlIR {
  enum class Op { None, Plus, Minus, Assign };
  Op op = Op::None;
  std::string name;
  const slang::syntax::ExpressionSyntax* value = nullptr;
  std::optional<int64_t> number;
  std::string text;
  slang::SourceLocation location;
  /// Position in the module body, monotonic in source order (EVAR semantics).
  size_t order = 0;
};

/// Interprets @a control as a boolean assignment.
///
/// `metahdl + name;` / `metahdl - name;` and `metahdl name = true|false|1|0;`
/// yield the assigned value. Bare statements (`metahdl name;`) and `=` values
/// that are not boolean have no effect, so they yield nullopt (legacy
/// "nothing is done" semantics).
std::optional<bool> controlBoolValue(const ControlIR& control);

/// Per-module intermediate representation built from the MetaHDL CST.
struct ModuleIR {
  std::string name;
  const slang::syntax::MetaHDLModuleSyntax* syntax = nullptr;
  std::vector<DeclIR> decls;
  std::vector<ParamIR> params;
  std::vector<BlockIR> blocks;
  std::vector<InstanceIR> instances;
  std::vector<GenerateIR> generates;
  std::vector<SubroutineIR> subroutines;
  std::vector<ControlIR> controls;

  /// Lexical scope holding all module-level names.
  std::unique_ptr<Scope> moduleScope;

  /// Resolves @a name starting at @a at and walking outwards. A module-level
  /// lookup is performed when the scope chain reaches the module scope.
  NameClass resolveName(std::string_view name, const Scope& at) const;

  const DeclIR* findDecl(std::string_view name) const;
  const ParamIR* findParam(std::string_view name) const;
  const BlockIR* findBlock(const slang::syntax::MemberSyntax& member) const;

  /// Returns the last effective control with the given name in source order.
  /// Bare statements (`metahdl name;`, Op::None) are no-ops and never
  /// returned. Returns nullptr when the control never got an assignment.
  const ControlIR* findControl(std::string_view name) const;

  /// Effective value of the boolean control @a name as of source @a order.
  ///
  /// Only assignments at or before @a order apply (EVAR semantics); bare
  /// statements and non-boolean `=` values leave the previous value unchanged.
  /// Returns nullopt when no effective assignment precedes @a order, so the
  /// caller's default applies.
  std::optional<bool> boolControlAt(std::string_view name, size_t order) const;
};

/// Maps an input/output/inout/ref token to a PortDir. Unknown tokens map to
/// Input (matching M0's ib_parser behavior).
PortDir portDirOf(const slang::parsing::Token& token);

/// Builds the module IR for an implicit MetaHDL module body.
/// ModuleDB is consulted (through a const_cast; the lookup is a lazily filled
/// cache) to recognise `moda u;` declarations as instances, per the W3 ruling.
ModuleIR buildModuleIR(const slang::syntax::MetaHDLModuleSyntax& unit,
                       std::string_view moduleName, const mhdlc::ModuleDB& db);

/// Collects fail-closed diagnostics for MetaHDL constructs nested inside a
/// generate region (I2).
///
/// M1 prints generate constructs verbatim, so `ff`/`fsm`/`metahdl`/`rawcode`/
/// `nonport`/instance declarations inside them would reach the output as
/// broken syntax. Every such node is reported as an error
/// `mhdl::infer.generate-unsupported` at its own location; pure SystemVerilog
/// members (assign/always/plain hierarchy instantiations) stay pass-through.
/// Both `generate ... endgenerate` regions and bare conditional/loop generate
/// constructs (if/case/for at module level) are walked, including nested
/// subtrees.
std::vector<Diagnostic> collectGenerateDiagnostics(
    const slang::syntax::MetaHDLModuleSyntax& unit, const mhdlc::ModuleDB& db);

/// Creates a procedure scope for a statement that introduces one
/// (begin/end block, for loop body), collecting its direct local declarations.
/// Returns nullptr when @a stmt does not introduce a new scope.
std::unique_ptr<Scope> createStatementScope(const slang::syntax::StatementSyntax& stmt,
                                            const Scope& parent);

/// Creates the procedure scope for a function/task body.
std::unique_ptr<Scope> createSubroutineScope(
    const slang::syntax::FunctionDeclarationSyntax& subroutine, const Scope& parent);

/// Prints @a node with no trivia and a single space between tokens.
///
/// Used for text that must be synthesized without a SourceManager (oracle
/// module text, width/range text). The output is always lexically separated so
/// adjacent identifiers cannot merge.
std::string printCompact(const slang::syntax::SyntaxNode& node);

} // namespace mhdlc::infer
