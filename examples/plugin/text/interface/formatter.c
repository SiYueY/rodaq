#include "formatter.h"
#include <text/formatter.h>
#include <stddef.h>

G_DEFINE_INTERFACE(TextFormatter, text_formatter, G_TYPE_OBJECT)
static void text_formatter_default_init(TextFormatterInterface * methods) { (void)methods; }

char * text_copy(const char * input) { return g_strdup(input); }
void text_free(char * result) { g_free(result); }
static uintptr_t formatter_type(void) { return text_formatter_get_type(); }
static int32_t ready(void * object, uint32_t minor) {
  if (!TEXT_IS_FORMATTER(object) || minor > 1) {
    return 0;
  }
  TextFormatterInterface * table = TEXT_FORMATTER_GET_IFACE(object);
  return table->upper && (!minor || table->lower);
}
const plugin_interface_t * text_formatter_descriptor(void) {
  static const plugin_interface_t descriptor = {
      sizeof(plugin_interface_t), 1, 1, 0, "org.example.text.Formatter", formatter_type, ready};
  return &descriptor;
}
static int32_t format(void * object, const char * input, char ** out, gboolean lower) {
  if (!TEXT_IS_FORMATTER(object) || !out || !input || !g_utf8_validate(input, -1, NULL)) {
    return PLUGIN_INVALID;
  }
  TextFormatterInterface * table = TEXT_FORMATTER_GET_IFACE(object);
  if (lower && (!table->lower || GPOINTER_TO_UINT(g_object_get_data(object, "plugin-level")) < 2)) {
    return PLUGIN_UNSUPPORTED;
  }
  char * result = (lower ? table->lower : table->upper)(object, input);
  if (!result || !g_utf8_validate(result, -1, NULL)) {
    text_free(result);
    return PLUGIN_FAILED;
  }
  *out = result;
  return PLUGIN_OK;
}
static int32_t upper(void * state, const char * input, char ** out) {
  return format(state, input, out, FALSE);
}
static int32_t lower(void * state, const char * input, char ** out) {
  return format(state, input, out, TRUE);
}
int32_t text_formatter_query(
    uint32_t major, uint32_t minor, uint32_t index, uint32_t bytes,
    const text_formatter_ops_t ** out) {
  static const text_formatter_ops_t methods = {upper, lower};
  if (!out) {
    return PLUGIN_INVALID;
  }
  *out = NULL;
  if (major != 1 || minor > 1 || index != 1 ||
      bytes != (minor ? sizeof(methods) : offsetof(text_formatter_ops_t, lower))) {
    return PLUGIN_ABI;
  }
  *out = &methods;
  return PLUGIN_OK;
}
