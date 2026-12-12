#include "mhdlc/module_db.hh"

#include <filesystem>
#include <utility>

#include "mhdlc/ib_parser.hh"
#include "mhdlc/input_resolver.hh"

namespace mhdlc {
namespace {

bool isSystemVerilogPath(const std::string& path) {
  const std::string extension = std::filesystem::path(path).extension().string();
  return extension == ".v" || extension == ".sv";
}

} // namespace

const IbTypeInfo* ModuleInterface::findType(std::string_view name) const {
  const IbTypeInfo* found = nullptr;
  for (const auto& type : types) {
    if (type.name != name)
      continue;
    if (!found) {
      found = &type;
      continue;
    }
    if (found->package != type.package || found->widthExpr != type.widthExpr)
      return nullptr;
  }
  return found;
}

const IbInterfaceInfo* ModuleInterface::findInterface(std::string_view name) const {
  const IbInterfaceInfo* found = nullptr;
  for (const auto& iface : interfaces) {
    if (iface.name != name)
      continue;
    if (found)
      return nullptr;
    found = &iface;
  }
  return found;
}

ModuleDB::ModuleDB(InputResolver& resolver, std::vector<std::string> includePaths,
                   std::vector<std::string> defines) :
    resolver_(resolver), includePaths_(std::move(includePaths)),
    defines_(std::move(defines)) {}

const ModuleInterface* ModuleDB::find(std::string_view name) {
  const std::string key(name);
  auto cached = cache_.find(key);
  if (cached != cache_.end())
    return &cached->second;
  if (notFound_.contains(key))
    return nullptr;

  auto path = resolver_.findModuleFile(key);
  if (!path || !isSystemVerilogPath(*path)) {
    notFound_.insert(key);
    return nullptr;
  }

  ModuleInterface iface = parseIbInterface(*path, key, includePaths_, defines_);
  ++parseCount_;
  const std::string parsedName = iface.name;
  mergeMetadata(iface);
  auto [it, inserted] = cache_.emplace(parsedName, std::move(iface));
  (void)inserted;
  return &it->second;
}

void ModuleDB::mergeMetadata(const ModuleInterface& iface) {
  for (const auto& type : iface.types) {
    auto [it, inserted] = types_.try_emplace(type.name, type);
    if (!inserted &&
        (it->second.package != type.package || it->second.widthExpr != type.widthExpr))
      ambiguousTypes_.insert(type.name);
  }
  for (const auto& ifaceDef : iface.interfaces) {
    auto [it, inserted] = interfaces_.try_emplace(ifaceDef.name, ifaceDef);
    (void)it;
    if (!inserted)
      ambiguousInterfaces_.insert(ifaceDef.name);
  }
}

void ModuleDB::add(ModuleInterface iface) {
  const std::string name = iface.name;
  mergeMetadata(iface);
  cache_[name] = std::move(iface);
  notFound_.erase(name);
}

const IbTypeInfo* ModuleDB::findType(std::string_view name) const {
  if (ambiguousTypes_.contains(std::string(name)))
    return nullptr;
  auto it = types_.find(std::string(name));
  return it == types_.end() ? nullptr : &it->second;
}

const IbInterfaceInfo* ModuleDB::findInterface(std::string_view name) const {
  if (ambiguousInterfaces_.contains(std::string(name)))
    return nullptr;
  auto it = interfaces_.find(std::string(name));
  return it == interfaces_.end() ? nullptr : &it->second;
}

} // namespace mhdlc
