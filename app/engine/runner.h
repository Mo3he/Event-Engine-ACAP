#ifndef RUNNER_H
#define RUNNER_H

#include <glib.h>

/* Runs rule work (conditions, actions, their timers) on a pool of worker
 * threads, one queue ("lane") per rule. A lane runs one job at a time, in the
 * order posted, so a rule's actions keep their order and never run on two
 * threads at once; a rule waiting on a slow camera or server only delays
 * itself. Before Runner_Start and after Runner_Stop, jobs run inline. */

typedef void (*RunnerFunc)(gpointer data);

void Runner_Start(void);
/* Drops jobs not yet started and waits for the running ones. */
void Runner_Stop(void);

/* Queues fn(data) on the lane `key` (a rule id); destroy(data) after it ran
 * or was dropped. */
void Runner_Post(const char* key, RunnerFunc fn, gpointer data, GDestroyNotify destroy);
/* Like Runner_Post, but waits until fn has run. Runs inline when called from
 * the lane itself. Must not be called from another lane (it could wait on a
 * lane that waits on it): from a worker, use Runner_Post. */
void Runner_Call(const char* key, RunnerFunc fn, gpointer data);

/* Runs fn(data) on the main loop (trigger state lives there) and waits for
 * it. Gives up after timeout_ms if it has not started (the main loop has
 * stopped); once started it is waited for, so data may live on the caller's
 * stack. Returns whether fn ran. The main loop never waits on a lane, so
 * this cannot deadlock. */
gboolean Runner_Main_Call(RunnerFunc fn, gpointer data, guint timeout_ms);

/* The lane the calling thread is running a job for, NULL outside the pool. */
const char* Runner_Current_Key(void);

/* A one-shot main-loop timer whose callback runs on the lane that set it
 * (the "_engine_" lane outside the pool); the callback's return value is
 * ignored. The id cancels it with g_source_remove until it has fired; a
 * callback that may run after a cancel checks its own state, and can compare
 * Runner_Current_Timer() with the id it stored. */
guint Runner_Timeout_Add(guint ms, GSourceFunc fn, gpointer data, GDestroyNotify destroy);
guint Runner_Timeout_Add_Seconds(guint seconds, GSourceFunc fn, gpointer data, GDestroyNotify destroy);
/* Cancels a timer that has not fired; nothing if it already has (its
 * callback then checks its own state). */
void Runner_Timeout_Cancel(guint id);
/* The id of the timer whose callback is running, 0 otherwise. */
guint Runner_Current_Timer(void);

#endif
