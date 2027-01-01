#ifndef PLUGIN_PLUGIN_MANAGER_H_
#define PLUGIN_PLUGIN_MANAGER_H_

#include <plugin/plugin_error.h>
#include <plugin/visibility.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct plugin_manager_handle plugin_manager_handle_t;
typedef struct plugin_interface plugin_interface_t;

/// All pointers expire when the visitor returns. An invalid contract has
/// versions_valid == 0 if its numeric versions could not be decoded.
typedef struct plugin_info_view {
  uint32_t size;
  const char * plugin_id;
  const char * name;
  const char * description;
  const char * version;
  const char * interface_id;
  uint32_t versions_valid;
  uint32_t interface_major;
  uint32_t interface_minor;
  const char * language;
  const char * const * dependencies;
  uint32_t dependency_count;
  uint32_t active;
  uint32_t metadata_valid;
} plugin_info_view_t;

/// Return PLUGIN_OK to continue, or a platform error to stop. Never throw.
typedef int32_t (*plugin_visitor_t)(const plugin_info_view_t * info, void * context);

/// Create an owner-thread manager from a nonempty list of trusted directories.
/// enable_python must be 0 or 1. On failure *manager is null. Optional diagnostic
/// storage belongs to the caller and is terminated when capacity is nonzero.
PLUGIN_PUBLIC int32_t plugin_manager_create(
    const char * const * directories, uint32_t directory_count, uint32_t enable_python,
    plugin_manager_handle_t ** manager, char * error_buffer, uint32_t error_capacity);

/// Call once on the owner thread outside callbacks, after releasing all objects.
/// A non-null manager destroyed on another thread or inside a control callback terminates the
/// process. Null is allowed. Control calls below reject reentry and foreign threads.
PLUGIN_PUBLIC void plugin_manager_destroy(plugin_manager_handle_t * manager);

/// Register a process-lived descriptor. The first syntactically valid activation
/// freezes new registrations even if the module is missing. Repeating the same
/// pointer remains valid unless the manager has entered cleanup-only mode.
PLUGIN_PUBLIC int32_t
plugin_register_interface(plugin_manager_handle_t * manager, const plugin_interface_t * contract);

/// Visit current candidates synchronously without loading modules. The view
/// and its strings are borrowed only until the visitor returns. Do not reenter.
PLUGIN_PUBLIC int32_t
plugin_visit(plugin_manager_handle_t * manager, plugin_visitor_t visit, void * context);

/// Discover additions only. Never swaps code of a previously seen module.
PLUGIN_PUBLIC int32_t plugin_rescan(plugin_manager_handle_t * manager);

/// Admit the module and its fixed dependencies together. Inspect cleanup_only on failure.
PLUGIN_PUBLIC int32_t plugin_activate(plugin_manager_handle_t * manager, const char * plugin_id);

/// Close admission, including fixed dependants. Held objects remain usable.
PLUGIN_PUBLIC int32_t plugin_deactivate(plugin_manager_handle_t * manager, const char * plugin_id);

/// Obtain one owned reference for the exact registered contract. On failure
/// *instance is null. A minimum above the implementation returns UNSUPPORTED.
PLUGIN_PUBLIC int32_t plugin_acquire(
    plugin_manager_handle_t * manager, const char * plugin_id, const plugin_interface_t * contract,
    uint32_t minimum_minor, void ** instance);

/// Release an acquired reference on the owner thread. Null is allowed.
PLUGIN_PUBLIC void plugin_release(void * instance);

/// On success *drained is 1 only when unloaded with no live managed objects.
PLUGIN_PUBLIC int32_t
plugin_is_drained(plugin_manager_handle_t * manager, const char * plugin_id, uint32_t * drained);

/// Owner only, outside callbacks. Null when unavailable or last operation succeeded.
PLUGIN_PUBLIC const plugin_error_info_t * plugin_last_error(plugin_manager_handle_t * manager);
#ifdef __cplusplus
}
#endif

#endif  // PLUGIN_PLUGIN_MANAGER_H_
