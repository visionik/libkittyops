#include "kops_internal.h"

#include <stdio.h>
#ifndef _WIN32
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#define KOPS_SHM_MIN_CLASS ((size_t)64u * 1024u)
#define KOPS_SHM_MAX_CLASSES 8
#define KOPS_SHM_READY_PER_CLASS 6

#ifndef _WIN32

typedef struct kops_shm_bucket {
    size_t size_class;
    uint64_t last_used;
    int32_t count;
    kops_shm_region items[KOPS_SHM_READY_PER_CLASS];
} kops_shm_bucket;

struct kops_shm_pool {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t worker;
    bool worker_started;
    bool shutdown;
    uint64_t use_clock;
    uint32_t seq;
    int32_t pid;
    int32_t n_buckets;
    kops_shm_bucket buckets[KOPS_SHM_MAX_CLASSES];
};

static size_t kops_next_pow2_shm(size_t n)
{
    size_t c = KOPS_SHM_MIN_CLASS;
    if (n <= c) {
        return c;
    }
    while (c < n && c < ((size_t)1u << 30)) {
        c <<= 1;
    }
    return (c >= n) ? c : n;
}

static bool kops_shm_create_prefaulted(int32_t pid, uint32_t seq, size_t len, kops_shm_region *out)
{
    int fd;
    void *map;
    size_t off;

    memset(out, 0, sizeof(*out));
    out->fd = -1;
    snprintf(out->name, sizeof(out->name), "/kopsp-%d-%u", (int)pid, (unsigned)seq);
    fd = shm_open(out->name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) {
        return false;
    }
    if (ftruncate(fd, (off_t)len) != 0) {
        close(fd);
        shm_unlink(out->name);
        return false;
    }
    map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        shm_unlink(out->name);
        return false;
    }
    /* Pre-fault every 4 KB page off the render thread so hot-path memcpy hits zero minor faults. */
    for (off = 0; off < len; off += 4096u) {
        ((volatile uint8_t *)map)[off] = 0u;
    }
    out->data = (uint8_t *)map;
    out->len = len;
    out->fd = fd;
    return true;
}

static void *kops_shm_refill_thread(void *arg)
{
    kops_shm_pool *pool = (kops_shm_pool *)arg;
    pthread_mutex_lock(&pool->mu);
    for (;;) {
        int32_t target_idx = -1;
        size_t target_size = 0;
        uint32_t seq = 0;
        int32_t i;

        for (i = 0; i < pool->n_buckets; ++i) {
            if (pool->buckets[i].count < KOPS_SHM_READY_PER_CLASS) {
                target_idx = i;
                target_size = pool->buckets[i].size_class;
                break;
            }
        }
        if (pool->shutdown) {
            break;
        }
        if (target_idx < 0) {
            pthread_cond_wait(&pool->cv, &pool->mu);
            continue;
        }
        seq = ++pool->seq;
        pthread_mutex_unlock(&pool->mu);

        {
            kops_shm_region reg;
            const bool ok = kops_shm_create_prefaulted(pool->pid, seq, target_size, &reg);
            pthread_mutex_lock(&pool->mu);
            if (!ok) {
                /* Avoid tight spin on ENOMEM/sandbox failure; wait for next acquire wake. */
                if (!pool->shutdown) {
                    pthread_cond_wait(&pool->cv, &pool->mu);
                }
                continue;
            }
            if (pool->shutdown) {
                pthread_mutex_unlock(&pool->mu);
                kops_shm_region_abort(&reg);
                pthread_mutex_lock(&pool->mu);
                break;
            }
            /* Re-locate bucket in case LRU evicted it while unlocked */
            target_idx = -1;
            for (i = 0; i < pool->n_buckets; ++i) {
                if (pool->buckets[i].size_class == target_size) {
                    target_idx = i;
                    break;
                }
            }
            if (target_idx >= 0 && pool->buckets[target_idx].count < KOPS_SHM_READY_PER_CLASS) {
                kops_shm_bucket *b = &pool->buckets[target_idx];
                b->items[b->count++] = reg;
            } else {
                pthread_mutex_unlock(&pool->mu);
                kops_shm_region_abort(&reg);
                pthread_mutex_lock(&pool->mu);
            }
        }
    }
    pthread_mutex_unlock(&pool->mu);
    return NULL;
}

kops_shm_pool *kops_shm_pool_create(void)
{
    kops_shm_pool *pool = (kops_shm_pool *)calloc(1, sizeof(kops_shm_pool));
    if (!pool) {
        return NULL;
    }
    pool->pid = (int32_t)getpid();
    if (pthread_mutex_init(&pool->mu, NULL) != 0) {
        free(pool);
        return NULL;
    }
    if (pthread_cond_init(&pool->cv, NULL) != 0) {
        pthread_mutex_destroy(&pool->mu);
        free(pool);
        return NULL;
    }
    if (pthread_create(&pool->worker, NULL, kops_shm_refill_thread, pool) == 0) {
        pool->worker_started = true;
    }
    return pool;
}

void kops_shm_pool_destroy(kops_shm_pool *pool)
{
    int32_t i, j;
    if (!pool) {
        return;
    }
    if (pool->worker_started) {
        pthread_mutex_lock(&pool->mu);
        pool->shutdown = true;
        pthread_cond_broadcast(&pool->cv);
        pthread_mutex_unlock(&pool->mu);
        pthread_join(pool->worker, NULL);
    }
    for (i = 0; i < pool->n_buckets; ++i) {
        for (j = 0; j < pool->buckets[i].count; ++j) {
            kops_shm_region_abort(&pool->buckets[i].items[j]);
        }
    }
    pthread_cond_destroy(&pool->cv);
    pthread_mutex_destroy(&pool->mu);
    free(pool);
}

bool kops_shm_pool_acquire(kops_shm_pool *pool, size_t min_bytes, kops_shm_region *out)
{
    const size_t cls = kops_next_pow2_shm(min_bytes);
    int32_t idx = -1;
    int32_t i;
    uint32_t fallback_seq = 0;

    if (!pool || !out || min_bytes == 0) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->fd = -1;

    pthread_mutex_lock(&pool->mu);
    pool->use_clock++;
    for (i = 0; i < pool->n_buckets; ++i) {
        if (pool->buckets[i].size_class == cls) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        if (pool->n_buckets < KOPS_SHM_MAX_CLASSES) {
            idx = pool->n_buckets++;
            memset(&pool->buckets[idx], 0, sizeof(pool->buckets[idx]));
            pool->buckets[idx].size_class = cls;
        } else {
            /* Evict least-recently-used size class */
            int32_t lru = 0;
            int32_t j;
            for (i = 1; i < pool->n_buckets; ++i) {
                if (pool->buckets[i].last_used < pool->buckets[lru].last_used) {
                    lru = i;
                }
            }
            for (j = 0; j < pool->buckets[lru].count; ++j) {
                kops_shm_region_abort(&pool->buckets[lru].items[j]);
            }
            memset(&pool->buckets[lru], 0, sizeof(pool->buckets[lru]));
            pool->buckets[lru].size_class = cls;
            idx = lru;
        }
    }
    pool->buckets[idx].last_used = pool->use_clock;

    if (pool->buckets[idx].count > 0) {
        kops_shm_bucket *b = &pool->buckets[idx];
        *out = b->items[--b->count];
        pthread_cond_signal(&pool->cv);
        pthread_mutex_unlock(&pool->mu);
        return true;
    }

    fallback_seq = ++pool->seq;
    pthread_cond_signal(&pool->cv);
    pthread_mutex_unlock(&pool->mu);

    return kops_shm_create_prefaulted(pool->pid, fallback_seq, cls, out);
}

void kops_shm_region_detach(kops_shm_region *region)
{
    if (!region) {
        return;
    }
    if (region->data && region->len > 0) {
        munmap(region->data, region->len);
    }
    if (region->fd >= 0) {
        close(region->fd);
    }
    region->data = NULL;
    region->len = 0;
    region->fd = -1;
}

void kops_shm_region_abort(kops_shm_region *region)
{
    if (!region) {
        return;
    }
    kops_shm_region_detach(region);
    if (region->name[0]) {
        shm_unlink(region->name);
        region->name[0] = '\0';
    }
}

#else

struct kops_shm_pool {
    int dummy;
};

kops_shm_pool *kops_shm_pool_create(void) { return NULL; }
void kops_shm_pool_destroy(kops_shm_pool *pool) { (void)pool; }
bool kops_shm_pool_acquire(kops_shm_pool *pool, size_t min_bytes, kops_shm_region *out)
{
    (void)pool; (void)min_bytes; (void)out;
    return false;
}
void kops_shm_region_detach(kops_shm_region *region) { (void)region; }
void kops_shm_region_abort(kops_shm_region *region) { (void)region; }

#endif
