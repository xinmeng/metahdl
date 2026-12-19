#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "mhdlc/options.hh"

namespace mhdlc {

/// Indexes the MetaHDL / IP source trees and resolves file and module names.
class InputResolver {
public:
  InputResolver(std::string mhdlBase, std::vector<std::string> ipBases,
                std::vector<std::string> svSearchPaths,
                std::vector<std::string> includePaths, bool firstWins);
  /// Compatibility overload for callers without -y search paths.
  InputResolver(std::string mhdlBase, std::vector<std::string> ipBases,
                std::vector<std::string> includePaths, bool firstWins);

  /// Recursively indexes .mhdl/.v/.sv below the -mb and all -ib roots for
  /// module/source lookup, and .svh/.vh below the same roots for interface
  /// header lookup. Headers never enter the module index. Each -y root is
  /// indexed non-recursively: only direct .v/.sv files (no .mhdl, no headers,
  /// no subdirectories). Throws UsageError if a root directory does not exist.
  void scan();

  /// Resolves a source file: direct hit, then include paths, then the base
  /// directories, then the file-name index.
  std::optional<std::string> findFile(std::string_view name) const;

  /// Resolves a module name through its <module>.mhdl/.v/.sv file.
  /// Throws UsageError when the name is ambiguous and -F was not given.
  std::optional<std::string> findModuleFile(std::string_view module) const;

  /// Resolves an interface header <name>.svh/.vh under the indexed roots.
  /// Returns nullopt when absent or when multiple same-stem headers exist
  /// (ambiguous headers are treated conservatively; no UsageError is thrown).
  std::optional<std::string> findHeaderFile(std::string_view name) const;

  const std::vector<std::string>& allFiles() const { return files_; }

private:
  std::string mhdlBase_;
  std::vector<std::string> ipBases_;
  std::vector<std::string> svSearchPaths_;
  std::vector<std::string> includePaths_;
  bool firstWins_;
  std::vector<std::string> files_;
  std::unordered_map<std::string, std::vector<std::string>> byModule_;
  std::unordered_map<std::string, std::vector<std::string>> byHeaderStem_;
  std::unordered_map<std::string, std::string> byFileName_;
};

} // namespace mhdlc
