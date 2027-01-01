#include "plugin_manifest.hpp"
#include <glib.h>
#include <elf.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Dependencies = std::map<std::string, std::vector<std::string>>;
void check_architecture(const fs::path & artifact) {
  Elf64_Ehdr expected{};
  Elf64_Ehdr module{};
  std::ifstream process("/proc/self/exe", std::ios::binary);
  std::ifstream file(artifact, std::ios::binary);
  if (!process.read(reinterpret_cast<char *>(&expected), sizeof(expected)) ||
      !file.read(reinterpret_cast<char *>(&module), sizeof(module)) ||
      std::memcmp(module.e_ident, expected.e_ident, EI_VERSION + 1) != 0 ||
      module.e_type != ET_DYN || module.e_machine != expected.e_machine) {
    throw std::runtime_error("Expected a shared object for the running architecture");
  }
}

void check(const fs::path & path, Dependencies & modules) {
  const plugin::ManifestFile file(path);
  if (!file.file) {
    throw std::runtime_error("Invalid key file");
  }
  const auto id = file.field("Module");
  const auto error = file.admission_error(path, id);
  if (!error.empty()) {
    throw std::runtime_error(error);
  }
  const auto language = file.field("X-Language");
  const auto platform = file.field("X-Platform");
  const auto contract = file.field("X-Contract");
  const auto major = file.field("X-Major");
  const auto minor = file.field("X-Minor");
  plugin::PluginManifest manifest{id.c_str(),       language.c_str(), platform.c_str(),
                                  contract.c_str(), major.c_str(),    minor.c_str()};
  if (manifest.validate(true) || file.field("Name").empty()) {
    throw std::runtime_error("Invalid contract or filename");
  }
  if (!modules.try_emplace(id).second) {
    throw std::runtime_error("Duplicate plugin ID");
  }
  if (language == "native") {
    const auto artifact = path.parent_path() / ("lib" + id + ".so");
    if (!fs::is_regular_file(artifact)) {
      throw std::runtime_error("Missing " + artifact.string());
    }
    check_architecture(artifact);
    const char * args[] = {
        "nm", "-D", "--defined-only", "--format=just-symbols", "--", artifact.c_str(), nullptr};
    gchar * output = nullptr;
    gint status = 0;
    const auto ok = g_spawn_sync(
        nullptr, const_cast<gchar **>(args), nullptr, G_SPAWN_SEARCH_PATH, nullptr, nullptr,
        &output, nullptr, &status, nullptr);
    std::unique_ptr<gchar, decltype(&g_free)> result(output, g_free);
    if (!ok || status || !output || std::string(output) != "peas_register_types\n") {
      throw std::runtime_error("Invalid native exports");
    }
  }
  std::unique_ptr<gchar *, decltype(&g_strfreev)> deps(
      g_key_file_get_string_list(file.file.get(), "Plugin", "Depends", nullptr, nullptr),
      g_strfreev);
  for (auto ** item = deps.get(); item && *item; ++item) {
    modules.at(id).emplace_back(*item);
  }
}
}  // namespace
int main(int argc, char ** argv) {
  if (argc < 2) {
    std::cerr << "Usage: plugin-check DIRECTORY...\n";
    return 2;
  }
  Dependencies modules;
  std::filesystem::path path;
  try {
    std::set<fs::path> roots;
    for (int i = 1; i < argc; ++i) {
      roots.insert(fs::canonical(argv[i]));
    }
    const auto directories = plugin::search_directories(roots);
    for (const auto & dir : directories) {
      for (const auto & entry : fs::directory_iterator(dir)) {
        path = entry.path();
        if (path.extension() == ".plugin" && entry.is_regular_file()) {
          check(path, modules);
        }
      }
    }
    for (const auto & root : roots) {
      for (const auto & entry : fs::recursive_directory_iterator(root)) {
        path = entry.path();
        if (path.extension() == ".plugin" && !directories.count(path.parent_path())) {
          throw std::runtime_error("Plugin below libpeas discovery depth");
        }
      }
    }
    for (const auto & pair : modules) {
      for (const auto & id : pair.second) {
        if (!modules.count(id)) {
          std::cerr << pair.first << ": missing " << id << '\n';
          return 1;
        }
      }
    }
  } catch (const std::exception & e) {
    std::cerr << path << ": " << e.what() << '\n';
    return 1;
  }
  std::cout << modules.size() << " plugins checked\n";
}
