#include "mhdlc/module_db.hh"

#include <exception>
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

bool sameType(const IbTypeInfo& a, const IbTypeInfo& b) {
  return a.package == b.package && a.widthExpr == b.widthExpr &&
         a.widthUnknown == b.widthUnknown && a.kind == b.kind &&
         a.width == b.width && a.baseWidth == b.baseWidth &&
         a.members == b.members && a.unpacked == b.unpacked &&
         a.canonicalName == b.canonicalName &&
         a.canonicalPackage == b.canonicalPackage &&
         a.packedSelectorsOnUnpacked == b.packedSelectorsOnUnpacked;
}

bool sameInterface(const IbInterfaceInfo& a, const IbInterfaceInfo& b) {
  if (a.params.size() != b.params.size() || a.modports.size() != b.modports.size() ||
      a.signals.size() != b.signals.size())
    return false;
  for (size_t i = 0; i < a.params.size(); ++i) {
    if (a.params[i].name != b.params[i].name ||
        a.params[i].defaultExpr != b.params[i].defaultExpr)
      return false;
  }
  for (size_t i = 0; i < a.modports.size(); ++i) {
    if (!(a.modports[i] == b.modports[i]))
      return false;
  }
  for (size_t i = 0; i < a.signals.size(); ++i) {
    if (!(a.signals[i] == b.signals[i]))
      return false;
  }
  return true;
}

std::string qualifiedKey(std::string_view package, std::string_view name) {
  return std::string(package) + "::" + std::string(name);
}

} // namespace

const IbTypeInfo* ModuleInterface::findType(std::string_view name) const {
  return findType(name, {});
}

const IbTypeInfo* ModuleInterface::findType(std::string_view name,
                                            std::string_view package) const {
  const IbTypeInfo* found = nullptr;
  for (const auto& type : types) {
    if (type.name != name)
      continue;
    if (!package.empty() && type.package != package)
      continue;
    if (!found) {
      found = &type;
      continue;
    }
    if (!sameType(*found, type))
      return nullptr;
  }
  return found;
}

const IbInterfaceInfo* ModuleInterface::findInterface(std::string_view name) const {
  const IbInterfaceInfo* found = nullptr;
  for (const auto& iface : interfaces) {
    if (iface.name != name)
      continue;
    if (!found) {
      found = &iface;
      continue;
    }
    if (!sameInterface(*found, iface))
      return nullptr;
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

  IbFileContents contents = parseIbFile(*path, includePaths_, defines_);
  addPackages(contents.packages);
  addTypes(contents.types);
  ++parseCount_;
  for (auto& iface : contents.modules) {
    if (iface.name != key)
      continue;
    const std::string parsedName = iface.name;
    mergeMetadata(iface);
    auto [it, inserted] = cache_.emplace(parsedName, std::move(iface));
    (void)inserted;
    return &it->second;
  }

  // The located file is interface-only. Register its definitions so an
  // interface instance resolves, and remember that no module exists under this
  // name (the source index is by file stem, not declaration name).
  for (const auto& ifaceDef : contents.interfaces) {
    if (ifaceDef.name != key)
      continue;
    addInterfaces(contents.interfaces);
    notFound_.insert(key);
    return nullptr;
  }
  throw std::runtime_error("module '" + key + "' not found in '" + *path + "'");
}

void ModuleDB::mergeType(const IbTypeInfo& type) {
  auto [it, inserted] = types_.try_emplace(type.name, type);
  if (!inserted && !sameType(it->second, type))
    ambiguousTypes_.insert(type.name);
  if (!type.package.empty()) {
    packages_.insert(type.package);
    const std::string key = qualifiedKey(type.package, type.name);
    auto [qit, qinserted] = qualifiedTypes_.try_emplace(key, type);
    if (!qinserted && !sameType(qit->second, type))
      ambiguousQualifiedTypes_.insert(key);
  }
}

void ModuleDB::mergeMetadata(const ModuleInterface& iface) {
  for (const auto& type : iface.types)
    mergeType(type);
  for (const auto& ifaceDef : iface.interfaces)
    mergeInterface(ifaceDef);
}

void ModuleDB::mergeInterface(const IbInterfaceInfo& ifaceDef) {
  auto [it, inserted] = interfaces_.try_emplace(ifaceDef.name, ifaceDef);
  if (!inserted && !sameInterface(it->second, ifaceDef))
    ambiguousInterfaces_.insert(ifaceDef.name);
}

void ModuleDB::add(ModuleInterface iface) {
  const std::string name = iface.name;
  mergeMetadata(iface);
  cache_[name] = std::move(iface);
  notFound_.erase(name);
}

const ModuleInterface* ModuleDB::findLoaded(std::string_view name) const {
  auto it = cache_.find(std::string(name));
  return it == cache_.end() ? nullptr : &it->second;
}

void ModuleDB::addInterfaces(const std::vector<IbInterfaceInfo>& interfaces) {
  for (const auto& ifaceDef : interfaces)
    mergeInterface(ifaceDef);
}

void ModuleDB::addPackages(const std::vector<std::string>& packages) {
  for (const auto& package : packages) {
    if (!package.empty())
      packages_.insert(package);
  }
}

void ModuleDB::addTypes(const std::vector<IbTypeInfo>& types) {
  for (const auto& type : types)
    mergeType(type);
}

bool ModuleDB::hasPackage(std::string_view package) const {
  return packages_.contains(std::string(package));
}

const IbTypeInfo* ModuleDB::findType(std::string_view name) const {
  if (ambiguousTypes_.contains(std::string(name)))
    return nullptr;
  auto it = types_.find(std::string(name));
  return it == types_.end() ? nullptr : &it->second;
}

const IbTypeInfo* ModuleDB::findType(std::string_view name,
                                     std::string_view package) const {
  if (package.empty())
    return findType(name);
  const std::string key = qualifiedKey(package, name);
  if (ambiguousQualifiedTypes_.contains(key))
    return nullptr;
  auto it = qualifiedTypes_.find(key);
  return it == qualifiedTypes_.end() ? nullptr : &it->second;
}

const IbInterfaceInfo* ModuleDB::findInterface(std::string_view name) const {
  const std::string key(name);
  if (ambiguousInterfaces_.contains(key))
    return nullptr;
  auto it = interfaces_.find(key);
  if (it != interfaces_.end())
    return &it->second;
  if (attemptedInterfaceHeaders_.contains(key))
    return nullptr;
  return const_cast<ModuleDB*>(this)->loadInterfaceHeader(key);
}

const IbInterfaceInfo* ModuleDB::loadInterfaceHeader(std::string_view name) {
  const std::string key(name);
  if (!attemptedInterfaceHeaders_.insert(key).second)
    return nullptr;

  auto path = resolver_.findHeaderFile(key);
  if (!path)
    return nullptr;

  // Count the attempt before parsing so a header whose parse fails still
  // matches the parseCount() contract.
  ++parseCount_;
  IbFileContents contents;
  try {
    contents = parseIbFile(*path, includePaths_, defines_);
  }
  catch (const std::exception&) {
    // A header that fails standalone parsing (for example an undefined config
    // macro in an interface signal declaration) is treated as an unresolved
    // definition instead of aborting inference.
    return nullptr;
  }
  addPackages(contents.packages);
  addTypes(contents.types);
  addInterfaces(contents.interfaces);
  if (ambiguousInterfaces_.contains(key))
    return nullptr;
  auto it = interfaces_.find(key);
  return it == interfaces_.end() ? nullptr : &it->second;
}

} // namespace mhdlc
