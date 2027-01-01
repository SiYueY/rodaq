#ifndef PLUGIN_PLUGIN_INTERFACE_H_
#define PLUGIN_PLUGIN_INTERFACE_H_

#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/// Immutable, process-lived contract owned by the interface library.
/// Callbacks must not throw or enter the manager. validate_instance returns
/// nonzero only if all slots required at the requested minor are implemented.
typedef struct plugin_interface {
  uint32_t size;
  uint32_t major_version;
  uint32_t minor_version;
  uint32_t shared;
  const char * interface_id;
  uintptr_t (*get_type)(void);
  int32_t (*validate_instance)(void * instance, uint32_t minor_version);
} plugin_interface_t;
#ifdef __cplusplus
}
#endif

#endif  // PLUGIN_PLUGIN_INTERFACE_H_
