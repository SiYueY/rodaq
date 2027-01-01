#ifndef TEXT_FORMATTER_H_
#define TEXT_FORMATTER_H_
#include <plugin/plugin_interface.h>
#include <plugin/plugin_error.h>
#include <text/visibility.h>
#include <stddef.h>
#ifdef __cplusplus
#include <type_traits>
#endif
#ifdef __cplusplus
extern "C" {
#endif
/// Borrow NUL-terminated UTF-8 for one call. Empty strings are valid.
/// Only success transfers one text_copy allocation to the caller (text_free).
/// On failure leave the output untouched and free any private temporary.
typedef struct text_formatter_ops {
  int32_t (*upper)(void *, const char *, char **);
  int32_t (*lower)(void *, const char *, char **);
} text_formatter_ops_t;
// Published 1.0 and 1.1 prefixes must agree in both author and caller builds.
#ifdef __cplusplus
static_assert(offsetof(text_formatter_ops_t, upper) == 0);
static_assert(offsetof(text_formatter_ops_t, lower) == sizeof(void (*)(void)));
static_assert(sizeof(text_formatter_ops_t) == 2 * sizeof(void (*)(void)));
static_assert(alignof(text_formatter_ops_t) == alignof(void (*)(void)));
static_assert(std::is_same_v<
              decltype(text_formatter_ops_t::upper), int32_t (*)(void *, const char *, char **)>);
static_assert(std::is_same_v<
              decltype(text_formatter_ops_t::lower), int32_t (*)(void *, const char *, char **)>);
#else
_Static_assert(offsetof(text_formatter_ops_t, upper) == 0, "upper moved");
_Static_assert(offsetof(text_formatter_ops_t, lower) == sizeof(void (*)(void)), "lower moved");
_Static_assert(sizeof(text_formatter_ops_t) == 2 * sizeof(void (*)(void)), "wrong size");
_Static_assert(_Alignof(text_formatter_ops_t) == _Alignof(void (*)(void)), "wrong alignment");
_Static_assert(
    _Generic(
        ((text_formatter_ops_t *)0)->upper, int32_t (*)(void *, const char *, char **) : 1,
        default : 0),
    "upper changed");
_Static_assert(
    _Generic(
        ((text_formatter_ops_t *)0)->lower, int32_t (*)(void *, const char *, char **) : 1,
        default : 0),
    "lower changed");
#endif

TEXT_PUBLIC char * text_copy(const char * input);
TEXT_PUBLIC void text_free(char * result);
TEXT_PUBLIC const plugin_interface_t * text_formatter_descriptor(void);
TEXT_PUBLIC int32_t text_formatter_query(
    uint32_t major, uint32_t minor, uint32_t index, uint32_t bytes,
    const text_formatter_ops_t ** out);
// Plugin-local implementation symbols. Only the registration entry is exported.
extern const text_formatter_ops_t text_formatter_operations;
void * text_create(void);
void text_destroy(void * data);
#ifdef __cplusplus
}
#endif
#endif
