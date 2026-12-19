#define _GNU_SOURCE
#include <mymalloc.h>
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
static size_t mapped;
void *vmalloc(void *hint, size_t n) {
    assert(n && n % 4096 == 0);
    void *p = mmap(hint, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
    mapped += n;
    return p;
}
void vmfree(void *p, size_t n) {
    assert(!munmap(p, n));
    mapped -= n;
}
static void finish_case(const char *name, size_t requested, size_t observed) {
    printf("METRIC %s requested=%zu mapped=%zu ratio=%.6f\n",
           name, requested, observed, (double)observed / (double)requested);
    mymalloc_trim();
#ifndef SPACE_BASELINE
    assert(!mapped);
#endif
}
static void dense_mixed(void) {
    enum { N = 32768 };
    void **objects = malloc(N * sizeof *objects);
    assert(objects);
    size_t requested = 0;
    for (unsigned i = 0; i < N; ++i) {
        size_t n = 1 + (i * 193u % 4096u);
        unsigned char *p = mymalloc(n);
        assert(p && !((uintptr_t)p & 7));
        p[0] = (unsigned char)(i * 3u);
        p[n - 1] = (unsigned char)(i * 7u);
        objects[i] = p;
        requested += n;
    }
    size_t observed = mapped;
    for (unsigned i = 0; i < N; ++i) {
        size_t n = 1 + (i * 193u % 4096u);
        unsigned char *p = objects[i];
        assert(p[0] == (unsigned char)(i * 3u));
        assert(p[n - 1] == (unsigned char)(i * 7u));
        myfree(p);
    }
    free(objects);
    finish_case("dense", requested, observed);
}
static void uniform_size(const char *name, size_t size, unsigned count) {
    void **objects = malloc((size_t)count * sizeof *objects);
    assert(objects);
    for (unsigned i = 0; i < count; ++i) {
        unsigned char *p = mymalloc(size);
        assert(p && !((uintptr_t)p & 7));
        p[0] = (unsigned char)i;
        p[size - 1] = (unsigned char)(i ^ 0x5a);
        objects[i] = p;
    }
    size_t observed = mapped;
    for (unsigned i = 0; i < count; ++i) {
        unsigned char *p = objects[i];
        assert(p[0] == (unsigned char)i);
        assert(p[size - 1] == (unsigned char)(i ^ 0x5a));
        myfree(p);
    }
    free(objects);
    finish_case(name, size * (size_t)count, observed);
}
static void sparse_8(void) {
    enum { N = 32768 };
    void **objects = malloc(N * sizeof *objects);
    assert(objects);
    for (unsigned i = 0; i < N; ++i) {
        objects[i] = mymalloc(8);
        assert(objects[i] && !((uintptr_t)objects[i] & 7));
        *(unsigned long *)objects[i] = i;
    }
    uintptr_t pages[128];
    void *survivors[128];
    size_t kept = 0;
    for (unsigned i = 0; i < N; ++i) {
        uintptr_t page = (uintptr_t)objects[i] & ~(uintptr_t)4095;
        size_t j = 0;
        while (j < kept && pages[j] != page) ++j;
        if (j == kept) {
            assert(kept < 128);
            pages[kept] = page;
            survivors[kept++] = objects[i];
        } else myfree(objects[i]);
    }
    for (size_t i = 0; i < kept; ++i) assert(*(unsigned long *)survivors[i] < N);
    size_t live = kept * 8;
    printf("METRIC sparse kept=%zu live=%zu mapped=%zu ratio=%.6f\n",
           kept, live, mapped, (double)mapped / (double)live);
    for (size_t i = 0; i < kept; ++i) myfree(survivors[i]);
    free(objects);
    mymalloc_trim();
#ifndef SPACE_BASELINE
    assert(!mapped);
#endif
}
struct free_job {
    void **objects;
    size_t count, id, stride;
};
static void *free_worker(void *argument) {
    struct free_job *job = argument;
    for (size_t i = job->id; i < job->count; i += job->stride) {
        unsigned char *p = job->objects[i];
        assert(p[0] == i % 251u);
        assert(p[63] == (unsigned char)(i * 7u % 251u));
        myfree(p);
    }
    return NULL;
}
static void parallel_shared_pages(void) {
    enum { N = 8192, SIZE = 64, THREADS = 4 };
    void **objects = malloc(N * sizeof *objects);
    assert(objects);
    for (size_t i = 0; i < N; ++i) {
        unsigned char *p = mymalloc(SIZE);
        assert(p && !((uintptr_t)p & 7));
        p[0] = (unsigned char)(i % 251u);
        p[SIZE - 1] = (unsigned char)(i * 7u % 251u);
        objects[i] = p;
    }
    size_t observed = mapped;
    pthread_t threads[THREADS];
    struct free_job jobs[THREADS];
    for (unsigned t = 0; t < THREADS; ++t) {
        jobs[t] = (struct free_job){objects, N, t, THREADS};
        assert(!pthread_create(&threads[t], NULL, free_worker, &jobs[t]));
    }
    for (unsigned t = 0; t < THREADS; ++t) assert(!pthread_join(threads[t], NULL));
    free(objects);
    finish_case("parallel", (size_t)N * SIZE, observed);
}
int main(int argc, char **argv) {
    const char *only = argc > 1 ? argv[1] : NULL;
    if (!only || !strcmp(only, "dense")) dense_mixed();
    if (!only || !strcmp(only, "boundary2048")) uniform_size("boundary2048", 2048, 8192);
    if (!only || !strcmp(only, "boundary4096")) uniform_size("boundary4096", 4096, 2048);
    if (!only || !strcmp(only, "exact8192")) uniform_size("exact8192", 8192, 512);
    if (!only || !strcmp(only, "sparse")) sparse_8();
    if (!only || !strcmp(only, "parallel")) parallel_shared_pages();
    return 0;
}
