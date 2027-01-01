// Synthetic 1.0 caller. No newer Text headers or second slot are visible.
#include <plugin/plugin.h>
#include <plugin/plugin_interface.h>
#include <string.h>

typedef struct text_formatter_ops {
  int32_t (*upper)(void *, const char *, char **);
} text_formatter_ops_t;

extern const plugin_interface_t * text_formatter_descriptor(void);
extern int32_t text_formatter_query(
    uint32_t, uint32_t, uint32_t, uint32_t, const text_formatter_ops_t **);
extern void text_free(char *);

int main(int argc, char ** argv) {
  if (argc != 3 && argc != 4) {
    return 2;
  }
  const char * directory = argv[1];
  plugin_manager_handle_t * manager = NULL;
  const text_formatter_ops_t * ops = NULL;
  const plugin_interface_t * contract = text_formatter_descriptor();
  void * object = NULL;
  if (plugin_manager_create(
          &directory, 1, strstr(argv[2], "_python_") != NULL, &manager, NULL, 0) ||
      plugin_register_interface(manager, contract) || plugin_activate(manager, argv[2]) ||
      plugin_acquire(manager, argv[2], contract, 0, &object) ||
      text_formatter_query(1, 0, 1, sizeof(*ops), &ops)) {
    return 1;
  }
  char sentinel = 0;
  char * output = &sentinel;
  int32_t status = ops->upper(object, "abc", &output);
  int ok;
  if (argc == 4) {
    ok = status == PLUGIN_FAILED && output == &sentinel;
  } else {
    ok = !status && output && !strcmp(output, "ABC");
    if (!status && output != &sentinel) {
      text_free(output);
    }
  }
  plugin_release(object);
  plugin_manager_destroy(manager);
  return ok ? 0 : 1;
}
