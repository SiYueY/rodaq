#ifndef PLUGIN_PLUGIN_REGISTRATION_H_
#define PLUGIN_PLUGIN_REGISTRATION_H_

#include <stdint.h>
#include <plugin/visibility.h>
#ifdef __cplusplus
extern "C" {
#endif

/// Module callbacks run on the owner thread. No exception may escape.
/// Initializer borrows a typed GInterface table. Context is reserved (null).
typedef void (*plugin_interface_init_t)(void * interface_table, void * context);
/// Return a new private state or null on failure. Stateless bridges use a sentinel.
typedef void * (*plugin_instance_create_t)(void);
/// Destroy each successfully constructed private state exactly once.
typedef void (*plugin_instance_destroy_t)(void * instance_data);

/// Called by a single module bridge during registration. Callbacks must remain
/// valid while the module is resident. Missing registration fails admission.
PLUGIN_PUBLIC void plugin_register_extension(
    void * module, uintptr_t interface_type, plugin_interface_init_t initialize,
    plugin_instance_create_t create, plugin_instance_destroy_t destroy, uint32_t minor_version);

/// Borrow private state for this native instance only, during a dispatched call.
PLUGIN_PUBLIC void * plugin_get_instance_data(void * instance);

/// Defined locally by each module's bridge. Not exported by the platform.
void plugin_attach(void * module);
#ifdef __cplusplus
}
#endif

#endif  // PLUGIN_PLUGIN_REGISTRATION_H_
