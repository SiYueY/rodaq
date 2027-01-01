#include "formatter.h"
#include <plugin/plugin_registration.h>
#include <text/formatter.h>

static char * upper(TextFormatter * self, const char * input) {
  char * result = NULL;
  return text_formatter_operations.upper(plugin_get_instance_data(self), input, &result) ? NULL
                                                                                         : result;
}
#if TEXT_MINOR
static char * lower(TextFormatter * self, const char * input) {
  char * result = NULL;
  return text_formatter_operations.lower(plugin_get_instance_data(self), input, &result) ? NULL
                                                                                         : result;
}
#endif
static void initialize(void * vtable, void * context) {
  (void)context;
  TextFormatterInterface * table = vtable;
  table->upper = upper;
#if TEXT_MINOR
  table->lower = lower;
#endif
}
void plugin_attach(void * module) {
  if (text_formatter_operations.upper && (!TEXT_MINOR || text_formatter_operations.lower)) {
    plugin_register_extension(
        module, text_formatter_get_type(), initialize, text_create, text_destroy, TEXT_MINOR);
  }
}
