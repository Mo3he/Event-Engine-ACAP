#include "runner.h"

#include <string.h>

/* Enough for several rules stuck on unreachable devices at once while the
 * others keep running. */
#define RUNNER_THREADS 8
#define ENGINE_LANE "_engine_"

typedef struct {
    GMutex mutex;
    GCond cond;
    gboolean done;
} Waiter;

typedef struct {
    RunnerFunc fn;
    gpointer data;
    GDestroyNotify destroy;
    guint timer;
    Waiter* waiter;
} Job;

typedef struct {
    char* key;
    GQueue jobs;
    gboolean scheduled;
} Lane;

static GMutex lock;
static GHashTable* lanes;      /* key → Lane, only while it has work */
/* id → GSource of each timer that has not fired, holding a ref: cancelling
 * from a worker must not find a source the main loop is freeing. */
static GHashTable* timers;
static GThreadPool* pool;
static gboolean stopping;
static __thread const char* current_key;
static __thread guint current_timer;

static void job_finish(Job* job) {
    if (job->destroy) job->destroy(job->data);
    if (job->waiter) {
        g_mutex_lock(&job->waiter->mutex);
        job->waiter->done = TRUE;
        g_cond_signal(&job->waiter->cond);
        g_mutex_unlock(&job->waiter->mutex);
    }
    g_free(job);
}

static void job_run(Job* job, const char* key) {
    const char* outer_key = current_key;
    guint outer_timer = current_timer;
    current_key = key;
    current_timer = job->timer;
    job->fn(job->data);
    current_key = outer_key;
    current_timer = outer_timer;
}

static void lane_free(gpointer p) {
    Lane* lane = p;
    Job* job;
    while ((job = g_queue_pop_head(&lane->jobs)))
        job_finish(job);
    g_free(lane->key);
    g_free(lane);
}

/* One job per turn, then the lane goes to the back of the pool's queue, so a
 * busy rule cannot starve the others. */
static void lane_turn(gpointer data, gpointer user_data) {
    (void)user_data;
    Lane* lane = data;
    g_mutex_lock(&lock);
    Job* job = g_queue_pop_head(&lane->jobs);
    g_mutex_unlock(&lock);
    if (job) {
        job_run(job, lane->key);
        job_finish(job);
    }
    g_mutex_lock(&lock);
    if (g_queue_is_empty(&lane->jobs) || stopping) {
        lane->scheduled = FALSE;
        if (g_queue_is_empty(&lane->jobs))
            g_hash_table_remove(lanes, lane->key);
    } else {
        g_thread_pool_push(pool, lane, NULL);
    }
    g_mutex_unlock(&lock);
}

void Runner_Start(void) {
    g_mutex_lock(&lock);
    if (!pool) {
        lanes = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, lane_free);
        stopping = FALSE;
        pool = g_thread_pool_new(lane_turn, NULL, RUNNER_THREADS, FALSE, NULL);
    }
    g_mutex_unlock(&lock);
}

void Runner_Stop(void) {
    g_mutex_lock(&lock);
    GThreadPool* p = pool;
    stopping = TRUE;
    g_mutex_unlock(&lock);
    if (!p) return;
    g_thread_pool_free(p, TRUE, TRUE);
    g_mutex_lock(&lock);
    pool = NULL;
    GHashTable* left = lanes;
    lanes = NULL;
    g_mutex_unlock(&lock);
    if (left) g_hash_table_destroy(left);
}

static void post_job(const char* key, Job* job) {
    if (!key || !key[0]) key = ENGINE_LANE;
    g_mutex_lock(&lock);
    if (!pool || stopping) {
        g_mutex_unlock(&lock);
        job_run(job, key);
        job_finish(job);
        return;
    }
    Lane* lane = g_hash_table_lookup(lanes, key);
    if (!lane) {
        lane = g_new0(Lane, 1);
        lane->key = g_strdup(key);
        g_queue_init(&lane->jobs);
        g_hash_table_insert(lanes, lane->key, lane);
    }
    g_queue_push_tail(&lane->jobs, job);
    if (!lane->scheduled) {
        lane->scheduled = TRUE;
        g_thread_pool_push(pool, lane, NULL);
    }
    g_mutex_unlock(&lock);
}

void Runner_Post(const char* key, RunnerFunc fn, gpointer data, GDestroyNotify destroy) {
    Job* job = g_new0(Job, 1);
    job->fn = fn;
    job->data = data;
    job->destroy = destroy;
    post_job(key, job);
}

void Runner_Call(const char* key, RunnerFunc fn, gpointer data) {
    if (current_key && g_strcmp0(current_key, key && key[0] ? key : ENGINE_LANE) == 0) {
        fn(data);
        return;
    }
    Waiter waiter;
    g_mutex_init(&waiter.mutex);
    g_cond_init(&waiter.cond);
    waiter.done = FALSE;
    Job* job = g_new0(Job, 1);
    job->fn = fn;
    job->data = data;
    job->waiter = &waiter;
    post_job(key, job);
    g_mutex_lock(&waiter.mutex);
    while (!waiter.done)
        g_cond_wait(&waiter.cond, &waiter.mutex);
    g_mutex_unlock(&waiter.mutex);
    g_cond_clear(&waiter.cond);
    g_mutex_clear(&waiter.mutex);
}

const char* Runner_Current_Key(void) {
    return current_key;
}

guint Runner_Current_Timer(void) {
    return current_timer;
}

typedef struct {
    char* key;
    GSourceFunc fn;
    gpointer data;
    GDestroyNotify destroy;
    gint refs;          /* the main-loop source, and the job once it fired */
} Timer;

static void timer_job(gpointer data) {
    Timer* t = data;
    t->fn(t->data);
}

static void timer_unref(gpointer data) {
    Timer* t = data;
    if (!g_atomic_int_dec_and_test(&t->refs)) return;
    if (t->destroy) t->destroy(t->data);
    g_free(t->key);
    g_free(t);
}

static GSource* timer_forget(guint id) {
    g_mutex_lock(&lock);
    GSource* source = timers ? g_hash_table_lookup(timers, GUINT_TO_POINTER(id)) : NULL;
    if (source) g_hash_table_steal(timers, GUINT_TO_POINTER(id));
    g_mutex_unlock(&lock);
    return source;
}

/* Main loop: hand the callback to its lane. */
static gboolean timer_fired(gpointer data) {
    Timer* t = data;
    guint id = g_source_get_id(g_main_current_source());
    GSource* own = timer_forget(id);
    if (own) g_source_unref(own);
    g_atomic_int_inc(&t->refs);
    Job* job = g_new0(Job, 1);
    job->fn = timer_job;
    job->data = t;
    job->destroy = timer_unref;
    job->timer = id;
    post_job(t->key, job);
    return G_SOURCE_REMOVE;
}

static guint timer_add(GSource* source, GSourceFunc fn, gpointer data, GDestroyNotify destroy) {
    Timer* t = g_new0(Timer, 1);
    t->key = g_strdup(current_key ? current_key : ENGINE_LANE);
    t->fn = fn;
    t->data = data;
    t->destroy = destroy;
    t->refs = 1;
    g_source_set_callback(source, timer_fired, t, timer_unref);
    /* Attached and registered under the lock: timer_fired takes it too, so it
     * always finds the entry. Nothing holding the lock waits on the main loop. */
    g_mutex_lock(&lock);
    if (!timers) timers = g_hash_table_new(g_direct_hash, g_direct_equal);
    guint id = g_source_attach(source, NULL);
    g_hash_table_insert(timers, GUINT_TO_POINTER(id), source); /* takes our ref */
    g_mutex_unlock(&lock);
    return id;
}

guint Runner_Timeout_Add(guint ms, GSourceFunc fn, gpointer data, GDestroyNotify destroy) {
    return timer_add(g_timeout_source_new(ms), fn, data, destroy);
}

guint Runner_Timeout_Add_Seconds(guint seconds, GSourceFunc fn, gpointer data, GDestroyNotify destroy) {
    return timer_add(g_timeout_source_new_seconds(seconds), fn, data, destroy);
}

void Runner_Timeout_Cancel(guint id) {
    if (!id) return;
    GSource* source = timer_forget(id);
    if (!source) return; /* fired already */
    g_source_destroy(source);
    g_source_unref(source);
}

typedef struct {
    RunnerFunc fn;
    gpointer data;
    GMutex mutex;
    GCond cond;
    gboolean started, done, abandoned;
    gint refs;
} MainCall;

static void main_call_unref(MainCall* call) {
    if (!g_atomic_int_dec_and_test(&call->refs)) return;
    g_cond_clear(&call->cond);
    g_mutex_clear(&call->mutex);
    g_free(call);
}

static gboolean main_call_run(gpointer data) {
    MainCall* call = data;
    g_mutex_lock(&call->mutex);
    gboolean run = !call->abandoned;
    call->started = run;
    g_mutex_unlock(&call->mutex);
    if (run) call->fn(call->data);
    g_mutex_lock(&call->mutex);
    call->done = TRUE;
    g_cond_signal(&call->cond);
    g_mutex_unlock(&call->mutex);
    main_call_unref(call);
    return G_SOURCE_REMOVE;
}

gboolean Runner_Main_Call(RunnerFunc fn, gpointer data, guint timeout_ms) {
    GMainContext* main_ctx = g_main_context_default();
    if (g_main_context_is_owner(main_ctx)) {
        fn(data);
        return TRUE;
    }
    MainCall* call = g_new0(MainCall, 1);
    call->fn = fn;
    call->data = data;
    call->refs = 2;
    g_mutex_init(&call->mutex);
    g_cond_init(&call->cond);
    g_main_context_invoke(main_ctx, main_call_run, call);
    gint64 deadline = g_get_monotonic_time() + (gint64)timeout_ms * 1000;
    g_mutex_lock(&call->mutex);
    while (!call->done) {
        if (!g_cond_wait_until(&call->cond, &call->mutex, deadline) && !call->started && !call->done) {
            call->abandoned = TRUE;
            break;
        }
    }
    gboolean ran = call->started;
    g_mutex_unlock(&call->mutex);
    main_call_unref(call);
    return ran;
}
