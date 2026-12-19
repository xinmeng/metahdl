#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/module_db.hh"
#include "slang/text/SourceLocation.h"

namespace slang {
class SourceManager;
}

namespace slang::syntax {
struct MetaHDLModuleSyntax;
}

namespace mhdlc {

/// Extracts package typedef metadata from the package declarations in a
/// MetaHDL compilation unit, keyed by package name then typedef name. The
/// result stays package-scoped: callers apply package import visibility
/// themselves, so unimported package types never enter unqualified lookup.
PackageTypes collectPackageTypes(const slang::syntax::MetaHDLModuleSyntax& unit);

/// Extracts interface definitions from the interface declarations of a MetaHDL
/// compilation unit (including declarations pulled in through `include, which
/// the preprocessor has already expanded into the unit). Package,
/// compilation-unit-scope included and interface-local typedefs in the unit are
/// added to the local type table so signal widths resolve exactly as in
/// parseIbFile.
std::vector<IbInterfaceInfo> collectUnitInterfaces(
    const slang::syntax::MetaHDLModuleSyntax& unit,
    const slang::SourceManager& sourceManager, const std::string& path);

/// Extracts compilation-unit-scope typedefs that come from included buffers of
/// a MetaHDL unit, as unqualified global types. Typedefs declared by the root
/// `.mhdl` file itself stay module-local and are not returned. Package
/// declarations in the unit are included in the local type table so included
/// global typedefs can refer to imported package types.
std::vector<IbTypeInfo> collectUnitTypes(
    const slang::syntax::MetaHDLModuleSyntax& unit, slang::BufferID rootBuffer);

/// Extracts the interface of one module from a SystemVerilog / Verilog file.
/// @a includePaths adds `include search directories (-I); @a defines adds
/// preprocessor predefines (-D). Both are needed for generated IP whose
/// headers include sibling files by root-relative paths.
/// Module body parse errors are ignored: only the header (name, parameters,
/// ports), package declarations, typedefs, and interface declarations must
/// parse. Throws std::runtime_error if the file cannot be read, one of those
/// declarations is malformed, or the file does not contain the requested
/// module.
ModuleInterface parseIbInterface(
    const std::string& path, std::string_view moduleName,
    const std::vector<std::string>& includePaths = {},
    const std::vector<std::string>& defines = {});

/// Everything the IB parser extracts from one SystemVerilog / Verilog file.
struct IbFileContents {
  /// Every module declaration in the file, with the file's interface
  /// definitions copied into ModuleInterface::interfaces as before.
  std::vector<ModuleInterface> modules;
  /// Standalone interface declarations. The file stem names the interface for
  /// source resolution, so a file containing only `interface foo ...` still
  /// reports `foo` even though it yields no module.
  std::vector<IbInterfaceInfo> interfaces;
  /// Top-level package names parsed from this file, in source order.
  std::vector<std::string> packages;
  /// Package-scoped typedefs parsed from this file. A package-only source has
  /// no module interface to carry them, so the driver/module database merges
  /// these directly for mixed-language imports.
  std::vector<IbTypeInfo> types;
};

/// Extracts the interfaces of every module and every standalone interface
/// declaration in a SystemVerilog / Verilog file.
/// Module body parse errors are ignored as described for parseIbInterface.
/// Throws std::runtime_error if the file cannot be read or a header, package,
/// typedef, or interface declaration does not parse.
IbFileContents parseIbFile(const std::string& path,
                           const std::vector<std::string>& includePaths = {},
                           const std::vector<std::string>& defines = {});

/// Extracts the interfaces of every module in a SystemVerilog / Verilog file.
/// Compatibility wrapper around parseIbFile that drops standalone interface
/// definitions; ModuleInterface::interfaces still holds them per module.
/// Throws std::runtime_error if the file cannot be read or a header, package,
/// typedef, or interface declaration does not parse.
std::vector<ModuleInterface> parseIbInterfaces(
    const std::string& path, const std::vector<std::string>& includePaths = {},
    const std::vector<std::string>& defines = {});

} // namespace mhdlc
