#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mhdlc {

enum class PortDir { Input, Output, Inout, Interface, NonPort };

struct PortInfo {
  std::string name;
  PortDir dir = PortDir::Input;
  std::string typeText;  // 类型原文；空表示逻辑网
  std::string widthExpr; // 原文宽度表达式，不含 []；空表示 1bit
  /// True when the declared type is named/struct/union/enum/keyword, or when
  /// its packed dimensions cannot all be reduced to simple ranges. M1 cannot
  /// determine such a port's width, so instance connections must not constrain
  /// the connected net (C2).
  bool widthUnknown = false;
  std::string modport;   // interface 端口使用
};

struct ParamInfo {
  std::string name;
  std::string defaultExpr;
};

struct ModuleInterface {
  std::string name;
  std::string sourcePath;
  std::vector<PortInfo> ports;
  std::vector<ParamInfo> params;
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
  /// Throws UsageError for ambiguous module files and std::runtime_error for
  /// parse errors.
  const ModuleInterface* find(std::string_view name);

  void add(ModuleInterface iface);

  /// Number of interfaces parsed from source so far (cache misses only).
  size_t parseCount() const { return parseCount_; }

private:
  class InputResolver& resolver_;
  std::vector<std::string> includePaths_;
  std::vector<std::string> defines_;
  std::unordered_map<std::string, ModuleInterface> cache_;
  std::unordered_set<std::string> notFound_;
  size_t parseCount_ = 0;
};

} // namespace mhdlc
