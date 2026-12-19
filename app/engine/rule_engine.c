#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <syslog.h>
#include <glib.h>
#include <fcntl.h>
#include <unistd.h>

#include "rule_engine.h"
#include "triggers.h"
#include "conditions.h"
#include "actions.h"
#include "event_log.h"
#include "variables.h"
#include "alert_stream.h"
#include "runner.h"
#include "../files.h"
#include "../axevents.h"

#define LOG(fmt, args...)      syslog(LOG_INFO,    "rule_engine: " fmt, ## args)
#define LOG_WARN(fmt, args...) EventLog_Syslog(LOG_WARNING, "rule_engine", fmt, ## args)

#define MAX_RULES 256
#define MAX_TRIGGERS_PER_RULE 16

typedef struct {
    char    id[37];
    char    name[128];
    int     enabled;
    cJSON*  triggers_json;    /* retained ref */
    cJSON*  conditions_json;  /* retained ref */
    cJSON*  actions_json;     /* retained ref */
    int     trigger_logic;    /* 0=OR, 1=AND, 2=AND_ACTIVE */
    int     condition_logic;  /* 0=AND, 1=OR */
    int     cooldown;
    int     max_executions;
    char    max_exec_period[8]; /* "minute", "hour", "day", or "" = lifetime */
    int     trigger_window;   /* AND correlation window in seconds; 0 = no time limit */
    int     trigger_count;    /* number of triggers in this rule */
    /* runtime state */
    time_t  last_fired;
    int     execution_count;
    int     period_exec_count;
    time_t  period_start;
    /* -1=unknown, 0=conditions were closed, 1=conditions were open */
    int     cond_window_state;
    /* set when a real trigger fired but was blocked by a time_window condition;
     * cleared when the rule actually fires or when a new rule load resets state */
    int     trigger_pending;
    /* AND correlation: per-trigger last-fire timestamps */
    time_t  trigger_fired_at[MAX_TRIGGERS_PER_RULE];
    /* cached: 1 if any condition is of type time_window */
    int     has_time_window;
} Rule;

static Rule            rules[MAX_RULES];
static int             rule_count = 0;
static pthread_mutex_t store_lock = PTHREAD_MUTEX_INITIALIZER;

/*-----------------------------------------------------
 * UUID generation (v4 using /dev/urandom)
 *-----------------------------------------------------*/
static void gen_uuid(char* out37) {
    unsigned char buf[16];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        if (read(fd, buf, sizeof(buf)) != sizeof(buf))
            memset(buf, 0, sizeof(buf)); /* fallback zeros — extremely unlikely */
        close(fd);
    } else {
        for (int i = 0; i < 16; i++) buf[i] = (unsigned char)(rand() & 0xFF);
    }
    buf[6] = (buf[6] & 0x0F) | 0x40; /* version 4 */
    buf[8] = (buf[8] & 0x3F) | 0x80; /* variant 1 */
    snprintf(out37, 37,
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        buf[0],buf[1],buf[2],buf[3], buf[4],buf[5], buf[6],buf[7],
        buf[8],buf[9], buf[10],buf[11],buf[12],buf[13],buf[14],buf[15]);
}

/*-----------------------------------------------------
 * Persistence
 *-----------------------------------------------------*/
static void rules_save_locked(void) {
    cJSON* arr = cJSON_CreateArray();
    for (int i = 0; i < rule_count; i++) {
        Rule* r = &rules[i];
        cJSON* obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "id",      r->id);
        cJSON_AddStringToObject(obj, "name",    r->name);
        cJSON_AddBoolToObject(obj,   "enabled", r->enabled);
        if (r->triggers_json)   cJSON_AddItemToObject(obj, "triggers",   cJSON_Duplicate(r->triggers_json,   1));
        if (r->conditions_json) cJSON_AddItemToObject(obj, "conditions", cJSON_Duplicate(r->conditions_json, 1));
        if (r->actions_json)    cJSON_AddItemToObject(obj, "actions",    cJSON_Duplicate(r->actions_json,    1));
        cJSON_AddStringToObject(obj, "trigger_logic",   r->trigger_logic == 0 ? "OR" : r->trigger_logic == 1 ? "AND" : "AND_ACTIVE");
        cJSON_AddStringToObject(obj, "condition_logic", r->condition_logic == 0 ? "AND" : "OR");
        cJSON_AddNumberToObject(obj, "cooldown",        r->cooldown);
        cJSON_AddNumberToObject(obj, "max_executions",  r->max_executions);
        if (r->max_exec_period[0]) cJSON_AddStringToObject(obj, "max_exec_period", r->max_exec_period);
        if (r->trigger_window > 0) cJSON_AddNumberToObject(obj, "trigger_window", r->trigger_window);
        cJSON_AddItemToArray(arr, obj);
    }
    Files_Write("localdata/rules.json", arr);
    cJSON_Delete(arr);
}

static void rule_from_json(Rule* r, cJSON* obj) {
    const char* id   = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "id"));
    const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "name"));
    snprintf(r->id,   sizeof(r->id),   "%s", id   ? id   : "");
    snprintf(r->name, sizeof(r->name), "%s", name ? name : "Unnamed Rule");

    cJSON* en = cJSON_GetObjectItem(obj, "enabled");
    r->enabled = (en && cJSON_IsFalse(en)) ? 0 : 1;

    r->triggers_json   = cJSON_Duplicate(cJSON_GetObjectItem(obj, "triggers"),   1);
    r->conditions_json = cJSON_Duplicate(cJSON_GetObjectItem(obj, "conditions"), 1);
    r->actions_json    = cJSON_Duplicate(cJSON_GetObjectItem(obj, "actions"),    1);

    if (!r->triggers_json)   r->triggers_json   = cJSON_CreateArray();
    if (!r->conditions_json) r->conditions_json = cJSON_CreateArray();
    if (!r->actions_json)    r->actions_json    = cJSON_CreateArray();

    const char* tl = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "trigger_logic"));
    r->trigger_logic = (tl && strcmp(tl, "AND") == 0) ? 1 :
                       (tl && strcmp(tl, "AND_ACTIVE") == 0) ? 2 : 0;

    const char* cl = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "condition_logic"));
    r->condition_logic = (cl && strcmp(cl, "OR") == 0) ? 1 : 0;

    cJSON* cd = cJSON_GetObjectItem(obj, "cooldown");
    r->cooldown = cd ? (int)cd->valuedouble : 0;
    cJSON* mx = cJSON_GetObjectItem(obj, "max_executions");
    r->max_executions = mx ? (int)mx->valuedouble : 0;
    const char* mxp = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "max_exec_period"));
    snprintf(r->max_exec_period, sizeof(r->max_exec_period), "%s", mxp ? mxp : "");

    cJSON* tw = cJSON_GetObjectItem(obj, "trigger_window");
    r->trigger_window = tw ? (int)tw->valuedouble : 0;

    int tc = r->triggers_json ? cJSON_GetArraySize(r->triggers_json) : 0;
    r->trigger_count = (tc > MAX_TRIGGERS_PER_RULE) ? MAX_TRIGGERS_PER_RULE : tc;

    /* Cache whether any condition is a time_window (avoids scanning on every trigger fire) */
    r->has_time_window = 0;
    if (r->conditions_json) {
        cJSON* c;
        cJSON_ArrayForEach(c, r->conditions_json) {
            const char* t = cJSON_GetStringValue(cJSON_GetObjectItem(c, "type"));
            if (t && strcmp(t, "time_window") == 0) { r->has_time_window = 1; break; }
        }
    }

    r->last_fired        = 0;
    r->execution_count   = 0;
    r->period_exec_count = 0;
    r->period_start      = 0;
    r->cond_window_state = -1;
    r->trigger_pending   = 0;
    memset(r->trigger_fired_at, 0, sizeof(r->trigger_fired_at));
}

static void rule_free_json(Rule* r) {
    cJSON_Delete(r->triggers_json);
    cJSON_Delete(r->conditions_json);
    cJSON_Delete(r->actions_json);
    r->triggers_json   = NULL;
    r->conditions_json = NULL;
    r->actions_json    = NULL;
}

typedef struct {
    char   rule_id[37];
    cJSON* trigger_data;
    int    trigger_index;
    time_t fired_at;
} RuleJob;

static void rule_job_free(gpointer data) {
    RuleJob* job = data;
    cJSON_Delete(job->trigger_data);
    g_free(job);
}

static void rule_job_run(gpointer data);

static Rule* find_rule_locked(const char* id) {
    for (int i = 0; i < rule_count; i++)
        if (strcmp(rules[i].id, id) == 0) return &rules[i];
    return NULL;
}

/*-----------------------------------------------------
 * Trigger fire callback (from triggers.c)
 * Called on GMainLoop thread.
 *-----------------------------------------------------*/
static void on_trigger_fired(const char* rule_id, int trigger_index, cJSON* trigger_data) {
    pthread_mutex_lock(&store_lock);
    Rule* r = NULL;
    for (int i = 0; i < rule_count; i++) {
        if (strcmp(rules[i].id, rule_id) == 0) { r = &rules[i]; break; }
    }
    if (!r || !r->enabled) {
        pthread_mutex_unlock(&store_lock);
        return;
    }

    /* AND correlation (trigger_logic 1) is checked on the rule's lane, in
     * order with the reset when the rule runs. */

    /* AND_ACTIVE — all triggers must be simultaneously in their active state */
    if (r->trigger_logic == 2 && r->trigger_count > 1) {
        if (!Triggers_All_Currently_Active(r->id, trigger_index)) {
            EventLog_Append(r->id, r->name, 0, "trigger_and_pending", trigger_data, 0, 0);
            pthread_mutex_unlock(&store_lock);
            return;
        }
    }

    pthread_mutex_unlock(&store_lock);

    /* The rest (cooldown, limits, conditions, actions) runs on the rule's lane:
     * conditions and actions may wait on devices, and must not hold up the
     * main loop or other rules. */
    RuleJob* job = g_new0(RuleJob, 1);
    snprintf(job->rule_id, sizeof(job->rule_id), "%.36s", rule_id);
    job->trigger_data = trigger_data ? cJSON_Duplicate(trigger_data, 1) : cJSON_CreateObject();
    job->trigger_index = trigger_index;
    job->fired_at = time(NULL);
    Runner_Post(job->rule_id, rule_job_run, job, rule_job_free);
}

static gboolean dispatch_rule_fired(gpointer data) {
    Triggers_On_Rule_Fired(data);
    return G_SOURCE_REMOVE;
}

/* On the rule's lane. */
static void rule_job_run(gpointer data) {
    RuleJob* job = data;
    cJSON* trigger_data = job->trigger_data;
    pthread_mutex_lock(&store_lock);
    Rule* r = find_rule_locked(job->rule_id);
    if (!r || !r->enabled) {
        pthread_mutex_unlock(&store_lock);
        return;
    }

    /* AND correlation — all triggers must fire within trigger_window seconds */
    if (r->trigger_logic == 1 && r->trigger_count > 1) {
        time_t now = job->fired_at;
        if (job->trigger_index >= 0 && job->trigger_index < r->trigger_count)
            r->trigger_fired_at[job->trigger_index] = now;

        int all_fired = 1;
        for (int i = 0; i < r->trigger_count; i++) {
            if (r->trigger_fired_at[i] == 0) { all_fired = 0; break; }
            if (r->trigger_window > 0 &&
                (now - r->trigger_fired_at[i]) > r->trigger_window) {
                all_fired = 0; break;
            }
        }
        if (!all_fired) {
            EventLog_Append(r->id, r->name, 0, "trigger_and_pending", trigger_data, 0, 0);
            pthread_mutex_unlock(&store_lock);
            return;
        }
    }

    /* Cooldown check */
    if (r->cooldown > 0 && r->last_fired > 0) {
        time_t now = time(NULL);
        if ((now - r->last_fired) < r->cooldown) {
            EventLog_Append(r->id, r->name, 0, "cooldown", trigger_data, 0, 0);
            pthread_mutex_unlock(&store_lock);
            return;
        }
    }

    /* Max executions check */
    if (r->max_executions > 0) {
        if (r->max_exec_period[0]) {
            /* Rate limit: reset counter when period rolls over */
            time_t now = time(NULL);
            time_t period_secs = 60;
            if (strcmp(r->max_exec_period, "hour") == 0) period_secs = 3600;
            else if (strcmp(r->max_exec_period, "day") == 0) period_secs = 86400;
            if (r->period_start == 0 || (now - r->period_start) >= period_secs) {
                r->period_start = now;
                r->period_exec_count = 0;
            }
            if (r->period_exec_count >= r->max_executions) {
                EventLog_Append(r->id, r->name, 0, "max_executions", trigger_data, 0, 0);
                pthread_mutex_unlock(&store_lock);
                return;
            }
        } else {
            /* Lifetime limit */
            if (r->execution_count >= r->max_executions) {
                EventLog_Append(r->id, r->name, 0, "max_executions", trigger_data, 0, 0);
                pthread_mutex_unlock(&store_lock);
                return;
            }
        }
    }

    /* Condition evaluation, without the store lock: a condition may ask a device */
    const char* ttype = trigger_data ? cJSON_GetStringValue(cJSON_GetObjectItem(trigger_data, "type")) : NULL;
    int is_refire = ttype && strcmp(ttype, "time_window_open") == 0;
    cJSON* conds = r->conditions_json ? cJSON_Duplicate(r->conditions_json, 1) : NULL;
    int cond_logic = r->condition_logic;
    pthread_mutex_unlock(&store_lock);
    int cond_pass = Conditions_Evaluate(conds, cond_logic, trigger_data);
    cJSON_Delete(conds);

    pthread_mutex_lock(&store_lock);
    r = find_rule_locked(job->rule_id);
    if (!r || !r->enabled) {
        pthread_mutex_unlock(&store_lock);
        return;
    }
    if (!cond_pass) {
        /* If a real trigger fired while the time window is closed, remember it so
         * we can re-attempt when the window reopens. */
        /* The window state is unknown (-1) right after a restart or rule load,
         * until the next tick: count that as closed too. */
        if (!is_refire && r->has_time_window && r->cond_window_state != 1)
            r->trigger_pending = 1;
        EventLog_Append(r->id, r->name, 0, "condition", trigger_data, 0, 0);
        pthread_mutex_unlock(&store_lock);
        return;
    }

    /* Execute */
    r->trigger_pending = 0;
    if (r->trigger_logic == 1)
        memset(r->trigger_fired_at, 0, sizeof(r->trigger_fired_at));
    r->last_fired = time(NULL);
    r->execution_count++;
    if (r->max_exec_period[0]) r->period_exec_count++;
    char rid_copy[37]; snprintf(rid_copy, sizeof(rid_copy), "%.36s", r->id);
    char rname_copy[128]; snprintf(rname_copy, sizeof(rname_copy), "%s", r->name);
    cJSON* actions_dup = cJSON_Duplicate(r->actions_json, 1);
    pthread_mutex_unlock(&store_lock);

    EventLog_Append(rid_copy, rname_copy, 1, NULL, trigger_data, 0, 0);
    AlertStream_Broadcast(rid_copy, rname_copy, trigger_data);
    cJSON* fired_data = cJSON_CreateObject();
    cJSON_AddStringToObject(fired_data, "rule_id",   rid_copy);
    cJSON_AddStringToObject(fired_data, "rule_name", rname_copy);
    AxEvents_Fire_JSON("RuleFired", fired_data);
    cJSON_Delete(fired_data);

    Actions_Execute(rid_copy, actions_dup, trigger_data);
    /* Rule-fired triggers live on the main loop. */
    g_idle_add_full(G_PRIORITY_DEFAULT, dispatch_rule_fired, g_strdup(rid_copy), g_free);

    cJSON_Delete(actions_dup);
}

/*-----------------------------------------------------
 * Idle callback to subscribe a new rule on the main loop
 *-----------------------------------------------------*/
typedef struct { char rule_id[37]; cJSON* triggers; } SubscribeWork;

static gboolean do_subscribe(gpointer data) {
    SubscribeWork* w = (SubscribeWork*)data;
    pthread_mutex_lock(&store_lock);
    for (int i = 0; i < rule_count; i++) {
        if (strcmp(rules[i].id, w->rule_id) == 0) {
            Triggers_Subscribe_Rule(rules[i].id, rules[i].triggers_json);

            /* Passive subscriptions cache event data for local vapix_query
             * actions; remote ones query the device live via ONVIF PullPoint. */
            int aidx = 0;
            cJSON* action;
            cJSON_ArrayForEach(action, rules[i].actions_json) {
                const char* atype = cJSON_GetStringValue(cJSON_GetObjectItem(action, "type"));
                if (atype && strcmp(atype, "vapix_query") == 0) {
                    const char* rh = cJSON_GetStringValue(cJSON_GetObjectItem(action, "remote_host"));
                    if (!rh || !rh[0])
                        Triggers_Subscribe_Passive(rules[i].id, aidx, action);
                }
                aidx++;
            }
            break;
        }
    }
    pthread_mutex_unlock(&store_lock);
    cJSON_Delete(w->triggers);
    free(w);
    return G_SOURCE_REMOVE;
}

/*-----------------------------------------------------
 * Run a trigger change on the main loop and wait for it
 *
 * The trigger table belongs to the main loop. A rule saved through the API
 * (HTTP thread) must be armed before the call answers: a webhook sent right
 * after the save was missed when the main loop was busy (seen on a camera
 * whose Object Analytics scene was busy). The caller waits up to 5 s; after
 * that the change still runs, only later, as before.
 *-----------------------------------------------------*/
static pthread_t main_thread;
static gint main_loop_started = 0;

typedef struct {
    GSourceFunc fn;
    gpointer data;
    GMutex m;
    GCond c;
    gboolean done, abandoned;
} MainWork;

static void main_work_free(MainWork* w) {
    g_mutex_clear(&w->m);
    g_cond_clear(&w->c);
    g_free(w);
}

static gboolean main_work_run(gpointer p) {
    MainWork* w = (MainWork*)p;
    w->fn(w->data);
    g_mutex_lock(&w->m);
    w->done = TRUE;
    gboolean abandoned = w->abandoned;
    g_cond_signal(&w->c);
    g_mutex_unlock(&w->m);
    if (abandoned) main_work_free(w);
    return G_SOURCE_REMOVE;
}

/* fn returns G_SOURCE_REMOVE and owns data. wait: 0 queues it (startup,
 * before the loop runs), 1 runs it at once on the main thread or waits for
 * it from any other thread. */
static void on_main_loop(GSourceFunc fn, gpointer data, int wait) {
    /* Default priority, not idle: a slow Modbus poll keeps the 1 s tick due
     * all the time, and idle sources would then never run. */
    if (!wait || !g_atomic_int_get(&main_loop_started)) {
        g_idle_add_full(G_PRIORITY_DEFAULT, fn, data, NULL);
        return;
    }
    if (pthread_equal(pthread_self(), main_thread)) {
        fn(data);
        return;
    }
    MainWork* w = g_new0(MainWork, 1);
    w->fn = fn;
    w->data = data;
    g_mutex_init(&w->m);
    g_cond_init(&w->c);
    g_idle_add_full(G_PRIORITY_DEFAULT, main_work_run, w, NULL);
    gint64 end = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    g_mutex_lock(&w->m);
    while (!w->done)
        if (!g_cond_wait_until(&w->c, &w->m, end)) break;
    gboolean done = w->done;
    if (!done) w->abandoned = TRUE;
    g_mutex_unlock(&w->m);
    if (done) main_work_free(w);
    else LOG("main loop busy: a rule's triggers are armed late");
}

static gboolean mark_main_loop_started(gpointer data) {
    (void)data;
    g_atomic_int_set(&main_loop_started, 1);
    return G_SOURCE_REMOVE;
}

static void schedule_subscribe(const char* rule_id, cJSON* triggers, int wait) {
    SubscribeWork* w = malloc(sizeof(SubscribeWork));
    snprintf(w->rule_id, sizeof(w->rule_id), "%s", rule_id);
    w->triggers = cJSON_Duplicate(triggers, 1);
    on_main_loop(do_subscribe, w, wait);
}

/* Unsubscribing touches the unlocked trigger table, so it must run on the main loop too. */
static gboolean do_unsubscribe(gpointer data) {
    Triggers_Unsubscribe_Rule((const char*)data);
    free(data);
    return G_SOURCE_REMOVE;
}

static void schedule_unsubscribe(const char* rule_id) {
    char* copy = strdup(rule_id);
    if (copy) on_main_loop(do_unsubscribe, copy, 1);
}

/*-----------------------------------------------------
 * Public API
 *-----------------------------------------------------*/

int RuleEngine_Init(void) {
    Runner_Start();
    pthread_mutex_lock(&store_lock);
    memset(rules, 0, sizeof(rules));
    rule_count = 0;

    Actions_Init();
    Triggers_Init(on_trigger_fired);

    cJSON* saved = NULL;
    if (Files_Exists("localdata/rules.json")) {
        saved = Files_Read("localdata/rules.json");
        if (!saved) {
            LOG_WARN("rules.json exists but could not be parsed — file may be corrupt, loading defaults");
        }
    }
    if (!saved) {
        saved = Files_Read("settings/default_rules.json");
        if (saved) LOG("first run or recovery — loading default rules");
    }

    if (saved && cJSON_IsArray(saved)) {
        cJSON* obj;
        cJSON_ArrayForEach(obj, saved) {
            if (rule_count >= MAX_RULES) break;
            rule_from_json(&rules[rule_count], obj);
            rule_count++;
        }
        cJSON_Delete(saved);
    }

    pthread_mutex_unlock(&store_lock);

    for (int i = 0; i < rule_count; i++) {
        if (rules[i].enabled)
            schedule_subscribe(rules[i].id, rules[i].triggers_json, 0);
    }
    /* Queued after the subscriptions above: from then on, API changes wait. */
    main_thread = pthread_self();
    g_idle_add_full(G_PRIORITY_DEFAULT, mark_main_loop_started, NULL, NULL);

    LOG("engine initialized with %d rules", rule_count);
    return 1;
}

void RuleEngine_Cleanup(void) {
    Runner_Stop();
    pthread_mutex_lock(&store_lock);
    Triggers_Cleanup();
    for (int i = 0; i < rule_count; i++) rule_free_json(&rules[i]);
    rule_count = 0;
    pthread_mutex_unlock(&store_lock);
}

cJSON* RuleEngine_List(void) {
    pthread_mutex_lock(&store_lock);
    cJSON* arr = cJSON_CreateArray();
    for (int i = 0; i < rule_count; i++) {
        Rule* r = &rules[i];
        cJSON* obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "id",      r->id);
        cJSON_AddStringToObject(obj, "name",    r->name);
        cJSON_AddBoolToObject(obj,   "enabled", r->enabled);
        cJSON_AddNumberToObject(obj, "cooldown", r->cooldown);
        cJSON_AddNumberToObject(obj, "max_executions", r->max_executions);
        if (r->max_exec_period[0]) cJSON_AddStringToObject(obj, "max_exec_period", r->max_exec_period);
        cJSON_AddNumberToObject(obj, "execution_count", r->execution_count);
        cJSON_AddNumberToObject(obj, "last_fired", (double)r->last_fired);
        cJSON_AddNumberToObject(obj, "trigger_count",
                                r->triggers_json ? cJSON_GetArraySize(r->triggers_json) : 0);
        cJSON_AddNumberToObject(obj, "condition_count",
                                r->conditions_json ? cJSON_GetArraySize(r->conditions_json) : 0);
        cJSON_AddNumberToObject(obj, "action_count",
                                r->actions_json ? cJSON_GetArraySize(r->actions_json) : 0);
        /* Include type lists so the UI can build human-readable summaries */
        cJSON* ttypes = cJSON_CreateArray();
        if (r->triggers_json) {
            cJSON* t; cJSON_ArrayForEach(t, r->triggers_json) {
                cJSON* ty = cJSON_GetObjectItem(t, "type");
                if (ty && ty->valuestring) cJSON_AddItemToArray(ttypes, cJSON_CreateString(ty->valuestring));
            }
        }
        cJSON_AddItemToObject(obj, "trigger_types", ttypes);
        cJSON* ctypes = cJSON_CreateArray();
        if (r->conditions_json) {
            cJSON* c; cJSON_ArrayForEach(c, r->conditions_json) {
                cJSON* ty = cJSON_GetObjectItem(c, "type");
                if (ty && ty->valuestring) cJSON_AddItemToArray(ctypes, cJSON_CreateString(ty->valuestring));
            }
        }
        cJSON_AddItemToObject(obj, "condition_types", ctypes);
        cJSON* atypes = cJSON_CreateArray();
        if (r->actions_json) {
            cJSON* a; cJSON_ArrayForEach(a, r->actions_json) {
                cJSON* ty = cJSON_GetObjectItem(a, "type");
                if (ty && ty->valuestring) cJSON_AddItemToArray(atypes, cJSON_CreateString(ty->valuestring));
            }
        }
        cJSON_AddItemToObject(obj, "action_types", atypes);
        cJSON_AddItemToArray(arr, obj);
    }
    pthread_mutex_unlock(&store_lock);
    return arr;
}

cJSON* RuleEngine_Get(const char* id) {
    if (!id) return NULL;
    pthread_mutex_lock(&store_lock);
    cJSON* result = NULL;
    for (int i = 0; i < rule_count; i++) {
        if (strcmp(rules[i].id, id) == 0) {
            Rule* r = &rules[i];
            result = cJSON_CreateObject();
            cJSON_AddStringToObject(result, "id",      r->id);
            cJSON_AddStringToObject(result, "name",    r->name);
            cJSON_AddBoolToObject(result,   "enabled", r->enabled);
            if (r->triggers_json)   cJSON_AddItemToObject(result, "triggers",   cJSON_Duplicate(r->triggers_json,   1));
            if (r->conditions_json) cJSON_AddItemToObject(result, "conditions", cJSON_Duplicate(r->conditions_json, 1));
            if (r->actions_json)    cJSON_AddItemToObject(result, "actions",    cJSON_Duplicate(r->actions_json,    1));
            cJSON_AddStringToObject(result, "trigger_logic",   r->trigger_logic == 0 ? "OR" : r->trigger_logic == 1 ? "AND" : "AND_ACTIVE");
            cJSON_AddStringToObject(result, "condition_logic", r->condition_logic == 0 ? "AND" : "OR");
            cJSON_AddNumberToObject(result, "cooldown",        r->cooldown);
            cJSON_AddNumberToObject(result, "max_executions",  r->max_executions);
            if (r->max_exec_period[0]) cJSON_AddStringToObject(result, "max_exec_period", r->max_exec_period);
            if (r->trigger_window > 0) cJSON_AddNumberToObject(result, "trigger_window", r->trigger_window);
            cJSON_AddNumberToObject(result, "execution_count", r->execution_count);
            cJSON_AddNumberToObject(result, "last_fired",      (double)r->last_fired);
            break;
        }
    }
    pthread_mutex_unlock(&store_lock);
    return result;
}

int RuleEngine_Add(cJSON* rule_json, char* id_out_37) {
    if (!rule_json) return 0;
    pthread_mutex_lock(&store_lock);
    if (rule_count >= MAX_RULES) {
        LOG_WARN("rule limit reached (%d) — cannot add more rules", MAX_RULES);
        pthread_mutex_unlock(&store_lock);
        return 0;
    }

    /* An id carried in the body is preserved, but never at the cost of two rules
     * answering to the same id: get/update/delete would then be ambiguous. */
    const char* given_id = cJSON_GetStringValue(cJSON_GetObjectItem(rule_json, "id"));
    if (given_id && strlen(given_id) >= 8) {
        for (int i = 0; i < rule_count; i++) {
            if (strcmp(rules[i].id, given_id) == 0) {
                pthread_mutex_unlock(&store_lock);
                LOG_WARN("rule id '%s' already exists — refusing to add a duplicate", given_id);
                return 0;
            }
        }
    }

    Rule* r = &rules[rule_count];
    rule_from_json(r, rule_json);
    if (!given_id || strlen(given_id) < 8) gen_uuid(r->id);
    if (id_out_37) snprintf(id_out_37, 37, "%.36s", r->id);
    rule_count++;
    rules_save_locked();
    cJSON* triggers_dup = cJSON_Duplicate(r->triggers_json, 1);
    char rid[37]; snprintf(rid, sizeof(rid), "%.36s", r->id);
    int enabled = r->enabled;
    pthread_mutex_unlock(&store_lock);

    if (enabled) schedule_subscribe(rid, triggers_dup, 1);
    cJSON_Delete(triggers_dup);
    return 1;
}

int RuleEngine_Exists(const char* id) {
    if (!id || !*id) return 0;
    pthread_mutex_lock(&store_lock);
    int found = 0;
    for (int i = 0; i < rule_count && !found; i++)
        found = strcmp(rules[i].id, id) == 0;
    pthread_mutex_unlock(&store_lock);
    return found;
}

int RuleEngine_Update(const char* id, cJSON* rule_json) {
    if (!id || !rule_json) return 0;
    pthread_mutex_lock(&store_lock);
    for (int i = 0; i < rule_count; i++) {
        if (strcmp(rules[i].id, id) == 0) {
            Rule* r = &rules[i];
            rule_free_json(r);
            rule_from_json(r, rule_json);
            snprintf(r->id, sizeof(r->id), "%s", id); /* preserve original ID */
            rules_save_locked();

            cJSON* triggers_dup = cJSON_Duplicate(r->triggers_json, 1);
            cJSON* actions_dup = cJSON_Duplicate(r->actions_json, 1);
            int enabled = r->enabled;
            pthread_mutex_unlock(&store_lock);

            /* do_subscribe drops the old subscriptions first */
            if (enabled) schedule_subscribe(id, triggers_dup, 1);
            else         schedule_unsubscribe(id);
            cJSON_Delete(triggers_dup);
            Actions_IoFlash_Stop_Rule(id);
            Actions_Digest_Rule_Changed(id, actions_dup);
            cJSON_Delete(actions_dup);
            return 1;
        }
    }
    pthread_mutex_unlock(&store_lock);
    return 0;
}

int RuleEngine_Delete(const char* id) {
    if (!id) return 0;
    pthread_mutex_lock(&store_lock);
    for (int i = 0; i < rule_count; i++) {
        if (strcmp(rules[i].id, id) == 0) {
            rule_free_json(&rules[i]);
            if (i < rule_count - 1)
                rules[i] = rules[rule_count - 1];
            rule_count--;
            rules_save_locked();
            pthread_mutex_unlock(&store_lock);
            schedule_unsubscribe(id);
            Actions_IoFlash_Stop_Rule(id);
            Actions_Digest_Rule_Changed(id, NULL);
            return 1;
        }
    }
    pthread_mutex_unlock(&store_lock);
    return 0;
}

int RuleEngine_IsEnabled(const char* id) {
    if (!id) return 0;
    pthread_mutex_lock(&store_lock);
    for (int i = 0; i < rule_count; i++) {
        if (strcmp(rules[i].id, id) == 0) {
            int en = rules[i].enabled;
            pthread_mutex_unlock(&store_lock);
            return en;
        }
    }
    pthread_mutex_unlock(&store_lock);
    return 0;
}

int RuleEngine_SetEnabled(const char* id, int enabled) {
    if (!id) return 0;
    pthread_mutex_lock(&store_lock);
    for (int i = 0; i < rule_count; i++) {
        if (strcmp(rules[i].id, id) == 0) {
            rules[i].enabled = enabled;
            cJSON* triggers_dup = cJSON_Duplicate(rules[i].triggers_json, 1);
            rules_save_locked();
            pthread_mutex_unlock(&store_lock);

            if (enabled) schedule_subscribe(id, triggers_dup, 1);
            else         schedule_unsubscribe(id);
            cJSON_Delete(triggers_dup);
            if (!enabled) Actions_IoFlash_Stop_Rule(id);
            return 1;
        }
    }
    pthread_mutex_unlock(&store_lock);
    return 0;
}

void RuleEngine_Dispatch_Event(cJSON* event, unsigned int subscription) {
    Triggers_On_VAPIX_Event(event, subscription);
}

int RuleEngine_Dispatch_Webhook(const char* token, cJSON* payload) {
    return Triggers_On_Webhook(token, payload);
}

void RuleEngine_Dispatch_RuleFired(const char* rule_id) {
    Triggers_On_Rule_Fired(rule_id);
}

static int siren_condition_check(const char* rule_id, void* userdata) {
    (void)userdata;
    pthread_mutex_lock(&store_lock);
    for (int i = 0; i < rule_count; i++) {
        if (strcmp(rules[i].id, rule_id) == 0) {
            Rule* r = &rules[i];
            if (!r->enabled || !r->conditions_json || cJSON_GetArraySize(r->conditions_json) == 0) {
                pthread_mutex_unlock(&store_lock);
                return 1; /* no conditions — keep running */
            }
            int pass = Conditions_Evaluate_Lightweight(r->conditions_json, r->condition_logic);
            pthread_mutex_unlock(&store_lock);
            return pass;
        }
    }
    pthread_mutex_unlock(&store_lock);
    return 0; /* rule gone — stop siren */
}

void RuleEngine_Tick(void) {
    Triggers_Tick();
    Variables_Flush();
    Actions_Overlay_Flush();
    Actions_ForEach_Active_Siren(siren_condition_check, NULL);

    /* Re-fire rules whose time_window just reopened while a stateful trigger
     * (e.g. CO2 threshold) is still active, since no new event will arrive. */
    char (*refire_ids)[37] = NULL;
    int refire_count = 0;

    pthread_mutex_lock(&store_lock);
    if (rule_count > 0)
        refire_ids = calloc((size_t)rule_count, sizeof(*refire_ids));

    for (int i = 0; i < rule_count; i++) {
        Rule* r = &rules[i];
        if (!r->enabled || !r->has_time_window) continue;

        int now_open = Conditions_Evaluate_Lightweight(r->conditions_json, r->condition_logic);
        int prev = r->cond_window_state;
        r->cond_window_state = now_open;

        /* On window close, remember a still-active trigger for the reopen re-fire */
        int has_active = (r->trigger_logic == 2)
            ? Triggers_All_Currently_Active(r->id, -1)
            : Triggers_Any_Active(r->id);

        /* Also on the first check after a load (prev -1): a trigger already
         * active while the window is closed fires when it opens. */
        if (prev != 0 && now_open == 0 && has_active)
            r->trigger_pending = 1;

        if (refire_ids && prev == 0 && now_open == 1 && r->trigger_pending &&
            has_active)
            snprintf(refire_ids[refire_count++], 37, "%.36s", r->id);
    }
    pthread_mutex_unlock(&store_lock);

    for (int i = 0; i < refire_count; i++) {
        cJSON* tdata = cJSON_CreateObject();
        cJSON_AddStringToObject(tdata, "type", "time_window_open");
        on_trigger_fired(refire_ids[i], -1, tdata);
        cJSON_Delete(tdata);
    }
    free(refire_ids);
}

static int fire_rule_here(const char* id, cJSON* trigger_data, int check_conditions) {
    pthread_mutex_lock(&store_lock);
    Rule* r = find_rule_locked(id);
    if (!r) { pthread_mutex_unlock(&store_lock); return 0; }

    cJSON* actions_dup = cJSON_Duplicate(r->actions_json, 1);
    cJSON* conds_dup = check_conditions && r->conditions_json
                       ? cJSON_Duplicate(r->conditions_json, 1) : NULL;
    int cond_logic = r->condition_logic;
    char rid[37]; snprintf(rid, sizeof(rid), "%.36s", r->id);
    char rname[128]; snprintf(rname, sizeof(rname), "%s", r->name);
    pthread_mutex_unlock(&store_lock);

    cJSON* tdata = trigger_data ? trigger_data : cJSON_CreateObject();
    if (conds_dup) {
        int pass = Conditions_Evaluate(conds_dup, cond_logic, tdata);
        cJSON_Delete(conds_dup);
        if (!pass) {
            EventLog_Append(rid, rname, 0, "condition", tdata, 0, 0);
            if (!trigger_data) cJSON_Delete(tdata);
            cJSON_Delete(actions_dup);
            return -1;
        }
    }
    EventLog_Append(rid, rname, 1, "manual", tdata, 0, 0);
    AlertStream_Broadcast(rid, rname, tdata);
    Actions_Execute(rid, actions_dup, tdata);
    if (!trigger_data) cJSON_Delete(tdata);
    cJSON_Delete(actions_dup);
    return 1;
}

typedef struct {
    char   rule_id[37];
    cJSON* trigger_data;
    int    result;
} FireJob;

static void fire_job_run(gpointer data) {
    FireJob* job = data;
    job->result = fire_rule_here(job->rule_id, job->trigger_data, 1);
}

static void fire_job_run_logged(gpointer data) {
    FireJob* job = data;
    fire_job_run(job);
    if (job->result < 0)
        LOG("run_rule: conditions of rule %s not met, actions skipped", job->rule_id);
}

static void fire_job_free(gpointer data) {
    FireJob* job = data;
    cJSON_Delete(job->trigger_data);
    g_free(job);
}

/* Manual runs go through the rule's lane too, so they keep its order. From
 * the HTTP API the caller waits for the result. From a rule's actions
 * (run_rule) it is queued instead: waiting there could deadlock two rules
 * that run each other; the result is logged and 1 returned. */
static int fire_rule(const char* id, cJSON* trigger_data) {
    if (!id) return 0;
    FireJob* job = g_new0(FireJob, 1);
    snprintf(job->rule_id, sizeof(job->rule_id), "%.36s", id);
    job->trigger_data = trigger_data ? cJSON_Duplicate(trigger_data, 1) : NULL;
    if (Runner_Current_Key()) {
        if (!RuleEngine_Exists(id)) { fire_job_free(job); return 0; }
        Runner_Post(job->rule_id, fire_job_run_logged, job, fire_job_free);
        return 1;
    }
    Runner_Call(job->rule_id, fire_job_run, job);
    int result = job->result;
    fire_job_free(job);
    return result;
}

int RuleEngine_Fire(const char* id, cJSON* trigger_data) {
    return fire_rule(id, trigger_data);
}

int RuleEngine_Run(const char* id, cJSON* trigger_data) {
    return fire_rule(id, trigger_data);
}

int RuleEngine_Count(void) {
    pthread_mutex_lock(&store_lock);
    int c = rule_count;
    pthread_mutex_unlock(&store_lock);
    return c;
}

int RuleEngine_Count_Enabled(void) {
    pthread_mutex_lock(&store_lock);
    int c = 0;
    for (int i = 0; i < rule_count; i++) if (rules[i].enabled) c++;
    pthread_mutex_unlock(&store_lock);
    return c;
}
