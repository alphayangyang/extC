/* External storage can expire while the allocating Arena remains alive. */
#include "mir_c.h"
#include "rt_lease.inc"

/** @brief Emit the generation registry only for programs using external views. */
void mirEmitLeases(Buf *out) {
    bufPutn(out, (const char *)extc_rt_lease, extc_rt_lease_len);
}
