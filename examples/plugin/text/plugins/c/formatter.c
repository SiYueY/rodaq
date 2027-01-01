#include <text/formatter.h>

static int32_t convert(const char * text, char ** out, int lower) {
  char * data = text_copy(text);
  for (char * p = data; *p; ++p) {
    if (lower && *p >= 'A' && *p <= 'Z') {
      *p += 'a' - 'A';
    } else if (!lower && *p >= 'a' && *p <= 'z') {
      *p -= 'a' - 'A';
    }
  }
  *out = data;
  return PLUGIN_OK;
}
static int32_t upper(void * state, const char * text, char ** out) {
  (void)state;
  return convert(text, out, 0);
}
static int32_t lower(void * state, const char * text, char ** out) {
  (void)state;
  return convert(text, out, 1);
}
const text_formatter_ops_t text_formatter_operations = {upper, lower};
