#ifndef PLUGIN_SRC_PLUGIN_MANIFEST_HPP_
#define PLUGIN_SRC_PLUGIN_MANIFEST_HPP_
#include <glib.h>
#include <cstdint>
#include <map>
#include <memory>
#include <filesystem>
#include <set>
#include <string>
#include <string_view>

namespace plugin {
bool valid_module_id(std::string_view value) noexcept;

// A trusted search root and its immediate children, matching libpeas 2.0.7.
std::set<std::filesystem::path> search_directories(const std::set<std::filesystem::path> & roots);

struct ManifestFile {
  explicit ManifestFile(const std::filesystem::path & path);
  std::string field(const char * name) const;
  std::string admission_error(const std::filesystem::path & path, const std::string & id) const;

  std::unique_ptr<GKeyFile, decltype(&g_key_file_unref)> file{g_key_file_new(), g_key_file_unref};
};

/// Reject duplicate IDs, inconsistent loader declarations and ambiguous authors.
void audit_loaders(
    const std::set<std::filesystem::path> & roots, std::map<std::string, std::string> & rejected);

// Borrowed fields from either a PeasPluginInfo or a staged key file.
struct PluginManifest {
  const char * id;
  const char * language;
  const char * platform;
  const char * contract;
  const char * major_text;
  const char * minor_text;
  uint32_t major = 0;
  uint32_t minor = 0;
  bool versions_valid = false;
  int32_t validate(bool python_allowed) noexcept;
};
}  // namespace plugin
#endif
