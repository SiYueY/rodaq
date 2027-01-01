#include "plugin_manifest.hpp"
#include <plugin/plugin_error.h>
#include <algorithm>
#include <glib.h>
#include <fstream>
#include <memory>
#include <utility>
#include <charconv>
#include <cstring>

namespace plugin {
bool valid_module_id(std::string_view value) noexcept {
  if (value.empty() || value.front() < 'a' || value.front() > 'z') {
    return false;
  }
  return std::all_of(value.begin(), value.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
  });
}

namespace fs = std::filesystem;

std::set<fs::path> search_directories(const std::set<fs::path> & roots) {
  auto directories = roots;
  for (const auto & root : roots) {
    for (const auto & item : fs::directory_iterator(root)) {
      if (item.is_directory()) {
        directories.insert(fs::canonical(item.path()));
      }
    }
  }
  return directories;
}

ManifestFile::ManifestFile(const fs::path & path) {
  if (!g_key_file_load_from_file(file.get(), path.c_str(), G_KEY_FILE_NONE, nullptr)) {
    file.reset();
  }
}

std::string ManifestFile::field(const char * name) const {
  std::unique_ptr<gchar, decltype(&g_free)> value(
      g_key_file_get_string(file.get(), "Plugin", name, nullptr), g_free);
  return value ? value.get() : "";
}

std::string ManifestFile::admission_error(const fs::path & path, const std::string & id) const {
  if (!valid_module_id(id) || id == "plugin" || path.stem() != id) {
    return "Invalid module ID or filename";
  }
  const auto language = field("X-Language");
  const auto loader = field("Loader");
  if (!field("Embedded").empty() ||
      !((language == "native" && loader.empty()) || (language == "python" && loader == "python"))) {
    return "Loader mismatch";
  }
  if (language == "python") {
    const auto marker = field("X-Author");
    const auto dir = path.parent_path();
    const auto entry = dir / (id + ".py");
    const bool file_entry = fs::is_regular_file(entry);
    const bool package_entry = fs::is_regular_file(dir / id / "__init__.py");
    if (file_entry == package_entry) {
      return file_entry ? "Ambiguous Python entry: " + id : "Missing Python entry: " + id;
    }
    if (marker.empty()) {
      // Hand-written entries may be packages. Older generated files have only a header.
      std::ifstream input(file_entry ? entry : dir / id / "__init__.py");
      std::string first;
      std::getline(input, first);
      if (first.find("Generated libpeas entry") == std::string::npos) {
        return {};
      }
    }
    if (!file_entry) {
      return "Missing generated Python entry: " + id;
    }
    const auto author = "_" + id;
    const bool module = fs::is_regular_file(dir / (author + ".py"));
    const bool package = fs::is_regular_file(dir / author / "__init__.py");
    if (module == package || (!marker.empty() && marker != author)) {
      return "Missing or ambiguous Python author: " + id;
    }
  }
  return {};
}

void audit_loaders(
    const std::set<fs::path> & roots, std::map<std::string, std::string> & rejected) {
  // Inspect original files before libpeas merges duplicate IDs.
  std::set<std::string> seen;
  for (const auto & dir : search_directories(roots)) {
    for (const auto & item : fs::directory_iterator(dir)) {
      const auto & path = item.path();
      if (path.extension() != ".plugin" || !item.is_regular_file()) {
        continue;
      }
      const ManifestFile manifest(path);
      if (!manifest.file) {
        rejected.try_emplace(path.stem().string(), "Invalid key file");
        continue;
      }
      const auto id = manifest.field("Module");
      if (!seen.insert(id).second) {
        rejected.try_emplace(id, "Duplicate plugin ID");
      } else if (auto reason = manifest.admission_error(path, id); !reason.empty()) {
        rejected.try_emplace(id, std::move(reason));
      }
    }
  }
}

namespace {
bool decimal(const char * text, uint32_t & value) noexcept {
  if (!text || !*text) {
    return false;
  }
  const auto * end = text + std::strlen(text);
  auto parsed = std::from_chars(text, end, value);
  return parsed.ec == std::errc{} && parsed.ptr == end;
}
}  // namespace
int32_t PluginManifest::validate(bool python_allowed) noexcept {
  versions_valid =
      decimal(major_text, major) && major && decimal(minor_text, minor) && minor <= INT32_MAX;
  if (!id || !valid_module_id(id)) {
    return PLUGIN_INVALID;
  }
  if (!language || (std::strcmp(language, "native") != 0 &&
                    (!python_allowed || std::strcmp(language, "python") != 0))) {
    return PLUGIN_LOAD;
  }
  if (!platform || std::strcmp(platform, "1") != 0 || !contract || !*contract || !versions_valid) {
    return PLUGIN_ABI;
  }
  return PLUGIN_OK;
}
}  // namespace plugin
