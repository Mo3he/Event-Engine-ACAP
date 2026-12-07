/* Host tests for engine/runner.c: lanes keep their order, a lane blocked on a
 * slow job doesn't hold up the others, Runner_Call waits, timers run on the
 * lane that set them, and Runner_Main_Call reaches the main loop. */
#include <stdio.h>
#include <string.h>
#include <glib.h>

#include "runner.h"

static int failures;
#define CHECK(cond, msg) do { if (cond) printf("  ok   %s\n", msg); \
                              else { printf("  FAIL %s\n", msg); failures++; } } while (0)

static GMutex lock;

/* --- order within a lane --- */
static int order[200];
static int order_n;

static void append(gpointer data) {
    g_mutex_lock(&lock);
    order[order_n++] = GPOINTER_TO_INT(data);
    g_mutex_unlock(&lock);
}

static gboolean wait_for(gboolean (*done)(void), int ms) {
    for (int i = 0; i < ms / 10; i++) {
        if (done()) return TRUE;
        g_main_context_iteration(NULL, FALSE);
        g_usleep(10000);
    }
    return done();
}

static gboolean order_done(void) {
    g_mutex_lock(&lock);
    gboolean d = order_n == 200;
    g_mutex_unlock(&lock);
    return d;
}

static void test_order(void) {
    printf("jobs of one lane run in order\n");
    for (int i = 0; i < 200; i++)
        Runner_Post(i % 2 ? "rule-a" : "rule-b", append, GINT_TO_POINTER(i), NULL);
    CHECK(wait_for(order_done, 5000), "all 200 jobs ran");
    int last_a = -1, last_b = -1, in_order = 1;
    for (int i = 0; i < order_n; i++) {
        int v = order[i];
        int* last = v % 2 ? &last_a : &last_b;
        if (v < *last) in_order = 0;
        *last = v;
    }
    CHECK(in_order, "each lane kept its order");
}

/* --- a slow lane doesn't block another --- */
static gint64 fast_ran_at;
static gint slow_running;

static void slow_job(gpointer data) {
    (void)data;
    g_atomic_int_set(&slow_running, 1);
    g_usleep(1500000);
    g_atomic_int_set(&slow_running, 0);
}

static void fast_job(gpointer data) {
    (void)data;
    g_mutex_lock(&lock);
    fast_ran_at = g_get_monotonic_time();
    g_mutex_unlock(&lock);
}

static gboolean fast_done(void) {
    g_mutex_lock(&lock);
    gboolean d = fast_ran_at != 0;
    g_mutex_unlock(&lock);
    return d;
}

static void test_lanes_independent(void) {
    printf("a lane waiting on a slow job does not hold up other lanes\n");
    gint64 start = g_get_monotonic_time();
    Runner_Post("slow-rule", slow_job, NULL, NULL);
    Runner_Post("slow-rule", fast_job, NULL, NULL); /* queued behind the slow one */
    g_usleep(100000);
    g_mutex_lock(&lock);
    fast_ran_at = 0;
    g_mutex_unlock(&lock);
    Runner_Post("other-rule", fast_job, NULL, NULL);
    CHECK(wait_for(fast_done, 1000), "the other lane's job ran");
    g_mutex_lock(&lock);
    gint64 took = fast_ran_at - start;
    g_mutex_unlock(&lock);
    CHECK(took < 1000000 && g_atomic_int_get(&slow_running), "while the slow job was still running");
    g_usleep(1600000);
}

/* --- Runner_Call --- */
static void set_flag(gpointer data) {
    g_usleep(200000);
    *(int*)data = 42;
}

static void test_call_waits(void) {
    printf("Runner_Call returns after the job ran\n");
    int value = 0;
    Runner_Call("rule-call", set_flag, &value);
    CHECK(value == 42, "the job's result is there");
}

/* --- timers run on the lane that set them --- */
static char timer_lane[64];
static gint timer_fired;

static gboolean timer_cb(gpointer data) {
    (void)data;
    const char* key = Runner_Current_Key();
    g_mutex_lock(&lock);
    snprintf(timer_lane, sizeof(timer_lane), "%s", key ? key : "(none)");
    g_mutex_unlock(&lock);
    g_atomic_int_set(&timer_fired, Runner_Current_Timer() != 0);
    return G_SOURCE_REMOVE;
}

static void set_timer(gpointer data) {
    (void)data;
    Runner_Timeout_Add(50, timer_cb, NULL, NULL);
}

static gboolean timer_done(void) {
    g_mutex_lock(&lock);
    gboolean d = timer_lane[0] != 0;
    g_mutex_unlock(&lock);
    return d;
}

static void test_timer_lane(void) {
    printf("a timer set by a job runs on the same lane\n");
    Runner_Post("rule-timer", set_timer, NULL, NULL);
    CHECK(wait_for(timer_done, 2000), "the timer fired");
    g_mutex_lock(&lock);
    CHECK(strcmp(timer_lane, "rule-timer") == 0, "on the lane that set it");
    g_mutex_unlock(&lock);
    CHECK(g_atomic_int_get(&timer_fired), "and knows its timer id");
}

/* --- a cancelled timer never runs --- */
static gint cancelled_ran;

static gboolean cancelled_cb(gpointer data) {
    (void)data;
    g_atomic_int_set(&cancelled_ran, 1);
    return G_SOURCE_REMOVE;
}

static gboolean never(void) { return FALSE; }

static void test_timer_cancel(void) {
    printf("a cancelled timer does not run\n");
    guint id = Runner_Timeout_Add(100, cancelled_cb, NULL, NULL);
    Runner_Timeout_Cancel(id);
    wait_for(never, 300);
    CHECK(!g_atomic_int_get(&cancelled_ran), "it did not run");
}

/* --- Runner_Main_Call --- */
static GThread* main_thread;
static gint on_main;
static gint main_call_ok;

static void main_side(gpointer data) {
    (void)data;
    g_atomic_int_set(&on_main, g_thread_self() == main_thread);
}

static void call_main(gpointer data) {
    (void)data;
    g_atomic_int_set(&main_call_ok, Runner_Main_Call(main_side, NULL, 2000) ? 1 : -1);
}

static gboolean main_call_done(void) {
    return g_atomic_int_get(&main_call_ok) != 0;
}

static void test_main_call(void) {
    printf("Runner_Main_Call from a lane runs on the main loop\n");
    Runner_Post("rule-main", call_main, NULL, NULL);
    CHECK(wait_for(main_call_done, 3000), "it returned");
    CHECK(g_atomic_int_get(&main_call_ok) == 1 && g_atomic_int_get(&on_main), "having run on the main thread");
}

int main(void) {
    main_thread = g_thread_self();
    /* The main loop is this thread's default context, as in the app. */
    g_main_context_acquire(g_main_context_default());
    Runner_Start();
    test_order();
    test_lanes_independent();
    test_call_waits();
    test_timer_lane();
    test_timer_cancel();
    test_main_call();
    Runner_Stop();
    g_main_context_release(g_main_context_default());
    printf("\n%s\n", failures ? "FAILED" : "all tests passed");
    return failures ? 1 : 0;
}
