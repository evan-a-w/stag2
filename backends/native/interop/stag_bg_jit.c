#define _GNU_SOURCE
#include "stag_bg_jit.h"
#include "stag_interop_internal.h"

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define STAG_BG_JIT_MAX_WORKERS 64u

#if defined(CLOCK_MONOTONIC) && !defined(__APPLE__)
#define STAG_BG_WAIT_CLOCK CLOCK_MONOTONIC
#define STAG_BG_USE_MONOTONIC_COND 1
#else
#define STAG_BG_WAIT_CLOCK CLOCK_REALTIME
#define STAG_BG_USE_MONOTONIC_COND 0
#endif

/* ============================================================================
 * Owned string / error formatting helpers
 * ============================================================================ */

static void clear_err(char **err_out) {
    if (err_out) *err_out = NULL;
}

static char *dup_cstr(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *copy = malloc(n + 1u);
    if (!copy) return NULL;
    memcpy(copy, s, n + 1u);
    return copy;
}

static char *vfmt_alloc(const char *fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    if (n < 0) {
        va_end(ap2);
        return NULL;
    }
    char *buf = malloc((size_t)n + 1u);
    if (buf) vsnprintf(buf, (size_t)n + 1u, fmt, ap2);
    va_end(ap2);
    return buf;
}

static char *fmt_alloc(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *buf = vfmt_alloc(fmt, ap);
    va_end(ap);
    return buf;
}

static void set_err(char **err_out, const char *fmt, ...) {
    if (!err_out) return;
    va_list ap;
    va_start(ap, fmt);
    *err_out = vfmt_alloc(fmt, ap);
    va_end(ap);
}

static inline bool status_is_terminal(stag_bg_jit_status_t st) {
    return st == STAG_BG_JIT_READY ||
           st == STAG_BG_JIT_FAILED ||
           st == STAG_BG_JIT_CANCELLED;
}

/* ============================================================================
 * Internal data structures
 * ============================================================================ */

typedef struct stag_bg_jit_job {
    stag_bg_jit_handle_t id;
    stag_vm_module_t *vm_mod; /* opaque pointer key; workers NEVER dereference */
    uint64_t revision;
    int opt_level;
    uint64_t hot_threshold;

    /* Owned copies created on mutator thread at submit/register time */
    char *orc_module_name;
    char *prefix;
    char *ir_text;
    size_t ir_len;

    /* Immutable module metadata snapshot (workers NEVER touch vm_mod or rt) */
    uint64_t expected_sig_hash;
    uint32_t fn_count;
    uint32_t global_count;
    uint32_t static_count;
    uint32_t exn_count;
    void **global_ptrs;
    void **static_ptrs;
    uint32_t *exn_ids;
    void **stub_ptrs;

    /* Pointer-stable dispatch slots owned by session (valid until stag_interop_destroy) */
    stag_dispatch_slot_t *slots;

    /* Mutable state protected by bg->mu */
    stag_bg_jit_status_t status;
    bool cancelled;
    char *err_msg;

    /* Intrusive doubly-linked queue pointers (for either pending_hot OR work_queue;
       a job is in at most one list at a time, protected by bg->mu). */
    struct stag_bg_jit_job *list_prev;
    struct stag_bg_jit_job *list_next;
    bool in_pending;
    bool in_queue;
} stag_bg_jit_job_t;

struct stag_bg_jit {
    stag_interop_session_t *session;
    stag_orc_t *orc;
    stag_rt_t *rt; /* checked ONLY on mutator thread in submit/register_threshold */

    pthread_mutex_t mu;
    pthread_cond_t work_cond;
    pthread_cond_t done_cond;
    pthread_cond_t drain_cond;
    bool shutdown;
    bool workers_joining;
    bool workers_joined;
    size_t active_waiters;

    pthread_t *workers;
    uint32_t num_workers;

    /* All jobs ever created (index == id - 1; pointer-stable per job). */
    stag_bg_jit_job_t **jobs;
    size_t job_count;
    size_t job_cap;

    /* Intrusive list of PENDING_HOT jobs for O(pending) poll_hot. */
    stag_bg_jit_job_t *pending_head;
    stag_bg_jit_job_t *pending_tail;

    /* Intrusive FIFO queue of QUEUED jobs for workers. */
    stag_bg_jit_job_t *queue_head;
    stag_bg_jit_job_t *queue_tail;
};

/* ============================================================================
 * Job cleanup & intrusive list helpers (caller holds bg->mu for list ops)
 * ============================================================================ */

static void free_job_payload(stag_bg_jit_job_t *job) {
    if (!job) return;
    free(job->ir_text);
    job->ir_text = NULL;
    job->ir_len = 0u;
    free(job->global_ptrs);
    job->global_ptrs = NULL;
    free(job->static_ptrs);
    job->static_ptrs = NULL;
    free(job->exn_ids);
    job->exn_ids = NULL;
    free(job->stub_ptrs);
    job->stub_ptrs = NULL;
}

static void free_job_all(stag_bg_jit_job_t *job) {
    if (!job) return;
    free_job_payload(job);
    free(job->orc_module_name);
    free(job->prefix);
    free(job->err_msg);
    free(job);
}

static void pending_push_locked(stag_bg_jit_t *bg, stag_bg_jit_job_t *job) {
    job->list_prev = bg->pending_tail;
    job->list_next = NULL;
    if (bg->pending_tail) {
        bg->pending_tail->list_next = job;
    } else {
        bg->pending_head = job;
    }
    bg->pending_tail = job;
    job->in_pending = true;
}

static void pending_remove_locked(stag_bg_jit_t *bg, stag_bg_jit_job_t *job) {
    if (!job->in_pending) return;
    if (job->list_prev) {
        job->list_prev->list_next = job->list_next;
    } else {
        bg->pending_head = job->list_next;
    }
    if (job->list_next) {
        job->list_next->list_prev = job->list_prev;
    } else {
        bg->pending_tail = job->list_prev;
    }
    job->list_prev = NULL;
    job->list_next = NULL;
    job->in_pending = false;
}

static void queue_push_locked(stag_bg_jit_t *bg, stag_bg_jit_job_t *job) {
    job->list_prev = bg->queue_tail;
    job->list_next = NULL;
    if (bg->queue_tail) {
        bg->queue_tail->list_next = job;
    } else {
        bg->queue_head = job;
    }
    bg->queue_tail = job;
    job->in_queue = true;
}

static void queue_remove_locked(stag_bg_jit_t *bg, stag_bg_jit_job_t *job) {
    if (!job->in_queue) return;
    if (job->list_prev) {
        job->list_prev->list_next = job->list_next;
    } else {
        bg->queue_head = job->list_next;
    }
    if (job->list_next) {
        job->list_next->list_prev = job->list_prev;
    } else {
        bg->queue_tail = job->list_prev;
    }
    job->list_prev = NULL;
    job->list_next = NULL;
    job->in_queue = false;
}

static stag_bg_jit_job_t *queue_pop_locked(stag_bg_jit_t *bg) {
    stag_bg_jit_job_t *job = bg->queue_head;
    if (!job) return NULL;
    queue_remove_locked(bg, job);
    return job;
}

/* ============================================================================
 * Job lookup & revision helpers (caller holds bg->mu)
 * ============================================================================ */

static stag_bg_jit_job_t *find_job_locked(const stag_bg_jit_t *bg,
                                          stag_bg_jit_handle_t handle) {
    if (!bg || handle == 0u || handle > (uint64_t)bg->job_count) return NULL;
    stag_bg_jit_job_t *job = bg->jobs[(size_t)(handle - 1u)];
    return (job && job->id == handle) ? job : NULL;
}

static bool reserve_job_slot_locked(stag_bg_jit_t *bg) {
    if (bg->job_count < bg->job_cap) return true;
    size_t nc = bg->job_cap ? bg->job_cap * 2u : 16u;
    if (nc < bg->job_cap || nc > SIZE_MAX / sizeof *bg->jobs) return false;
    stag_bg_jit_job_t **nj = realloc(bg->jobs, nc * sizeof *nj);
    if (!nj) return false;
    bg->jobs = nj;
    bg->job_cap = nc;
    return true;
}

static bool is_job_superseded_locked(stag_bg_jit_t *bg, const stag_bg_jit_job_t *job) {
    return stag_interop_check_revision_stale(bg->session, job->vm_mod, job->revision,
                                             /*record_if_active=*/false);
}

/* Cancel any non-terminal job for `vm_mod` whose revision satisfies the
   predicate (either `< threshold` for supersede, or `<= threshold` for post-publish). */
static bool cancel_matching_jobs_locked(stag_bg_jit_t *bg,
                                        const stag_vm_module_t *vm_mod,
                                        uint64_t threshold,
                                        bool inclusive,
                                        stag_bg_jit_handle_t exclude_id) {
    bool transitioned_any = false;
    for (size_t i = 0; i < bg->job_count; ++i) {
        stag_bg_jit_job_t *j = bg->jobs[i];
        if (!j || j->vm_mod != vm_mod || j->id == exclude_id) continue;
        bool stale = inclusive ? (j->revision <= threshold) : (j->revision < threshold);
        if (!stale) continue;
        if (j->status == STAG_BG_JIT_PENDING_HOT) {
            pending_remove_locked(bg, j);
            j->cancelled = true;
            j->status = STAG_BG_JIT_CANCELLED;
            free_job_payload(j);
            transitioned_any = true;
        } else if (j->status == STAG_BG_JIT_QUEUED) {
            queue_remove_locked(bg, j);
            j->cancelled = true;
            j->status = STAG_BG_JIT_CANCELLED;
            free_job_payload(j);
            transitioned_any = true;
        } else if (j->status == STAG_BG_JIT_COMPILING) {
            j->cancelled = true;
        }
    }
    return transitioned_any;
}

/* ============================================================================
 * Background worker thread
 *
 * STRICT SINGLE-MUTATOR ISOLATION (N5):
 * This function NEVER accesses `stag_rt_t`, `stag_rt_current()`, or
 * `stag_vm_module_t` internals. It operates solely on the job's immutable
 * owned snapshots, thread-safe `stag_orc_t`, the session's pointer-stable
 * `stag_dispatch_slot_t` array, and the leaf-locked stub registry.
 * ============================================================================ */

static void *bg_jit_worker_main(void *arg) {
    stag_bg_jit_t *bg = (stag_bg_jit_t *)arg;
    for (;;) {
        pthread_mutex_lock(&bg->mu);
        while (!bg->shutdown && bg->queue_head == NULL) {
            pthread_cond_wait(&bg->work_cond, &bg->mu);
        }
        if (bg->shutdown) {
            pthread_mutex_unlock(&bg->mu);
            return NULL;
        }
        stag_bg_jit_job_t *job = queue_pop_locked(bg);
        if (!job) {
            pthread_mutex_unlock(&bg->mu);
            continue;
        }
        if (job->cancelled || is_job_superseded_locked(bg, job)) {
            job->cancelled = true;
            job->status = STAG_BG_JIT_CANCELLED;
            free_job_payload(job);
            pthread_cond_broadcast(&bg->done_cond);
            pthread_mutex_unlock(&bg->mu);
            continue;
        }
        job->status = STAG_BG_JIT_COMPILING;
        pthread_mutex_unlock(&bg->mu);

        /* Heavy compilation runs completely outside bg->mu (and IR parsing +
           PassBuilder optimization run lock-free outside orc->mu!). */
        char *err = NULL;
        bool ok = false;
        void *bind_addr = NULL;
        void *const *compiled_fns = NULL;

        if (stag_orc_load_ir_opt(bg->orc, job->orc_module_name,
                                 job->ir_text, job->ir_len,
                                 job->opt_level, &err) != 0) {
            if (!err) err = dup_cstr("stag_bg_jit: ORC load failed");
            goto finish_compile;
        }

        size_t plen = strlen(job->prefix);
        char *sym_buf = malloc(plen + 16u);
        if (!sym_buf) {
            err = dup_cstr("stag_bg_jit: out of memory");
            goto finish_compile;
        }

        char *orc_err = NULL;
        snprintf(sym_buf, plen + 16u, "%s_meta", job->prefix);
        const stag_tiered_meta_t *meta = (const stag_tiered_meta_t *)
            stag_orc_lookup(bg->orc, job->orc_module_name, sym_buf, &orc_err);
        if (!meta) {
            err = fmt_alloc("stag_bg_jit: missing %s (%s)",
                            sym_buf, orc_err ? orc_err : "lookup failed");
            free(orc_err);
            free(sym_buf);
            goto finish_compile;
        }

        snprintf(sym_buf, plen + 16u, "%s_bind", job->prefix);
        bind_addr = stag_orc_lookup(bg->orc, job->orc_module_name, sym_buf, &orc_err);
        if (!bind_addr) {
            err = fmt_alloc("stag_bg_jit: missing %s (%s)",
                            sym_buf, orc_err ? orc_err : "lookup failed");
            free(orc_err);
            free(sym_buf);
            goto finish_compile;
        }

        snprintf(sym_buf, plen + 16u, "%s_fns", job->prefix);
        compiled_fns = (void *const *)
            stag_orc_lookup(bg->orc, job->orc_module_name, sym_buf, &orc_err);
        if (!compiled_fns) {
            err = fmt_alloc("stag_bg_jit: missing %s (%s)",
                            sym_buf, orc_err ? orc_err : "lookup failed");
            free(orc_err);
            free(sym_buf);
            goto finish_compile;
        }
        free(sym_buf);

        if (meta->sig_hash != job->expected_sig_hash ||
            meta->fn_count != job->fn_count ||
            meta->global_count != job->global_count ||
            meta->static_count != job->static_count ||
            meta->exn_count != job->exn_count) {
            err = fmt_alloc(
                "stag_bg_jit: metadata mismatch "
                "(got hash=0x%" PRIx64 " fns=%" PRIu32 " g=%" PRIu32 " s=%" PRIu32 " e=%" PRIu32
                ", expected hash=0x%" PRIx64 " fns=%" PRIu32 " g=%" PRIu32 " s=%" PRIu32 " e=%" PRIu32 ")",
                meta->sig_hash, meta->fn_count, meta->global_count, meta->static_count, meta->exn_count,
                job->expected_sig_hash, job->fn_count, job->global_count, job->static_count, job->exn_count);
            goto finish_compile;
        }

        ok = true;

    finish_compile:
        pthread_mutex_lock(&bg->mu);
        if (bg->shutdown || job->cancelled) {
            free(err);
            job->cancelled = true;
            job->status = STAG_BG_JIT_CANCELLED;
            free_job_payload(job);
            pthread_cond_broadcast(&bg->done_cond);
            pthread_mutex_unlock(&bg->mu);
            continue;
        }
        if (!ok) {
            job->err_msg = err ? err : dup_cstr("stag_bg_jit: compilation failed");
            job->status = STAG_BG_JIT_FAILED;
            free_job_payload(job);
            pthread_cond_broadcast(&bg->done_cond);
            pthread_mutex_unlock(&bg->mu);
            continue;
        }

        /* Single serialised commit path on session->mu (strict lock ordering:
           bg->mu -> session->mu -> orc->mu | g_stub_registry_mu | vm_modules_mu):
           checks monotonic revision, validates ALL compiled pointers against
           BOTH g_stub_set AND registered VM entry ranges, claims bind_addr on
           ORC, invokes @<prefix>_bind from our immutable snapshots, and
           publishes all slots[i].target via memory_order_release! */
        bool stale = false;
        char *commit_err = NULL;
        stag_interop_status_t commit_st = stag_interop_commit_tiered_module(
            bg->session, job->vm_mod,
            /*check_revision=*/true, job->revision, /*publish_all=*/true,
            bind_addr, compiled_fns, job->fn_count,
            job->global_ptrs, job->static_ptrs, job->exn_ids, job->stub_ptrs,
            "stag_bg_jit", &stale, &commit_err);
        if (stale) {
            free(commit_err);
            job->cancelled = true;
            job->status = STAG_BG_JIT_CANCELLED;
        } else if (commit_st != STAG_INTEROP_OK) {
            job->err_msg = commit_err ? commit_err : dup_cstr("stag_bg_jit: tier-up commit failed");
            job->status = STAG_BG_JIT_FAILED;
        } else {
            free(commit_err);
            (void)cancel_matching_jobs_locked(bg, job->vm_mod, job->revision,
                                              /*inclusive=*/true, job->id);
            job->status = STAG_BG_JIT_READY;
        }

        free_job_payload(job);
        pthread_cond_broadcast(&bg->done_cond);
        pthread_mutex_unlock(&bg->mu);
    }
}

/* ============================================================================
 * Public API: Lifecycle
 * ============================================================================ */

stag_bg_jit_t *stag_bg_jit_create(stag_interop_session_t *session,
                                  uint32_t num_workers,
                                  char **err_out) {
    clear_err(err_out);
    if (!session) {
        set_err(err_out, "stag_bg_jit_create: session must not be NULL");
        return NULL;
    }
    stag_orc_t *orc = stag_interop_orc(session);
    stag_rt_t *rt = stag_interop_rt(session);
    if (!orc || !rt) {
        set_err(err_out, "stag_bg_jit_create: invalid interop session");
        return NULL;
    }

    if (num_workers == 0u) num_workers = 1u;
    if (num_workers > STAG_BG_JIT_MAX_WORKERS) num_workers = STAG_BG_JIT_MAX_WORKERS;

    stag_bg_jit_t *bg = calloc(1, sizeof *bg);
    if (!bg) {
        set_err(err_out, "stag_bg_jit_create: out of memory");
        return NULL;
    }
    bg->session = session;
    bg->orc = orc;
    bg->rt = rt;

    if (!stag_interop_claim_bg_jit(session, bg)) {
        free(bg);
        set_err(err_out, "stag_bg_jit_create: interop session already has an attached background JIT");
        return NULL;
    }

    if (pthread_mutex_init(&bg->mu, NULL) != 0) {
        stag_interop_release_bg_jit(session, bg);
        free(bg);
        set_err(err_out, "stag_bg_jit_create: mutex init failed");
        return NULL;
    }
    if (pthread_cond_init(&bg->work_cond, NULL) != 0) {
        pthread_mutex_destroy(&bg->mu);
        stag_interop_release_bg_jit(session, bg);
        free(bg);
        set_err(err_out, "stag_bg_jit_create: work_cond init failed");
        return NULL;
    }

#if STAG_BG_USE_MONOTONIC_COND
    pthread_condattr_t cond_attr;
    if (pthread_condattr_init(&cond_attr) != 0) {
        pthread_cond_destroy(&bg->work_cond);
        pthread_mutex_destroy(&bg->mu);
        stag_interop_release_bg_jit(session, bg);
        free(bg);
        set_err(err_out, "stag_bg_jit_create: condattr init failed");
        return NULL;
    }
    bool done_cond_ok = (pthread_condattr_setclock(&cond_attr, CLOCK_MONOTONIC) == 0 &&
                         pthread_cond_init(&bg->done_cond, &cond_attr) == 0);
    pthread_condattr_destroy(&cond_attr);
    if (!done_cond_ok) {
        pthread_cond_destroy(&bg->work_cond);
        pthread_mutex_destroy(&bg->mu);
        stag_interop_release_bg_jit(session, bg);
        free(bg);
        set_err(err_out, "stag_bg_jit_create: done_cond init failed");
        return NULL;
    }
#else
    if (pthread_cond_init(&bg->done_cond, NULL) != 0) {
        pthread_cond_destroy(&bg->work_cond);
        pthread_mutex_destroy(&bg->mu);
        stag_interop_release_bg_jit(session, bg);
        free(bg);
        set_err(err_out, "stag_bg_jit_create: done_cond init failed");
        return NULL;
    }
#endif

    if (pthread_cond_init(&bg->drain_cond, NULL) != 0) {
        pthread_cond_destroy(&bg->done_cond);
        pthread_cond_destroy(&bg->work_cond);
        pthread_mutex_destroy(&bg->mu);
        stag_interop_release_bg_jit(session, bg);
        free(bg);
        set_err(err_out, "stag_bg_jit_create: drain_cond init failed");
        return NULL;
    }

    bg->workers = calloc(num_workers, sizeof *bg->workers);
    if (!bg->workers) {
        pthread_cond_destroy(&bg->drain_cond);
        pthread_cond_destroy(&bg->done_cond);
        pthread_cond_destroy(&bg->work_cond);
        pthread_mutex_destroy(&bg->mu);
        stag_interop_release_bg_jit(session, bg);
        free(bg);
        set_err(err_out, "stag_bg_jit_create: out of memory");
        return NULL;
    }

    uint32_t started = 0u;
    for (uint32_t i = 0; i < num_workers; ++i) {
        if (pthread_create(&bg->workers[i], NULL, bg_jit_worker_main, bg) != 0) {
            pthread_mutex_lock(&bg->mu);
            bg->shutdown = true;
            pthread_cond_broadcast(&bg->work_cond);
            pthread_mutex_unlock(&bg->mu);
            for (uint32_t j = 0; j < started; ++j) {
                pthread_join(bg->workers[j], NULL);
            }
            free(bg->workers);
            pthread_cond_destroy(&bg->drain_cond);
            pthread_cond_destroy(&bg->done_cond);
            pthread_cond_destroy(&bg->work_cond);
            pthread_mutex_destroy(&bg->mu);
            stag_interop_release_bg_jit(session, bg);
            free(bg);
            set_err(err_out, "stag_bg_jit_create: failed to create worker thread");
            return NULL;
        }
        started++;
    }
    bg->num_workers = started;
    return bg;
}

void stag_bg_jit_shutdown(stag_bg_jit_t *bg) {
    if (!bg) return;

    pthread_mutex_lock(&bg->mu);
    if (!bg->shutdown) {
        bg->shutdown = true;
        while (bg->pending_head) {
            stag_bg_jit_job_t *j = bg->pending_head;
            pending_remove_locked(bg, j);
            j->cancelled = true;
            j->status = STAG_BG_JIT_CANCELLED;
            free_job_payload(j);
        }
        while (bg->queue_head) {
            stag_bg_jit_job_t *j = queue_pop_locked(bg);
            j->cancelled = true;
            j->status = STAG_BG_JIT_CANCELLED;
            free_job_payload(j);
        }
        for (size_t i = 0; i < bg->job_count; ++i) {
            if (bg->jobs[i] && bg->jobs[i]->status == STAG_BG_JIT_COMPILING) {
                bg->jobs[i]->cancelled = true;
            }
        }
        pthread_cond_broadcast(&bg->work_cond);
        pthread_cond_broadcast(&bg->done_cond);
    }

    bool do_join = false;
    if (!bg->workers_joining && !bg->workers_joined) {
        bg->workers_joining = true;
        do_join = true;
    } else {
        while (!bg->workers_joined) {
            pthread_cond_wait(&bg->drain_cond, &bg->mu);
        }
    }
    pthread_mutex_unlock(&bg->mu);

    if (do_join) {
        for (uint32_t i = 0; i < bg->num_workers; ++i) {
            pthread_join(bg->workers[i], NULL);
        }
        pthread_mutex_lock(&bg->mu);
        bg->workers_joined = true;
        pthread_cond_broadcast(&bg->drain_cond);
        pthread_mutex_unlock(&bg->mu);
    }
}

void stag_bg_jit_destroy(stag_bg_jit_t *bg) {
    if (!bg) return;

    stag_bg_jit_shutdown(bg);

    pthread_mutex_lock(&bg->mu);
    while (bg->active_waiters > 0u) {
        pthread_cond_wait(&bg->drain_cond, &bg->mu);
    }
    pthread_mutex_unlock(&bg->mu);

    stag_interop_release_bg_jit(bg->session, bg);

    for (size_t i = 0; i < bg->job_count; ++i) {
        free_job_all(bg->jobs[i]);
    }
    free(bg->jobs);
    free(bg->workers);
    pthread_cond_destroy(&bg->drain_cond);
    pthread_cond_destroy(&bg->done_cond);
    pthread_cond_destroy(&bg->work_cond);
    pthread_mutex_destroy(&bg->mu);
    free(bg);
}

/* ============================================================================
 * Public API: Submission, Threshold Registration, Hot Polling & Cancellation
 * ============================================================================ */

static stag_interop_status_t bg_jit_enqueue_impl(stag_bg_jit_t *bg,
                                                 stag_vm_module_t *vm_mod,
                                                 uint64_t revision,
                                                 int opt_level,
                                                 bool is_threshold,
                                                 uint64_t hot_threshold,
                                                 const char *orc_module_name,
                                                 const char *prefix,
                                                 const char *ir_text,
                                                 size_t ir_len,
                                                 stag_bg_jit_handle_t *handle_out,
                                                 char **err_out) {
    clear_err(err_out);
    if (handle_out) *handle_out = 0u;
    if (!bg || !vm_mod || !orc_module_name || !orc_module_name[0] ||
        !prefix || !prefix[0] || (!ir_text && ir_len > 0u)) {
        set_err(err_out, "stag_bg_jit: invalid arguments");
        return STAG_INTEROP_ERR_INVALID_ARG;
    }
    if (opt_level < 0 || opt_level > 3) {
        set_err(err_out, "stag_bg_jit: opt_level must be in 0..3");
        return STAG_INTEROP_ERR_INVALID_ARG;
    }
    size_t plen = strlen(prefix);
    if (plen > SIZE_MAX - 16u || ir_len > SIZE_MAX - 1u) {
        set_err(err_out, "stag_bg_jit: prefix or IR buffer too large");
        return STAG_INTEROP_ERR_INVALID_ARG;
    }
    if (stag_rt_current() != bg->rt) {
        set_err(err_out, "stag_bg_jit: submission must occur on session->rt's mutator thread");
        return STAG_INTEROP_ERR_INVALID_ARG;
    }

    stag_dispatch_slot_t *slots = NULL;
    uint32_t fn_count = 0u;
    if (!stag_interop_lookup_vm_mod_slots(bg->session, vm_mod, &slots, &fn_count) ||
        !slots || fn_count == 0u) {
        set_err(err_out, "stag_bg_jit: VM module is not registered in interop session");
        return STAG_INTEROP_ERR_INVALID_ARG;
    }
    if (!stag_vm_is_initialized(vm_mod)) {
        set_err(err_out, "stag_bg_jit: VM module must be initialized before submitting JIT job");
        return STAG_INTEROP_ERR_VM;
    }

    /* Snapshot ALL authoritative VM module metadata on the mutator thread now
       so background workers never touch stag_vm_module_t or stag_rt_t. */
    uint64_t expected_sig_hash = stag_vm_module_sig_hash(vm_mod);
    uint32_t global_count = stag_vm_global_count(vm_mod);
    uint32_t static_count = 0u;
    void *const *vm_statics = stag_vm_static_ptrs(vm_mod, &static_count);
    uint32_t exn_count = 0u;
    const uint32_t *vm_exns = stag_vm_exn_ids(vm_mod, &exn_count);
    uint32_t code_count = 0u;
    void *const *vm_stubs = stag_vm_fn_code_ptrs(vm_mod, &code_count);
    if (code_count != fn_count || !vm_stubs) {
        set_err(err_out, "stag_bg_jit: VM module dispatch table mismatch");
        return STAG_INTEROP_ERR_VM;
    }

    stag_bg_jit_job_t *job = calloc(1, sizeof *job);
    if (!job) {
        set_err(err_out, "stag_bg_jit: out of memory");
        return STAG_INTEROP_ERR_OOM;
    }

    job->vm_mod = vm_mod;
    job->revision = revision;
    job->opt_level = opt_level;
    job->hot_threshold = hot_threshold;
    job->expected_sig_hash = expected_sig_hash;
    job->fn_count = fn_count;
    job->global_count = global_count;
    job->static_count = static_count;
    job->exn_count = exn_count;
    job->slots = slots;

    job->orc_module_name = dup_cstr(orc_module_name);
    job->prefix = dup_cstr(prefix);
    job->ir_text = malloc(ir_len + 1u);
    if (!job->orc_module_name || !job->prefix || !job->ir_text) {
        free_job_all(job);
        set_err(err_out, "stag_bg_jit: out of memory");
        return STAG_INTEROP_ERR_OOM;
    }
    if (ir_len > 0u) memcpy(job->ir_text, ir_text, ir_len);
    job->ir_text[ir_len] = '\0';
    job->ir_len = ir_len;

    if (global_count > 0u) {
        job->global_ptrs = malloc((size_t)global_count * sizeof *job->global_ptrs);
        if (!job->global_ptrs) {
            free_job_all(job);
            set_err(err_out, "stag_bg_jit: out of memory");
            return STAG_INTEROP_ERR_OOM;
        }
        for (uint32_t i = 0; i < global_count; ++i) {
            job->global_ptrs[i] = stag_vm_global_ptr(vm_mod, i);
            if (!job->global_ptrs[i]) {
                free_job_all(job);
                set_err(err_out, "stag_bg_jit: missing VM global pointer %" PRIu32, i);
                return STAG_INTEROP_ERR_VM;
            }
        }
    }
    if (static_count > 0u) {
        if (!vm_statics) {
            free_job_all(job);
            set_err(err_out, "stag_bg_jit: missing VM static pointers");
            return STAG_INTEROP_ERR_VM;
        }
        job->static_ptrs = malloc((size_t)static_count * sizeof *job->static_ptrs);
        if (!job->static_ptrs) {
            free_job_all(job);
            set_err(err_out, "stag_bg_jit: out of memory");
            return STAG_INTEROP_ERR_OOM;
        }
        memcpy(job->static_ptrs, vm_statics, (size_t)static_count * sizeof *job->static_ptrs);
    }
    if (exn_count > 0u) {
        if (!vm_exns) {
            free_job_all(job);
            set_err(err_out, "stag_bg_jit: missing VM exception ids");
            return STAG_INTEROP_ERR_VM;
        }
        job->exn_ids = malloc((size_t)exn_count * sizeof *job->exn_ids);
        if (!job->exn_ids) {
            free_job_all(job);
            set_err(err_out, "stag_bg_jit: out of memory");
            return STAG_INTEROP_ERR_OOM;
        }
        memcpy(job->exn_ids, vm_exns, (size_t)exn_count * sizeof *job->exn_ids);
    }
    job->stub_ptrs = malloc((size_t)fn_count * sizeof *job->stub_ptrs);
    if (!job->stub_ptrs) {
        free_job_all(job);
        set_err(err_out, "stag_bg_jit: out of memory");
        return STAG_INTEROP_ERR_OOM;
    }
    memcpy(job->stub_ptrs, vm_stubs, (size_t)fn_count * sizeof *job->stub_ptrs);

    pthread_mutex_lock(&bg->mu);
    if (bg->shutdown) {
        pthread_mutex_unlock(&bg->mu);
        free_job_all(job);
        set_err(err_out, "stag_bg_jit: background JIT is shutting down");
        return STAG_INTEROP_ERR_INVALID_ARG;
    }

    /* Pre-reserve job slot BEFORE reserving orc_module_name so an OOM failure
       never leaks a reserved name in bg->orc! */
    if (!reserve_job_slot_locked(bg)) {
        pthread_mutex_unlock(&bg->mu);
        free_job_all(job);
        set_err(err_out, "stag_bg_jit: out of memory");
        return STAG_INTEROP_ERR_OOM;
    }

    /* Deterministically reserve orc_module_name on bg->orc for its entire
       lifetime (persists across stag_bg_jit destroy/recreate and also checks
       modules already loaded into bg->orc; lock order: bg->mu -> orc->mu). */
    if (stag_orc_reserve_module_name(bg->orc, orc_module_name) != 0) {
        pthread_mutex_unlock(&bg->mu);
        free_job_all(job);
        set_err(err_out, "stag_bg_jit: duplicate orc_module_name: %s", orc_module_name);
        return STAG_INTEROP_ERR_ALREADY_REGISTERED;
    }

    stag_bg_jit_handle_t id = (stag_bg_jit_handle_t)(bg->job_count + 1u);
    job->id = id;
    bg->jobs[bg->job_count++] = job;

    if (stag_interop_check_revision_stale(bg->session, vm_mod, revision,
                                          /*record_if_active=*/true)) {
        job->cancelled = true;
        job->status = STAG_BG_JIT_CANCELLED;
        free_job_payload(job);
    } else if (is_threshold) {
        job->status = STAG_BG_JIT_PENDING_HOT;
        pending_push_locked(bg, job);
    } else {
        job->status = STAG_BG_JIT_QUEUED;
        queue_push_locked(bg, job);
        pthread_cond_signal(&bg->work_cond);
    }
    pthread_mutex_unlock(&bg->mu);

    if (handle_out) *handle_out = id;
    return STAG_INTEROP_OK;
}

stag_interop_status_t stag_bg_jit_submit(stag_bg_jit_t *bg,
                                         stag_vm_module_t *vm_mod,
                                         uint64_t revision,
                                         int opt_level,
                                         const char *orc_module_name,
                                         const char *prefix,
                                         const char *ir_text,
                                         size_t ir_len,
                                         stag_bg_jit_handle_t *handle_out,
                                         char **err_out) {
    return bg_jit_enqueue_impl(bg, vm_mod, revision, opt_level,
                               /*is_threshold=*/false, 0u,
                               orc_module_name, prefix, ir_text, ir_len,
                               handle_out, err_out);
}

stag_interop_status_t stag_bg_jit_register_threshold(stag_bg_jit_t *bg,
                                                     stag_vm_module_t *vm_mod,
                                                     uint64_t revision,
                                                     int opt_level,
                                                     uint64_t hot_threshold,
                                                     const char *orc_module_name,
                                                     const char *prefix,
                                                     const char *ir_text,
                                                     size_t ir_len,
                                                     stag_bg_jit_handle_t *handle_out,
                                                     char **err_out) {
    return bg_jit_enqueue_impl(bg, vm_mod, revision, opt_level,
                               /*is_threshold=*/true, hot_threshold,
                               orc_module_name, prefix, ir_text, ir_len,
                               handle_out, err_out);
}

uint32_t stag_bg_jit_poll_hot(stag_bg_jit_t *bg) {
    if (!bg) return 0u;
    uint32_t enqueued = 0u;
    bool cancelled_any = false;

    pthread_mutex_lock(&bg->mu);
    if (!bg->shutdown) {
        stag_bg_jit_job_t *j = bg->pending_head;
        while (j) {
            stag_bg_jit_job_t *next = j->list_next;
            if (j->cancelled || is_job_superseded_locked(bg, j)) {
                pending_remove_locked(bg, j);
                j->cancelled = true;
                j->status = STAG_BG_JIT_CANCELLED;
                free_job_payload(j);
                cancelled_any = true;
                j = next;
                continue;
            }
            uint64_t total_calls = 0u;
            for (uint32_t i = 0; i < j->fn_count; ++i) {
                uint64_t c = stag_atomic_u64_load(&j->slots[i].calls);
                if (total_calls > UINT64_MAX - c) {
                    total_calls = UINT64_MAX;
                    break;
                }
                total_calls += c;
            }
            if (total_calls >= j->hot_threshold) {
                pending_remove_locked(bg, j);
                j->status = STAG_BG_JIT_QUEUED;
                queue_push_locked(bg, j);
                enqueued++;
            }
            j = next;
        }
        if (enqueued == 1u) {
            pthread_cond_signal(&bg->work_cond);
        } else if (enqueued > 1u) {
            pthread_cond_broadcast(&bg->work_cond);
        }
        if (cancelled_any) {
            pthread_cond_broadcast(&bg->done_cond);
        }
    }
    pthread_mutex_unlock(&bg->mu);
    return enqueued;
}

void stag_bg_jit_cancel(stag_bg_jit_t *bg, stag_bg_jit_handle_t handle) {
    if (!bg || handle == 0u) return;
    pthread_mutex_lock(&bg->mu);
    stag_bg_jit_job_t *job = find_job_locked(bg, handle);
    if (job) {
        if (job->status == STAG_BG_JIT_PENDING_HOT) {
            pending_remove_locked(bg, job);
            job->cancelled = true;
            job->status = STAG_BG_JIT_CANCELLED;
            free_job_payload(job);
            pthread_cond_broadcast(&bg->done_cond);
        } else if (job->status == STAG_BG_JIT_QUEUED) {
            queue_remove_locked(bg, job);
            job->cancelled = true;
            job->status = STAG_BG_JIT_CANCELLED;
            free_job_payload(job);
            pthread_cond_broadcast(&bg->done_cond);
        } else if (job->status == STAG_BG_JIT_COMPILING) {
            job->cancelled = true;
        }
    }
    pthread_mutex_unlock(&bg->mu);
}

stag_interop_status_t stag_bg_jit_supersede(stag_bg_jit_t *bg,
                                            stag_vm_module_t *vm_mod,
                                            uint64_t min_revision) {
    if (!bg || !vm_mod) return STAG_INTEROP_ERR_INVALID_ARG;
    pthread_mutex_lock(&bg->mu);
    stag_interop_status_t st =
        stag_interop_supersede_vm_mod(bg->session, vm_mod, min_revision);
    if (st != STAG_INTEROP_OK) {
        pthread_mutex_unlock(&bg->mu);
        return st;
    }
    if (cancel_matching_jobs_locked(bg, vm_mod, min_revision, /*inclusive=*/false, 0u)) {
        pthread_cond_broadcast(&bg->done_cond);
    }
    pthread_mutex_unlock(&bg->mu);
    return STAG_INTEROP_OK;
}

/* ============================================================================
 * Public API: Status & Waiting
 * ============================================================================ */

static void copy_job_error_locked(const stag_bg_jit_job_t *job, char **err_copy_out) {
    if (!err_copy_out) return;
    if (job && job->status == STAG_BG_JIT_FAILED) {
        *err_copy_out = dup_cstr(job->err_msg ? job->err_msg : "stag_bg_jit: compilation failed");
    } else {
        *err_copy_out = NULL;
    }
}

stag_bg_jit_status_t stag_bg_jit_status(stag_bg_jit_t *bg,
                                        stag_bg_jit_handle_t handle,
                                        char **err_copy_out) {
    clear_err(err_copy_out);
    if (!bg || handle == 0u) {
        set_err(err_copy_out, "stag_bg_jit_status: invalid handle");
        return STAG_BG_JIT_FAILED;
    }
    pthread_mutex_lock(&bg->mu);
    stag_bg_jit_job_t *job = find_job_locked(bg, handle);
    if (!job) {
        pthread_mutex_unlock(&bg->mu);
        set_err(err_copy_out, "stag_bg_jit_status: unknown job handle");
        return STAG_BG_JIT_FAILED;
    }
    stag_bg_jit_status_t st = job->status;
    copy_job_error_locked(job, err_copy_out);
    pthread_mutex_unlock(&bg->mu);
    return st;
}

stag_bg_jit_status_t stag_bg_jit_wait(stag_bg_jit_t *bg,
                                      stag_bg_jit_handle_t handle,
                                      uint64_t timeout_ms,
                                      char **err_copy_out) {
    clear_err(err_copy_out);
    if (!bg || handle == 0u) {
        set_err(err_copy_out, "stag_bg_jit_wait: invalid handle");
        return STAG_BG_JIT_FAILED;
    }
    pthread_mutex_lock(&bg->mu);
    stag_bg_jit_job_t *job = find_job_locked(bg, handle);
    if (!job) {
        pthread_mutex_unlock(&bg->mu);
        set_err(err_copy_out, "stag_bg_jit_wait: unknown job handle");
        return STAG_BG_JIT_FAILED;
    }

    bg->active_waiters++;

    if (timeout_ms == 0u) {
        while (!status_is_terminal(job->status) && !bg->shutdown) {
            pthread_cond_wait(&bg->done_cond, &bg->mu);
        }
    } else if (!status_is_terminal(job->status) && !bg->shutdown) {
        struct timespec deadline;
        if (clock_gettime(STAG_BG_WAIT_CLOCK, &deadline) == 0) {
            uint64_t add_sec = timeout_ms / 1000u;
            uint64_t add_nsec = (timeout_ms % 1000u) * UINT64_C(1000000);
            uint64_t total_nsec = (uint64_t)deadline.tv_nsec + add_nsec;
            add_sec += total_nsec / UINT64_C(1000000000);
            deadline.tv_nsec = (long)(total_nsec % UINT64_C(1000000000));
            deadline.tv_sec += (time_t)add_sec;

            while (!status_is_terminal(job->status) && !bg->shutdown) {
                int rc = pthread_cond_timedwait(&bg->done_cond, &bg->mu, &deadline);
                if (rc != 0) break;
            }
        }
    }

    stag_bg_jit_status_t st = job->status;
    if (!status_is_terminal(st) && bg->shutdown) {
        st = STAG_BG_JIT_CANCELLED;
    }
    if (st == STAG_BG_JIT_FAILED) {
        copy_job_error_locked(job, err_copy_out);
    }
    bg->active_waiters--;
    if (bg->active_waiters == 0u && bg->shutdown) {
        pthread_cond_broadcast(&bg->drain_cond);
    }
    pthread_mutex_unlock(&bg->mu);
    return st;
}

size_t stag_bg_jit_active_waiters_for_test(stag_bg_jit_t *bg) {
    if (!bg) return 0u;
    pthread_mutex_lock(&bg->mu);
    size_t n = bg->active_waiters;
    pthread_mutex_unlock(&bg->mu);
    return n;
}
