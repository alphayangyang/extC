/* Embed runtime C by capability. The OS selection belongs to memory.h. */
#include "bufrt.h"
#include "rt_memory.inc"
#include "rt_plate.inc"
#include "rt_buffer.inc"

/** @brief Append the plate support code, including the memory primitives only if still needed. */
void plateRtEmitRuntime(Buf *out, bool memoryEmitted) {
    if (!memoryEmitted) bufPutn(out, (const char *)extc_rt_memory, extc_rt_memory_len);
    bufPutn(out, (const char *)extc_rt_plate, extc_rt_plate_len);
}

/** @brief Emit the selected threading mode with a real reference revocation hook or a no-op for
 * products without a slot table. */
void bufRtEmitRuntime(Arena *a, Buf *out, int mt, int rcTier) {
    (void)a;
    bufPuts(out, mt ? "#define EXTC_BUF_MT 1" "\n" : "#define EXTC_BUF_MT 0" "\n");
    bufPutn(out, (const char *)extc_rt_memory, extc_rt_memory_len);
    bufPutn(out, (const char *)extc_rt_buffer, extc_rt_buffer_len);
    /* releaseRefs names the slot table, so its body goes out only when this product carries
     * that table. A reclaim-idle product has neither the table nor the runtime, and spelling
     * a rc name in its text is exactly what stopped such a shape from counting as idle. */
    if (rcTier) {
        bufPuts(out, "/* Structural revocation for a buffer whose elements carry references: the elements in [from, to) are dropped, so the\n * external edges their slots hold stop being edges (see the slot table in the reclamation runtime). Without this the\n * table keeps the dropped values as mark seeds for as long as the reservation exists, which turns a reused buffer into\n * an unbounded root set. Cost is one pass over the table per structural action, independent of the element count.\n *\n * Compiled out of programs that carry no reclamation runtime (EXTC_RC_TIER is undefined there): such a program has no\n * slot table, so there is nothing to revoke. */\nint32_t extc_buf_releaseRefs(uint8_t *at, int64_t esz, int64_t from, int64_t to) {\n#if defined(EXTC_RC_TIER)\n    if (!at || esz <= 0 || to <= from) return 0;\n    extc_rc_pinDropRange((void *)(at + (size_t)from * (size_t)esz), (void *)(at + (size_t)to * (size_t)esz));\n    return 1;\n#else\n    (void)at; (void)esz; (void)from; (void)to;\n    return 0;\n#endif\n}\n\n");
    } else {
        bufPuts(out, "int32_t extc_buf_releaseRefs(uint8_t *at, int64_t esz, int64_t from, int64_t to) {\n");
        bufPuts(out, "    (void)at; (void)esz; (void)from; (void)to;\n");
        bufPuts(out, "    return 0;\n}\n\n");
    }
}
