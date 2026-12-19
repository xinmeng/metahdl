#include "mhdlc/input_resolver.hh"

#include <algorithm>
#include <filesystem>
#include <set>
#include <system_error>

namespace mhdlc {
namespace {

namespace fs = std::filesystem;

bool isSourceFile(const fs::path& path) {
  const std::string ext = path.extension().string();
  return ext == ".mhdl" || ext == ".v" || ext == ".sv";
}

bool isHeaderFile(const fs::path& path) {
  const std::string ext = path.extension().string();
  return ext == ".svh" || ext == ".vh";
}

std::string describeList(const std::vector<std::string>& files) {
  std::string result;
  for (const auto& file : files) {
    if (!result.empty())
      result += ", ";
    result += file;
  }
  return result;
}

} // namespace

InputResolver::InputResolver(std::string mhdlBase, std::vector<std::string> ipBases,
                             std::vector<std::string> svSearchPaths,
                             std::vector<std::string> includePaths, bool firstWins) :
    mhdlBase_(std::move(mhdlBase)), ipBases_(std::move(ipBases)),
    svSearchPaths_(std::move(svSearchPaths)), includePaths_(std::move(includePaths)),
    firstWins_(firstWins) {}

InputResolver::InputResolver(std::string mhdlBase, std::vector<std::string> ipBases,
                             std::vector<std::string> includePaths, bool firstWins) :
    InputResolver(std::move(mhdlBase), std::move(ipBases), {}, std::move(includePaths),
                  firstWins) {}

void InputResolver::scan() {
  files_.clear();
  byModule_.clear();
  byHeaderStem_.clear();
  byFileName_.clear();

  std::set<std::string> seen;
  std::set<std::string> seenHeaders;
  std::vector<std::string> headerFiles;
  auto addRoot = [&](const std::string& dir, const char* option) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec))
      throw UsageError(std::string(option) + " directory '" + dir + "' does not exist");

    for (const auto& entry : fs::recursive_directory_iterator(
             dir, fs::directory_options::skip_permission_denied)) {
      std::error_code fileEc;
      if (!entry.is_regular_file(fileEc))
        continue;
      std::string path = entry.path().string();
      if (isSourceFile(entry.path())) {
        if (seen.insert(path).second)
          files_.push_back(std::move(path));
      }
      else if (isHeaderFile(entry.path())) {
        if (seenHeaders.insert(path).second)
          headerFiles.push_back(std::move(path));
      }
    }
  };

  if (!mhdlBase_.empty())
    addRoot(mhdlBase_, "-mb");
  for (const auto& base : ipBases_)
    addRoot(base, "-ib");

  // -y roots are searched non-recursively: only direct .v/.sv source files
  // are indexed (no subdirectories, no .mhdl, no headers).
  for (const auto& dir : svSearchPaths_) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec))
      throw UsageError("-y directory '" + dir + "' does not exist");
    for (const auto& entry : fs::directory_iterator(
             dir, fs::directory_options::skip_permission_denied)) {
      std::error_code fileEc;
      if (!entry.is_regular_file(fileEc))
        continue;
      const std::string ext = entry.path().extension().string();
      if (ext != ".v" && ext != ".sv")
        continue;
      std::string path = entry.path().string();
      if (seen.insert(path).second)
        files_.push_back(std::move(path));
    }
  }

  std::sort(files_.begin(), files_.end());
  for (const auto& file : files_) {
    const fs::path path(file);
    byFileName_.emplace(path.filename().string(), file);
    byModule_[path.stem().string()].push_back(file);
  }

  std::sort(headerFiles.begin(), headerFiles.end());
  for (const auto& file : headerFiles)
    byHeaderStem_[fs::path(file).stem().string()].push_back(file);
}

std::optional<std::string> InputResolver::findFile(std::string_view name) const {
  const fs::path path{std::string(name)};
  std::error_code ec;
  if (fs::is_regular_file(path, ec))
    return path.string();

  for (const auto& include : includePaths_) {
    fs::path candidate = fs::path(include) / path;
    if (fs::is_regular_file(candidate, ec))
      return candidate.string();
  }

  auto searchBase = [&](const std::string& base) -> std::optional<std::string> {
    fs::path candidate = fs::path(base) / path;
    if (fs::is_regular_file(candidate, ec))
      return candidate.string();
    return std::nullopt;
  };

  if (!mhdlBase_.empty()) {
    if (auto found = searchBase(mhdlBase_))
      return found;
  }
  for (const auto& base : ipBases_) {
    if (auto found = searchBase(base))
      return found;
  }
  for (const auto& dir : svSearchPaths_) {
    if (auto found = searchBase(dir))
      return found;
  }

  auto it = byFileName_.find(path.filename().string());
  if (it != byFileName_.end())
    return it->second;
  return std::nullopt;
}

std::optional<std::string> InputResolver::findHeaderFile(std::string_view name) const {
  auto it = byHeaderStem_.find(std::string(name));
  if (it == byHeaderStem_.end() || it->second.size() != 1)
    return std::nullopt;
  return it->second.front();
}

std::optional<std::string> InputResolver::findModuleFile(std::string_view module) const {
  auto it = byModule_.find(std::string(module));
  if (it == byModule_.end())
    return std::nullopt;

  if (it->second.size() > 1 && !firstWins_) {
    throw UsageError("module '" + std::string(module) +
                     "' is defined in multiple files: " + describeList(it->second) +
                     " (use -F to pick the first one)");
  }
  return it->second.front();
}

} // namespace mhdlc
