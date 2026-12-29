#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <fcntl.h>
#include <io.h>
#ifdef _MSC_VER
#pragma comment(lib, "shell32.lib")
#endif
#include "stag_rt_internal.h"

/* OS virtual-memory abstraction (Win32 VirtualAlloc2/VirtualAlloc/VirtualFree). */
static size_t stag_os_page_size(void) {
    static size_t cached = 0;
    size_t ps = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (!ps) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        size_t r = (size_t)si.dwPageSize;
        if (!r || (r & (r - 1)) != 0) abort();
        ps = r;
        __atomic_store_n(&cached, ps, __ATOMIC_RELAXED);
    }
    return ps;
}

static size_t stag_os_alloc_granularity(void) {
    static size_t cached = 0;
    size_t gran = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (!gran) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        size_t r = (size_t)si.dwAllocationGranularity;
        if (!r || (r & (r - 1)) != 0) abort();
        gran = r;
        __atomic_store_n(&cached, gran, __ATOMIC_RELAXED);
    }
    return gran;
}

static size_t stag_os_round_up(size_t size, size_t ps) {
    if (!size || size > (size_t)PTRDIFF_MAX - (ps - 1)) abort();
    return (size + ps - 1) & ~(ps - 1);
}

#if defined(_WIN32_WINNT) && _WIN32_WINNT >= 0x0A00
typedef PVOID (WINAPI *stag_virtual_alloc2_fn)(
    HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER *, ULONG);

static stag_virtual_alloc2_fn stag_resolve_virtual_alloc2(void) {
    static uintptr_t cached = 0;
    uintptr_t v = __atomic_load_n(&cached, __ATOMIC_ACQUIRE);
    if (!v) {
        HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
        FARPROC p = kb ? GetProcAddress(kb, "VirtualAlloc2") : NULL;
        v = p ? (uintptr_t)p : (uintptr_t)1;
        __atomic_store_n(&cached, v, __ATOMIC_RELEASE);
    }
    return v == (uintptr_t)1 ? NULL : (stag_virtual_alloc2_fn)v;
}
#endif

static void *stag_os_alloc_aligned(size_t size, size_t align, bool commit) {
    if (!align || (align & (align - 1)) != 0) abort();
    size_t ps = stag_os_page_size();
    size_t map_size = stag_os_round_up(size, ps);
    DWORD alloc_type = commit ? (MEM_RESERVE | MEM_COMMIT) : MEM_RESERVE;
    DWORD protect = commit ? PAGE_READWRITE : PAGE_NOACCESS;
    if (align <= stag_os_alloc_granularity()) {
        void *p = VirtualAlloc(NULL, map_size, alloc_type, protect);
        if (!p) abort();
        return p;
    }
#if defined(_WIN32_WINNT) && _WIN32_WINNT >= 0x0A00
    stag_virtual_alloc2_fn va2 = stag_resolve_virtual_alloc2();
    if (va2) {
        MEM_ADDRESS_REQUIREMENTS req;
        memset(&req, 0, sizeof req);
        req.Alignment = align;
        MEM_EXTENDED_PARAMETER param;
        memset(&param, 0, sizeof param);
        param.Type = MemExtendedParameterAddressRequirements;
        param.Pointer = &req;
        void *p = va2(NULL, NULL, map_size, alloc_type, protect, &param, 1);
        if (p) return p;
    }
#endif
    if (map_size > (size_t)PTRDIFF_MAX - align) abort();
    for (unsigned attempt = 0; attempt < 64; ++attempt) {
        void *raw = VirtualAlloc(NULL, map_size + align, MEM_RESERVE, PAGE_NOACCESS);
        if (!raw) abort();
        uintptr_t aligned = ((uintptr_t)raw + align - 1) & ~(uintptr_t)(align - 1);
        if (!VirtualFree(raw, 0, MEM_RELEASE)) abort();
        void *p = VirtualAlloc((void *)aligned, map_size, alloc_type, protect);
        if (p) return p;
    }
    abort();
}

static bool stag_os_commit(void *ptr, size_t size) {
    if (!size) return true;
    return VirtualAlloc(ptr, size, MEM_COMMIT, PAGE_READWRITE) != NULL;
}

static bool stag_os_decommit(void *ptr, size_t size) {
    if (!size) return true;
    return VirtualFree(ptr, size, MEM_DECOMMIT) != 0;
}

static void stag_os_free(void *ptr, size_t size) {
    (void)size;
    if (!ptr) return;
    if (!VirtualFree(ptr, 0, MEM_RELEASE)) abort();
}
#else
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _DEFAULT_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include "stag_rt_internal.h"
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

/* OS virtual-memory abstraction (POSIX mmap/munmap/madvise). */
static size_t stag_os_page_size(void) {
    static size_t cached = 0;
    size_t ps = __atomic_load_n(&cached, __ATOMIC_RELAXED);
    if (!ps) {
        long r = sysconf(_SC_PAGESIZE);
        if (r <= 0 || ((size_t)r & ((size_t)r - 1)) != 0) abort();
        ps = (size_t)r;
        __atomic_store_n(&cached, ps, __ATOMIC_RELAXED);
    }
    return ps;
}

static size_t stag_os_round_up(size_t size, size_t ps) {
    if (!size || size > (size_t)PTRDIFF_MAX - (ps - 1)) abort();
    return (size + ps - 1) & ~(ps - 1);
}

static void *stag_os_alloc_aligned(size_t size, size_t align, bool commit) {
    (void)commit;
    if (!align || (align & (align - 1)) != 0) abort();
    size_t ps = stag_os_page_size();
    size_t map_size = stag_os_round_up(size, ps);
    if (align <= ps) {
        void *p = mmap(NULL, map_size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) abort();
        return p;
    }
    size_t extra = align - ps;
    if (map_size > (size_t)PTRDIFF_MAX - extra) abort();
    void *raw = mmap(NULL, map_size + extra, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) abort();
    uintptr_t raw_addr = (uintptr_t)raw;
    uintptr_t aligned_addr = (raw_addr + align - 1) & ~(uintptr_t)(align - 1);
    size_t prefix = (size_t)(aligned_addr - raw_addr);
    size_t suffix = extra - prefix;
    if (prefix && munmap(raw, prefix) != 0) abort();
    if (suffix && munmap((void *)(aligned_addr + map_size), suffix) != 0) abort();
    return (void *)aligned_addr;
}

static bool stag_os_commit(void *ptr, size_t size) {
    (void)ptr;
    (void)size;
    return true;
}

static bool stag_os_decommit(void *ptr, size_t size) {
    if (!size) return true;
#if defined(__APPLE__)
    return madvise(ptr, size, MADV_FREE) == 0;
#elif defined(MADV_DONTNEED)
    return madvise(ptr, size, MADV_DONTNEED) == 0;
#else
    (void)ptr;
    return false;
#endif
}

static void stag_os_free(void *ptr, size_t size) {
    if (!ptr) return;
    size_t ps = stag_os_page_size();
    size_t map_size = stag_os_round_up(size, ps);
    if (munmap(ptr, map_size) != 0) abort();
}
#endif

static _Thread_local stag_rt_t *current;
static uint64_t empty_block[2] = { STAG_COLOR_IMMORTAL | (STAG_KIND_PTR_ONLY << STAG_KIND_SHIFT), 0 };
static uint64_t empty_bytes[2] = { STAG_COLOR_IMMORTAL | (STAG_KIND_BYTES << STAG_KIND_SHIFT), 0 };
void *stag_rt_empty_block(void) { return &empty_block[1]; }
void *stag_rt_empty_bytes(void) { return &empty_bytes[1]; }

#ifdef _WIN32
static void free_owned_argv(stag_rt_t *rt) {
    if (!rt->owned_argv) return;
    for (int32_t i = 0; i < rt->owned_argc; ++i) free(rt->owned_argv[i]);
    free(rt->owned_argv);
    rt->owned_argv = NULL;
    rt->owned_argc = 0;
}

static void set_binary_mode(FILE *f) {
    int fd = _fileno(f);
    if (fd >= 0) (void)_setmode(fd, _O_BINARY);
}
#endif

void stag_rt_set_args_utf8(stag_rt_t *rt, int32_t argc, char **argv) {
    rt->argc = argc;
    rt->argv = argv;
}

void stag_rt_set_args(stag_rt_t *rt, int32_t argc, char **argv) {
#ifdef _WIN32
    if (argc <= 0 || !argv) {
        rt->argc = argc;
        rt->argv = argv;
        return;
    }
    int wargc = 0;
    LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv && wargc > 0) {
        char **utf8 = calloc((size_t)wargc + 1, sizeof(char *));
        bool ok = utf8 != NULL;
        for (int i = 0; ok && i < wargc; ++i) {
            int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, NULL, 0, NULL, NULL);
            if (n <= 0) {
                ok = false;
                break;
            }
            utf8[i] = malloc((size_t)n);
            if (!utf8[i] || WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, utf8[i], n, NULL, NULL) <= 0) {
                ok = false;
                break;
            }
        }
        LocalFree(wargv);
        if (ok) {
            free_owned_argv(rt);
            rt->owned_argc = (int32_t)wargc;
            rt->owned_argv = utf8;
            rt->argc = (int32_t)wargc;
            rt->argv = utf8;
            return;
        }
        if (utf8) {
            for (int i = 0; i < wargc; ++i) free(utf8[i]);
            free(utf8);
        }
    } else if (wargv) {
        LocalFree(wargv);
    }
#endif
    rt->argc = argc;
    rt->argv = argv;
}

void stag_rt_get_args(const stag_rt_t *rt, int32_t *argc_out, char ***argv_out) {
    if (argc_out) *argc_out = rt ? rt->argc : 0;
    if (argv_out) *argv_out = rt ? rt->argv : NULL;
}

stag_rt_t *stag_rt_current(void) { return current; }

stag_rt_t *stag_rt_init(void) {
    if (current) abort();
    stag_rt_t *rt = calloc(1, sizeof *rt);
    if (!rt) abort();
    current = rt;
    rt->heap_lo = UINTPTR_MAX;
    rt->threshold = rt->min_words = 262144;
    rt->space_overhead = 120;
    rt->next_exn_tag = STAG_SYS_ERROR + 1;
#ifdef STAG_GC_DEBUG
    rt->debug = true;
#else
    const char *debug = getenv("STAG_GC_DEBUG");
    rt->debug = debug && !strcmp(debug, "1");
#endif
#ifdef _WIN32
    set_binary_mode(stdin);
    set_binary_mode(stdout);
    set_binary_mode(stderr);
#endif
    return rt;
}

stag_rt_t *stag_rt_init_v2(void) { return stag_rt_init(); }

void *stag_rt_get_live_state(const stag_rt_t *rt) {
    return rt ? rt->live_state : NULL;
}

void stag_rt_set_live_state(stag_rt_t *rt, void *state,
                            void (*pre_destroy)(stag_rt_t *, void *),
                            void (*post_destroy)(void *)) {
    if (!rt) return;
    rt->live_state = state;
    rt->live_pre_destroy = pre_destroy;
    rt->live_post_destroy = post_destroy;
}

void *stag_rt_get_output_sink(const stag_rt_t *rt) {
    return rt ? rt->output_sink : NULL;
}

void stag_rt_set_output_sink(stag_rt_t *rt, void *sink) {
    if (!rt) return;
    rt->output_sink = sink;
}

void stag_rt_shutdown_live(stag_rt_t *rt) {
    if (!rt || current != rt) return;
    void *state = rt->live_state;
    void (*pre)(stag_rt_t *, void *) = rt->live_pre_destroy;
    void (*post)(void *) = rt->live_post_destroy;
    rt->live_state = NULL;
    rt->live_pre_destroy = NULL;
    rt->live_post_destroy = NULL;
    if (pre) pre(rt, state);
    if (post) post(state);
}

void stag_rt_destroy(stag_rt_t *rt) {
    if (!rt || current != rt) abort();
    void *state = rt->live_state;
    void (*pre)(stag_rt_t *, void *) = rt->live_pre_destroy;
    void (*post)(void *) = rt->live_post_destroy;
    rt->live_state = NULL;
    rt->live_pre_destroy = NULL;
    rt->live_post_destroy = NULL;
    if (pre) pre(rt, state);
    stag_rt_sweep(rt, true);
    stag_rt_free_stacks(rt);
    while (rt->globals) stag_rt_unregister_roots(rt, rt->globals->base);
    for (size_t i = 0; i < rt->nnames; ++i) free(rt->names[i].name);
#ifdef _WIN32
    free_owned_argv(rt);
#endif
    free(rt->overflow_args);
    free(rt->ffi_marks);
    free(rt->ffi_pins);
    free(rt->names);
    free(rt->constants);
    free(rt->index);
    free(rt->work);
    free(rt);
    current = NULL;
    if (post) post(state);
}

uint64_t *stag_rt_call_args(stag_rt_t *rt, size_t count) {
    if (!rt) abort();
    if (count <= STAG_INLINE_CALL_ARGS) return rt->call_args;
    if (count > rt->overflow_args_cap) {
        rt->overflow_args = resize(rt->overflow_args, count, sizeof *rt->overflow_args);
        rt->overflow_args_cap = count;
    }
    return rt->overflow_args;
}

size_t stag_rt_live_words(const stag_rt_t *rt) { return rt->live; }
size_t stag_rt_arena_count(const stag_rt_t *rt) {
    size_t n = 0;
    for (const arena *a = rt->free_arenas; a; a = a->next) ++n;
    for (const arena *a = rt->full_arenas; a; a = a->next) ++n;
    return n;
}

static void arena_push(arena **head, arena *a) {
    a->prev = NULL;
    a->next = *head;
    if (*head) (*head)->prev = a;
    *head = a;
}
static void arena_unlink(arena **head, arena *a) {
    if (a->prev) a->prev->next = a->next;
    else *head = a->next;
    if (a->next) a->next->prev = a->prev;
    a->prev = a->next = NULL;
}
static inline size_t arena_committed_free(const arena *a) {
    return a->committed_pages - (ARENA_PAGES - a->free_pages);
}

static inline uint64_t bit_range_mask(size_t offset, size_t len) {
    uint64_t m = len == 64 ? UINT64_MAX : ((UINT64_C(1) << len) - 1);
    return m << offset;
}
static inline bool bit_test(const uint64_t bits[ARENA_WORDS], size_t idx) {
    return ((bits[idx / 64] >> (idx % 64)) & 1) != 0;
}
static void bits_set_range(uint64_t bits[ARENA_WORDS], size_t start, size_t count) {
    while (count > 0) {
        size_t w = start / 64, off = start % 64;
        size_t chunk = 64 - off;
        if (chunk > count) chunk = count;
        bits[w] |= bit_range_mask(off, chunk);
        start += chunk;
        count -= chunk;
    }
}
static void bits_clear_range(uint64_t bits[ARENA_WORDS], size_t start, size_t count) {
    while (count > 0) {
        size_t w = start / 64, off = start % 64;
        size_t chunk = 64 - off;
        if (chunk > count) chunk = count;
        bits[w] &= ~bit_range_mask(off, chunk);
        start += chunk;
        count -= chunk;
    }
}
static bool bits_any_set(const uint64_t bits[ARENA_WORDS], size_t start, size_t count) {
    while (count > 0) {
        size_t w = start / 64, off = start % 64;
        size_t chunk = 64 - off;
        if (chunk > count) chunk = count;
        if (bits[w] & bit_range_mask(off, chunk)) return true;
        start += chunk;
        count -= chunk;
    }
    return false;
}
static bool bits_all_set(const uint64_t bits[ARENA_WORDS], size_t start, size_t count) {
    while (count > 0) {
        size_t w = start / 64, off = start % 64;
        size_t chunk = 64 - off;
        if (chunk > count) chunk = count;
        uint64_t m = bit_range_mask(off, chunk);
        if ((bits[w] & m) != m) return false;
        start += chunk;
        count -= chunk;
    }
    return true;
}
static size_t decommit_granule(void) {
    size_t ps = stag_os_page_size();
    return ps <= SLAB_PAGE ? 1 : ps / SLAB_PAGE;
}

static void index_rehash(stag_rt_t *rt, unsigned new_bits) {
    size_t old = rt->index ? ((size_t)1 << rt->bits) : 0;
    entry *prev = rt->index;
    rt->bits = new_bits;
    rt->index = calloc((size_t)1 << rt->bits, sizeof(entry));
    if (!rt->index) abort();
    if (prev) {
        for (size_t i = 0; i < old; ++i)
            if (prev[i].owner) rt->index[locate(rt, prev[i].page)] = prev[i];
        free(prev);
    }
}

static void index_insert_chunks(stag_rt_t *rt, void *base, size_t chunks, void *owner) {
    size_t old = rt->index ? ((size_t)1 << rt->bits) : 0;
    rt->pages += chunks;
    if (rt->pages * 4 > old * 3) {
        unsigned new_bits = rt->index ? rt->bits : 4;
        while (rt->pages * 4 > ((size_t)1 << new_bits) * 3) ++new_bits;
        index_rehash(rt, new_bits);
    }
    uintptr_t first = (uintptr_t)base >> ARENA_BITS;
    for (size_t i = 0; i < chunks; ++i)
        rt->index[locate(rt, first + i)] = (entry){first + i, owner};
}
static void index_remove_chunks(stag_rt_t *rt, void *base, size_t chunks) {
    uintptr_t first = (uintptr_t)base >> ARENA_BITS;
    for (size_t i = 0; i < chunks; ++i)
        stag_rt_page_remove(rt, first + i);
}
void stag_rt_page_remove(stag_rt_t *rt, uintptr_t page) {
    size_t hole = locate(rt, page), mask = ((size_t)1 << rt->bits) - 1;
    for (size_t i = (hole + 1) & mask; rt->index[i].owner; i = (i + 1) & mask) {
        size_t start = stag_rt_page_home(rt->index[i].page, rt->bits);
        if (((hole - start) & mask) < ((i - start) & mask)) {
            rt->index[hole] = rt->index[i];
            hole = i;
        }
    }
    rt->index[hole].owner = NULL;
    --rt->pages;
}

static bool validate_arena_list(const stag_rt_t *rt, const arena *head, bool expect_full,
                                size_t g, size_t *occupied, size_t *expected_index) {
    const arena *prev = NULL;
    for (const arena *a = head; a; prev = a, a = a->next) {
        if (a->prev != prev || a->in_full_list != expect_full) return false;
        if (expect_full ? (a->free_pages != 0) : (a->free_pages == 0)) return false;
        if (!a->base || ((uintptr_t)a->base & (ARENA_BYTES - 1)) != 0) return false;
        if (!rt->index ||
            rt->index[locate(rt, (uintptr_t)a->base >> ARENA_BITS)].owner != (void *)a)
            return false;
        ++(*expected_index);
        size_t comm_bits = 0;
        for (size_t w = 0; w < ARENA_WORDS; ++w) {
            if (a->used[w] & ~a->committed[w]) return false;
            comm_bits += (size_t)__builtin_popcountll(a->committed[w]);
        }
        if (a->committed_pages != comm_bits) return false;
        if (g <= ARENA_PAGES) {
            for (size_t idx = 0; idx < ARENA_PAGES; idx += g) {
                bool any_c = bits_any_set(a->committed, idx, g);
                bool all_c = bits_all_set(a->committed, idx, g);
                if (any_c != all_c) return false;
            }
        } else {
            bool any_c = bits_any_set(a->committed, 0, ARENA_PAGES);
            bool all_c = bits_all_set(a->committed, 0, ARENA_PAGES);
            if (any_c != all_c) return false;
        }
        size_t arena_used = 0;
        for (size_t i = 0; i < ARENA_PAGES; ++i) {
            if (!bit_test(a->used, i)) {
                if (a->slabs[i] != NULL) return false;
                continue;
            }
            slab *s = a->slabs[i];
            if (!s || s->owner != a ||
                !inside(s->base, s->pages * SLAB_PAGE, a->base + i * SLAB_PAGE))
                return false;
            ++arena_used;
            ++(*occupied);
        }
        if (a->free_pages != ARENA_PAGES - arena_used) return false;
    }
    return true;
}

bool stag_rt_heap_index_valid(const stag_rt_t *rt) {
    size_t occupied = 0, expected_index = 0, total_slab_pages = 0;
    size_t g = decommit_granule();
    if (!validate_arena_list(rt, rt->free_arenas, false, g, &occupied, &expected_index))
        return false;
    if (!validate_arena_list(rt, rt->full_arenas, true, g, &occupied, &expected_index))
        return false;
    size_t available[CLASSES] = {0};
    for (slab *s = rt->slabs; s; s = s->next) {
        if (!rt->index || s->cls > CLASSES || !s->pages ||
            ((uintptr_t)s->base & (SLAB_PAGE - 1)) != 0 ||
            (s->pages <= ARENA_PAGES) != (s->owner != NULL)) return false;
        total_slab_pages += s->pages;
        if (s->owner) {
            if (s->pages > occupied || !inside(s->owner->base, ARENA_BYTES, s->base))
                return false;
            size_t page = (size_t)(s->base - s->owner->base) / SLAB_PAGE;
            if (page + s->pages > ARENA_PAGES) return false;
            for (size_t i = 0; i < s->pages; ++i)
                if (s->owner->slabs[page + i] != s) return false;
            occupied -= s->pages;
        } else {
            if (((uintptr_t)s->base & (ARENA_BYTES - 1)) != 0) return false;
            size_t chunks = (s->pages + ARENA_PAGES - 1) / ARENA_PAGES;
            uintptr_t first = (uintptr_t)s->base >> ARENA_BITS;
            void *tagged = (void *)((uintptr_t)s | 1u);
            for (size_t c = 0; c < chunks; ++c)
                if (rt->index[locate(rt, first + c)].owner != tagged) return false;
            expected_index += chunks;
        }
        if (s->first != UINT16_MAX) {
            if (s->cls >= CLASSES) return false;
            ++available[s->cls];
        } else if (s->available != NULL) return false;
    }
    for (unsigned i = 0; i < CLASSES; ++i) {
        if (rt->avail_mask[i] >> OCC_BUCKETS) return false;
        for (unsigned b = 0; b < OCC_BUCKETS; ++b) {
            bool has_bit = ((rt->avail_mask[i] >> b) & 1) != 0;
            if (has_bit != (rt->available[i][b] != NULL)) return false;
            for (slab *s = rt->available[i][b]; s; s = s->available) {
                if (!available[i] || s->cls != i || s->first == UINT16_MAX) return false;
                --available[i];
            }
        }
        if (available[i]) return false;
    }
    if (occupied || total_slab_pages != rt->slab_pages || expected_index != rt->pages)
        return false;
    if (rt->index) {
        size_t cap = (size_t)1 << rt->bits, actual = 0;
        for (size_t i = 0; i < cap; ++i)
            if (rt->index[i].owner) ++actual;
        if (actual != rt->pages) return false;
    } else if (rt->pages) return false;
    return true;
}

void *stag_rt_heap_block_start(const stag_rt_t *rt, const void *p) {
    size_t room, bytes;
    byte *block = heap_slot(rt, (uintptr_t)p, &room);
    if (!block || !checked_block(block, room, &bytes)) return NULL;
    return inside(block, extent(block), p) ? block : NULL;
}

/* Exact through eight words, then four equal steps per doubling.
   Index words - 1 so a boundary belongs to the smaller class. */
static unsigned word_class(size_t words) {
    if (words <= 8) return (unsigned)words - 1;
    if (words > 1024) return CLASSES;
    unsigned shift = 61 - __builtin_clzll(words - 1);
    return 4 * shift + ((words - 1) >> shift);
}
static size_t class_words(unsigned cls) {
    return cls < 8 ? cls + 1 : (5 + cls % 4) << (cls / 4 - 1);
}
static size_t class_slab_pages(unsigned cls, size_t stride) {
    if (cls == CLASSES) return (stride + SLAB_PAGE - 1) / SLAB_PAGE;
    if (stride <= 168) return 1;  /* 16 KiB: cls 0..12 (97..1024 slots) */
    if (stride <= 456) return 2;  /* 32 KiB: cls 13..18 (71..163 slots) */
    return 4;                     /* 64 KiB: cls 19..35 (7..126 slots) */
}
static inline unsigned occ_bucket(size_t live, size_t count) {
    if (live * 4 >= count * 3) return 0; /* >= 75% */
    if (live * 2 >= count) return 1;     /* 50%..74% */
    if (live * 4 >= count) return 2;     /* 25%..49% */
    if (live * 10 >= count) return 3;    /* 10%..24% */
    return 4;                            /* < 10% */
}
static byte *alloc_pages(stag_rt_t *rt, size_t count, size_t min_align, bool commit) {
    if (!count || count > (size_t)PTRDIFF_MAX / SLAB_PAGE) abort();
    size_t bytes = count * SLAB_PAGE;
    void *p = stag_os_alloc_aligned(bytes, min_align, commit);
    uintptr_t start = (uintptr_t)p, end = start + bytes;
    if (start < STAG_NON_POINTER_LIMIT || end < start) abort();
    if (start < rt->heap_lo) rt->heap_lo = start;
    if (end > rt->heap_hi) rt->heap_hi = end;
    return p;
}
static void arena_claim(stag_rt_t *rt, arena *a, size_t start, size_t count, slab *s) {
    size_t g = decommit_granule();
    size_t g_start = g <= ARENA_PAGES ? (start & ~(g - 1)) : 0;
    size_t g_end = g <= ARENA_PAGES ? ((start + count + g - 1) & ~(g - 1)) : ARENA_PAGES;
    size_t newly_committed = 0;
    size_t pos = g_start, rem = g_end - g_start;
    while (rem > 0) {
        size_t w = pos / 64, off = pos % 64;
        size_t chunk = 64 - off;
        if (chunk > rem) chunk = rem;
        uint64_t m = bit_range_mask(off, chunk);
        uint64_t add = m & ~a->committed[w];
        newly_committed += (size_t)__builtin_popcountll(add);
        pos += chunk;
        rem -= chunk;
    }
    if (newly_committed > 0) {
        if (!stag_os_commit(a->base + g_start * SLAB_PAGE, (g_end - g_start) * SLAB_PAGE))
            abort();
        bits_set_range(a->committed, g_start, g_end - g_start);
        a->committed_pages += (uint16_t)newly_committed;
    }
    bits_set_range(a->used, start, count);
    a->free_pages -= (uint16_t)count;
    for (size_t i = 0; i < count; ++i) a->slabs[start + i] = s;
    if (!a->free_pages && !a->in_full_list) {
        arena_unlink(&rt->free_arenas, a);
        arena_push(&rt->full_arenas, a);
        a->in_full_list = true;
    }
}
static void arena_release(stag_rt_t *rt, arena *a, size_t start, size_t count) {
    bits_clear_range(a->used, start, count);
    for (size_t i = 0; i < count; ++i) a->slabs[start + i] = NULL;
    a->free_pages += (uint16_t)count;
    if (a->in_full_list) {
        arena_unlink(&rt->full_arenas, a);
        arena_push(&rt->free_arenas, a);
        a->in_full_list = false;
    }
}
static size_t arena_decommit_free(arena *a, size_t max_pages) {
    if (!max_pages || !arena_committed_free(a)) return 0;
    size_t g = decommit_granule();
    if (g > ARENA_PAGES) return 0;
    size_t decommitted = 0;
    size_t run_start = 0, run_len = 0;
    for (size_t idx = 0; idx < ARENA_PAGES; idx += g) {
        bool can_decommit = decommitted + run_len < max_pages &&
                            bits_any_set(a->committed, idx, g) &&
                            !bits_any_set(a->used, idx, g);
        if (can_decommit) {
            if (!run_len) run_start = idx;
            run_len += g;
        } else if (run_len) {
            if (stag_os_decommit(a->base + run_start * SLAB_PAGE, run_len * SLAB_PAGE)) {
                bits_clear_range(a->committed, run_start, run_len);
                a->committed_pages -= (uint16_t)run_len;
                decommitted += run_len;
            }
            run_len = 0;
            if (decommitted >= max_pages) break;
        }
    }
    if (run_len && stag_os_decommit(a->base + run_start * SLAB_PAGE, run_len * SLAB_PAGE)) {
        bits_clear_range(a->committed, run_start, run_len);
        a->committed_pages -= (uint16_t)run_len;
        decommitted += run_len;
    }
    return decommitted;
}
static bool arena_find_run(const arena *a, size_t pages, bool committed_only, size_t *out_idx) {
    if (pages == 1) {
        /* Pack 16 KiB slabs into partially-used 64 KiB nibbles first (SWAR). */
        for (size_t w = 0; w < ARENA_WORDS; ++w) {
            uint64_t av = committed_only ? (a->committed[w] & ~a->used[w]) : ~a->used[w];
            if (!av) continue;
            uint64_t u = a->used[w];
            uint64_t nib_any = (u | (u >> 1) | (u >> 2) | (u >> 3)) & UINT64_C(0x1111111111111111);
            uint64_t partial = (nib_any * 0xfu) & av;
            if (partial) {
                *out_idx = w * 64 + (size_t)__builtin_ctzll(partial);
                return true;
            }
        }
        for (size_t w = 0; w < ARENA_WORDS; ++w) {
            uint64_t av = committed_only ? (a->committed[w] & ~a->used[w]) : ~a->used[w];
            if (av) {
                *out_idx = w * 64 + (size_t)__builtin_ctzll(av);
                return true;
            }
        }
        return false;
    }
    if (pages == 2) {
        for (size_t w = 0; w < ARENA_WORDS; ++w) {
            uint64_t av = committed_only ? (a->committed[w] & ~a->used[w]) : ~a->used[w];
            uint64_t pairs = av & (av >> 1) & UINT64_C(0x5555555555555555);
            if (!pairs) continue;
            uint64_t u = a->used[w];
            uint64_t nib_any = (u | (u >> 1) | (u >> 2) | (u >> 3)) & UINT64_C(0x1111111111111111);
            uint64_t partial = (nib_any * 0xfu) & pairs;
            if (partial) {
                *out_idx = w * 64 + (size_t)__builtin_ctzll(partial);
                return true;
            }
        }
        for (size_t w = 0; w < ARENA_WORDS; ++w) {
            uint64_t av = committed_only ? (a->committed[w] & ~a->used[w]) : ~a->used[w];
            uint64_t pairs = av & (av >> 1) & UINT64_C(0x5555555555555555);
            if (pairs) {
                *out_idx = w * 64 + (size_t)__builtin_ctzll(pairs);
                return true;
            }
        }
    } else if (pages == 4) {
        for (size_t w = 0; w < ARENA_WORDS; ++w) {
            uint64_t av = committed_only ? (a->committed[w] & ~a->used[w]) : ~a->used[w];
            uint64_t nibs = av & (av >> 1) & (av >> 2) & (av >> 3) & UINT64_C(0x1111111111111111);
            if (nibs) {
                *out_idx = w * 64 + (size_t)__builtin_ctzll(nibs);
                return true;
            }
        }
    }
    /* General contiguous run search across 256 16-KiB units. */
    size_t run_start = 0, run_len = 0;
    for (size_t w = 0; w < ARENA_WORDS; ++w) {
        uint64_t av = committed_only ? (a->committed[w] & ~a->used[w]) : ~a->used[w];
        if (av == UINT64_MAX) {
            run_len += 64;
            if (run_len >= pages) {
                *out_idx = run_start;
                return true;
            }
        } else if (av == 0) {
            run_len = 0;
            run_start = (w + 1) * 64;
        } else {
            for (size_t bit = 0; bit < 64; ++bit) {
                if (!((av >> bit) & 1)) {
                    run_len = 0;
                    run_start = w * 64 + bit + 1;
                } else if (++run_len >= pages) {
                    *out_idx = run_start;
                    return true;
                }
            }
        }
    }
    return false;
}
static byte *get_pages(stag_rt_t *rt, slab *s) {
    if (s->pages > ARENA_PAGES) return alloc_pages(rt, s->pages, ARENA_BYTES, true);
    /* Pass 1: reuse already-committed free pages (zero page faults). */
    for (arena *a = rt->free_arenas; a; a = a->next) {
        size_t idx;
        if (arena_committed_free(a) >= s->pages &&
            arena_find_run(a, s->pages, true, &idx)) {
            arena_claim(rt, a, idx, s->pages, s);
            s->owner = a;
            return a->base + idx * SLAB_PAGE;
        }
    }
    /* Pass 2: use any free pages in existing arenas. */
    for (arena *a = rt->free_arenas; a; a = a->next) {
        size_t idx;
        if (a->free_pages >= s->pages &&
            arena_find_run(a, s->pages, false, &idx)) {
            arena_claim(rt, a, idx, s->pages, s);
            s->owner = a;
            return a->base + idx * SLAB_PAGE;
        }
    }
    arena *fresh = calloc(1, sizeof *fresh);
    if (!fresh) abort();
    fresh->base = alloc_pages(rt, ARENA_PAGES, ARENA_BYTES, false);
    fresh->free_pages = ARENA_PAGES;
    index_insert_chunks(rt, fresh->base, 1, fresh);
    arena_push(&rt->free_arenas, fresh);
    arena_claim(rt, fresh, 0, s->pages, s);
    s->owner = fresh;
    return fresh->base;
}
static void vacate(stag_rt_t *rt, slab *s, size_t i) {
    byte *p = s->base + i * s->stride + 8;
    stag_header_store(p, stag_header_make(STAG_KIND_FREE, s->stride / 8 - 1));
    if (rt->debug) memset(p, 0x55, s->stride - 8);
    s->links[i] = s->first;
    s->first = (uint16_t)i;
}
static slab *new_slab(stag_rt_t *rt, unsigned cls, size_t bytes) {
    bool large = cls == CLASSES;
    size_t stride = large ? bytes + 8 : (class_words(cls) + 1) * 8;
    size_t slab_pages = class_slab_pages(cls, stride);
    size_t n = large ? 1 : (slab_pages * SLAB_PAGE) / stride;
    slab *s = resize(NULL, 1, sizeof *s + n * sizeof(uint16_t));
    *s = (slab){.next = rt->slabs, .pages = slab_pages,
                .stride = stride, .count = n, .cls = cls, .first = UINT16_MAX,
                .magic = large ? 0 : (UINT64_C(0xffffffff) / stride + 1)};
    s->base = get_pages(rt, s);
    for (size_t i = n; i; --i) vacate(rt, s, i - 1);
    if (!s->owner) {
        size_t chunks = (s->pages + ARENA_PAGES - 1) / ARENA_PAGES;
        index_insert_chunks(rt, s->base, chunks, (void *)((uintptr_t)s | 1u));
    }
    rt->slab_pages += s->pages;
    return rt->slabs = s;
}
static void *allocate(stag_rt_t *rt, uint64_t h, size_t cap) {
    if (stag_header_color(h) != STAG_COLOR_UNMARKED) abort();
    size_t bytes = payload_size(h, cap), words = bytes / 8;
    if (rt->debug || rt->live + words > rt->threshold) stag_rt_collect(rt);
    if (!words) return initialise(NULL, h, cap, 0);
    unsigned cls = word_class(words);
    slab *s = NULL;
    unsigned bucket = OCC_BUCKETS - 1;
    if (cls < CLASSES) {
        uint8_t mask = rt->avail_mask[cls];
        if (mask) {
            bucket = (unsigned)__builtin_ctz(mask);
            s = rt->available[cls][bucket];
        }
    }
    bool fresh = !s;
    if (fresh) s = new_slab(rt, cls, bytes);
    unsigned i = s->first;
    s->first = s->links[i];
    if (cls < CLASSES) {
        if (s->first == UINT16_MAX) {
            slab *next = s->available;
            s->available = NULL;
            rt->available[cls][bucket] = next;
            if (!next) rt->avail_mask[cls] &= (uint8_t)~(1u << bucket);
        } else if (fresh) {
            rt->available[cls][bucket] = s;
            rt->avail_mask[cls] |= (uint8_t)(1u << bucket);
        }
    }
    rt->live += words;
    return initialise(s->base + i * s->stride + 8, h, cap, bytes);
}
void *stag_rt_gc_alloc(stag_rt_t *rt, uint64_t h) { return allocate(rt, h, 0); }
void *stag_rt_gc_alloc_array(stag_rt_t *rt, const stag_array_desc_t *d, size_t cap) {
    return allocate(rt, stag_header_array(d), cap);
}

static void destroy_arena(stag_rt_t *rt, arena **list, arena *a) {
    arena_unlink(list, a);
    index_remove_chunks(rt, a->base, 1);
    stag_os_free(a->base, ARENA_BYTES);
    free(a);
}

void stag_rt_sweep(stag_rt_t *rt, bool destroy) {
    memset(rt->available, 0, sizeof rt->available);
    memset(rt->avail_mask, 0, sizeof rt->avail_mask);
    for (slab **link = &rt->slabs; *link;) {
        slab *s = *link;
        size_t live = 0;
        if (!destroy) for (size_t i = 0; i < s->count; ++i) {
            byte *block = s->base + i * s->stride + 8;
            uint64_t h = stag_header_load(block);
            if (stag_header_kind(h) == STAG_KIND_FREE) continue;
            if (stag_header_color(h) == STAG_COLOR_MARKED) {
                stag_header_store(block, stag_header_recolor(h, STAG_COLOR_UNMARKED));
                ++live;
            } else {
                size_t words;
                if (stag_header_kind(h) == STAG_KIND_DESC_ARRAY) {
                    size_t bytes;
                    if (!checked_block(block, s->stride - 8, &bytes)) abort();
                    words = bytes / 8;
                } else words = stag_header_size_words(h, 0);
                if (words > rt->live) abort();
                rt->live -= words;
                vacate(rt, s, i);
            }
        }
        s->available = NULL;
        if (live) {
            if (s->cls < CLASSES && s->first != UINT16_MAX) {
                unsigned b = occ_bucket(live, s->count);
                s->available = rt->available[s->cls][b];
                rt->available[s->cls][b] = s;
                rt->avail_mask[s->cls] |= (uint8_t)(1u << b);
            }
            link = &s->next;
        } else {
            rt->slab_pages -= s->pages;
            if (s->owner) {
                size_t page = (size_t)(s->base - s->owner->base) / SLAB_PAGE;
                arena_release(rt, s->owner, page, s->pages);
            } else {
                size_t chunks = (s->pages + ARENA_PAGES - 1) / ARENA_PAGES;
                index_remove_chunks(rt, s->base, chunks);
                stag_os_free(s->base, s->pages * SLAB_PAGE);
            }
            *link = s->next;
            free(s);
        }
    }
    if (destroy) {
        while (rt->free_arenas) destroy_arena(rt, &rt->free_arenas, rt->free_arenas);
        while (rt->full_arenas) destroy_arena(rt, &rt->full_arenas, rt->full_arenas);
        return;
    }
    size_t reserve = stag_sweep_reserve_pages(rt);
    size_t total_arenas = 0, total_comm_free = 0;
    for (arena *a = rt->full_arenas; a; a = a->next) ++total_arenas;
    for (arena *a = rt->free_arenas; a; a = a->next) {
        ++total_arenas;
        total_comm_free += arena_committed_free(a);
    }
    /* First release whole empty arenas beyond the committed headroom reserve
       (and any already-decommitted empty arenas), keeping at least 1 arena. */
    for (arena *a = rt->free_arenas; a;) {
        arena *next = a->next;
        if (a->free_pages == ARENA_PAGES && total_arenas > 1 &&
            (a->committed_pages == 0 || total_comm_free > reserve)) {
            total_comm_free -= a->committed_pages;
            --total_arenas;
            destroy_arena(rt, &rt->free_arenas, a);
        }
        a = next;
    }
    /* Next decommit excess free granules: empty spare first, then partial arenas. */
    if (total_comm_free > reserve) {
        for (arena *a = rt->free_arenas; a && total_comm_free > reserve; a = a->next) {
            if (a->free_pages != ARENA_PAGES) continue;
            total_comm_free -= arena_decommit_free(a, total_comm_free - reserve);
        }
        for (arena *a = rt->free_arenas; a && total_comm_free > reserve; a = a->next) {
            if (a->free_pages == ARENA_PAGES) continue;
            total_comm_free -= arena_decommit_free(a, total_comm_free - reserve);
        }
    }
    if (rt->index && rt->bits > 6 && rt->pages * 8 < ((size_t)1 << rt->bits)) {
        unsigned new_bits = 6;
        while (rt->pages * 4 > ((size_t)1 << new_bits) * 3) ++new_bits;
        if (new_bits < rt->bits) index_rehash(rt, new_bits);
    }
}

const uint8_t *stag_str_data(stag_str_t s) { return (const uint8_t *)(uintptr_t)s; }
size_t stag_str_len(stag_str_t s) {
    uint64_t h = stag_header_load(stag_str_data(s));
    if (stag_header_kind(h) != STAG_KIND_BYTES) abort();
    return stag_header_payload(h);
}
size_t stag_rt_ffi_enter(stag_rt_t *rt) {
    if (rt->ffi_depth == rt->ffi_room) {
        rt->ffi_room = rt->ffi_room ? 2 * rt->ffi_room : 8;
        rt->ffi_marks = resize(rt->ffi_marks, rt->ffi_room, sizeof *rt->ffi_marks);
    }
    rt->ffi_marks[rt->ffi_depth++] = (ffi_mark_entry){
        .pin_count = rt->pin_count,
        .prev_alloc_allowed = rt->ffi_alloc_allowed,
    };
    rt->ffi_alloc_allowed = true;
    return rt->ffi_depth;
}
void stag_rt_ffi_leave(stag_rt_t *rt, size_t mark) {
    if (!mark || mark != rt->ffi_depth) abort();
    ffi_mark_entry prev = rt->ffi_marks[--rt->ffi_depth];
    rt->pin_count = prev.pin_count;
    rt->ffi_alloc_allowed = prev.prev_alloc_allowed;
}
bool stag_rt_ffi_suspend(stag_rt_t *rt) {
    if (!rt) abort();
    bool saved = rt->ffi_alloc_allowed;
    rt->ffi_alloc_allowed = false;
    return saved;
}
void stag_rt_ffi_resume(stag_rt_t *rt, bool saved) {
    if (!rt) abort();
    rt->ffi_alloc_allowed = saved;
}
stag_str_t stag_rt_str_new(stag_rt_t *rt, const uint8_t *data, size_t len) {
    if (!len) return (uintptr_t)stag_rt_empty_bytes();
    if (!rt || !data) abort();
    uintptr_t addr = (uintptr_t)data;
    void *root = addr >= rt->heap_lo && addr < rt->heap_hi
        ? stag_rt_heap_block_start(rt, data) : NULL;
    if (root) stag_rt_register_roots(rt, &root, 1);
    void *p = stag_rt_gc_alloc(rt, stag_header_bytes(len));
    memcpy(p, data, len);
    if (root) stag_rt_unregister_roots(rt, &root);
    return (uintptr_t)p;
}
stag_str_t stag_str_new(const uint8_t *data, size_t len) {
    if (!current || !current->ffi_alloc_allowed) abort();
    if (!len) return (uintptr_t)stag_rt_empty_bytes();
    stag_str_t s = stag_rt_str_new(current, data, len);
    if (current->pin_count == current->pin_room) {
        current->pin_room = current->pin_room ? 2 * current->pin_room : 16;
        current->ffi_pins = resize(current->ffi_pins, current->pin_room, sizeof(void *));
    }
    current->ffi_pins[current->pin_count++] = (void *)(uintptr_t)s;
    return s;
}
