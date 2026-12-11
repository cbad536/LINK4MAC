// Shared memory between LINK4MAC and its audio worker (audio.c, worker.c).
//
// The worker is the only process that opens LINK4MACrx-feed and LINK4MACtx-tap. LINK4MAC restarts it after
// every rate change on a pair: seen live, a process that had one of these devices open when its rate changed
// kept running at the old rate (reader or writer drifted away, zeros), while a new process worked at once.
// LINK4MAC itself keeps the LiNK500MP input (the hold), the LiNK500MP output and the converters, so a worker
// restart never touches Bluetooth.
//
//   ring a: LINK4MAC -> worker, mono Float32 at the LINK4MACrx rate (converted receive audio)
//   ring b: worker -> LINK4MAC, mono Float32 at the LINK4MACtx rate (transmit audio from apps)
#ifndef L4_SHM_H
#define L4_SHM_H

#include <stdint.h>
#include <stdatomic.h>

#define L4_SHM_MAGIC   0x4C34534Du   // 'L4SM'
#define L4_SHM_VERSION 1u
#define L4_SHM_RING    (5u * 48000u) // 5 s at 48 kHz (R-4); the buffer_seconds setting can only lower it

typedef struct {
    _Atomic uint64_t w, r;
    uint64_t cap;                    // frames used, <= L4_SHM_RING
} L4ShmRing;

typedef struct {
    uint32_t magic, version;
    _Atomic uint32_t workerPid;
    _Atomic uint32_t feedRate, tapRate;     // rates the worker opened its devices at; 0 = not open
    _Atomic uint32_t primingA;              // worker: ring a is (re)filling to the target before playing
    _Atomic uint64_t gapsA, gapFramesA, overflowA, overflowB;
    _Atomic uint64_t workerBeats;           // worker increments this every 0.25 s
    uint32_t targetFramesA;                 // priming target for ring a, set by LINK4MAC before starting a worker
    L4ShmRing a, b;
    float dataA[L4_SHM_RING];
    float dataB[L4_SHM_RING];
} L4Shm;

L4Shm* l4_shm_map(const char* path, int create);   // NULL on failure

static inline uint64_t l4_ring_depth(L4ShmRing* r) {
    return atomic_load_explicit(&r->w, memory_order_acquire) - atomic_load_explicit(&r->r, memory_order_acquire);
}
// Producer. Returns frames that didn't fit (a fault: counted by the caller, never planned).
static inline uint32_t l4_ring_push(L4ShmRing* r, float* data, const float* src, uint32_t n) {
    uint64_t w = atomic_load_explicit(&r->w, memory_order_relaxed), rd = atomic_load_explicit(&r->r, memory_order_acquire);
    uint64_t room = r->cap - (w - rd);
    uint32_t lost = 0;
    if (n > room) { lost = n - (uint32_t)room; n = (uint32_t)room; }
    for (uint32_t i = 0; i < n; i++) data[(w + i) % r->cap] = src[i];
    atomic_store_explicit(&r->w, w + n, memory_order_release);
    return lost;
}
// Consumer. Returns frames copied (<= n).
static inline uint32_t l4_ring_pull(L4ShmRing* r, const float* data, float* dst, uint32_t n) {
    uint64_t rd = atomic_load_explicit(&r->r, memory_order_relaxed), w = atomic_load_explicit(&r->w, memory_order_acquire);
    uint64_t avail = w - rd;
    uint32_t got = avail < n ? (uint32_t)avail : n;
    for (uint32_t i = 0; i < got; i++) dst[i] = data[(rd + i) % r->cap];
    atomic_store_explicit(&r->r, rd + got, memory_order_release);
    return got;
}

#endif
