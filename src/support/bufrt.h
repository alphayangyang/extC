#ifndef EXTC_BUFRT_H
#define EXTC_BUFRT_H
#include "base.h"

/** @brief Append the plate support code, including the memory primitives only if still needed. */
void plateRtEmitRuntime(Buf *out, bool memoryEmitted);
/** @brief Emit the selected threading mode with a real reference revocation hook or a no-op for
 * products without a slot table. */
void bufRtEmitRuntime(Arena *a, Buf *out, int mt, int rcTier);

#endif
