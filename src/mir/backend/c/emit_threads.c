#include "emit_internal.h"

/* Native task storage. A successful receive attaches the result Arena to
 * its selected parent without moving the storage or its outstanding leases. */

/** @brief Emit a bounded native-thread provider for nurseries and parallel loops. */
void mcThreadRuntime(Buf *out, bool console, bool state, const MirRuntime *rt,
                     const ProviderCatalog *abi, bool polling) {
    const bool always = true, isolated = rt->isolated, sharedHeap = rt->joint && !isolated;
    const bool raw = rt->raw, pool = rt->pool, leases = rt->leases;
    const bool mixed = rt->mixed, results = rt->jointResults;
    const char *driver = abi && abi->executor ? abi->executor : "extc_thread";
    if (abi && abi->executorBody) bufPuts(out, abi->executorBody);
#define DRIVER(before, after) bufPuts(out, before); bufPuts(out, driver); bufPuts(out, after);
#define PART(enabled, source) do { if (enabled) bufPuts(out, source); } while (0);
#include "../../../../stdlib/std/sys/tasks.inc"
#undef PART
#undef DRIVER
}
