#include "plugin_manager_handle.hpp"

namespace {
using LiveCount = std::shared_ptr<std::atomic_uint>;
void finalized(void * data, GObject *) {
  std::unique_ptr<LiveCount> count(static_cast<LiveCount *>(data));
  --(**count);
}
}  // namespace
int32_t plugin_manager_handle_t::inspect(
    GObject * object, const plugin::RegisteredInterface & entry, plugin::Module & module,
    const plugin::PluginManifest & manifest) {
  if (!object) {
    return fail(PLUGIN_FAILED, "No extension object");
  }
  if (!g_type_is_a(G_OBJECT_TYPE(object), entry.type)) {
    return fail(PLUGIN_CONTRACT, "Unexpected extension type");
  }
  int32_t minor = -1;
  if (std::strcmp(manifest.language, "python") == 0) {
    auto * property = g_object_class_find_property(G_OBJECT_GET_CLASS(object), "plugin-level");
    if (property && property->value_type == G_TYPE_INT && (property->flags & G_PARAM_READABLE) &&
        !(property->flags & G_PARAM_WRITABLE)) {
      g_object_get(object, "plugin-level", &minor, nullptr);
    }
  } else {
    if (g_object_get_data(object, "plugin-failed")) {
      return fail(PLUGIN_FAILED, "Native construction failed");
    }
    const auto level = GPOINTER_TO_UINT(g_object_get_data(object, "plugin-level"));
    if (level) {
      minor = static_cast<int32_t>(level - 1);
    }
  }
  if (minor < 0 || static_cast<uint32_t>(minor) != manifest.minor ||
      !entry.contract->validate_instance(object, manifest.minor)) {
    return fail(PLUGIN_CONTRACT, "Instance not ready, wrong version or missing methods");
  }
  g_object_set_data(object, "plugin-level", GUINT_TO_POINTER(manifest.minor + 1));
  auto count = std::make_unique<LiveCount>(module.live);
  ++(*module.live);
  g_object_weak_ref(object, finalized, count.release());
  return PLUGIN_OK;
}
int32_t plugin_acquire(
    plugin_manager_handle_t * m, const char * id, const plugin_interface_t * contract,
    uint32_t minimum, void ** out) {
  if (out) {
    *out = nullptr;
  }
  if (!m) {
    return PLUGIN_INVALID;
  }
  return m->control("bind", id, false, [&]() -> int32_t {
    if (!out || !contract || !id || !plugin::valid_module_id(id)) {
      return PLUGIN_INVALID;
    }
    auto * info = peas_engine_get_plugin_info(m->engine.get(), id);
    if (!info) {
      return PLUGIN_MISSING;
    }
    if (!m->active(info)) {
      return PLUGIN_CLOSED;
    }
    auto manifest = plugin::read_manifest(info);
    m->interface_id = manifest.contract;
    auto & entry = m->interfaces.at(manifest.contract);
    if (entry.contract != contract) {
      return m->fail(PLUGIN_CONTRACT, "Different registered interface");
    }
    if (manifest.validate(m->python)) {
      return PLUGIN_ABI;
    }
    if (minimum > manifest.minor) {
      return PLUGIN_UNSUPPORTED;
    }
    if (entry.shared) {
      auto * object = peas_extension_set_get_extension(entry.shared.get(), info);
      if (!object) {
        return PLUGIN_CONTRACT;
      }
      *out = g_object_ref(object);
      return PLUGIN_OK;
    }
    auto * object = peas_engine_create_extension(m->engine.get(), info, entry.type, nullptr);
    if (!object) {
      return PLUGIN_FAILED;
    }
    plugin::ObjectPtr<GObject> owned(object, g_object_unref);
    const auto status = m->inspect(object, entry, m->modules.at(id), manifest);
    if (!status) {
      *out = owned.release();
    }
    return status;
  });
}
void plugin_release(void * instance) {
  if (instance) {
    g_object_unref(instance);
  }
}
int32_t plugin_is_drained(plugin_manager_handle_t * m, const char * id, uint32_t * out) {
  if (out) {
    *out = 0;
  }
  if (!m) {
    return PLUGIN_INVALID;
  }
  return m->control("drain", id, true, [&] {
    if (!id || !out || !plugin::valid_module_id(id)) {
      return PLUGIN_INVALID;
    }
    auto * info = peas_engine_get_plugin_info(m->engine.get(), id);
    if (!info) {
      return PLUGIN_MISSING;
    }
    auto it = m->modules.find(id);
    *out =
        !peas_plugin_info_is_loaded(info) && (it == m->modules.end() || !it->second.live->load());
    return PLUGIN_OK;
  });
}
