#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "mhdlc/module_db.hh"

namespace mhdlc {

/// Extracts the interface of one module from a SystemVerilog / Verilog file.
/// Throws std::runtime_error if the file cannot be read, does not parse, or
/// does not contain the requested module.
ModuleInterface parseIbInterface(const std::string& path, std::string_view moduleName);

/// Extracts the interfaces of every module in a SystemVerilog / Verilog file.
/// Throws std::runtime_error if the file cannot be read or does not parse.
std::vector<ModuleInterface> parseIbInterfaces(const std::string& path);

} // namespace mhdlc
