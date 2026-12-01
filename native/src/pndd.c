/* Boolean network decision diagrams. The task/ownership design follows MTPNDD
 * (Augists / XJTU ANTS Netverify Lab); implementation and compact tables are new.
 * Sylvan/Lace remain separate Apache-2.0 dependencies. See native/NOTICE. */
#include "pndd.h"
#include <sylvan.h>
#if defined(PNDD_EXPERIMENT_SYLVAN_CACHE) || defined(PNDD_FAST_BCDD)
#include <sylvan_int.h>
#endif
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <limits.h>
#if defined(PNDD_PROFILE) || defined(PNDD_PAR_PROFILE)
#include <stdio.h>
#endif
#ifdef PNDD_PAR_PROFILE
typedef struct {
    uint64_t lock_calls[4], lock_samples[4], lock_contended[4], lock_wait_ns[4], lock_max_ns[4];
    uint64_t lists, list_ns, list_max_ns;
} ParallelProfile;
#endif
#ifdef PNDD_PROFILE
typedef struct {
    uint64_t labels_calls, labels_ns, label_hits, label_misses, prepare_ns, misses, jobs, costly_jobs, bins[5];
} Profile;
#endif

#define SHARDS 64
#define BLOCK 1024
#define BLOCKS 65536
#define INVALID_ID UINT32_MAX
#define LABEL_BITS UINT32_MAX
#define LOCAL_CACHE_ENTRIES 16384
#define NODE_ID_LEASE 32
/* Deeper diagrams use the dedicated Lace stack rather than the JNI caller's stack. */
#define CALLER_BIT_MAX_FIELDS 4096

typedef struct { uint64_t label; uint32_t target; } Edge;
typedef struct Node {
    uint64_t hash;
    uint32_t field, count, next, cookie, refs;
    unsigned char mark;
#ifdef PNDD_EXPERIMENT_SATCOUNT_CACHE
    /* Relative cardinality is immutable with this node. The admitted count
       path alone writes it; a newly allocated/reused node starts invalid. */
    double sat_count;
    unsigned char sat_count_valid;
#endif
    Edge edges[];
} Node;
typedef struct NodeSlab { struct NodeSlab *next; unsigned char storage[]; } NodeSlab;
typedef struct { uint64_t low, high, hash; uint32_t var, next; unsigned char mark; } Label;
/* Independent shards must not invalidate each other's lock cache line. */
typedef struct { _Alignas(64) atomic_flag flag; } SpinLock;
static void spin_lock(SpinLock *lock) {
    while (atomic_flag_test_and_set_explicit(&lock->flag, memory_order_acquire)) {
#if defined(__i386__) || defined(__x86_64__)
        __builtin_ia32_pause();
#else
        atomic_signal_fence(memory_order_seq_cst);
#endif
    }
}
static void spin_unlock(SpinLock *lock) { atomic_flag_clear_explicit(&lock->flag, memory_order_release); }
typedef struct { SpinLock lock; uint32_t *buckets; size_t size, count; } Unique;
typedef struct { uint64_t a, b, result; uint32_t key; } Cache;
#ifdef PNDD_OPTIMISTIC_CACHE
/* Keep the existing 32-byte budget. Full operation keys use 19 bits; bit 19
 * marks an in-progress write, and the remaining 44 bits are a version. */
#define CACHE_BUSY (UINT64_C(1) << 19)
#define CACHE_KEY_MASK (CACHE_BUSY - 1)
#define CACHE_VERSION_STEP (CACHE_BUSY << 1)
#define CACHE_VERSION_MASK (~(CACHE_VERSION_STEP - 1))
typedef struct { _Atomic uint64_t a, b, result, stamp; } SharedCache;
_Static_assert(sizeof(SharedCache) == sizeof(Cache), "Shared cache budget must remain unchanged");
#else
typedef Cache SharedCache;
#endif
typedef struct RootFrame {
    struct RootFrame *previous;
    uint64_t *values;
    size_t count, stride;
    uint32_t field;
} RootFrame;
typedef struct {
    RootFrame *head;
#ifdef PNDD_PAD_ROOTS
    /* The allocation header permits pointer alignment, not over-alignment.
       A 64-byte stride isolates the only written member without aligned_alloc. */
    unsigned char padding[64 - sizeof(RootFrame *)];
#endif
} RootSlot;
typedef struct {
    pndd_field spec;
    uint32_t start;
    uint64_t universe;
    uint64_t bit_labels[2];
    uint32_t *literals;
} Field;
typedef struct { uint64_t label; uint32_t a, b, target; } Job;
typedef struct { _Alignas(64) uint64_t hits, misses, nodes_live, nodes_created, labels_live, labels_created, merge_ns; size_t credit; uint32_t node_next, node_end, cookie_next; char padding[180];
    uint32_t recycled_ids[NODE_ID_LEASE];
    unsigned recycled_count;
#ifdef PNDD_NODE_SLABS
    Node *node_cells;
#endif
#ifdef PNDD_LOCAL_CACHE
    Cache *local_cache;
    size_t local_entries;
#endif
#ifdef PNDD_PROFILE
    Profile profile;
#endif
#ifdef PNDD_PAR_PROFILE
    ParallelProfile parallel_profile;
#endif
} WorkerStats;
struct pndd_engine {
    pndd_config config;
    size_t field_count;
    Field fields[PNDD_MAX_FIELDS];
    uint32_t widths[4];
    int sylvan, pending_gc, single_bit_fields, caller_bit_ops;
    _Atomic(Node **) node_blocks[BLOCKS];
    _Atomic(Label **) label_blocks[BLOCKS];
    uint32_t node_high, label_high;
    uint32_t *free_nodes, *free_labels;
    size_t free_node_capacity, free_label_capacity;
    size_t free_node_count, free_label_count;
    NodeSlab *node_slabs;
    Node *free_node_cells;
    Unique node_unique[SHARDS], label_unique[SHARDS];
    pthread_mutex_t allocation;
    SpinLock cache_locks[SHARDS];
    SharedCache *cache;
    RootSlot *roots;
    _Atomic int failure;
    _Atomic uint64_t bytes, peak, nodes_live, nodes_created, labels_live, labels_created;
    _Atomic uint64_t tasks, stolen, hits, misses, collections, runs, merge_ns, label_collections;
    uint64_t build_ns, reduce_ns, count_ns;
    size_t allocation_limit, hard_limit;
    WorkerStats worker_stats[256];
    uint64_t admissions, last_gc_bytes;
#ifdef PNDD_BATCH_GRAIN
    _Alignas(64) _Atomic size_t coarse_remaining;
#endif
#ifdef PNDD_EXPERIMENT_SYLVAN_CACHE
    uint64_t label_cache_opid;
#endif
#ifdef PNDD_PROFILE
    uint64_t profile_calls[8], profile_ns[8];
#endif
};
static pndd_engine *G;
static WorkerStats *worker_stats(void);
static int inner_parallel_available(void) {
#ifdef PNDD_BATCH_GRAIN
    /* This is a scheduling hint, never a correctness or lifetime condition. */
    return atomic_load_explicit(&G->coarse_remaining, memory_order_relaxed) < G->config.workers;
#else
    return 1;
#endif
}
static int coarse_batch_begin(size_t count) {
#ifdef PNDD_BATCH_GRAIN
    if (G->config.batch_parallel && G->config.workers > 1 && count > G->config.chunk_size && G->config.spawn_depth) {
        /* Count actual independent leaf blocks, not all their future items.
         * Otherwise one remaining large block would suppress parallelism even
         * while the other workers were idle. The tree is a balanced split. */
        unsigned depth = 0; uint64_t blocks = 1;
        while (depth < G->config.spawn_depth && count / blocks > G->config.chunk_size) { ++depth; blocks *= 2; }
        size_t leaves = (size_t)blocks;
        if (depth < G->config.spawn_depth && count / blocks == G->config.chunk_size)
            leaves += count % blocks;
        if (leaves >= G->config.workers) {
            atomic_store_explicit(&G->coarse_remaining, leaves, memory_order_relaxed); return 1;
        }
    }
#else
    (void)count;
#endif
    return 0;
}
static void coarse_leaf_done(int coarse) {
#ifdef PNDD_BATCH_GRAIN
    if (coarse) atomic_fetch_sub_explicit(&G->coarse_remaining, 1, memory_order_relaxed);
#else
    (void)coarse;
#endif
}
static void coarse_batch_end(int coarse) {
#ifdef PNDD_BATCH_GRAIN
    if (coarse) atomic_store_explicit(&G->coarse_remaining, 0, memory_order_relaxed);
#else
    (void)coarse;
#endif
}
void pndd_sylvan_node_created(void) {
    if (G) {
        WorkerStats *w = worker_stats();
        if (w) ++w->labels_created; else atomic_fetch_add(&G->labels_created, 1);
    }
}
static pthread_mutex_t admission = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t cookies = 1;
static const char *open_error = "No active native engine";
/* A scalar caller can borrow worker zero's scratch while holding admission and
 * between Lace tasks. Workers never observe this thread-local flag. */
static _Thread_local int caller_scratch;

static uint64_t now_ns(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}
#ifdef PNDD_PROFILE
/* API times are inclusive; label/prepare sums are worker wall-time, not additive
   wall-time shares in parallel runs. They exclude close but include checks. */
#define PROFILE_START uint64_t profile_start = now_ns()
#define PROFILE_END(kind) do { if (G) { ++G->profile_calls[kind]; G->profile_ns[kind] += now_ns() - profile_start; } } while (0)
static void profile_dump(void) {
    Profile p = {0};
    for (unsigned i = 0; i < G->config.workers; ++i) {
        Profile *w = &G->worker_stats[i].profile;
        p.labels_calls += w->labels_calls; p.labels_ns += w->labels_ns;
        p.label_hits += w->label_hits; p.label_misses += w->label_misses;
        p.prepare_ns += w->prepare_ns; p.misses += w->misses;
        p.jobs += w->jobs; p.costly_jobs += w->costly_jobs;
        for (int j = 0; j < 5; ++j) p.bins[j] += w->bins[j];
    }
    const char *names[] = {"apply", "count", "snapshot", "reachable", "gc", "mincost", "exist", "evaluate"};
    for (int i = 0; i < 8; ++i)
        fprintf(stderr, "profile_%s_calls:%llu\nprofile_%s_seconds:%.9f\n", names[i], (unsigned long long)G->profile_calls[i], names[i], G->profile_ns[i] / 1e9);
    fprintf(stderr, "profile_label_calls:%llu\nprofile_label_worker_seconds:%.9f\nprofile_prepare_worker_seconds:%.9f\nprofile_ndd_misses:%llu\nprofile_jobs:%llu\nprofile_costly_jobs:%llu\n", (unsigned long long)p.labels_calls, p.labels_ns / 1e9, p.prepare_ns / 1e9, (unsigned long long)p.misses, (unsigned long long)p.jobs, (unsigned long long)p.costly_jobs);
    for (int i = 0; i < 5; ++i) fprintf(stderr, "profile_job_bin_%d:%llu\n", i, (unsigned long long)p.bins[i]);
    fprintf(stderr, "profile_label_cache_hits:%llu\nprofile_label_cache_misses:%llu\n", (unsigned long long)p.label_hits, (unsigned long long)p.label_misses);
}
#else
#define PROFILE_START ((void)0)
#define PROFILE_END(kind) ((void)0)
#endif
static uint64_t mix(uint64_t x) {
    x ^= x >> 30; x *= UINT64_C(0xbf58476d1ce4e5b9);
    x ^= x >> 27; x *= UINT64_C(0x94d049bb133111eb);
    return x ^ (x >> 31);
}
static void fail(int code) { int zero = 0; atomic_compare_exchange_strong(&G->failure, &zero, code); }
static void reset_failure(void) {
    /* Admission excludes active operations. Keep the common success flag
       read-only rather than invalidating every worker's copy on every JNI call. */
    if (atomic_load_explicit(&G->failure, memory_order_relaxed))
        atomic_store_explicit(&G->failure, 0, memory_order_relaxed);
}
static WorkerStats *worker_stats(void);
static void *allocate(size_t n) {
    if (!n) n = 1;
    if (n > SIZE_MAX - sizeof(size_t)) { fail(1); return NULL; }
    size_t total = n + sizeof(size_t);
    WorkerStats *stats = worker_stats();
    size_t reserved = stats ? (stats->credit >= total ? 0 : total > 32768 ? total : 32768) : total;
    if (reserved) {
        uint64_t before = atomic_fetch_add(&G->bytes, reserved);
        if (before > G->allocation_limit || reserved > G->allocation_limit - before) {
            atomic_fetch_sub(&G->bytes, reserved); fail(1); return NULL;
        }
        if (stats) stats->credit += reserved;
        uint64_t value = before + reserved, peak = atomic_load(&G->peak);
        while (value > peak && !atomic_compare_exchange_weak(&G->peak, &peak, value)) {}
    }
    size_t *p = calloc(1, total);
    if (!p) { if (!stats) atomic_fetch_sub(&G->bytes, reserved); fail(1); return NULL; }
    if (stats) stats->credit -= total;
    *p = total; return p + 1;
}
static void deallocate(void *p) {
    if (!p) return;
    size_t *q = (size_t *)p - 1; WorkerStats *stats = worker_stats();
    if (stats) {
        stats->credit += *q;
        if (stats->credit > 65536) { atomic_fetch_sub(&G->bytes, stats->credit - 32768); stats->credit = 32768; }
    } else atomic_fetch_sub(&G->bytes, *q);
    free(q);
}
static Node *allocate_node(size_t edges) {
#ifdef PNDD_NODE_SLABS
    _Static_assert(sizeof(Node) + sizeof(Edge) <= 64, "Single-edge nodes must fit a cache line");
    if (edges <= 1) {
        WorkerStats *w = worker_stats(); if (!w) w = &G->worker_stats[0];
        if (!w->node_cells) {
            pthread_mutex_lock(&G->allocation);
            if (G->free_node_cells) {
                for (unsigned i = 0; i < 64 && G->free_node_cells; ++i) {
                    Node *cell = G->free_node_cells;
                    memcpy(&G->free_node_cells, cell, sizeof(Node *));
                    memcpy(cell, &w->node_cells, sizeof(Node *)); w->node_cells = cell;
                }
            } else {
                NodeSlab *slab = allocate(sizeof(NodeSlab) + 63 + 256 * 64);
                if (slab) {
                    slab->next = G->node_slabs; G->node_slabs = slab;
                    uintptr_t base = ((uintptr_t)slab->storage + 63) & ~(uintptr_t)63;
                    for (unsigned i = 0; i < 256; ++i) {
                        Node *cell = (Node *)(base + i * 64);
                        memcpy(cell, &w->node_cells, sizeof(Node *)); w->node_cells = cell;
                    }
                }
            }
            pthread_mutex_unlock(&G->allocation);
        }
        Node *cell = w->node_cells;
        if (!cell) return NULL;
        memcpy(&w->node_cells, cell, sizeof(Node *));
        memset(cell, 0, sizeof(Node)); return cell;
    }
#endif
    return allocate(sizeof(Node) + edges * sizeof(Edge));
}
#ifdef PNDD_NODE_SLABS
static void recycle_node_cell(Node *n) {
    memcpy(n, &G->free_node_cells, sizeof(Node *));
    G->free_node_cells = n;
}
#endif
static void deallocate_node(Node *n) {
    if (!n) return;
#ifdef PNDD_NODE_SLABS
    if (n->count <= 1) {
        /* Failure cleanup may run on multiple workers as well as during GC. */
        pthread_mutex_lock(&G->allocation);
        recycle_node_cell(n);
        pthread_mutex_unlock(&G->allocation); return;
    }
#endif
    deallocate(n);
}

static Node *node(uint32_t id) {
    Node **b = atomic_load_explicit(&G->node_blocks[id / BLOCK], memory_order_acquire);
    return b ? atomic_load_explicit((_Atomic(Node *) *)&b[id % BLOCK], memory_order_acquire) : NULL;
}
static Label *label(uint64_t id) {
    Label **b = atomic_load_explicit(&G->label_blocks[id / BLOCK], memory_order_acquire);
    return b ? b[id % BLOCK] : NULL;
}
static uint32_t node_field(uint32_t id) { return id < 2 ? (uint32_t)G->field_count : node(id)->field; }
static int reversed(uint32_t field) {
    return G->config.reverse_labels && G->fields[field].spec.backend <= PNDD_BCDD;
}
static uint32_t label_end(uint32_t field) {
    return reversed(field) ? G->fields[field].spec.width : G->widths[G->fields[field].spec.backend];
}
static void root_push(RootFrame *r, uint32_t field, void *values, size_t stride, size_t count) {
    unsigned worker = lace_get_worker()->worker;
    r->previous = G->roots[worker].head; r->values = values;
    r->stride = stride; r->count = count; r->field = field;
    G->roots[worker].head = r;
}
static void root_pop(RootFrame *r) { G->roots[lace_get_worker()->worker].head = r->previous; }
static WorkerStats *worker_stats(void) {
    if (caller_scratch) return &G->worker_stats[0];
    WorkerP *worker = lace_get_worker();
    return worker ? &G->worker_stats[worker->worker] : NULL;
}
/* Sampling is diagnostic only. The production build calls the original lock
 * directly; no timer, counter or extra branch enters its cache hot path. */
static void measured_lock(SpinLock *lock, unsigned kind) {
#ifdef PNDD_PAR_PROFILE
    WorkerStats *w = worker_stats();
    ParallelProfile *p = w ? &w->parallel_profile : NULL;
    int sample = p && !(++p->lock_calls[kind] & 1023);
    uint64_t start = sample ? now_ns() : 0;
    int contended = 0;
    while (atomic_flag_test_and_set_explicit(&lock->flag, memory_order_acquire)) {
        contended = 1;
#if defined(__i386__) || defined(__x86_64__)
        __builtin_ia32_pause();
#else
        atomic_signal_fence(memory_order_seq_cst);
#endif
    }
    if (sample) {
        ++p->lock_samples[kind];
        if (contended) {
            uint64_t elapsed = now_ns() - start;
            ++p->lock_contended[kind]; p->lock_wait_ns[kind] += elapsed;
            if (elapsed > p->lock_max_ns[kind]) p->lock_max_ns[kind] = elapsed;
        }
    }
#else
    (void)kind; spin_lock(lock);
#endif
}
#ifdef PNDD_PAR_PROFILE
static void parallel_profile_dump(void) {
    const char *names[] = {"cache_read", "cache_write", "ndd_unique", "plain_unique"};
    for (unsigned kind = 0; kind < 4; ++kind) {
        uint64_t calls = 0, samples = 0, contended = 0, wait = 0, maximum = 0;
        for (unsigned i = 0; i < G->config.workers; ++i) {
            ParallelProfile *p = &G->worker_stats[i].parallel_profile;
            calls += p->lock_calls[kind]; samples += p->lock_samples[kind];
            contended += p->lock_contended[kind]; wait += p->lock_wait_ns[kind];
            if (p->lock_max_ns[kind] > maximum) maximum = p->lock_max_ns[kind];
        }
        fprintf(stderr, "parallel_%s_calls:%llu\nparallel_%s_samples:%llu\nparallel_%s_contended:%llu\nparallel_%s_sample_wait_seconds:%.9f\nparallel_%s_max_wait_seconds:%.9f\n",
            names[kind], (unsigned long long)calls, names[kind], (unsigned long long)samples,
            names[kind], (unsigned long long)contended, names[kind], wait / 1e9, names[kind], maximum / 1e9);
    }
    for (unsigned i = 0; i < G->config.workers; ++i) {
        ParallelProfile *p = &G->worker_stats[i].parallel_profile;
        fprintf(stderr, "parallel_worker_%u_lists:%llu\nparallel_worker_%u_list_seconds:%.9f\nparallel_worker_%u_list_max_seconds:%.9f\n",
            i, (unsigned long long)p->lists, i, p->list_ns / 1e9, i, p->list_max_ns / 1e9);
    }
}
#endif
static uint64_t cache_hash(uint32_t key, uint64_t a, uint64_t b) { return mix(a ^ mix(b) ^ ((uint64_t)key << 32)); }
static int cache_is_ndd(uint32_t key) {
    return (key >= 1 && key <= PNDD_NOR + 1) ||
           (key >= 0x10000 && key < 0x10000 + PNDD_MAX_FIELDS) || key == 0x40000;
}
static void clear_operation_caches(void) {
    /* Both GC callers have stopped all workers before recycling handles. */
    memset(G->cache, 0, G->config.cache_entries * sizeof(SharedCache));
#ifdef PNDD_LOCAL_CACHE
    for (unsigned i = 0; i < G->config.workers; ++i)
        if (G->worker_stats[i].local_cache) memset(G->worker_stats[i].local_cache, 0, G->worker_stats[i].local_entries * sizeof(Cache));
#endif
}
static void clear_label_caches(void) {
#ifndef PNDD_LABEL_GC_KEEP_NDD
    clear_operation_caches();
#else
    /* Label GC never recycles NDD IDs and marks every allocated NDD's labels.
       NDD apply/exist/fingerprint entries therefore remain valid. */
#ifdef PNDD_SPLIT_CACHE
    if (G->config.cache_entries > 1)
        memset(G->cache + G->config.cache_entries / 2, 0, G->config.cache_entries / 2 * sizeof(SharedCache));
    else
#endif
        for (size_t i = 0; i < G->config.cache_entries; ++i)
            if (!cache_is_ndd(
#ifdef PNDD_OPTIMISTIC_CACHE
                (uint32_t)(atomic_load_explicit(&G->cache[i].stamp, memory_order_relaxed) & CACHE_KEY_MASK)))
                atomic_store_explicit(&G->cache[i].stamp, 0, memory_order_relaxed);
#else
                G->cache[i].key)) G->cache[i].key = 0;
#endif
#ifdef PNDD_LOCAL_CACHE
    for (unsigned i = 0; i < G->config.workers; ++i) {
        WorkerStats *w = &G->worker_stats[i];
        if (w->local_cache) memset(w->local_cache + w->local_entries / 2, 0, w->local_entries / 2 * sizeof(Cache));
    }
#endif
#endif
}
static Cache *local_cache_slot(WorkerStats *worker, uint32_t key, uint64_t hash) {
#ifdef PNDD_LOCAL_CACHE
    if (worker && worker->local_cache) {
        size_t half = worker->local_entries / 2;
        return &worker->local_cache[(hash & (half - 1)) + (cache_is_ndd(key) ? 0 : half)];
    }
#else
    (void)worker; (void)key; (void)hash;
#endif
    return NULL;
}
static size_t cache_index(uint32_t key, uint64_t hash) {
#ifdef PNDD_SPLIT_CACHE
    if (G->config.cache_entries > 1) {
        size_t half = G->config.cache_entries / 2;
        return (hash & (half - 1)) + (cache_is_ndd(key) ? 0 : half);
    }
#endif
    return hash & (G->config.cache_entries - 1);
}
#ifndef PNDD_OPTIMISTIC_CACHE
static SpinLock *cache_lock(uint32_t key, size_t index) {
#ifdef PNDD_SPLIT_CACHE
    return &G->cache_locks[(index % (SHARDS / 2)) + (cache_is_ndd(key) ? 0 : SHARDS / 2)];
#else
    (void)key; return &G->cache_locks[index % SHARDS];
#endif
}
#endif
static int pndd_cache_get(uint32_t key, uint64_t a, uint64_t b, uint64_t *result) {
    uint64_t h = cache_hash(key, a, b); size_t index = cache_index(key, h);
    WorkerStats *stats = worker_stats(); Cache *local = local_cache_slot(stats, key, h);
    if (local && local->key == key && local->a == a && local->b == b) {
        *result = local->result; ++stats->hits; return 1;
    }
    Cache entry;
#ifdef PNDD_OPTIMISTIC_CACHE
    SharedCache *slot = G->cache + index;
    uint64_t before = atomic_load_explicit(&slot->stamp, memory_order_acquire);
    int found = !(before & CACHE_BUSY) && (before & CACHE_KEY_MASK) == key;
    if (found) {
        entry = (Cache){atomic_load_explicit(&slot->a, memory_order_relaxed),
            atomic_load_explicit(&slot->b, memory_order_relaxed),
            atomic_load_explicit(&slot->result, memory_order_relaxed), key};
        /* If any payload load sees a concurrent writer, its release fence
         * synchronizes with this acquire fence. That writer's BUSY stamp then
         * happens-before our second stamp read, rejecting any mixed tuple.
         * See C11 N1570 7.17.4p2. Payload words themselves are all atomic. */
        atomic_thread_fence(memory_order_acquire);
        found = entry.a == a && entry.b == b &&
            atomic_load_explicit(&slot->stamp, memory_order_relaxed) == before;
    }
#else
    SpinLock *lock = cache_lock(key, index);
    measured_lock(lock, 0); entry = G->cache[index]; spin_unlock(lock);
    int found = entry.key == key && entry.a == a && entry.b == b;
#endif
    if (found && local) *local = entry;
    if (found) { *result = entry.result; if (stats) ++stats->hits; else atomic_fetch_add(&G->hits, 1); }
    else { if (stats) ++stats->misses; else atomic_fetch_add(&G->misses, 1); }
    return found;
}
static void pndd_cache_put(uint32_t key, uint64_t a, uint64_t b, uint64_t result) {
    if (atomic_load(&G->failure) || result == PNDD_INVALID) return;
    uint64_t h = cache_hash(key, a, b); size_t index = cache_index(key, h);
    Cache *local = local_cache_slot(worker_stats(), key, h);
    if (local) *local = (Cache){a, b, result, key};
#ifdef PNDD_OPTIMISTIC_CACHE
    if (!key || key > CACHE_KEY_MASK) return;
    SharedCache *slot = G->cache + index;
    uint64_t before = atomic_load_explicit(&slot->stamp, memory_order_relaxed);
    /* Never wrap a version: an exhausted slot stops accepting replacements
     * until stopped-world cache invalidation resets it. No ABA assumption. */
    if ((before & CACHE_BUSY) || (before & CACHE_VERSION_MASK) == CACHE_VERSION_MASK) return;
    uint64_t published = ((before & CACHE_VERSION_MASK) + CACHE_VERSION_STEP) | key;
    if (!atomic_compare_exchange_strong_explicit(&slot->stamp, &before, published | CACHE_BUSY,
            memory_order_acquire, memory_order_relaxed)) return;
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&slot->a, a, memory_order_relaxed);
    atomic_store_explicit(&slot->b, b, memory_order_relaxed);
    atomic_store_explicit(&slot->result, result, memory_order_relaxed);
    atomic_store_explicit(&slot->stamp, published, memory_order_release);
#else
    SpinLock *lock = cache_lock(key, index);
    measured_lock(lock, 1); G->cache[index] = (Cache){a, b, result, key}; spin_unlock(lock);
#endif
}
static int label_cache_get(uint32_t mode, uint32_t op, uint64_t a, uint64_t b, uint64_t *result) {
    int found;
#ifdef PNDD_EXPERIMENT_SYLVAN_CACHE
    if (mode == PNDD_BCDD) {
        found = cache_get3(G->label_cache_opid, a, b, op, result);
        WorkerStats *stats = worker_stats();
        if (found) ++stats->hits; else ++stats->misses;
    } else
#endif
    found = pndd_cache_get(0x100 + mode * 16 + op, a, b, result);
#ifdef PNDD_PROFILE
    if (found) ++worker_stats()->profile.label_hits; else ++worker_stats()->profile.label_misses;
#endif
    return found;
}
static void label_cache_put(uint32_t mode, uint32_t op, uint64_t a, uint64_t b, uint64_t result) {
#ifdef PNDD_EXPERIMENT_SYLVAN_CACHE
    if (mode == PNDD_BCDD) {
        if (!atomic_load(&G->failure) && result != PNDD_INVALID)
            cache_put3(G->label_cache_opid, a, b, op, result);
        return;
    }
#endif
    pndd_cache_put(0x100 + mode * 16 + op, a, b, result);
}
/* Table growth is performed under its shard lock; published objects never move. */
static int grow_unique(Unique *u, int labels) {
    if (u->count < u->size * 2) return 1;
    uint32_t *buckets = allocate(u->size * 2 * sizeof(uint32_t));
    if (!buckets) return 0;
    for (size_t i = 0; i < u->size; ++i) {
        uint32_t id = u->buckets[i];
        while (id) {
            uint64_t h; uint32_t next;
            if (labels) { Label *l = label(id); h = l->hash; next = l->next; l->next = buckets[(h / SHARDS) & (u->size * 2 - 1)]; }
            else { Node *n = node(id); h = n->hash; next = n->next; n->next = buckets[(h / SHARDS) & (u->size * 2 - 1)]; }
            buckets[(h / SHARDS) & (u->size * 2 - 1)] = id; id = next;
        }
    }
    deallocate(u->buckets); u->buckets = buckets; u->size *= 2;
    return 1;
}
static uint32_t publish_node(Node *n) {
    WorkerStats *stats = worker_stats(); uint32_t id; uint64_t cookie;
    if (stats && stats->node_next < stats->node_end) {
        id = stats->node_next++; cookie = stats->cookie_next++;
    } else if (stats && stats->recycled_count) {
        id = stats->recycled_ids[--stats->recycled_count]; cookie = stats->cookie_next++;
    } else {
        pthread_mutex_lock(&G->allocation);
        if (G->free_node_count) {
            unsigned take = 1;
            if (stats) take = G->free_node_count < NODE_ID_LEASE ? (unsigned)G->free_node_count : NODE_ID_LEASE;
            cookie = atomic_fetch_add(&cookies, take);
            if (cookie > UINT32_MAX - take) { pthread_mutex_unlock(&G->allocation); fail(1); return INVALID_ID; }
            id = G->free_nodes[--G->free_node_count];
            if (stats) {
                stats->recycled_count = take - 1;
                stats->cookie_next = (uint32_t)cookie + 1;
                G->free_node_count -= take - 1;
                memcpy(stats->recycled_ids, G->free_nodes + G->free_node_count,
                       (take - 1) * sizeof(*stats->recycled_ids));
            }
        } else {
            unsigned take = stats ? NODE_ID_LEASE : 1; id = G->node_high;
            if (id > BLOCK * BLOCKS - take) { pthread_mutex_unlock(&G->allocation); fail(1); return INVALID_ID; }
            cookie = atomic_fetch_add(&cookies, take);
            if (cookie > UINT32_MAX - take) { pthread_mutex_unlock(&G->allocation); fail(1); return INVALID_ID; }
            for (uint32_t block = id / BLOCK; block <= (id + take - 1) / BLOCK; ++block) {
                if (!atomic_load(&G->node_blocks[block])) {
                    Node **data = allocate(BLOCK * sizeof(Node *));
                    if (!data) { pthread_mutex_unlock(&G->allocation); return INVALID_ID; }
                    atomic_store_explicit(&G->node_blocks[block], data, memory_order_release);
                }
            }
            G->node_high += take;
            if (stats) { stats->node_next = id + 1; stats->node_end = id + take; stats->cookie_next = (uint32_t)cookie + 1; }
        }
        pthread_mutex_unlock(&G->allocation);
    }
    if (cookie >= UINT32_MAX) { fail(1); return INVALID_ID; }
    n->cookie = (uint32_t)cookie;
    Node **block = atomic_load_explicit(&G->node_blocks[id / BLOCK], memory_order_acquire);
    atomic_store_explicit((_Atomic(Node *) *)&block[id % BLOCK], n, memory_order_release);
    if (stats) { ++stats->nodes_live; ++stats->nodes_created; }
    else { atomic_fetch_add(&G->nodes_live, 1); atomic_fetch_add(&G->nodes_created, 1); }
    return id;
}

static uint64_t plain_make(uint32_t var, uint64_t low, uint64_t high) {
    if (atomic_load(&G->failure) || (var != LABEL_BITS && (low == PNDD_INVALID || high == PNDD_INVALID))) return PNDD_INVALID;
    if (var != LABEL_BITS && low == high) return low;
    if (var == LABEL_BITS && !(low | high)) return 0;
    uint64_t h = mix(low ^ mix(high) ^ ((uint64_t)var << 32));
    Unique *u = &G->label_unique[h % SHARDS]; measured_lock(&u->lock, 3);
    size_t bucket = (h / SHARDS) & (u->size - 1);
    for (uint32_t id = u->buckets[bucket]; id; id = label(id)->next) {
        Label *l = label(id);
        if (l->hash == h && l->var == var && l->low == low && l->high == high) { spin_unlock(&u->lock); return id; }
    }
    if (!grow_unique(u, 1)) { spin_unlock(&u->lock); return PNDD_INVALID; }
    bucket = (h / SHARDS) & (u->size - 1);
    Label *l = allocate(sizeof(Label));
    if (!l) { spin_unlock(&u->lock); return PNDD_INVALID; }
    *l = (Label){low, high, h, var, u->buckets[bucket], 0};
    pthread_mutex_lock(&G->allocation);
    uint32_t id = G->free_label_count ? G->free_labels[--G->free_label_count] : G->label_high;
    Label **block = id < BLOCK * BLOCKS ? atomic_load(&G->label_blocks[id / BLOCK]) : NULL;
    if (!block && id < BLOCK * BLOCKS) {
        block = allocate(BLOCK * sizeof(Label *));
        if (block) atomic_store_explicit(&G->label_blocks[id / BLOCK], block, memory_order_release);
    }
    if (!block) { fail(1); pthread_mutex_unlock(&G->allocation); deallocate(l); spin_unlock(&u->lock); return PNDD_INVALID; }
    block[id % BLOCK] = l; if (id == G->label_high) ++G->label_high;
    pthread_mutex_unlock(&G->allocation);
    u->buckets[bucket] = id; ++u->count; spin_unlock(&u->lock);
    WorkerStats *stats = worker_stats();
    if (stats) { ++stats->labels_live; ++stats->labels_created; }
    else { atomic_fetch_add(&G->labels_live, 1); atomic_fetch_add(&G->labels_created, 1); }
    return id;
}
static uint64_t truth(uint32_t field) {
    return G->fields[field].spec.backend == PNDD_BCDD ? sylvan_true : 1;
}
static uint32_t label_var(uint32_t field, uint64_t value) {
    if (value == 0 || value == truth(field)) return UINT32_MAX;
    switch (G->fields[field].spec.backend) {
    case PNDD_BDD: return label(value)->var;
    case PNDD_BCDD: return sylvan_var(value);
    case PNDD_ZDD: return zdd_getvar(value);
    default: return UINT32_MAX;
    }
}
static uint64_t branch(uint32_t field, uint64_t value, uint32_t var, int high) {
    if (label_var(field, value) != var) return high && G->fields[field].spec.backend == PNDD_ZDD ? 0 : value;
    switch (G->fields[field].spec.backend) {
    case PNDD_BDD: return high ? label(value)->high : label(value)->low;
    case PNDD_BCDD: return high ? sylvan_high(value) : sylvan_low(value);
    default: return high ? zdd_gethigh(value) : zdd_getlow(value);
    }
}
static uint64_t make_label(uint32_t field, uint32_t var, uint64_t low, uint64_t high) {
    if (low == PNDD_INVALID || high == PNDD_INVALID || atomic_load(&G->failure)) return PNDD_INVALID;
    uint64_t result;
    switch (G->fields[field].spec.backend) {
    case PNDD_BDD: return plain_make(var, low, high);
    case PNDD_BCDD: result = sylvan_makenode(var, low, high); break;
    default: result = zdd_makenode(var, low, high); break;
    }
    if (result == PNDD_INVALID) fail(1);
    return result;
}
TASK_DECL_6(uint64_t, label_apply, uint32_t, uint32_t, uint64_t, uint64_t, uint32_t, uint32_t);
#ifdef PNDD_LABEL_GRAIN
static int label_known(uint32_t field, uint32_t op, uint64_t a, uint64_t b, uint64_t *result, int cache) {
    pndd_backend mode = G->fields[field].spec.backend;
    if (a == b) { *result = op == PNDD_DIFF ? 0 : a; return 1; }
    if ((op == PNDD_AND && (!a || !b)) || (op == PNDD_DIFF && !a)) { *result = 0; return 1; }
    if (!b) { *result = a; return 1; }
    if (op == PNDD_OR && !a) { *result = b; return 1; }
    if (mode != PNDD_ZDD) {
        uint64_t one = truth(field);
        if (op == PNDD_AND && a == one) { *result = b; return 1; }
        if (op == PNDD_AND && b == one) { *result = a; return 1; }
        if (op == PNDD_OR && (a == one || b == one)) { *result = one; return 1; }
        if (op == PNDD_DIFF && b == one) { *result = 0; return 1; }
    }
    if (op != PNDD_DIFF && a > b) { uint64_t t = a; a = b; b = t; }
    return cache && label_cache_get(mode, op, a, b, result);
}
#endif
TASK_IMPL_6(uint64_t, label_apply, uint32_t, field, uint32_t, op, uint64_t, a, uint64_t, b, uint32_t, depth, uint32_t, owner) {
    if (__lace_worker->worker != owner) atomic_fetch_add(&G->stolen, 1);
    YIELD_NEWFRAME();
    if (atomic_load(&G->failure) || a == PNDD_INVALID || b == PNDD_INVALID) return 0;
    pndd_backend mode = G->fields[field].spec.backend;
    if (op != PNDD_DIFF && a > b) { uint64_t t = a; a = b; b = t; }
    if (op == PNDD_AND && (!a || !b)) return 0;
    if (op == PNDD_OR && !a) return b;
    if (op == PNDD_OR && !b) return a;
    if (op == PNDD_DIFF && (!a || a == b)) return 0;
    if (op == PNDD_DIFF && !b) return a;
    if (a == b) return a;
#ifdef PNDD_EXPERIMENT_BCDD_AND
    if (mode == PNDD_BCDD && a == (b ^ sylvan_complement))
        return op == PNDD_AND ? 0 : op == PNDD_OR ? truth(field) : a;
#endif
    if (mode == PNDD_BITSET) {
        uint64_t al = a ? label(a)->low : 0, ah = a ? label(a)->high : 0;
        uint64_t bl = b ? label(b)->low : 0, bh = b ? label(b)->high : 0;
        return plain_make(LABEL_BITS, op == PNDD_AND ? al & bl : op == PNDD_OR ? al | bl : al & ~bl,
                         op == PNDD_AND ? ah & bh : op == PNDD_OR ? ah | bh : ah & ~bh);
    }
    uint64_t one = truth(field);
    if (mode != PNDD_ZDD) {
        if (op == PNDD_AND && a == one) return b;
        if (op == PNDD_AND && b == one) return a;
        if (op == PNDD_OR && (a == one || b == one)) return one;
        if (op == PNDD_DIFF && b == one) return 0;
        if (mode == PNDD_BCDD && op == PNDD_DIFF && a == one) return b ^ sylvan_complement;
    }
    uint64_t cached;
    if (label_cache_get(mode, op, a, b, &cached)) return cached;
    uint32_t av = label_var(field, a), bv = label_var(field, b), var = av < bv ? av : bv;
    if (var == UINT32_MAX) return op == PNDD_AND ? (a && b ? one : 0) : op == PNDD_OR ? (a || b ? one : 0) : (a && !b ? one : 0);
    uint64_t temporary[4] = {a, b, 0, 0}; RootFrame roots;
    root_push(&roots, field, temporary, sizeof(uint64_t), 4);
    uint64_t al = branch(field, a, var, 0), ah = branch(field, a, var, 1);
    uint64_t bl = branch(field, b, var, 0), bh = branch(field, b, var, 1);
    int spawn = G->config.label_parallel && G->config.workers > 1 && depth < G->config.spawn_depth && (av != UINT32_MAX && bv != UINT32_MAX) && inner_parallel_available();
    int low_done = 0, high_done = 0;
#ifdef PNDD_LABEL_GRAIN
    if (spawn) {
        low_done = label_known(field, op, al, bl, &temporary[2], 1);
        high_done = label_known(field, op, ah, bh, &temporary[3], 1);
        spawn = !low_done && !high_done;
    }
#endif
    if (spawn) {
        atomic_fetch_add(&G->tasks, 1);
        Task *task = SPAWN(label_apply, field, op, ah, bh, depth + 1, __lace_worker->worker);
        if (mode == PNDD_BCDD) bdd_refs_spawn(task);
        if (mode == PNDD_ZDD) zdd_refs_spawn(task);
        temporary[2] = CALL(label_apply, field, op, al, bl, depth + 1, __lace_worker->worker);
        uint64_t result = SYNC(label_apply);
        temporary[3] = mode == PNDD_BCDD ? bdd_refs_sync(result) : mode == PNDD_ZDD ? zdd_refs_sync(result) : result;
    } else {
        if (!low_done) temporary[2] = CALL(label_apply, field, op, al, bl, depth + 1, __lace_worker->worker);
        if (!high_done) temporary[3] = CALL(label_apply, field, op, ah, bh, depth + 1, __lace_worker->worker);
    }
    uint64_t result = make_label(field, var, temporary[2], temporary[3]);
    root_pop(&roots); label_cache_put(mode, op, a, b, result); return result == PNDD_INVALID ? 0 : result;
}
#ifdef PNDD_FAST_BCDD
/* Checked specialization of the Sylvan AND recursion (Apache-2.0, see NOTICE).
 * Read each node once, prune terminal cofactors before CALL/SPAWN, and use
 * Sylvan's worker-local result roots instead of a generic label RootFrame at
 * every recursive step. Failures return false with G->failure set, so a failed
 * stolen result remains a valid GC handle until its parent observes the error. */
static inline int bcdd_and_terminal(uint64_t a, uint64_t b, uint64_t *out) {
    if (a == sylvan_true) { *out = b; return 1; }
    if (b == sylvan_true || a == b) { *out = a; return 1; }
    if (!a || !b || a == (b ^ sylvan_complement)) { *out = 0; return 1; }
    return 0;
}
TASK_DECL_4(uint64_t, bcdd_and, uint64_t, uint64_t, uint32_t, uint32_t);
TASK_IMPL_4(uint64_t, bcdd_and, uint64_t, a, uint64_t, b, uint32_t, depth, uint32_t, owner) {
    uint64_t result;
    if (bcdd_and_terminal(a, b, &result)) return result;
    YIELD_NEWFRAME();
    if (atomic_load(&G->failure)) return 0;
    if (__lace_worker->worker != owner) atomic_fetch_add(&G->stolen, 1);
    if (BDD_STRIPMARK(a) > BDD_STRIPMARK(b)) { uint64_t t = a; a = b; b = t; }
    if (label_cache_get(PNDD_BCDD, PNDD_AND, a, b, &result)) return result;
    bddnode_t an = MTBDD_GETNODE(a), bn = MTBDD_GETNODE(b);
    uint32_t av = bddnode_getvariable(an), bv = bddnode_getvariable(bn), var = av < bv ? av : bv;
    uint64_t al = av == var ? node_low(a, an) : a, ah = av == var ? node_high(a, an) : a;
    uint64_t bl = bv == var ? node_low(b, bn) : b, bh = bv == var ? node_high(b, bn) : b;
    uint64_t low, high;
    int high_done = bcdd_and_terminal(ah, bh, &high);
    int spawn = !high_done && G->config.label_parallel && G->config.workers > 1 && depth < G->config.spawn_depth && inner_parallel_available();
#ifdef PNDD_LABEL_GRAIN
    int low_done = bcdd_and_terminal(al, bl, &low), high_cached = 0;
    if (spawn && !low_done) {
        uint64_t x = al, y = bl;
        if (BDD_STRIPMARK(x) > BDD_STRIPMARK(y)) { uint64_t t = x; x = y; y = t; }
        low_done = label_cache_get(PNDD_BCDD, PNDD_AND, x, y, &low);
        x = ah; y = bh;
        if (BDD_STRIPMARK(x) > BDD_STRIPMARK(y)) { uint64_t t = x; x = y; y = t; }
        high_cached = high_done = label_cache_get(PNDD_BCDD, PNDD_AND, x, y, &high);
    }
    spawn = spawn && !low_done && !high_done;
    /* Unlike terminal cofactors, a memoized high result may be a temporary
     * label outside the inputs. Keep it rooted through the low recursion. */
    if (high_cached) bdd_refs_push(high);
#endif
    if (spawn) {
        atomic_fetch_add(&G->tasks, 1);
        bdd_refs_spawn(SPAWN(bcdd_and, ah, bh, depth + 1, __lace_worker->worker));
    }
#ifdef PNDD_LABEL_GRAIN
    if (!low_done) low = CALL(bcdd_and, al, bl, depth + 1, __lace_worker->worker);
#else
    if (!bcdd_and_terminal(al, bl, &low)) low = CALL(bcdd_and, al, bl, depth + 1, __lace_worker->worker);
#endif
    if (spawn) {
        bdd_refs_push(low); high = bdd_refs_sync(SYNC(bcdd_and)); bdd_refs_pop(1);
    } else if (!high_done) {
        bdd_refs_push(low); high = CALL(bcdd_and, ah, bh, depth + 1, __lace_worker->worker); bdd_refs_pop(1);
    }
#ifdef PNDD_LABEL_GRAIN
    if (high_cached) bdd_refs_pop(1);
#endif
    if (atomic_load(&G->failure)) return 0;
    result = low == high ? low : sylvan_makenode(var, low, high);
    if (result == PNDD_INVALID) { fail(1); return 0; }
    label_cache_put(PNDD_BCDD, PNDD_AND, a, b, result);
    return result;
}
#endif
static uint64_t labels(uint32_t field, uint32_t op, uint64_t a, uint64_t b) {
    LACE_VARS;
#ifdef PNDD_PROFILE
    uint64_t start = now_ns();
#endif
    uint64_t result;
    if (a == b) result = op == PNDD_DIFF ? 0 : a;
    else if (op == PNDD_AND && (!a || !b)) result = 0;
    else if (op == PNDD_OR && !a) result = b;
    else if (op == PNDD_OR && !b) result = a;
    else if (op == PNDD_DIFF && !a) result = 0;
    else if (op == PNDD_DIFF && !b) result = a;
    else
#ifdef PNDD_FAST_BCDD
    if (G->fields[field].spec.backend == PNDD_BCDD) {
        uint64_t negate = op == PNDD_OR ? sylvan_complement : 0;
        if (op == PNDD_OR) { a ^= sylvan_complement; b ^= sylvan_complement; }
        else if (op == PNDD_DIFF) b ^= sylvan_complement;
        result = CALL(bcdd_and, a, b, 0, __lace_worker->worker) ^ negate;
        if (atomic_load(&G->failure)) result = PNDD_INVALID;
    } else
#endif
#ifdef PNDD_EXPERIMENT_BCDD_AND
    if (G->fields[field].spec.backend == PNDD_BCDD) {
        uint64_t negate = op == PNDD_OR ? sylvan_complement : 0;
        if (op == PNDD_OR) { a ^= sylvan_complement; b ^= sylvan_complement; }
        else if (op == PNDD_DIFF) b ^= sylvan_complement;
        result = CALL(label_apply, field, PNDD_AND, a, b, 0, __lace_worker->worker) ^ negate;
        if (atomic_load(&G->failure)) result = PNDD_INVALID;
    } else
#endif
    result = CALL(label_apply, field, op, a, b, 0, __lace_worker->worker);
#ifdef PNDD_PROFILE
    ++worker_stats()->profile.labels_calls;
    worker_stats()->profile.labels_ns += now_ns() - start;
#endif
    return result;
}
static int compare_edges(const void *a, const void *b) {
    uint32_t x = ((const Edge *)a)->target, y = ((const Edge *)b)->target;
    return x < y ? -1 : x > y;
}
/* The caller supplies nonempty canonical edges, sorted by distinct target. */
static uint32_t intern_node(uint32_t field, const Edge *edges, size_t count) {
    uint64_t h = mix(field);
    for (size_t i = 0; i < count; ++i) h = mix(h ^ mix(edges[i].label) ^ edges[i].target);
    Unique *u = &G->node_unique[h % SHARDS]; measured_lock(&u->lock, 2);
    size_t bucket = (h / SHARDS) & (u->size - 1);
    for (uint32_t id = u->buckets[bucket]; id; id = node(id)->next) {
        Node *n = node(id);
        if (n->hash != h || n->field != field || n->count != count) continue;
        size_t i = 0;
        for (; i < count && n->edges[i].target == edges[i].target && n->edges[i].label == edges[i].label; ++i) {}
        if (i == count) { spin_unlock(&u->lock); return id; }
    }
    if (!grow_unique(u, 0)) { spin_unlock(&u->lock); return INVALID_ID; }
    bucket = (h / SHARDS) & (u->size - 1);
    Node *n = allocate_node(count);
    uint32_t id = INVALID_ID;
    if (n) {
        n->hash = h; n->field = field; n->count = (uint32_t)count; n->next = u->buckets[bucket];
        memcpy(n->edges, edges, count * sizeof(Edge)); id = publish_node(n);
        if (id != INVALID_ID) { u->buckets[bucket] = id; ++u->count; } else deallocate_node(n);
    }
    spin_unlock(&u->lock); return id;
}
static uint32_t make_node(uint32_t field, Edge *edges, size_t count) {
    if (atomic_load(&G->failure)) return INVALID_ID;
    size_t kept = 0;
    for (size_t i = 0; i < count; ++i) {
        if (edges[i].label == PNDD_INVALID || edges[i].target == INVALID_ID) { fail(1); return INVALID_ID; }
        if (edges[i].label && edges[i].target) edges[kept++] = edges[i];
    }
    if (!kept) return 0;
    RootFrame roots; root_push(&roots, field, edges, sizeof(Edge), kept);
    if (kept <= 16) {
        for (size_t i = 1; i < kept; ++i) {
            Edge item = edges[i]; size_t j = i;
            while (j && edges[j - 1].target > item.target) { edges[j] = edges[j - 1]; --j; }
            edges[j] = item;
        }
    } else qsort(edges, kept, sizeof(Edge), compare_edges);
    size_t out = 0;
    for (size_t i = 0; i < kept; ++i) {
        if (out && edges[out - 1].target == edges[i].target)
            edges[out - 1].label = labels(field, PNDD_OR, edges[out - 1].label, edges[i].label);
        else edges[out++] = edges[i];
    }
    if (atomic_load(&G->failure)) { root_pop(&roots); return INVALID_ID; }
    if (out == 1 && edges[0].label == G->fields[field].universe) {
        uint32_t target = edges[0].target; root_pop(&roots); return target;
    }
    uint32_t id = intern_node(field, edges, out);
    root_pop(&roots); return id;
}
#ifdef PNDD_LEAF_APPLY
static uint32_t make_single_edge(uint32_t field, uint64_t label, uint32_t target) {
    if (label == PNDD_INVALID || target == INVALID_ID || atomic_load(&G->failure)) return INVALID_ID;
    if (!label || !target) return 0;
    if (label == G->fields[field].universe) return target;
    Edge edge = {label, target};
    return intern_node(field, &edge, 1);
}
#endif
TASK_DECL_4(uint32_t, apply_rec, uint32_t, uint32_t, uint32_t, uint32_t);
TASK_DECL_3(uint32_t, exist_rec, uint32_t, uint32_t, uint32_t);
static inline void order_apply_pair(uint32_t op, uint32_t *a, uint32_t *b) {
    if ((op == PNDD_AND || op == PNDD_OR) && *a > *b) {
        uint32_t t = *a;
        *a = *b;
        *b = t;
    }
}
static inline uint32_t apply_terminal(uint32_t op, uint32_t a, uint32_t b) {
    if (op == PNDD_AND) {
        if (!a || !b) return 0;
        if (a == 1) return b;
        if (b == 1 || a == b) return a;
    } else if (op == PNDD_OR) {
        if (a == 1 || b == 1) return 1;
        if (!a) return b;
        if (!b || a == b) return a;
    } else if (op == PNDD_DIFF) {
        if (!a || b == 1 || a == b) return 0;
        if (!b) return a;
    }
    return INVALID_ID;
}
VOID_TASK_DECL_5(process_jobs, Job *, size_t, uint32_t, uint32_t, uint32_t);
VOID_TASK_IMPL_5(process_jobs, Job *, jobs, size_t, count, uint32_t, op, uint32_t, depth, uint32_t, owner) {
    if (atomic_load(&G->failure)) return;
    if (__lace_worker->worker != owner) atomic_fetch_add(&G->stolen, 1);
    size_t pending = count;
#ifdef PNDD_COST_GRAIN
    pending = 0;
    for (size_t i = 0; i < count; ++i) if (jobs[i].target == INVALID_ID) {
        uint32_t a = jobs[i].a, b = jobs[i].b, result = INVALID_ID; uint64_t cached;
        if (op >= 16) {
            if (node_field(a) > op - 16) result = a;
            else if (pndd_cache_get(0x10000 + op - 16, a, 0, &cached)) result = (uint32_t)cached;
        } else {
            order_apply_pair(op, &a, &b);
            result = apply_terminal(op, a, b);
            if (result == INVALID_ID && pndd_cache_get(op + 1, a, b, &cached)) result = (uint32_t)cached;
        }
        jobs[i].target = result; pending += result == INVALID_ID;
    }
    if (!pending) return;
#endif
    if (G->config.ndd_parallel && G->config.workers > 1 && depth < G->config.spawn_depth && pending >= G->config.task_threshold && count > G->config.chunk_size && inner_parallel_available()) {
#if defined(PNDD_PENDING_PARTITION) && defined(PNDD_COST_GRAIN)
        /* The caller consumes a set of labeled results, not positional outputs.
         * Moving whole jobs preserves their labels and cached targets. Only the
         * unresolved suffix is split; the full parent root frame stays valid. */
        size_t done = 0;
        for (size_t i = 0; i < count; ++i) if (jobs[i].target != INVALID_ID) {
            Job t = jobs[done]; jobs[done++] = jobs[i]; jobs[i] = t;
        }
        jobs += done; count = pending;
#endif
        size_t half = count / 2; atomic_fetch_add(&G->tasks, 1);
        SPAWN(process_jobs, jobs, half, op, depth + 1, __lace_worker->worker);
        CALL(process_jobs, jobs + half, count - half, op, depth + 1, __lace_worker->worker);
        SYNC(process_jobs);
    } else for (size_t i = 0; i < count; ++i) {
#ifdef PNDD_COST_GRAIN
        if (jobs[i].target != INVALID_ID) continue;
#endif
        jobs[i].target = op >= 16 ? CALL(exist_rec, jobs[i].a, op - 16, depth) : CALL(apply_rec, op, jobs[i].a, jobs[i].b, depth);
    }
}
static uint64_t coverage(uint32_t field, const Edge *edges, size_t count) {
    uint64_t value = edges[0].label;
    if (count == 1) return value;
    RootFrame r; root_push(&r, field, &value, sizeof(value), 1);
    for (size_t i = 1; i < count; ++i) value = labels(field, PNDD_OR, value, edges[i].label);
    root_pop(&r); return value;
}
/* In a canonical one-bit field the only nonempty edge labels are its two
 * literals. A universe edge would already have removed the field node. */
static void bit_targets(const Node *n, uint32_t id, uint32_t field, uint64_t low, uint32_t targets[2]) {
    if (!n || n->field != field) {
        targets[0] = targets[1] = id;
        return;
    }
    targets[0] = targets[1] = 0;
    for (size_t i = 0; i < n->count; ++i) targets[n->edges[i].label != low] = n->edges[i].target;
}
static uint32_t make_bit_node(uint32_t field, uint32_t low, uint32_t high) {
    if (low == INVALID_ID || high == INVALID_ID || atomic_load(&G->failure)) return INVALID_ID;
    if (low == high) return low;
    const uint64_t *labels = G->fields[field].bit_labels;
    Edge edges[2];
    if (!low || !high) {
        edges[0] = low ? (Edge){labels[0], low} : (Edge){labels[1], high};
        return intern_node(field, edges, 1);
    }
    unsigned first = low > high;
    edges[first] = (Edge){labels[0], low};
    edges[!first] = (Edge){labels[1], high};
    return intern_node(field, edges, 2);
}
/* Caller-side apply holds admission and no Lace task is active. The shared
 * cache stays interoperable with Lace operations without a concurrent CAS. */
static uint32_t cached_bit_apply(size_t index, uint32_t key, uint32_t a, uint32_t b) {
    SharedCache *slot = G->cache + index;
#ifdef PNDD_OPTIMISTIC_CACHE
    if ((atomic_load_explicit(&slot->stamp, memory_order_relaxed) & CACHE_KEY_MASK) == key &&
        atomic_load_explicit(&slot->a, memory_order_relaxed) == a &&
        atomic_load_explicit(&slot->b, memory_order_relaxed) == b) {
        ++G->worker_stats[0].hits;
        return (uint32_t)atomic_load_explicit(&slot->result, memory_order_relaxed);
    }
#else
    if (slot->key == key && slot->a == a && slot->b == b) {
        ++G->worker_stats[0].hits;
        return (uint32_t)slot->result;
    }
#endif
    ++G->worker_stats[0].misses;
    return INVALID_ID;
}
static void cache_bit_apply(size_t index, uint32_t key, uint32_t a, uint32_t b, uint32_t result) {
    SharedCache *slot = G->cache + index;
#ifdef PNDD_OPTIMISTIC_CACHE
    uint64_t version = atomic_load_explicit(&slot->stamp, memory_order_relaxed) & CACHE_VERSION_MASK;
    if (version == CACHE_VERSION_MASK) return;
    atomic_store_explicit(&slot->a, a, memory_order_relaxed);
    atomic_store_explicit(&slot->b, b, memory_order_relaxed);
    atomic_store_explicit(&slot->result, result, memory_order_relaxed);
    atomic_store_explicit(&slot->stamp, (version + CACHE_VERSION_STEP) | key, memory_order_release);
#else
    *slot = (Cache){a, b, result, key};
#endif
}
/* Scalar apply over one-bit plain BDD labels can only have two child jobs.
 * No label operations or in-task collections occur on this path. */
static uint32_t apply_bit_on_caller(uint32_t op, uint32_t a, uint32_t b) {
    if (a == INVALID_ID || b == INVALID_ID) return INVALID_ID;
    order_apply_pair(op, &a, &b);
    uint32_t result = apply_terminal(op, a, b);
    if (result != INVALID_ID) return result;
    uint32_t key = op + 1;
    size_t slot = cache_index(key, cache_hash(key, a, b));
    result = cached_bit_apply(slot, key, a, b);
    if (result != INVALID_ID) return result;
    const Node *an = a < 2 ? NULL : node(a), *bn = b < 2 ? NULL : node(b);
    uint32_t af = an ? an->field : (uint32_t)G->field_count;
    uint32_t bf = bn ? bn->field : (uint32_t)G->field_count;
    uint32_t field = af < bf ? af : bf, at[2], bt[2];
    uint64_t label = G->fields[field].bit_labels[0];
    bit_targets(an, a, field, label, at);
    bit_targets(bn, b, field, label, bt);
    uint32_t low = apply_bit_on_caller(op, at[0], bt[0]);
    uint32_t high = apply_bit_on_caller(op, at[1], bt[1]);
    result = make_bit_node(field, low, high);
    if (result != INVALID_ID) cache_bit_apply(slot, key, a, b, result);
    return result;
}
TASK_IMPL_4(uint32_t, apply_rec, uint32_t, op, uint32_t, a, uint32_t, b, uint32_t, depth) {
    YIELD_NEWFRAME();
    if (atomic_load(&G->failure) || a == INVALID_ID || b == INVALID_ID) return INVALID_ID;
    order_apply_pair(op, &a, &b);
    uint32_t terminal = apply_terminal(op, a, b);
    if (terminal != INVALID_ID) return terminal;
    uint64_t result;
    if (pndd_cache_get(op + 1, a, b, &result)) return (uint32_t)result;
    if (op > PNDD_DIFF) {
        uint32_t x, y;
        switch (op) {
        case PNDD_XOR:
            x = CALL(apply_rec, PNDD_DIFF, a, b, depth); y = CALL(apply_rec, PNDD_DIFF, b, a, depth);
            result = CALL(apply_rec, PNDD_OR, x, y, depth); break;
        case PNDD_IMP:
            x = CALL(apply_rec, PNDD_DIFF, 1, a, depth); result = CALL(apply_rec, PNDD_OR, x, b, depth); break;
        case PNDD_EQUIV:
            x = CALL(apply_rec, PNDD_XOR, a, b, depth); result = CALL(apply_rec, PNDD_DIFF, 1, x, depth); break;
        default:
            x = CALL(apply_rec, op == PNDD_NAND ? PNDD_AND : PNDD_OR, a, b, depth);
            result = CALL(apply_rec, PNDD_DIFF, 1, x, depth); break;
        }
        pndd_cache_put(op + 1, a, b, result); return (uint32_t)result;
    }
    uint32_t af = node_field(a), bf = node_field(b), field = af < bf ? af : bf;
    Field *f = &G->fields[field];
    if (f->spec.width == 1 && (!G->config.ndd_parallel || G->config.task_threshold > 2)) {
        uint32_t at[2], bt[2];
        bit_targets(a < 2 ? NULL : node(a), a, field, f->bit_labels[0], at);
        bit_targets(b < 2 ? NULL : node(b), b, field, f->bit_labels[0], bt);
        uint32_t left = CALL(apply_rec, op, at[0], bt[0], depth);
        uint32_t right = CALL(apply_rec, op, at[1], bt[1], depth);
        result = make_bit_node(field, left, right);
        pndd_cache_put(op + 1, a, b, result);
        return (uint32_t)result;
    }
#ifdef PNDD_LEAF_APPLY
    if (af != bf) {
        uint32_t early = af < bf ? a : b, later = af < bf ? b : a;
        Node *n = node(early);
        if (n->count == 1) {
            Edge edge = n->edges[0];
            uint32_t child = af < bf ? CALL(apply_rec, op, edge.target, b, depth)
                                     : CALL(apply_rec, op, a, edge.target, depth);
            if (child == INVALID_ID) return INVALID_ID;
            if (op == PNDD_AND || (op == PNDD_DIFF && af < bf)) {
                result = child == edge.target ? early : make_single_edge(field, edge.label, child);
            } else if (child == later) {
                result = later;
            } else {
                uint64_t complement = labels(field, PNDD_DIFF, f->universe, edge.label);
                Edge edges[] = {{edge.label, child}, {complement, later}};
                result = make_node(field, edges, 2);
            }
            pndd_cache_put(op + 1, a, b, result);
            return (uint32_t)result;
        }
    } else {
        Node *an = node(a), *bn = node(b);
        if (an->count == 1 && bn->count == 1) {
            Edge left = an->edges[0], right = bn->edges[0];
            if (left.target == right.target) {
                result = make_single_edge(field, labels(field, op, left.label, right.label), left.target);
                pndd_cache_put(op + 1, a, b, result);
                return (uint32_t)result;
            }
            if (left.label == right.label) {
                uint32_t child = CALL(apply_rec, op, left.target, right.target, depth);
                result = make_single_edge(field, left.label, child);
                pndd_cache_put(op + 1, a, b, result);
                return (uint32_t)result;
            }
            if (op == PNDD_AND) {
                uint64_t overlap = labels(field, PNDD_AND, left.label, right.label);
                if (overlap == PNDD_INVALID) return INVALID_ID;
                result = 0;
                if (overlap) {
                    RootFrame root;
                    root_push(&root, field, &overlap, sizeof(overlap), 1);
                    uint32_t child = CALL(apply_rec, op, left.target, right.target, depth);
                    result = make_single_edge(field, overlap, child);
                    root_pop(&root);
                }
                pndd_cache_put(op + 1, a, b, result);
                return (uint32_t)result;
            }
        }
    }
#endif
#ifdef PNDD_PROFILE
    uint64_t prepare_start = now_ns();
#endif
    Edge av = {G->fields[field].universe, a}, bv = {G->fields[field].universe, b};
    const Edge *ae = af == field ? node(a)->edges : &av, *be = bf == field ? node(b)->edges : &bv;
    size_t ac = af == field ? node(a)->count : 1, bc = bf == field ? node(b)->count : 1;
    if (ac > (SIZE_MAX - ac - bc) / bc) { fail(1); return INVALID_ID; }
    size_t capacity = af != bf ? (af < bf ? ac : bc) + 1 : ac * bc + ac + bc;
    Job small_jobs[8]; Edge small_edges[8];
    int heap = capacity > 8;
    Job *jobs = heap ? allocate(capacity * sizeof(Job)) : small_jobs;
    Edge *edges = heap ? allocate(capacity * sizeof(Edge)) : small_edges;
    if (!jobs || !edges) { deallocate(jobs); deallocate(edges); return INVALID_ID; }
    RootFrame jr, er; root_push(&jr, field, jobs, sizeof(Job), 0); root_push(&er, field, edges, sizeof(Edge), 0);
    uint64_t covered[2] = {0, 0}; RootFrame cr; root_push(&cr, field, covered, sizeof(uint64_t), 2);
    size_t jc = 0, ec = 0;
    if (af != bf) {
        const Edge *early = af < bf ? ae : be; size_t count = af < bf ? ac : bc;
        for (size_t i = 0; i < count; ++i) {
            jobs[jc] = (Job){early[i].label, af < bf ? early[i].target : a,
                            bf < af ? early[i].target : b, INVALID_ID}; jr.count = ++jc;
        }
        if (op == PNDD_OR || (op == PNDD_DIFF && bf < af)) {
            covered[0] = coverage(field, early, count);
            covered[1] = labels(field, PNDD_DIFF, G->fields[field].universe, covered[0]);
            if (covered[1] && covered[1] != PNDD_INVALID) {
                edges[ec++] = (Edge){covered[1], af < bf ? b : a}; er.count = ec;
            }
        }
    } else {
#ifdef PNDD_RESIDUAL_APPLY
    if (op == PNDD_AND) {
        for (size_t i = 0; i < ac && !atomic_load(&G->failure); ++i) for (size_t j = 0; j < bc; ++j) {
            uint64_t intersection = labels(field, PNDD_AND, ae[i].label, be[j].label);
            if (intersection && intersection != PNDD_INVALID) {
                jobs[jc] = (Job){intersection, ae[i].target, be[j].target, INVALID_ID}; jr.count = ++jc;
            }
        }
    } else {
        uint64_t small_residual[8]; int residual_heap = op == PNDD_OR && bc > 8;
        uint64_t *remaining_b = op == PNDD_OR ? (residual_heap ? allocate(bc * sizeof(uint64_t)) : small_residual) : NULL;
        if (remaining_b) for (size_t j = 0; j < bc; ++j) remaining_b[j] = be[j].label;
        RootFrame br; root_push(&br, field, remaining_b, sizeof(uint64_t), remaining_b ? bc : 0);
        for (size_t i = 0; i < ac && !atomic_load(&G->failure); ++i) {
            covered[0] = ae[i].label;
            for (size_t j = 0; j < bc && covered[0] && !atomic_load(&G->failure); ++j) {
                uint64_t other = op == PNDD_OR ? remaining_b[j] : be[j].label;
                if (!other) continue;
                if (op == PNDD_DIFF && ae[i].target == be[j].target) {
                    covered[0] = labels(field, PNDD_DIFF, covered[0], other); continue;
                }
                uint64_t intersection = labels(field, PNDD_AND, covered[0], other);
                if (!intersection || intersection == PNDD_INVALID) continue;
                jobs[jc] = (Job){intersection, ae[i].target, be[j].target, INVALID_ID}; jr.count = ++jc;
                covered[0] = intersection == covered[0] ? 0 : labels(field, PNDD_DIFF, covered[0], intersection);
                if (op == PNDD_OR)
                    remaining_b[j] = intersection == remaining_b[j] ? 0 : labels(field, PNDD_DIFF, remaining_b[j], intersection);
            }
            if (covered[0] && covered[0] != PNDD_INVALID) { edges[ec++] = (Edge){covered[0], ae[i].target}; er.count = ec; }
        }
        if (op == PNDD_OR) for (size_t j = 0; j < bc && !atomic_load(&G->failure); ++j)
            if (remaining_b[j] && remaining_b[j] != PNDD_INVALID) { edges[ec++] = (Edge){remaining_b[j], be[j].target}; er.count = ec; }
        root_pop(&br); if (residual_heap) deallocate(remaining_b);
    }
#else
    for (size_t i = 0; i < ac && !atomic_load(&G->failure); ++i) for (size_t j = 0; j < bc; ++j) {
        if (op == PNDD_DIFF && ae[i].target == be[j].target) continue;
        uint64_t intersection = labels(field, PNDD_AND, ae[i].label, be[j].label);
        if (intersection && intersection != PNDD_INVALID) {
            jobs[jc] = (Job){intersection, ae[i].target, be[j].target, INVALID_ID}; jr.count = ++jc;
        }
    }
    if (op != PNDD_AND && !atomic_load(&G->failure)) {
        covered[1] = coverage(field, be, bc);
        for (size_t i = 0; i < ac; ++i) {
            uint64_t residual = labels(field, PNDD_DIFF, ae[i].label, covered[1]);
            if (residual && residual != PNDD_INVALID) { edges[ec++] = (Edge){residual, ae[i].target}; er.count = ec; }
        }
        if (op == PNDD_OR) {
            covered[0] = coverage(field, ae, ac);
            for (size_t i = 0; i < bc; ++i) {
                uint64_t residual = labels(field, PNDD_DIFF, be[i].label, covered[0]);
                if (residual && residual != PNDD_INVALID) { edges[ec++] = (Edge){residual, be[i].target}; er.count = ec; }
            }
        }
    }
#endif
    }
#ifdef PNDD_PROFILE
    Profile *p = &worker_stats()->profile;
    ++p->misses; p->prepare_ns += now_ns() - prepare_start; p->jobs += jc;
    ++p->bins[jc == 0 ? 0 : jc == 1 ? 1 : jc < 4 ? 2 : jc < 16 ? 3 : 4];
    for (size_t i = 0; i < jc; ++i)
        if (jobs[i].a > 1 && jobs[i].b > 1 && jobs[i].a != jobs[i].b) ++p->costly_jobs;
#endif
    CALL(process_jobs, jobs, jc, op, depth, __lace_worker->worker);
    uint64_t start = now_ns();
    for (size_t i = 0; i < jc; ++i) { edges[ec++] = (Edge){jobs[i].label, jobs[i].target}; er.count = ec; }
    result = make_node(field, edges, ec);
    worker_stats()->merge_ns += now_ns() - start;
    root_pop(&cr); root_pop(&er); root_pop(&jr);
    if (heap) { deallocate(edges); deallocate(jobs); }
    pndd_cache_put(op + 1, a, b, result); return (uint32_t)result;
}
TASK_DECL_5(uint32_t, reduce_rec, uint32_t, const uint32_t *, size_t, uint32_t, uint32_t);
TASK_IMPL_5(uint32_t, reduce_rec, uint32_t, op, const uint32_t *, values, size_t, count, uint32_t, depth, uint32_t, owner) {
    if (__lace_worker->worker != owner) atomic_fetch_add(&G->stolen, 1);
    if (!count) return op == PNDD_AND ? 1 : 0;
    if (count == 1) return values[0];
    size_t half = count / 2; uint32_t left, right;
    if (G->config.batch_parallel && G->config.workers > 1 && depth < G->config.spawn_depth && count > 2) {
        atomic_fetch_add(&G->tasks, 1);
        SPAWN(reduce_rec, op, values, half, depth + 1, __lace_worker->worker);
        right = CALL(reduce_rec, op, values + half, count - half, depth + 1, __lace_worker->worker);
        left = SYNC(reduce_rec);
    } else {
        left = CALL(reduce_rec, op, values, half, depth + 1, __lace_worker->worker);
        right = CALL(reduce_rec, op, values + half, count - half, depth + 1, __lace_worker->worker);
    }
    return CALL(apply_rec, op, left, right, 0);
}
TASK_IMPL_3(uint32_t, exist_rec, uint32_t, a, uint32_t, field, uint32_t, depth) {
    YIELD_NEWFRAME();
    if (atomic_load(&G->failure) || a == INVALID_ID) return INVALID_ID;
    if (node_field(a) > field) return a;
    uint64_t cached; if (pndd_cache_get(0x10000 + field, a, 0, &cached)) return (uint32_t)cached;
    Node *n = node(a); uint32_t result;
    if (n->field == field) {
        if (n->count == 1) result = n->edges[0].target;
        else if (n->count == 2) result = CALL(apply_rec, PNDD_OR, n->edges[0].target, n->edges[1].target, 0);
        else {
            uint32_t *targets = allocate(n->count * sizeof(*targets));
            if (!targets) return INVALID_ID;
            for (size_t i = 0; i < n->count; ++i) targets[i] = n->edges[i].target;
            result = CALL(reduce_rec, PNDD_OR, targets, n->count, 0, __lace_worker->worker);
            deallocate(targets);
        }
    } else {
        Job small_jobs[2]; Edge small_edges[2];
        int heap = n->count > 2;
        Job *jobs = heap ? allocate(n->count * sizeof(*jobs)) : small_jobs;
        Edge *edges = heap ? allocate(n->count * sizeof(*edges)) : small_edges;
        if (!jobs || !edges) { deallocate(jobs); deallocate(edges); return INVALID_ID; }
        for (size_t i = 0; i < n->count; ++i) jobs[i] = (Job){n->edges[i].label, n->edges[i].target, 0, INVALID_ID};
        CALL(process_jobs, jobs, n->count, 16 + field, depth, __lace_worker->worker);
        for (size_t i = 0; i < n->count; ++i) edges[i] = (Edge){jobs[i].label, jobs[i].target};
        result = make_node(n->field, edges, n->count);
        if (heap) { deallocate(jobs); deallocate(edges); }
    }
    pndd_cache_put(0x10000 + field, a, 0, result); return result;
}
/* A single-bit projection with no task splits owns this memo for the duration
 * of the traversal. A bounded shared cache can evict nodes still needed by
 * other branches of the same input, causing repeated visits to shared DAGs. */
enum { PROJECTION_SMALL_CAPACITY = 64 };
typedef struct { uint64_t *entries; size_t capacity, used; } ProjectionMemo;
static size_t projection_slot(const ProjectionMemo *memo, uint32_t id) {
    size_t mask = memo->capacity - 1;
    size_t slot = mix(id) & mask;
    while (memo->entries[slot] && (memo->entries[slot] >> 32) != id) slot = (slot + 1) & mask;
    return slot;
}
static int projection_grow(ProjectionMemo *memo) {
    ProjectionMemo larger = {allocate(2 * memo->capacity * sizeof(uint64_t)), 2 * memo->capacity, memo->used};
    if (!larger.entries) return 0;
    for (size_t i = 0; i < memo->capacity; ++i) {
        uint64_t entry = memo->entries[i];
        if (entry) larger.entries[projection_slot(&larger, (uint32_t)(entry >> 32))] = entry;
    }
    if (memo->capacity > PROJECTION_SMALL_CAPACITY) deallocate(memo->entries);
    *memo = larger;
    return 1;
}
static uint32_t exist_bit_rec(uint32_t id, uint32_t field, ProjectionMemo *memo,
                              WorkerP *__lace_worker, Task *__lace_dq_head) {
    if (node_field(id) > field) return id;
    uint64_t entry = memo->entries[projection_slot(memo, id)];
    if (entry) return (uint32_t)entry;
    Node *n = node(id);
    uint32_t result;
    if (n->field == field) {
        result = n->edges[0].target;
        if (n->count == 2) {
            result = __lace_worker ? CALL(apply_rec, PNDD_OR, result, n->edges[1].target, 0)
                                   : apply_bit_on_caller(PNDD_OR, result, n->edges[1].target);
        }
    } else {
        uint32_t targets[2] = {0, 0};
        uint64_t low = G->fields[n->field].bit_labels[0];
        int changed = 0;
        for (size_t i = 0; i < n->count; ++i) {
            Edge edge = n->edges[i];
            uint32_t target = exist_bit_rec(edge.target, field, memo, __lace_worker, __lace_dq_head);
            if (target == INVALID_ID) return INVALID_ID;
            changed |= target != edge.target;
            targets[edge.label != low] = target;
        }
        result = changed ? make_bit_node(n->field, targets[0], targets[1]) : id;
    }
    if (result == INVALID_ID) return INVALID_ID;
    if (memo->used >= memo->capacity / 2 && !projection_grow(memo)) return INVALID_ID;
    memo->entries[projection_slot(memo, id)] = ((uint64_t)id << 32) | result;
    ++memo->used;
    return result;
}
static uint32_t project_bit(uint32_t id, uint32_t field, WorkerP *worker, Task *dq_head) {
    uint64_t small[PROJECTION_SMALL_CAPACITY] = {0};
    ProjectionMemo memo = {small, sizeof(small) / sizeof(*small), 0};
    uint32_t result = exist_bit_rec(id, field, &memo, worker, dq_head);
    if (memo.entries != small) deallocate(memo.entries);
    return result;
}
TASK_DECL_2(uint32_t, exist_bit, uint32_t, uint32_t);
TASK_IMPL_2(uint32_t, exist_bit, uint32_t, id, uint32_t, field) {
    return project_bit(id, field, __lace_worker, __lace_dq_head);
}
/* Sylvan may collect during any label allocation. The frame pauses all workers;
 * marking every allocated NDD preserves operation-cache and unpublished-child
 * results. Temporary label vectors and label-task results are separate roots. */
VOID_TASK_DECL_0(mark_labels);
VOID_TASK_IMPL_0(mark_labels) {
    for (size_t f = 0; f < G->field_count; ++f) {
        if (G->fields[f].spec.backend == PNDD_BCDD) CALL(mtbdd_gc_mark_rec, G->fields[f].universe);
        if (G->fields[f].spec.backend == PNDD_ZDD) CALL(zdd_gc_mark_rec, G->fields[f].universe);
    }
    for (uint32_t id = 2; id < G->node_high; ++id) {
        Node *n = node(id); if (!n) continue;
        pndd_backend mode = G->fields[n->field].spec.backend;
        for (size_t i = 0; i < n->count; ++i) {
            if (mode == PNDD_BCDD) CALL(mtbdd_gc_mark_rec, n->edges[i].label);
            if (mode == PNDD_ZDD) CALL(zdd_gc_mark_rec, n->edges[i].label);
        }
    }
    for (unsigned w = 0; w < G->config.workers; ++w) for (RootFrame *r = G->roots[w].head; r; r = r->previous) {
        pndd_backend mode = G->fields[r->field].spec.backend;
        if (mode != PNDD_BCDD && mode != PNDD_ZDD) continue;
        for (size_t i = 0; i < r->count; ++i) {
            uint64_t value = *(uint64_t *)((char *)r->values + i * r->stride);
            if (value == PNDD_INVALID) continue;
            if (mode == PNDD_BCDD) CALL(mtbdd_gc_mark_rec, value); else CALL(zdd_gc_mark_rec, value);
        }
    }
}
static void sylvan_pre(WorkerP *worker, Task *task) {
    (void)worker; (void)task;
    clear_label_caches();
    atomic_fetch_add(&G->label_collections, 1);
}
static void mark_node(uint32_t id) {
    if (id < 2) return;
    Node *n = node(id); if (!n || n->mark) return; n->mark = 1;
    for (size_t i = 0; i < n->count; ++i) mark_node(n->edges[i].target);
}
static void clear_marked_nodes(uint32_t id) {
    if (id < 2) return;
    Node *n = node(id);
    if (!n->mark) return;
    n->mark = 0;
    for (size_t i = 0; i < n->count; ++i) clear_marked_nodes(n->edges[i].target);
}
static void mark_plain(uint64_t id, int bits) {
    if (id == 0 || (id == 1 && !bits)) return;
    Label *l = label(id); if (!l || l->mark) return; l->mark = 1;
    if (!bits) { mark_plain(l->low, 0); mark_plain(l->high, 0); }
}
VOID_TASK_DECL_0(sweep_nodes);
VOID_TASK_IMPL_0(sweep_nodes) {
    /* Only invoked at an admitted operation boundary. No active NDD allocation. */
    for (unsigned i = 0; i < G->config.workers; ++i) {
        WorkerStats *w = &G->worker_stats[i];
        atomic_fetch_add(&G->nodes_live, w->nodes_live); w->nodes_live = 0;
        atomic_fetch_add(&G->labels_live, w->labels_live); w->labels_live = 0;
        w->node_next = w->node_end = 0;
        w->recycled_count = 0;
    }
    clear_operation_caches();
    for (uint32_t i = 2; i < G->node_high; ++i) { Node *n = node(i); if (n && n->refs) mark_node(i); }
    for (size_t f = 0; f < G->field_count; ++f) {
        Field *field = &G->fields[f];
        for (size_t i = 0; i < field->spec.width * 2; ++i) mark_node(field->literals[i]);
        if (field->spec.backend == PNDD_BITSET) mark_plain(field->universe, 1);
    }
    for (size_t s = 0; s < SHARDS; ++s) {
        memset(G->node_unique[s].buckets, 0, G->node_unique[s].size * sizeof(uint32_t)); G->node_unique[s].count = 0;
        memset(G->label_unique[s].buckets, 0, G->label_unique[s].size * sizeof(uint32_t)); G->label_unique[s].count = 0;
    }
    G->free_node_count = G->free_label_count = 0;
    size_t dead_nodes = 0, dead_labels = 0;
    for (uint32_t i = 2; i < G->node_high; ++i) {
        Node *n = node(i);
        if (n && !n->mark) {
#ifdef PNDD_NODE_SLABS
            if (n->count <= 1) recycle_node_cell(n); else
#endif
            deallocate(n);
            atomic_store_explicit((_Atomic(Node *) *)&atomic_load(&G->node_blocks[i / BLOCK])[i % BLOCK],
                                  NULL, memory_order_relaxed);
            ++dead_nodes;
            n = NULL;
        }
        if (!n) { G->free_nodes[G->free_node_count++] = i; continue; }
        n->mark = 0;
        Unique *u = &G->node_unique[n->hash % SHARDS]; size_t bucket = (n->hash / SHARDS) & (u->size - 1);
        n->next = u->buckets[bucket]; u->buckets[bucket] = i; ++u->count;
        pndd_backend mode = G->fields[n->field].spec.backend;
        if (mode == PNDD_BDD || mode == PNDD_BITSET) for (size_t j = 0; j < n->count; ++j) mark_plain(n->edges[j].label, mode == PNDD_BITSET);
    }
    for (uint32_t i = 2; i < G->label_high; ++i) {
        Label **block = atomic_load(&G->label_blocks[i / BLOCK]); Label *l = block[i % BLOCK];
        if (l && !l->mark) { deallocate(l); block[i % BLOCK] = NULL; ++dead_labels; l = NULL; }
        if (!l) { G->free_labels[G->free_label_count++] = i; continue; }
        l->mark = 0;
        Unique *u = &G->label_unique[l->hash % SHARDS]; size_t bucket = (l->hash / SHARDS) & (u->size - 1);
        l->next = u->buckets[bucket]; u->buckets[bucket] = i; ++u->count;
    }
    atomic_fetch_sub(&G->nodes_live, dead_nodes);
    atomic_fetch_sub(&G->labels_live, dead_labels);
    atomic_fetch_add(&G->collections, 1); G->last_gc_bytes = atomic_load(&G->bytes);
}
VOID_TASK_DECL_0(collect_task);
VOID_TASK_IMPL_0(collect_task) {
    /* Freelist capacity is sized outside the stopped frame and reused. */
    NEWFRAME(sweep_nodes);
    if (G->sylvan) CALL(sylvan_gc);
}
static int prepare_collect(void) {
    /* These are auxiliary memory, included in the memory budget. */
    G->allocation_limit = G->hard_limit;
    uint32_t *nf = G->free_node_capacity < G->node_high
                 ? allocate((size_t)G->node_high * sizeof(*nf)) : G->free_nodes;
    uint32_t *lf = G->free_label_capacity < G->label_high
                 ? allocate((size_t)G->label_high * sizeof(*lf)) : G->free_labels;
    G->allocation_limit = G->hard_limit * 4 / 5;
    if (!nf || !lf) {
        if (nf != G->free_nodes) deallocate(nf);
        if (lf != G->free_labels) deallocate(lf);
        return 0;
    }
    if (nf != G->free_nodes) { deallocate(G->free_nodes); G->free_nodes = nf; G->free_node_capacity = G->node_high; }
    if (lf != G->free_labels) { deallocate(G->free_labels); G->free_labels = lf; G->free_label_capacity = G->label_high; }
    return 1;
}
static int collect_internal(void) {
    PROFILE_START;
    if (!prepare_collect()) return 0;
    atomic_fetch_add(&G->runs, 1); RUN(collect_task);
    PROFILE_END(4); return !atomic_load(&G->failure);
}
static int begin_deferred(pndd_engine *engine, int defer_gc) {
    if (!engine || engine != G) { open_error = "Closed or foreign engine"; return 0; }
    G->pending_gc = 0;
    reset_failure();
    ++G->admissions;
    if ((G->config.gc_interval && G->admissions % G->config.gc_interval == 0) ||
        (atomic_load(&G->bytes) > G->allocation_limit * 3 / 4 && atomic_load(&G->bytes) > G->last_gc_bytes + 65536)) {
        if (defer_gc) G->pending_gc = 1;
        else if (!collect_internal()) return 0;
    }
    return 1;
}
static int begin(pndd_engine *engine) { return begin_deferred(engine, 0); }
/* Called from the admitted top-level Lace task before creating temporary IDs. */
static int collect_deferred(void) {
    if (!G->pending_gc) return 1;
    G->pending_gc = 0;
    if (!prepare_collect()) return 0;
    LACE_VARS; CALL(collect_task);
    return !atomic_load(&G->failure);
}
static uint32_t resolve(uint64_t handle) {
    uint32_t id = (uint32_t)handle;
    if (handle == PNDD_INVALID || id >= G->node_high) { fail(2); return INVALID_ID; }
    Node *n = node(id);
    if (!n || n->cookie != (uint32_t)(handle >> 32) || !n->refs) { fail(2); return INVALID_ID; }
    return id;
}
static pndd_handle own(uint32_t id) {
    if (id == INVALID_ID || atomic_load(&G->failure)) return PNDD_INVALID;
    Node *n = node(id); if (n->refs == UINT32_MAX) { fail(2); return PNDD_INVALID; }
    ++n->refs; return ((uint64_t)n->cookie << 32) | id;
}
static double gap(uint32_t first, uint32_t last) {
    int bits = 0; for (uint32_t i = first; i < last; ++i) bits += (int)G->fields[i].spec.width;
    return ldexp(1.0, bits);
}
static double label_count(uint32_t field, uint64_t value, uint32_t start) {
    pndd_backend mode = G->fields[field].spec.backend;
    if (!value) return 0;
    if (mode == PNDD_BITSET) return ldexp((double)(__builtin_popcountll(label(value)->low) + __builtin_popcountll(label(value)->high)), -(int)(G->widths[mode] - G->fields[field].spec.width));
    uint64_t bits; uint32_t key = 0x200 + mode * 8192 + start;
    if (pndd_cache_get(key, value, label_end(field), &bits)) { double d; memcpy(&d, &bits, 8); return d; }
    double count;
    if (value == truth(field)) count = mode == PNDD_ZDD ? 1 : ldexp(1.0, (int)(label_end(field) - start));
    else {
        uint32_t var = label_var(field, value);
        count = label_count(field, branch(field, value, var, 0), var + 1) + label_count(field, branch(field, value, var, 1), var + 1);
        if (mode != PNDD_ZDD) count = ldexp(count, (int)(var - start));
    }
    memcpy(&bits, &count, 8); pndd_cache_put(key, value, label_end(field), bits); return count;
}
static double count_node(uint32_t id, double *memo, unsigned char *seen) {
    if (id < 2) return (double)id;
#ifdef PNDD_EXPERIMENT_SATCOUNT_CACHE
    if (node(id)->sat_count_valid) return node(id)->sat_count;
#else
    if (seen[id]) return memo[id];
#endif
    Node *n = node(id); double result = 0;
    for (size_t i = 0; i < n->count; ++i) {
        uint32_t child = n->edges[i].target;
        double lc = label_count(n->field, n->edges[i].label, G->fields[n->field].start);
        result += lc * gap(n->field + 1, node_field(child)) * count_node(child, memo, seen);
    }
#ifdef PNDD_EXPERIMENT_SATCOUNT_CACHE
    n->sat_count = result; n->sat_count_valid = 1;
#else
    seen[id] = 1; memo[id] = result;
#endif
    return result;
}
static double satcount_internal(uint32_t id) {
    if (id == INVALID_ID) return NAN;
    if (id == 0) return 0;
    if (id == 1) return gap(0, (uint32_t)G->field_count);
#ifdef PNDD_EXPERIMENT_SATCOUNT_CACHE
    return gap(0, node_field(id)) * count_node(id, NULL, NULL);
#else
    double *memo = allocate((size_t)G->node_high * sizeof(double)); unsigned char *seen = allocate(G->node_high);
    if (!memo || !seen) { deallocate(memo); deallocate(seen); return NAN; }
    double result = gap(0, node_field(id)) * count_node(id, memo, seen);
    deallocate(memo); deallocate(seen); return result;
#endif
}
static int label_matches(uint32_t field, uint64_t value, uint64_t assignment) {
    pndd_backend mode = G->fields[field].spec.backend; Field *f = &G->fields[field];
    if (mode == PNDD_BITSET) {
        if (!value) return 0;
        Label *l = label(value);
        return assignment < 64 ? (int)((l->low >> assignment) & 1) : (int)((l->high >> (assignment - 64)) & 1);
    }
    if (mode == PNDD_ZDD) {
        for (uint32_t var = f->start; var < G->widths[mode]; ++var) {
            uint32_t shift = G->widths[mode] - 1 - var;
            int bit = shift < 64 ? (int)((assignment >> shift) & 1) : 0;
            value = branch(field, value, var, bit); if (!value) return 0;
        }
    } else while (value && value != truth(field)) {
        uint32_t var = label_var(field, value);
        uint32_t shift = reversed(field) ? var : label_end(field) - 1 - var;
        value = branch(field, value, var, shift < 64 ? (int)((assignment >> shift) & 1) : 0);
    }
    return value == truth(field);
}
TASK_DECL_4(uint32_t, construct, uint32_t, uint32_t, uint64_t, int);
TASK_IMPL_4(uint32_t, construct, uint32_t, field, uint32_t, bit, uint64_t, value, int, type) {
    Field *f = &G->fields[field]; pndd_backend mode = f->spec.backend;
    if (type == 0) return f->literals[bit * 2 + !!value];
    uint64_t current = truth(field); RootFrame root; root_push(&root, field, &current, sizeof(current), 1);
    if (mode == PNDD_BITSET) {
        uint64_t low = 0, high = 0;
        for (unsigned assignment = 0; assignment < (1u << G->widths[mode]); ++assignment)
            if ((assignment & ((UINT64_C(1) << f->spec.width) - 1)) == value) {
                if (assignment < 64) low |= UINT64_C(1) << assignment; else high |= UINT64_C(1) << (assignment - 64);
            }
        current = plain_make(LABEL_BITS, low, high);
    } else for (uint32_t v = label_end(field); v > f->start; --v) {
        uint32_t shift = reversed(field) ? v - 1 : label_end(field) - v;
        int positive = shift < 64 ? (int)((value >> shift) & 1) : 0;
        current = make_label(field, v - 1, positive ? 0 : current, positive ? current : 0);
        if (current == PNDD_INVALID) break;
    }
    Edge edge = {current, 1}; uint32_t result = make_node(field, &edge, 1); root_pop(&root); return result;
}
VOID_TASK_DECL_0(initialize_fields);
VOID_TASK_IMPL_0(initialize_fields) {
    for (uint32_t f = 0; f < G->field_count && !atomic_load(&G->failure); ++f) {
        Field *field = &G->fields[f]; pndd_backend mode = field->spec.backend;
        field->universe = truth(f);
        if (mode == PNDD_BITSET) {
            unsigned count = 1u << G->widths[mode];
            field->universe = plain_make(LABEL_BITS, count >= 64 ? UINT64_MAX : (UINT64_C(1) << count) - 1, count == 128 ? UINT64_MAX : 0);
        } else if (mode == PNDD_ZDD) {
            for (uint32_t v = G->widths[mode]; v > field->start; --v)
                field->universe = make_label(f, v - 1, field->universe, field->universe);
        }
        for (uint32_t bit = 0; bit < field->spec.width && !atomic_load(&G->failure); ++bit) for (unsigned positive = 0; positive < 2; ++positive) {
            uint64_t value = truth(f); RootFrame root; root_push(&root, f, &value, sizeof(value), 1);
            uint32_t variable = reversed(f) ? field->spec.width - 1 - bit : field->start + bit;
            if (mode == PNDD_BITSET) {
                uint64_t low = 0, high = 0;
                for (unsigned a = 0; a < (1u << G->widths[mode]); ++a)
                    if (((a >> (G->widths[mode] - 1 - variable)) & 1) == positive) {
                        if (a < 64) low |= UINT64_C(1) << a; else high |= UINT64_C(1) << (a - 64);
                    }
                value = plain_make(LABEL_BITS, low, high);
            } else if (mode == PNDD_ZDD) {
                for (uint32_t v = G->widths[mode]; v > field->start && value != PNDD_INVALID; --v)
                    value = make_label(f, v - 1, v - 1 == variable && positive ? 0 : value, v - 1 == variable && !positive ? 0 : value);
            } else value = make_label(f, variable, positive ? 0 : value, positive ? value : 0);
            if (field->spec.width == 1) field->bit_labels[positive] = value;
            Edge edge = {value, 1}; field->literals[bit * 2 + positive] = make_node(f, &edge, 1); root_pop(&root);
        }
    }
}
pndd_config pndd_default_config(void) {
    return (pndd_config){1, 4, 2, 4, 1, 0, 1, 512u * 1024 * 1024, 262144, 128, 0};
}
static void destroy_engine(void) {
#ifdef PNDD_PROFILE
    profile_dump();
#endif
#ifdef PNDD_PAR_PROFILE
    parallel_profile_dump();
#endif
    if (G->sylvan) sylvan_quit();
    lace_stop();
    for (uint32_t i = 0; i < G->node_high; ++i) deallocate_node(node(i));
    NodeSlab *slab = G->node_slabs;
    while (slab) { NodeSlab *next = slab->next; deallocate(slab); slab = next; }
    for (uint32_t i = 2; i < G->label_high; ++i) deallocate(label(i));
    for (size_t i = 0; i < G->field_count; ++i) deallocate(G->fields[i].literals);
    for (size_t i = 0; i < BLOCKS; ++i) { deallocate(atomic_load(&G->node_blocks[i])); deallocate(atomic_load(&G->label_blocks[i])); }
    for (size_t i = 0; i < SHARDS; ++i) {
        deallocate(G->node_unique[i].buckets); deallocate(G->label_unique[i].buckets);

    }
#ifdef PNDD_LOCAL_CACHE
    for (unsigned i = 0; i < G->config.workers; ++i) deallocate(G->worker_stats[i].local_cache);
#endif
    deallocate(G->cache); deallocate(G->roots); deallocate(G->free_nodes); deallocate(G->free_labels);
    pthread_mutex_destroy(&G->allocation); free(G); G = NULL;
}
pndd_engine *pndd_open(const pndd_config *requested, const pndd_field *fields, size_t count) {
    pthread_mutex_lock(&admission);
    pndd_config c = requested ? *requested : pndd_default_config();
    if (G) { open_error = "Only one active native engine is supported"; pthread_mutex_unlock(&admission); return NULL; }
    if (!fields || !count || count > PNDD_MAX_FIELDS || !c.workers || c.workers > 256 || c.memory_bytes < 4u * 1024 * 1024 ||
        !c.cache_entries || c.cache_entries > SIZE_MAX / sizeof(Cache) || (c.cache_entries & (c.cache_entries - 1)) || !c.task_threshold || !c.chunk_size || c.spawn_depth > 32) {
        open_error = "Invalid engine configuration"; pthread_mutex_unlock(&admission); return NULL;
    }
    /* One worker cannot spawn useful parallel work. Normalize once rather
     * than rechecking this on every recursive label/apply scheduling point. */
    if (c.workers == 1) c.label_parallel = c.ndd_parallel = c.batch_parallel = 0;
    for (size_t i = 0; i < count; ++i) if (!fields[i].width || fields[i].width > 4096 || fields[i].backend > PNDD_BITSET || fields[i].backend < PNDD_BDD || (fields[i].backend == PNDD_BITSET && fields[i].width > 7)) {
        open_error = "Field widths must be 1..4096 (BITSET: 1..7)"; pthread_mutex_unlock(&admission); return NULL;
    }
    /* The shard locks make the engine over-aligned; calloc only guarantees
       fundamental alignment. sizeof(pndd_engine) is a multiple of its alignment. */
    G = aligned_alloc(_Alignof(pndd_engine), sizeof(*G));
    if (G) memset(G, 0, sizeof(*G));
    if (!G) { open_error = "Native memory budget exhausted"; pthread_mutex_unlock(&admission); return NULL; }
    G->config = c; G->field_count = count; G->label_high = 2;
    G->single_bit_fields = 1;
    for (size_t i = 0; i < count; ++i) {
        G->fields[i].spec = fields[i];
        if (fields[i].width != 1) G->single_bit_fields = 0;
        if (G->widths[fields[i].backend] < fields[i].width) G->widths[fields[i].backend] = fields[i].width;
        if (fields[i].backend == PNDD_BCDD || fields[i].backend == PNDD_ZDD) G->sylvan = 1;
    }
    G->caller_bit_ops = count <= CALLER_BIT_MAX_FIELDS && G->single_bit_fields && !G->sylvan && !G->widths[PNDD_BITSET]
                       && (!c.ndd_parallel || c.task_threshold > 2);
    for (size_t i = 0; i < count; ++i) G->fields[i].start = reversed((uint32_t)i) ? 0 : G->widths[fields[i].backend] - fields[i].width;
    G->hard_limit = c.memory_bytes - (G->sylvan ? c.memory_bytes / 4 : 0);
    G->allocation_limit = G->hard_limit * 4 / 5;
    /* Include the stable block directory and engine metadata in the budget. */
    atomic_store(&G->bytes, sizeof(*G)); atomic_store(&G->peak, sizeof(*G));
    pthread_mutex_init(&G->allocation, NULL);
    for (size_t i = 0; i < count; ++i)
        G->fields[i].literals = allocate(fields[i].width * 2 * sizeof(uint32_t));
    for (size_t i = 0; i < SHARDS; ++i) {
        atomic_flag_clear(&G->node_unique[i].lock.flag); atomic_flag_clear(&G->label_unique[i].lock.flag); atomic_flag_clear(&G->cache_locks[i].flag);
        G->node_unique[i].size = G->label_unique[i].size = 16;
        G->node_unique[i].buckets = allocate(16 * sizeof(uint32_t)); G->label_unique[i].buckets = allocate(16 * sizeof(uint32_t));
    }
    G->cache = allocate(c.cache_entries * sizeof(SharedCache)); G->roots = allocate(c.workers * sizeof(RootSlot));
#ifdef PNDD_OPTIMISTIC_CACHE
    if (G->cache) for (size_t i = 0; i < c.cache_entries; ++i) {
        atomic_init(&G->cache[i].a, 0); atomic_init(&G->cache[i].b, 0);
        atomic_init(&G->cache[i].result, 0); atomic_init(&G->cache[i].stamp, 0);
    }
#endif
#ifdef PNDD_LOCAL_CACHE
    size_t local_entries = LOCAL_CACHE_ENTRIES;
    while (local_entries > 64 && local_entries * sizeof(Cache) * c.workers > c.memory_bytes / 64)
        local_entries /= 2;
    for (unsigned i = 0; i < c.workers; ++i) {
        G->worker_stats[i].local_entries = local_entries;
        G->worker_stats[i].local_cache = allocate(local_entries * sizeof(Cache));
    }
#endif
    lace_start(c.workers, 100000);
    if (G->sylvan) {
        int initial_ratio = c.memory_bytes > 128u * 1024 * 1024 ? PNDD_SYLVAN_INITIAL_RATIO : 4;
        sylvan_set_limits(c.memory_bytes / 4, 2, initial_ratio); sylvan_init_package(); sylvan_init_bdd(); sylvan_init_zdd();
#ifdef PNDD_EXPERIMENT_SYLVAN_CACHE
        G->label_cache_opid = cache_next_opid();
#endif
        sylvan_gc_add_mark(mark_labels_CALL); sylvan_gc_hook_pregc(sylvan_pre);
    }
    for (unsigned i = 0; i < 2 && !atomic_load(&G->failure); ++i) {
        Node *n = allocate_node(0); if (n) { n->field = (uint32_t)count; n->refs = 1; if (publish_node(n) == INVALID_ID) deallocate_node(n); }
    }
    if (!atomic_load(&G->failure)) RUN(initialize_fields);
    if (atomic_load(&G->failure)) { open_error = "Native memory budget exhausted during initialization"; destroy_engine(); pthread_mutex_unlock(&admission); return NULL; }
    G->last_gc_bytes = atomic_load(&G->bytes);
    pndd_engine *result = G; pthread_mutex_unlock(&admission); return result;
}
void pndd_close(pndd_engine *e) { pthread_mutex_lock(&admission); if (e && e == G) destroy_engine(); pthread_mutex_unlock(&admission); }
const char *pndd_error(pndd_engine *e) {
    if (!e || e != G) return open_error;
    switch (atomic_load(&G->failure)) { case 1: return "Native memory budget or label table exhausted"; case 2: return "Released, stale or foreign node handle"; case 3: return "Invalid operation, field, bit or assignment"; default: return "Success"; }
}
pndd_handle pndd_constant(pndd_engine *e, int value) {
    pthread_mutex_lock(&admission); pndd_handle h = begin(e) ? own(!!value) : PNDD_INVALID; pthread_mutex_unlock(&admission); return h;
}
pndd_handle pndd_literal(pndd_engine *e, uint32_t field, uint32_t bit, int positive) {
    pthread_mutex_lock(&admission); pndd_handle h = PNDD_INVALID;
    if (begin(e)) { if (field >= G->field_count || bit >= G->fields[field].spec.width) fail(3); else h = own(G->fields[field].literals[bit * 2 + !!positive]); }
    pthread_mutex_unlock(&admission); return h;
}
pndd_handle pndd_value(pndd_engine *e, uint32_t field, uint64_t value) {
    pthread_mutex_lock(&admission); pndd_handle h = PNDD_INVALID;
    if (begin(e)) {
        if (field >= G->field_count || (G->fields[field].spec.width < 64 && value >= (UINT64_C(1) << G->fields[field].spec.width))) fail(3);
        else { atomic_fetch_add(&G->runs, 1); h = own(RUN(construct, field, 0, value, 1)); }
    }
    pthread_mutex_unlock(&admission); return h;
}
static pndd_handle apply_admitted(pndd_op op, uint32_t a, uint32_t b) {
    if (G->caller_bit_ops && op <= PNDD_DIFF) {
        caller_scratch = 1;
        uint32_t result = apply_bit_on_caller(op, a, b);
        caller_scratch = 0;
        return own(result);
    }
    order_apply_pair(op, &a, &b);
    uint32_t terminal = apply_terminal(op, a, b);
    if (terminal != INVALID_ID) return own(terminal);
    uint64_t cached;
    if (pndd_cache_get(op + 1, a, b, &cached)) return own((uint32_t)cached);
    atomic_fetch_add(&G->runs, 1);
    return own(RUN(apply_rec, op, a, b, 0));
}
pndd_handle pndd_apply(pndd_engine *e, pndd_op op, pndd_handle a, pndd_handle b) {
    pthread_mutex_lock(&admission); pndd_handle h = PNDD_INVALID;
    PROFILE_START;
    if (begin(e)) {
        uint32_t x = resolve(a), y = resolve(b);
        if (op > PNDD_NOR || op < PNDD_AND) fail(3);
        if (!atomic_load(&G->failure)) h = apply_admitted(op, x, y);
    }
    PROFILE_END(0); pthread_mutex_unlock(&admission); return h;
}
TASK_DECL_3(uint32_t, apply_ite, uint32_t, uint32_t, uint32_t);
TASK_IMPL_3(uint32_t, apply_ite, uint32_t, condition, uint32_t, high, uint32_t, low) {
    Node *selector = node(condition);
    uint32_t field = selector->field;
    if (selector->count == 1 && selector->edges[0].target == 1 &&
        field < node_field(high) && field < node_field(low)) {
        uint64_t positive = selector->edges[0].label;
        uint64_t negative = labels(field, PNDD_DIFF, G->fields[field].universe, positive);
        Edge edges[] = {{positive, high}, {negative, low}};
        return make_node(field, edges, 2);
    }
    uint32_t yes = CALL(apply_rec, PNDD_AND, condition, high, 0);
    uint32_t negated = CALL(apply_rec, PNDD_DIFF, 1, condition, 0);
    uint32_t no = CALL(apply_rec, PNDD_AND, negated, low, 0);
    return CALL(apply_rec, PNDD_OR, yes, no, 0);
}
pndd_handle pndd_ite(pndd_engine *e, pndd_handle condition, pndd_handle high, pndd_handle low) {
    pthread_mutex_lock(&admission);
    pndd_handle result = PNDD_INVALID;
    if (begin(e)) {
        uint32_t c = resolve(condition), h = resolve(high), l = resolve(low);
        if (!atomic_load(&G->failure)) {
            if (h == l || c == 1) result = own(h);
            else if (!c) result = own(l);
            else if (G->caller_bit_ops) {
                caller_scratch = 1;
                Node *selector = node(c);
                uint32_t field = selector->field, id;
                if (selector->count == 1 && selector->edges[0].target == 1 &&
                    field < node_field(h) && field < node_field(l)) {
                    int select_low = selector->edges[0].label == G->fields[field].bit_labels[0];
                    id = make_bit_node(field, select_low ? h : l, select_low ? l : h);
                } else {
                    uint32_t yes = apply_bit_on_caller(PNDD_AND, c, h);
                    uint32_t negated = apply_bit_on_caller(PNDD_DIFF, 1, c);
                    uint32_t no = apply_bit_on_caller(PNDD_AND, negated, l);
                    id = apply_bit_on_caller(PNDD_OR, yes, no);
                }
                caller_scratch = 0;
                result = own(id);
            } else {
                atomic_fetch_add(&G->runs, 1);
                result = own(RUN(apply_ite, c, h, l));
            }
        }
    }
    pthread_mutex_unlock(&admission);
    return result;
}
pndd_handle pndd_not(pndd_engine *e, pndd_handle a) {
    pthread_mutex_lock(&admission); pndd_handle h = PNDD_INVALID;
    if (begin(e)) {
        uint32_t x = resolve(a);
        if (!atomic_load(&G->failure)) h = apply_admitted(PNDD_DIFF, 1, x);
    }
    pthread_mutex_unlock(&admission); return h;
}
pndd_handle pndd_exist(pndd_engine *e, pndd_handle a, uint32_t field) {
    pthread_mutex_lock(&admission); pndd_handle h = PNDD_INVALID;
    PROFILE_START;
    if (begin(e)) {
        uint32_t x = resolve(a); if (field >= G->field_count) fail(3);
        if (!atomic_load(&G->failure)) {
            uint64_t cached;
            if (node_field(x) > field) h = own(x);
            else if (pndd_cache_get(0x10000 + field, x, 0, &cached)) h = own((uint32_t)cached);
            else if (G->caller_bit_ops) {
                caller_scratch = 1;
                uint32_t result = project_bit(x, field, NULL, NULL);
                if (result != INVALID_ID) pndd_cache_put(0x10000 + field, x, 0, result);
                caller_scratch = 0;
                h = own(result);
            } else {
                atomic_fetch_add(&G->runs, 1);
                if (G->single_bit_fields && (!G->config.ndd_parallel || G->config.task_threshold > 2)) {
                    uint32_t result = RUN(exist_bit, x, field);
                    if (result != INVALID_ID) pndd_cache_put(0x10000 + field, x, 0, result);
                    h = own(result);
                } else h = own(RUN(exist_rec, x, field, 0));
            }
        }
    }
    PROFILE_END(6); pthread_mutex_unlock(&admission); return h;
}
pndd_handle pndd_retain(pndd_engine *e, pndd_handle a) {
    pthread_mutex_lock(&admission); pndd_handle h = begin(e) ? own(resolve(a)) : PNDD_INVALID; pthread_mutex_unlock(&admission); return h;
}
int pndd_release(pndd_engine *e, pndd_handle a) {
    pthread_mutex_lock(&admission); int result = 0;
    if (e && e == G) { reset_failure(); uint32_t id = resolve(a); if (id != INVALID_ID) { --node(id)->refs; result = 1; } }
    pthread_mutex_unlock(&admission); return result;
}
double pndd_satcount(pndd_engine *e, pndd_handle a) {
    pthread_mutex_lock(&admission); double result = NAN;
    PROFILE_START;
    if (begin(e)) result = satcount_internal(resolve(a));
    PROFILE_END(1); pthread_mutex_unlock(&admission); return result;
}
/* Admission excludes GC and other traversals. Bit zero belongs to the collector. */
static size_t visit_nodes(uint32_t id, int clear) {
    Node *n = node(id);
    int visited = (n->mark & 2) != 0;
    if (visited != clear) return 0;
    n->mark ^= 2;
    size_t count = 1;
    for (size_t i = 0; i < n->count; ++i) count += visit_nodes(n->edges[i].target, clear);
    return count;
}
size_t pndd_nodecount(pndd_engine *e, pndd_handle h) {
    pthread_mutex_lock(&admission);
    size_t count = SIZE_MAX;
    if (e && e == G) {
        reset_failure();
        uint32_t id = resolve(h);
        if (id != INVALID_ID) {
            count = visit_nodes(id, 0);
            visit_nodes(id, 1);
        }
    } else open_error = "Closed or foreign engine";
    pthread_mutex_unlock(&admission);
    return count;
}
int pndd_evaluate(pndd_engine *e, pndd_handle a, const uint64_t *values, size_t count) {
    pthread_mutex_lock(&admission); int result = -1;
    if (begin(e)) {
        uint32_t id = resolve(a);
        if (!values || count != G->field_count) fail(3);
        if (!atomic_load(&G->failure)) for (size_t i = 0; i < count; ++i)
            if (G->fields[i].spec.width < 64 && values[i] >= (UINT64_C(1) << G->fields[i].spec.width)) fail(3);
        if (!atomic_load(&G->failure)) {
            while (id >= 2) {
                Node *n = node(id); id = 0;
                for (size_t i = 0; i < n->count; ++i) if (label_matches(n->field, n->edges[i].label, values[n->field])) { id = n->edges[i].target; break; }
            }
            result = (int)id;
        }
    }
    pthread_mutex_unlock(&admission); return result;
}
VOID_TASK_DECL_7(batch_rec, uint32_t, const uint32_t *, const uint32_t *, uint32_t *, size_t, uint32_t, int);
VOID_TASK_IMPL_7(batch_rec, uint32_t, op, const uint32_t *, a, const uint32_t *, b, uint32_t *, out, size_t, count, uint32_t, depth, int, coarse) {
    if (G->config.batch_parallel && G->config.workers > 1 && count > G->config.chunk_size && depth < G->config.spawn_depth) {
        size_t half = count / 2; atomic_fetch_add(&G->tasks, 1);
        SPAWN(batch_rec, op, a, b, out, half, depth + 1, coarse);
        CALL(batch_rec, op, a + half, b + half, out + half, count - half, depth + 1, coarse);
        SYNC(batch_rec);
    } else {
        for (size_t i = 0; i < count; ++i) out[i] = CALL(apply_rec, op, a[i], b[i], 0);
        coarse_leaf_done(coarse);
    }
}
VOID_TASK_DECL_5(batch_top, uint32_t, const pndd_handle *, const pndd_handle *, size_t, pndd_handle *);
typedef struct { uint32_t arrive, outer, inner, result; } PriorityJob;
VOID_TASK_DECL_5(priority_jobs, PriorityJob *, size_t, uint32_t, uint32_t, uint32_t);
VOID_TASK_IMPL_5(priority_jobs, PriorityJob *, jobs, size_t, count, uint32_t, budget, uint32_t, ecmp, uint32_t, depth) {
    (void)budget;
    if (G->config.batch_parallel && G->config.workers > 1 && count > G->config.chunk_size && depth < G->config.spawn_depth && inner_parallel_available()) {
        size_t half = count / 2; atomic_fetch_add(&G->tasks, 1);
        SPAWN(priority_jobs, jobs, half, budget, ecmp, depth + 1);
        CALL(priority_jobs, jobs + half, count - half, budget, ecmp, depth + 1);
        SYNC(priority_jobs);
    } else for (size_t i = 0; i < count; ++i) {
        uint32_t value = CALL(apply_rec, PNDD_AND, (ecmp & PNDD_PRIORITY_INTERSECT_FIRST) ? budget : jobs[i].outer, jobs[i].arrive, 0);
        if (ecmp & PNDD_PRIORITY_INTERSECT_FIRST) value = CALL(apply_rec, PNDD_DIFF, value, jobs[i].outer, 0);
        if (!(ecmp & PNDD_PRIORITY_MULTIPATH)) value = CALL(apply_rec, PNDD_DIFF, value, jobs[i].inner, 0);
        jobs[i].result = value;
    }
}
typedef struct {
    uint32_t budget;
    const pndd_handle *input;
    const uint32_t *ends;
    size_t count, groups, start;
    int ecmp;
    pndd_handle *out;
} PriorityRequest;
typedef struct {
    uint32_t budget;
    PriorityJob *jobs;
    const uint32_t *ends;
    size_t count, groups, start;
    int flags;
} PriorityWork;
VOID_TASK_DECL_1(priority_compute, PriorityWork *);
VOID_TASK_IMPL_1(priority_compute, PriorityWork *, work) {
#ifdef PNDD_PAR_PROFILE
    uint64_t profile_start = now_ns();
#endif
    uint32_t outer = 0; size_t i = 0;
    for (size_t group = 0; group < work->groups && !atomic_load(&G->failure); ++group) {
        uint32_t inner = 0;
        uint32_t available = work->flags & PNDD_PRIORITY_INTERSECT_FIRST ? outer : CALL(apply_rec, PNDD_DIFF, work->budget, outer, 0);
        for (; i < work->ends[group]; ++i) {
            work->jobs[i].outer = available; work->jobs[i].inner = inner;
            if (group + 1 < work->groups || (!(work->flags & PNDD_PRIORITY_MULTIPATH) && i + 1 < work->ends[group]))
                inner = CALL(apply_rec, PNDD_OR, inner, work->jobs[i].arrive, 0);
        }
        if (group + 1 < work->groups) outer = CALL(apply_rec, PNDD_OR, outer, inner, 0);
    }
    if (!atomic_load(&G->failure)) CALL(priority_jobs, work->jobs + work->start, work->count - work->start, work->budget, work->flags, 0);
#ifdef PNDD_PAR_PROFILE
    uint64_t elapsed = now_ns() - profile_start;
    ParallelProfile *p = &worker_stats()->parallel_profile;
    ++p->lists; p->list_ns += elapsed;
    if (elapsed > p->list_max_ns) p->list_max_ns = elapsed;
#endif
}
VOID_TASK_DECL_1(priority_top, PriorityRequest *);
VOID_TASK_IMPL_1(priority_top, PriorityRequest *, request) {
    if (!collect_deferred()) return;
    PriorityJob *jobs = allocate(request->count * sizeof(PriorityJob));
    if (!jobs) return;
    for (size_t i = 0; i < request->count; ++i) jobs[i].arrive = resolve(request->input[i]);
    PriorityWork work = {request->budget, jobs, request->ends, request->count, request->groups, request->start, request->ecmp};
    CALL(priority_compute, &work);
    size_t owned = 0;
    if (!atomic_load(&G->failure)) for (; owned < request->count - request->start; ++owned) {
        request->out[owned] = own(jobs[request->start + owned].result);
        if (request->out[owned] == PNDD_INVALID) break;
    }
    if (atomic_load(&G->failure)) for (size_t j = 0; j < owned; ++j) {
        --node(jobs[request->start + j].result)->refs; request->out[j] = PNDD_INVALID;
    }
    deallocate(jobs);
}
int pndd_priority_select(pndd_engine *e, pndd_handle budget, const pndd_handle *input,
                         size_t count, const uint32_t *ends, size_t groups,
                         size_t start, int ecmp, pndd_handle *out) {
    pthread_mutex_lock(&admission); int ok = 0;
    if (begin_deferred(e, 1)) {
        uint32_t b = resolve(budget);
        if (start > count || count > UINT32_MAX || count > SIZE_MAX / sizeof(PriorityJob) ||
            (count && (!input || !ends || !groups)) || (groups && !ends) || (count > start && !out) ||
            (ecmp & ~(PNDD_PRIORITY_MULTIPATH | PNDD_PRIORITY_INTERSECT_FIRST))) fail(3);
        size_t previous = 0;
        if (!atomic_load(&G->failure)) for (size_t i = 0; i < groups; ++i) {
            if (ends[i] <= previous || ends[i] > count) { fail(3); break; }
            previous = ends[i];
        }
        if (previous != count) fail(3);
        if (!atomic_load(&G->failure)) {
            PriorityRequest request = {b, input, ends, count, groups, start, ecmp, out};
            atomic_fetch_add(&G->runs, 1); RUN(priority_top, &request);
            ok = !atomic_load(&G->failure);
        }
    }
    pthread_mutex_unlock(&admission); return ok;
}
VOID_TASK_DECL_4(priority_lists, PriorityWork *, size_t, uint32_t, int);
VOID_TASK_IMPL_4(priority_lists, PriorityWork *, work, size_t, count, uint32_t, depth, int, coarse) {
    if (atomic_load(&G->failure)) return;
    if (G->config.batch_parallel && G->config.workers > 1 && count > G->config.chunk_size && depth < G->config.spawn_depth) {
        size_t half = count / 2; atomic_fetch_add(&G->tasks, 1);
        SPAWN(priority_lists, work, half, depth + 1, coarse);
        CALL(priority_lists, work + half, count - half, depth + 1, coarse);
        SYNC(priority_lists);
    } else {
        for (size_t i = 0; i < count && !atomic_load(&G->failure); ++i) CALL(priority_compute, work + i);
        coarse_leaf_done(coarse);
    }
}
VOID_TASK_DECL_3(priority_batch_top, const pndd_priority_request *, size_t, size_t);
VOID_TASK_IMPL_3(priority_batch_top, const pndd_priority_request *, requests, size_t, count, size_t, inputs) {
    if (!collect_deferred()) return;
    PriorityWork *work = allocate(count * sizeof(PriorityWork));
    PriorityJob *jobs = allocate(inputs * sizeof(PriorityJob));
    if (!work || !jobs) { deallocate(work); deallocate(jobs); return; }
    size_t offset = 0;
    for (size_t i = 0; i < count; ++i) {
        const pndd_priority_request *r = requests + i;
        work[i] = (PriorityWork){resolve(r->budget), jobs + offset, r->ends, r->count, r->groups, r->start, r->flags};
        for (size_t j = 0; j < r->count; ++j) work[i].jobs[j].arrive = resolve(r->input[j]);
        offset += r->count;
    }
    int coarse = coarse_batch_begin(count);
    if (!atomic_load(&G->failure)) CALL(priority_lists, work, count, 0, coarse);
    coarse_batch_end(coarse);
    /* Refcounts belong to admission, never to concurrent list tasks. */
    size_t completed = 0, in_current = 0;
    if (!atomic_load(&G->failure)) for (; completed < count; ++completed) {
        const pndd_priority_request *r = requests + completed;
        for (in_current = 0; in_current < r->count - r->start; ++in_current) {
            r->out[in_current] = own(work[completed].jobs[r->start + in_current].result);
            if (r->out[in_current] == PNDD_INVALID) break;
        }
        if (atomic_load(&G->failure)) break;
    }
    if (atomic_load(&G->failure)) for (size_t i = 0; i <= completed && i < count; ++i) {
        size_t owned = i < completed ? requests[i].count - requests[i].start : in_current;
        for (size_t j = 0; j < owned; ++j) {
            --node(work[i].jobs[requests[i].start + j].result)->refs;
            requests[i].out[j] = PNDD_INVALID;
        }
    }
    deallocate(jobs); deallocate(work);
}
int pndd_priority_batch(pndd_engine *e, const pndd_priority_request *requests, size_t count) {
    pthread_mutex_lock(&admission); int ok = 0; size_t inputs = 0;
    if (begin_deferred(e, 1)) {
        if ((count && !requests) || count > SIZE_MAX / sizeof(PriorityWork)) fail(3);
        for (size_t i = 0; i < count && !atomic_load(&G->failure); ++i) {
            const pndd_priority_request *r = requests + i;
            if (r->start > r->count || r->count > UINT32_MAX || r->count > SIZE_MAX / sizeof(PriorityJob) - inputs ||
                (r->count && (!r->input || !r->ends || !r->groups)) || (r->groups && !r->ends) ||
                (r->count > r->start && !r->out) || (r->flags & ~(PNDD_PRIORITY_MULTIPATH | PNDD_PRIORITY_INTERSECT_FIRST))) { fail(3); break; }
            resolve(r->budget); size_t previous = 0;
            for (size_t j = 0; j < r->groups; ++j) {
                if (r->ends[j] <= previous || r->ends[j] > r->count) { fail(3); break; }
                previous = r->ends[j];
            }
            if (previous != r->count) fail(3);
            for (size_t j = 0; j < r->count && !atomic_load(&G->failure); ++j) resolve(r->input[j]);
            inputs += r->count;
        }
        if (!atomic_load(&G->failure)) {
            atomic_fetch_add(&G->runs, 1); RUN(priority_batch_top, requests, count, inputs);
            ok = !atomic_load(&G->failure);
        }
    }
    pthread_mutex_unlock(&admission); return ok;
}
VOID_TASK_IMPL_5(batch_top, uint32_t, op, const pndd_handle *, a, const pndd_handle *, b, size_t, count, pndd_handle *, out) {
    if (!collect_deferred()) return;
    uint32_t *ids = allocate(count * 3 * sizeof(uint32_t));
    if (!ids) return;
    for (size_t i = 0; i < count; ++i) { ids[i] = resolve(a[i]); ids[count + i] = resolve(b[i]); }
    int coarse = coarse_batch_begin(count);
    if (!atomic_load(&G->failure)) CALL(batch_rec, op, ids, ids + count, ids + 2 * count, count, 0, coarse);
    coarse_batch_end(coarse);
    size_t owned = 0;
    if (!atomic_load(&G->failure)) for (; owned < count; ++owned) {
        out[owned] = own(ids[2 * count + owned]);
        if (out[owned] == PNDD_INVALID) break;
    }
    if (atomic_load(&G->failure)) for (size_t i = 0; i < owned; ++i) {
        --node(ids[2 * count + i])->refs; out[i] = PNDD_INVALID;
    }
    deallocate(ids);
}
int pndd_apply_batch(pndd_engine *e, pndd_op op, const pndd_handle *a, const pndd_handle *b, size_t count, pndd_handle *out) {
    pthread_mutex_lock(&admission); int success = 0;
    if (begin_deferred(e, 1)) {
        if (op < PNDD_AND || op > PNDD_NOR || (count && (!a || !b || !out)) || count > SIZE_MAX / (3 * sizeof(uint32_t))) fail(3);
        if (!atomic_load(&G->failure)) {
            atomic_fetch_add(&G->runs, 1); RUN(batch_top, op, a, b, count, out);
            success = !atomic_load(&G->failure);
        }
    }
    pthread_mutex_unlock(&admission); return success;
}
TASK_DECL_4(uint32_t, reduction, uint32_t, const uint32_t *, size_t, int);
TASK_IMPL_4(uint32_t, reduction, uint32_t, op, const uint32_t *, values, size_t, count, int, tree) {
    if (tree) return CALL(reduce_rec, op, values, count, 0, __lace_worker->worker);
    uint32_t result = op == PNDD_AND ? 1 : 0;
    for (size_t i = 0; i < count; ++i) result = CALL(apply_rec, op, result, values[i], 0);
    return result;
}
TASK_DECL_4(uint32_t, reduce_top, uint32_t, const pndd_handle *, size_t, int);
TASK_IMPL_4(uint32_t, reduce_top, uint32_t, op, const pndd_handle *, values, size_t, count, int, tree) {
    if (!collect_deferred()) return INVALID_ID;
    uint32_t *ids = allocate(count * sizeof(uint32_t));
    if (!ids) return INVALID_ID;
    for (size_t i = 0; i < count; ++i) ids[i] = resolve(values[i]);
    uint32_t result = atomic_load(&G->failure) ? INVALID_ID : CALL(reduction, op, ids, count, tree);
    deallocate(ids); return result;
}
pndd_handle pndd_reduce(pndd_engine *e, pndd_op op, const pndd_handle *values, size_t count, int tree) {
    pthread_mutex_lock(&admission); pndd_handle result = PNDD_INVALID;
    if (begin_deferred(e, 1)) {
        if ((op != PNDD_AND && op != PNDD_OR) || (count && !values) || count > SIZE_MAX / sizeof(uint32_t)) fail(3);
        if (!atomic_load(&G->failure)) { atomic_fetch_add(&G->runs, 1); result = own(RUN(reduce_top, op, values, count, tree)); }
    }
    pthread_mutex_unlock(&admission); return result;
}
int pndd_collect(pndd_engine *e) {
    pthread_mutex_lock(&admission); int result = 0;
    if (e && e == G) { reset_failure(); result = collect_internal(); }
    pthread_mutex_unlock(&admission); return result;
}
pndd_stats pndd_get_stats(pndd_engine *e) {
    pthread_mutex_lock(&admission); pndd_stats s = {0};
    if (e && e == G) s = (pndd_stats){atomic_load(&G->nodes_live), atomic_load(&G->nodes_created), atomic_load(&G->labels_live), atomic_load(&G->labels_created), atomic_load(&G->tasks), atomic_load(&G->stolen), atomic_load(&G->hits), atomic_load(&G->misses), atomic_load(&G->collections), atomic_load(&G->runs), atomic_load(&G->merge_ns), atomic_load(&G->bytes), atomic_load(&G->peak), atomic_load(&G->label_collections), G->build_ns, G->reduce_ns, G->count_ns};
    if (e && e == G) for (unsigned i = 0; i < G->config.workers; ++i) {
        WorkerStats *w = &G->worker_stats[i];
        s.merge_ns += w->merge_ns;
        s.cache_hits += w->hits; s.cache_misses += w->misses;
        s.nodes_live += w->nodes_live; s.nodes_created += w->nodes_created;
        s.labels_live += w->labels_live; s.labels_created += w->labels_created;
    }
    if (e && e == G && G->sylvan) {
        size_t filled = 0, total = 0; sylvan_table_usage(&filled, &total);
        s.labels_live += filled;
    }
    pthread_mutex_unlock(&admission); return s;
}
/* Benchmark construction matches NDDSolution.java: row ORs, four independent
 * implication folds per cell, then c&d, b&c, a&b and fixed row/cell left-fold. */
VOID_TASK_DECL_2(snapshot_task, uint32_t, pndd_handle *);
VOID_TASK_IMPL_2(snapshot_task, uint32_t, id, pndd_handle *, out) {
    Node *n = node(id);
    for (size_t i = 0; i < n->count && !atomic_load(&G->failure); ++i) {
        out[i * 2] = own(n->edges[i].target);
        Edge edge = {n->edges[i].label, 1};
        out[i * 2 + 1] = own(make_node(n->field, &edge, 1));
    }
}
int pndd_snapshot(pndd_engine *e, pndd_handle handle, uint32_t *field,
                  size_t *count, pndd_handle **pairs) {
    pthread_mutex_lock(&admission); int ok = 0; *count = 0; *pairs = NULL;
    PROFILE_START;
    if (begin(e)) {
        uint32_t id = resolve(handle);
        if (id != INVALID_ID) {
            Node *n = node(id); *field = n->field; size_t size = n->count;
            pndd_handle *out = malloc(size ? size * 2 * sizeof(*out) : 1);
            if (!out) fail(1);
            else {
                for (size_t i = 0; i < size * 2; ++i) out[i] = PNDD_INVALID;
                if (size) { atomic_fetch_add(&G->runs, 1); RUN(snapshot_task, id, out); }
                if (atomic_load(&G->failure)) {
                    for (size_t i = 0; i < size * 2; ++i)
                        if (out[i] != PNDD_INVALID) --node((uint32_t)out[i])->refs;
                    free(out);
                } else { *count = size; *pairs = out; ok = 1; }
            }
        }
    }
    PROFILE_END(2); pthread_mutex_unlock(&admission); return ok;
}
int pndd_reachable(pndd_engine *e, const pndd_handle *roots, size_t root_count,
                   const pndd_handle *candidates, size_t count, unsigned char *mask) {
    pthread_mutex_lock(&admission); int ok = 0;
    PROFILE_START;
    if (begin(e)) {
        for (size_t i = 0; i < root_count; ++i) {
            uint32_t id = resolve(roots[i]); if (id != INVALID_ID) mark_node(id);
        }
        for (size_t i = 0; i < count; ++i) {
            uint32_t id = resolve(candidates[i]);
            mask[i] = id != INVALID_ID && (id < 2 || node(id)->mark);
        }
        for (size_t i = 0; i < root_count; ++i) {
            uint32_t id = resolve(roots[i]); if (id != INVALID_ID) clear_marked_nodes(id);
        }
        ok = !atomic_load(&G->failure);
    }
    PROFILE_END(3); pthread_mutex_unlock(&admission); return ok;
}
static uint64_t condition_label(uint32_t id, uint32_t field) {
    if (id < 2) return id ? G->fields[field].universe : 0;
    Node *n = node(id);
    if (n->field != field || n->count != 1 || n->edges[0].target != 1) { fail(3); return 0; }
    return n->edges[0].label;
}
static int minimum_label_cost(uint32_t field, uint64_t value, int costly) {
    const int infinity = INT_MAX / 4;
    if (!value) return infinity;
    if (value == truth(field)) return 0;
    pndd_backend mode = G->fields[field].spec.backend;
    if (mode == PNDD_BITSET) {
        Label *l = label(value); int best = infinity;
        unsigned mask = (1u << G->fields[field].spec.width) - 1;
        for (unsigned a = 0; a < (1u << G->widths[mode]); ++a) {
            if ((a < 64 ? l->low >> a : l->high >> (a - 64)) & 1) {
                int cost = __builtin_popcount(costly ? (a & mask) : ((~a) & mask));
                if (cost < best) best = cost;
            }
        }
        return best;
    }
    uint32_t key = 0x20000 + mode * 2 + !!costly; uint64_t cached;
    if (pndd_cache_get(key, value, 0, &cached)) return (int)cached;
    uint32_t var = label_var(field, value);
    int low = minimum_label_cost(field, branch(field, value, var, 0), costly);
    int high = minimum_label_cost(field, branch(field, value, var, 1), costly);
    if (low < infinity && !costly) ++low;
    if (high < infinity && costly) ++high;
    int result = low < high ? low : high;
    pndd_cache_put(key, value, 0, (uint64_t)result); return result;
}
int pndd_min_label_cost(pndd_engine *e, pndd_handle handle, uint32_t field, int costly) {
    pthread_mutex_lock(&admission); int result = -1;
    PROFILE_START;
    if (begin(e)) {
        uint32_t id = resolve(handle);
        if (field >= G->field_count || (G->fields[field].spec.backend == PNDD_ZDD && !costly)) fail(3);
        if (!atomic_load(&G->failure)) result = minimum_label_cost(field, condition_label(id, field), costly);
        if (atomic_load(&G->failure)) result = -1;
    }
    PROFILE_END(5); pthread_mutex_unlock(&admission); return result;
}
typedef struct {
    signed char *bits, *data; size_t count, capacity, limit; uint32_t field, width;
} Cubes;
static void emit_cube(Cubes *c) {
    if (c->count >= c->limit) { fail(3); return; }
    if (c->count == c->capacity) {
        size_t capacity = c->capacity ? c->capacity * 2 : 16;
        if (capacity > c->limit) capacity = c->limit;
        signed char *data = realloc(c->data, capacity * c->width);
        if (!data) { fail(1); return; }
        c->data = data; c->capacity = capacity;
    }
    memcpy(c->data + c->count++ * c->width, c->bits, c->width);
}
static void enumerate_cubes(Cubes *c, uint64_t value) {
    if (!value || atomic_load(&G->failure)) return;
    if (value == truth(c->field)) { emit_cube(c); return; }
    uint32_t var = label_var(c->field, value);
    uint32_t bit = reversed(c->field) ? c->width - 1 - var : var - G->fields[c->field].start;
    if (bit >= c->width) { fail(3); return; }
    for (int high = 0; high <= 1; ++high) {
        c->bits[bit] = (signed char)high;
        enumerate_cubes(c, branch(c->field, value, var, high));
    }
    c->bits[bit] = G->fields[c->field].spec.backend == PNDD_ZDD ? 0 : -1;
}
int pndd_label_cubes(pndd_engine *e, pndd_handle handle, uint32_t field,
                     size_t limit, size_t *count, signed char **cubes) {
    pthread_mutex_lock(&admission); int ok = 0; *count = 0; *cubes = NULL;
    if (begin(e)) {
        uint32_t id = resolve(handle);
        if (field >= G->field_count || !limit || limit > 65536) fail(3);
        if (!atomic_load(&G->failure)) {
            uint64_t value = condition_label(id, field);
            Cubes c = {0}; c.field = field; c.width = G->fields[field].spec.width; c.limit = limit;
            c.bits = malloc(c.width);
            if (!c.bits) fail(1);
            else {
                memset(c.bits, G->fields[field].spec.backend == PNDD_ZDD ? 0 : -1, c.width);
                if (id == 1) { memset(c.bits, -1, c.width); emit_cube(&c); }
                else if (G->fields[field].spec.backend == PNDD_BITSET) {
                    Label *l = value ? label(value) : NULL;
                    for (unsigned a = 0; l && a < (1u << c.width); ++a) {
                        if ((a < 64 ? l->low >> a : l->high >> (a - 64)) & 1) {
                            for (unsigned bit = 0; bit < c.width; ++bit) c.bits[bit] = (a >> (c.width - bit - 1)) & 1;
                            emit_cube(&c);
                        }
                    }
                } else enumerate_cubes(&c, value);
                free(c.bits);
            }
            if (atomic_load(&G->failure)) free(c.data);
            else { *count = c.count; *cubes = c.data; ok = 1; }
        }
    }
    pthread_mutex_unlock(&admission); return ok;
}

static uint64_t rotate(uint64_t value, unsigned n) { return (value << n) | (value >> (64 - n)); }
static uint64_t fingerprint_label(uint32_t field, uint64_t value) {
    /* ZDD implementations may order variables in opposite directions. A
       weighted family sum is independent of that order: empty family = 0,
       singleton empty set = 1, F(node) = F(low) + weight(var)*F(high).
       This remains a 64-bit diagnostic digest, not an equality proof. */
    if (G->fields[field].spec.backend == PNDD_ZDD) {
        if (value <= 1) return value;
        uint64_t result;
        if (pndd_cache_get(0x30000 + PNDD_ZDD, value, 0, &result)) return result;
        uint32_t var = label_var(field, value);
        uint64_t low = fingerprint_label(field, branch(field, value, var, 0));
        uint64_t high = fingerprint_label(field, branch(field, value, var, 1));
        result = low + (mix(var ^ UINT64_C(0xabcdef1234567890)) | 1) * high;
        pndd_cache_put(0x30000 + PNDD_ZDD, value, 0, result); return result;
    }
    if (!value) return mix(0xf00);
    if (value == truth(field)) return mix(0xf01);
    uint32_t key = 0x30000 + G->fields[field].spec.backend; uint64_t result;
    if (pndd_cache_get(key, value, 0, &result)) return result;
    uint32_t var = label_var(field, value);
    if (var == UINT32_MAX) { fail(3); return 0; }
    uint64_t low = fingerprint_label(field, branch(field, value, var, 0));
    uint64_t high = fingerprint_label(field, branch(field, value, var, 1));
    result = mix(var ^ rotate(low, 13) ^ rotate(high, 37) ^ UINT64_C(0xabcdef1234567890));
    pndd_cache_put(key, value, 0, result); return result;
}
static uint64_t fingerprint_node(uint32_t id) {
    if (id < 2) return mix(0xf00 + id);
    uint64_t result;
    if (pndd_cache_get(0x40000, id, 0, &result)) return result;
    Node *n = node(id); uint64_t sum = 0;
    for (size_t i = 0; i < n->count; ++i) {
        uint64_t l = fingerprint_label(n->field, n->edges[i].label);
        uint64_t t = fingerprint_node(n->edges[i].target);
        sum += mix(l ^ rotate(t, 7));
    }
    result = mix(sum ^ ((uint64_t)n->field << 32) ^ n->count);
    pndd_cache_put(0x40000, id, 0, result); return result;
}
int pndd_fingerprint(pndd_engine *e, pndd_handle handle, uint64_t *digest) {
    pthread_mutex_lock(&admission); int ok = 0;
    if (begin(e)) {
        uint32_t id = resolve(handle);
        if (!atomic_load(&G->failure)) { *digest = fingerprint_node(id); ok = !atomic_load(&G->failure); }
    }
    pthread_mutex_unlock(&admission); return ok;
}

static uint32_t queen_lit(uint32_t field, uint32_t bit, int positive) { return G->fields[field].literals[bit * 2 + !!positive]; }
TASK_DECL_3(uint32_t, queen_cell, uint32_t, uint32_t, uint32_t);
TASK_IMPL_3(uint32_t, queen_cell, uint32_t, row, uint32_t, col, uint32_t, n) {
    uint32_t a = 1, b = 1, c = 1, d = 1, source = queen_lit(row, col, 1);
    for (uint32_t j = 0; j < n; ++j) if (j != col)
        a = CALL(apply_rec, PNDD_AND, a, CALL(apply_rec, PNDD_IMP, source, queen_lit(row, j, 0), 0), 0);
    for (uint32_t i = 0; i < n; ++i) if (i != row)
        b = CALL(apply_rec, PNDD_AND, b, CALL(apply_rec, PNDD_IMP, source, queen_lit(i, col, 0), 0), 0);
    for (uint32_t i = 0; i < n; ++i) {
        int j = (int)i - (int)row + (int)col;
        if (i != row && j >= 0 && j < (int)n)
            c = CALL(apply_rec, PNDD_AND, c, CALL(apply_rec, PNDD_IMP, source, queen_lit(i, (uint32_t)j, 0), 0), 0);
    }
    for (uint32_t i = 0; i < n; ++i) {
        int j = (int)row + (int)col - (int)i;
        if (i != row && j >= 0 && j < (int)n)
            d = CALL(apply_rec, PNDD_AND, d, CALL(apply_rec, PNDD_IMP, source, queen_lit(i, (uint32_t)j, 0), 0), 0);
    }
    c = CALL(apply_rec, PNDD_AND, c, d, 0);
    b = CALL(apply_rec, PNDD_AND, b, c, 0);
    return CALL(apply_rec, PNDD_AND, a, b, 0);
}
TASK_DECL_3(double, queen_solve, uint32_t, int, int);
TASK_IMPL_3(double, queen_solve, uint32_t, n, int, compact, int, tree) {
    uint64_t build_start = now_ns();
    size_t capacity = compact ? n + n * (n - 1) / 2 : n + n * n;
    uint32_t *constraints = allocate(capacity * sizeof(uint32_t));
    if (!constraints) return NAN;
    size_t count = 0;
    if (!compact) {
        for (uint32_t i = 0; i < n; ++i) {
            uint32_t row = 0;
            for (uint32_t j = 0; j < n; ++j) row = CALL(apply_rec, PNDD_OR, row, queen_lit(i, j, 1), 0);
            if (row == INVALID_ID) break;
            constraints[count++] = row; ++node(row)->refs;
        }
        for (uint32_t i = 0; i < n && !atomic_load(&G->failure); ++i) for (uint32_t j = 0; j < n && !atomic_load(&G->failure); ++j) {
            uint32_t c = CALL(queen_cell, i, j, n);
            if (c == INVALID_ID) break;
            constraints[count++] = c; ++node(c)->refs;
        }
    } else {
        for (uint32_t i = 0; i < n && !atomic_load(&G->failure); ++i) {
            uint32_t allowed = 0;
            for (uint32_t v = 0; v < n; ++v) allowed = CALL(apply_rec, PNDD_OR, allowed, CALL(construct, i, 0, v, 1), 0);
            if (allowed == INVALID_ID) break;
            constraints[count++] = allowed; ++node(allowed)->refs;
        }
        for (uint32_t i = 0; i < n && !atomic_load(&G->failure); ++i) for (uint32_t j = i + 1; j < n && !atomic_load(&G->failure); ++j) {
            uint32_t forbidden = 0;
            for (uint32_t a = 0; a < n; ++a) for (uint32_t b = 0; b < n; ++b) {
                if (a != b && abs((int)a - (int)b) != (int)(j - i)) continue;
                uint32_t x = CALL(construct, i, 0, a, 1), y = CALL(construct, j, 0, b, 1);
                forbidden = CALL(apply_rec, PNDD_OR, forbidden, CALL(apply_rec, PNDD_AND, x, y, 0), 0);
            }
            uint32_t valid = CALL(apply_rec, PNDD_DIFF, 1, forbidden, 0);
            if (valid == INVALID_ID) break;
            constraints[count++] = valid; ++node(valid)->refs;
        }
    }
    G->build_ns = now_ns() - build_start;
    uint64_t reduce_start = now_ns();
    uint32_t result = atomic_load(&G->failure) ? INVALID_ID : CALL(reduction, PNDD_AND, constraints, count, tree);
    G->reduce_ns = now_ns() - reduce_start;
    uint64_t count_start = now_ns();
    double solutions = atomic_load(&G->failure) ? NAN : satcount_internal(result);
    G->count_ns = now_ns() - count_start;
    for (size_t i = 0; i < count; ++i) --node(constraints[i])->refs;
    deallocate(constraints); return solutions;
}
double pndd_nqueens(pndd_engine *e, uint32_t n, int compact, int tree) {
    pthread_mutex_lock(&admission); double result = NAN;
    if (begin(e)) {
        if (!n || n != G->field_count) fail(3);
        uint32_t width = 1; if (compact) while ((UINT64_C(1) << width) < n) ++width; else width = n;
        for (size_t i = 0; i < G->field_count; ++i) if (G->fields[i].spec.width != width) fail(3);
        if (!atomic_load(&G->failure)) { atomic_fetch_add(&G->runs, 1); result = RUN(queen_solve, n, compact, tree); }
    }
    pthread_mutex_unlock(&admission); return result;
}
