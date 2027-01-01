#include <plugin/plugin_registration.h>
#include <libpeas.h>

static_assert(sizeof(uintptr_t) == sizeof(GType));

namespace {
struct Construction {
  plugin_instance_create_t create;
  plugin_instance_destroy_t destroy;
  uint32_t minor;
};

// Resolve the same GObject key once, before the first native dispatch.
GQuark instance_data_key() {
  static const GQuark key = g_quark_from_static_string("plugin-data");
  return key;
}

void initialize_instance(GTypeInstance * instance, void * type_class) {
  auto * object = G_OBJECT(instance);
  auto * factory = static_cast<Construction *>(g_type_get_qdata(
      G_TYPE_FROM_CLASS(type_class), g_quark_from_static_string("plugin-construction")));
  void * state = factory->create();
  if (!state) {
    g_object_set_data(object, "plugin-failed", GINT_TO_POINTER(1));
    return;
  }
  g_object_set_qdata_full(object, instance_data_key(), state, factory->destroy);
  g_object_set_data(object, "plugin-level", GUINT_TO_POINTER(factory->minor + 1));
}
}  // namespace

void plugin_register_extension(
    void * module, uintptr_t type, plugin_interface_init_t initialize,
    plugin_instance_create_t create, plugin_instance_destroy_t destroy, uint32_t minor) {
  if (!module || !initialize || !create || !destroy || minor > INT32_MAX ||
      !G_TYPE_IS_INTERFACE(type)) {
    return;
  }
  auto * object_module = PEAS_OBJECT_MODULE(module);
  // The module owns the factory borrowed by GType. Never replace a live factory.
  if (g_object_get_data(G_OBJECT(module), "plugin-construction")) {
    g_warning(
        "Duplicate extension registration for %s",
        peas_object_module_get_module_name(object_module));
    return;
  }
  auto * type_module = G_TYPE_MODULE(module);
  gchar * name = g_strconcat("Plugin_", peas_object_module_get_module_name(object_module), nullptr);
  GTypeInfo info{};
  info.class_size = sizeof(GObjectClass);
  info.instance_size = sizeof(GObject);
  info.instance_init = initialize_instance;
  const GType implementation =
      g_type_module_register_type(type_module, G_TYPE_OBJECT, name, &info, G_TYPE_FLAG_FINAL);
  g_free(name);
  if (!implementation) {
    return;
  }
  // The resident module owns the callback record for its dynamic type.
  auto * factory = g_new(Construction, 1);
  *factory = {create, destroy, minor};
  g_object_set_data_full(G_OBJECT(module), "plugin-construction", factory, g_free);
  g_type_set_qdata(implementation, g_quark_from_static_string("plugin-construction"), factory);
  const GInterfaceInfo interface_info{initialize, nullptr, nullptr};
  g_type_module_add_interface(type_module, implementation, type, &interface_info);
  peas_object_module_register_extension_type(object_module, type, implementation);
}

void * plugin_get_instance_data(void * instance) {
  return g_object_get_qdata(G_OBJECT(instance), instance_data_key());
}
