#include "tv_share_san.h"
#include "tv_chaos.h"
#include "tv_process.h"
#include "tv_runtime.h"
#include "tv_adopt.h"
#include "tv_thread.h"
#include "tvgc_core.h"
#include "tv_guard_num.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int tv_san_on;
int tv_guard_on;
int tv_marks_on;
static _Atomic size_t stat_shares, stat_objs, stat_max, stat_big, stat_ends, stat_fused, stat_stack_words;
int tv_guard_stats_on;
static size_t walk_count;

static void guard_stats(void) {
    fprintf(stderr, "GUARD-STATS shares=%zu objects=%zu max=%zu over100=%zu process_ends=%zu foreign=%zu fused=%zu stack_words=%zu\n",
            atomic_load(&stat_shares), atomic_load(&stat_objs), atomic_load(&stat_max), atomic_load(&stat_big),
            atomic_load(&stat_ends), (size_t)0, atomic_load(&stat_fused),
            atomic_load(&stat_stack_words));
}
static unsigned long san_delay_us;
static int guard_probe_on;

enum { SAN_READ = 1, SAN_FROZEN = 2, SAN_GLOBAL = 3 };
#define SAN_ALL UINT64_MAX
#define SAN_NO_SITE UINT32_MAX

typedef struct { uint64_t reader, by; uint32_t fn, off; uint8_t kind; } san_mark;
typedef struct { uintptr_t key; uint32_t n, cap; san_mark* m; uint64_t sig; } san_obj;
typedef struct { uintptr_t key; uint32_t n, cap; uintptr_t* objs; } san_reader;
typedef struct { void* e; size_t cap, len; size_t size; } san_map;

/* The lock, taken at every spawn that is not proven (the light lock of the platform), and the words of
 * the record tables that are read and written only under it, in one line of the cache: a process
 * that takes the lock brings them with it. */
static struct {
    _Alignas(128) tv_fastlock_t lock;
    uint32_t gift_top, gift_free, gift_head, gift_tail;
    uint32_t set_top, set_free, set_head, set_tail;
    uint64_t walk_seq;
} g_locked = { .gift_top = 1, .set_top = 1 };
#define san_lock   g_locked.lock
#define g_gift_top  g_locked.gift_top
#define g_gift_free g_locked.gift_free
#define g_gift_head g_locked.gift_head
#define g_gift_tail g_locked.gift_tail
#define g_set_top   g_locked.set_top
#define g_set_free  g_locked.set_free
#define g_set_head  g_locked.set_head
#define g_set_tail  g_locked.set_tail
/* A holder keeps the lock for a short while: a taker that finds it held tries again a little before
 * it waits in the system, where a wake costs microseconds. */
static inline void g_take(void) {
    for (int n = 0; n < 64; n++) {
        if (tv_fastlock_trylock(&g_locked.lock)) return;
        for (int k = 0; k < 16; k++) tv_cpu_pause();
    }
    tv_fastlock_lock(&g_locked.lock);
}
static san_map objs = { NULL, 0, 0, sizeof(san_obj) };
static san_map readers = { NULL, 0, 0, sizeof(san_reader) };
static _Atomic size_t san_marked;
static uint64_t* dead;
static size_t dead_len, dead_cap;
static uintptr_t* stack;
static size_t stack_len, stack_cap;

static void* san_alloc(size_t n) {
    void* p = calloc(1, n);
    if (!p) { fputs("typev: share sanitizer out of memory\n", stderr); _Exit(TV_EXIT_OOM); }
    return p;
}

static void* san_grow(void* p, size_t* cap, size_t elem) {
    *cap = *cap ? *cap * 2 : 8;
    void* q = realloc(p, *cap * elem);
    if (!q) { fputs("typev: share sanitizer out of memory\n", stderr); _Exit(TV_EXIT_OOM); }
    return q;
}

static size_t san_hash(uintptr_t k) {
    uint64_t x = (uint64_t)k;
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL; x ^= x >> 33;
    return (size_t)x;
}

#define MAP_KEY(map, i) (*(uintptr_t*)((char*)(map)->e + (i) * (map)->size))
#define MAP_AT(map, i)  ((void*)((char*)(map)->e + (i) * (map)->size))

static void* map_find(san_map* map, uintptr_t key) {
    if (!map->cap) return NULL;
    size_t mask = map->cap - 1;
    for (size_t i = san_hash(key) & mask; MAP_KEY(map, i); i = (i + 1) & mask)
        if (MAP_KEY(map, i) == key) return MAP_AT(map, i);
    return NULL;
}

static void* map_slot(san_map* map, uintptr_t key) {
    size_t mask = map->cap - 1, i = san_hash(key) & mask;
    while (MAP_KEY(map, i) && MAP_KEY(map, i) != key) i = (i + 1) & mask;
    return MAP_AT(map, i);
}

static void* map_get(san_map* map, uintptr_t key) {
    void* found = map_find(map, key);
    if (found) return found;
    if ((map->len + 1) * 2 > map->cap) {
        san_map old = *map;
        map->cap = old.cap ? old.cap * 2 : 1024;
        map->e = san_alloc(map->cap * map->size);
        for (size_t i = 0; i < old.cap; i++)
            if (MAP_KEY(&old, i)) memcpy(map_slot(map, MAP_KEY(&old, i)), MAP_AT(&old, i), map->size);
        free(old.e);
    }
    void* slot = map_slot(map, key);
    memset(slot, 0, map->size);
    *(uintptr_t*)slot = key;
    map->len++;
    return slot;
}

static void map_del(san_map* map, void* entry) {
    size_t mask = map->cap - 1;
    size_t i = (size_t)((char*)entry - (char*)map->e) / map->size;
    memset(MAP_AT(map, i), 0, map->size);
    for (size_t j = (i + 1) & mask; MAP_KEY(map, j); j = (j + 1) & mask) {
        size_t k = san_hash(MAP_KEY(map, j)) & mask;
        int stays = i <= j ? (i < k && k <= j) : (i < k || k <= j);
        if (stays) continue;
        memcpy(MAP_AT(map, i), MAP_AT(map, j), map->size);
        memset(MAP_AT(map, j), 0, map->size);
        i = j;
    }
    map->len--;
}

void tv_guard_store(tvgc* gc, void* container);

void tv_san_init(void) {
    const char* e = getenv("TV_SHARE_SAN");
    if (tv_guard_on) return;
    if (!(e && e[0] == '1') && !tv_san_on) {            /* the guard is part of the VM; the sanitizer takes its place when asked for */
        tv_fastlock_init(&san_lock);
        tvgc_guard_hook = tv_guard_store;
        if (getenv("TV_SHARE_GUARD_STATS")) { tv_guard_stats_on = 1; atexit(guard_stats); }
        if (getenv("TV_SHARE_GUARD_PROBE")) guard_probe_on = 1;
        tv_guard_on = 1;
        tv_marks_on = 1;
        return;
    }
    if (!e || e[0] != '1' || tv_san_on) return;
    const char* d = getenv("TV_SHARE_SAN_DELAY_MS");
    if (d) san_delay_us = strtoul(d, NULL, 10) * 1000ul;
    tv_fastlock_init(&san_lock);
    tv_san_on = 1;
    tv_marks_on = 1;
}

static void site_of(tv_core* core, const uint32_t* pc, uint32_t* fn, uint32_t* off) {
    tv_loaded_program* prog = core->program;
    *fn = SAN_NO_SITE; *off = 0;
    if (!prog || core->current_func_idx >= prog->num_functions || !pc) return;
    tv_loaded_function* f = &prog->functions[core->current_func_idx];
    if (pc <= f->base || pc > f->base + f->code_size) return;
    *fn = core->current_func_idx;
    *off = (uint32_t)(pc - 1 - f->base);
}

static int site_name(tv_loaded_program* prog, uint32_t fn, uint32_t off, char* buf, size_t len) {
    if (fn == SAN_NO_SITE || !prog || fn >= prog->num_functions)
        return snprintf(buf, len, "an unknown place");
    uint16_t ni = prog->functions[fn].name_index;
    if (ni >= prog->num_strings) return snprintf(buf, len, "function #%u, pc %u", fn, off);
    return snprintf(buf, len, "%.*s, pc %u", (int)prog->strings[ni].length, prog->strings[ni].data, off);
}

static uint64_t self_pid(tv_core* core) {
    return core->owner_process ? ((tv_process*)core->owner_process)->public_pid : 0;
}

static int is_dead(uint64_t pid) {
    for (size_t i = 0; i < dead_len; i++) if (dead[i] == pid) return 1;
    return 0;
}

static void reader_note(uint64_t reader, uintptr_t obj) {
    san_reader* r = map_get(&readers, (uintptr_t)(reader + 1));
    if (r->n == r->cap) {
        size_t cap = r->cap;
        r->objs = san_grow(r->objs, &cap, sizeof(uintptr_t));
        r->cap = (uint32_t)cap;
    }
    r->objs[r->n++] = obj;
}

static uint64_t sig_of(uintptr_t obj) {
    tv_obj_header* h = (tv_obj_header*)obj;
    uint64_t sig = (uint64_t)h->type << 48;
    switch (h->type) {
    case TV_OBJ_STRUCT: case TV_OBJ_STRUCT_PTR: return sig | ((tv_struct*)obj)->shape_id;
    case TV_OBJ_CLASS: case TV_OBJ_CLASS_PTR: return sig | ((tv_class*)obj)->uid;
    case TV_OBJ_ARRAY: case TV_OBJ_ARRAY_PTR: return sig | ((uint64_t)((tv_array*)obj)->isptr << 8) | ((tv_array*)obj)->esize;
    case TV_OBJ_CLOSURE: return sig | ((tv_closure*)obj)->func_index;
    default: return sig;
    }
}

static san_obj* obj_live(uintptr_t obj, int create) {
    san_obj* o = create ? map_get(&objs, obj) : map_find(&objs, obj);
    if (!o) return NULL;
    uint64_t sig = sig_of(obj);
    if (o->n && o->sig != sig) {
        o->n = 0;
        atomic_fetch_sub_explicit(&san_marked, 1, memory_order_relaxed);
    }
    o->sig = sig;
    if (!o->n && !create) {
        free(o->m);
        map_del(&objs, o);
        return NULL;
    }
    return o;
}



static int owned_by(tv_core* core, void* p);
/* The heap an object is in, as a value to compare (never followed). */
static void* heap_of(void* p) {
    if (!tvgc_in_cage(p)) return NULL;
    return atomic_load_explicit(&((tvgc_arena*)tvgc_arena_of(p))->owner, memory_order_relaxed);
}
/* The object is the process's own, or belongs to a process that runs this one in place: that one is
 * blocked for as long as this one lives, so this one may act for it. */
static int acts_as_owner(tv_core* core, void* obj) {
    if (owned_by(core, obj)) return 1;
    /* for a blocked parent only what is its own already: its waiting memory is taken over by itself */
    for (tv_process* p = core->owner_process ? ((tv_process*)core->owner_process)->guard_inplace_of : NULL; p; p = p->guard_inplace_of)
        if (tvgc_in_cage(obj) ? heap_of(obj) == (void*)p->core.gc : owned_by(&p->core, obj)) return 1;
    return 0;
}
/* `pid` is this process or one that runs it in place (blocked meanwhile). */
static int is_self(tv_core* core, uint64_t pid) {
    for (tv_process* p = (tv_process*)core->owner_process; p; p = p->guard_inplace_of) if (p->public_pid == pid) return 1;
    return !core->owner_process && pid == 0;
}

static const tv_guard_reader g_all = { SAN_ALL, NULL };

static tv_guard_reader g_self(tv_core* core) {
    return core->owner_process ? tv_guard_identity(core->owner_process) : g_all;
}

static int mark_add(uintptr_t obj, uint64_t reader, uint64_t by, uint8_t kind, uint32_t fn, uint32_t off) {
    san_obj* o = obj_live(obj, 1);
    for (uint32_t i = 0; i < o->n; i++)
        if (o->m[i].reader == reader && o->m[i].kind == kind) return 0;
    if (o->n == o->cap) {
        size_t cap = o->cap;
        o->m = san_grow(o->m, &cap, sizeof(san_mark));
        o->cap = (uint32_t)cap;
    }
    o->m[o->n++] = (san_mark){ reader, by, fn, off, kind };
    if (o->n == 1) atomic_fetch_add_explicit(&san_marked, 1, memory_order_relaxed);
    if (reader != SAN_ALL) reader_note(reader, obj);
    return 1;
}

static int live_cell(void* p) {
    if (!tvgc_in_cage(p)) return 0;
    tvgc_arena* a = (tvgc_arena*)tvgc_arena_of(p);
    if (atomic_load_explicit(&a->magic, memory_order_relaxed) != TVGC_ARENA_MAGIC) return 0;
    size_t c = tvgc_cell_of(p);
    return c >= TVGC_FIRST_CELL && c < a->bump_cell && tvgc_bm_test(tvgc_arena_block_bm(a), c);
}

enum { G_ARRAY_TAG = 4, G_ARRAY_CHUNK = 64, G_STK_KEEP = 256 };
_Static_assert(TVGC_CELL_BYTES > G_ARRAY_TAG, "array tag needs a free alignment bit");

static uintptr_t* g_stk_grow(uintptr_t* stk, size_t* cap);

static uintptr_t* g_defer_array(uintptr_t* stk, size_t* len, size_t* cap,
                                const uintptr_t* elements, size_t remaining, uintptr_t soft) {
    if (*cap - *len < 3) stk = g_stk_grow(stk, cap);
    stk[(*len)++] = (uintptr_t)elements;
    stk[(*len)++] = remaining;
    stk[(*len)++] = G_ARRAY_TAG | soft;
    return stk;
}

static void push(uintptr_t p, int precise) {
    if (!p || (p & (TVGC_CELL_BYTES - 1))) return;
    void* q = (void*)p;
    if (precise ? !(tvgc_in_cage(q) || tvgc_in_huge(q)) : !live_cell(q)) return;
    if (((tv_obj_header*)q)->type == TV_OBJ_STRING) return;
    if (stack_len == stack_cap) stack = g_stk_grow(stack, &stack_cap);
    stack[stack_len++] = p;
}

static void walk(void* root, uint64_t reader, uint64_t by, uint8_t kind, uint32_t fn, uint32_t off) {
    push((uintptr_t)root, 1);
    while (stack_len) {
        uintptr_t p = stack[--stack_len];
        const uintptr_t* elements;
        size_t remaining;
        if (p & G_ARRAY_TAG) {
            remaining = stack[--stack_len];
            elements = (const uintptr_t*)stack[--stack_len];
            goto array_chunk;
        }
        if (!mark_add(p, reader, by, kind, fn, off)) continue;
        walk_count++;
        switch (((tv_obj_header*)p)->type) {
        case TV_OBJ_STRUCT_PTR: {
            tv_struct* s = (tv_struct*)p;
            if (!s->data) break;
            for (uint32_t i = 0; i < s->nfields; i++)
                if ((s->ptrbm[i >> 3] >> (i & 7)) & 1) push((uintptr_t)s->data[i], 1);
            break;
        }
        case TV_OBJ_ARRAY_PTR: {
            tv_array* a = (tv_array*)p;
            if (!a->data || !a->isptr || a->esize != sizeof(void*)) break;
            elements = (const uintptr_t*)a->data;
            remaining = a->len;
        array_chunk:
            if (remaining > G_ARRAY_CHUNK) {
                size_t start = remaining - G_ARRAY_CHUNK;
                stack = g_defer_array(stack, &stack_len, &stack_cap, elements, start, 0);
                elements += start;
                remaining = G_ARRAY_CHUNK;
            }
            for (size_t i = 0; i < remaining; i++) push(elements[i], 1);
            break;
        }
        case TV_OBJ_CLASS_PTR: {
            tv_class* c = (tv_class*)p;
            if (!c->data || !c->ptrbm || !c->foffset) break;
            for (uint32_t i = 0; i < c->nfields; i++)
                if ((c->ptrbm[i >> 6] >> (i & 63)) & 1ull) push(*(uintptr_t*)(c->data + c->foffset[i]), 1);
            break;
        }
        case TV_OBJ_CLOSURE: {
            tv_closure* cl = (tv_closure*)p;
            if (!cl->ups) break;
            for (uint32_t i = 0; i < cl->envsize; i++) {
                if (cl->ptrf && !TV_CLOSURE_UPVAL_IS_PTR(cl->ptrf, i)) continue;
                push(cl->ups[i].ptr, cl->ptrf != NULL);
            }
            break;
        }
        case TV_OBJ_COROUTINE: {
            tv_coroutine* co = (tv_coroutine*)p;
            push((uintptr_t)co->closure, 1);
            if (co->state != TV_COROUTINE_SUSPENDED && co->state != TV_COROUTINE_RUNNING) break;
            if (!co->regfile.regs) break;
            uint32_t hi = co->base_index + co->current_max_reg + 1;
            if (hi > co->regfile.capacity) hi = co->regfile.capacity;
            for (uint32_t i = 0; i < hi; i++) push(co->regfile.regs[i].ptr, 0);
            break;
        }
        case TV_OBJ_PROC_HANDLE: {
            tv_proc_wrapper* w = (tv_proc_wrapper*)p;
            if (atomic_load_explicit(&w->state, memory_order_acquire) == TV_PROC_WRAPPER_COMPLETED
                    && w->result_is_ptr)
                push(w->result.ptr, 1);
            break;
        }
        default:
            break;
        }
    }
    if (stack_cap > G_STK_KEEP) {
        free(stack - 1);
        stack = NULL;
        stack_cap = 0;
    }
}

static void walk(void* root, uint64_t reader, uint64_t by, uint8_t kind, uint32_t fn, uint32_t off);

static void share(tv_core* core, uint64_t reader, uint64_t by, uint8_t kind, void* root, const uint32_t* pc) {
    uint32_t fn, off;
    site_of(core, pc, &fn, &off);
    (void)core;
    walk_count = 0;
    walk(root, reader, by, kind, fn, off);
    if (tv_guard_stats_on && kind == SAN_READ) {
        atomic_fetch_add(&stat_shares, 1);
        atomic_fetch_add(&stat_objs, walk_count);
        if (walk_count > atomic_load(&stat_max)) atomic_store(&stat_max, walk_count);
        if (walk_count > 100) atomic_fetch_add(&stat_big, 1);
    }
}


/* ======================================================================================
 * The guard's own marks (guard mode only; the sanitizer keeps the table above).
 *
 * A mark is in the object: a frozen object carries a *stamp* in the four bytes after its header
 * (slot) and in `_vm` (the slot's generation). A stamp names a set of *gifts*. A gift is one walk
 * from one root: it holds the readers. Only the owner of an object writes its header.
 * ====================================================================================== */
/* the stamp's slot is in the four bytes between the header and the first field of every object */
_Static_assert(sizeof(((tv_process*)0)->guard_recent) == 4 * sizeof(uint64_t), "G_RECENT is the size of tv_process.guard_recent");
_Static_assert(offsetof(tv_struct, data) >= 8 && offsetof(tv_class, gmethods) >= 8 && offsetof(tv_array, len) >= 8
            && offsetof(tv_closure, ups) >= 8 && offsetof(tv_coroutine, _reserved_frame) >= 8 && offsetof(tv_proc_wrapper, result) >= 8,
               "the share guard keeps its stamp in the bytes after the object header");
enum { G_READ = 0, G_HOLD = 1, G_GLOBAL = 2, G_FROZEN = 3 };
enum { G_CHUNK_BITS = 10, G_CHUNK = 1 << G_CHUNK_BITS, G_GIFT_CHUNKS = 1 << 14, G_SET_CHUNKS = 1 << 16, G_INL = 3, G_THAW = 6, G_RECENT = 4 };

typedef struct g_gift {
    _Atomic uint16_t gen;
    _Atomic uint8_t  dead;       /* no reader is left; set under the lock, read without it */
    _Atomic uint8_t  valid;      /* nothing under its root was un-frozen since its walk */
    _Atomic uint8_t  pinned;     /* not to be reused: its walk runs, or a handle still names it */
    _Atomic uint8_t  here;       /* a reader's gift that is not a lone mark: a push may be made in place (g_push_here) */
    _Atomic uint8_t  open;       /* its owner changes the length of its frozen arrays of numbers since its last give (g_num_keep): only the owner joins it */
    uint8_t  kind, used, has_co;
    uint8_t  shallow;            /* it holds the listed objects themselves, not what they reach (g_carry) */
    uint8_t  passed;             /* times a process that does not own its root found it dead and left it (g_root_kept) */
    uint8_t  sticky;             /* kept while its root carries it (g_queue_look); clear: its maker gives it back when its reader ends (g_recent) */
    uint32_t fn, off, next;
    uintptr_t root;
    uint64_t by;
    tv_guard_reader* pids;   uint32_t npids, pids_cap;
    uintptr_t* foreign; uint32_t nforeign, foreign_cap;
    uint64_t* cover_sets; uint32_t cover_cap;
    /* The objects un-frozen under it since its walk. With these few, the next reader walks only from
     * them; with more (`broken`), from the root. An un-frozen object keeps its stamp and carries
     * `_reserved`, so that a new object at its address is told from it. */
    _Atomic uint8_t  broken;
    /* The set of this gift alone, as its first walk made it, and how many objects that walk froze.
     * When `bulk_at` objects of a gift nobody reads have been un-frozen, all that still carries
     * that set is un-frozen in one pass (g_bulk): the gift is walked from its root at the next give
     * anyway, and the objects then take the ordinary paths again. 0: never. */
    uint32_t base_slot, bulk_at;
    uint16_t base_gen;
    _Atomic uint32_t nthawed;
    _Atomic uintptr_t thawed[G_THAW];
    /* For each listed object: 0, walk it whole; m + 1, a frozen array of references that was pushed
     * to in place (g_push_here) from length m on: its slots below m are as this gift's walk left them. */
    _Atomic uint32_t thawed_at[G_THAW];
} g_gift;

typedef struct g_set {
    _Atomic uint16_t gen;
    uint8_t  retired;
    _Atomic uint32_t n;
    uint64_t walk;                       /* the walk that made it */
    _Atomic uint64_t inl[G_INL];         /* gift index | generation << 32 */
    uint64_t* more; uint32_t more_cap;   /* all of them, when n > G_INL */
    uint32_t next;
} g_set;

static _Atomic(g_gift*) g_gift_chunks[G_GIFT_CHUNKS];
static _Atomic(g_set*)  g_set_chunks[G_SET_CHUNKS];
/* An open gift is closed. A process keeps the stamps of arrays whose gifts it found all open
 * (tv_process.guard_open_key): only the owner of the arrays keeps them, and a close is made by that
 * owner, by a child it runs in place while it is blocked (same thread), or by a process that took
 * its heap over after its end. So the one that closes erases what it keeps and what each process
 * that runs it in place keeps: nothing kept outlives a close (sets never change, and a gift that
 * went to another record names nothing). */
static inline void g_num_forget(tv_core* core) {
    for (tv_process* p = core ? (tv_process*)core->owner_process : NULL; p; p = p->guard_inplace_of)
        p->guard_open_key[0] = p->guard_open_key[1] = 0;
}

#define G_REF(idx, gen) ((uint64_t)(idx) | ((uint64_t)(gen) << 32))
#define G_REF_IDX(r) ((uint32_t)(r))
#define G_REF_GEN(r) ((uint16_t)((r) >> 32))

static inline g_gift* g_gift_at(uint32_t i) {
    g_gift* c = atomic_load_explicit(&g_gift_chunks[i >> G_CHUNK_BITS], memory_order_acquire);
    return c ? &c[i & (G_CHUNK - 1)] : NULL;
}
static inline g_set* g_set_at(uint32_t i) {
    if ((i >> G_CHUNK_BITS) >= G_SET_CHUNKS) return NULL;
    g_set* c = atomic_load_explicit(&g_set_chunks[i >> G_CHUNK_BITS], memory_order_acquire);
    return c ? &c[i & (G_CHUNK - 1)] : NULL;
}
/* the gift a reference names, or NULL when that gift is gone */
static inline g_gift* g_gift_of(uint64_t ref) {
    g_gift* g = g_gift_at(G_REF_IDX(ref));
    return g && atomic_load(&g->gen) == G_REF_GEN(ref) ? g : NULL;
}

static inline _Atomic uint32_t* g_slot(void* obj) { return (_Atomic uint32_t*)((uint32_t*)obj + 1); }
/* the generation half of a stamp: read by processes of other heaps, so never through a plain load */
static inline uint16_t g_gen(const void* obj) { return atomic_load_explicit((_Atomic uint16_t*)&((tv_obj_header*)obj)->_vm, memory_order_relaxed); }
static inline int g_freezes(uint8_t type) { return type == TV_OBJ_STRUCT_PTR || type == TV_OBJ_CLASS_PTR || type == TV_OBJ_ARRAY || type == TV_OBJ_ARRAY_PTR; }
static inline int g_stamped(const tv_obj_header* h) { return h->_shared || (h->_reserved && !g_freezes(h->type)); }
/* The object leaves what a gift froze. */
static inline uint32_t g_note_thaw(g_gift* g, uint16_t gen, void* obj, int whole) {
    atomic_store(&g->valid, 0);
    uint32_t i = G_THAW, n = whole ? 0 : atomic_load(&g->nthawed);
    for (uint32_t k = 0; k < n && k < G_THAW; k++)        /* listed already, as pushed to in place: now it is walked whole */
        if (atomic_load(&g->thawed[k]) == (uintptr_t)obj) { atomic_store(&g->thawed_at[k], 0); whole = 2; break; }
    if (!whole) i = atomic_fetch_add(&g->nthawed, 1);
    if (whole == 2) ;
    else if (i < G_THAW) { atomic_store(&g->thawed_at[i], 0); atomic_store(&g->thawed[i], (uintptr_t)obj); }
    else atomic_store(&g->broken, 1);
    if (atomic_load(&g->gen) != gen) { atomic_store(&g->broken, 1); return 0; }    /* the record was given to another gift meanwhile: that one walks from its root */
    return whole ? 0 : i + 1;
}
/* the set an object's stamp names, or NULL when the stamp is of a set that is gone */
static inline g_set* g_set_of(void* obj) {
    uint32_t slot = atomic_load_explicit(g_slot(obj), memory_order_relaxed);
    if (!slot) return NULL;
    g_set* s = g_set_at(slot);
    return s && atomic_load(&s->gen) == g_gen(obj) ? s : NULL;
}
static inline uint64_t g_set_ref(g_set* s, uint32_t i) { return s->more ? s->more[i] : atomic_load(&s->inl[i]); }

static uint64_t g_cover_stamp(void* obj) {
    if (!g_stamped(obj)) return 0;
    for (int tries = 0; tries < 1000; tries++) {
        uint32_t slot = atomic_load_explicit(g_slot(obj), memory_order_acquire);
        if (slot) {
            uint16_t gen = g_gen(obj);
            atomic_thread_fence(memory_order_acquire);
            if (slot == atomic_load_explicit(g_slot(obj), memory_order_relaxed))
                return G_REF(slot, gen);
        }
        tv_cpu_pause();
    }
    return 0;
}

static g_set* g_cover_set(uint64_t stamp) {
    g_set* s = stamp ? g_set_at(G_REF_IDX(stamp)) : NULL;
    return s && atomic_load(&s->gen) == G_REF_GEN(stamp) ? s : NULL;
}

static void g_stop(const char* fmt, uint64_t pid) {
    fprintf(stderr, fmt, (unsigned long long)pid);
    fflush(stdout);
    fflush(stderr);
    _Exit(TV_EXIT_SHARE_GUARD);
}
#define G_STOP_FOREIGN "SHARE-GUARD: process %llu is given an object that another process owns and may be changing\n"
#define G_STOP_CO "SHARE-GUARD: a coroutine instance is given to process %llu: what its frame holds cannot be protected\n"

void tv_guard_detach(_Atomic uint64_t* marks, uint32_t capacity) {
    if (!marks || !tv_guard_on) return;
    uintptr_t lo = (uintptr_t)marks, hi = (uintptr_t)(marks + capacity);
    g_take();
    for (uint32_t i = 1; i < g_gift_top; i++) {
        g_gift* g = g_gift_at(i);
        uint32_t k = 0;
        for (uint32_t j = 0; j < g->npids; j++) {
            uintptr_t slot = (uintptr_t)g->pids[j].slot;
            if (slot < lo || slot >= hi) g->pids[k++] = g->pids[j];
        }
        g->npids = k;
    }
    tv_fastlock_unlock(&san_lock);
}

/* readers that have ended leave the list; with none left the gift is dead */
static int g_gift_purge(g_gift* g) {
    if (g->kind >= G_GLOBAL) return 0;
    uint32_t k = 0;
    for (uint32_t j = 0; j < g->npids; j++) {
        tv_guard_reader r = g->pids[j];
        if (!r.slot || !tv_guard_ended_get(r.pid, r.slot)) g->pids[k++] = r;
    }
    g->npids = k;
    atomic_store(&g->dead, (uint8_t)(k == 0));
    return k == 0;
}

static int live_cell(void* p);
/* The root of a gift nobody reads is still there and still carries it: a process that holds the root
 * may yet ask to read it, so the gift is kept.
 *
 * Only the owner of the root's arena looks at the root: the arena's fill mark, its bitmap and the
 * object's header are written by their owner with plain stores. Any other process reads the
 * arena's owner word alone (an atomic) and leaves the gift where it is; after four such passes it
 * takes the gift back unseen, so that the records of a heap whose owner makes no gift any more do
 * not pile up. A gift taken back while its root still carries it lets nothing through: the gift
 * had no reader, its owner walks the root again at the next give, and a process of another heap
 * that asks to read the root finds no gift on it and is stopped. */
static int g_root_kept(tv_core* core, g_gift* g, uint32_t i) {
    void* root = (void*)g->root;
    if ((!atomic_load(&g->valid) && atomic_load(&g->broken)) || !root || !tvgc_in_cage(root)) return 0;
    if (heap_of(root) != (void*)core->gc) return ++g->passed < 4;
    g->passed = 0;
    if (!live_cell(root)) return 0;
    tv_obj_header* h = (tv_obj_header*)root;
    if (!(h->_shared || h->_reserved)) return 0;
    uint32_t slot = atomic_load_explicit((_Atomic uint32_t*)((uint32_t*)root + 1), memory_order_relaxed);
    if (!slot || (slot >> G_CHUNK_BITS) >= G_SET_CHUNKS) return 0;
    g_set* s = atomic_load(&g_set_chunks[slot >> G_CHUNK_BITS]);
    if (!s) return 0;
    s += slot & (G_CHUNK - 1);
    if (atomic_load(&s->gen) != g_gen(root)) return 0;
    uint32_t n = atomic_load(&s->n);
    uint64_t want = G_REF(i, atomic_load(&g->gen));
    for (uint32_t k = 0; k < n; k++) if ((s->more ? s->more[k] : atomic_load(&s->inl[k])) == want) return 1;
    return 0;
}

/* The set of a gift's first walk holds that gift alone, and goes back when the gift does: its stamps
 * then name nothing, as they would once the gift had gone. Called under the lock. */
static void g_base_free(g_gift* g) {
    g_set* s = g->base_slot ? g_set_at(g->base_slot) : NULL;
    if (s && atomic_load(&s->gen) == g->base_gen) {
        uint16_t gen = (uint16_t)(g->base_gen + 1);
        atomic_store(&s->gen, gen);
        atomic_store(&s->n, 0);
        if (gen != 0xFFFF) { s->next = g_set_free; g_set_free = g->base_slot; }
    }
    g->base_slot = 0; g->bulk_at = 0;
}

/* The record goes back: its stamps name nothing from here. Called under the lock. */
static void g_gift_drop(g_gift* g, uint32_t i) {
    atomic_store(&g->valid, 0); atomic_store(&g->broken, 1);
    g_base_free(g);
    uint16_t gen = (uint16_t)(atomic_load(&g->gen) + 1);
    atomic_store(&g->gen, gen);
    g->npids = 0; g->nforeign = 0;
    if (gen != 0xFFFF) { g->next = g_gift_free; g_gift_free = i; }      /* a slot whose generations are used up is left alone */
}

/* The list of gifts that are looked at for reuse: the two oldest are looked at each time one comes
 * in. Called under the lock. */
static void g_queue_look(tv_core* core) {
    for (int turn = 0; turn < 2 && g_gift_head; turn++) {      /* the oldest gifts: one that is dead and was not joined since last seen goes back */
        uint32_t i = g_gift_head; g_gift* g = g_gift_at(i);
        g_gift_head = g->next; if (!g_gift_head) g_gift_tail = 0;
        /* a gift joined since it was last seen stays without a look at its readers: that look reads
         * memory of other records, and the gift's next turn makes it */
        if (!g->used && !atomic_load(&g->pinned) && g_gift_purge(g) && !g_root_kept(core, g, i)) { g_gift_drop(g, i); continue; }
        g->used = 0; g->next = 0;
        if (g_gift_tail) g_gift_at(g_gift_tail)->next = i; else g_gift_head = i;
        g_gift_tail = i;
    }
}
static void g_queue_add(uint32_t i) {
    g_gift_at(i)->next = 0;
    if (g_gift_tail) g_gift_at(g_gift_tail)->next = i; else g_gift_head = i;
    g_gift_tail = i;
}

static void g_gone_take(tv_core* core);
static struct { _Alignas(128) _Atomic uint32_t head; } g_gone;
/* The gifts a process made last for data never given before (`sticky` clear: nobody joined them
 * since their walk, and the walk of a result did not meet their objects). Their maker looks at them
 * when it makes the next one: a gift whose one reader has ended goes back at once, without a look at
 * its root. Only a stamp can lead to such a gift later, and a process that holds an object of it
 * holds it through a gift it joined: the reader (ended), a process the reader gave it to (that join
 * made the gift sticky) or one that awaits a result that holds it (the result's walk made it
 * sticky). The owner that gives the root again finds a stamp that names nothing, and walks it again
 * under a sticky gift. Any other gift goes into the list of g_queue_look. Called under the lock. */
static void g_recent(tv_core* core, tv_process* me, int room) {
    uint32_t k = 0, n = me->guard_nrecent;
    for (uint32_t j = 0; j < n; j++) {
        uint64_t r = me->guard_recent[j];
        g_gift* g = g_gift_of(r);
        if (!g) continue;
        if (!g->sticky && !atomic_load(&g->pinned) && g_gift_purge(g)) { g_gift_drop(g, G_REF_IDX(r)); continue; }
        me->guard_recent[k++] = r;
    }
    me->guard_nrecent = (uint8_t)k;
    /* the oldest that are kept go into the list, until there is room */
    while (me->guard_nrecent && (me->guard_nrecent + room > G_RECENT || g_gift_of(me->guard_recent[0])->sticky)) {
        uint64_t r = me->guard_recent[0];
        memmove(&me->guard_recent[0], &me->guard_recent[1], (size_t)(me->guard_nrecent - 1) * sizeof(uint64_t));
        me->guard_nrecent--;
        g_queue_look(core);
        g_queue_add(G_REF_IDX(r));
    }
}

void tv_guard_recent_flush(tv_process* proc) {
    g_take();
    g_recent(&proc->core, proc, G_RECENT);
    tv_fastlock_unlock(&san_lock);
}

/* `sticky`: the gift is kept while its root lives and carries it (g_queue_look). Otherwise its maker
 * gives it back as soon as its reader has ended (g_recent). */
static uint32_t g_gift_new(tv_core* core, uint8_t kind, int sticky) {
    tv_process* me = (tv_process*)core->owner_process;
    int recent = kind == G_READ && !sticky && me;
    if (me && me->guard_nrecent) g_recent(core, me, recent);
    if (atomic_load_explicit(&g_gone.head, memory_order_relaxed)) g_gone_take(core);
    if (!recent && kind == G_READ) g_queue_look(core);
    uint32_t i = g_gift_free;
    g_gift* g;
    if (i) { g = g_gift_at(i); g_gift_free = g->next; }
    else {
        i = g_gift_top++;
        if ((i >> G_CHUNK_BITS) >= G_GIFT_CHUNKS) { fputs("typev: the share guard is out of gift records\n", stderr); _Exit(TV_EXIT_SHARE_GUARD); }
        if (!atomic_load(&g_gift_chunks[i >> G_CHUNK_BITS])) atomic_store(&g_gift_chunks[i >> G_CHUNK_BITS], san_alloc(sizeof(g_gift) * G_CHUNK));
        g = g_gift_at(i);
    }
    g->kind = kind; g->used = 1; g->has_co = 0; g->shallow = 0; g->passed = 0; g->root = 0; g->by = 0; g->fn = SAN_NO_SITE; g->off = 0; g->next = 0;
    g->sticky = (uint8_t)(kind == G_READ && !recent);
    g->npids = 0; g->nforeign = 0; g->base_slot = 0; g->bulk_at = 0; g->base_gen = 0;
    atomic_store(&g->broken, 0); atomic_store(&g->nthawed, 0);
    atomic_store(&g->dead, (uint8_t)(kind < G_GLOBAL));
    atomic_store(&g->valid, 0);
    atomic_store(&g->pinned, 1);
    atomic_store(&g->here, (uint8_t)(kind == G_READ));
    atomic_store(&g->open, 0);
    if (recent) me->guard_recent[me->guard_nrecent++] = G_REF(i, atomic_load(&g->gen));
    else if (kind == G_READ) g_queue_add(i);       /* a result's gift waits for its handle (tv_guard_handle_gone) */
    return i;
}

static int g_set_gone(g_set* s) {
    uint32_t n = atomic_load(&s->n);
    for (uint32_t k = 0; k < n; k++) {
        g_gift* g = g_gift_of(g_set_ref(s, k));
        if (!g) continue;
        if (g->kind >= G_GLOBAL || atomic_load(&g->pinned) || atomic_load(&g->valid) || !atomic_load(&g->broken) || !atomic_load(&g->dead)) return 0;
    }
    return 1;
}

/* `queued`: the set goes into the list that is looked at for reuse. The set a gift's first walk
 * made (`base_slot`) is not: it holds that gift alone, and goes back with the gift (g_gift_new). */
static uint32_t g_set_new(const uint64_t* refs, uint32_t n, uint64_t walk_id, int queued) {
    for (int turn = 0; turn < 2 && g_set_head; turn++) {
        uint32_t i = g_set_head; g_set* s = g_set_at(i);
        g_set_head = s->next; if (!g_set_head) g_set_tail = 0;
        if (s->walk != walk_id && g_set_gone(s)) {
            uint16_t gen = (uint16_t)(atomic_load(&s->gen) + 1);
            atomic_store(&s->gen, gen);
            atomic_store(&s->n, 0);
            if (gen != 0xFFFF) { s->next = g_set_free; g_set_free = i; }
            continue;
        }
        s->next = 0;
        if (g_set_tail) g_set_at(g_set_tail)->next = i; else g_set_head = i;
        g_set_tail = i;
    }
    uint32_t i = g_set_free;
    g_set* s;
    if (i) { s = g_set_at(i); g_set_free = s->next; }
    else {
        i = g_set_top++;
        if ((i >> G_CHUNK_BITS) >= G_SET_CHUNKS) { fputs("typev: the share guard is out of mark records\n", stderr); _Exit(TV_EXIT_SHARE_GUARD); }
        if (!atomic_load(&g_set_chunks[i >> G_CHUNK_BITS])) atomic_store(&g_set_chunks[i >> G_CHUNK_BITS], san_alloc(sizeof(g_set) * G_CHUNK));
        s = g_set_at(i);
    }
    s->walk = walk_id; s->next = 0;
    if (n > G_INL) {
        if (s->more_cap < n) { free(s->more); s->more = san_alloc(sizeof(uint64_t) * n); s->more_cap = n; }
        memcpy(s->more, refs, sizeof(uint64_t) * n);
    } else {
        /* the room for a longer list stays with the slot; a reader without the lock looks at `n` first */
        if (s->more) { free(s->more); s->more = NULL; s->more_cap = 0; }
        for (uint32_t k = 0; k < n; k++) atomic_store(&s->inl[k], refs[k]);
    }
    atomic_store(&s->n, n);
    if (!queued) return i;
    if (g_set_tail) g_set_at(g_set_tail)->next = i; else g_set_head = i;
    g_set_tail = i;
    return i;
}

enum { G_JOIN_FAILED, G_JOIN_COVERED, G_JOIN_ADDED };

static int g_join_one(g_gift* g, tv_guard_reader reader) {
    if (g->kind >= G_GLOBAL || (g->npids && g->pids[g->npids - 1].pid == reader.pid))
        return atomic_load(&g->valid) ? G_JOIN_COVERED : G_JOIN_FAILED;
    if (g->npids == g->pids_cap) g_gift_purge(g);            /* the ended ones leave before the list grows: a fixed cost per reader */
    /* the owner may be un-freezing an object of this gift right now, without the lock: it clears
     * `valid` first and looks at `dead` last; this side does the opposite */
    atomic_store(&g->dead, 0);
    if (!atomic_load(&g->valid) || atomic_load(&g->open)) { g_gift_purge(g); return G_JOIN_FAILED; }
    if (g->npids == g->pids_cap) { size_t cap = g->pids_cap; g->pids = san_grow(g->pids, &cap, sizeof *g->pids); g->pids_cap = (uint32_t)cap; }
    g->pids[g->npids++] = reader;
    g->used = 1;
    g->sticky = 1;
    return G_JOIN_ADDED;
}

static g_gift* g_join_link(g_gift* g, uint32_t i, tv_guard_reader reader) {
    if (g->kind == G_HOLD) {
        g_set* s = g_cover_set(g->cover_sets[i]);
        uint32_t n = s ? atomic_load(&s->n) : 0;
        for (uint32_t k = 0; k < n; k++) {
            g_gift* f = g_gift_of(g_set_ref(s, k));
            if (!f || f->shallow || atomic_load(&f->open)) continue;
            int joined = g_join_one(f, reader);
            if (joined != G_JOIN_FAILED) return joined == G_JOIN_ADDED ? f : NULL;
        }
    } else {
        g_gift* f = g_gift_of((uint64_t)g->foreign[i]);
        int joined = f ? g_join_one(f, reader) : G_JOIN_FAILED;
        if (joined != G_JOIN_FAILED) return joined == G_JOIN_ADDED ? f : NULL;
    }
    g_stop(G_STOP_FOREIGN, reader.pid);
    return NULL;
}

static int g_join(g_gift* g, tv_guard_reader reader) {
    int joined = g_join_one(g, reader);
    if (joined != G_JOIN_ADDED) return joined == G_JOIN_COVERED;

    typedef struct { g_gift* gift; uint32_t next; } g_pending;
    static g_pending* pending;
    static size_t cap;
    size_t len = 0;
    uint32_t i = 0;
    for (;;) {
        if (i == g->nforeign) {
            if (!len) return 1;
            g_pending p = pending[--len];
            g = p.gift;
            i = p.next;
        }
        g_gift* child = g_join_link(g, i++, reader);
        if (!child || !child->nforeign) continue;
        if (i < g->nforeign) {
            if (len == cap) pending = san_grow(pending, &cap, sizeof(*pending));
            pending[len++] = (g_pending){ g, i };
        }
        g = child;
        i = 0;
    }
}

/* nothing in it can change shape and nothing is reached through it */
static inline int g_leaf(void* obj) {
    switch (((tv_obj_header*)obj)->type) {
    case TV_OBJ_STRUCT_PTR: case TV_OBJ_ARRAY: case TV_OBJ_ARRAY_PTR: case TV_OBJ_CLASS_PTR: case TV_OBJ_COROUTINE: return 0;
    case TV_OBJ_CLOSURE: return ((tv_closure*)obj)->envsize == 0 || !((tv_closure*)obj)->ups;
    case TV_OBJ_PROC_HANDLE: {                   /* a finished handle whose result its maker's end walked */
        tv_proc_wrapper* w = (tv_proc_wrapper*)obj;
        return !(atomic_load_explicit(&w->state, memory_order_acquire) == TV_PROC_WRAPPER_COMPLETED && w->guard_gift);
    }
    default: return 1;
    }
}

/* The process was started without marks, its starter still lives, and the object is in the
 * starter's heap: the starter changes nothing the child was given until it has awaited the child
 * (the compiler proved it, or the starter is blocked running the child in place). If the starter
 * ends first, it gives the child its marks then, results of handles included (tv_san_end), before
 * its end is recorded. */
static int g_quiet_starter_owns(tv_core* core, void* obj) {
    tv_process* me = (tv_process*)core->owner_process;
    if (!me || !me->guard_bare || !me->parent || !tvgc_in_cage(obj)) return 0;
    if (tv_guard_ended_get(me->parent->public_pid, tv_guard_identity(me->parent).slot)) return 0;
    return heap_of(obj) == (void*)me->parent->core.gc;
}

/* `pid` is about to read an object of another heap: it joins a gift that still holds the object. */
static uint64_t g_cover(tv_core* core, tv_guard_reader reader, void* obj) {
    tv_obj_header* h = (tv_obj_header*)obj;
    if (g_leaf(obj) || h->type == TV_OBJ_PROC_HANDLE) return 0;
    if (core && acts_as_owner(core, obj) && is_self(core, reader.pid)) return 0;
    if (h->type == TV_OBJ_COROUTINE) g_stop(G_STOP_CO, reader.pid);
    if (g_stamped(h)) {
        g_set* s = g_cover_set(g_cover_stamp(obj));
        uint32_t n = s ? atomic_load(&s->n) : 0;
        for (uint32_t k = 0; k < n; k++) {
            g_gift* g = g_gift_of(g_set_ref(s, k));
            if (g && g->shallow && !(core && is_self(core, reader.pid) && g_quiet_starter_owns(core, obj))) continue;
            if (g && g_join(g, reader)) {
                /* the object was un-frozen between the two looks: its owner is changing it */
                if (g_cover_set(g_cover_stamp(obj)) != s) break;
                return g_set_ref(s, k);
            }
        }
    }
    g_stop(G_STOP_FOREIGN, reader.pid);
    return 0;
}

static inline void g_freeze(void* obj, uint32_t slot, uint16_t gen, int held) {
    tv_obj_header* h = (tv_obj_header*)obj;
    if (!held && g_stamped(h) && g_gen(obj) != gen) {
        atomic_store_explicit(g_slot(obj), 0, memory_order_relaxed);
        atomic_thread_fence(memory_order_release);
    }
    atomic_store_explicit((_Atomic uint16_t*)&h->_vm, gen, memory_order_relaxed);
    atomic_store_explicit(g_slot(obj), slot, memory_order_release);
    switch (h->type) {
    case TV_OBJ_ARRAY: case TV_OBJ_ARRAY_PTR: {
        tv_array* a = (tv_array*)obj;
        /* The room it has beyond its length is kept in the two bufring fields, which an array that is
         * not a lent buffer does not use; `_pad_ext` says that they hold it. Always written here: a
         * copy of a frozen array may carry the byte. */
        int fresh = !h->_shared;                 /* frozen already: the room it had is noted, or was given up */
        if (fresh) a->_pad_ext = 0;
        if (a->cap != a->len) {
            uint64_t spare = a->cap > a->len ? a->cap - a->len : 0;
            if (fresh && spare && spare <= UINT32_MAX && !(a->ext_flags & (TV_ARRAY_EXT_BUFRING | TV_ARRAY_EXT_PACKET))) {
                a->bufring_buf_id = (uint16_t)spare; a->bufring_worker = (uint16_t)(spare >> 16);
                a->_pad_ext = 1;
            }
            a->cap = a->len;
        }
        h->_reserved = 0;
        h->_shared = 1; h->_gc_fast = 0;
        break;
    }
    case TV_OBJ_STRUCT_PTR: case TV_OBJ_CLASS_PTR:
        h->_reserved = 0;
        if (!h->_shared) { h->_shared = 1; h->_gc_fast = 0; }
        break;
    default:
        h->_reserved = 1;                        /* stamped only: the walk has been here */
        break;
    }
}

static inline void g_unfreeze(void* obj) {
    tv_obj_header* h = (tv_obj_header*)obj;
    if (h->type == TV_OBJ_ARRAY || h->type == TV_OBJ_ARRAY_PTR) {
        tv_array* a = (tv_array*)obj;
        if (a->_pad_ext) {
            if (a->cap == a->len) a->cap = a->len + ((uint64_t)a->bufring_buf_id | ((uint64_t)a->bufring_worker << 16));
            a->_pad_ext = 0;
            a->bufring_buf_id = 0; a->bufring_worker = 0;
        }
    }
    h->_shared = 0;
    h->_reserved = 1;                            /* it was frozen under the stamp it still carries */
    h->_gc_fast = h->_gc_gray;
}

static inline int g_strictly_own(tv_core* core, void* p) {
    return tvgc_in_cage(p) ? heap_of(p) == (void*)core->gc : tvgc_huge_find(&core->gc->huge, p) != NULL;
}

static inline int g_set_has(g_set* s, uint64_t ref) {
    uint32_t n = atomic_load(&s->n);
    for (uint32_t k = 0; k < n; k++) if (g_set_ref(s, k) == ref) return 1;
    return 0;
}

/* The owner walks what a root reaches and puts the gift on every object.
 * With `root`: everything it reaches. Without: only from the objects un-frozen under the gift since
 * its walk (`from`, `nfrom`); an object that still carries the gift is as the walk left it, and so
 * is all it reaches that was not un-frozen. */
/* The walk writes only headers of the walker's own objects, so it holds the lock only where it
 * touches the records: `held` says the caller holds it throughout. */
#define G_LOCK()   do { if (!held) g_take(); } while (0)
#define G_UNLOCK() do { if (!held) tv_fastlock_unlock(&san_lock); } while (0)
#define G_PUSH(v, precise) do { \
    uintptr_t pv_ = (uintptr_t)(v); \
    if (pv_ && !(pv_ & (TVGC_CELL_BYTES - 1))) { \
        void* q_ = (void*)pv_; \
        if ((precise) ? (tvgc_in_cage(q_) || tvgc_in_huge(q_)) : (tvgc_in_cage(q_) && heap_of(q_) == (void*)core->gc && live_cell(q_))) { \
            if (stk_len == stk_cap) stk = g_stk_grow(stk, &stk_cap); \
            stk[stk_len++] = pv_ | soft; \
        } \
    } \
} while (0)
/* An element of an array of references, in an arena the walk found to be its own: one with no shape
 * is passed over, and a number array, a struct or a class not frozen before is frozen here, without
 * a trip through the stack (the fields of a struct or a class go on the stack); the pop below does
 * the same for them. Fields of structs and classes go on the stack: there the test costs more than
 * it saves. */
#define G_NOSHAPE(t) ((t) > TV_OBJ_PROC_HANDLE || ((1u << (t)) & ((1u << TV_OBJ_STRING) | (1u << TV_OBJ_STRUCT) | (1u << TV_OBJ_CLASS) | (1u << TV_OBJ_UOBJ))))
#define G_OWN_TAG ((uintptr_t)2)                /* on the stack: the object is known to be the walker's own */
#define G_CHILD(v) do { \
    uintptr_t cv_ = (uintptr_t)(v); \
    if (!cv_ || (cv_ & (TVGC_CELL_BYTES - 1))) break; \
    if (G_KNOWN(cv_) || ((void*)(cv_ & TVGC_ARENA_MASK_C) != not_own \
            && tvgc_in_cage((void*)cv_) && g_own_arena_or(core, kind, (void*)cv_, last_arena, &not_own))) { \
        tv_obj_header* ch_ = (tv_obj_header*)cv_; \
        uint8_t ct_ = ch_->type; \
        if (G_NOSHAPE(ct_)) break; \
        int new_ = ch_->_shared ? g_unnamed(ch_) : !ch_->_reserved;     /* never frozen, or frozen under a stamp that names nothing */ \
        if (ct_ == TV_OBJ_ARRAY && new_) { \
            if (!gift->root) gift->root = cv_; \
            count++; \
            g_freeze(ch_, base, base_gen, held); \
            break; \
        } \
        if ((ct_ == TV_OBJ_STRUCT_PTR || ct_ == TV_OBJ_CLASS_PTR) && new_) { \
            if (!gift->root) gift->root = cv_; \
            count++; \
            g_freeze(ch_, base, base_gen, held); \
            g_fields(ch_, ct_); \
            break; \
        } \
        if (stk_len == stk_cap) stk = g_stk_grow(stk, &stk_cap); \
        stk[stk_len++] = cv_ | soft | G_OWN_TAG; \
        break; \
    } \
    G_PUSH(cv_, 1); \
} while (0)
/* The object's stamp names no set: it is frozen, and no gift holds it. */
static __attribute__((noinline)) int g_unnamed(void* obj) { return g_set_of(obj) == NULL; }
/* The reference fields of a struct or a class go on the walk's stack. */
#define g_fields(o, t) do { \
    if ((t) == TV_OBJ_STRUCT_PTR) { \
        tv_struct* fs_ = (tv_struct*)(o); \
        if (fs_->data) for (uint32_t f_ = 0; f_ < fs_->nfields; f_++) \
            if ((fs_->ptrbm[f_ >> 3] >> (f_ & 7)) & 1) G_PUSH(fs_->data[f_], 1); \
    } else { \
        tv_class* fc_ = (tv_class*)(o); \
        if (fc_->data && fc_->ptrbm && fc_->foffset) for (uint32_t f_ = 0; f_ < fc_->nfields; f_++) \
            if ((fc_->ptrbm[f_ >> 6] >> (f_ & 63)) & 1ull) G_PUSH(*(uintptr_t*)(fc_->data + fc_->foffset[f_]), 1); \
    } \
} while (0)
/* The object, in the cage, is the walker's own (for a result: its own heap's alone). A yes is kept
 * for its whole arena: a heap may be taken over while the walk runs, never given away. */
static inline int g_own_arena(tv_core* core, uint8_t kind, void* p, void** known) {
    if (!(kind == G_HOLD ? g_strictly_own(core, p) : acts_as_owner(core, p))) return 0;
    void* a = tvgc_arena_of(p);
    if (a != known[0]) { known[1] = known[0]; known[0] = a; }
    return 1;
}
/* The same, at the look at a child: a no is noted, so that the next child of that arena goes on the
 * stack without asking again. The pop asks again: a no is never kept as an answer. */
static inline int g_own_arena_or(tv_core* core, uint8_t kind, void* p, void** known, void** not_own) {
    if (g_own_arena(core, kind, p, known)) return 1;
    *not_own = tvgc_arena_of(p);
    return 0;
}
/* The two arenas last found to be the walker's own (data and, say, its strings often lie in two);
 * an arena address has its low bits clear, so the first value matches none. */
#define G_KNOWN_INIT { (void*)(uintptr_t)1, (void*)(uintptr_t)1 }
#define G_KNOWN(v) ((void*)((uintptr_t)(v) & TVGC_ARENA_MASK_C) == last_arena[0] || (void*)((uintptr_t)(v) & TVGC_ARENA_MASK_C) == last_arena[1])
/* Walk stacks wait in a small pool for their next walk. The word before a stack holds its size. */
static _Atomic(uintptr_t*) g_stk_pool[16];
static uintptr_t* g_stk_grow(uintptr_t* stk, size_t* cap) {
    size_t n = *cap ? *cap * 2 : G_STK_KEEP;
    uintptr_t* raw = realloc(stk ? stk - 1 : NULL, (n + 1) * sizeof(uintptr_t));
    if (!raw) { fputs("typev: share guard out of memory\n", stderr); _Exit(TV_EXIT_OOM); }
    if (tv_guard_stats_on) {
        size_t peak = atomic_load_explicit(&stat_stack_words, memory_order_relaxed);
        while (peak < n && !atomic_compare_exchange_weak_explicit(&stat_stack_words, &peak, n,
                                                                  memory_order_relaxed, memory_order_relaxed)) {}
    }
    raw[0] = n; *cap = n;
    return raw + 1;
}
/* The set of a walk's own gift alone is made by the caller, which holds the lock: the walk of data
 * never given before then takes no lock at all. */
static uint32_t g_walk_open(uint32_t gi, uint64_t* walk_id, int queued) {
    uint64_t me = G_REF(gi, atomic_load(&g_gift_at(gi)->gen));
    *walk_id = ++g_locked.walk_seq;              /* under the lock */
    return g_set_new(&me, 1, *walk_id, queued);
}
static size_t g_walk(tv_core* core, void* root, uint32_t gi, tv_guard_reader reader, const uintptr_t* from, const uint32_t* from_at, uint32_t nfrom, int held, uint32_t base, uint64_t walk_id);
/* What a result holds of its awaiter's own data (the maker's end left the list), when that data is
 * not frozen: a child run in place, or started without marks, gave it back.
 *
 * At the owner's await (`shallow`): each listed object alone is frozen, under one gift with no
 * reader. Nothing under it is visited: the cost is one object, whatever it holds. It is a tell-tale:
 * if the owner changes the object afterwards, the gift is no longer whole, and a process that
 * awaits the handle later is stopped, as it is for any object that is not frozen.
 *
 * At the give of the finished handle to a child that is started with marks (deep): each listed
 * object whose tell-tale is still whole is frozen with all it reaches, again under a gift with no
 * reader, which the child joins if it awaits. So is a listed object that is still frozen but whose
 * record was reused. An object changed since the await is left alone.
 *
 * A child started without marks joins the tell-tale itself (g_cover): what a given handle returned
 * counts as given in the compiler's proof, so its starter changes none of it until it has awaited
 * the child, and nothing under the object needs a mark. Nothing here stops anybody. The lock is
 * held on entry and on return. */
static int g_shallow_state(void* e) {            /* 1: a whole tell-tale, 2: frozen whole with what it reaches, 0: neither */
    tv_obj_header* h = (tv_obj_header*)e;
    int st = 0;
    if (!g_stamped(h)) return 0;
    g_set* s = g_set_of(e);
    uint32_t sn = s ? atomic_load(&s->n) : 0;
    for (uint32_t k = 0; k < sn; k++) {
        g_gift* g = g_gift_of(g_set_ref(s, k));
        if (!g || !atomic_load(&g->valid)) continue;
        if (!g->shallow) return 2;
        st = 1;
    }
    return st;
}
static void g_carry(tv_core* core, g_gift* hg, int shallow) {
    uintptr_t* own = NULL; uint32_t n = 0;
    for (uint32_t i = 0; i < hg->nforeign; i++) {
        void* e = (void*)hg->foreign[i];
        if (!acts_as_owner(core, e) || g_leaf(e)) continue;        /* the owner first: only its own object is looked at */
        int st = g_shallow_state(e);
        if (st == 2) hg->cover_sets[i] = g_cover_stamp(e);
        /* deep: a whole tell-tale, or an object still frozen whose record was reused (it was not
         * changed: a change would have un-frozen it) */
        if (shallow ? st != 0 : !(st == 1 || (st == 0 && ((tv_obj_header*)e)->_shared))) continue;
        if (!own) own = san_alloc(sizeof(uintptr_t) * hg->nforeign);
        own[n++] = (uintptr_t)e;
    }
    if (!n) return;
    uint32_t gi = g_gift_new(core, G_READ, 1);
    g_gift* g = g_gift_at(gi);
    g->by = self_pid(core);
    g->shallow = (uint8_t)shallow;
    if (shallow) atomic_store(&g->here, 0);
    uint64_t walk_id; uint32_t base = g_walk_open(gi, &walk_id, 1);
    tv_fastlock_unlock(&san_lock);
    g_walk(core, NULL, gi, (tv_guard_reader){ SAN_ALL - 1, NULL }, own, NULL, n, shallow ? 10 : 2, base, walk_id);
    g_take();
    g->root = own[0];                            /* the record is kept for as long as this object carries it */
    int whole = !g->has_co && !atomic_load(&g->nthawed) && !atomic_load(&g->broken);
    atomic_store(&g->valid, (uint8_t)whole);
    atomic_store(&g->broken, 1);                 /* never walked again in part: it has no single root */
    atomic_store(&g->pinned, 0);
    if (whole && !shallow) {
        for (uint32_t i = 0; i < hg->nforeign; i++) {
            void* e = (void*)hg->foreign[i];
            if (acts_as_owner(core, e)) hg->cover_sets[i] = g_cover_stamp(e);
        }
    }
    free(own);
}
static size_t g_walk(tv_core* core, void* root, uint32_t gi, tv_guard_reader reader, const uintptr_t* from, const uint32_t* from_at, uint32_t nfrom, int held, uint32_t base, uint64_t walk_id) {
    const uintptr_t soft_all = (uintptr_t)((held >> 1) & 1);       /* a walk for g_carry: nothing in it stops anybody */
    const int with_results = (held >> 2) & 1;                      /* a handle's result is given with it (an ending starter's children) */
    const int no_children = (held >> 3) & 1;                       /* g_carry's tell-tale: the listed objects only */
    held &= 1;
    g_gift* gift = g_gift_at(gi);
    uint64_t me = G_REF(gi, atomic_load(&gift->gen));
    uint8_t kind = gift->kind;
    uint16_t base_gen = atomic_load(&g_set_at(base)->gen);
    uint32_t tomb = 0; uint16_t tomb_gen = 0;
    void* last_arena[2] = G_KNOWN_INIT; void* not_own = (void*)(uintptr_t)1;
    struct { uint32_t from, to; uint16_t from_gen, to_gen; } memo[8];
    uint32_t nmemo = 0;
    size_t count = 0;
    uintptr_t* stk = NULL; size_t stk_len = 0, stk_cap = 0;
    for (int k = 0; k < 16 && !stk; k++) {
        if (!atomic_load_explicit(&g_stk_pool[k], memory_order_relaxed)) continue;
        stk = atomic_exchange(&g_stk_pool[k], NULL);
        if (stk) stk_cap = (size_t)stk[-1];
    }
    /* `soft`: the walk is g_carry's. Nobody reads these objects unless another process awaits the
     * handle, and that await checks again: what cannot be frozen here stops nobody, it only leaves
     * the gift not whole. */
    uintptr_t soft = 0;
    if (root) G_PUSH(root, 1);
    for (uint32_t k = 0; k < nfrom; k++) {
        if (from_at && from_at[k]) {             /* a frozen array pushed to in place: only the slots pushed since */
            tv_array* a = (tv_array*)from[k];
            const uintptr_t* e = (const uintptr_t*)a->data;
            size_t first = from_at[k] - 1;
            if (first >= a->len) continue;
            if (a->len - first > G_ARRAY_CHUNK)
                stk = g_defer_array(stk, &stk_len, &stk_cap, e + first, a->len - first, soft);
            else for (size_t i = first; i < a->len; i++) G_CHILD(e[i]);
        } else G_PUSH(from[k], 1);
    }
    while (stk_len) {
        uintptr_t raw = stk[--stk_len];
        soft = (raw & 1) | soft_all;
        const uintptr_t* elements;
        size_t remaining;
        if (raw & G_ARRAY_TAG) {
            remaining = stk[--stk_len];
            elements = (const uintptr_t*)stk[--stk_len];
            goto array_chunk;
        }
        void* p = (void*)(raw & ~(uintptr_t)3);
        tv_obj_header* h = (tv_obj_header*)p;
        int own;                                 /* the owner first: the header of an object of another heap is read in one place only, below */
        if (raw & G_OWN_TAG) own = 1;
        else if (tvgc_in_cage(p)) own = G_KNOWN(p) || g_own_arena(core, kind, p, last_arena);     /* one answer per arena */
        else own = kind == G_HOLD ? g_strictly_own(core, p) : acts_as_owner(core, p);
        if (!own) {
            /* The one look at another heap's header: its type, and through g_cover its frozen bit and
             * stamp. The owner may be writing the collector's bits in the same byte. The type never
             * changes after birth; a frozen bit or a stamp read while it changes gives "not frozen",
             * which stops the reader, or a gift that g_join then finds whole or not, under the lock. */
            if (g_leaf(p)) continue;
            if (h->type == TV_OBJ_PROC_HANDLE && kind == G_HOLD) continue;
            if (soft) { gift->has_co = 1; continue; }
            if (h->type == TV_OBJ_COROUTINE && kind == G_HOLD) gift->has_co = 1;
            /* at a process's end the object is noted, for whoever awaits; otherwise the reader joins a gift
             * that holds it, and that gift is noted, for the readers that come later */
            uintptr_t note = (uintptr_t)p;
            G_LOCK();
            if (kind == G_HOLD) {
                if (gift->nforeign == gift->cover_cap) {
                    size_t cap = gift->cover_cap;
                    gift->cover_sets = san_grow(gift->cover_sets, &cap, sizeof(uint64_t));
                    gift->cover_cap = (uint32_t)cap;
                }
                uint64_t stamp = g_cover_stamp(p);
                g_set* fs = g_cover_set(stamp);
                gift->cover_sets[gift->nforeign] = fs ? stamp : 0;
                uint32_t fn_ = fs ? atomic_load(&fs->n) : 0;
                for (uint32_t k = 0; k < fn_; k++) { g_gift* fg = g_gift_of(g_set_ref(fs, k)); if (fg) fg->sticky = 1; }
            }
            if (kind != G_HOLD) {
                note = (uintptr_t)g_cover(core, kind == G_READ ? reader : g_all, p);
                int have = !note;
                for (uint32_t k = 0; !have && k < gift->nforeign; k++) have |= gift->foreign[k] == note;
                if (have) { G_UNLOCK(); continue; }
            }
            if (gift->nforeign == gift->foreign_cap) { size_t cap = gift->foreign_cap; gift->foreign = san_grow(gift->foreign, &cap, sizeof(uintptr_t)); gift->foreign_cap = (uint32_t)cap; }
            gift->foreign[gift->nforeign++] = note;
            G_UNLOCK();
            continue;
        }
        uint8_t type = h->type;
        if (G_NOSHAPE(type)) continue;           /* no shape, and nothing under it */
        if (type == TV_OBJ_PROC_HANDLE && (kind == G_HOLD || (kind == G_READ && g_leaf(p)))) continue;
        if (type == TV_OBJ_COROUTINE) {
            if (soft) { gift->has_co = 1; continue; }
            if (kind == G_READ && !is_self(core, reader.pid)) g_stop(G_STOP_CO, reader.pid);
            gift->has_co = 1;
        }
        if (!gift->root) gift->root = (uintptr_t)p;
        count++;
        if (g_stamped(h)) {
            g_set* s = g_set_of(p);
            if (s && s->walk == walk_id) continue;               /* this walk was here */
            uint32_t slot = atomic_load_explicit(g_slot(p), memory_order_relaxed), to = 0; uint16_t to_gen = 0;
            /* a stamp that names no set never names one again (a set's generation only grows): no
             * gift holds the object, and no lock is needed to say so */
            if (!s) { to = base; to_gen = base_gen; }
            for (uint32_t k = 0; !to && k < nmemo; k++) if (memo[k].from == slot && memo[k].from_gen == g_gen(p)) { to = memo[k].to; to_gen = memo[k].to_gen; }
            if (!to) G_LOCK();
            if (!to) s = g_set_of(p);                            /* looked at again, with the records still */
            if (!to && !root && s && g_set_has(s, me)) { G_UNLOCK(); continue; }      /* still as the gift's walk left it */
            if (!to && !s) { to = base; to_gen = base_gen; G_UNLOCK(); }
            if (!to) {                           /* the gifts that still hold it stay on it */
                uint32_t n = 0, quiet = 0, sn = atomic_load(&s->n);
                uint64_t small[G_INL + 1], *refs = small;
                if (sn > G_INL) {
                    static uint64_t* wide;
                    static size_t cap;
                    if (sn == UINT32_MAX) { fputs("typev: too many gifts on one object\n", stderr); _Exit(TV_EXIT_SHARE_GUARD); }
                    while (cap <= sn) {
                        if (cap > SIZE_MAX / sizeof(*wide) / 2) { fputs("typev: share guard set too large\n", stderr); _Exit(TV_EXIT_OOM); }
                        wide = san_grow(wide, &cap, sizeof(*wide));
                    }
                    refs = wide;
                }
                refs[n++] = me;
                for (uint32_t k = 0; k < sn; k++) {
                    uint64_t r = g_set_ref(s, k);
                    g_gift* g = g_gift_of(r);
                    if (!g || (!atomic_load(&g->valid) && atomic_load(&g->broken))) continue;
                    if (g->kind < G_GLOBAL && !atomic_load(&g->pinned) && g_gift_purge(g) && ++quiet > 2) { atomic_store(&g->valid, 0); atomic_store(&g->broken, 1); continue; }   /* an old gift nobody reads: it is walked again if given again */
                    refs[n++] = r;
                }
                if (n == 1) { to = base; to_gen = base_gen; }
                else { to = g_set_new(refs, n, walk_id, 1); to_gen = atomic_load(&g_set_at(to)->gen); }
                if (nmemo < 8) { memo[nmemo].from = slot; memo[nmemo].from_gen = g_gen(p); memo[nmemo].to = to; memo[nmemo].to_gen = to_gen; nmemo++; }
                G_UNLOCK();
            }
            g_freeze(p, to, to_gen, held);
        } else {
            uint32_t old = atomic_load_explicit(g_slot(p), memory_order_relaxed);
            if (h->_reserved && g_freezes(type) && !(old == tomb && g_gen(p) == tomb_gen)) {      /* un-frozen under other gifts, and frozen again here: those walk from their roots */
                tomb = old; tomb_gen = g_gen(p);       /* one look per old stamp, not per object */
                G_LOCK();
                g_set* s = g_set_of(p);
                uint32_t sn = s ? atomic_load(&s->n) : 0;
                for (uint32_t k = 0; k < sn; k++) {
                    uint64_t r = g_set_ref(s, k);
                    g_gift* g = g_gift_of(r);
                    if (g && r != me && g->kind < G_GLOBAL && !atomic_load(&g->valid)) atomic_store(&g->broken, 1);
                }
                G_UNLOCK();
            }
            g_freeze(p, base, base_gen, held);
        }
        if (no_children) continue;
        switch (type) {
        case TV_OBJ_STRUCT_PTR: case TV_OBJ_CLASS_PTR:
            g_fields(p, type);
            break;
        case TV_OBJ_ARRAY_PTR: {
            tv_array* a = (tv_array*)p;
            if (!a->data || !a->isptr || a->esize != sizeof(void*)) break;
            elements = (const uintptr_t*)a->data;
            remaining = a->len;
        array_chunk:
            if (remaining > G_ARRAY_CHUNK) {
                size_t start = remaining - G_ARRAY_CHUNK;
                stk = g_defer_array(stk, &stk_len, &stk_cap, elements, start, soft);
                elements += start;
                remaining = G_ARRAY_CHUNK;
            }
            for (size_t i = 0; i < remaining; i++) G_CHILD(elements[i]);
            break;
        }
        case TV_OBJ_CLOSURE: {
            tv_closure* cl = (tv_closure*)p;
            if (!cl->ups) break;
            for (uint32_t i = 0; i < cl->envsize; i++) {
                if (cl->ptrf && !TV_CLOSURE_UPVAL_IS_PTR(cl->ptrf, i)) continue;
                G_PUSH(cl->ups[i].ptr, cl->ptrf != NULL);
            }
            break;
        }
        case TV_OBJ_COROUTINE: {
            tv_coroutine* co = (tv_coroutine*)p;
            G_PUSH(co->closure, 1);
            if (co->state != TV_COROUTINE_SUSPENDED && co->state != TV_COROUTINE_RUNNING) break;
            if (!co->regfile.regs) break;
            uint32_t hi = co->base_index + co->current_max_reg + 1;
            if (hi > co->regfile.capacity) hi = co->regfile.capacity;
            for (uint32_t i = 0; i < hi; i++) G_PUSH(co->regfile.regs[i].ptr, 0);
            break;
        }
        case TV_OBJ_PROC_HANDLE: {
            tv_proc_wrapper* w = (tv_proc_wrapper*)p;
            if (kind == G_READ && !with_results) {       /* the handle gives nothing; the giver's own data in its result is made ready */
                if (soft) break;
                G_LOCK();
                g_gift* hg = w->guard_gift ? g_gift_at(w->guard_gift) : NULL;
                if (hg && atomic_load(&hg->gen) == w->guard_gift_gen && hg->nforeign && !held) g_carry(core, hg, 0);
                G_UNLOCK();
                break;
            }
            if (atomic_load_explicit(&w->state, memory_order_acquire) == TV_PROC_WRAPPER_COMPLETED && w->result_is_ptr)
                G_PUSH(w->result.ptr, 1);
            break;
        }
        default: break;
        }
    }
    /* the stack goes back to the pool */
    for (int k = 0; stk && stk_cap <= G_STK_KEEP && k < 16; k++) {
        uintptr_t* none = NULL;
        if (atomic_compare_exchange_strong(&g_stk_pool[k], &none, stk)) stk = NULL;
    }
    if (stk) free(stk - 1);
    return count;
}


static inline int g_is_obj(void* root) {
    uintptr_t key = (uintptr_t)root;
    return key && !(key & (TVGC_CELL_BYTES - 1)) && (tvgc_in_cage(root) || tvgc_in_huge(root));
}

static void g_count(size_t walked) {
    if (!tv_guard_stats_on) return;
    atomic_fetch_add(&stat_shares, 1);
    atomic_fetch_add(&stat_objs, walked);
    if (walked > atomic_load(&stat_max)) atomic_store(&stat_max, walked);
    if (walked > 100) atomic_fetch_add(&stat_big, 1);
}

/* A few objects were un-frozen under a gift nobody read. They are frozen again, with what they reach
 * now; the rest is as the gift's walk left it. The lock is held on entry and on return; the walk
 * itself runs without it unless `held`. 0: the gift has to be walked from its root. */
static int g_repair(tv_core* core, uint32_t gi, tv_guard_reader reader, int held, size_t* walked) {
    g_gift* g = g_gift_at(gi);
    uint64_t me = G_REF(gi, atomic_load(&g->gen));
    uintptr_t from[G_THAW]; uint32_t from_at[G_THAW]; uint32_t nfrom = 0;
    uint32_t n = atomic_load(&g->nthawed);
    if (n > G_THAW) { atomic_store(&g->broken, 1); return 0; }
    for (uint32_t k = 0; k < n; k++) {
        void* x = (void*)atomic_load(&g->thawed[k]);
        uint32_t at = atomic_load(&g->thawed_at[k]);
        if (!g_is_obj(x)) continue;
        if (!acts_as_owner(core, x)) { atomic_store(&g->broken, 1); return 0; }      /* only its own arena and object are looked at */
        if (tvgc_in_cage(x) ? !live_cell(x) : !tvgc_huge_find(&core->gc->huge, x)) continue;      /* it died */
        tv_obj_header* h = (tv_obj_header*)x;
        if (!g_freezes(h->type)) continue;
        /* frozen and listed with a mark: pushed to in place, and changed in no other way since */
        if (h->_shared ? !(at && h->type == TV_OBJ_ARRAY_PTR) : !h->_reserved) continue;      /* another object lives there, or the entry is of a refused change */
        g_set* s = g_set_of(x);
        if (!s || !g_set_has(s, me)) continue;
        from_at[nfrom] = h->_shared ? at : 0;
        from[nfrom++] = (uintptr_t)x;
    }
    atomic_store(&g->pinned, 1);
    atomic_store(&g->nthawed, 0);
    uintptr_t keep_root = g->root;
    uint64_t walk_id; uint32_t base = g_walk_open(gi, &walk_id, 1);
    if (!held) tv_fastlock_unlock(&san_lock);
    *walked += g_walk(core, NULL, gi, reader, from, from_at, nfrom, held, base, walk_id);
    if (!held) g_take();
    g->root = keep_root;
    int ok = !(g->has_co || atomic_load(&g->broken) || atomic_load(&g->nthawed));
    if (ok) atomic_store(&g->valid, 1); else atomic_store(&g->broken, 1);
    atomic_store(&g->pinned, 0);
    return ok;
}

static inline void g_bulk_set(g_gift* g, uint32_t base, size_t froze);
/* A process is given a root. The lock is held on entry and on return; unless `held`, it is let go
 * while the walk goes over the giver's own objects. */
/* A process is given a root. The lock is held on entry. It is held on return when the result is 1;
 * 0: the give ended without it (a first walk: the records it touches after the walk are its own
 * until `pinned` is cleared). Unless `held`, the lock is let go while the walk goes over the giver's
 * own objects. */
static int g_give(tv_core* core, tv_guard_reader reader, uint64_t by, void* root, const uint32_t* pc, uint8_t kind, int held) {
    if (!g_is_obj(root) || g_leaf(root)) return 1;
    tv_obj_header* h = (tv_obj_header*)root;
    size_t walked = 0;
    if (h->type != TV_OBJ_COROUTINE && !acts_as_owner(core, root)) { g_cover(core, reader, root); g_count(0); return 1; }
    int stamped = g_stamped(h);
    if (stamped && h->type != TV_OBJ_COROUTINE) {           /* given before, and all of it still frozen: only the record is touched */
        g_set* s = g_set_of(root);
        uint32_t n = s ? atomic_load(&s->n) : 0;
        for (uint32_t k = 0; k < n; k++) {
            uint64_t r = g_set_ref(s, k);
            g_gift* g = g_gift_of(r);
            if (!g || g->kind != kind || g->shallow || g->root != (uintptr_t)root) continue;
            if (kind == G_READ && !atomic_load(&g->valid) && !atomic_load(&g->broken) && !atomic_load(&g->pinned)) {
                if (!g_repair(core, G_REF_IDX(r), reader, held, &walked)) break;
                if (g_gift_of(r) != g) break;
            }
            if (atomic_load(&g->open)) {            /* the owner gives it again: what it changed in place is seen from here */
                atomic_store(&g->open, 0);
                g_num_forget(core);
            }
            if (g_join(g, reader)) { g_count(walked); return 1; }
            break;
        }
    }
    /* data given before (its root carries a stamp) may well be given again: its gift is kept */
    uint32_t gi = g_gift_new(core, kind, held || stamped);
    g_gift* g = g_gift_at(gi);
    g->by = by;
    site_of(core, pc, &g->fn, &g->off);
    uint64_t walk_id; uint32_t base = g_walk_open(gi, &walk_id, 0);
    g_bulk_set(g, base, 0);
    g->root = (uintptr_t)root;
    /* The reader is noted before the walk: every other look at `pids` is made under the lock, and
     * the gift is pinned until its walk is done. */
    if (kind == G_READ) {
        if (g->npids == g->pids_cap) { size_t cap = g->pids_cap; g->pids = san_grow(g->pids, &cap, sizeof *g->pids); g->pids_cap = (uint32_t)cap; }
        g->pids[g->npids++] = reader;
        atomic_store(&g->dead, 0);
    }
    if (!held) tv_fastlock_unlock(&san_lock);
    size_t froze = g_walk(core, root, gi, reader, NULL, NULL, 0, held ? 5 : 0, base, walk_id);
    walked += froze;
    /* What is written below is read by others only once `pinned` is clear (g_queue_look, g_recent,
     * g_base_free) or by the owner itself (g_bulk, g_shape); `valid` and `broken` are atomics. */
    g_bulk_set(g, base, froze);
    /* a coroutine under it: every later reader is checked again. An object of it un-frozen while the
     * walk ran (a child this process runs in place): it is walked again too. */
    int whole = !g->has_co && !atomic_load(&g->nthawed) && !atomic_load(&g->broken);
    atomic_store(&g->valid, (uint8_t)whole);
    if (!whole) atomic_store(&g->broken, 1);
    atomic_store(&g->pinned, 0);
    g_count(walked);
    return held;
}

static void probe_report(void);
static void g_breach(tv_core* core, void* obj, const char* what, const uint32_t* pc, g_gift* g, uint64_t rd) {
    char at[160], from[160];
    uint32_t fn, off;
    uint64_t me = self_pid(core);
    (void)obj;
    site_of(core, pc, &fn, &off);
    site_name(core->program, fn, off, at, sizeof at);
    if (!g)
        fprintf(stderr, "SHARE-GUARD: process %llu changed the shape of %s at %s, owned by another process\n", (unsigned long long)me, what, at);
    else if (g->kind == G_FROZEN)
        fprintf(stderr, "SHARE-GUARD: process %llu changed the shape of %s at %s, a frozen final value of owner "
                "process %llu\n", (unsigned long long)me, what, at, (unsigned long long)g->by);
    else if (g->kind == G_GLOBAL || rd == SAN_ALL)
        fprintf(stderr, "SHARE-GUARD: process %llu changed the shape of %s at %s, reached by a global while other "
                "processes live\n", (unsigned long long)me, what, at);
    else {
        site_name(core->program, g->fn, g->off, from, sizeof from);
        fprintf(stderr, "SHARE-GUARD: process %llu changed the shape of %s at %s while process %llu may read it "
                "(given at %s, by process %llu)\n", (unsigned long long)me, what, at,
                (unsigned long long)rd, from, (unsigned long long)g->by);
    }
    probe_report();
    fflush(stdout);
    fflush(stderr);
    _Exit(TV_EXIT_SHARE_GUARD);
}

static inline void g_bulk_set(g_gift* g, uint32_t base, size_t froze) {
    g->base_slot = base; g->base_gen = atomic_load(&g_set_at(base)->gen);
    g->bulk_at = froze >= 64 ? (uint32_t)(froze / 8) : 0;        /* small gifts: one by one is cheaper than a pass */
}

/* Many objects of a gift nobody reads have been un-frozen one by one. The gift is no longer whole
 * and cannot be joined, so the rest of what it alone holds is un-frozen now, in one pass from its
 * root. An object that carries any other set stays as it is, and so does what is under it. */
/* The stack of the pass below; it runs under the lock, and keeps the stack for the next pass. */
static uintptr_t* g_bulk_stk;
static size_t g_bulk_cap;
/* An element of an array of references, in an arena the pass found to be its own: one with no shape
 * is passed over, and a number array is un-frozen here, as the pop below would. */
#define G_BULK_CHILD(v) do { \
    uintptr_t cv_ = (uintptr_t)(v); \
    if (cv_ && !(cv_ & (TVGC_CELL_BYTES - 1)) && (G_KNOWN(cv_) || ((void*)(cv_ & TVGC_ARENA_MASK_C) != not_own \
            && tvgc_in_cage((void*)cv_) && g_own_arena_or(core, G_READ, (void*)cv_, last_arena, &not_own)))) { \
        tv_obj_header* ch_ = (tv_obj_header*)cv_; \
        uint8_t ct_ = ch_->type; \
        if (G_NOSHAPE(ct_)) break; \
        if (ct_ == TV_OBJ_ARRAY) { \
            if ((ch_->_shared || ch_->_reserved) && atomic_load_explicit(g_slot(ch_), memory_order_relaxed) == slot && g_gen(ch_) == gen) { \
                if (ch_->_shared) g_unfreeze(ch_); \
                ch_->_reserved = 0; \
            } \
            break; \
        } \
        if (stk_len == stk_cap) stk = g_stk_grow(stk, &stk_cap); \
        stk[stk_len++] = cv_ | G_OWN_TAG; \
        break; \
    } \
    G_PUSH(cv_, 1); \
} while (0)
static void g_bulk(tv_core* core, uint64_t ref) {
    g_take();
    g_gift* g = g_gift_of(ref);
    if (!g || !atomic_load(&g->dead) || atomic_load(&g->valid) || !g->root || !g->base_slot) { tv_fastlock_unlock(&san_lock); return; }
    const uint32_t slot = g->base_slot; const uint16_t gen = g->base_gen;
    g_set* bs = g_set_at(slot);
    if (!bs || atomic_load(&bs->gen) != gen) { tv_fastlock_unlock(&san_lock); return; }
    uintptr_t* stk = g_bulk_stk; size_t stk_len = 0, stk_cap = g_bulk_cap; uintptr_t soft = 0;
    void* last_arena[2] = G_KNOWN_INIT; void* not_own = (void*)(uintptr_t)1;
    G_PUSH(g->root, 1);
    while (stk_len) {
        uintptr_t raw = stk[--stk_len];
        const uintptr_t* elements;
        size_t remaining;
        if (raw & G_ARRAY_TAG) {
            remaining = stk[--stk_len];
            elements = (const uintptr_t*)stk[--stk_len];
            goto array_chunk;
        }
        void* p = (void*)(raw & ~G_OWN_TAG);
        tv_obj_header* h = (tv_obj_header*)p;
        if (!(raw & G_OWN_TAG) && !(tvgc_in_cage(p) && G_KNOWN(p))) {       /* the owner first: only its own object is looked at */
            if (!tvgc_in_cage(p)) { if (!acts_as_owner(core, p)) continue; }
            else if (!g_own_arena(core, G_READ, p, last_arena)) continue;
        }
        uint8_t type = h->type;
        if (!(h->_shared || h->_reserved) || type == TV_OBJ_PROC_HANDLE) continue;      /* never stamped, or passed already */
        if (atomic_load_explicit(g_slot(p), memory_order_relaxed) != slot || g_gen(p) != gen) continue;
        if (h->_shared) g_unfreeze(p);
        h->_reserved = 0;                        /* the pass was here; the gift is walked from its root, so no note is needed */
        switch (type) {
        case TV_OBJ_STRUCT_PTR: {
            tv_struct* st = (tv_struct*)p;
            if (!st->data) break;
            for (uint32_t i = 0; i < st->nfields; i++)
                if ((st->ptrbm[i >> 3] >> (i & 7)) & 1) G_PUSH(st->data[i], 1);
            break;
        }
        case TV_OBJ_ARRAY_PTR: {
            tv_array* a = (tv_array*)p;
            if (!a->data || !a->isptr || a->esize != sizeof(void*)) break;
            elements = (const uintptr_t*)a->data;
            remaining = a->len;
        array_chunk:
            if (remaining > G_ARRAY_CHUNK) {
                size_t start = remaining - G_ARRAY_CHUNK;
                stk = g_defer_array(stk, &stk_len, &stk_cap, elements, start, 0);
                elements += start;
                remaining = G_ARRAY_CHUNK;
            }
            for (size_t i = 0; i < remaining; i++) G_BULK_CHILD(elements[i]);
            break;
        }
        case TV_OBJ_CLASS_PTR: {
            tv_class* c = (tv_class*)p;
            if (!c->data || !c->ptrbm || !c->foffset) break;
            for (uint32_t i = 0; i < c->nfields; i++)
                if ((c->ptrbm[i >> 6] >> (i & 63)) & 1ull) G_PUSH(*(uintptr_t*)(c->data + c->foffset[i]), 1);
            break;
        }
        case TV_OBJ_CLOSURE: {
            tv_closure* cl = (tv_closure*)p;
            if (!cl->ups) break;
            for (uint32_t i = 0; i < cl->envsize; i++) {
                if (cl->ptrf && !TV_CLOSURE_UPVAL_IS_PTR(cl->ptrf, i)) continue;
                G_PUSH(cl->ups[i].ptr, cl->ptrf != NULL);
            }
            break;
        }
        default: break;
        }
    }
    if (stk_cap > G_STK_KEEP) {
        free(stk - 1);
        stk = NULL;
        stk_cap = 0;
    }
    g_bulk_stk = stk; g_bulk_cap = stk_cap;
    atomic_store(&g->broken, 1);
    tv_fastlock_unlock(&san_lock);
}

/* A change of shape of a frozen object: it ends the program while another process may read the
 * object; otherwise the owner un-freezes it. */
static void g_shape(tv_core* core, void* obj, const char* what, const uint32_t* pc) {
    tv_obj_header* h = (tv_obj_header*)obj;
    if (!h->_shared) return;
    tv_check_pending_adoption(core);             /* a result it awaited is its own from here */
    int mine = acts_as_owner(core, obj);
    if (mine) {                                  /* no reader left on any gift that holds it: no lock is taken */
        uint32_t slot = atomic_load(g_slot(obj));
        g_set* s = slot ? g_set_at(slot) : NULL;
        uint64_t refs[G_INL]; uint32_t n = 0; int quick = 1;
        if (s) {
            uint16_t gen = atomic_load(&s->gen);
            if (gen == g_gen(obj)) {
                n = atomic_load(&s->n);
                if (n > G_INL) quick = 0;
                else {
                    for (uint32_t k = 0; k < n; k++) refs[k] = atomic_load(&s->inl[k]);
                    if (atomic_load(&s->gen) != gen || atomic_load(&s->n) != n) quick = 0;
                }
            }
        }
        for (uint32_t k = 0; quick && k < n; k++) { g_gift* g = g_gift_of(refs[k]); if (g && !atomic_load(&g->dead)) quick = 0; }
        if (quick) {
            /* a reader that joins meanwhile sets `dead` to 0 and then looks at `valid`; this side
             * clears `valid` and then looks at `dead`: one of the two sees the other */
            uint32_t nth = 0; g_gift* one = NULL;
            for (uint32_t k = 0; k < n; k++) { g_gift* g = g_gift_of(refs[k]); if (g) { nth = g_note_thaw(g, G_REF_GEN(refs[k]), obj, 0); one = g; } }
            for (uint32_t k = 0; quick && k < n; k++) { g_gift* g = g_gift_of(refs[k]); if (g && !atomic_load(&g->dead)) quick = 0; }
            if (quick) {
                g_unfreeze(obj);
                if (n == 1 && one && nth && nth == one->bulk_at) g_bulk(core, refs[0]);
                return;
            }
        }
    }
    g_take();
    g_set* s = g_set_of(obj);
    uint32_t n = s ? atomic_load(&s->n) : 0;
    int kept = 0;
    for (uint32_t k = 0; k < n; k++) {
        g_gift* g = g_gift_of(g_set_ref(s, k));
        if (!g) continue;
        if (g->kind == G_GLOBAL && core->runtime
                && atomic_load_explicit(&((tv_runtime*)core->runtime)->live_count, memory_order_relaxed) < 2) { kept = 1; continue; }
        if (g->kind >= G_GLOBAL) g_breach(core, obj, what, pc, g, SAN_ALL);
        g_gift_purge(g);
        int has_me = 0;
        for (uint32_t j = 0; j < g->npids; j++) {
            if (is_self(core, g->pids[j].pid)) { has_me = 1; continue; }
            g_breach(core, obj, what, pc, g, g->pids[j].pid);
        }
        if (has_me && !mine) { kept = 1; continue; }
        if (has_me && g->kind == G_HOLD) {       /* a result it awaited before the heap was its own: it needs no mark on what is its own */
            g->npids = 0;
            atomic_store(&g->dead, 1);
        }
    }
    if (!mine) g_breach(core, obj, what, pc, NULL, 0);
    for (uint32_t k = 0; k < n; k++) {           /* the next reader of these roots freezes it again */
        uint64_t r = g_set_ref(s, k);
        g_gift* g = g_gift_of(r);
        if (g && g->kind < G_GLOBAL) g_note_thaw(g, G_REF_GEN(r), obj, kept);
    }
    if (kept) {
        if (h->type == TV_OBJ_ARRAY || h->type == TV_OBJ_ARRAY_PTR) {    /* it stays frozen and changes: the room it had is given up */
            tv_array* a = (tv_array*)obj;
            if (a->_pad_ext) {
                if (core->gc && !(a->ext_flags & (TV_ARRAY_EXT_BUFRING | TV_ARRAY_EXT_PACKET)))
                    tv_arr_data_uncount(core->gc, (size_t)(tv_array_real_cap(a) - a->cap) * a->esize);
                a->_pad_ext = 0; a->bufring_buf_id = 0; a->bufring_worker = 0;
            }
        }
    } else g_unfreeze(obj);
    tv_fastlock_unlock(&san_lock);
}

/* A push into a frozen array of references that no process reads any more. The array is not
 * un-frozen: the push is made here, into the room it had, and the array stays frozen. Each gift on
 * it lists it with the length it had before the first such push (`thawed_at`). Any other change of
 * a frozen array comes to the guard and un-freezes it, so the slots below that length hold what the
 * gift's walk saw, and the next give walks only the slots above it (g_repair).
 * A push here costs a call and the lock. Past 16 + length/8 such pushes, or with no room left, the
 * array is un-frozen as for any change, and the next give walks all of it. */
static inline uint64_t g_room(const tv_array* a) { return (uint64_t)a->bufring_buf_id | ((uint64_t)a->bufring_worker << 16); }
static inline int g_push_fits(const tv_array* a) {
    return a->header.type == TV_OBJ_ARRAY_PTR && a->isptr && a->esize == sizeof(void*) && !a->nullbm && !a->ext_flags
        && a->_pad_ext == 1 && a->cap == a->len && g_room(a) && a->data && a->len < UINT32_MAX - 1;
}
/* The lock is held, and the array is the process's own. 1: pushed. */
static int g_push_here(tv_array* a, uint64_t v) {
    uint64_t len = a->len, room = g_room(a);
    g_set* s = g_set_of(a);
    uint32_t n = s ? atomic_load(&s->n) : 0;
    enum { PUSH_LIMIT = 255 };
    if (n > PUSH_LIMIT) return 0;
    g_gift* gs[PUSH_LIMIT]; int8_t at[PUSH_LIMIT]; uint32_t ng = 0;
    for (uint32_t k = 0; k < n; k++) {
        g_gift* g = g_gift_of(g_set_ref(s, k));
        if (!g) continue;
        if (g->kind != G_READ || g->shallow || atomic_load(&g->broken) || !g_gift_purge(g)) return 0;
        uint32_t nt = atomic_load(&g->nthawed); int idx = -1;
        for (uint32_t j = 0; j < nt && j < G_THAW; j++) if (atomic_load(&g->thawed[j]) == (uintptr_t)a) { idx = (int)j; break; }
        if (idx < 0) { if (nt >= G_THAW) return 0; }
        else {
            uint32_t m1 = atomic_load(&g->thawed_at[idx]);
            if (!m1) return 0;                   /* listed to be walked whole */
            uint64_t m = m1 - 1;
            if (len < m || len - m >= 16 + m / 8) return 0;
        }
        gs[ng] = g; at[ng] = (int8_t)idx; ng++;
    }
    if (!ng) return 0;
    for (uint32_t k = 0; k < ng; k++) {
        g_gift* g = gs[k];
        atomic_store(&g->valid, 0);
        if (at[k] >= 0) continue;
        uint32_t i = atomic_fetch_add(&g->nthawed, 1);
        atomic_store(&g->thawed_at[i], (uint32_t)len + 1);
        atomic_store(&g->thawed[i], (uintptr_t)a);
    }
    ((uint64_t*)a->data)[len] = v;
    room--;
    a->bufring_buf_id = (uint16_t)room; a->bufring_worker = (uint16_t)(room >> 16);
    a->len = len + 1; a->cap = len + 1;
    return 1;
}

/* Without the lock: no gift on the array rules the push out. Only atomics are read; the answer is
 * a hint, which g_push_here checks again under the lock. */
static int g_push_may(tv_array* a) {
    g_set* s = g_set_of(a);
    uint32_t n = s ? atomic_load(&s->n) : 0;
    if (!n) return 0;
    if (n > G_INL) return 1;
    for (uint32_t k = 0; k < n; k++) {
        g_gift* g = g_gift_of(atomic_load(&s->inl[k]));
        if (g && (!atomic_load(&g->here) || atomic_load(&g->broken))) return 0;
    }
    return 1;
}

/* A second push since the mark, without the lock: every gift on the array lists it with a mark and
 * is not whole. A gift that is not whole takes no reader (g_join), and only this process, the owner,
 * makes one whole again, at its next give. So no reader came since the first push, which found none.
 * Only atomics of the records are read; a record given to another gift meanwhile changes its
 * generation, which is looked at last. 1: pushed. */
static int g_push_again(tv_array* a, uint64_t v) {
    uint64_t len = a->len, room = g_room(a);
    g_set* s = g_set_of(a);
    uint32_t n = s ? atomic_load(&s->n) : 0, seen = 0;
    if (!n || n > G_INL) return 0;
    for (uint32_t k = 0; k < n; k++) {
        uint64_t r = atomic_load(&s->inl[k]);
        g_gift* g = g_gift_of(r);
        if (!g) continue;
        if (!atomic_load(&g->here) || atomic_load(&g->valid) || atomic_load(&g->broken)) return 0;
        uint32_t nt = atomic_load(&g->nthawed), m1 = 0;
        for (uint32_t j = 0; j < nt && j < G_THAW; j++) if (atomic_load(&g->thawed[j]) == (uintptr_t)a) { m1 = atomic_load(&g->thawed_at[j]); break; }
        if (!m1) return 0;
        uint64_t m = m1 - 1;
        if (len < m || len - m >= 16 + m / 8) return 0;
        if (atomic_load(&g->gen) != G_REF_GEN(r)) return 0;
        seen++;
    }
    if (!seen) return 0;
    ((uint64_t*)a->data)[len] = v;
    room--;
    a->bufring_buf_id = (uint16_t)room; a->bufring_worker = (uint16_t)(room >> 16);
    a->len = len + 1; a->cap = len + 1;
    return 1;
}

/* A push or a pop on a frozen array of numbers that no process reads. The array stays frozen and
 * its gifts stay whole for their owner: the buffer does not move, the slots below the length do not
 * change, and the array holds no reference, so nothing a walk looked at is different. When the owner
 * gives the root again it joins the gift and touches no object; the reader sees the new length.
 * The room the array had when it was frozen is kept as for any frozen array (g_freeze): a push takes one slot of
 * it, a pop gives one back.
 *
 * The first such change after a give takes the lock: the readers that ended leave the gifts, and
 * with none left each gift on the array is made `open`. A process that is not the owner never joins
 * an open gift (g_join), as it never joins a gift that is not whole; only the owner closes it, at its
 * next give of the root, under the lock. So while every gift on the array is open, no reader can have
 * come since the lock, and the next changes read only the stamp, the set and their gifts: no lock,
 * no fence. What they wrote is seen by the next reader through the lock that its give takes.
 * The process keeps the stamps of the last two arrays it found so (tv_guard_num_quick) until it
 * closes a gift (g_num_forget).
 *
 * g_num_open, without the lock: every gift on the array is open. A gift whose record went to another
 * gift meanwhile names nothing: nobody can join it. */
static inline int g_num_open(tv_array* a) {
    uint32_t slot = atomic_load_explicit(g_slot(a), memory_order_relaxed);
    g_set* s = slot ? g_set_at(slot) : NULL;
    if (!s) return 0;
    uint16_t gen = atomic_load_explicit(&s->gen, memory_order_relaxed);
    if (gen != g_gen(a)) return 0;
    uint32_t n = atomic_load_explicit(&s->n, memory_order_relaxed), seen = 0;
    if (!n || n > G_INL) return 0;
    for (uint32_t k = 0; k < n; k++) {
        uint64_t r = atomic_load_explicit(&s->inl[k], memory_order_relaxed);
        g_gift* g = g_gift_at(G_REF_IDX(r));
        if (!g || atomic_load_explicit(&g->gen, memory_order_relaxed) != G_REF_GEN(r)) continue;
        if (!atomic_load_explicit(&g->open, memory_order_relaxed)) return 0;
        seen++;
    }
    return seen != 0 && atomic_load_explicit(&s->gen, memory_order_relaxed) == gen;
}
/* The lock is held: every gift on the array is a reader's gift whose readers have all ended. Each
 * is made open. */
static int g_num_locked(tv_array* a) {
    g_set* s = g_set_of(a);
    uint32_t n = s ? atomic_load(&s->n) : 0, seen = 0;
    for (uint32_t k = 0; k < n; k++) {
        g_gift* g = g_gift_of(g_set_ref(s, k));
        if (!g) continue;
        if (!atomic_load(&g->here) || !g_gift_purge(g)) return 0;
        seen++;
    }
    for (uint32_t k = 0; seen && k < n; k++) { g_gift* g = g_gift_of(g_set_ref(s, k)); if (g) atomic_store(&g->open, 1); }
    return seen != 0;
}
/* 1: made, the array still frozen. 0: the guard decides as for any change (g_shape). */
static inline int g_num_keep(tv_core* core, tv_array* a, int push, uint64_t v, uint64_t* out, int adopt) {
    if (!core || !core->owner_process) return 0;
    if (adopt) tv_check_pending_adoption(core);  /* a result it awaited is its own from here */
    if (!tv_guard_num_fits(core, a, push)) return 0;     /* its own heap only; a huge array is un-frozen as for any change */
    tv_process* me = (tv_process*)core->owner_process;
    uint64_t key = tv_guard_num_key(a);
    if (!key) return 0;
    if (key == me->guard_open_key[0] || key == me->guard_open_key[1]) { tv_guard_num_change(a, push, v, out); return 1; }
    int ok = g_num_open(a);
    if (!ok) {
        g_take();
        ok = g_num_locked(a);
        if (ok) tv_guard_num_change(a, push, v, out);
        tv_fastlock_unlock(&san_lock);
    } else tv_guard_num_change(a, push, v, out);
    if (ok) { me->guard_open_key[1] = me->guard_open_key[0]; me->guard_open_key[0] = key; }
    return ok;
}

TV_GUARD_WARM int tv_guard_pop(tv_core* core, tv_array* a, uint64_t* out) {
    return a->header._shared && g_num_keep(core, a, 0, 0, out, 1);
}

/* The assembler's push found no room in a frozen array (->push_full): called without the
 * instruction's state saved, so nothing else is done here. 1: made, the array still frozen. 0:
 * nothing changed; the instruction goes to C. */
int tv_guard_push_asm(tv_core* core, tv_array* a, uint64_t v) {
    if (tv_guard_num_quick(core, a, 1, v, NULL)) return 1;
    return a->header.type == TV_OBJ_ARRAY && g_num_keep(core, a, 1, v, NULL, 0);
}

TV_GUARD_WARM int tv_guard_push(tv_core* core, tv_array* a, uint64_t v, const uint32_t* pc) {
    if (a && a->header._shared && a->header.type == TV_OBJ_ARRAY && g_num_keep(core, a, 1, v, NULL, 1)) return 1;
    if (a && core && core->owner_process && a->header._shared && g_push_fits(a) && g_push_may(a)) {
        tv_check_pending_adoption(core);         /* a result it awaited is its own from here */
        if (owned_by(core, a)) {                 /* its own heap only: the barrier below is this heap's */
            int done = g_push_again(a, v);
            if (!done) {
                g_take();
                done = g_push_here(a, v);
                tv_fastlock_unlock(&san_lock);
            }
            if (done) { tvgc_barrier_slow(core->gc, a); return 1; }
        }
    }
    tv_guard_shape(core, a, "an array (push)", pc);
    return 0;
}

/* What a process returns is frozen at its end, under a gift with no reader yet. */
static void g_hold(tv_process* proc) {
    void* result = (void*)proc->result.ptr;
    tv_proc_wrapper* w = proc->wrapper;
    if (w) { w->guard_pure = 1; w->guard_gift = 0; }
    if (!w || !g_is_obj(result) || ((tv_obj_header*)result)->type == TV_OBJ_STRING) return;
    if (g_leaf(result)) { w->guard_pure = (uint8_t)g_strictly_own(&proc->core, result); return; }
    g_take();
    uint32_t gi = g_gift_new(&proc->core, G_HOLD, 1);
    g_gift* g = g_gift_at(gi);
    g->by = proc->public_pid;
    uint64_t walk_id; uint32_t base = g_walk_open(gi, &walk_id, 0);
    g_bulk_set(g, base, 0);
    tv_fastlock_unlock(&san_lock);
    size_t froze = g_walk(&proc->core, result, gi, tv_guard_identity(proc), NULL, NULL, 0, 0, base, walk_id);
    /* Without the lock: the gift stays pinned until the handle is collected, and the handle's fields
     * are read only once the end of this process is published. */
    g_bulk_set(g, base, froze);
    atomic_store(&g->valid, 1);
    w->guard_pure = (uint8_t)(g->nforeign == 0);
    w->guard_gift = gi; w->guard_gift_gen = atomic_load(&g->gen);
}


/* The handle that names a result's gift was collected. Nobody can await the result any more: the gift
 * goes back at the next g_gift_new if nobody reads it and nobody joined it since (g_gone_take). */
void tv_guard_handle_gone(tv_proc_wrapper* w) {
    if (!w->guard_gift) return;
    uint32_t i = w->guard_gift;
    g_gift* g = g_gift_at(i);
    w->guard_gift = 0;
    if (!g || atomic_load(&g->gen) != w->guard_gift_gen) return;
    uint32_t h = atomic_load_explicit(&g_gone.head, memory_order_relaxed);
    do g->next = h; while (!atomic_compare_exchange_weak_explicit(&g_gone.head, &h, i, memory_order_release, memory_order_relaxed));
}

/* Under the lock: each gift in the list goes back if nobody reads it and nobody joined it after its
 * walk; otherwise it goes into the list of g_queue_look, unpinned. */
static void g_gone_take(tv_core* core) {
    uint32_t i = atomic_exchange_explicit(&g_gone.head, 0, memory_order_acquire);
    while (i) {
        g_gift* g = g_gift_at(i);
        uint32_t next = g->next;
        atomic_store(&g->pinned, 0);
        if (!g->sticky && g_gift_purge(g)) g_gift_drop(g, i);
        else { g_queue_look(core); g_queue_add(i); }
        i = next;
    }
}

/* An await: the awaiter reads the result. Nothing is walked: the maker's walk left the list of what
 * is not its own. */
static void g_await(tv_core* core, void* result, tv_proc_wrapper* w) {
    if (!w || !w->guard_gift) {
        if (g_is_obj(result) && !g_leaf(result) && !acts_as_owner(core, result)) {
            if (core->owner_process) ((tv_process*)core->owner_process)->guard_reader = 1;
            g_take();
            g_cover(core, g_self(core), result);
            tv_fastlock_unlock(&san_lock);
        }
        return;
    }
    tv_guard_reader me = g_self(core);
    if (core->owner_process) ((tv_process*)core->owner_process)->guard_reader = 1;
    g_take();
    g_gift* g = g_gift_at(w->guard_gift);
    if (g && atomic_load(&g->gen) == w->guard_gift_gen) {
        int whole = 1;
        if (g->root && !acts_as_owner(core, (void*)g->root)) {
            if (g->has_co) g_stop(G_STOP_CO, me.pid);
            if (g_join_one(g, me) == G_JOIN_FAILED) g_stop(G_STOP_FOREIGN, me.pid);
        } else whole = atomic_load(&g->valid) != 0;      /* its own, and changed since: it holds what its owner put there */
        if (whole && g->nforeign) g_carry(core, g, 1);
        for (uint32_t i = 0; whole && i < g->nforeign; i++) g_cover(core, me, (void*)g->foreign[i]);
    }
    tv_fastlock_unlock(&san_lock);
}

void tv_san_share(tv_core* core, const tv_process* reader, void* root, const uint32_t* pc) {
    if (!root) return;
    g_take();
    if (tv_guard_on) { if (g_give(core, reader ? tv_guard_identity(reader) : g_all, self_pid(core), root, pc, G_READ, 0)) tv_fastlock_unlock(&san_lock); return; }
    share(core, reader ? reader->public_pid : 0, self_pid(core), SAN_READ, root, pc);
    tv_fastlock_unlock(&san_lock);
}

void tv_san_share_owner(tv_core* core, const tv_proc_wrapper* owner, void* thunk, const uint32_t* pc) {
    if (!thunk || owner->pid == TV_PID_NONE) return;
    g_take();
    if (tv_guard_on) {
        tv_guard_reader r = { owner->public_pid, &((tv_runtime*)core->runtime)->pid_table.guard_ended[owner->pid] };
        if (!tv_guard_ended_get(r.pid, r.slot) && !g_give(core, r, self_pid(core), thunk, pc, G_READ, 0)) return;
    } else if (!is_dead(owner->public_pid)) share(core, owner->public_pid, self_pid(core), SAN_READ, thunk, pc);
    tv_fastlock_unlock(&san_lock);
}

void tv_san_publish(tv_core* core, void* value, const uint32_t* pc) {
    if (!value) return;
    g_take();
    if (tv_guard_on) { if (g_give(core, g_all, self_pid(core), value, pc, G_GLOBAL, 0)) tv_fastlock_unlock(&san_lock); return; }
    share(core, SAN_ALL, self_pid(core), SAN_GLOBAL, value, pc);
    tv_fastlock_unlock(&san_lock);
}

static int owned_by(tv_core* core, void* p) {
    if (tvgc_in_cage(p)) {
        tvgc_arena* a = (tvgc_arena*)tvgc_arena_of(p);
        void* owner = atomic_load_explicit(&a->owner, memory_order_relaxed);
        if (owner == (void*)core->gc) return 1;
        if (!atomic_load_explicit(&core->adoption_queue, memory_order_relaxed)) return 0;
        tv_check_pending_adoption(core);         /* take over what waits for this process, then look again */
        return atomic_load_explicit(&a->owner, memory_order_relaxed) == (void*)core->gc;
    }
    if (tvgc_in_huge(p)) {
        if (tvgc_huge_find(&core->gc->huge, p)) return 1;
        tv_check_pending_adoption(core);
        return tvgc_huge_find(&core->gc->huge, p) != NULL;
    }
    return 1;
}

void tv_guard_result(tv_core* core, void* result, const uint32_t* pc, void* handle, int pure) {
    if (!result || !(tvgc_in_cage(result) || tvgc_in_huge(result))) return;
    /* The process that started the child (the handle is its own object) takes the result over. If
     * all of it was made by the child, nobody else's object is in it, and it needs no mark on what
     * is its own. */
    if (pure && handle && tvgc_in_cage(handle) && tvgc_resolve(core->gc, handle)) return;
    (void)pc;
    g_await(core, result, (tv_proc_wrapper*)handle);
}

void tv_san_result(tv_core* core, void* result, const uint32_t* pc) {
    if (!result) return;
    if (!tv_guard_on) {
        if (tvgc_in_cage(result)) {
            if (tvgc_resolve(core->gc, result)) return;
        } else if (!tvgc_in_huge(result) || tvgc_huge_find(&core->gc->huge, result)) {
            return;
        }
    } else if (!(tvgc_in_cage(result) || tvgc_in_huge(result))) return;
    /* under the guard also when the result is its own: it may hold objects of other processes */
    if (core->owner_process) ((tv_process*)core->owner_process)->guard_reader = 1;
    tv_san_share(core, core->owner_process, result, pc);
}

static uint64_t owner_pid(void* p) {
    if (!tvgc_in_cage(p)) return SAN_ALL;
    tvgc_arena* a = (tvgc_arena*)tvgc_arena_of(p);
    tvgc* gc = atomic_load_explicit(&a->owner, memory_order_relaxed);
    if (!gc || !gc->core || !gc->core->owner_process) return SAN_ALL;
    return ((tv_process*)gc->core->owner_process)->public_pid;
}

static void hit(void) {
    fflush(stdout);
    fflush(stderr);
    _Exit(TV_EXIT_SHARE_RACE);
}

void tv_san_write(tv_core* core, void* obj, const char* what, const uint32_t* pc) {
    if (!obj || !core->owner_process) return;
    uint64_t me = self_pid(core);
    char at[160], from[160];
    if (atomic_load_explicit(&san_marked, memory_order_relaxed)) {
        g_take();
        san_obj* o = obj_live((uintptr_t)obj, 0);
        for (uint32_t i = 0; o && i < o->n; i++) {
            san_mark* m = &o->m[i];
            if (m->kind == SAN_READ && m->reader == me) continue;
            if (m->kind == SAN_GLOBAL && core->runtime
                    && atomic_load_explicit(&((tv_runtime*)core->runtime)->live_count,
                                            memory_order_relaxed) < 2) continue;
            uint32_t fn, off;
            site_of(core, pc, &fn, &off);
            site_name(core->program, fn, off, at, sizeof at);
            site_name(core->program, m->fn, m->off, from, sizeof from);
            if (m->kind == SAN_READ)
                fprintf(stderr, "SHARE-RACE: process %llu wrote %s at %s while process %llu may read it "
                        "(marked at %s, by process %llu)\n", (unsigned long long)me, what, at,
                        (unsigned long long)m->reader, from, (unsigned long long)m->by);
            else if (m->kind == SAN_FROZEN)
                fprintf(stderr, "SHARE-RACE: process %llu wrote %s at %s, a frozen final value of owner "
                        "process %llu\n", (unsigned long long)me, what, at, (unsigned long long)m->by);
            else
                fprintf(stderr, "SHARE-RACE: process %llu wrote %s at %s, reached by a global while other "
                        "processes live (marked at %s)\n", (unsigned long long)me, what, at, from);
            hit();
        }
        tv_fastlock_unlock(&san_lock);
    }
    if (owned_by(core, obj)) return;
    uint32_t fn, off;
    site_of(core, pc, &fn, &off);
    site_name(core->program, fn, off, at, sizeof at);
    uint64_t owner = owner_pid(obj);
    if (owner == SAN_ALL)
        fprintf(stderr, "SHARE-RACE: process %llu wrote %s at %s, owned by another process\n",
                (unsigned long long)me, what, at);
    else
        fprintf(stderr, "SHARE-RACE: process %llu wrote %s at %s, owned by process %llu\n",
                (unsigned long long)me, what, at, (unsigned long long)owner);
    hit();
}

static void drop_reader(uint64_t reader) {
    san_reader* r = map_find(&readers, (uintptr_t)(reader + 1));
    if (!r) return;
    for (uint32_t i = 0; i < r->n; i++) {
        san_obj* o = map_find(&objs, r->objs[i]);
        if (!o) continue;
        uint32_t k = 0;
        for (uint32_t j = 0; j < o->n; j++)
            if (o->m[j].reader != reader) o->m[k++] = o->m[j];
        o->n = k;
        if (!k) {
            atomic_fetch_sub_explicit(&san_marked, 1, memory_order_relaxed);
            free(o->m);
            map_del(&objs, o);
        }
    }
    free(r->objs);
    map_del(&readers, r);
}

void tv_san_end(tv_process* proc, int status) {
    if (!proc) return;
    if (tv_guard_on) {
#ifdef TV_CHAOS_HOOKS
        /* Keep the child's reader marks live while its parent can run. */
        if (proc->parent && (proc->guard_reader || proc->guard_nkids || proc->result_is_ptr))
            tv_chaos_delay();
#endif
        /* What it returns may be awaited by several processes: its shape changes trap from now on,
         * whoever holds it. */
        if (status == TV_RUN_OK && proc->result_is_ptr && proc->result.ptr && proc->guard_plain) {
            /* proven at compile time: only its starter sees the result, and all of it is that one's
             * own or something that one could already reach */
            if (proc->wrapper) { proc->wrapper->guard_pure = 1; proc->wrapper->guard_gift = 0; }
        } else if (status == TV_RUN_OK && proc->result_is_ptr && proc->result.ptr) g_hold(proc);
        /* the final value of a `shared spawn` owner is frozen for good; while this process still counts
         * as a reader of what it was given */
        if (status == TV_RUN_OK && proc->result_is_ptr && proc->result.ptr && atomic_load_explicit(&proc->owned_mb, memory_order_relaxed)) {
            g_take();
            if (g_give(&proc->core, g_all, proc->public_pid, (void*)proc->result.ptr, NULL, G_FROZEN, 0)) tv_fastlock_unlock(&san_lock);
        }
        /* It was started without marks: its end is told first; if its parent is ending right now,
         * that one may be reading this record, and this one waits for it. */
        if (proc->guard_bare) {
            proc->guard_bare = 0;
            tv_guard_ended_set(proc->public_pid, tv_guard_identity(proc).slot);
            if (proc->parent && atomic_load(&proc->parent->guard_dying)) tv_guard_bare_wait();
        }
        /* It ends while children it started without marks still run (it failed or was killed before
         * its await). Whoever holds their data may now go on, so each of them gets, now, the marks
         * it would have got at its start (spec 3.10.2: descendants extend the lifetime). */
        tv_guard_trim_kids(proc);
        if (proc->guard_nkids) {
            atomic_store(&proc->guard_dying, 1);
            g_take();
            for (uint32_t k = 0; k < proc->guard_nkids; k++) {
                tv_guard_reader r = proc->guard_kids[k].reader;
                if (tv_guard_ended_get(r.pid, r.slot)) continue;
                tv_process* c = proc->guard_kids[k].proc;
                for (uint32_t i = 0; i < c->guard_nroots; i++)
                    g_give(&proc->core, r, proc->public_pid, c->guard_roots[i], NULL, G_READ, 1);   /* the lock is kept: an ending child waits on it for this loop */
            }
            proc->guard_nkids = 0;
            tv_fastlock_unlock(&san_lock);
        }
    }
    if (tv_guard_on && proc->guard_nrecent) tv_guard_recent_flush(proc);     /* before its end is told: its records are its own until then */
    if (tv_guard_on) tv_guard_ended_set(proc->public_pid, tv_guard_identity(proc).slot);    /* its marks are dropped by whoever looks next */
    if (tv_guard_on) {
        if (tv_guard_stats_on) atomic_fetch_add(&stat_ends, 1);
        return;
    }
    if (san_delay_us && proc->parent) tv_sleep_us(san_delay_us);
    g_take();
    int owner = atomic_load_explicit(&proc->owned_mb, memory_order_relaxed) != NULL;
    if (owner && status == TV_RUN_OK && proc->result_is_ptr && proc->result.ptr) {
        void* value = (void*)proc->result.ptr;
        /* the sanitizer keeps the value alive so its marks cannot meet a new object at the same
           address; the guard tells a new object by its header bit and needs no such hold */
        if (tvgc_resolve(proc->core.gc, value)) tvgc_note_immortal(proc->core.gc, value);
        walk(value, SAN_ALL, proc->public_pid, SAN_FROZEN, SAN_NO_SITE, 0);
    }
    drop_reader(proc->public_pid);
    if (tv_guard_stats_on) atomic_fetch_add(&stat_ends, 1);
    if (owner) {
        if (dead_len == dead_cap) dead = san_grow(dead, &dead_cap, sizeof(uint64_t));
        dead[dead_len++] = proc->public_pid;
    }
    tv_fastlock_unlock(&san_lock);
}

static _Thread_local const void* probe_slot;
static _Thread_local uint64_t probe_value;
static void probe_report(void) {
    if (!probe_slot) return;
    uint64_t now;
    memcpy(&now, probe_slot, sizeof now);
    fprintf(stderr, now == probe_value ? "SHARE-GUARD-PROBE: the slot was written before the check\n"
                                       : "SHARE-GUARD-PROBE: the slot is unchanged\n");
}

/* A change of shape of an object that carries `_shared`: stop the writer while another process may
 * read the object; otherwise nobody reads it any more, and its owner takes the mark off. */
TV_GUARD_CALL void tv_guard_shape(tv_core* core, void* obj, const char* what, const uint32_t* pc) {
    if (!obj || !core || !core->owner_process) return;
    g_shape(core, obj, what, pc);
}

TV_GUARD_CALL void tv_guard_ref(tv_core* core, void* obj, const void* slot, uint64_t value, const uint32_t* pc) {
    if (TV_UNLIKELY(guard_probe_on)) { probe_slot = slot; probe_value = value; }
    tv_guard_shape(core, obj, "an object (a reference stored into it)", pc);
    probe_slot = NULL;
}

void tv_guard_store(tvgc* gc, void* container) {
    if (!gc || !gc->core) return;
    tv_guard_shape(gc->core, container, "an object (a reference stored into it)", NULL);
}

TV_GUARD_CALL void tv_guard_pend(tv_process* child, void* root) {
    if (!child || !root) return;
    if (child->guard_nroots == child->guard_roots_cap) {
        uint32_t cap = child->guard_roots_cap ? child->guard_roots_cap * 2 : 4;
        void** q = realloc(child->guard_roots, cap * sizeof(void*));
        if (!q) { fputs("typev: share guard out of memory\n", stderr); _Exit(TV_EXIT_OOM); }
        child->guard_roots = q; child->guard_roots_cap = cap;
    }
    child->guard_roots[child->guard_nroots++] = root;
}

/* The children a process started without marks are listed on the parent, so that a parent that
 * ends before them can give them their marks then. Only the parent touches the list. A child tells
 * of its end through its slot mark; a parent that ends sets `guard_dying` first. Each then looks at
 * the other's flag, so one of them sees the other: either the parent finds the child ended and
 * leaves it, or the child finds the parent ending and waits (on the guard's lock) until the parent
 * has read its record. */
void tv_guard_kids_grow(tv_process* parent) {
    uint32_t cap = parent->guard_kids_cap ? parent->guard_kids_cap * 2 : 4;
    tv_guard_kid* q = realloc(parent->guard_kids, cap * sizeof(tv_guard_kid));
    if (!q) { fputs("typev: share guard out of memory\n", stderr); _Exit(TV_EXIT_OOM); }
    parent->guard_kids = q; parent->guard_kids_cap = cap;
}
void tv_guard_bare_wait(void) { g_take(); tv_fastlock_unlock(&san_lock); }

TV_GUARD_CALL void tv_guard_start(tv_core* core, tv_process* child, const uint32_t* pc) {
    if (!child || !child->guard_nroots) return;
    child->guard_reader = 1;
    int locked = 0;
    for (uint32_t i = 0; i < child->guard_nroots; i++) {
        if (!locked) g_take();
        locked = g_give(core, tv_guard_identity(child), self_pid(core), child->guard_roots[i], pc, G_READ, 0);
    }
    if (locked) tv_fastlock_unlock(&san_lock);
}

/* A child started without marks: the compiler proved its parent quiet and the child unable to change
 * or give away its data (PROC_START operand 2), or its parent runs it in place and it starts no
 * process. Its parent is noted, for the case that the parent ends before it. */
TV_GUARD_CALL void tv_guard_fused(tv_core* core, tv_process* child, const uint32_t* pc) {
    (void)pc;
    if (!child || !child->guard_nroots) return;
    if (tv_guard_stats_on) atomic_fetch_add(&stat_fused, child->guard_nroots);
    if (core && core->owner_process) tv_guard_bare_add((tv_process*)core->owner_process, child);
}


unsigned long tv_san_delay_us(void) {
    return san_delay_us;
}

int tv_san_run(tv_core* core) {
    int status = tv_core_run(core);
    if (status != TV_PREEMPT && status != TV_BLOCKED) tv_san_end((tv_process*)core->owner_process, status);
    return status;
}
