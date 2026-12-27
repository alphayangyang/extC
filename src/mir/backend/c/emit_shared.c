#include "emit_internal.h"

#include "rt_shared.inc"

/** @brief Emit the shared provider only for programs using it. */
void mcSharedRuntime(Buf *out) {
    bufPutn(out, (const char *)extc_rt_shared, extc_rt_shared_len);
}
