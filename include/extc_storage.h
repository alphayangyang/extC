#ifndef EXTC_STORAGE_H
#define EXTC_STORAGE_H
#include <stddef.h>

/* Compile the MIR-generated translation unit with -DEXTC_CUSTOM_STORAGE.
 * Return NULL on exhaustion. Successful requests must remain disjoint,
 * writable and stable until released. No initial contents are assumed.
 * The provider spans all invocations of the linked product. It must not
 * reenter the runtime, and must support cross-thread returns if used with
 * worker tasks. See the storage contract for separate VM operations. */
#ifdef __cplusplus
extern "C" {
#endif
void *extc_storage_acquire(size_t bytes, size_t alignment);
void extc_storage_release(void *p, size_t bytes, size_t alignment);
#ifdef __cplusplus
}
#endif
#endif
