#include <libpeas.h>
#include <plugin/plugin_registration.h>

G_MODULE_EXPORT void peas_register_types(PeasObjectModule * module) { plugin_attach(module); }
