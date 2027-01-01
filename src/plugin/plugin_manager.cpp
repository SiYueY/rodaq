#include "plugin_manager_handle.hpp"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <set>

namespace {
const char * text(const char * value) { return value ? value : ""; }
}  // namespace
namespace plugin {
PluginManifest read_manifest(PeasPluginInfo * info) noexcept {
  auto field = [info](const char * name) {
    return text(peas_plugin_info_get_external_data(info, name));
  };
  return {
      peas_plugin_info_get_module_name(info),
      field("Language"),
      field("Platform"),
      field("Contract"),
      field("Major"),
      field("Minor")};
}
}  // namespace plugin

int32_t plugin_manager_handle_t::fail(int32_t code, const char * reason) noexcept {
  error.code = code;
  error.cleanup_only = cleanup_only;
  error.plugin_id = target.c_str();
  error.interface_id = interface_id.c_str();
  // Preserve both ends of a long loader error without splitting a UTF-8 character.
  const auto length = std::strlen(reason);
  const char * tail = reason + length;
  int head = 800;
  if (length > 800) {
    head = 540;
    while (head && (static_cast<unsigned char>(reason[head]) & 0xc0) == 0x80) {
      --head;
    }
    tail -= 250;
    while ((static_cast<unsigned char>(*tail) & 0xc0) == 0x80) {
      ++tail;
    }
  }
  std::snprintf(
      message, sizeof(message), "%s [%d] %.240s: %.*s%s%s", error.operation, code, error.plugin_id,
      head, reason, length > 800 ? " ... " : "", tail);
  const char * end = nullptr;
  if (!g_utf8_validate(message, -1, &end)) {
    message[end - message] = '\0';
  }
  return code;
}

bool plugin_manager_handle_t::active(PeasPluginInfo * info) const {
  const auto it = modules.find(peas_plugin_info_get_module_name(info));
  return it != modules.end() && it->second.committed && peas_plugin_info_is_loaded(info);
}

int32_t plugin_manager_create(
    const char * const * directories, uint32_t count, uint32_t python,
    plugin_manager_handle_t ** out, char * buffer, uint32_t capacity) {
  if (out) {
    *out = nullptr;
  }
  if (capacity && !buffer) {
    return PLUGIN_INVALID;
  }
  if (capacity) {
    buffer[0] = '\0';
  }
  auto reject = [&](int32_t code, const char * message) {
    if (capacity) {
      std::snprintf(buffer, capacity, "%s", message);
    }
    return code;
  };
  if (!out || !directories || !count || python > 1) {
    return reject(PLUGIN_INVALID, "Invalid manager options");
  }
  if (python && !PLUGIN_ENABLE_PYTHON) {
    return reject(PLUGIN_LOAD, "Python support disabled at build time");
  }
  try {
    auto manager = std::make_unique<plugin_manager_handle_t>();
    manager->python = python != 0;
    if (manager->python) {
      peas_engine_enable_loader(manager->engine.get(), "python");
    }
    for (uint32_t i = 0; i < count; ++i) {
      if (!directories[i] || !*directories[i]) {
        return reject(PLUGIN_INVALID, "Empty search path");
      }
      std::error_code ec;
      const auto path = std::filesystem::canonical(directories[i], ec);
      if (ec || !std::filesystem::is_directory(path, ec)) {
        return reject(PLUGIN_INVALID, "Search directory missing or inaccessible");
      }
      if (manager->roots.insert(path).second) {
        peas_engine_add_search_path(manager->engine.get(), path.c_str(), path.c_str());
      }
    }
    plugin::audit_loaders(manager->roots, manager->rejected);
    *out = manager.release();
    return PLUGIN_OK;
  } catch (...) {
    return reject(PLUGIN_EXCEPTION, "Manager initialization failed");
  }
}

void plugin_manager_destroy(plugin_manager_handle_t * manager) {
  if (!manager) {
    return;
  }
  if (manager->owner != std::this_thread::get_id() || manager->busy) {
    std::terminate();
  }
  manager->busy = true;
  manager->interfaces.clear();
  manager->modules.clear();
  manager->engine.reset();
  delete manager;
}

const plugin_error_info_t * plugin_last_error(plugin_manager_handle_t * m) {
  if (!m || m->owner != std::this_thread::get_id() || m->busy || !m->error.code) {
    return nullptr;
  }
  return &m->error;
}

int32_t plugin_register_interface(
    plugin_manager_handle_t * m, const plugin_interface_t * contract) {
  if (!m) {
    return PLUGIN_INVALID;
  }
  return m->control("register", nullptr, false, [&]() -> int32_t {
    if (!contract || contract->size != sizeof(plugin_interface_t) || !contract->interface_id ||
        !*contract->interface_id || !contract->get_type || !contract->validate_instance ||
        !contract->major_version || contract->minor_version > INT32_MAX || contract->shared > 1) {
      return m->fail(PLUGIN_ABI, "Invalid interface descriptor");
    }
    m->interface_id = contract->interface_id;
    const auto found = m->interfaces.find(m->interface_id);
    if (found != m->interfaces.end()) {
      if (found->second.contract == contract) {
        return PLUGIN_OK;
      }
      return m->fail(PLUGIN_CONTRACT, "Duplicate interface identity");
    }
    if (m->locked) {
      return m->fail(PLUGIN_BUSY, "Registration already closed");
    }
    const GType type = contract->get_type();
    if (!type || !G_TYPE_IS_INTERFACE(type)) {
      return m->fail(PLUGIN_ABI, "Expected a GInterface");
    }
    for (const auto & pair : m->interfaces) {
      if (pair.second.type == type) {
        return m->fail(PLUGIN_CONTRACT, "GType already registered");
      }
    }
    plugin::RegisteredInterface entry{contract, type};
    if (contract->shared) {
      entry.shared.reset(peas_extension_set_new(m->engine.get(), type, nullptr));
      if (!entry.shared) {
        return m->fail(PLUGIN_FAILED, "Cannot create extension set");
      }
    }
    m->interfaces.emplace(m->interface_id, std::move(entry));
    return PLUGIN_OK;
  });
}

int32_t plugin_visit(plugin_manager_handle_t * m, plugin_visitor_t visit, void * context) {
  if (!m) {
    return PLUGIN_INVALID;
  }
  return m->control("visit", nullptr, true, [&]() -> int32_t {
    if (!visit) {
      return PLUGIN_INVALID;
    }
    auto * list = G_LIST_MODEL(m->engine.get());
    const auto count = g_list_model_get_n_items(list);
    for (guint i = 0; i < count; ++i) {
      plugin::ObjectPtr<PeasPluginInfo> item(
          PEAS_PLUGIN_INFO(g_list_model_get_item(list, i)), g_object_unref);
      auto * info = item.get();
      auto manifest = plugin::read_manifest(info);
      const auto valid = manifest.validate(true) == PLUGIN_OK && !m->rejected.count(manifest.id);
      const auto * deps = peas_plugin_info_get_dependencies(info);
      uint32_t length = 0;
      while (deps && deps[length]) {
        ++length;
      }
      const plugin_info_view_t view{
          sizeof(plugin_info_view_t),
          manifest.id,
          text(peas_plugin_info_get_name(info)),
          text(peas_plugin_info_get_description(info)),
          text(peas_plugin_info_get_version(info)),
          manifest.contract,
          manifest.versions_valid,
          manifest.major,
          manifest.minor,
          manifest.language,
          deps,
          length,
          m->active(info),
          valid};
      const auto status = visit(&view, context);
      if (status) {
        return status;
      }
    }
    return PLUGIN_OK;
  });
}

int32_t plugin_rescan(plugin_manager_handle_t * m) {
  if (!m) {
    return PLUGIN_INVALID;
  }
  return m->control("rescan", nullptr, false, [&] {
    plugin::audit_loaders(m->roots, m->rejected);
    peas_engine_rescan_plugins(m->engine.get());
    return PLUGIN_OK;
  });
}
