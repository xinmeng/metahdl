#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/infer/diagnostics.hh"
#include "mhdlc/infer/fsm_check.hh"
#include "mhdlc/infer/generate.hh"
#include "mhdlc/infer/ir.hh"
#include "mhdlc/infer/net_graph.hh"
#include "mhdlc/infer/params.hh"
#include "mhdlc/infer/width.hh"
#include "mhdlc/module_db.hh"
#include "slang/syntax/AllSyntax.h"
#include "slang/text/SourceLocation.h"

namespace slang {
class SourceManager;
} // namespace slang

namespace mhdlc::infer {

/// How a signal is driven. W4b2 (Verilog-2001 output) uses it to choose
/// between `wire` and `reg`; the SystemVerilog emitter ignores it.
enum class DriverKind {
  /// No driver at all (input ports, unused outputs).
  None,
  /// Only continuous assignments or instance output/inout connections, which
  /// require a net.
  Continuous,
  /// Only procedural blocks (always/initial/final), ff/fsm blocks or
  /// subroutine bodies, which require a variable.
  Procedural,
  /// Both kinds. Verilog-2001 has no type that can be both a wire and a reg,
  /// so W4b2 reports `mhdl::verilog-unsupported` instead of emitting invalid
  /// code.
  Mixed,
};

/// A module-level signal after direction (and later width) inference.
struct InferredSignal {
  std::string name;
  mhdlc::PortDir direction = mhdlc::PortDir::NonPort;
  /// Deterministic, human-readable source locations ("<offset>") of the
  /// drivers/sinks of this signal, sorted and deduplicated.
  std::vector<std::string> drivers;
  std::vector<std::string> sinks;
  /// Width in bits (Phase A, later joined with the slang oracle).
  WidthExpr width;
  /// Packed range text without outer brackets (`15:8`, `0:7`, `W - 1:0`)
  /// when the declaration spells out packed ranges. Multi-dimensional packed
  /// declarations and inferred MDA select bases keep every dimension joined by
  /// `][` (`1:0][2:0][3:0][4:0`), matching PortInfo.widthExpr. Lowering wraps
  /// the text once in brackets.
  std::string declaredRangeText;
  /// Unpacked/declarator dimension text in source order, bracket-inclusive and
  /// concatenated for multiple dimensions (`[N:0]`, `[3:0][7:0]`), copied from
  /// the matching DeclIR. This is storage shape, not packed width; lowering
  /// emits it after the signal name. Empty when there are none.
  std::string unpackedDimsText;
  /// True when the width comes from an explicit declaration and is fixed.
  bool widthExplicit = false;
  /// True when the matching declaration has a declarator initializer. Such a
  /// declaration provides its own storage, so the signal is never a port and
  /// is printed verbatim instead of being synthesized in the declaration
  /// section (I1).
  bool hasInitializer = false;
  /// True when the matching declaration lives inside a pass-through generate
  /// construct. The construct is printed verbatim, so the signal is never a
  /// port and is not emitted in the module declaration section.
  bool inGenerate = false;
  /// Set for a signal declared in a generate loop iteration (M2 A2).
  /// @c generateNode is the loop construct, @c generateIteration its zero-based
  /// index and @c generateSubst the name substitution that distinguishes it in
  /// output. Null/`-1` for pass-through and module-level signals.
  const GenerateNodeIR* generateNode = nullptr;
  int64_t generateIteration = -1;
  GenerateSubst generateSubst;
  bool explicitDirection = false;
  bool isInterface = false;
  /// Declaration form the signal was introduced by (I1 `hasInitializer` and
  /// typed declarations keep theirs). Implicit nets have no DeclIR and keep
  /// @c DeclIR::Kind::Data.
  DeclIR::Kind declKind = DeclIR::Kind::Data;
  /// True when the signal is a compiler-created FSM symbol (state register,
  /// state constant or state index). Such a signal is always internal and its
  /// declaration is emitted by the FSM lowering, not by the declaration
  /// section.
  bool compilerGenerated = false;
  /// True when the signal carries a named or inline struct/union/enum type.
  bool isTyped = false;
  /// True when a typed internal signal must be declared as a net
  /// (`wire <type> name;`): it is driven continuously or by an instance
  /// output/inout connection. A typed signal assigned only procedurally stays a
  /// variable. Explicit ports keep their own declaration form.
  bool typedNet = false;
  std::string typeName;    // typedef name; empty for inline types
  std::string typePackage; // package owning typeName
  /// Source type text for lowering (`frame_s`, `struct packed { ... }`).
  std::string typeText;
  IbTypeKind typeKind = IbTypeKind::Unknown;
  /// True when the signal's type is an unpacked struct/union (or an alias).
  bool typeUnpacked = false;
  /// Canonical identity of the signal's type.
  std::string typeCanonicalName;
  std::string typeCanonicalPackage;
  /// Driver kind from the net graph (W4b2 wire/reg classification).
  DriverKind driverKind = DriverKind::None;
  slang::SourceLocation location;
};

/// A port of the inferred module.
struct InferredPort {
  std::string name;
  mhdlc::PortInfo info;
  std::vector<std::string> drivers;
  std::vector<std::string> sinks;
  /// Driver kind copied from the matching InferredSignal.
  DriverKind driverKind = DriverKind::None;
};

/// One MetaHDL instance after W3 connection-rule expansion.
///
/// Lowering (W4) must not re-derive rule semantics or parameter substitution,
/// so the resolved connections of `resolveInstances` are retained here. The
/// connection list contains every port of the instantiated module (in module
/// declaration order) with defaults, explicit connections and `x_ +` /
/// `+ _22` / regex rules already applied. Pointer members reference the CST
/// owned by the caller of `inferModule`.
struct InferredInstance {
  std::string moduleName;
  /// Explicit instance name as written; empty when the source omitted it.
  std::string instanceName;
  /// False when ModuleDB could not resolve the module. Lowering reports this
  /// as a fatal `mhdl::lower.unknown-module` diagnostic instead of emitting
  /// unresolved MetaHDL syntax.
  bool moduleFound = false;
  std::vector<InstanceConnection> connections;
  const slang::syntax::MetaHDLInstanceSyntax* syntax = nullptr;
  const slang::syntax::DataDeclarationSyntax* declaration = nullptr;
  const slang::syntax::ParameterValueAssignmentSyntax* parameters = nullptr;
  slang::SourceLocation location;
  /// Generate loop iteration this instance belongs to (M2 A2); null/`-1` for a
  /// module-level instance.
  const GenerateNodeIR* generateNode = nullptr;
  int64_t generateIteration = -1;
  GenerateSubst generateSubst;
};

/// One interface instance declared as `if_type #(...) name();` in a .mhdl
/// module body (M2 Task 4). Lowering emits it before the first module
/// instance; interface ports never connect through the net graph.
struct InferredInterfaceInstance {
  std::string interfaceName;
  std::string instanceName;
  /// Folded array range inner text used for shape validation. It comes from
  /// the unpacked dimensions written on the interface instance declaration, or
  /// from the module interface port that connects to this instance, after
  /// substituting the enclosing module's or instance's parameters. A
  /// multi-dimensional declaration keeps every folded dimension in source order
  /// joined by `][` (`0:0][3:0`), matching the PortInfo.arrayDimExpr
  /// convention. Empty for a scalar interface instance, including one no port
  /// uses.
  std::string arrayRange;
  /// Source array dimension text from an explicit interface instance
  /// declaration, with parameters preserved (`CNT-1:0`, `A:B][C:D`), matching
  /// the arrayRange joining convention. Lowering emits this when present so a
  /// parameterized declaration stays parameterized; otherwise it emits the
  /// folded arrayRange inferred from a connecting interface port.
  std::string declaredArrayRange;
  const slang::syntax::ParameterValueAssignmentSyntax* parameters = nullptr;
  slang::SourceLocation location;
  /// Declaration CST. Lowering uses it for leading comment trivia; null for a
  /// declaration without a MetaHDL instance node.
  const slang::syntax::MetaHDLInstanceSyntax* syntax = nullptr;
  /// Data declaration the instance came from, for the brace-less
  /// `iface inst;` form. Lowering uses it to consume the original member;
  /// null for the MetaHDL instance form (`iface inst();`).
  const slang::syntax::DataDeclarationSyntax* declaration = nullptr;
};

/// Inference result of one constant generate-loop iteration (M2 A2).
///
/// Entries are emitted for every active iteration in source order: an outer
/// loop iteration first, then its nested iterations. Local names stay exactly
/// as written; @c subst maps them to their output identity. Nothing here is
/// emitted yet (A3 owns lowering).
struct InferredGenerate {
  /// Loop construct and branch scope this iteration belongs to.
  const GenerateNodeIR* node = nullptr;
  const GenerateScopeIR* scope = nullptr;
  /// Planned mode of @c node and total number of iterations it expands to.
  GeneratePlan::Mode mode = GeneratePlan::Mode::ConstLoop;
  size_t branch = 0;
  size_t iterationCount = 0;
  /// Zero-based iteration index and its genvar value.
  size_t iteration = 0;
  int64_t value = 0;
  /// Substitution chain of every enclosing loop, innermost last.
  GenerateSubst subst;
  /// Local declarations after local width inference, sorted by source name.
  std::vector<InferredSignal> signals;
  /// MetaHDL instances declared locally, in source order.
  std::vector<InferredInstance> instances;
  /// Checked local FSM blocks, in source order.
  std::vector<FsmInfo> fsms;
};

/// One indexed connection (`bus[i]`) recorded while interface instances are
/// resolved. Validation is deferred until every connection (including generate
/// loops) has been seen so the final array range is known.
struct InterfaceElementUse {
  slang::SourceLocation location;
  /// Connection expression spelling, used in out-of-bounds diagnostics.
  std::string expressionText;
  /// One entry per index selector; each entry holds every folded value the
  /// enclosing generate loop can produce, or nullopt when it could not be
  /// folded statically.
  std::vector<std::optional<std::vector<int64_t>>> indexValues;
};

/// Array dimension state of one declared interface instance while module
/// instances are resolved. An instance starts scalar unless its declaration
/// carries an explicit array dimension; an arrayed interface port can then
/// claim or validate a dimension.
struct InterfaceArrayState {
  size_t instanceIndex = 0;
  bool scalar = false;
  bool array = false;
  /// True when @c range came from the interface instance declaration itself.
  bool explicitArray = false;
  bool conflicted = false;
  std::string range;
  /// Indexed connections (`bus[i]`) that require this instance to be an array
  /// and to stay within its declared range. Checked after every connection
  /// (including generate loops) has been resolved, so source order cannot turn
  /// a valid array into a false scalar-use error and inferred shapes are known.
  std::vector<InterfaceElementUse> elementUses;
};

/// Records the array dimensions and element uses of interface instances
/// declared in one module body (M2 Task 5).
///
/// Explicit declaration dimensions seed the state. An arrayed interface port
/// then has to agree with them; a different range, a whole scalar connection
/// of an arrayed instance, or an arrayed port for an instance used as a scalar
/// is fatal. Repeating the same claim is allowed: a generate iteration infers
/// its instance connection once per construct, so the same module-level
/// interface instance can be claimed again with an identical dimension.
class InterfaceArrayRegistry {
public:
  explicit InterfaceArrayRegistry(std::vector<InferredInterfaceInstance>& instances) :
      instances_(&instances) {
    for (size_t i = 0; i < instances.size(); ++i) {
      InterfaceArrayState state;
      state.instanceIndex = i;
      if (!instances[i].arrayRange.empty()) {
        state.array = true;
        state.explicitArray = true;
        state.range = instances[i].arrayRange;
      }
      states_.try_emplace(instances[i].instanceName, std::move(state));
    }
  }

  InterfaceArrayRegistry(const InterfaceArrayRegistry&) = delete;
  InterfaceArrayRegistry& operator=(const InterfaceArrayRegistry&) = delete;

  /// Records a whole-instance connection: @a range empty means a scalar use;
  /// a value claims that array dimension.
  void record(std::string_view instanceName, const std::optional<std::string>& range,
              std::vector<Diagnostic>& diagnostics);
  /// Records an indexed connection (`bus[i]`), which requires @a instanceName
  /// to resolve to an array and keeps each selector within the declared range;
  /// validated after all connections are resolved.
  void recordElement(
      std::string_view instanceName, slang::SourceLocation location,
      std::string expressionText,
      std::vector<std::optional<std::vector<int64_t>>> indexValues);
  /// Reports element uses whose instance never became an array and indexes
  /// outside the final declared array range.
  void validate(std::vector<Diagnostic>& diagnostics) const;

private:
  std::vector<InferredInterfaceInstance>* instances_;
  std::map<std::string, InterfaceArrayState> states_;
};

/// One interface port inferred for the enclosing module from an interface
/// connection whose name is not a declared interface instance. The generated
/// module passes the child's interface type upward, exactly like an undeclared
/// net becomes an input/output port. A bare actual also propagates the child's
/// formal modport; a connection that selects a modport explicitly keeps the
/// inferred port unqualified so every connection can name its own selection.
struct InferredInterfacePortState {
  std::string type;
  std::string modport;
  std::string arrayRange;
  slang::SourceLocation location;
  /// True when an explicit port's unpacked dimension could not fold to a
  /// constant range; the declaration-level diagnostic was already reported.
  bool arrayUnknown = false;
  /// True when an explicit port's modport is not defined by its interface;
  /// the declaration-level diagnostic was already reported.
  bool modportInvalid = false;
  /// True when an explicit modport actual selection forced this inferred port
  /// to stay unqualified (no modport), so a later bare actual may connect a
  /// child with a formal modport without re-adding a port modport.
  bool modportUnqualified = false;
};

/// Target of an interface connection actual: a base identifier naming a
/// scalar interface reference or an array element selection (`bus[i]`), plus
/// an optional single trailing modport selection (`t.sendmode`,
/// `bus[i].slave_mp`). Concatenations, deeper member chains, literals and
/// part-selects are not interface actuals.
struct InterfaceActual {
  std::string name;
  bool element = false;
  std::vector<const slang::syntax::SelectorSyntax*> selectors;
  /// Syntactic member candidate after the base (`t.sendmode`). Empty when
  /// absent. Validity as a modport is checked against the interface
  /// definition during connection resolution.
  std::string modport;
};

/// Parses an interface connection actual, extracting its base name, array
/// selectors and optional trailing modport candidate. Shared with generate
/// inference so a generate-local interface instance connected as
/// `.port(t.modport)` is recognized instead of inferring an unrelated
/// enclosure port.
std::optional<InterfaceActual> interfaceActual(
    const slang::syntax::ExpressionSyntax& expr);

/// True when @a interface defines a modport named @a modport.
bool interfaceHasModport(const mhdlc::IbInterfaceInfo& interface,
                         std::string_view modport);

/// Resolves the interface connections of one module instance and tags the
/// validated ones with @c isInterface / the instance name.
///
/// A connection name that is not a declared interface instance infers an
/// interface port of the enclosing module (recorded in @a inferredPorts), so
/// the interface is propagated upward instead of failing. A name the module
/// already declares as an interface port (@a explicitInterfacePorts) keeps
/// that port and is validated against the child type, modport and dimension. A
/// name the module declares as a data signal or parameter cannot become an
/// interface port.
///
/// Arrayed interface ports are validated exactly like scalar ones and then
/// claim an array range on the interface instance or the inferred port,
/// derived from the module port's unpacked dimensions after substituting
/// @a params. Every simple range is folded independently and the run is kept
/// in source order. A dimension that does not fold to constants, or that the
/// IB parser could not reduce to simple ranges, is fatal
/// (`mhdl::infer.interface-array-unresolved`).
/// Possible constant values of one interface-array index selector across the
/// enclosing generate-loop iterations. Returns nullopt when the selector
/// cannot be folded statically.
using InterfaceIndexEvaluator = std::function<std::optional<std::vector<int64_t>>(
    const slang::syntax::SelectorSyntax& selector)>;

/// Evaluates @a expr as a constant integer, preferring bindings from @a params
/// and falling back to @a scope's width lookup. Returns nullopt when the
/// expression is symbolic or unsupported.
std::optional<int64_t> evaluateInterfaceIndexConstant(
    const slang::syntax::ExpressionSyntax& expr, const Scope& scope,
    const ParamEnv& params);

void resolveInterfaceConnections(
    const mhdlc::ModuleInterface& moduleInterface,
    std::vector<InstanceConnection>& connections,
    const std::map<std::string, std::string>& interfaceInstanceTypes,
    const std::map<std::string, InferredInterfacePortState>& explicitInterfacePorts,
    const ParamEnv& params, InterfaceArrayRegistry& arrays, const Scope& scope,
    std::map<std::string, InferredInterfacePortState>& inferredPorts,
    const mhdlc::ModuleDB& db, std::vector<Diagnostic>& diagnostics,
    const InterfaceIndexEvaluator* indexEvaluator = nullptr);

/// Ownership of one generate iteration's inference environment.
///
/// The module width fixed point evaluates right-hand sides of generated
/// assignments in the iteration scope, so the scope, its width lookup and the
/// tables the lookup points at must outlive the iteration itself. inferModule
/// owns these until the fixed point finishes and then clears the lookups.
struct GenerateIterationScope {
  std::unique_ptr<Scope> scope;
  std::unique_ptr<Scope::WidthLookup> lookup;
  /// Inferred width of every local declaration (source name).
  std::map<std::string, WidthExpr> widths;
  /// Names whose width comes from an explicit declaration; assignments must
  /// match instead of widening them.
  std::set<std::string> explicitWidths;
  /// Constant values visible as parameters in this iteration (genvar and local
  /// parameters).
  std::map<std::string, WidthExpr> paramValues;
  /// Concrete iteration environments of this generate scope (genvar and local
  /// parameters bound per iteration), used to fold genvar width expressions.
  std::vector<ParamEnv> genvarEnvs;
};

/// Everything the generate inference needs from the module pipeline.
struct GenerateInferenceContext {
  /// The module IR under inference. Inference annotates planned constant loops
  /// (`GenerateNodeIR::planned`) in place.
  ModuleIR& module;
  const ParamEnv& params;
  /// Folded values of module parameters/localparams, used only for static
  /// interface-array index bounds checks. Emitted widths keep @c params
  /// symbolic.
  const ParamEnv& constantParams;
  const ModuleDB& db;
  /// Module-level interface instance names and their interface types. A
  /// generated interface connection may target one of these; declaring an
  /// interface instance inside an active construct stays unsupported.
  const std::map<std::string, std::string>& interfaceInstanceTypes;
  /// Module-level explicit interface ports declared in the source. A generated
  /// connection may pass one through to a child instance.
  const std::map<std::string, InferredInterfacePortState>& explicitInterfacePorts;
  /// Claims on declared interface instances, shared with the module-level
  /// resolution so repeated identical claims are tolerated.
  InterfaceArrayRegistry& interfaceArrays;
  /// Module scope, used by the "name is already a signal" interface-port check.
  /// A generate iteration's own scope must not make an interface port out of a
  /// block-local net.
  const Scope& moduleScope;
  /// Enclosure interface ports inferred so far, shared with inferModule so a
  /// generated connection is materialized exactly once.
  std::map<std::string, InferredInterfacePortState>& inferredInterfacePorts;
  /// Interface references visible to a generated body walk, shared with
  /// inferModule. Iterations add their newly inferred enclosure ports before
  /// walking, so a module-level instance or inferred port stays visible inside
  /// a generate construct.
  InterfaceAccessContext& interfaceAccess;
  /// Type states of promoted generate connection nets, shared with inferModule
  /// so the materialized port keeps the child's typedef and package import.
  std::map<std::string, TypeState>& promotedTypes;
  NetGraph& graph;
  std::vector<WidthConstraint>& constraints;
  const AssignmentCallback* onAssignment = nullptr;
  const SelectChainCallback* onSelectChain = nullptr;
  const InitializerCallback* onInitializer = nullptr;
  std::vector<std::unique_ptr<GenerateIterationScope>>& scopes;
  /// Every local name introduced by any generate iteration, in source spelling.
  /// Outer-net merging skips these: they belong to a block scope, not to the
  /// module, even when a sibling/outer iteration's graph mentions them.
  std::set<std::string>& generatedNames;
  /// Driver sites of generated procedural blocks; merged into the module's
  /// wire/reg classification.
  std::vector<const void*>& proceduralSites;
  std::vector<Diagnostic>& diagnostics;
  /// Module-level constant-call evaluator forwarded to instance parameter and
  /// port range folding inside generate scopes.
  ConstantCallEvaluator constantCallEvaluator;
  /// Optional source manager used to append `(<line>:<column>)` to
  /// `mhdl::infer.unknown-port` messages resolved inside generate scopes.
  const slang::SourceManager* sourceManager = nullptr;
  /// Product of the iteration counts of every enclosing constant loop. A
  /// driver inside such a loop reaches an outer net once per iteration, just
  /// like the equivalent unrolled copies would.
  size_t loopRepeats = 1;
  /// True while every enclosing loop has a constant iteration count. A
  /// symbolic bound leaves the repetition count open, so repeated-driver
  /// linting stays silent instead of guessing.
  bool loopRepeatsExact = true;
  /// Synthetic driver-site identities that let the direction lint count one
  /// repeated driver per loop iteration.
  std::vector<std::unique_ptr<char>> repeatDriverSites;

  const void* makeRepeatDriverSite() {
    repeatDriverSites.push_back(std::make_unique<char>(0));
    return repeatDriverSites.back().get();
  }
};

/// Infers the active constant `for` generate loops of @a ir.
///
/// Implemented in generate.cpp (see the M2-D plan, task A2). Pure-SV
/// constructs are skipped, so the historical pass-through output/net graph is
/// unchanged. Outer-net edges and width constraints are merged into
/// @c context.graph / @c context.constraints; local names never reach the
/// module IR. Planned loops are annotated in place for lowering.
std::vector<InferredGenerate> inferGenerateLoops(
    ModuleIR& ir, GenerateInferenceContext& context);

/// Statistics about the slang type oracle (Phase B) round trips.
struct InferenceStats {
  /// Total number of Phase A fixed-point rounds run (all invocations).
  int phaseARounds = 0;
  /// Number of oracle queries issued (at most 8).
  int oracleRounds = 0;
  /// True when the oracle produced widths for at least one query.
  bool usedOracle = false;
  /// True when the oracle reported a parse/elaboration failure.
  bool oracleFailed = false;
};

/// Result of inferring one MetaHDL module.
struct InferredModule {
  /// Interface of the module after inference. Ports and parameters are sorted
  /// by name (ports) / declaration order (parameters).
  mhdlc::ModuleInterface iface;
  /// Every module-level signal, sorted by name.
  std::vector<InferredSignal> signals;
  /// Ports only, sorted by name.
  std::vector<InferredPort> ports;
  /// Packages that typed ports/signals depend on, sorted and deduplicated.
  /// Lowering emits one `import <package>::*;` per entry (Task 3).
  std::vector<std::string> packageImports;
  /// Instances in source order with their expanded connections (Task 30).
  /// Interface instances are stored separately in @c interfaceInstances and
  /// never appear here.
  std::vector<InferredInstance> instances;
  /// Interface instances declared in the source, in source order (Task 4).
  std::vector<InferredInterfaceInstance> interfaceInstances;
  /// Interface instances flattened out of a bare generate region, in source
  /// order. The region prints them verbatim, so they are not emitted at module
  /// scope; recorded separately so Verilog-2001 lowering can reject them.
  std::vector<InferredInterfaceInstance> verbatimInterfaceInstances;
  /// Checked FSM blocks, in source order.
  std::vector<FsmInfo> fsms;
  /// Constant generate-loop iterations, in source order (M2 A2). Lowering
  /// synthesizes every `GenerateNodeIR::planned` loop from these results at the
  /// original member slot (M2 A3); the local names stay as written and
  /// @c generateSubst maps them to their output identity.
  std::vector<InferredGenerate> generates;
  /// Structured diagnostics, sorted by source location. Inference never throws
  /// for user errors; callers decide how to report them.
  std::vector<Diagnostic> diagnostics;
  /// The module IR the result was built from (moved out of the pipeline).
  ModuleIR ir;
  /// True when `metahdl + portchk;` was in effect.
  bool portCheck = false;
  /// Type-oracle usage information.
  InferenceStats stats;

  const InferredSignal* findSignal(std::string_view name) const;
  const InferredPort* findPort(std::string_view name) const;
};

/// Inference lints at the API level. The compiler enables width-mismatch
/// reporting by default; callers that want a quiet analysis leave it off.
struct InferOptions {
  /// Report assignments whose right-hand side is wider than the left-hand
  /// side, which silently truncates the value. The legacy whole-net
  /// `width-conflict` warning stays unconditional; this option additionally
  /// covers select-derived widths and narrower selected slices.
  bool warnWidthMismatch = false;
};

/// Runs the inference engine over an implicit MetaHDL module body.
///
/// This is the W3 entry point consumed by W4 lowering. ModuleDB is queried for
/// instantiated module interfaces; missing modules produce a warning and are
/// treated as opaque.
InferredModule inferModule(const slang::syntax::MetaHDLModuleSyntax& unit,
                           const std::string& moduleName, const mhdlc::ModuleDB& db,
                           const PackageConstants* externalPackages = nullptr,
                           const InferOptions& options = {},
                           const PackageDeclarations* externalPackageDeclarations = nullptr,
                           const mhdlc::PackageTypes* externalPackageTypes = nullptr,
                           const std::vector<std::string>* externalGlobalDeclarations =
                               nullptr,
                           const slang::SourceManager* sourceManager = nullptr);

} // namespace mhdlc::infer
