#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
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
class ParamEnv;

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

/// One module-body typedef declaration (`typedef ... name;`).
///
/// The declarations form the file/module-local type table: a local definition
/// shadows a module database typedef with the same name. Widths and member
/// layouts are resolved by the width engine (width.cpp), which stores the
/// result in the owning module scope.
struct LocalTypedefIR {
  std::string name;
  const slang::syntax::TypedefDeclarationSyntax* syntax = nullptr;
  /// Position among the module-body members, in source order.
  size_t order = 0;
  slang::SourceLocation location;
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

  /// Creates a module-like scope nested in @a parent.
  ///
  /// Generate iterations need locals that resolve as signals (so the net graph,
  /// width constraints and implicit-net machinery treat them normally) while
  /// the enclosing module names stay visible. Such a scope is never a module
  /// boundary: @c moduleScope() still returns the real module scope, and the
  /// locals are never registered in the module IR.
  static std::unique_ptr<Scope> createGenerateScope(const Scope& parent);

  Kind kind() const { return kind_; }
  bool isModuleScope() const { return kind_ == Kind::Module; }
  /// Name of the module owning this scope, used to namespace the canonical
  /// identity of module-local typedefs (`module:<name>::<typedef>`). Empty for
  /// scopes not created for a named module.
  const std::string& moduleName() const { return moduleName_; }
  void setModuleName(std::string name) { moduleName_ = std::move(name); }
  /// True for a module-like scope created for a generate iteration. Its
  /// lifetime covers the module width fixed point (unlike a procedure block
  /// scope), so callbacks may retain a pointer to it.
  bool isGenerateScope() const { return generate_; }
  const Scope* parent() const { return parent_; }

  /// Adds a procedure-local name (declaration or loop iteration variable).
  /// @a unpackedDims is the number of unpacked declarator dimensions.
  void addLocal(std::string_view name,
                const slang::syntax::DataTypeSyntax* type = nullptr,
                size_t unpackedDims = 0);

  /// Adds a module-level signal. @a unpackedDims is the number of unpacked
  /// declarator dimensions (storage shape).
  void addSignal(std::string_view name,
                 const slang::syntax::DataTypeSyntax* type = nullptr,
                 size_t unpackedDims = 0);

  /// Adds a module-level parameter.
  void addParam(std::string_view name,
                const slang::syntax::ExpressionSyntax* defaultValue = nullptr,
                const slang::syntax::DataTypeSyntax* type = nullptr,
                bool local = false);

  /// Adds a function or task name. Names of subroutines are never signals.
  void addSubroutine(std::string_view name,
                     const slang::syntax::DataTypeSyntax* returnType = nullptr);

  /// Adds one module-body typedef declaration to the local type table.
  void addTypedef(std::string_view name,
                  const slang::syntax::TypedefDeclarationSyntax& syntax,
                  size_t order);

  /// True when @a name is a typedef declared in this scope or an enclosing one.
  bool hasLocalTypedef(std::string_view name) const;
  /// Module-body typedef @a name visible from this scope, or nullptr.
  const LocalTypedefIR* findLocalTypedef(std::string_view name) const;
  /// Module-body typedef declarations of the owning module scope, in source
  /// order. Empty on a scope without local typedefs.
  const std::vector<LocalTypedefIR>& localTypedefs() const;

  /// Resolved metadata of module-body typedef @a name, or nullptr when the name
  /// is not a local typedef. Filled by the width engine; a failed definition is
  /// stored with @c widthUnknown so it never falls back to an IB typedef.
  const IbTypeInfo* findLocalTypeInfo(std::string_view name) const;
  /// Records the resolved metadata of module-body typedef @a name.
  void setLocalTypeInfo(std::string name, IbTypeInfo info);

  bool hasLocal(std::string_view name) const;
  bool hasSignal(std::string_view name) const;
  bool hasParam(std::string_view name) const;
  /// True for a `localparam` (or a non-overridable internal parameter). A
  /// module `parameter` stays overridable and is symbolic in generate planning.
  bool isLocalParam(std::string_view name) const;
  bool hasSubroutine(std::string_view name) const;

  const slang::syntax::DataTypeSyntax* localType(std::string_view name) const;
  const slang::syntax::DataTypeSyntax* signalType(std::string_view name) const;
  /// Unpacked declarator dimension count recorded for a name in this scope
  /// (0 when absent or none); used to consume root storage selects.
  size_t localUnpackedDims(std::string_view name) const;
  size_t signalUnpackedDims(std::string_view name) const;
  const slang::syntax::ExpressionSyntax* paramDefault(std::string_view name) const;
  const slang::syntax::DataTypeSyntax* paramType(std::string_view name) const;
  const slang::syntax::DataTypeSyntax* subroutineReturnType(std::string_view name) const;

  /// Resolves @a name starting from this scope and walking outwards.
  NameClass resolve(std::string_view name) const;

  /// Returns the outermost module scope, or nullptr for a detached scope.
  const Scope* moduleScope() const;

  /// Returns the local names declared directly in this scope (sorted).
  std::vector<std::string> localNames() const;

  /// Returns the parameters declared directly in this scope (sorted).
  std::vector<std::string> paramNames() const;

  /// Returns all module-level signal names (sorted).
  std::vector<std::string> signalNames() const;

  /// Width environment used by width inference. Defined in width.hh; stored
  /// here as an abstract interface so ir.hh does not depend on width.hh.
  struct WidthLookup;

  void setWidthLookup(const WidthLookup* lookup) { widthLookup_ = lookup; }
  const WidthLookup* widthLookup() const;

private:
  Kind kind_ = Kind::Module;
  bool generate_ = false;
  const Scope* parent_ = nullptr;
  std::string moduleName_;
  std::unordered_set<std::string> locals_;
  std::unordered_map<std::string, const slang::syntax::DataTypeSyntax*> localTypes_;
  std::unordered_map<std::string, size_t> localUnpackedDims_;
  std::unordered_map<std::string, const slang::syntax::DataTypeSyntax*> signals_;
  std::unordered_map<std::string, size_t> signalUnpackedDims_;
  std::unordered_map<std::string, const slang::syntax::ExpressionSyntax*> params_;
  std::unordered_set<std::string> localParams_;
  std::unordered_map<std::string, const slang::syntax::DataTypeSyntax*> paramTypes_;
  std::unordered_map<std::string, const slang::syntax::DataTypeSyntax*> subroutines_;
  /// Module-body typedef declarations in source order (module scope only).
  std::vector<LocalTypedefIR> typedefs_;
  /// Type name -> index in @c typedefs_. A later definition wins, matching the
  /// "local definition shadows" rule.
  std::unordered_map<std::string, size_t> typedefIndex_;
  /// Resolved typedef metadata, filled by the width engine.
  std::unordered_map<std::string, IbTypeInfo> typedefInfos_;
  const WidthLookup* widthLookup_ = nullptr;
};

/// One interface reference visible to inference: a declared interface instance
/// (`bus_if bus;` / `bus_if bus();`) or an inferred enclosure interface port
/// (`bus_if.slave_mp bus`). Member accesses (`bus.req`) are resolved through
/// this table instead of the data net graph.
struct InterfaceReference {
  /// Interface definition name (`bus_if`).
  std::string interfaceType;
  /// Modport selected by an inferred enclosure port. Empty for a declared
  /// interface instance: SV 25.10 makes hierarchical access independent of the
  /// modport, so only existence is checked for such an access.
  std::string modport;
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
  /// Typedef metadata of @a name, used to resolve `bus.field` and
  /// package-qualified casts. @a package is empty for an unqualified lookup.
  virtual const IbTypeInfo* findType(std::string_view name,
                                     std::string_view package) const {
    (void)name;
    (void)package;
    return nullptr;
  }
  /// Value of the package constant `package::name`, or nullptr when unbound.
  virtual const WidthExpr* findScopedParamValue(std::string_view package,
                                                std::string_view name) const {
    (void)package;
    (void)name;
    return nullptr;
  }
  /// Interface reference @a name (declared instance or inferred enclosure
  /// port), or nullptr when the name is not an interface reference. The width
  /// engine uses the definition's signal table for `iface.member` widths and
  /// stays silent for a reference it cannot resolve.
  virtual const InterfaceReference* findInterfaceReference(std::string_view name) const {
    (void)name;
    return nullptr;
  }
  /// Interface definition @a type, or nullptr when the module database does not
  /// know it (or knows it ambiguously).
  virtual const IbInterfaceInfo* findInterfaceDefinition(std::string_view type) const {
    (void)type;
    return nullptr;
  }
  /// Value of a constant function call, or nullopt when the call cannot be
  /// evaluated. The width engine implements this with a slang oracle; the
  /// default is "unknown".
  virtual std::optional<int64_t> evaluateConstantCall(
      const slang::syntax::ExpressionSyntax& expr) const {
    (void)expr;
    return std::nullopt;
  }
  /// True when @a expr can read an overridable module parameter, directly or
  /// through a localparam. Such expressions must not fold to a default-derived
  /// constant, because an instance override could change the result.
  virtual bool expressionDependsOnOverride(
      const slang::syntax::ExpressionSyntax& expr) const {
    (void)expr;
    return false;
  }
  /// Concrete genvar iteration environments of this generate scope. Empty or
  /// nullptr when the loop bounds are symbolic or the loop is not a loop.
  virtual const std::vector<ParamEnv>* findGenvarEnvironments() const {
    return nullptr;
  }
};

/// A module-level signal declaration.
struct DeclIR {
  enum class Kind { Port, Data, Net, NonPort };

  /// Declaration form. A `Data`/`NonPort` declaration provides a variable; a
  /// `Net` declaration provides a net. Lowering still decides the emitted
  /// storage from the drivers (see InferredSignal::typedNet); the kind is kept
  /// so the decision is visible and testable.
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
  /// True when the declaration type is an unpacked struct/union (or an alias).
  bool typeUnpacked = false;
  /// Canonical identity of the declaration type (alias chains resolved; inline
  /// records carry a unique identity).
  std::string typeCanonicalName;
  std::string typeCanonicalPackage;
  /// True when packed dimensions/selectors were applied to an unpacked type.
  bool typePackedSelectorsOnUnpacked = false;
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
  /// True for a declaration that lives inside a pass-through generate
  /// construct. The construct is printed verbatim, so such a declaration is
  /// never a module port and is never re-emitted in the module declaration
  /// section. It still takes part in inference (net graph, widths), which is
  /// how M1 derived the pass-through generate edges.
  bool inGenerate = false;
  /// True for a name the compiler creates while lowering a construct: the
  /// state registers `<fsm>_cs` / `<fsm>_ns`, every one-hot state constant and
  /// every state index `_<state>_`. These symbols are internal by
  /// construction, so direction inference must never turn a user reference to
  /// one into a port, and lowering must not synthesize another declaration
  /// because the FSM emitter already prints them.
  bool compilerGenerated = false;
  /// Bit width of a compiler-generated symbol (the one-hot state width for
  /// state constants and registers, 32 for the integer state indices); 0 when
  /// no fixed width is known.
  size_t generatedWidth = 0;
  slang::SourceLocation location;
};

/// A module parameter or localparam.
struct ParamIR {
  std::string name;
  const slang::syntax::ExpressionSyntax* defaultValue = nullptr;
  const slang::syntax::DataTypeSyntax* type = nullptr;
  /// Declarator (unpacked/storage) dimension text in source order,
  /// bracket-inclusive and concatenated (`[0:1]`, `[3:0][7:0]`). Empty when the
  /// declarator has none. Lowering emits it after the parameter name so an
  /// unpacked parameter array keeps its shape.
  std::string unpackedDimsText;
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
  /// True when the instance was flattened out of a bare `generate ... endgenerate`
  /// region. The region is printed verbatim, so the instance is neither
  /// classified nor emitted at module scope, and its connections keep
  /// SystemVerilog semantics: only written connections count and omitted ports
  /// stay unconnected.
  bool inGenerate = false;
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

/// Kind of a generate construct in the source tree.
///
/// Mirrors the four SystemVerilog generate forms. A standalone `begin ... end`
/// generate block (accepted with a warning) is represented as a Region because
/// it is also a plain, unconditional member scope.
enum class GenerateKind {
  Region,
  Loop,
  If,
  Case,
};

struct GenerateNodeIR;

/// One member of the module body or of a generate scope, in source order.
struct GenerateMemberIR {
  enum class Kind {
    /// Printed as-is and not part of the inferred module (`genvar`, imports).
    Verbatim,
    /// A nested generate construct; @c node points at it.
    Nested,
    /// Data/net/non-port declaration.
    Decl,
    /// Continuous assign, always/initial/final, ff/fsm, rawcode or control.
    Block,
    /// Hierarchical or MetaHDL instance.
    Instance,
    /// Parameter or localparam declaration.
    Parameter,
    /// Function or task declaration.
    Subroutine,
  };

  Kind kind = Kind::Verbatim;
  const slang::syntax::MemberSyntax* syntax = nullptr;
  /// Source-order position in the owning member list (module body or scope).
  size_t index = 0;
  /// Nested construct of a Nested member; owned by the enclosing scope (or by
  /// ModuleIR::generateNodes for a module-body member). Null otherwise.
  /// Non-const because inference annotates planned constant loops in place.
  GenerateNodeIR* node = nullptr;
  /// True when this member is MetaHDL (ff/fsm/fsm_nc/nonport/MetaHDL or `moda`
  /// instance) or nests a construct that is.
  bool containsMetaHDL = false;
};

/// The members introduced by one generate branch, a generate region, or the
/// module body itself.
///
/// Inference and lowering run per scope: the per-iteration signal/instance
/// tables live here (wired up in M2 task A2) and @c members keeps the source
/// order for lowering.
struct GenerateScopeIR {
  /// `begin ... end` block (or single generate item) owning the members; the
  /// generate region itself for a Region node; null for the module body.
  const slang::syntax::MemberSyntax* block = nullptr;
  std::vector<DeclIR> decls;
  std::vector<BlockIR> blocks;
  std::vector<InstanceIR> instances;
  std::vector<ParamIR> params;
  std::vector<SubroutineIR> subroutines;
  std::vector<GenerateMemberIR> members;
  /// Nested generate constructs of this scope, in source order.
  std::vector<std::unique_ptr<GenerateNodeIR>> nodes;
  /// True when this scope or any nested construct contains MetaHDL.
  bool containsMetaHDL = false;
  /// First interface instance declaration (`bus_if bus_k();`) of this scope.
  /// Inference does not model interface instances inside an active generate
  /// construct, so lowering reports this member and refuses to emit instead of
  /// degrading the declaration to a plain net. Null when there is none.
  const slang::syntax::MemberSyntax* interfaceInstance = nullptr;
};

/// One branch of a generate construct (`if`/`else`, one `case` item, or the
/// single body of a loop/region).
struct GenerateBranchIR {
  /// Branch body: a generate block or a single generate item.
  const slang::syntax::SyntaxNode* body = nullptr;
  /// Owning `case` item; null for loops, regions and `if` branches.
  const slang::syntax::CaseItemSyntax* item = nullptr;
  GenerateScopeIR scope;
};

/// One generate construct, mirroring the CST.
///
/// The tree is built for every `generate ... endgenerate` region and every bare
/// if/case/for generate at module level, including nested constructs. M2 task
/// A1 only records it: pass-through constructs keep the historical verbatim
/// output and flattened net-graph edges, MetaHDL constructs stay fail-closed.
struct GenerateNodeIR {
  GenerateKind kind = GenerateKind::Region;
  const slang::syntax::MemberSyntax* syntax = nullptr;
  /// Loop genvar name (`i` in `for (genvar i = ...)`); empty for other kinds.
  std::string genvarName;
  /// Loop bounds and step; null for other kinds.
  const slang::syntax::ExpressionSyntax* initExpr = nullptr;
  const slang::syntax::ExpressionSyntax* stopExpr = nullptr;
  const slang::syntax::ExpressionSyntax* stepExpr = nullptr;
  /// `if` predicate or `case` selector; null for loops and regions.
  const slang::syntax::ExpressionSyntax* condition = nullptr;
  std::vector<GenerateBranchIR> branches;
  /// True when the subtree contains MetaHDL, i.e. the construct must be
  /// inferred/lowered locally instead of being passed through.
  bool containsMetaHDL = false;
  /// Source-order position among all generate constructs of the module.
  size_t order = 0;
  /// Set by inference (M2 A2) for an active loop whose iteration plan is
  /// complete: a constant loop, including a zero-trip loop. Lowering
  /// synthesizes every planned loop and prints every other construct as-is.
  bool planned = false;
  /// Number of iterations of the plan recorded by inference. The same node can
  /// have a different count in each enclosing iteration when its bound uses an
  /// outer genvar; lowering reads the per-iteration count from
  /// `InferredGenerate::iterationCount` instead.
  size_t plannedIterations = 0;
  /// Branch selected by a constant `if`/`case` generate. Equal to
  /// `branches.size()` when no branch is selected (an `if (0)` without an
  /// `else`, or a `case` with no matching item and no `default`).
  size_t plannedBranch = 0;
  /// True when the construct is kept symbolic instead of unrolled: a
  /// parameter-bound loop, or an `if`/`case` whose condition is symbolic.
  /// Lowering re-emits the original control construct with substitution and
  /// every branch synthesized in place.
  bool symbolic = false;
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

/// Scalar text of an assignment `metahdl name = value;` when the value is an
/// identifier or a string literal. Both spellings are accepted by validation
/// (`metahdl clock = "clk_a";`), so every consumer reads the same field.
/// Nullopt for `+`/`-`/bare statements and non-scalar values.
std::optional<std::string_view> controlStringValue(const ControlIR& control);

/// True for the bare `metahdl name default;` reset. A quoted `"default"` is an
/// ordinary scalar value, not a reset.
bool controlIsDefaultReset(const ControlIR& control);

/// Per-module intermediate representation built from the MetaHDL CST.
struct ModuleIR {
  std::string name;
  const slang::syntax::MetaHDLModuleSyntax* syntax = nullptr;
  std::vector<DeclIR> decls;
  std::vector<ParamIR> params;
  std::vector<BlockIR> blocks;
  std::vector<InstanceIR> instances;
  /// Top-level generate constructs, in source order. Nested constructs are
  /// owned by their enclosing GenerateScopeIR.
  std::vector<std::unique_ptr<GenerateNodeIR>> generateNodes;
  /// Module body members in source order; Nested entries point into
  /// @c generateNodes. Lowering synthesizes active generate output at the
  /// original member slot from this table.
  std::vector<GenerateMemberIR> body;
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
  /// A `metahdl name default;` assignment restores @a resetValue when given
  /// (the compiler default the caller applies). Returns nullopt when no
  /// effective assignment precedes @a order, so the caller's default applies.
  std::optional<bool> boolControlAt(std::string_view name, size_t order,
                                    std::optional<bool> resetValue = std::nullopt) const;

  /// Value of an EVAR in effect at @a location (EVAR semantics: assignments
  /// apply from their own source position on). Bare statements never change
  /// the value. `metahdl name default;` restores @a resetValue when given.
  /// Locations in a different buffer than the module (an include) cannot be
  /// compared by offset, so they get the final value of the module.
  std::optional<bool> boolControlAtLocation(std::string_view name,
                                            slang::SourceLocation location,
                                            std::optional<bool> resetValue = std::nullopt) const;
};

/// Maps an input/output/inout/ref token to a PortDir. Unknown tokens map to
/// Input (matching M0's ib_parser behavior).
PortDir portDirOf(const slang::parsing::Token& token);

/// Builds the module IR for an implicit MetaHDL module body.
/// ModuleDB is consulted (through a const_cast; the lookup is a lazily filled
/// cache) to recognise `moda u;` declarations as instances, per the W3 ruling.
ModuleIR buildModuleIR(const slang::syntax::MetaHDLModuleSyntax& unit,
                       std::string_view moduleName, const mhdlc::ModuleDB& db);

/// Fills the inference tables of one generate scope from its CST members.
///
/// Declarations (including `nonport` and `force port`), parameters, blocks
/// (assign/always/initial/final/ff/fsm) and instances are recorded in source
/// order. Local names are deliberately not registered in any `Scope`: the
/// per-iteration scopes are created during inference, so two iterations of the
/// same loop can share the same source names without touching the module IR.
/// Subroutine entries keep a null scope; the iteration owner creates it.
/// @a localScope is the module scope that owns the module-body typedef table;
/// named types declared there are never resolved through the module database.
void populateGenerateScope(GenerateScopeIR& scope, const ModuleDB& db,
                           const Scope* localScope = nullptr);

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

/// Same diagnostics from an already built generate tree. Walks the IR tree
/// built by buildModuleIR instead of the CST, so the reported nodes and their
/// order match the tree lowering consumes.
std::vector<Diagnostic> collectGenerateDiagnostics(const ModuleIR& ir);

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
