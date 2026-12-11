#pragma once

#include <string>
#include <vector>

namespace mhdlc {

enum class PortDir { Input, Output, Inout, Interface, NonPort };

struct PortInfo {
  std::string name;
  PortDir dir = PortDir::Input;
  std::string typeText;  // 类型原文；空表示逻辑网
  std::string widthExpr; // 原文宽度表达式，不含 []；空表示 1bit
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

} // namespace mhdlc
