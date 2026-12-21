#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <errno.h>
#include <math.h>
#include <glib.h>

#include "event_log.h"
#include "triggers.h"
#include "scheduler.h"
#include "variables.h"
#include "mqtt_client.h"
#include "actions.h"
#include "modbus_codec.h"
#include "modbus_pool.h"
#include "gps.h"
#include "../vapix.h"
#include "../axevents.h"

/* Simple MQTT topic filter matching (supports + and #) */
static int mqtt_topic_matches(const char* filter, const char* topic) {
    const char* f = filter;
    const char* t = topic;
    while (*f && *t) {
        if (*f == '#') return 1;   /* matches everything remaining */
        if (*f == '+') {
            /* skip one level in topic */
            while (*t && *t != '/') t++;
            f++;
        } else {
            if (*f != *t) return 0;
            f++; t++;
        }
    }
    /* Both exhausted, or filter ends with # */
    return (*f == '\0' && *t == '\0') || (*f == '#');
}

#define LOG(fmt, args...)      syslog(LOG_INFO,    "triggers: " fmt, ## args)
#define LOG_WARN(fmt, args...) EventLog_Syslog(LOG_WARNING, "triggers", fmt, ## args)

#define MAX_SUBS 512
#define TRIG_VAPIX_EVENT       0
#define TRIG_HTTP_WEBHOOK      1
#define TRIG_SCHEDULE          2
#define TRIG_IO_INPUT          3
#define TRIG_COUNTER_THRESHOLD 4
#define TRIG_RULE_FIRED        5
#define TRIG_MQTT_MESSAGE      6
#define TRIG_AOA_SCENARIO      7
#define TRIG_MANUAL            8
#define TRIG_MODBUS_READ       9
#define TRIG_SPARKPLUG_COMMAND 10
#define TRIG_MODBUS_ERROR      11
#define TRIG_GPS_UPDATE        12
#define TRIG_GPS_SPEED         13
#define TRIG_GPS_GEOFENCE      14
#define TRIG_GPS_FIX           15

#define VAR_TEXT_LEN 512   /* longest variable value */

/* One value of a modbus_read: the single register, or a map entry. */
typedef struct {
    mb_field_t f;
    char       var[64];   /* variable to store it in; "" = none */
} MbEntry;

typedef struct {
    int    type;
    char   rule_id[37];
    int    trigger_index;
    int    acap_subscription_id; /* for VAPIX subscriptions */

    /* vapix_event fields — stored as JSON for matching */
    cJSON* topic_filter;   /* {topic0:{ns:val}, topic1:{ns:val}, ...} */
    char   filter_key[64]; /* e.g. "active" (boolean filter) */
    int    filter_value;   /* expected bool value (-1 = don't filter) */

    /* Numeric value threshold filter (vapix_event only) */
    char   value_key[64];      /* field name to compare, e.g. "MaxTemp" */
    char   value_op[8];        /* "gt", "lt", "gte", "lte", "eq", "between" */
    double value_threshold;    /* comparison value (lower bound for "between") */
    double value_threshold2;   /* upper bound for "between" */
    int    value_hold_secs;    /* condition must hold for N secs; 0 = fire immediately */
    time_t value_since;        /* when hold condition first became true; 0 = not active */
    int    value_hysteresis;   /* 1 = fired for this activation; reset when cond drops */

    /* String value filter (vapix_event only) */
    char   string_key[64];     /* field name to match, e.g. "state" */
    char   string_value[256];  /* expected substring */

    /* Passive subscription — caches data but never fires rules */
    int    passive;
    cJSON* cached_data;        /* last-seen event data; we own this */

    /* http_webhook */
    char   token[128];

    /* io_input */
    int    io_port;
    int    io_edge;       /* 0=rising, 1=falling, 2=both, 3=supervised fault (cut/short) */
    int    io_hold_secs;  /* must hold in triggered state for N secs; 0=fire immediately */
    time_t io_since;      /* when edge first matched; 0=not pending */
    int    io_last_state; /* last evaluated state: 1=active, 0=inactive, -1=unknown */
    int    io_pending;    /* a port event waits for io_flush() */
    int    io_debounce_ms; /* input must be quiet this long before its state is evaluated */
    gint64 io_due_ms;      /* monotonic ms when the pending state may be evaluated */

    /* counter_threshold */
    char   counter_name[64];
    char   counter_op[8];
    double counter_threshold;
    int    counter_hysteresis; /* 1 = waiting for reset before re-firing */

    /* rule_fired */
    char   watched_rule_id[37];

    /* mqtt_message */
    char   mqtt_topic_filter[256]; /* supports MQTT wildcards + / # */
    char   mqtt_payload_filter[256]; /* optional substring match; empty = any payload */

    /* sparkplug_command */
    char   spb_metric[128];      /* metric name written by the host; empty = any */
    char   spb_value_filter[128];/* optional exact value match; empty = any */

    /* aoa_scenario */
    int    aoa_scenario_id;          /* AOA scenario number (1-based) */
    char   aoa_object_class[32];     /* optional: "human", "car", "bike", "truck", "bus", "" = any */

    /* modbus_read */
    char   modbus_connection_type[16]; /* "tcp", "rtu", or "serial_gateway" */
    char   modbus_host[128];          /* TCP: hostname or IP */
    int    modbus_port;               /* TCP: port (default 502) */
    char   modbus_device[64];         /* RTU: device path e.g. "/dev/ttyS1" */
    int    modbus_baud;               /* RTU: baud rate */
    char   modbus_parity[4];          /* RTU: "N", "E", "O" */
    int    modbus_slave_id;           /* Modbus slave/device address (1-247) */
    char   modbus_reg_type[16];       /* "holding", "input", "coil", "discrete" */
    int    modbus_register;           /* first register of the read (0-65535) */
    int    modbus_count;              /* registers (or bits) in the read */
    mb_span_t* modbus_spans;          /* heap: the requests of one poll */
    int    modbus_nspans;
    int    modbus_poll_interval;      /* seconds between polls */
    time_t modbus_last_poll;          /* timestamp of last poll */
    MbEntry* modbus_map;              /* heap: values decoded from the read */
    int    modbus_map_count;
    int    modbus_block;              /* 1 = "map" given */
    int    modbus_bits;               /* coils / discrete inputs */
    int    modbus_compare;            /* map entry for the threshold and trigger.value */
    char*  modbus_last_sig;           /* heap: no threshold: values last time, to fire on change */
    unsigned modbus_serial;           /* identifies this subscription to the worker */
    int    modbus_busy;               /* a read is queued or running */

    /* modbus_error */
    char   mberr_device[128];         /* substring of the device; "" = any */
    int    mberr_slave;               /* 0 = any */
    int    mberr_every;               /* 1 = every failed request, 0 = when failing starts */

    /* GPS triggers */
    int    gps_interval;
    time_t gps_last_fire;
    char   gps_op[8];
    char   gps_unit[12];
    double gps_threshold;
    double gps_threshold2;
    double gps_hysteresis;
    int    gps_active;
    double geofence_lat;
    double geofence_lon;
    double geofence_radius;
    double geofence_points_lat[32];
    double geofence_points_lon[32];
    int    geofence_point_count;
    int    geofence_state;            /* -1 unknown, 0 outside, 1 inside */
    char   geofence_event[8];         /* enter, exit, both */
    char   gps_fix_event[12];         /* acquired, lost, stale */
    int    gps_fix_state;              /* -1 unknown, 0 no fix, 1 valid, 2 stale */
} Subscription;

static Subscription   subs[MAX_SUBS];
static int            sub_count = 0;
static unsigned       modbus_serial_next = 0;
static Trigger_Fire_Fn fire_fn  = NULL;
static guint          io_flush_source = 0;

#define IO_DEBOUNCE_DEFAULT_MS 300
#define IO_DEBOUNCE_MAX_MS     10000

/*-----------------------------------------------------
 * Scheduler callback bridge
 *-----------------------------------------------------*/
static void sched_fired(const char* rule_id, int trigger_index) {
    if (!fire_fn) return;
    cJSON* data = cJSON_CreateObject();
    cJSON_AddStringToObject(data, "type", "schedule");
    fire_fn(rule_id, trigger_index, data);
    cJSON_Delete(data);
}

/*-----------------------------------------------------
 * Numeric value comparison helper
 *-----------------------------------------------------*/
static int value_passes(double actual, const char* op, double threshold, double threshold2) {
    if (strcmp(op, "gt")      == 0) return actual >  threshold;
    if (strcmp(op, "lt")      == 0) return actual <  threshold;
    if (strcmp(op, "gte")     == 0) return actual >= threshold;
    if (strcmp(op, "lte")     == 0) return actual <= threshold;
    if (strcmp(op, "eq")      == 0) return actual == threshold;
    if (strcmp(op, "between") == 0) return actual >= threshold && actual <= threshold2;
    return 0;
}

/*-----------------------------------------------------
 * Build a VAPIX subscription declaration from trigger config
 *
 * Config keys: topic0, topic1, topic2, topic3 as {"namespace": "value"}
 *-----------------------------------------------------*/
static cJSON* build_subscription_decl(const char* rule_id, int tidx, cJSON* cfg) {
    cJSON* decl = cJSON_CreateObject();
    char name[128];
    snprintf(name, sizeof(name), "rule_%s_trigger_%d", rule_id, tidx);
    cJSON_AddStringToObject(decl, "name", name);

    const char* keys[] = {"topic0", "topic1", "topic2", "topic3", NULL};
    for (int i = 0; keys[i]; i++) {
        cJSON* t = cJSON_GetObjectItem(cfg, keys[i]);
        if (t) cJSON_AddItemToObject(decl, keys[i], cJSON_Duplicate(t, 1));
    }
    return decl;
}

static void add_topic(cJSON* obj, const char* key, const char* ns, const char* value) {
    cJSON* t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, ns, value);
    cJSON_AddItemToObject(obj, key, t);
}

/* The editor never sets topics for io_input, so default to the digital input
 * port event, or the supervised one for the cut/short edges. */
static cJSON* io_input_default_topics(cJSON* trig) {
    const char* edge = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "edge"));
    int supervised = edge && (strcmp(edge, "cut") == 0 || strcmp(edge, "short") == 0);
    cJSON* topics = cJSON_CreateObject();
    add_topic(topics, "topic0", "tns1", "Device");
    add_topic(topics, "topic1", "tnsaxis", "IO");
    add_topic(topics, "topic2", "tnsaxis", supervised ? "SupervisedPort" : "Port");
    return topics;
}

/*-----------------------------------------------------
 * Check if a VAPIX event matches a subscription's topic filter
 *-----------------------------------------------------*/
static int event_topic_matches(Subscription* s, cJSON* event) {
    if (!s->topic_filter) return 1; /* no filter = match all */

    /* axevents.c flattens topic levels into one "event" path (e.g.
     * "VideoSource/Thermometry/TemperatureDetection") and drops namespaces,
     * so rebuild that path from the filter's local names and compare. */
    cJSON* event_path = cJSON_GetObjectItem(event, "event");
    if (!event_path || !event_path->valuestring) return 0;

    char expected[200];
    int pos = 0;
    const char* keys[] = {"topic0", "topic1", "topic2", "topic3", NULL};
    for (int i = 0; keys[i]; i++) {
        cJSON* t = cJSON_GetObjectItem(s->topic_filter, keys[i]);
        if (!t || !t->child || !t->child->valuestring || !t->child->valuestring[0]) continue;
        if (pos > 0 && pos < (int)sizeof(expected) - 1) expected[pos++] = '/';
        /* As axevents.c does: topic0 "CameraApplicationPlatform" is encoded as "acap" */
        const char* val = (i == 0 && strcmp(t->child->valuestring, "CameraApplicationPlatform") == 0)
                          ? "acap" : t->child->valuestring;
        while (*val && pos < (int)sizeof(expected) - 1) expected[pos++] = *val++;
    }
    expected[pos] = '\0';
    /* Prefix match on whole levels: "VideoSource/Thermometry" matches
     * "VideoSource/Thermometry/TemperatureDetection". */
    size_t elen = strlen(expected);
    if (strncmp(event_path->valuestring, expected, elen) != 0) return 0;
    char next = event_path->valuestring[elen];
    return next == '\0' || next == '/';
}

static void free_sub(Subscription* s) {
    if (s->topic_filter) cJSON_Delete(s->topic_filter);
    if (s->cached_data)  cJSON_Delete(s->cached_data);
    free(s->modbus_map);
    free(s->modbus_spans);
    free(s->modbus_last_sig);
    s->topic_filter = NULL;
    s->cached_data = NULL;
    s->modbus_map = NULL;
    s->modbus_spans = NULL;
    s->modbus_last_sig = NULL;
}

static void modbus_status(const mb_status_t* st);

/*-----------------------------------------------------
 * Public API
 *-----------------------------------------------------*/

int Triggers_Init(Trigger_Fire_Fn fn) {
    memset(subs, 0, sizeof(subs));
    sub_count = 0;
    fire_fn = fn;
    Scheduler_Init(sched_fired);
    modbus_set_status_callback(modbus_status);
    return 1;
}

void Triggers_Cleanup(void) {
    if (io_flush_source) {
        g_source_remove(io_flush_source);
        io_flush_source = 0;
    }
    for (int i = 0; i < sub_count; i++) {
        if (subs[i].acap_subscription_id > 0)
            AxEvents_Unsubscribe(subs[i].acap_subscription_id);
        free_sub(&subs[i]);
    }
    sub_count = 0;
    Scheduler_Cleanup();
    modbus_worker_stop();
}

void Triggers_Unsubscribe_Rule(const char* rule_id) {
    if (!rule_id) return;
    Scheduler_Unregister_Rule(rule_id);

    int i = 0;
    while (i < sub_count) {
        if (strcmp(subs[i].rule_id, rule_id) == 0) {
            if (subs[i].acap_subscription_id > 0)
                AxEvents_Unsubscribe(subs[i].acap_subscription_id);
            if (subs[i].type == TRIG_MQTT_MESSAGE && subs[i].mqtt_topic_filter[0])
                MQTT_Unsubscribe(subs[i].mqtt_topic_filter);
            free_sub(&subs[i]);
            if (i < sub_count - 1)
                subs[i] = subs[sub_count - 1];
            sub_count--;
        } else {
            i++;
        }
    }
}

/* The values a modbus_read decodes: the "map" entries, or the single register
 * with its data_type. Sets the span to read and creates the variables. */
static int modbus_parse_values(Subscription* s, cJSON* trig) {
    s->modbus_bits = strcmp(s->modbus_reg_type, "coil") == 0 || strcmp(s->modbus_reg_type, "discrete") == 0;
    cJSON* map = cJSON_GetObjectItem(trig, "map");
    int n = cJSON_IsArray(map) ? cJSON_GetArraySize(map) : 0;
    s->modbus_block = n > 0;
    s->modbus_map = calloc((size_t)(n > 0 ? n : 1), sizeof(MbEntry));
    if (!s->modbus_map) return -1;
    char err[160];
    if (n > 0) {
        const char* cmp = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "compare"));
        cJSON* e;
        cJSON_ArrayForEach(e, map) {
            MbEntry* m = &s->modbus_map[s->modbus_map_count];
            if (mb_field_parse(e, "type", "order", s->modbus_bits, &m->f, err, sizeof(err)) != 0) {
                LOG_WARN("modbus_read: rule %s, map entry %d: %s", s->rule_id, s->modbus_map_count + 1, err);
                return -1;
            }
            const char* var = cJSON_GetStringValue(cJSON_GetObjectItem(e, "var"));
            snprintf(m->var, sizeof(m->var), "%s", var ? var : "");
            if (cmp && cmp[0] && strcmp(cmp, m->var) == 0) s->modbus_compare = s->modbus_map_count;
            s->modbus_map_count++;
        }
    } else {
        MbEntry* m = &s->modbus_map[0];
        if (mb_field_parse(trig, "data_type", "word_order", s->modbus_bits, &m->f, err, sizeof(err)) != 0) {
            LOG_WARN("modbus_read: rule %s: %s", s->rule_id, err);
            return -1;
        }
        const char* var = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "variable"));
        snprintf(m->var, sizeof(m->var), "%s", var ? var : "");
        s->modbus_map_count = 1;
    }
    int lo = 65536, hi = -1;
    for (int i = 0; i < s->modbus_map_count; i++) {
        const mb_field_t* f = &s->modbus_map[i].f;
        if (f->reg < lo) lo = f->reg;
        if (f->reg + f->nregs - 1 > hi) hi = f->reg + f->nregs - 1;
        /* Modbus variables are volatile unless the user made them persistent */
        const char* var = s->modbus_map[i].var;
        if (var[0]) {
            char* cur = Variables_Get(var);
            if (cur) free(cur);
            else Variables_Set_Options(var, 0, NULL);
        }
    }
    s->modbus_register = lo;
    s->modbus_count = hi - lo + 1;
    if (s->modbus_count > MB_MAX_SPAN) {
        LOG_WARN("modbus_read: rule %s: the map spans %d registers, more than %d", s->rule_id,
                 s->modbus_count, MB_MAX_SPAN);
        return -1;
    }
    mb_field_t* fs = malloc((size_t)s->modbus_map_count * sizeof(*fs));
    if (!fs) return -1;
    for (int i = 0; i < s->modbus_map_count; i++) fs[i] = s->modbus_map[i].f;
    mb_span_t spans[MB_MAX_REQUESTS];
    int n_spans = mb_plan_reads(fs, s->modbus_map_count, s->modbus_bits ? MB_MAX_READ_BITS : MB_MAX_READ_REGS,
                                spans, MB_MAX_REQUESTS);
    free(fs);
    if (n_spans < 1) {
        LOG_WARN("modbus_read: rule %s: the map needs more than %d read requests", s->rule_id, MB_MAX_REQUESTS);
        return -1;
    }
    s->modbus_spans = malloc((size_t)n_spans * sizeof(*spans));
    if (!s->modbus_spans) return -1;
    memcpy(s->modbus_spans, spans, (size_t)n_spans * sizeof(*spans));
    s->modbus_nspans = n_spans;
    return 0;
}

int Triggers_Subscribe_Rule(const char* rule_id, cJSON* triggers_array) {
    if (!rule_id || !triggers_array) return 0;

    Triggers_Unsubscribe_Rule(rule_id);

    int idx = 0;
    cJSON* trig;
    cJSON_ArrayForEach(trig, triggers_array) {
        if (sub_count >= MAX_SUBS) { LOG_WARN("subscription table full (%d) — cannot subscribe more triggers", MAX_SUBS); break; }

        const char* type = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "type"));
        if (!type) { idx++; continue; }

        Subscription* s = &subs[sub_count];
        memset(s, 0, sizeof(Subscription));
        snprintf(s->rule_id, sizeof(s->rule_id), "%s", rule_id);
        s->trigger_index = idx;
        s->filter_value  = -1; /* not filtering by value */
        s->geofence_state = -1;
        s->gps_fix_state = -1;

        if (strcmp(type, "vapix_event") == 0 || strcmp(type, "io_input") == 0) {
            s->type = (strcmp(type, "io_input") == 0) ? TRIG_IO_INPUT : TRIG_VAPIX_EVENT;

            cJSON* io_topics = NULL;
            cJSON* topic_src = trig;
            if (s->type == TRIG_IO_INPUT && !cJSON_GetObjectItem(trig, "topic0"))
                topic_src = io_topics = io_input_default_topics(trig);

            /* Store topic filter for demuxing */
            cJSON* tf = cJSON_CreateObject();
            const char* tkeys[] = {"topic0","topic1","topic2","topic3",NULL};
            for (int k = 0; tkeys[k]; k++) {
                cJSON* t = cJSON_GetObjectItem(topic_src, tkeys[k]);
                if (t) cJSON_AddItemToObject(tf, tkeys[k], cJSON_Duplicate(t, 1));
            }
            s->topic_filter = tf;

            /* Optional boolean value filter */
            const char* fkey = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "filter_key"));
            if (fkey) snprintf(s->filter_key, sizeof(s->filter_key), "%s", fkey);
            cJSON* fval = cJSON_GetObjectItem(trig, "filter_value");
            if (fval) s->filter_value = cJSON_IsTrue(fval) ? 1 : 0;

            /* Numeric value threshold filter */
            const char* vkey = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "value_key"));
            if (vkey && vkey[0]) snprintf(s->value_key, sizeof(s->value_key), "%s", vkey);
            const char* vop = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "value_op"));
            if (vop && vop[0]) snprintf(s->value_op, sizeof(s->value_op), "%s", vop);
            cJSON* vthresh = cJSON_GetObjectItem(trig, "value_threshold");
            if (vthresh) s->value_threshold = vthresh->valuedouble;
            cJSON* vthresh2 = cJSON_GetObjectItem(trig, "value_threshold2");
            if (vthresh2) s->value_threshold2 = vthresh2->valuedouble;
            cJSON* vhold = cJSON_GetObjectItem(trig, "value_hold_secs");
            if (vhold) s->value_hold_secs = (int)vhold->valuedouble;

            /* String value filter */
            const char* skey = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "string_key"));
            if (skey && skey[0]) snprintf(s->string_key, sizeof(s->string_key), "%s", skey);
            const char* sval = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "string_value"));
            if (sval && sval[0]) snprintf(s->string_value, sizeof(s->string_value), "%s", sval);

            if (s->type == TRIG_IO_INPUT) {
                cJSON* port_j = cJSON_GetObjectItem(trig, "port");
                s->io_port = port_j ? (int)port_j->valuedouble : 1;
                const char* edge = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "edge"));
                if (!edge || strcmp(edge, "rising") == 0) s->io_edge = 0;
                else if (strcmp(edge, "falling") == 0) s->io_edge = 1;
                else if (strcmp(edge, "cut") == 0) {
                    s->io_edge = 3; /* supervised fault state */
                    snprintf(s->string_value, sizeof(s->string_value), "cut");
                } else if (strcmp(edge, "short") == 0) {
                    s->io_edge = 3; /* supervised fault state */
                    snprintf(s->string_value, sizeof(s->string_value), "short");
                } else {
                    s->io_edge = 2;
                }
                cJSON* hold_j = cJSON_GetObjectItem(trig, "hold_secs");
                if (hold_j) s->io_hold_secs = (int)hold_j->valuedouble;
                cJSON* deb_j = cJSON_GetObjectItem(trig, "debounce_ms");
                int deb = cJSON_IsNumber(deb_j) ? (int)deb_j->valuedouble : IO_DEBOUNCE_DEFAULT_MS;
                s->io_debounce_ms = deb < 0 ? 0 : deb > IO_DEBOUNCE_MAX_MS ? IO_DEBOUNCE_MAX_MS : deb;
                s->io_last_state = -1;
            }

            /* Subscribe to VAPIX events */
            if (strcmp(type, "vapix_event") == 0 || strcmp(type, "io_input") == 0) {
                cJSON* decl = build_subscription_decl(rule_id, idx, topic_src);
                int sub_id = AxEvents_Subscribe(decl, NULL);
                cJSON_Delete(decl);
                s->acap_subscription_id = sub_id;
                if (!sub_id) LOG_WARN("VAPIX subscribe failed for rule %s trigger %d", rule_id, idx);
            }
            cJSON_Delete(io_topics);

        } else if (strcmp(type, "http_webhook") == 0) {
            s->type = TRIG_HTTP_WEBHOOK;
            const char* tok = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "token"));
            if (tok && strlen(tok) >= sizeof(s->token))
                LOG_WARN("webhook token for rule %s truncated to %d chars", rule_id, (int)sizeof(s->token) - 1);
            snprintf(s->token, sizeof(s->token), "%s", tok ? tok : "");

        } else if (strcmp(type, "schedule") == 0) {
            s->type = TRIG_SCHEDULE;
            Scheduler_Register(rule_id, idx, trig);

        } else if (strcmp(type, "counter_threshold") == 0) {
            s->type = TRIG_COUNTER_THRESHOLD;
            const char* cname = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "counter_name"));
            const char* cop   = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "op"));
            cJSON* cval       = cJSON_GetObjectItem(trig, "value");
            snprintf(s->counter_name, sizeof(s->counter_name), "%s", cname ? cname : "");
            snprintf(s->counter_op,   sizeof(s->counter_op),   "%s", cop   ? cop   : "gt");
            s->counter_threshold = cval ? cval->valuedouble : 0;
            s->counter_hysteresis = 0;

        } else if (strcmp(type, "rule_fired") == 0) {
            s->type = TRIG_RULE_FIRED;
            const char* rid = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "rule_id"));
            snprintf(s->watched_rule_id, sizeof(s->watched_rule_id), "%s", rid ? rid : "");

        } else if (strcmp(type, "mqtt_message") == 0) {
            s->type = TRIG_MQTT_MESSAGE;
            const char* tf = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "topic_filter"));
            snprintf(s->mqtt_topic_filter, sizeof(s->mqtt_topic_filter), "%s", tf ? tf : "#");
            const char* pf = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "payload_filter"));
            snprintf(s->mqtt_payload_filter, sizeof(s->mqtt_payload_filter), "%s", pf ? pf : "");
            MQTT_Subscribe(s->mqtt_topic_filter);

        } else if (strcmp(type, "sparkplug_command") == 0) {
            s->type = TRIG_SPARKPLUG_COMMAND;
            const char* mn = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "metric"));
            snprintf(s->spb_metric, sizeof(s->spb_metric), "%s", mn ? mn : "");
            const char* vf = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "value_filter"));
            snprintf(s->spb_value_filter, sizeof(s->spb_value_filter), "%s", vf ? vf : "");

        } else if (strcmp(type, "aoa_scenario") == 0) {
            s->type = TRIG_AOA_SCENARIO;
            cJSON* sid_j = cJSON_GetObjectItem(trig, "scenario_id");
            s->aoa_scenario_id = sid_j ? (int)sid_j->valuedouble : 1;
            const char* oc = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "object_class"));
            snprintf(s->aoa_object_class, sizeof(s->aoa_object_class), "%s",
                     oc && g_ascii_strcasecmp(oc, "any") != 0 ? oc : "");

            /* Build topic filter for Device1Scenario<N> */
            char scen_name[32];
            snprintf(scen_name, sizeof(scen_name), "Device1Scenario%d", s->aoa_scenario_id);
            cJSON* tf = cJSON_CreateObject();
            cJSON* t0 = cJSON_CreateObject(); cJSON_AddStringToObject(t0, "tnsaxis", "CameraApplicationPlatform");
            cJSON* t1 = cJSON_CreateObject(); cJSON_AddStringToObject(t1, "tnsaxis", "ObjectAnalytics");
            cJSON* t2 = cJSON_CreateObject(); cJSON_AddStringToObject(t2, "tnsaxis", scen_name);
            cJSON_AddItemToObject(tf, "topic0", t0);
            cJSON_AddItemToObject(tf, "topic1", t1);
            cJSON_AddItemToObject(tf, "topic2", t2);
            s->topic_filter = tf;

            cJSON* decl = cJSON_CreateObject();
            char dname[128];
            snprintf(dname, sizeof(dname), "rule_%s_trigger_%d_aoa", rule_id, idx);
            cJSON_AddStringToObject(decl, "name", dname);
            cJSON_AddItemToObject(decl, "topic0", cJSON_Duplicate(t0, 1));
            cJSON_AddItemToObject(decl, "topic1", cJSON_Duplicate(t1, 1));
            cJSON_AddItemToObject(decl, "topic2", cJSON_Duplicate(t2, 1));
            int sub_id = AxEvents_Subscribe(decl, NULL);
            cJSON_Delete(decl);
            s->acap_subscription_id = sub_id;
            if (!sub_id) LOG_WARN("AOA subscribe failed for rule %s scenario %d", rule_id, s->aoa_scenario_id);

        } else if (strcmp(type, "manual") == 0) {
            /* Manual trigger — no subscription; fires only via the HTTP fire endpoint */
            s->type = TRIG_MANUAL;

        } else if (strcmp(type, "modbus_read") == 0) {
            s->type = TRIG_MODBUS_READ;
            const char* ctype = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "connection_type"));
            snprintf(s->modbus_connection_type, sizeof(s->modbus_connection_type), "%s", ctype ? ctype : "tcp");
            const char* host = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "host"));
            snprintf(s->modbus_host, sizeof(s->modbus_host), "%s", host ? host : "127.0.0.1");
            cJSON* port_j = cJSON_GetObjectItem(trig, "port");
            s->modbus_port = port_j ? (int)port_j->valuedouble : 502;
            const char* device = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "device"));
            snprintf(s->modbus_device, sizeof(s->modbus_device), "%s", device ? device : "/dev/ttyS1");
            cJSON* baud_j = cJSON_GetObjectItem(trig, "baud");
            s->modbus_baud = baud_j ? (int)baud_j->valuedouble : 9600;
            const char* parity = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "parity"));
            snprintf(s->modbus_parity, sizeof(s->modbus_parity), "%s", (parity && parity[0]) ? parity : "N");
            cJSON* slave_j = cJSON_GetObjectItem(trig, "slave_id");
            s->modbus_slave_id = slave_j ? (int)slave_j->valuedouble : 1;
            const char* rtype = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "register_type"));
            snprintf(s->modbus_reg_type, sizeof(s->modbus_reg_type), "%s", rtype ? rtype : "holding");
            if (modbus_parse_values(s, trig) != 0) {
                free_sub(s);
                idx++;
                continue;
            }
            cJSON* poll_j = cJSON_GetObjectItem(trig, "poll_interval");
            s->modbus_poll_interval = poll_j ? (int)poll_j->valuedouble : 30;
            if (s->modbus_poll_interval < 1) s->modbus_poll_interval = 1;
            /* Threshold comparison — reuse existing value_op/value_threshold fields */
            const char* vop = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "op"));
            if (vop && vop[0]) snprintf(s->value_op, sizeof(s->value_op), "%s", vop);
            cJSON* thresh_j = cJSON_GetObjectItem(trig, "threshold");
            if (thresh_j) s->value_threshold = thresh_j->valuedouble;
            cJSON* thresh2_j = cJSON_GetObjectItem(trig, "threshold2");
            if (thresh2_j) s->value_threshold2 = thresh2_j->valuedouble;
            s->modbus_last_poll = 0; /* force immediate first poll */
            s->modbus_serial = ++modbus_serial_next;
            /* No VAPIX subscription — polled via Triggers_Tick */

        } else if (strcmp(type, "modbus_error") == 0) {
            s->type = TRIG_MODBUS_ERROR;
            const char* dev = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "device"));
            snprintf(s->mberr_device, sizeof(s->mberr_device), "%s", dev ? dev : "");
            cJSON* slave_j = cJSON_GetObjectItem(trig, "slave_id");
            s->mberr_slave = cJSON_IsNumber(slave_j) ? (int)slave_j->valuedouble : 0;
            const char* fire_on = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "fire_on"));
            s->mberr_every = fire_on && strcmp(fire_on, "every") == 0;

        } else if (strcmp(type, "gps_update") == 0) {
            s->type = TRIG_GPS_UPDATE;
            cJSON* interval = cJSON_GetObjectItem(trig, "interval_s");
            s->gps_interval = cJSON_IsNumber(interval) ? (int)interval->valuedouble : 1;
            if (s->gps_interval < 1) s->gps_interval = 1;

        } else if (strcmp(type, "gps_speed") == 0) {
            s->type = TRIG_GPS_SPEED;
            const char* op = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "op"));
            const char* unit = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "unit"));
            snprintf(s->gps_op, sizeof(s->gps_op), "%s", op ? op : "gt");
            snprintf(s->gps_unit, sizeof(s->gps_unit), "%s", unit ? unit : "kmh");
            cJSON* value = cJSON_GetObjectItem(trig, "value");
            cJSON* value2 = cJSON_GetObjectItem(trig, "value2");
            cJSON* hysteresis = cJSON_GetObjectItem(trig, "hysteresis");
            s->gps_threshold = cJSON_IsNumber(value) ? value->valuedouble : 0.0;
            s->gps_threshold2 = cJSON_IsNumber(value2) ? value2->valuedouble : 0.0;
            s->gps_hysteresis = cJSON_IsNumber(hysteresis) ? hysteresis->valuedouble : 0.0;

        } else if (strcmp(type, "gps_geofence") == 0) {
            s->type = TRIG_GPS_GEOFENCE;
            const char* event = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "event"));
            snprintf(s->geofence_event, sizeof(s->geofence_event), "%s", event ? event : "enter");
            cJSON* lat = cJSON_GetObjectItem(trig, "latitude");
            cJSON* lon = cJSON_GetObjectItem(trig, "longitude");
            cJSON* radius = cJSON_GetObjectItem(trig, "radius_m");
            s->geofence_lat = cJSON_IsNumber(lat) ? lat->valuedouble : 0.0;
            s->geofence_lon = cJSON_IsNumber(lon) ? lon->valuedouble : 0.0;
            s->geofence_radius = cJSON_IsNumber(radius) ? radius->valuedouble : 0.0;
            cJSON* points = cJSON_GetObjectItem(trig, "points");
            cJSON* point;
            cJSON_ArrayForEach(point, points) {
                if (s->geofence_point_count >= 32 || !cJSON_IsArray(point) ||
                    cJSON_GetArraySize(point) < 2) break;
                cJSON* plat = cJSON_GetArrayItem(point, 0);
                cJSON* plon = cJSON_GetArrayItem(point, 1);
                if (!cJSON_IsNumber(plat) || !cJSON_IsNumber(plon)) continue;
                int p = s->geofence_point_count++;
                s->geofence_points_lat[p] = plat->valuedouble;
                s->geofence_points_lon[p] = plon->valuedouble;
            }

        } else if (strcmp(type, "gps_fix") == 0) {
            s->type = TRIG_GPS_FIX;
            s->gps_fix_state = 0;
            const char* event = cJSON_GetStringValue(cJSON_GetObjectItem(trig, "event"));
            snprintf(s->gps_fix_event, sizeof(s->gps_fix_event), "%s", event ? event : "acquired");

        } else {
            LOG_WARN("unknown trigger type '%s' for rule %s", type, rule_id);
            idx++;
            continue;
        }

        sub_count++;
        idx++;
    }
    return 1;
}

/* Replace a subscription's cached data with the event's fields
 * (everything except the "event" path key). */
/* AOA names the detected classes in classTypes ("human,car"); older AOA used reason. */
static int aoa_event_has_class(cJSON* event, const char* cls) {
    const char* keys[] = { "classTypes", "reason" };
    for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
        const char* v = cJSON_GetStringValue(cJSON_GetObjectItem(event, keys[k]));
        if (!v) continue;
        gchar** parts = g_strsplit(v, ",", -1);
        int hit = 0;
        for (gchar** p = parts; *p && !hit; p++)
            hit = g_ascii_strcasecmp(g_strstrip(*p), cls) == 0;
        g_strfreev(parts);
        if (hit) return 1;
    }
    return 0;
}

static void cache_event(Subscription* s, cJSON* event) {
    cJSON_Delete(s->cached_data);
    s->cached_data = cJSON_CreateObject();
    cJSON* item;
    cJSON_ArrayForEach(item, event) {
        if (!item->string || strcmp(item->string, "event") == 0) continue;
        cJSON_AddItemToObject(s->cached_data, item->string, cJSON_Duplicate(item, 1));
    }
}

static void fire_from_cache(Subscription* s, const char* type) {
    cJSON* tdata = cJSON_CreateObject();
    cJSON_AddStringToObject(tdata, "type", type);
    cJSON* ci;
    cJSON_ArrayForEach(ci, s->cached_data) {
        if (ci->string && !cJSON_GetObjectItem(tdata, ci->string))
            cJSON_AddItemToObject(tdata, ci->string, cJSON_Duplicate(ci, 1));
    }
    fire_fn(s->rule_id, s->trigger_index, tdata);
    cJSON_Delete(tdata);
}

static gint64 now_ms(void) {
    return g_get_monotonic_time() / 1000;
}

/* Reads the port's logical state now, like port.cgi reports it, since port
 * events can lag behind a bouncing input. Returns 1/0, or -1 on failure. */
static int io_read_port(int port) {
    char req[64];
    snprintf(req, sizeof(req), "io/port.cgi?checkactive=%d", port);
    char* resp = Vapix_Get(req);
    if (!resp) return -1;
    char key[24];
    snprintf(key, sizeof(key), "port%d=", port);
    const char* v = strstr(resp, key);
    int state = -1;
    if (v) {
        v += strlen(key);
        if (strncmp(v, "inactive", 8) == 0) state = 0;
        else if (strncmp(v, "active", 6) == 0) state = 1;
    }
    free(resp);
    return state;
}

static gboolean io_flush(gpointer user_data);

/* Runs io_flush() when the earliest pending I/O trigger is due. Idle priority,
 * so port events already queued are cached (and push deadlines back) first. */
static void io_schedule_flush(void) {
    gint64 due = -1;
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->io_pending && (due < 0 || s->io_due_ms < due)) due = s->io_due_ms;
    }
    if (io_flush_source) {
        g_source_remove(io_flush_source);
        io_flush_source = 0;
    }
    if (due < 0) return;
    gint64 wait = due - now_ms();
    io_flush_source = g_timeout_add_full(G_PRIORITY_DEFAULT_IDLE,
                                         wait > 0 ? (guint)wait : 0, io_flush, NULL, NULL);
}

/* Marks every I/O input trigger on this port pending with one shared deadline
 * (the longest debounce among them), so a rising and a falling rule on the
 * same port always judge the same settled state. */
static void io_mark_pending(int port) {
    int deb = 0;
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->type == TRIG_IO_INPUT && s->io_edge != 3 && s->io_port == port && !s->passive
            && s->io_debounce_ms > deb)
            deb = s->io_debounce_ms;
    }
    gint64 due = now_ms() + deb;
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->type != TRIG_IO_INPUT || s->io_edge == 3 || s->io_port != port || s->passive) continue;
        s->io_pending = 1;
        s->io_due_ms  = due;
    }
    io_schedule_flush();
}

/* Evaluates the state of each I/O input trigger once the input has been quiet
 * for its debounce time. Port events are only cached on arrival and each one
 * pushes the deadline back, so a bouncing contact fires at most once, after it
 * settles. Before deciding, the actual port state is read back once per port,
 * because events can still be in flight. Only a changed state counts. */
static gboolean io_flush(gpointer user_data) {
    (void)user_data;
    io_flush_source = 0;
    gint64 now = now_ms();
    struct { int port, state; } reads[8];
    int nreads = 0;
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (!s->io_pending || s->io_due_ms > now) continue;
        s->io_pending = 0;

        int active = -1;
        cJSON* st = s->cached_data ? cJSON_GetObjectItem(s->cached_data, "state") : NULL;
        if (cJSON_IsBool(st)) active = cJSON_IsTrue(st) ? 1 : 0;

        if (s->io_port > 0) {
            int read_state = -2;
            for (int r = 0; r < nreads; r++)
                if (reads[r].port == s->io_port) read_state = reads[r].state;
            if (read_state == -2) {
                read_state = io_read_port(s->io_port);
                if (nreads < (int)(sizeof(reads) / sizeof(reads[0]))) {
                    reads[nreads].port  = s->io_port;
                    reads[nreads].state = read_state;
                    nreads++;
                }
            }
            if (read_state >= 0 && read_state != active) {
                active = read_state;
                if (cJSON_IsBool(st))
                    cJSON_ReplaceItemInObject(s->cached_data, "state", cJSON_CreateBool(active));
            }
        }
        if (active < 0) continue;

        if (active == s->io_last_state) continue;
        s->io_last_state = active;

        if ((s->io_edge == 0 && !active) || (s->io_edge == 1 && active)) {
            s->io_since = 0; /* cancel any pending hold */
            continue;
        }
        if (s->io_hold_secs > 0) {
            /* Start hold timer — actual fire happens in Triggers_Tick */
            if (!s->io_since) s->io_since = time(NULL);
            continue;
        }
        fire_from_cache(s, "io_input");
    }
    io_schedule_flush();
    return G_SOURCE_REMOVE;
}

void Triggers_On_VAPIX_Event(cJSON* event, unsigned int subscription) {
    if (!event || !fire_fn) return;

    /* Refresh Device Event Query caches from any delivery of a matching topic
     * before rules fire, so a rule that triggers on the same event and then
     * queries it reads this event rather than the previous one. */
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->passive && event_topic_matches(s, event)) cache_event(s, event);
    }

    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->passive) continue;
        if (s->type != TRIG_VAPIX_EVENT && s->type != TRIG_IO_INPUT && s->type != TRIG_AOA_SCENARIO) continue;
        /* Every matching subscription receives its own copy of the event, so only
         * the subscription it was delivered to may handle it. Otherwise each rule
         * would fire once per subscription on the same topic. */
        if (subscription && (unsigned int)s->acap_subscription_id != subscription) continue;
        if (!event_topic_matches(s, event)) continue;

        /* Port events for all ports share one topic; ignore other ports before
         * caching so the cached state always belongs to this trigger's port. */
        if (s->type == TRIG_IO_INPUT && s->io_port > 0) {
            cJSON* port_j = cJSON_GetObjectItem(event, "port");
            int event_port = port_j && cJSON_IsNumber(port_j) ? (int)port_j->valuedouble : -1;
            /* Rules number ports from 1; the event's port is 0-based ("Port 1" = 0). */
            if (event_port != s->io_port - 1) continue;
        }

        cache_event(s, event);

        if (s->type == TRIG_IO_INPUT && s->io_edge != 3) {
            io_mark_pending(s->io_port);
            continue;
        }

        /* AOA scenario: require active=true, apply optional object-class filter */
        if (s->type == TRIG_AOA_SCENARIO) {
            cJSON* av = cJSON_GetObjectItem(event, "active");
            if (!av || !cJSON_IsTrue(av)) {
                Actions_Stop_Active_Siren(s->rule_id);
                continue;
            }
            if (s->aoa_object_class[0] && !aoa_event_has_class(event, s->aoa_object_class))
                continue;
            cJSON* tdata = cJSON_CreateObject();
            cJSON_AddStringToObject(tdata, "type", "aoa_scenario");
            cJSON_AddNumberToObject(tdata, "scenario_id", s->aoa_scenario_id);
            cJSON* ci;
            cJSON_ArrayForEach(ci, s->cached_data) {
                if (!ci->string) continue;
                if (!cJSON_GetObjectItem(tdata, ci->string))
                    cJSON_AddItemToObject(tdata, ci->string, cJSON_Duplicate(ci, 1));
            }
            fire_fn(s->rule_id, s->trigger_index, tdata);
            cJSON_Delete(tdata);
            continue;
        }

        /* Boolean value filter */
        if (s->filter_key[0] && s->filter_value >= 0) {
            cJSON* fv = cJSON_GetObjectItem(event, s->filter_key);
            if (!fv || (cJSON_IsTrue(fv) ? 1 : 0) != s->filter_value) {
                Actions_Stop_Active_Siren(s->rule_id);
                continue;
            }
        } else if (!s->value_key[0] && !s->string_key[0]) {
            /* No filter — stop siren if event carries active=false */
            cJSON* av = cJSON_GetObjectItem(event, "active");
            if (av && cJSON_IsBool(av) && !cJSON_IsTrue(av))
                Actions_Stop_Active_Siren(s->rule_id);
        }

        /* String value filter */
        if (s->string_key[0] && s->string_value[0]) {
            cJSON* sv = cJSON_GetObjectItem(event, s->string_key);
            const char* svstr = cJSON_GetStringValue(sv);
            if (!svstr || strstr(svstr, s->string_value) == NULL) continue;
        }

        /* Supervised fault state (cut/short); port states are handled in io_flush() */
        if (s->type == TRIG_IO_INPUT) {
            /* Note: requires supervision pre-configured via axis-cgi/supervisedio.cgi */
            cJSON* state_j = cJSON_GetObjectItem(event, "state");
            const char* state_str = cJSON_GetStringValue(state_j);
            if (!state_str || strcmp(state_str, s->string_value) != 0) {
                Actions_Stop_Active_Siren(s->rule_id);
                s->io_since = 0;
                continue;
            }

            if (s->io_hold_secs > 0) {
                /* Start hold timer — actual fire happens in Triggers_Tick */
                if (!s->io_since) s->io_since = time(NULL);
                continue;
            }
            /* No hold — fall through to fire immediately */
        }

        /* Numeric value threshold filter */
        if (s->value_key[0] && s->value_op[0]) {
            cJSON* vitem = cJSON_GetObjectItem(event, s->value_key);
            if (!vitem || !cJSON_IsNumber(vitem)) {
                /* Field absent or non-numeric — reset and skip */
                s->value_since = 0; s->value_hysteresis = 0;
                continue;
            }
            int passes = value_passes(vitem->valuedouble, s->value_op, s->value_threshold, s->value_threshold2);
            if (!passes) {
                /* Condition dropped — reset so next activation can fire */
                if (s->value_hysteresis) Actions_Stop_Active_Siren(s->rule_id);
                s->value_since = 0; s->value_hysteresis = 0;
                continue;
            }
            if (s->value_hysteresis) continue; /* already fired; waiting for reset */
            if (s->value_hold_secs > 0) {
                if (!s->value_since) { s->value_since = time(NULL); continue; }
                if ((time(NULL) - s->value_since) < (time_t)s->value_hold_secs) continue;
            }
            /* Fire once and latch until condition clears */
            s->value_hysteresis = 1;
        }

        /* Build trigger_data from the cache we just populated */
        cJSON* tdata = cJSON_CreateObject();
        cJSON_AddStringToObject(tdata, "type", s->type == TRIG_IO_INPUT ? "io_input" : "vapix_event");
        cJSON* ci;
        cJSON_ArrayForEach(ci, s->cached_data) {
            if (!ci->string) continue;
            if (!cJSON_GetObjectItem(tdata, ci->string))
                cJSON_AddItemToObject(tdata, ci->string, cJSON_Duplicate(ci, 1));
        }

        fire_fn(s->rule_id, s->trigger_index, tdata);
        cJSON_Delete(tdata);
    }
}

/* Constant-time string comparison to prevent timing attacks on webhook tokens */
static int token_equals(const char* a, const char* b) {
    size_t la = strlen(a), lb = strlen(b);
    unsigned char diff = (la != lb);
    size_t len = la < lb ? la : lb;
    for (size_t i = 0; i < len; i++)
        diff |= (unsigned char)a[i] ^ (unsigned char)b[i];
    return diff == 0;
}

int Triggers_On_Webhook(const char* token, cJSON* payload) {
    if (!fire_fn) return 0;
    int fired = 0;
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->type != TRIG_HTTP_WEBHOOK) continue;
        /* A webhook trigger without a token never fires (stored rules may predate
         * the token requirement). */
        if (!s->token[0] || !token_equals(s->token, token ? token : "")) continue;

        cJSON* tdata = cJSON_CreateObject();
        cJSON_AddStringToObject(tdata, "type", "http_webhook");
        if (payload) {
            cJSON_AddItemToObject(tdata, "payload", cJSON_Duplicate(payload, 1));
            /* Flatten top-level payload keys so {{trigger.mykey}} works directly */
            if (cJSON_IsObject(payload)) {
                cJSON* pf;
                cJSON_ArrayForEach(pf, payload) {
                    if (pf->string && !cJSON_GetObjectItem(tdata, pf->string))
                        cJSON_AddItemToObject(tdata, pf->string, cJSON_Duplicate(pf, 1));
                }
            }
        }
        fire_fn(s->rule_id, s->trigger_index, tdata);
        cJSON_Delete(tdata);
        fired++;
    }
    return fired;
}

void Triggers_On_Rule_Fired(const char* fired_rule_id) {
    if (!fire_fn || !fired_rule_id) return;
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->type != TRIG_RULE_FIRED) continue;
        if (s->watched_rule_id[0] &&
            strcmp(s->watched_rule_id, fired_rule_id) != 0) continue;

        cJSON* tdata = cJSON_CreateObject();
        cJSON_AddStringToObject(tdata, "type", "rule_fired");
        cJSON_AddStringToObject(tdata, "fired_rule_id", fired_rule_id);
        fire_fn(s->rule_id, s->trigger_index, tdata);
        cJSON_Delete(tdata);
    }
}

void Triggers_On_MQTT_Message(const char* topic, const char* payload, int payload_len) {
    (void)payload_len;
    if (!fire_fn || !topic) return;
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->type != TRIG_MQTT_MESSAGE) continue;
        if (!mqtt_topic_matches(s->mqtt_topic_filter, topic)) continue;
        if (s->mqtt_payload_filter[0] &&
            (!payload || !strstr(payload, s->mqtt_payload_filter))) continue;

        cJSON* tdata = cJSON_CreateObject();
        cJSON_AddStringToObject(tdata, "type",    "mqtt_message");
        cJSON_AddStringToObject(tdata, "topic",   topic);
        cJSON_AddStringToObject(tdata, "payload", payload ? payload : "");
        /* A JSON object payload also exposes its top-level fields as
         * {{trigger.KEY}}; they never replace type, topic or payload. */
        cJSON* json = payload ? cJSON_Parse(payload) : NULL;
        if (cJSON_IsObject(json)) {
            cJSON* f;
            cJSON_ArrayForEach(f, json) {
                if (!f->string || cJSON_GetObjectItem(tdata, f->string)) continue;
                cJSON_AddItemToObject(tdata, f->string, cJSON_Duplicate(f, 1));
            }
        }
        cJSON_Delete(json);
        fire_fn(s->rule_id, s->trigger_index, tdata);
        cJSON_Delete(tdata);
    }
}

void Triggers_On_Sparkplug_Command(const char* metric, const char* value) {
    if (!fire_fn || !metric) return;
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->type != TRIG_SPARKPLUG_COMMAND) continue;
        if (s->spb_metric[0] && strcmp(s->spb_metric, metric) != 0) continue;
        if (s->spb_value_filter[0] &&
            (!value || strcmp(s->spb_value_filter, value) != 0)) continue;

        cJSON* tdata = cJSON_CreateObject();
        cJSON_AddStringToObject(tdata, "type",   "sparkplug_command");
        cJSON_AddStringToObject(tdata, "metric", metric);
        cJSON_AddStringToObject(tdata, "value",  value ? value : "");
        fire_fn(s->rule_id, s->trigger_index, tdata);
        cJSON_Delete(tdata);
    }
}

/* Main loop: result of a Modbus read queued by Triggers_Tick. Results for
 * subscriptions removed or replaced in the meantime are dropped. Failures are
 * logged by modbus_status(). */
static void modbus_read_done(const mb_read_result_t* r) {
    Subscription* s = NULL;
    for (int i = 0; i < sub_count; i++) {
        if (subs[i].type == TRIG_MODBUS_READ && subs[i].modbus_serial == r->tag) { s = &subs[i]; break; }
    }
    if (!s) return;
    s->modbus_busy = 0;
    if (!r->status.ok || r->count != s->modbus_count) return;

    /* Decode every value, store the variables, and collect the values for
     * the trigger data and the change check. */
    cJSON* values = cJSON_CreateObject();
    cJSON* sig = cJSON_CreateArray();
    double cmp_num = 0;
    cJSON* cmp_item = NULL;
    char text[VAR_TEXT_LEN];
    for (int i = 0; i < s->modbus_map_count; i++) {
        const MbEntry* m = &s->modbus_map[i];
        const mb_field_t* f = &m->f;
        const uint16_t* regs = r->data + (f->reg - s->modbus_register);
        cJSON* item;
        if (!s->modbus_bits && f->type == MB_T_STRING) {
            mb_decode_string(regs, f->nregs, f->order, f->charset, text, sizeof(text));
            item = cJSON_CreateString(text);
        } else {
            double v = s->modbus_bits ? (double)(regs[0] ? 1 : 0)
                     : mb_scale(mb_decode_number(regs, f->type, f->order), f->scale, f->offset, f->decimals);
            mb_format_number(v, s->modbus_bits ? -1 : f->decimals, text, sizeof(text));
            item = cJSON_CreateNumber(v);
            if (i == s->modbus_compare) cmp_num = v;
        }
        if (m->var[0]) Variables_Set(m->var, text);
        if (i == s->modbus_compare) cmp_item = cJSON_Duplicate(item, 1);
        cJSON_AddItemToArray(sig, cJSON_Duplicate(item, 1));
        if (m->var[0] && !cJSON_GetObjectItem(values, m->var))
            cJSON_AddItemToObject(values, m->var, item);
        else
            cJSON_Delete(item);
    }

    int fire = 0;
    if (!s->value_op[0]) {
        /* No threshold: fire on the first read, then on every change */
        char* now = cJSON_PrintUnformatted(sig);
        if (now && (!s->modbus_last_sig || strcmp(now, s->modbus_last_sig) != 0)) {
            free(s->modbus_last_sig);
            s->modbus_last_sig = now;
            fire = 1;
        } else {
            free(now);
        }
    } else if (!value_passes(cmp_num, s->value_op, s->value_threshold, s->value_threshold2)) {
        if (s->value_hysteresis) Actions_Stop_Active_Siren(s->rule_id);
        s->value_hysteresis = 0;
    } else if (!s->value_hysteresis) {
        s->value_hysteresis = 1; /* fire once; wait for the condition to clear */
        fire = 1;
    }
    cJSON_Delete(sig);

    if (fire) {
        const mb_field_t* cf = &s->modbus_map[s->modbus_compare].f;
        cJSON* tdata = cJSON_CreateObject();
        cJSON_AddStringToObject(tdata, "type",          "modbus_read");
        cJSON_AddItemToObject(tdata,    "value",         cmp_item ? cmp_item : cJSON_CreateNull());
        cmp_item = NULL;
        cJSON_AddNumberToObject(tdata,  "register",      cf->reg);
        cJSON_AddStringToObject(tdata, "register_type",  s->modbus_reg_type);
        cJSON_AddNumberToObject(tdata,  "slave_id",      s->modbus_slave_id);
        if (!s->modbus_bits) cJSON_AddStringToObject(tdata, "data_type", mb_type_name(cf->type));
        /* Map values as trigger.<var>; names that clash with the fields above
         * are only in trigger.values */
        cJSON* v;
        cJSON_ArrayForEach(v, values) {
            if (!cJSON_GetObjectItem(tdata, v->string))
                cJSON_AddItemToObject(tdata, v->string, cJSON_Duplicate(v, 1));
        }
        cJSON_AddItemToObject(tdata, "values", values);
        values = NULL;
        fire_fn(s->rule_id, s->trigger_index, tdata);
        cJSON_Delete(tdata);
    }
    cJSON_Delete(cmp_item);
    cJSON_Delete(values);
}

/* Last outcome per device and slave, for the modbus_error trigger. */
#define MB_DEV_MAX 64
typedef struct {
    char   device[160];
    int    slave_id;
    int    failing;
    int    fail_count;
    time_t used;
} MbDevState;
static MbDevState mb_dev[MB_DEV_MAX];

static MbDevState* mb_dev_state(const char* device, int slave_id) {
    MbDevState* free_slot = NULL;
    MbDevState* oldest = NULL;
    for (int i = 0; i < MB_DEV_MAX; i++) {
        MbDevState* d = &mb_dev[i];
        if (!d->device[0]) { if (!free_slot) free_slot = d; continue; }
        if (d->slave_id == slave_id && strcmp(d->device, device) == 0) return d;
        if (!d->failing && (!oldest || d->used < oldest->used)) oldest = d;
    }
    MbDevState* d = free_slot ? free_slot : oldest;
    if (!d) return NULL;
    memset(d, 0, sizeof(*d));
    snprintf(d->device, sizeof(d->device), "%s", device);
    d->slave_id = slave_id;
    return d;
}

static void fire_modbus_error(const mb_status_t* st, int recovered, int started,
                              int fail_count, const char* msg) {
    if (!fire_fn) return;
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->type != TRIG_MODBUS_ERROR) continue;
        if (s->mberr_device[0] && !strstr(st->device, s->mberr_device)) continue;
        if (s->mberr_slave && s->mberr_slave != st->slave_id) continue;
        if (!recovered && !started && !s->mberr_every) continue;
        cJSON* tdata = cJSON_CreateObject();
        cJSON_AddStringToObject(tdata, "type",       "modbus_error");
        cJSON_AddStringToObject(tdata, "state",      recovered ? "recovered" : "failing");
        cJSON_AddStringToObject(tdata, "device",     st->device);
        cJSON_AddNumberToObject(tdata, "slave_id",   st->slave_id);
        cJSON_AddNumberToObject(tdata, "register",   st->address);
        cJSON_AddNumberToObject(tdata, "function",   st->function);
        cJSON_AddStringToObject(tdata, "operation",  st->write ? "write" : "read");
        cJSON_AddStringToObject(tdata, "error",      recovered ? "" : mb_err_kind_name(st->err.kind));
        cJSON_AddNumberToObject(tdata, "exception_code",
                                !recovered && st->err.kind == MB_ERR_EXCEPTION ? st->err.exception : 0);
        cJSON_AddStringToObject(tdata, "exception_name",
                                !recovered && st->err.kind == MB_ERR_EXCEPTION ? mb_exception_name(st->err.exception) : "");
        cJSON_AddStringToObject(tdata, "message",    msg);
        cJSON_AddNumberToObject(tdata, "fail_count", fail_count);
        fire_fn(s->rule_id, s->trigger_index, tdata);
        cJSON_Delete(tdata);
    }
}

/* Main loop: outcome of every Modbus request, read or write. */
static void modbus_status(const mb_status_t* st) {
    MbDevState* d = mb_dev_state(st->device, st->slave_id);
    MbDevState scratch;
    if (!d) {
        memset(&scratch, 0, sizeof(scratch));
        d = &scratch;
    }
    d->used = time(NULL);
    if (!st->ok) {
        char msg[200];
        mb_err_describe(&st->err, msg, sizeof(msg));
        int started = !d->failing;
        d->failing = 1;
        d->fail_count++;
        char regs[32];
        if (st->count > 1)
            snprintf(regs, sizeof(regs), "registers %d-%d", st->address, st->address + st->count - 1);
        else
            snprintf(regs, sizeof(regs), "register %d", st->address);
        LOG_WARN("Modbus %s %s slave %d, function %d, %s: %s",
                 st->write ? "write to" : "read from", st->device, st->slave_id,
                 st->function, regs, msg);
        fire_modbus_error(st, 0, started, d->fail_count, msg);
    } else if (d->failing) {
        char msg[200];
        snprintf(msg, sizeof(msg), "recovered after %d failed request%s",
                 d->fail_count, d->fail_count == 1 ? "" : "s");
        EventLog_System("modbus", "info", "%s slave %d %s", st->device, st->slave_id, msg);
        fire_modbus_error(st, 1, 0, d->fail_count, msg);
        d->failing = 0;
        d->fail_count = 0;
    }
}

static double gps_speed_value(const gps_nmea_fix_t* fix, const char* unit) {
    if (strcmp(unit, "knots") == 0) return fix->speed_knots;
    if (strcmp(unit, "mph") == 0) return fix->speed_kmh / 1.609344;
    if (strcmp(unit, "mps") == 0) return fix->speed_kmh / 3.6;
    return fix->speed_kmh;
}

static cJSON* gps_trigger_data(const gps_nmea_fix_t* fix, const char* event) {
    cJSON* data = cJSON_CreateObject();
    cJSON_AddStringToObject(data, "type", "gps");
    if (event) cJSON_AddStringToObject(data, "event", event);
    cJSON_AddBoolToObject(data, "has_fix", fix->has_fix && fix->has_position);
    cJSON_AddNumberToObject(data, "latitude", fix->latitude);
    cJSON_AddNumberToObject(data, "longitude", fix->longitude);
    if (fix->has_speed) {
        cJSON_AddNumberToObject(data, "speed_knots", fix->speed_knots);
        cJSON_AddNumberToObject(data, "speed_kmh", fix->speed_kmh);
        cJSON_AddNumberToObject(data, "speed_mph", fix->speed_kmh / 1.609344);
        cJSON_AddNumberToObject(data, "speed_mps", fix->speed_kmh / 3.6);
    }
    if (fix->has_heading) cJSON_AddNumberToObject(data, "heading", fix->heading);
    if (fix->has_altitude) cJSON_AddNumberToObject(data, "altitude_m", fix->altitude_m);
    cJSON_AddNumberToObject(data, "satellites", fix->satellites);
    cJSON_AddNumberToObject(data, "fix_quality", fix->fix_quality);
    cJSON_AddStringToObject(data, "utc", fix->utc);
    cJSON_AddStringToObject(data, "date", fix->date);
    return data;
}

static double gps_distance_m(double lat1, double lon1, double lat2, double lon2) {
    const double radians = 0.017453292519943295;
    double dlat = (lat2 - lat1) * radians;
    double dlon = (lon2 - lon1) * radians;
    double a = sin(dlat / 2.0) * sin(dlat / 2.0) +
               cos(lat1 * radians) * cos(lat2 * radians) *
               sin(dlon / 2.0) * sin(dlon / 2.0);
    return 6371000.0 * 2.0 * atan2(sqrt(a), sqrt(1.0 - a));
}

static int gps_inside_geofence(const Subscription* s, const gps_nmea_fix_t* fix) {
    if (s->geofence_point_count >= 3) {
        int inside = 0;
        for (int i = 0, j = s->geofence_point_count - 1; i < s->geofence_point_count; j = i++) {
            double yi = s->geofence_points_lat[i], xi = s->geofence_points_lon[i];
            double yj = s->geofence_points_lat[j], xj = s->geofence_points_lon[j];
            int crosses = ((yi > fix->latitude) != (yj > fix->latitude)) &&
                (fix->longitude < (xj - xi) * (fix->latitude - yi) / (yj - yi) + xi);
            if (crosses) inside = !inside;
        }
        return inside;
    }
    return s->geofence_radius > 0.0 &&
           gps_distance_m(s->geofence_lat, s->geofence_lon,
                          fix->latitude, fix->longitude) <= s->geofence_radius;
}

static int gps_speed_passes(const Subscription* s, double value) {
    const double lower = s->gps_threshold;
    const double upper = s->gps_threshold2;
    const double hysteresis = s->gps_hysteresis;
    if (s->gps_active) {
        if (strcmp(s->gps_op, "gt") == 0 || strcmp(s->gps_op, "gte") == 0)
            return value >= lower - hysteresis;
        if (strcmp(s->gps_op, "lt") == 0 || strcmp(s->gps_op, "lte") == 0)
            return value <= lower + hysteresis;
        if (strcmp(s->gps_op, "between") == 0)
            return value >= lower - hysteresis && value <= upper + hysteresis;
    }
    return value_passes(value, s->gps_op, lower, upper);
}

void Triggers_On_GPS_Update(const gps_nmea_fix_t* fix) {
    if (!fix) return;
    time_t now = time(NULL);
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->type < TRIG_GPS_UPDATE || s->type > TRIG_GPS_FIX) continue;

        if (s->type == TRIG_GPS_UPDATE) {
            if (!fix->has_fix || !fix->has_position ||
                (s->gps_last_fire && now - s->gps_last_fire < s->gps_interval))
                continue;
            s->gps_last_fire = now;
            cJSON* data = gps_trigger_data(fix, "update");
            fire_fn(s->rule_id, s->trigger_index, data);
            cJSON_Delete(data);
        } else if (s->type == TRIG_GPS_SPEED) {
            if (!fix->has_fix || !fix->has_speed) {
                s->gps_active = 0;
                continue;
            }
            int active = gps_speed_passes(s, gps_speed_value(fix, s->gps_unit));
            if (active && !s->gps_active) {
                cJSON* data = gps_trigger_data(fix, "speed_threshold");
                cJSON_AddStringToObject(data, "unit", s->gps_unit);
                cJSON_AddNumberToObject(data, "value", gps_speed_value(fix, s->gps_unit));
                fire_fn(s->rule_id, s->trigger_index, data);
                cJSON_Delete(data);
            }
            s->gps_active = active;
        } else if (s->type == TRIG_GPS_GEOFENCE) {
            if (!fix->has_fix || !fix->has_position) {
                s->geofence_state = -1;
                continue;
            }
            int inside = gps_inside_geofence(s, fix);
            if (s->geofence_state >= 0 && s->geofence_state != inside) {
                const char* event = inside ? "enter" : "exit";
                if (strcmp(s->geofence_event, "both") == 0 ||
                    strcmp(s->geofence_event, event) == 0) {
                    cJSON* data = gps_trigger_data(fix, event);
                    cJSON_AddBoolToObject(data, "inside", inside);
                    fire_fn(s->rule_id, s->trigger_index, data);
                    cJSON_Delete(data);
                }
            }
            s->geofence_state = inside;
        } else {
            int next = (fix->has_fix && fix->has_position) ? 1 : 0;
            const char* event = next ? "acquired" : "lost";
            if (s->gps_fix_state >= 0 && s->gps_fix_state != next &&
                strcmp(s->gps_fix_event, event) == 0) {
                cJSON* data = gps_trigger_data(fix, event);
                fire_fn(s->rule_id, s->trigger_index, data);
                cJSON_Delete(data);
            }
            s->gps_fix_state = next;
        }
    }
}

void Triggers_Tick(void) {
    Scheduler_Tick();

    gps_snapshot_t gps;
    Gps_Get_Snapshot(&gps);
    if (gps.enabled && gps.fix.has_fix && gps.fix.has_position && !gps.fresh) {
        for (int i = 0; i < sub_count; i++) {
            Subscription* s = &subs[i];
            if (s->type == TRIG_GPS_SPEED)
                s->gps_active = 0;
            else if (s->type == TRIG_GPS_GEOFENCE)
                s->geofence_state = -1;
            if (s->type != TRIG_GPS_FIX || strcmp(s->gps_fix_event, "stale") != 0 ||
                s->gps_fix_state != 1)
                continue;
            s->gps_fix_state = 2;
            cJSON* data = gps_trigger_data(&gps.fix, "stale");
            fire_fn(s->rule_id, s->trigger_index, data);
            cJSON_Delete(data);
        }
    }

    /* IO input hold-duration triggers */
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->type != TRIG_IO_INPUT || !s->io_since || !s->io_hold_secs) continue;
        if ((time(NULL) - s->io_since) < (time_t)s->io_hold_secs) continue;
        s->io_since = 0; /* reset so it can re-arm on next edge */
        cJSON* tdata = cJSON_CreateObject();
        cJSON_AddStringToObject(tdata, "type", "io_input");
        if (s->cached_data) {
            cJSON* ci;
            cJSON_ArrayForEach(ci, s->cached_data) {
                if (ci->string && !cJSON_GetObjectItem(tdata, ci->string))
                    cJSON_AddItemToObject(tdata, ci->string, cJSON_Duplicate(ci, 1));
            }
        }
        fire_fn(s->rule_id, s->trigger_index, tdata);
        cJSON_Delete(tdata);
    }

    /* Counter threshold triggers */
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->type != TRIG_COUNTER_THRESHOLD || !s->counter_name[0]) continue;

        int passes = Counter_Compare(s->counter_name, s->counter_op, s->counter_threshold);
        if (passes && !s->counter_hysteresis) {
            s->counter_hysteresis = 1;
            cJSON* tdata = cJSON_CreateObject();
            cJSON_AddStringToObject(tdata, "type", "counter_threshold");
            cJSON_AddStringToObject(tdata, "counter_name", s->counter_name);
            cJSON_AddNumberToObject(tdata, "counter_value", Counter_Get(s->counter_name));
            fire_fn(s->rule_id, s->trigger_index, tdata);
            cJSON_Delete(tdata);
        } else if (!passes) {
            s->counter_hysteresis = 0; /* reset — allow re-firing */
        }
    }

    /* Modbus read poll triggers: the read runs on the Modbus worker thread,
     * the result comes back in modbus_read_done(). */
    time_t now_mb = time(NULL);
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->type != TRIG_MODBUS_READ || s->modbus_busy) continue;
        if (s->modbus_last_poll > 0 &&
            (now_mb - s->modbus_last_poll) < (time_t)s->modbus_poll_interval) continue;
        s->modbus_last_poll = now_mb;

        cJSON* cfg = cJSON_CreateObject();
        cJSON_AddStringToObject(cfg, "connection_type", s->modbus_connection_type);
        cJSON_AddStringToObject(cfg, "host",            s->modbus_host);
        cJSON_AddNumberToObject(cfg, "port",            s->modbus_port);
        cJSON_AddStringToObject(cfg, "device",          s->modbus_device);
        cJSON_AddNumberToObject(cfg, "baud",            s->modbus_baud);
        cJSON_AddStringToObject(cfg, "parity",          s->modbus_parity);
        s->modbus_busy = 1;
        modbus_submit_read(cfg, s->modbus_slave_id, s->modbus_reg_type, s->modbus_register,
                           s->modbus_count, s->modbus_spans, s->modbus_nspans,
                           s->modbus_serial, modbus_read_done);
    }
}

/*-----------------------------------------------------
 * Passive subscription helpers (for vapix_query actions)
 *-----------------------------------------------------*/

void Triggers_Subscribe_Passive(const char* rule_id, int action_idx, cJSON* action_cfg) {
    if (!rule_id || !action_cfg || sub_count >= MAX_SUBS) return;

    Subscription* s = &subs[sub_count];
    memset(s, 0, sizeof(Subscription));
    snprintf(s->rule_id, sizeof(s->rule_id), "%s", rule_id);
    s->type         = TRIG_VAPIX_EVENT;
    s->trigger_index = -1;
    s->filter_value  = -1;
    s->passive       = 1;

    cJSON* tf = cJSON_CreateObject();
    const char* tkeys[] = {"topic0","topic1","topic2","topic3",NULL};
    for (int k = 0; tkeys[k]; k++) {
        cJSON* t = cJSON_GetObjectItem(action_cfg, tkeys[k]);
        if (t) cJSON_AddItemToObject(tf, tkeys[k], cJSON_Duplicate(t, 1));
    }
    s->topic_filter = tf;

    char name[128];
    snprintf(name, sizeof(name), "passive_%s_%d", rule_id, action_idx);
    cJSON* decl = cJSON_CreateObject();
    cJSON_AddStringToObject(decl, "name", name);
    for (int k = 0; tkeys[k]; k++) {
        cJSON* t = cJSON_GetObjectItem(action_cfg, tkeys[k]);
        if (t) cJSON_AddItemToObject(decl, tkeys[k], cJSON_Duplicate(t, 1));
    }
    int sub_id = AxEvents_Subscribe(decl, NULL);
    cJSON_Delete(decl);
    s->acap_subscription_id = sub_id;
    if (!sub_id) LOG_WARN("passive subscribe failed for rule %s action %d", rule_id, action_idx);

    sub_count++;
}

cJSON* Triggers_Get_Cached(cJSON* topic_cfg) {
    if (!topic_cfg) return NULL;

    /* Build the expected path string from the requested config */
    char expected[200] = "";
    const char* keys[] = {"topic0","topic1","topic2","topic3",NULL};
    for (int i = 0; keys[i]; i++) {
        cJSON* t = cJSON_GetObjectItem(topic_cfg, keys[i]);
        if (!t || !t->child || !t->child->valuestring || !t->child->valuestring[0]) continue;
        if (expected[0]) strncat(expected, "/", sizeof(expected) - strlen(expected) - 1);
        strncat(expected, t->child->valuestring, sizeof(expected) - strlen(expected) - 1);
    }

    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (!s->passive || !s->cached_data || !s->topic_filter) continue;

        char sub_path[200] = "";
        for (int k = 0; keys[k]; k++) {
            cJSON* t = cJSON_GetObjectItem(s->topic_filter, keys[k]);
            if (!t || !t->child || !t->child->valuestring || !t->child->valuestring[0]) continue;
            if (sub_path[0]) strncat(sub_path, "/", sizeof(sub_path) - strlen(sub_path) - 1);
            strncat(sub_path, t->child->valuestring, sizeof(sub_path) - strlen(sub_path) - 1);
        }
        if (strcmp(expected, sub_path) == 0) return s->cached_data; /* borrowed ref */
    }
    return NULL;
}

int Triggers_Any_Active(const char* rule_id) {
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->passive || strcmp(s->rule_id, rule_id) != 0) continue;
        if (s->type == TRIG_VAPIX_EVENT) {
            /* Threshold trigger is active if it fired and hasn't been reset yet */
            if (s->value_op[0] && (s->value_hysteresis || s->value_since > 0)) return 1;
        } else if (s->type == TRIG_COUNTER_THRESHOLD) {
            if (s->counter_hysteresis) return 1;
        } else if (s->type == TRIG_GPS_SPEED) {
            if (s->gps_active) return 1;
        } else if (s->type == TRIG_GPS_GEOFENCE) {
            if (s->geofence_state == 1) return 1;
        } else if (s->type == TRIG_GPS_FIX) {
            if ((strcmp(s->gps_fix_event, "acquired") == 0 && s->gps_fix_state == 1) ||
                (strcmp(s->gps_fix_event, "lost") == 0 && s->gps_fix_state == 0) ||
                (strcmp(s->gps_fix_event, "stale") == 0 && s->gps_fix_state == 2))
                return 1;
        }
        /* All other trigger types are treated as momentary here. */
    }
    return 0;
}

int Triggers_All_Currently_Active(const char* rule_id, int fired_trigger_index) {
    int found = 0;
    for (int i = 0; i < sub_count; i++) {
        Subscription* s = &subs[i];
        if (s->passive || strcmp(s->rule_id, rule_id) != 0) continue;
        found = 1;

        int active = 0;

        /* The trigger that just fired is always considered active */
        if (fired_trigger_index >= 0 && s->trigger_index == fired_trigger_index) {
            active = 1;
        } else if (s->type == TRIG_IO_INPUT) {
            /* Port events carry "state", not "active" */
            if (!s->cached_data) return 0;
            if (s->io_edge == 3) {
                const char* st = cJSON_GetStringValue(cJSON_GetObjectItem(s->cached_data, "state"));
                active = st && strcmp(st, s->string_value) == 0;
            } else {
                cJSON* st = cJSON_GetObjectItem(s->cached_data, "state");
                if (st && cJSON_IsBool(st))
                    active = (s->io_edge == 1) ? !cJSON_IsTrue(st) : cJSON_IsTrue(st);
            }
        } else if (s->type == TRIG_VAPIX_EVENT) {
            if (!s->cached_data) return 0;
            if (s->filter_key[0] && s->filter_value >= 0) {
                cJSON* fv = cJSON_GetObjectItem(s->cached_data, s->filter_key);
                active = fv && (cJSON_IsTrue(fv) ? 1 : 0) == s->filter_value;
            } else if (s->value_key[0] && s->value_op[0]) {
                cJSON* vi = cJSON_GetObjectItem(s->cached_data, s->value_key);
                active = vi && cJSON_IsNumber(vi) &&
                         value_passes(vi->valuedouble, s->value_op,
                                      s->value_threshold, s->value_threshold2);
            } else {
                cJSON* av = cJSON_GetObjectItem(s->cached_data, "active");
                active = !av || cJSON_IsTrue(av);
            }
        } else if (s->type == TRIG_AOA_SCENARIO) {
            if (!s->cached_data) return 0;
            cJSON* av = cJSON_GetObjectItem(s->cached_data, "active");
            active = av && cJSON_IsTrue(av);
        } else if (s->type == TRIG_COUNTER_THRESHOLD) {
            active = Counter_Compare(s->counter_name, s->counter_op, s->counter_threshold);
        } else if (s->type == TRIG_GPS_SPEED) {
            active = s->gps_active;
        } else if (s->type == TRIG_GPS_GEOFENCE) {
            active = s->geofence_state == 1;
        } else if (s->type == TRIG_GPS_FIX) {
            active = (strcmp(s->gps_fix_event, "acquired") == 0 && s->gps_fix_state == 1) ||
                     (strcmp(s->gps_fix_event, "lost") == 0 && s->gps_fix_state == 0) ||
                     (strcmp(s->gps_fix_event, "stale") == 0 && s->gps_fix_state == 2);
        } else {
            /* Momentary triggers count only as the firing trigger. */
            active = 0;
        }

        if (!active) return 0;
    }
    return found;
}

cJSON* Triggers_Catalog(void) {
    cJSON* arr = cJSON_CreateArray();

    cJSON* t;
    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "vapix_event");
    cJSON_AddStringToObject(t, "label", "VAPIX Event");
    cJSON_AddStringToObject(t, "description", "Fires when a VAPIX event topic matches");
    cJSON_AddItemToArray(arr, t);

    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "http_webhook");
    cJSON_AddStringToObject(t, "label", "HTTP Webhook");
    cJSON_AddStringToObject(t, "description", "Fires on POST /local/acap_event_engine/fire?token=TOKEN");
    cJSON_AddItemToArray(arr, t);

    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "schedule");
    cJSON_AddStringToObject(t, "label", "Schedule");
    cJSON_AddStringToObject(t, "description", "Fires on a cron, interval, or daily-time schedule");
    cJSON_AddItemToArray(arr, t);

    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "io_input");
    cJSON_AddStringToObject(t, "label", "I/O Input");
    cJSON_AddStringToObject(t, "description", "Fires on digital input state change (rising, falling, both) or supervised fault state (cut, short)");
    cJSON_AddItemToArray(arr, t);

    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "counter_threshold");
    cJSON_AddStringToObject(t, "label", "Counter Threshold");
    cJSON_AddStringToObject(t, "description", "Fires when a counter crosses a threshold");
    cJSON_AddItemToArray(arr, t);

    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "rule_fired");
    cJSON_AddStringToObject(t, "label", "Rule Fired");
    cJSON_AddStringToObject(t, "description", "Fires when another rule executes (chaining)");
    cJSON_AddItemToArray(arr, t);

    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "mqtt_message");
    cJSON_AddStringToObject(t, "label", "MQTT Message");
    cJSON_AddStringToObject(t, "description", "Fires when a message arrives on a subscribed MQTT topic (supports + and # wildcards)");
    cJSON_AddItemToArray(arr, t);

    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "aoa_scenario");
    cJSON_AddStringToObject(t, "label", "Object Analytics");
    cJSON_AddStringToObject(t, "description", "Fires when an Axis Object Analytics scenario is triggered");
    cJSON_AddItemToArray(arr, t);

    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "manual");
    cJSON_AddStringToObject(t, "label", "Manual");
    cJSON_AddStringToObject(t, "description", "No automatic trigger — fires only via the Fire button or POST /fire API");
    cJSON_AddItemToArray(arr, t);

    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "modbus_read");
    cJSON_AddStringToObject(t, "label", "Modbus Read");
    cJSON_AddStringToObject(t, "description", "Polls Modbus registers (TCP or RTU/RS-485), decodes typed values into variables, and fires on a change or a threshold");
    cJSON_AddItemToArray(arr, t);

    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "modbus_error");
    cJSON_AddStringToObject(t, "label", "Modbus Error");
    cJSON_AddStringToObject(t, "description", "Fires when Modbus requests to a device start failing (timeout, exception, CRC) and when it recovers");
    cJSON_AddItemToArray(arr, t);

    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "sparkplug_command");
    cJSON_AddStringToObject(t, "label", "Sparkplug Command");
    cJSON_AddStringToObject(t, "description", "Fires when a Sparkplug host writes a metric via NCMD/DCMD");
    cJSON_AddItemToArray(arr, t);

    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "gps_update");
    cJSON_AddStringToObject(t, "label", "GPS Update");
    cJSON_AddStringToObject(t, "description", "Fires on a valid GPS fix at the configured interval");
    cJSON_AddItemToArray(arr, t);

    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "gps_speed");
    cJSON_AddStringToObject(t, "label", "GPS Speed");
    cJSON_AddStringToObject(t, "description", "Fires when GPS speed crosses a threshold");
    cJSON_AddItemToArray(arr, t);

    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "gps_geofence");
    cJSON_AddStringToObject(t, "label", "GPS Geofence");
    cJSON_AddStringToObject(t, "description", "Fires when the GPS position enters or leaves a circle or polygon");
    cJSON_AddItemToArray(arr, t);

    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "type", "gps_fix");
    cJSON_AddStringToObject(t, "label", "GPS Fix");
    cJSON_AddStringToObject(t, "description", "Fires when a GPS fix is acquired, lost, or becomes stale");
    cJSON_AddItemToArray(arr, t);

    return arr;
}
