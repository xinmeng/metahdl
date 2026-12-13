//------------------------------------------------------------------------------
//! @file MetaHDLDirectives.h
//! @brief MetaHDL (.mhdl) preprocessor directive support
//
// SPDX-FileCopyrightText: Michael Popoloski
// SPDX-License-Identifier: MIT
//------------------------------------------------------------------------------
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "slang/util/FlatMap.h"

namespace slang::parsing {

/// A mapping from macro / MetaHDL variable names to their replacement text.
using MacroMap = flat_hash_map<std::string_view, std::string>;

/// Evaluates a MetaHDL numeric expression, returning the value truncated toward zero.
/// The expression may reference macros and MetaHDL variables via @a macros.
/// On error, returns std::nullopt and, if @a err is provided, stores a description.
std::optional<int64_t> evalMetaHDLNumber(std::string_view expr, const MacroMap& macros,
                                         std::string* err = nullptr);

/// Evaluates a MetaHDL numeric expression, keeping the fractional part.
/// @see evalMetaHDLNumber for the expression syntax.
std::optional<double> evalMetaHDLReal(std::string_view expr, const MacroMap& macros,
                                      std::string* err = nullptr);

} // namespace slang::parsing
