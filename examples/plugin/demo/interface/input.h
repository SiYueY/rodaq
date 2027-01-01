#ifndef DEMO_INPUT_H_
#define DEMO_INPUT_H_
#include <demo/visibility.h>
#include <glib-object.h>
DEMO_PUBLIC G_DECLARE_FINAL_TYPE(DemoInput, demo_input, DEMO, INPUT, GObject)
/**
 * demo_input_compute:
 * @input: borrowed pair of service handles
 * @result: (out): combined result
 */
DEMO_PUBLIC gint32 demo_input_compute(DemoInput * input, gint64 * result);
#endif
