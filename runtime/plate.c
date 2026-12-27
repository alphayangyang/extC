#ifndef EXTC_VM_H
#include "platform/memory.h"
#endif

uint64_t extc_plate_page(void) { return extc_page_size(); }
uint8_t *extc_plate_reserve(uint64_t n) {
    if (!n || n > SIZE_MAX || n > INT64_MAX || !extc_page_size()) return NULL;
    return extc_vm_reserve((size_t)n);
}
int32_t extc_plate_commit(uint8_t *p, uint64_t n) {
    return n <= SIZE_MAX && extc_vm_commit(p, (size_t)n) ? 0 : -1;
}
int32_t extc_plate_protect(uint8_t *p, uint64_t n, int32_t mode) {
    if (mode < 0 || mode > 2 || n > SIZE_MAX) return -1;
    return !n || extc_vm_protect(p, (size_t)n, mode) ? 0 : -1;
}
int32_t extc_plate_release(uint8_t *p, uint64_t n) {
    return n <= SIZE_MAX && extc_vm_release(p, (size_t)n) ? 0 : -1;
}
