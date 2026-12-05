#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define PRODUCERS 4
#define PER 250000
#define CAP 1024
#define TOTAL (PRODUCERS * PER)

typedef struct {
    int64_t *buf;
    int cap, n, head, tail, closed;
    pthread_mutex_t mu;
    pthread_cond_t not_empty, not_full;
} chan;

static void chan_init(chan *c, int cap) {
    c->buf = malloc(sizeof(int64_t) * cap);
    c->cap = cap; c->n = 0; c->head = 0; c->tail = 0; c->closed = 0;
    pthread_mutex_init(&c->mu, NULL);
    pthread_cond_init(&c->not_empty, NULL);
    pthread_cond_init(&c->not_full, NULL);
}

static void chan_send(chan *c, int64_t v) {
    pthread_mutex_lock(&c->mu);
    while (c->n == c->cap) pthread_cond_wait(&c->not_full, &c->mu);
    c->buf[c->tail] = v;
    c->tail = (c->tail + 1) % c->cap;
    c->n++;
    pthread_cond_signal(&c->not_empty);
    pthread_mutex_unlock(&c->mu);
}

static int chan_recv(chan *c, int64_t *v) {
    pthread_mutex_lock(&c->mu);
    while (c->n == 0 && !c->closed) pthread_cond_wait(&c->not_empty, &c->mu);
    if (c->n == 0) { pthread_mutex_unlock(&c->mu); return 0; }
    *v = c->buf[c->head];
    c->head = (c->head + 1) % c->cap;
    c->n--;
    pthread_cond_signal(&c->not_full);
    pthread_mutex_unlock(&c->mu);
    return 1;
}

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

typedef struct { chan *c; int64_t base; } prod_arg;

static void *produce(void *p) {
    prod_arg *a = p;
    for (int i = 0; i < PER; i++) chan_send(a->c, a->base + i);
    return NULL;
}

int main(void) {
    chan c;
    chan_init(&c, CAP);
    pthread_t th[PRODUCERS];
    prod_arg args[PRODUCERS];
    int64_t t0 = now_ns();
    for (int i = 0; i < PRODUCERS; i++) {
        args[i].c = &c; args[i].base = (int64_t)i * PER;
        pthread_create(&th[i], NULL, produce, &args[i]);
    }
    int64_t sum = 0, got = 0, v;
    while (got < TOTAL) {
        if (chan_recv(&c, &v)) { sum += v; got++; }
        else break;
    }
    int64_t dt = now_ns() - t0;
    for (int i = 0; i < PRODUCERS; i++) pthread_join(th[i], NULL);
    printf("chan_ms=%.1f total_ns=%lld sum=%lld got=%lld\n", (double)dt / 1e6,
           (long long)dt, (long long)sum, (long long)got);
    return 0;
}
