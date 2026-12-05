#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#define RTT 100000
#define WARM 2000

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t to_echo = PTHREAD_COND_INITIALIZER;
static pthread_cond_t to_main = PTHREAD_COND_INITIALIZER;
static int64_t slot;
static int has, stop;

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void *echo(void *p) {
    (void)p;
    pthread_mutex_lock(&mu);
    for (;;) {
        while (!has && !stop) pthread_cond_wait(&to_echo, &mu);
        if (stop && !has) break;
        slot = slot + 1;
        has = 0;
        pthread_cond_signal(&to_main);
    }
    pthread_mutex_unlock(&mu);
    return NULL;
}

static void rtt_once(void) {
    pthread_mutex_lock(&mu);
    has = 1;
    pthread_cond_signal(&to_echo);
    while (has) pthread_cond_wait(&to_main, &mu);
    pthread_mutex_unlock(&mu);
}

int main(void) {
    pthread_t th;
    pthread_create(&th, NULL, echo, NULL);
    for (int i = 0; i < WARM; i++) rtt_once();
    int64_t t0 = now_ns();
    for (int i = 0; i < RTT; i++) rtt_once();
    int64_t dt = now_ns() - t0;
    pthread_mutex_lock(&mu);
    stop = 1; has = 1;
    pthread_cond_signal(&to_echo);
    pthread_mutex_unlock(&mu);
    pthread_join(th, NULL);
    printf("rtt_ns=%.1f total_ns=%lld slot=%lld\n", (double)dt / RTT, (long long)dt,
           (long long)slot);
    return 0;
}
