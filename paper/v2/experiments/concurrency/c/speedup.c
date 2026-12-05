#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#define N 800000000LL
#define MASK 4611686018427387903LL

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

typedef struct { int64_t lo, hi; int64_t sum; } range;

static void *work(void *p) {
    range *r = p;
    int64_t s = 0;
    for (int64_t i = r->lo; i < r->hi; i++) s = (s + i * i) & MASK;
    r->sum = s;
    return NULL;
}

static int64_t shard(int tasks, int64_t n) {
    pthread_t th[8];
    range r[8];
    int64_t acc = 0;
    for (int k = 0; k < tasks; k++) {
        r[k].lo = (int64_t)k * n / tasks;
        r[k].hi = (int64_t)(k + 1) * n / tasks;
        pthread_create(&th[k], NULL, work, &r[k]);
    }
    for (int k = 0; k < tasks; k++) {
        pthread_join(th[k], NULL);
        acc ^= r[k].sum;
    }
    return acc;
}

int main(void) {
    printf("serial_check=%lld\n", (long long)shard(1, N));
    int ts[4] = {1, 2, 4, 8};
    for (int i = 0; i < 4; i++) {
        int64_t t0 = now_ns();
        int64_t acc = shard(ts[i], N);
        int64_t dt = now_ns() - t0;
        printf("tasks=%d ms=%lld check=%lld\n", ts[i], (long long)(dt / 1000000), (long long)acc);
    }
    return 0;
}
