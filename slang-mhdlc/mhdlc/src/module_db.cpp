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
  auto [it, inserted] = cache_.emplace(iface.name, std::move(iface));
  (void)inserted;
  return &it->second;
}

void ModuleDB::add(ModuleInterface iface) {
  cache_[iface.name] = std::move(iface);
  notFound_.erase(iface.name);
}

} // namespace mhdlc
