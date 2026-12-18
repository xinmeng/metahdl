#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mhdlc {

enum class PortDir { Input, Output, Inout, Interface, NonPort };

/// Kind of a typedef resolved from an IP compilation unit.
enum class IbTypeKind { Unknown, Integer, Struct, Union, Enum, Named };

/// One member of a packed struct/union typedef.
///
/// The layout is recorded so inference can answer `bus.field` without
/// re-parsing the IP source. A named member type keeps its typedef name and
/// package and also carries the resolved nested layout; an inline nested
/// struct/union member carries its own @c members recursively. Duplicated
/// type definitions are still compared by the complete layout, so different
/// member shapes never merge silently.
struct IbTypeMemberInfo {
  std::string name;
  /// Packed range text without brackets, e.g. "3:0"; empty for a scalar or
  /// when the original declaration had no explicit range.
  std::string widthExpr;
  /// Packed bit width of the member, 0 when @c widthUnknown is set.
  int64_t width = 0;
  bool widthUnknown = true;
  /// Named typedef member type; empty for integer keyword and inline types.
  std::string typeName;
  std::string typePackage;
  IbTypeKind typeKind = IbTypeKind::Unknown;
  /// Layout of an inline nested struct/union member type (empty otherwise).
  std::vector<IbTypeMemberInfo> members;
  /// True when the member type is an unpacked struct/union (or an alias of
  /// one). The width uses the packed rules, but the member has no packed
  /// layout, so packed-style selects and whole assignments stay rejected.
  bool unpacked = false;
  /// Canonical identity of the member's type: a non-alias typedef is its own
  /// identity, an alias resolves to its ultimate base, and an inline record
  /// uses an identity relative to its owning type (`outer.field`). Empty when
  /// the member is a plain packed vector (not a named/inline record type).
  std::string canonicalName;
  std::string canonicalPackage;

  bool operator==(const IbTypeMemberInfo&) const = default;
};

struct IbTypeInfo {
  std::string name;      // typedef name
  std::string package;   // owning package, empty for module-local types
  std::string widthExpr; // packed range text, e.g. "32:0"; empty if unknown
  bool widthUnknown = true;
  IbTypeKind kind = IbTypeKind::Unknown;
  /// Packed bit width; 0 when unknown.
  int64_t width = 0;
  /// Base type width of an enum typedef; 0 for every other kind.
  int64_t baseWidth = 0;
  /// Packed struct/union member layout in source order.
  std::vector<IbTypeMemberInfo> members;
  /// True when the typedef is an unpacked struct/union (or an alias of one).
  /// Widths follow the packed rules; packed layout assumptions stay rejected.
  bool unpacked = false;
  /// Canonical type identity: a non-alias typedef is its own identity, an
  /// alias resolves to its ultimate base typedef's identity. Source spelling
  /// stays in @c name / @c package for emission and diagnostics.
  std::string canonicalName;
  std::string canonicalPackage;
  /// True when this type was declared with packed dimensions/selectors on an
  /// unpacked struct/union (invalid SystemVerilog; consumers fail closed).
  bool packedSelectorsOnUnpacked = false;
};

/// Package-scoped typedef metadata from one MetaHDL compilation unit, keyed by
/// package name then typedef name. Types stay package-keyed so callers decide
/// whether an import makes them visible; they are never merged into the global
/// unqualified ModuleDB table.
using PackageTypes =
    std::map<std::string, std::map<std::string, IbTypeInfo>>;

struct ParamInfo {
  std::string name;
  std::string defaultExpr;
};

/// One interface signal visible to a member access (`bus.req`).
///
/// Only the packed shape is recorded: inference needs it as width evidence for
/// an interface member expression, while existence and direction checks come
/// from the interface definition and its modports.
struct IbInterfaceSignal {
  std::string name;
  /// Packed range text without brackets, e.g. "7:0"; empty for a scalar.
  std::string widthExpr;
  /// Packed bit width; 0 when @c widthUnknown is set.
  int64_t width = 0;
  /// True when the packed width cannot be reduced (parameterized or complex
  /// type). Such a member is still a known signal for existence checks.
  bool widthUnknown = true;
  /// Type metadata for a named or inline struct/union/enum signal: inference
  /// validates unpacked-type restrictions and warns once on the underlying
  /// unpacked type.
  bool isTyped = false;
  std::string typeName;
  std::string typePackage;
  IbTypeKind typeKind = IbTypeKind::Unknown;
  bool unpacked = false;
  std::string canonicalName;
  std::string canonicalPackage;
  /// Member layout of a named/inline struct/union signal.
  std::vector<IbTypeMemberInfo> members;
  bool packedSelectorsOnUnpacked = false;

  bool operator==(const IbInterfaceSignal&) const = default;
};

/// One signal listed by an interface modport.
struct IbModportPortInfo {
  std::string name;
  PortDir dir = PortDir::Input;

  bool operator==(const IbModportPortInfo&) const = default;
};

struct IbModportInfo {
  std::string name;
  /// Simple (`input req`) and explicit (`input .a(b)`) modport ports. Clocking
  /// and import/export subroutine entries are not recorded.
  std::vector<IbModportPortInfo> ports;

  bool operator==(const IbModportInfo&) const = default;
};

struct IbInterfaceInfo {
  std::string name;
  std::vector<ParamInfo> params;
  std::vector<IbModportInfo> modports;
  /// Declared interface signals in source order. An empty table means the
  /// parser could not model the interface body (e.g. an unsupported construct),
  /// so member-access validation must stay conservative and skip it.
  std::vector<IbInterfaceSignal> signals;
  std::string sourcePath;
};

struct PortInfo {
  std::string name;
  PortDir dir = PortDir::Input;
  std::string typeText;  // 类型原文；空表示逻辑网
  /// 原文宽度表达式，不含最外层 []；空表示 1bit。多维 packed 端口把各维
  /// 用 `][` 连接（如 `3:0][7:0`），发射时外层再补一对 []。
  std::string widthExpr;
  /// True when the declared type is named/struct/union/enum/keyword, or when
  /// its packed dimensions cannot all be reduced to simple ranges. M1 cannot
  /// determine such a port's width, so instance connections must not constrain
  /// the connected net (C2).
  bool widthUnknown = false;
  std::string modport;   // interface 端口使用

  /// True for a named or inline struct/union/enum port type.
  bool isTyped = false;
  std::string typeName;    // typedef name; empty for inline types
  std::string typePackage; // package owning typeName
  IbTypeKind typeKind = IbTypeKind::Unknown;
  /// True when a typed port's type is an unpacked struct/union (or an alias).
  bool typeUnpacked = false;
  /// Canonical identity of a typed port's type (alias chains resolved, inline
  /// records carry a unique identity).
  std::string typeCanonicalName;
  std::string typeCanonicalPackage;
  /// Member layout of a named/inline struct/union port type.
  std::vector<IbTypeMemberInfo> members;
  /// True when the port declaration applied packed dimensions/selectors to an
  /// unpacked struct/union type (invalid SystemVerilog; fail closed).
  bool packedSelectorsOnUnpacked = false;
  /// True when the port declaration provides a default actual value
  /// (`input logic [7:0] b = 8'hA5`).
  bool hasDefaultValue = false;
  /// Unpacked/declarator range inner text after the port name, without the
  /// outer brackets: `P_TLPEL_COUNT_PER_Q-1:0`, `N:0`. Multiple simple
  /// dimensions are joined by `][` (`3:0][7:0`), the same convention as
  /// widthExpr; emission wraps the whole run in one bracket pair. Used by
  /// interface ports (interface-instance array shape) and data ports (port
  /// array shape). Empty when there is none.
  std::string arrayDimExpr;
  /// True when the unpacked dimensions are unsupported (unsized/dynamic,
  /// associative, queue, or a non-simple selector): no text is recorded and
  /// consumers must not invent a shape.
  bool arrayDimUnknown = false;
};

struct ModuleInterface {
  std::string name;
  std::string sourcePath;
  std::vector<PortInfo> ports;
  std::vector<ParamInfo> params;
  std::vector<IbTypeInfo> types;
  std::vector<IbInterfaceInfo> interfaces;

  /// Returns nullptr when @a name is absent or defined more than once with
  /// different (package, widthExpr) pairs.
  const IbTypeInfo* findType(std::string_view name) const;
  /// Package-scoped lookup; @a package must be non-empty for a qualified match.
  const IbTypeInfo* findType(std::string_view name, std::string_view package) const;
  /// Returns nullptr when @a name is absent or defined more than once.
  const IbInterfaceInfo* findInterface(std::string_view name) const;
};

/// Lazily loads module interfaces through an InputResolver.
class ModuleDB {
public:
  /// @a includePaths and @a defines are forwarded to the IP parser so sources
  /// with `include / `ifdef dependencies parse like the located file itself.
  explicit ModuleDB(class InputResolver& resolver,
                    std::vector<std::string> includePaths = {},
                    std::vector<std::string> defines = {});

  /// Returns the interface for @a name, parsing its source file on first use.
  /// Returns nullptr when no source file can be located, or when the located
  /// file is MetaHDL (only SystemVerilog IP files are loaded in M0).
  /// An interface-only source (the located file has no module, only an
  /// interface of that name) registers its interface definitions and returns
  /// nullptr, so callers can classify the name as an interface instance.
  /// Throws UsageError for ambiguous module files and std::runtime_error for
  /// parse errors or a located file that declares neither.
  const ModuleInterface* find(std::string_view name);

  void add(ModuleInterface iface);

  /// Returns the module interface already registered under @a name by add()
  /// or a previous find(), or nullptr. Never parses a source file.
  const ModuleInterface* findLoaded(std::string_view name) const;

  /// Merges standalone interface definitions (from a source with no module)
  /// into the global interface table. Identical duplicates dedupe; conflicting
  /// definitions make findInterface return nullptr, matching the metadata
  /// merged from module interfaces. No module entry is created.
  void addInterfaces(const std::vector<IbInterfaceInfo>& interfaces);

  /// Records package names parsed from SystemVerilog sources.
  void addPackages(const std::vector<std::string>& packages);

  /// Merges package-scoped typedefs parsed from a source that may contain no
  /// module (a package-only SystemVerilog file). Conflicting definitions make
  /// the type ambiguous, matching metadata merged from module interfaces.
  void addTypes(const std::vector<IbTypeInfo>& types);

  /// True when @a package was parsed from a loaded SystemVerilog source.
  bool hasPackage(std::string_view package) const;

  /// Looks up typedef / interface metadata merged from every module whose
  /// interface was parsed or added so far.
  const IbTypeInfo* findType(std::string_view name) const;
  /// Qualified lookup for `pkg::name` declarations.
  const IbTypeInfo* findType(std::string_view name, std::string_view package) const;
  /// Returns the registered interface @a name. On a miss, tries to locate and
  /// parse <name>.svh/.vh under the indexed -mb/-ib roots (tolerating parse
  /// failures and ambiguous headers as a missing definition) and registers
  /// the interfaces, packages and package types it contains.
  const IbInterfaceInfo* findInterface(std::string_view name) const;

  /// Number of source files parsed or attempted so far (module loads and
  /// header lookups, including headers whose standalone parse failed).
  size_t parseCount() const { return parseCount_; }

private:
  void mergeMetadata(const ModuleInterface& iface);
  void mergeType(const IbTypeInfo& type);
  void mergeInterface(const IbInterfaceInfo& ifaceDef);
  const IbInterfaceInfo* loadInterfaceHeader(std::string_view name);

  class InputResolver& resolver_;
  std::vector<std::string> includePaths_;
  std::vector<std::string> defines_;
  std::unordered_map<std::string, ModuleInterface> cache_;
  std::unordered_set<std::string> notFound_;
  std::unordered_map<std::string, IbTypeInfo> types_;
  std::unordered_map<std::string, IbTypeInfo> qualifiedTypes_;
  std::unordered_set<std::string> ambiguousTypes_;
  std::unordered_set<std::string> ambiguousQualifiedTypes_;
  std::unordered_map<std::string, IbInterfaceInfo> interfaces_;
  std::unordered_set<std::string> ambiguousInterfaces_;
  std::unordered_set<std::string> attemptedInterfaceHeaders_;
  std::unordered_set<std::string> packages_;
  size_t parseCount_ = 0;
};

} // namespace mhdlc
