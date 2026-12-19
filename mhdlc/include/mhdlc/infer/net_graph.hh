#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/infer/diagnostics.hh"
#include "mhdlc/infer/ir.hh"
#include "mhdlc/module_db.hh"
#include "slang/syntax/AllSyntax.h"
#include "slang/text/SourceLocation.h"

namespace slang {
class SourceManager;
} // namespace slang

namespace mhdlc::infer {

/// How an instance port connection was written in the MetaHDL source.
enum class ConnectionKind {
  /// Implicit same-name default seeded for a port omitted from the list, or a
  /// rule-derived connection.
  Default,
  /// Explicit named connection `.port(expr)` / `.port()` or the dotless form
  /// (also the legacy bare `port;` item).
  ExplicitNamed,
  /// Implicit named connection `.port` without parentheses.
  ImplicitNamed,
  /// Ordered connection mapped to a port by module port order.
  Ordered,
  /// Connection expanded from wildcard `.*`.
  Wildcard,
};

/// One port connection of a resolved instance.
///
/// MetaHDL connection rules (`x_ +`, `+ _22`, `"s/o/out/g"`), explicit named
/// connections, ordered connections, implicit named connections, wildcard
/// connections and the implicit same-name defaults are all resolved into this
/// shape before net-graph and width work.
struct InstanceConnection {
  std::string portName;
  mhdlc::PortDir direction = mhdlc::PortDir::Input;
  /// Explicit connection expression, if the item was `.port(expr)`.
  const slang::syntax::ExpressionSyntax* expr = nullptr;
  /// Base net the port connects to. Empty when the port is unconnected, the
  /// connection is a literal/non-lvalue, or the port is an interface port.
  std::string netName;
  /// Modport selected by an interface connection actual (`t.sendmode`).
  /// Empty when no modport was written. Lowering appends `.modport` after the
  /// mapped instance name when @c expr is null; array-element actuals keep the
  /// complete source expression in @c expr (which already contains the
  /// selected modport).
  std::string modport;
  /// Replaced literal text when a numeric connection-rule replacement turned
  /// the port into a constant (legacy mhdlc prints, e.g., `.port(1'b0)`).
  /// Empty when the connection is a net. Mutually exclusive with @c netName.
  std::string constantText;
  /// True when the connection is a plain net (default, rule-derived or a bare
  /// identifier): instance port widths are propagated to it.
  bool plainNet = false;
  /// True when an explicit connection selects a fixed range, e.g.
  /// `.o1(x2_o1[10:0])`. Such nets keep their declared width instead of the
  /// parameterized port width (manual modd example).
  bool explicitSlice = false;
  /// True when the connection is a validated interface instance (M2 Task 4).
  /// @c netName then holds the interface instance name and the connection is
  /// never a net-graph participant.
  bool isInterface = false;
  bool unconnected = false;
  /// How the connection was spelled/resolved.
  ConnectionKind kind = ConnectionKind::Default;
  /// True when the connection was produced by wildcard `.*` expansion.
  bool fromWildcard = false;
  /// True when the connection is empty and relies on the child port's
  /// declaration default value (e.g. `.*` with no matching declaration).
  bool usesDefault = false;
  slang::SourceLocation location;
};

/// A MetaHDL instance resolved against ModuleDB.
struct ResolvedInstance {
  const InstanceIR* instance = nullptr;
  const mhdlc::ModuleInterface* interface = nullptr;
  std::vector<InstanceConnection> connections;
};

/// Type state of one module-level net after unification.
///
/// A net is typed when an explicit typed declaration or a typed instance port
/// constrains it. @c typeText is the source spelling lowering prints; it is
/// the type name for named types and the normalized inline type text
/// otherwise.
struct TypeState {
  bool isTyped = false;
  std::string typeName;
  std::string typePackage;
  std::string typeText;
  IbTypeKind typeKind = IbTypeKind::Unknown;
  /// True when the type is an unpacked struct/union (or an alias).
  bool unpacked = false;
  /// Canonical identity (alias chains resolved, inline records identified).
  std::string canonicalName;
  std::string canonicalPackage;
  /// Member layout of a named/inline struct/union port type.
  std::vector<IbTypeMemberInfo> members;
};

/// Result of typing instance connections and typed declarations.
struct TypeResult {
  /// Typed state for every net that a typed declaration or typed port
  /// constrained.
  std::map<std::string, TypeState> types;
  std::vector<Diagnostic> diagnostics;
};

/// True when two type states agree on every field.
///
/// Generate iterations that promote the same connection net must agree: one
/// enclosure port backs all of them. A differing state is reported instead of
/// silently keeping the first one.
inline bool identicalTypeState(const TypeState& lhs, const TypeState& rhs) {
  return lhs.isTyped == rhs.isTyped && lhs.typeName == rhs.typeName &&
         lhs.typePackage == rhs.typePackage && lhs.typeText == rhs.typeText &&
         lhs.typeKind == rhs.typeKind && lhs.unpacked == rhs.unpacked &&
         lhs.canonicalName == rhs.canonicalName &&
         lhs.canonicalPackage == rhs.canonicalPackage;
}

/// Resolves every instance connection rule of @a ir into concrete net names.
/// Emits `mhdl::infer.unknown-module` warnings for modules missing from the
/// database and `mhdl::infer.unknown-port` errors for bad explicit ports.
/// When @a sourceManager is provided, the `unknown-port` message ends with the
/// port name's `(<line>:<column>)`.
std::vector<ResolvedInstance> resolveInstances(const ModuleIR& ir, const mhdlc::ModuleDB& db,
                                               std::vector<Diagnostic>& diagnostics,
                                               const slang::SourceManager* sourceManager = nullptr);

/// Cumulative connection-rule work of this process.
///
/// Used by the performance test (and `MHDLC_CONNECTION_RULE_STATS=1`) to make
/// the rule-processing shape observable without changing normal output:
/// `regexCompiles` must grow with the number of rules, never with
/// rules x connections.
struct ConnectionRuleStats {
  /// Rule declarations applied (regex and prefix/suffix rules).
  size_t rules = 0;
  /// Successful regex compilations. One per regex rule, not per connection.
  size_t regexCompiles = 0;
  /// Rule x eligible-connection applications.
  size_t applications = 0;
};

ConnectionRuleStats connectionRuleStats();
void resetConnectionRuleStats();

/// Unifies the types of typed instance ports and explicit declarations.
///
/// An undeclared net adopts the type of the typed port it connects to; a net
/// with an explicit declaration must be declared with the same type. A typed
/// port only accepts a simple identifier connection (no concatenation,
/// part-select or constant). Every conflict is reported as
/// `mhdl::infer.type-mismatch`; nothing is inferred for interface ports.
TypeResult inferNetTypes(const std::vector<DeclIR>& decls,
                         const std::vector<ResolvedInstance>& instances,
                         const std::vector<DeclIR>* outerDecls = nullptr);

/// Closed inclusive bit-index interval, stored as [msb, lsb] with
/// @c msb greater than or equal to @c lsb.
struct BitInterval {
  int64_t msb = 0;
  int64_t lsb = 0;
};

/// Directed source/sink graph over module-level signals.
///
/// Sources: continuous assignment LHS, procedural writes, ff/fsm outputs and
/// instance output/inout ports.
/// Sinks: expression reads, conditions, sensitivity lists and instance
/// input/inout ports.
class NetGraph {
public:
  struct Node {
    std::vector<slang::SourceLocation> drivers;
    std::vector<slang::SourceLocation> sinks;
    /// Identity of the code block that produced each driver. Used to avoid
    /// reporting if/else branches of one always block as multiple drivers.
    std::vector<const void*> driverSites;
    /// Closed bit intervals driven by each @c drivers entry, at the same
    /// index. An empty interval set means the whole net and overlaps every
    /// other driver.
    std::vector<std::vector<BitInterval>> driverBits;
  };

  /// @param site identity of the driving code block (optional).
  /// @param bits closed bit intervals driven on the net; empty means whole net.
  void addDriver(std::string_view name, slang::SourceLocation location,
                 const void* site = nullptr,
                 std::vector<BitInterval> bits = {});
  void addSink(std::string_view name, slang::SourceLocation location);

  const Node* find(std::string_view name) const;
  const std::map<std::string, Node>& nodes() const { return nodes_; }

  struct DirectionResult {
    /// Direction for every declared or inferred signal, sorted by name.
    std::map<std::string, mhdlc::PortDir> directions;
    std::vector<Diagnostic> diagnostics;
  };

  /// Infers port directions and lint findings.
  ///
  /// Rules (spec 5.2): no source + sink -> input; source + no sink -> output;
  /// both -> internal net; neither -> error; explicit input/output/nonport
  /// overrides inference. When @a portCheck is set, explicit ports are
  /// compared with inferred usage (conflicts and new/missing ports error).
  DirectionResult inferDirections(const std::vector<DeclIR>& decls,
                                  bool portCheck = false) const;

private:
  std::map<std::string, Node> nodes_;
};

/// Interface references visible to one body walk (module body or generate
/// iteration).
///
/// `bus.req` names an interface member, not a data net, when `bus` is declared
/// as an interface instance or inferred as an enclosure interface port. The
/// walker validates the member against the interface definition (and the
/// modport of an inferred port) and keeps the base name out of the graph.
struct InterfaceAccessContext {
  /// Module database used to resolve interface definitions; never null when
  /// any reference is recorded.
  const mhdlc::ModuleDB* db = nullptr;
  /// Every visible reference by base name.
  std::map<std::string, InterfaceReference> references;
  /// Receives the member-access diagnostics. Null suppresses them (used by
  /// walks that only measure widths).
  std::vector<Diagnostic>* diagnostics = nullptr;
  /// Canonical keys of unpacked interface signal types already warned about,
  /// shared across every walk (module body and generate iterations).
  mutable std::set<std::string> warnedUnpackedSignals;

  bool empty() const { return references.empty(); }
  const InterfaceReference* find(std::string_view name) const;
  /// Records a declared interface instance; its accesses are hierarchical and
  /// are never restricted by a modport (SV 25.10).
  void addInstance(std::string_view name, std::string_view interfaceType);
  /// Records an inferred enclosure interface port with its modport.
  void addPort(std::string_view name, std::string_view interfaceType,
               std::string_view modport);
  /// Interface definition of @a interfaceType, forcing the ModuleDB lazy load
  /// once. Null when unknown or ambiguous.
  const IbInterfaceInfo* definition(std::string_view interfaceType) const;
};

/// Operator form of one assignment discovered by the body walker.
enum class AssignmentKind {
  Blocking,
  Nonblocking,
  /// Compound operator (`+=`, `&=`, `<<=`, ...): an update, never a whole copy.
  Compound,
  /// Increment/decrement: an update, never a whole copy.
  Increment,
};

/// Callback invoked for every assignment discovered by the body walker.
/// Used by width inference; the scope is the lexical scope of the assignment.
using AssignmentCallback =
    std::function<void(const slang::syntax::ExpressionSyntax& lhs,
                       const slang::syntax::ExpressionSyntax& rhs, const Scope& scope,
                       AssignmentKind kind)>;

/// Callback invoked for every element/part-select expression with its lexical
/// scope. Used to infer the packed shape of undeclared select bases (MDA).
using SelectChainCallback =
    std::function<void(const slang::syntax::ExpressionSyntax& expr, const Scope& scope)>;

/// Callback invoked for a declaration initializer with its declared type and
/// live lexical scope. Used to validate unpacked-type initializers (which a
/// plain assignment walk never sees).
using InitializerCallback = std::function<void(
    const slang::syntax::DataTypeSyntax* type, size_t unpackedDims,
    std::string_view name, const slang::syntax::ExpressionSyntax& initializer,
    const Scope& scope, slang::SourceLocation location)>;

/// Walks @a ir and populates @a graph with sources and sinks.
/// When @a onAssignment is provided it is invoked for every blocking,
/// nonblocking and compound assignment (including ff item targets) with the
/// operator form.
/// When @a onSelectChain is provided it is invoked for every element/part
/// select expression (including the inner links of a chain).
/// When @a onInitializer is provided it is invoked for every declaration
/// initializer expression.
/// When @a interfaces is provided, member accesses on a recorded interface
/// reference are validated and never enter @a graph.
void collectNetGraph(const ModuleIR& ir, const std::vector<ResolvedInstance>& instances,
                     NetGraph& graph, const AssignmentCallback* onAssignment = nullptr,
                     const SelectChainCallback* onSelectChain = nullptr,
                     const InterfaceAccessContext* interfaces = nullptr,
                     const InitializerCallback* onInitializer = nullptr);

} // namespace mhdlc::infer
