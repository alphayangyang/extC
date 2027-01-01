/* Move a file or directory into an empty destination on the same filesystem.
 * Package validation, ownership checks and transaction rollback live in extC. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

int32_t fqPackageMove(const uint8_t *a, int64_t n, const uint8_t *b, int64_t m) {
    if (n <= 0 || m <= 0 || memchr(a,0,n) || memchr(b,0,m)) return 0;
    char *from = strndup((const char *)a,n), *to = strndup((const char *)b,m);
    int ok = 0;
    if (from && to) {
#if defined(__linux__) && defined(RENAME_NOREPLACE)
        ok = renameat2(AT_FDCWD,from,AT_FDCWD,to,RENAME_NOREPLACE) == 0;
#elif defined(__APPLE__)
        ok = renamex_np(from,to,RENAME_EXCL) == 0;
#else
        struct stat st;
        ok = lstat(to,&st) && errno == ENOENT && rename(from,to) == 0;
#endif
    }
    free(from);
    free(to);
    return ok;
}
