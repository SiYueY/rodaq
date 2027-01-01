#ifndef TEXT_GI_FORMATTER_H_
#define TEXT_GI_FORMATTER_H_
#include <glib-object.h>
#include <text/visibility.h>

TEXT_PUBLIC G_DECLARE_INTERFACE(TextFormatter, text_formatter, TEXT, FORMATTER, GObject)
struct _TextFormatterInterface {
  GTypeInterface parent;
  /**
   * TextFormatterInterface::upper:
   * @input: borrowed UTF-8
   * Returns: (transfer full) (nullable): formatted text
   */
  gchar * (*upper)(TextFormatter * self, const gchar * input);
  /**
   * TextFormatterInterface::lower:
   * @input: borrowed UTF-8
   * Returns: (transfer full) (nullable): formatted text
   */
  gchar * (*lower)(TextFormatter * self, const gchar * input);
};
#endif
