/* This folds to one target constant, including for cross builds. */
int64_t extc_path_windows(void) {
#ifdef _WIN32
    return 1;
#else
    return 0;
#endif
}
/* The source can be a subview of the destination. Check before mutating
 * the owner. Avoid subtraction or ordering of unrelated C pointers. */
int64_t extc_path_shares(const uint8_t *dst, int64_t len, const uint8_t *src) {
    return len > 0 && (uintptr_t)src - (uintptr_t)dst < (uintptr_t)len;
}
