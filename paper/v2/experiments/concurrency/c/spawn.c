#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

static void *noop(void *p) { return (void *)((intptr_t)p + 1); }

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

int main(void) {
    const int rounds = 2000, warm = 200;
    int64_t acc = 0;
    for (int i = 0; i < warm; i++) {
        pthread_t t;
        pthread_create(&t, NULL, noop, (void *)(intptr_t)i);
        void *r;
        pthread_join(t, &r);
    }
    int64_t t0 = now_ns();
    for (int i = 0; i < rounds; i++) {
        pthread_t t;
        pthread_create(&t, NULL, noop, (void *)(intptr_t)i);
        void *r;
        pthread_join(t, &r);
        acc += (intptr_t)r;
    }
    int64_t dt = now_ns() - t0;
    printf("spawn_us=%.2f total_ns=%lld acc=%lld\n", (double)dt / rounds / 1000.0,
           (long long)dt, (long long)acc);
    return 0;
}
