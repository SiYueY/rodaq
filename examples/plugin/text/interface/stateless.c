#include <text/formatter.h>
void * text_create(void) {
  static char token;
  return &token;
}
void text_destroy(void * data) { (void)data; }
