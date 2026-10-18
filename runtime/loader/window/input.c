/* Input sink shared by the backends. Kept tiny on purpose: the backends do the
 * translation, main.c installs the sink, jni/input.c turns events into calls on
 * the engine's exported Java_..._nativePass* entry points. */
#include "window.h"

#include <stddef.h>

static PbxInputSink g_sink;
static void *g_user;

void pbx_input_set_sink(PbxInputSink sink, void *user) {
    g_sink = sink;
    g_user = user;
}

void pbx_input_emit(const PbxInputEvent *ev) {
    if (g_sink && ev) g_sink(ev, g_user);
}
