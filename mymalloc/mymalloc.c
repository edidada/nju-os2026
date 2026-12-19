#include <mymalloc.h>

#define PAGE 4096u
#define SHARDS 32u
#define CLASSES 9u
#define LARGE CLASSES
#define HASH_BUCKETS 4096u
#define HASH_SHARDS 64u
#define STATIC_DESCRIPTORS 4096u
#define EMERGENCY_DESCRIPTORS 32u
/* Page descriptors live in dedicated metadata pages; data pages carry only
 * user objects, so a 2048-byte class packs two objects per page and a
 * 4096-byte request maps exactly one data page. */
struct page {
    void *base;
    struct page *hash_next;
    struct page *next, *previous;
    union { void *free; size_t length; } data;
    uint32_t owner_class, used;
};
static unsigned page_owner(const struct page *p) { return p->owner_class >> 8; }
static unsigned page_class(const struct page *p) { return p->owner_class & 0xffu; }
static unsigned class_capacity(unsigned class_id) {
    return class_id == LARGE ? 0 : PAGE >> (class_id + 3u);
}
struct meta_page { struct meta_page *next; };
#define META_DESCRIPTORS ((PAGE - sizeof(struct meta_page)) / sizeof(struct page))
struct bucket { spinlock_t lock; struct page *available; };
static struct bucket buckets[SHARDS][CLASSES];
struct reserve { spinlock_t lock; void *page; };
static struct reserve reserves[SHARDS];
static struct page *hash_heads[HASH_BUCKETS];
static spinlock_t hash_locks[HASH_SHARDS];
static spinlock_t meta_lock;
static struct meta_page *meta_pages;
static struct page *meta_free;
static unsigned meta_active;
static struct page static_pages[STATIC_DESCRIPTORS];
static struct page *static_free;
static int static_ready;
static struct page emergency_pages[EMERGENCY_DESCRIPTORS];
static unsigned char emergency_used[EMERGENCY_DESCRIPTORS];
static uint32_t hash_index(const void *base) {
    uint64_t x = (uint64_t)(uintptr_t)base >> 12;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return (uint32_t)x & (HASH_BUCKETS - 1);
}
static void hash_insert(struct page *p) {
    uint32_t index = hash_index(p->base);
    spin_lock(&hash_locks[index & (HASH_SHARDS - 1)]);
    p->hash_next = hash_heads[index];
    hash_heads[index] = p;
    spin_unlock(&hash_locks[index & (HASH_SHARDS - 1)]);
}
/* Caller holds the hash shard lock protecting index. */
static void unlink_locked(struct page *p, uint32_t index) {
    struct page **link = &hash_heads[index];
    while (*link) {
        if (*link == p) {
            *link = p->hash_next;
            p->hash_next = 0;
            break;
        }
        link = &(*link)->hash_next;
    }
}
static struct page *meta_alloc(void) {
    spin_lock(&meta_lock);
    if (!static_ready) {
        for (size_t i = 0; i + 1 < STATIC_DESCRIPTORS; ++i)
            static_pages[i].hash_next = &static_pages[i + 1];
        static_pages[STATIC_DESCRIPTORS - 1].hash_next = 0;
        static_free = &static_pages[0];
        static_ready = 1;
    }
    if (static_free) {
        struct page *p = static_free;
        static_free = p->hash_next;
        spin_unlock(&meta_lock);
        return p;
    }
    if (meta_free) {
        struct page *p = meta_free;
        meta_free = p->hash_next;
        ++meta_active;
        spin_unlock(&meta_lock);
        return p;
    }
    spin_unlock(&meta_lock);
    struct meta_page *m = vmalloc(0, PAGE);
    if (!m) return 0;
    struct page *first = (struct page *)((char *)m + sizeof(struct meta_page));
    for (size_t i = 0; i + 1 < META_DESCRIPTORS; ++i) first[i].hash_next = &first[i + 1];
    first[META_DESCRIPTORS - 1].hash_next = 0;
    spin_lock(&meta_lock);
    m->next = meta_pages;
    meta_pages = m;
    first[META_DESCRIPTORS - 1].hash_next = meta_free;
    meta_free = first;
    struct page *p = meta_free;
    meta_free = p->hash_next;
    ++meta_active;
    spin_unlock(&meta_lock);
    return p;
}
static int is_emergency(const struct page *p) {
    uintptr_t address = (uintptr_t)p;
    return address >= (uintptr_t)&emergency_pages[0] &&
           address < (uintptr_t)&emergency_pages[EMERGENCY_DESCRIPTORS];
}
static int is_static(const struct page *p) {
    uintptr_t address = (uintptr_t)p;
    return address >= (uintptr_t)&static_pages[0] &&
           address < (uintptr_t)&static_pages[STATIC_DESCRIPTORS];
}
static struct page *emergency_alloc(void) {
    spin_lock(&meta_lock);
    for (unsigned i = 0; i < EMERGENCY_DESCRIPTORS; ++i) {
        if (!emergency_used[i]) {
            emergency_used[i] = 1;
            spin_unlock(&meta_lock);
            return &emergency_pages[i];
        }
    }
    spin_unlock(&meta_lock);
    return 0;
}
static void meta_release(struct page *p) {
    if (is_emergency(p)) {
        spin_lock(&meta_lock);
        emergency_used[(size_t)(p - emergency_pages)] = 0;
        spin_unlock(&meta_lock);
        return;
    }
    struct meta_page *list = 0;
    spin_lock(&meta_lock);
    if (is_static(p)) {
        p->hash_next = static_free;
        static_free = p;
        spin_unlock(&meta_lock);
        return;
    }
    p->hash_next = meta_free;
    meta_free = p;
    if (!--meta_active) {
        list = meta_pages;
        meta_pages = 0;
        meta_free = 0;
    }
    spin_unlock(&meta_lock);
    while (list) {
        struct meta_page *next = list->next;
        vmfree(list, PAGE);
        list = next;
    }
}
static void *take_cached_page(unsigned owner) {
    for (unsigned i = 0; i < SHARDS; ++i) {
        struct reserve *r = &reserves[(owner + i) % SHARDS];
        spin_lock(&r->lock);
        void *page = r->page;
        r->page = 0;
        spin_unlock(&r->lock);
        if (page) return page;
    }
    return 0;
}
static void *take_page(unsigned owner) {
    struct reserve *r = &reserves[owner];
    spin_lock(&r->lock);
    void *page = r->page;
    r->page = 0;
    spin_unlock(&r->lock);
    if (page) return page;
    page = vmalloc(0, PAGE);
    if (page) return page;
    /* Slow path under memory pressure: idle pages may belong to a thread
     * that has exited. Transfer exclusive ownership before reinitializing. */
    for (unsigned i = 1; i < SHARDS; ++i) {
        r = &reserves[(owner + i) % SHARDS];
        spin_lock(&r->lock);
        page = r->page;
        r->page = 0;
        spin_unlock(&r->lock);
        if (page) return page;
    }
    return 0;
}
static void return_page(unsigned owner, void *page) {
    struct reserve *r = &reserves[owner];
    spin_lock(&r->lock);
    if (!r->page) {
        r->page = page;
        page = 0;
    }
    spin_unlock(&r->lock);
    if (page) vmfree(page, PAGE);
}
/* Optional cache reclamation; active allocations are never touched. */
void mymalloc_trim(void) {
    for (unsigned i = 0; i < SHARDS; ++i) {
        struct reserve *r = &reserves[i];
        spin_lock(&r->lock);
        void *page = r->page;
        r->page = 0;
        spin_unlock(&r->lock);
        if (page) vmfree(page, PAGE);
    }
}
#ifdef M5_TEST_COUNT
long malloc_count;
#endif
/* No libc/TLS dependency: Linux gettid is explicitly permitted by the task. */
static unsigned shard(void) {
    unsigned long id;
#if defined(__x86_64__)
    __asm__ volatile("syscall" : "=a"(id) : "0"(186UL) : "rcx", "r11", "memory");
#elif defined(__i386__)
    __asm__ volatile("int $0x80" : "=a"(id) : "0"(224UL) : "memory");
#else
#error Unsupported architecture for freestanding gettid
#endif
    return (unsigned)(id % SHARDS);
}
static void insert(struct bucket *b, struct page *p) {
    p->previous = 0;
    p->next = b->available;
    if (p->next) p->next->previous = p;
    b->available = p;
}
static void detach(struct bucket *b, struct page *p) {
    if (p->previous) p->previous->next = p->next;
    else b->available = p->next;
    if (p->next) p->next->previous = p->previous;
    p->next = p->previous = 0;
}
static void *allocate_slot(struct bucket *b, struct page *p) {
    void *result = p->data.free;
    p->data.free = *(void **)result;
    ++p->used;
    if (!p->data.free) detach(b, p);
    return result;
}
static void *activate_slab(struct page *p, unsigned owner, unsigned class_id, void *base) {
    p->base = base;
    p->hash_next = p->next = p->previous = 0;
    p->data.free = 0;
    p->owner_class = (owner << 8) | class_id;
    p->used = 0;
    size_t slot_size = 1u << (class_id + 3u);
    unsigned capacity = class_capacity(class_id);
    for (unsigned i = capacity; i > 0; --i) {
        void *object = (char *)base + (size_t)(i - 1) * slot_size;
        *(void **)object = p->data.free;
        p->data.free = object;
    }
    hash_insert(p);
    struct bucket *b = &buckets[owner][class_id];
    spin_lock(&b->lock);
    insert(b, p);
    void *result = allocate_slot(b, p);
    spin_unlock(&b->lock);
    return result;
}
void *mymalloc(size_t size) {
#ifdef M5_TEST_COUNT
    __atomic_fetch_add(&malloc_count, 1, __ATOMIC_RELAXED);
#endif
    if (!size) return 0;
    if (size > 2048) {
        if (size > (size_t)-1 - (PAGE - 1)) return 0;
        size_t length = (size + PAGE - 1) & ~(size_t)(PAGE - 1);
        struct page *p = meta_alloc();
        if (!p) return 0;
        void *base = vmalloc(0, length);
        if (!base) { meta_release(p); return 0; }
        p->base = base;
        p->hash_next = p->next = p->previous = 0;
        p->data.length = length;
        p->owner_class = LARGE;
        p->used = 0;
        hash_insert(p);
        return base;
    }
    unsigned c = 0, owner = shard();
    size_t slot = 8;
    while (slot < size) { slot *= 2; ++c; }
    struct bucket *b = &buckets[owner][c];
    spin_lock(&b->lock);
    struct page *p = b->available;
    if (p) {
        void *result = allocate_slot(b, p);
        spin_unlock(&b->lock);
        return result;
    }
    /* Mapping and initialization do not hold a shared allocation lock. */
    spin_unlock(&b->lock);
    p = meta_alloc();
    if (p) {
        void *base = take_page(owner);
        if (base) return activate_slab(p, owner, c, base);
        meta_release(p);
    } else {
        /* If descriptor metadata mapping is denied, an already cached empty
         * page can still be reused with a bounded bootstrap descriptor. */
        void *base = take_cached_page(owner);
        if (base) {
            p = emergency_alloc();
            if (p) return activate_slab(p, owner, c, base);
            return_page(owner, base);
        }
    }
    /* Retain page ownership: remote free and allocation synchronize on the
     * original bucket. Never hold two bucket locks. */
    for (unsigned i = 0; i < SHARDS; ++i) {
        struct bucket *other = &buckets[(owner + i) % SHARDS][c];
        spin_lock(&other->lock);
        struct page *available = other->available;
        void *result = available ? allocate_slot(other, available) : 0;
        spin_unlock(&other->lock);
        if (result) return result;
    }
    return 0;
}
void myfree(void *ptr) {
    if (!ptr) return;
    void *base = (void *)((uintptr_t)ptr & ~(uintptr_t)(PAGE - 1));
    uint32_t index = hash_index(base);
    spinlock_t *hash_lock = &hash_locks[index & (HASH_SHARDS - 1)];
    /* Hold the hash lock until the descriptor is either pinned by the
     * page's bucket lock or unlinked, so concurrent remote frees cannot
     * release and recycle a descriptor under another thread. */
    spin_lock(hash_lock);
    struct page *p = hash_heads[index];
    while (p && p->base != base) p = p->hash_next;
    if (!p) {
        spin_unlock(hash_lock);
        return;
    }
    unsigned class_id = page_class(p);
    if (class_id == LARGE) {
        size_t length = p->data.length;
        unlink_locked(p, index);
        spin_unlock(hash_lock);
        vmfree(base, length);
        meta_release(p);
        return;
    }
    unsigned owner = page_owner(p);
    struct bucket *b = &buckets[owner][class_id];
    spin_lock(&b->lock);
    if (p->used == class_capacity(class_id)) insert(b, p);
    *(void **)ptr = p->data.free;
    p->data.free = ptr;
    --p->used;
    if (!p->used) {
        detach(b, p);
        unlink_locked(p, index);
        spin_unlock(&b->lock);
        spin_unlock(hash_lock);
        /* No live allocation and no bucket/hash reference remains. */
        return_page(owner, base);
        meta_release(p);
    } else {
        spin_unlock(&b->lock);
        spin_unlock(hash_lock);
    }
}
