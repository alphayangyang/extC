#include "emit_internal.h"

#include "rt_wake.inc"
#include "rt_channels.inc"

/** @brief Emit the channels provider only for programs using it. */
void mcChannelRuntime(Buf *out, bool threads, bool wake) {
    if (!threads) bufPuts(out, "static inline bool task_stopping(void) { return false; }\n");
    if (wake) bufPutn(out, (const char *)extc_rt_wake, extc_rt_wake_len);
    bufPutn(out, (const char *)extc_rt_channels, extc_rt_channels_len);
}
