/* Axis event service: subscribing to device events, and declaring and firing
 * this app's own events under tnsaxis:CameraApplicationPlatform/<app>/<id>. */
#include "axevents.h"

#include <axsdk/axevent.h>
#include <errno.h>
#include <gio/gio.h>
#include <glib.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

#include "files.h"
#include "engine/event_log.h"

#define LOG_WARN(fmt, args...) EventLog_Syslog(LOG_WARNING, "acap", fmt, ## args)

#define SUBSCRIBE_TOPIC_LEVELS 4
#define EVENT_TOPIC_LEVELS     6

/* AXIS OS 11.11 lacks it; a strong reference would stop the app loading. */
#pragma weak ax_event_handler_unsubscribe_and_notify

static gboolean shutting_down; /* main loop has ended: no more unsubscribing */

typedef enum { FIELD_STRING, FIELD_INT, FIELD_DOUBLE, FIELD_BOOL, FIELD_INVALID } FieldType;

typedef struct {
    char*     name;
    char*     type_name; /* as declared, for error messages */
    FieldType type;
} Field;

typedef struct {
    guint      id;
    gboolean   stateful;
    gboolean   state; /* last state sent */
    GPtrArray* fields; /* Field*, data fields in declaration order */
} Declared;

static AXEventHandler* handler = NULL;
static AxEvents_Callback on_event_callback = NULL;
static char app_topic[64] = "";
static char app_label[64] = "";

/* Guards declared and active: events are declared and fired from the HTTP
 * thread, action threads and the main loop. */
static GMutex lock;
static GHashTable* declared = NULL; /* event id -> Declared* */
static GHashTable* active = NULL;   /* subscription ids */
/* Unsubscribed ids whose removal hasn't completed. Events still arriving for
 * them are dropped. Main loop only. */
static GHashTable* retired = NULL;

/*-----------------------------------------------------
 * Field types
 *-----------------------------------------------------*/

static FieldType field_type(const char* name) {
    static const struct { const char* name; FieldType type; } types[] = {
        {"string", FIELD_STRING}, {"int", FIELD_INT}, {"double", FIELD_DOUBLE}, {"bool", FIELD_BOOL},
    };
    for (size_t i = 0; name && i < G_N_ELEMENTS(types); i++)
        if (g_ascii_strcasecmp(name, types[i].name) == 0) return types[i].type;
    return FIELD_INVALID;
}

static AXEventValueType value_type(FieldType type) {
    switch (type) {
    case FIELD_INT:    return AX_VALUE_TYPE_INT;
    case FIELD_DOUBLE: return AX_VALUE_TYPE_DOUBLE;
    case FIELD_BOOL:   return AX_VALUE_TYPE_BOOL;
    default:           return AX_VALUE_TYPE_STRING;
    }
}

typedef union {
    gint        i;
    gdouble     d;
    gboolean    b;
    const char* s;
} Value;

static gconstpointer value_pointer(FieldType type, const Value* v) {
    switch (type) {
    case FIELD_INT:    return &v->i;
    case FIELD_DOUBLE: return &v->d;
    case FIELD_BOOL:   return &v->b;
    default:           return v->s;
    }
}

static gboolean word_in(const char* text, const char* const* words) {
    for (; *words; words++)
        if (g_ascii_strcasecmp(text, *words) == 0) return TRUE;
    return FALSE;
}

/* text as the field's type; surrounding whitespace is ignored and an empty
 * value is the type's zero. */
static gboolean convert(FieldType type, const char* text, Value* out) {
    if (type == FIELD_STRING) {
        out->s = text;
        return TRUE;
    }
    gchar* t = g_strstrip(g_strdup(text));
    gboolean ok = TRUE;
    char* end = NULL;

    if (type == FIELD_INT) {
        out->i = 0;
        if (*t) {
            errno = 0;
            gint64 n = g_ascii_strtoll(t, &end, 10);
            if (*end) {
                /* A whole number may be written as a decimal, e.g. "42.0". */
                gdouble d = g_ascii_strtod(t, &end);
                ok = !*end && d >= INT_MIN && d <= INT_MAX && d == (gdouble)(gint64)d;
                n = ok ? (gint64)d : 0;
            }
            ok = ok && errno != ERANGE && n >= INT_MIN && n <= INT_MAX;
            out->i = (gint)n;
        }
    } else if (type == FIELD_DOUBLE) {
        out->d = *t ? g_ascii_strtod(t, &end) : 0;
        ok = !*t || !*end;
    } else if (type == FIELD_BOOL) {
        static const char* const yes[] = {"true", "1", "yes", "on", NULL};
        static const char* const no[] = {"false", "0", "no", "off", NULL};
        out->b = word_in(t, yes);
        ok = !*t || out->b || word_in(t, no);
    } else {
        ok = FALSE;
    }
    g_free(t);
    return ok;
}

/*-----------------------------------------------------
 * Receiving events
 *-----------------------------------------------------*/

/* The SDK can look up a key but not list them, and rules may use any key, so
 * the names are read from the set's key table: the set's first member is a
 * GHashTable keyed by {namespace, key}. Values go through the public API. */
typedef struct {
    GHashTable* table;
} KeyValueSetLayout;

typedef struct {
    gchar* name_space;
    gchar* key;
} KeyLayout;

/* As "<ns:name>body</ns:name>". Child elements are left out: the SDK doesn't
 * document who owns the children it returns. */
static void append_element(GString* out, AXEventElementItem* item) {
    gchar* name = NULL;
    gchar* ns = NULL;
    gchar* body = NULL;
    ax_event_element_item_get_name(item, &name, NULL);
    ax_event_element_item_get_name_space(item, &ns, NULL);
    ax_event_element_item_get_body(item, &body, NULL);
    gchar* tag = ns && *ns ? g_strdup_printf("%s:%s", ns, name ? name : "") : g_strdup(name ? name : "");
    g_string_append_printf(out, "<%s>%s</%s>", tag, body ? body : "", tag);
    g_free(tag);
    g_free(body);
    g_free(ns);
    g_free(name);
}

static void add_value(cJSON* object, const AXEventKeyValueSet* set, const char* key, const char* ns) {
    AXEventValueType type;
    if (!ax_event_key_value_set_get_value_type(set, key, ns, &type, NULL)) return;
    switch (type) {
    case AX_VALUE_TYPE_INT: {
        gint v;
        if (ax_event_key_value_set_get_integer(set, key, ns, &v, NULL)) cJSON_AddNumberToObject(object, key, v);
        break;
    }
    case AX_VALUE_TYPE_BOOL: {
        gboolean v;
        if (ax_event_key_value_set_get_boolean(set, key, ns, &v, NULL)) cJSON_AddBoolToObject(object, key, v);
        break;
    }
    case AX_VALUE_TYPE_DOUBLE: {
        gdouble v;
        if (ax_event_key_value_set_get_double(set, key, ns, &v, NULL)) cJSON_AddNumberToObject(object, key, v);
        break;
    }
    case AX_VALUE_TYPE_STRING: {
        gchar* v = NULL;
        if (ax_event_key_value_set_get_string(set, key, ns, &v, NULL) && v) cJSON_AddStringToObject(object, key, v);
        g_free(v);
        break;
    }
    case AX_VALUE_TYPE_ELEMENT: {
        AXEventElementItem* v = NULL;
        if (ax_event_key_value_set_get_element(set, key, ns, &v, NULL) && v) {
            GString* xml = g_string_new(NULL);
            append_element(xml, v);
            cJSON_AddStringToObject(object, key, xml->str);
            g_string_free(xml, TRUE);
            ax_event_element_item_free(v);
        }
        break;
    }
    default:
        cJSON_AddNullToObject(object, key);
    }
}

/* {"event": "<topic0>/<topic1>/...", <key>: <value>, ...} with topic0
 * CameraApplicationPlatform shortened to "acap". */
static cJSON* event_to_json(AXEvent* event) {
    const AXEventKeyValueSet* set = ax_event_get_key_value_set(event);
    cJSON* object = cJSON_CreateObject();
    gchar* topics[EVENT_TOPIC_LEVELS] = {NULL};

    GHashTableIter iter;
    gpointer key_entry;
    g_hash_table_iter_init(&iter, ((const KeyValueSetLayout*)set)->table);
    while (g_hash_table_iter_next(&iter, &key_entry, NULL)) {
        const KeyLayout* k = key_entry;
        if (!k->key) continue;
        int level = -1;
        if (g_str_has_prefix(k->key, "topic") && k->key[5] >= '0' && k->key[5] < '0' + EVENT_TOPIC_LEVELS &&
            k->key[6] == '\0')
            level = k->key[5] - '0';
        if (level < 0) {
            add_value(object, set, k->key, k->name_space);
        } else if (!topics[level]) {
            ax_event_key_value_set_get_string(set, k->key, k->name_space, &topics[level], NULL);
        }
    }

    GString* path = g_string_new(NULL);
    for (int i = 0; i < EVENT_TOPIC_LEVELS; i++) {
        if (!topics[i] || !*topics[i]) continue;
        if (path->len) g_string_append_c(path, '/');
        g_string_append(path, i == 0 && strcmp(topics[i], "CameraApplicationPlatform") == 0 ? "acap" : topics[i]);
    }
    cJSON_AddStringToObject(object, "event", path->str);
    g_string_free(path, TRUE);
    for (int i = 0; i < EVENT_TOPIC_LEVELS; i++) g_free(topics[i]);
    return object;
}

static gboolean is_retired(guint subscription) {
    return retired && g_hash_table_contains(retired, GUINT_TO_POINTER(subscription));
}

static void on_event(guint subscription, AXEvent* event, gpointer user_data) {
    if (!is_retired(subscription) && on_event_callback) {
        cJSON* json = event_to_json(event);
        if (user_data) cJSON_AddItemReferenceToObject(json, "source", (cJSON*)user_data);
        on_event_callback(json, subscription, user_data);
        cJSON_Delete(json);
    }
    ax_event_free(event);
}

void AxEvents_Set_Callback(AxEvents_Callback callback) {
    on_event_callback = callback;
}

int AxEvents_Subscribe(cJSON* declaration, void* user_data) {
    const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(declaration, "name"));
    if (!handler) {
        LOG_WARN("Event subscription %s: event service not available", name ? name : "");
        return 0;
    }
    if (!name || !*name || !cJSON_GetObjectItem(declaration, "topic0")) {
        LOG_WARN("Event subscription %s: needs a name and topic0", name ? name : "");
        return 0;
    }

    AXEventKeyValueSet* filter = ax_event_key_value_set_new();
    gboolean ok = TRUE;
    for (int level = 0; ok && level < SUBSCRIBE_TOPIC_LEVELS; level++) {
        char key[8];
        snprintf(key, sizeof(key), "topic%d", level);
        cJSON* topic = cJSON_GetObjectItem(declaration, key);
        if (!topic) continue;
        /* {"<namespace>": "<name>"} */
        cJSON* entry = topic->child;
        ok = entry && cJSON_IsString(entry) &&
             ax_event_key_value_set_add_key_value(filter, key, entry->string, entry->valuestring,
                                                  AX_VALUE_TYPE_STRING, NULL);
        if (!ok) LOG_WARN("Event subscription %s: invalid %s", name, key);
    }

    guint id = 0;
    if (ok && !ax_event_handler_subscribe(handler, filter, &id, on_event, user_data, NULL)) {
        LOG_WARN("Event subscription %s failed", name);
        ok = FALSE;
    }
    ax_event_key_value_set_free(filter);
    if (!ok) return 0;

    g_mutex_lock(&lock);
    g_hash_table_add(active, GUINT_TO_POINTER(id));
    g_mutex_unlock(&lock);
    return (int)id;
}

static void unsubscribed(guint subscription, gpointer user_data, GError* error) {
    (void)user_data;
    if (error) {
        /* Stays retired: the subscription may still deliver events. */
        LOG_WARN("Unsubscribing from event subscription %u failed: %s", subscription, error->message);
        g_error_free(error);
    } else if (retired) {
        g_hash_table_remove(retired, GUINT_TO_POINTER(subscription));
    }
}

static void legacy_unsubscribe(GTask* task, gpointer source, gpointer data, GCancellable* cancellable) {
    (void)source;
    (void)cancellable;
    GError* error = NULL;
    /* AxEvents_Cleanup() may have dropped the handler since this was queued. */
    g_mutex_lock(&lock);
    AXEventHandler* h = handler;
    g_mutex_unlock(&lock);
    if (!h) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CLOSED, "event service stopped");
        return;
    }
    if (ax_event_handler_unsubscribe(h, GPOINTER_TO_UINT(data), &error))
        g_task_return_boolean(task, TRUE);
    else if (error)
        g_task_return_error(task, error);
    else
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "unsubscribe failed");
}

static void legacy_unsubscribed(GObject* source, GAsyncResult* result, gpointer user_data) {
    (void)source;
    (void)user_data;
    GError* error = NULL;
    g_task_propagate_boolean(G_TASK(result), &error);
    unsubscribed(GPOINTER_TO_UINT(g_task_get_task_data(G_TASK(result))), NULL, error);
}

/* Main loop only. The blocking ax_event_handler_unsubscribe() of AXIS OS
 * 11.11 needs the main loop to complete, so it runs on a worker there. */
static void stop_subscription(guint subscription) {
    /* Subscriptions end with the app. Unsubscribing after the main loop has
     * stopped cannot complete on AXIS OS 11.11 and used to crash the worker. */
    if (shutting_down) return;
    if (!retired) retired = g_hash_table_new(g_direct_hash, g_direct_equal);
    g_hash_table_add(retired, GUINT_TO_POINTER(subscription));

    if (ax_event_handler_unsubscribe_and_notify) {
        GError* error = NULL;
        if (!ax_event_handler_unsubscribe_and_notify(handler, subscription, unsubscribed, NULL, &error))
            unsubscribed(subscription, NULL,
                         error ? error : g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED, "unknown error"));
        return;
    }
    GTask* task = g_task_new(NULL, NULL, legacy_unsubscribed, NULL);
    g_task_set_task_data(task, GUINT_TO_POINTER(subscription), NULL);
    g_task_run_in_thread(task, legacy_unsubscribe);
    g_object_unref(task);
}

int AxEvents_Unsubscribe(int id) {
    if (!handler || !active) return 0;
    GList* stopping = NULL;
    g_mutex_lock(&lock);
    if (id == 0) {
        stopping = g_hash_table_get_keys(active);
        g_hash_table_steal_all(active);
    } else if (g_hash_table_remove(active, GINT_TO_POINTER(id))) {
        stopping = g_list_prepend(NULL, GINT_TO_POINTER(id));
    }
    g_mutex_unlock(&lock);

    for (GList* l = stopping; l; l = l->next) stop_subscription(GPOINTER_TO_UINT(l->data));
    g_list_free(stopping);
    return 1;
}

/*-----------------------------------------------------
 * This app's events
 *-----------------------------------------------------*/

static void field_free(gpointer data) {
    Field* f = data;
    g_free(f->name);
    g_free(f->type_name);
    g_free(f);
}

static void declared_free(gpointer data) {
    Declared* d = data;
    g_ptr_array_free(d->fields, TRUE);
    g_free(d);
}

/* A field is {"name": "count", "type": "int"} or the older {"count": "int"}. */
static Field* field_from_json(cJSON* item) {
    const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(item, "name"));
    const char* type = cJSON_GetStringValue(cJSON_GetObjectItem(item, "type"));
    if (!name || !type) {
        cJSON* only = cJSON_IsObject(item) ? item->child : NULL;
        if (!only || !only->string || !cJSON_IsString(only)) return NULL;
        name = only->string;
        type = only->valuestring;
    }
    Field* f = g_new0(Field, 1);
    f->name = g_strdup(name);
    f->type_name = g_strdup(type);
    f->type = field_type(type);
    return f;
}

/* Adds the fields in list as source or data keys with zero values; returns
 * the data fields. */
static GPtrArray* add_fields(AXEventKeyValueSet* set, const char* id, cJSON* list, gboolean data) {
    GPtrArray* fields = g_ptr_array_new_with_free_func(field_free);
    cJSON* item;
    cJSON_ArrayForEach(item, list) {
        Field* f = field_from_json(item);
        if (!f) continue;
        Value zero;
        if (f->type == FIELD_INVALID || !convert(f->type, "", &zero) ||
            !ax_event_key_value_set_add_key_value(set, f->name, NULL, value_pointer(f->type, &zero),
                                                  value_type(f->type), NULL)) {
            LOG_WARN("Event %s: %s field %s has an unknown type '%s'", id, data ? "data" : "source", f->name,
                     f->type_name);
            field_free(f);
            continue;
        }
        if (data)
            ax_event_key_value_set_mark_as_data(set, f->name, NULL, NULL);
        else
            ax_event_key_value_set_mark_as_source(set, f->name, NULL, NULL);
        g_ptr_array_add(fields, f);
    }
    return fields;
}

int AxEvents_Declare(cJSON* event) {
    const char* id = cJSON_GetStringValue(cJSON_GetObjectItem(event, "id"));
    const char* label = cJSON_GetStringValue(cJSON_GetObjectItem(event, "name"));
    if (!handler || !id || !*id) {
        LOG_WARN("Event declaration %s: %s", id ? id : "", handler ? "no id" : "event service not available");
        return 0;
    }
    gboolean stateful = cJSON_IsTrue(cJSON_GetObjectItem(event, "state"));

    AXEventKeyValueSet* set = ax_event_key_value_set_new();
    ax_event_key_value_set_add_key_value(set, "topic0", "tnsaxis", "CameraApplicationPlatform",
                                         AX_VALUE_TYPE_STRING, NULL);
    ax_event_key_value_set_add_key_value(set, "topic1", "tnsaxis", app_topic, AX_VALUE_TYPE_STRING, NULL);
    ax_event_key_value_set_add_nice_names(set, "topic1", "tnsaxis", app_topic, app_label, NULL);
    ax_event_key_value_set_add_key_value(set, "topic2", "tnsaxis", id, AX_VALUE_TYPE_STRING, NULL);
    if (label) ax_event_key_value_set_add_nice_names(set, "topic2", "tnsaxis", id, label, NULL);
    /* Hidden from the device's own event rule editor. */
    if (cJSON_IsFalse(cJSON_GetObjectItem(event, "show")))
        ax_event_key_value_set_mark_as_user_defined(set, id, "tnsaxis", "isApplicationData", NULL);

    GPtrArray* sources = add_fields(set, id, cJSON_GetObjectItem(event, "source"), FALSE);
    g_ptr_array_free(sources, TRUE);
    GPtrArray* fields = add_fields(set, id, cJSON_GetObjectItem(event, "data"), TRUE);

    gint zero = 0;
    if (fields->len == 0)
        ax_event_key_value_set_add_key_value(set, "value", NULL, &zero, AX_VALUE_TYPE_INT, NULL);
    if (stateful) {
        ax_event_key_value_set_add_key_value(set, "state", NULL, &zero, AX_VALUE_TYPE_BOOL, NULL);
        ax_event_key_value_set_mark_as_data(set, "state", NULL, NULL);
    }

    guint declaration = 0;
    gboolean ok = ax_event_handler_declare(handler, set, !stateful, &declaration, NULL, NULL, NULL);
    ax_event_key_value_set_free(set);
    if (!ok) {
        LOG_WARN("Unable to register event %s", id);
        g_ptr_array_free(fields, TRUE);
        return 0;
    }

    Declared* d = g_new0(Declared, 1);
    d->id = declaration;
    d->stateful = stateful;
    d->fields = fields;
    g_mutex_lock(&lock);
    g_hash_table_replace(declared, g_strdup(id), d);
    g_mutex_unlock(&lock);
    return (int)declaration;
}

int AxEvents_Undeclare(const char* id) {
    if (!handler || !id) return 0;
    Declared* d = NULL;
    g_mutex_lock(&lock);
    gpointer key = NULL;
    if (g_hash_table_steal_extended(declared, id, &key, (gpointer*)&d)) g_free(key);
    g_mutex_unlock(&lock);
    if (!d) {
        LOG_WARN("Error removing event %s. Event not found", id);
        return 0;
    }
    /* Outside the lock: it can block for seconds. */
    ax_event_handler_undeclare(handler, d->id, NULL);
    declared_free(d);
    return 1;
}

/* Caller holds lock. Takes values. */
static gboolean send(const Declared* d, AXEventKeyValueSet* values, GError** error) {
    if (!handler) {
        ax_event_key_value_set_free(values);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CLOSED, "event service closed");
        return FALSE;
    }
    AXEvent* event = ax_event_new2(values, NULL);
    ax_event_key_value_set_free(values);
    gboolean sent = ax_event_handler_send_event(handler, d->id, event, error);
    ax_event_free(event);
    return sent;
}

/* Caller holds lock. */
static Declared* lookup(const char* id) {
    Declared* d = id && declared ? g_hash_table_lookup(declared, id) : NULL;
    if (!d) LOG_WARN("Event %s not found", id ? id : "");
    return d;
}

static int finish_send(const char* id, gboolean sent, GError* error) {
    if (!sent) {
        LOG_WARN("Could not send event %s: %s", id, error ? error->message : "unknown error");
        g_clear_error(&error);
    }
    return sent;
}

int AxEvents_Fire(const char* id) {
    GError* error = NULL;
    g_mutex_lock(&lock);
    Declared* d = lookup(id);
    gboolean sent = FALSE;
    if (d) {
        AXEventKeyValueSet* values = ax_event_key_value_set_new();
        gint one = 1;
        ax_event_key_value_set_add_key_value(values, "value", NULL, &one, AX_VALUE_TYPE_INT, NULL);
        sent = send(d, values, &error);
    }
    g_mutex_unlock(&lock);
    return d ? finish_send(id, sent, error) : 0;
}

int AxEvents_Fire_State(const char* id, int state) {
    GError* error = NULL;
    gboolean on = state ? TRUE : FALSE;
    g_mutex_lock(&lock);
    Declared* d = declared && id ? g_hash_table_lookup(declared, id) : NULL;
    if (d && d->state == on) {
        g_mutex_unlock(&lock);
        return 1;
    }
    /* Turning off an event that was never declared is not worth a warning. */
    if (!d && !on) {
        g_mutex_unlock(&lock);
        return 1;
    }
    if (!d) d = lookup(id);
    gboolean sent = FALSE;
    if (d) {
        AXEventKeyValueSet* values = ax_event_key_value_set_new();
        ax_event_key_value_set_add_key_value(values, "state", NULL, &on, AX_VALUE_TYPE_BOOL, NULL);
        sent = send(d, values, &error);
        if (sent) d->state = on;
    }
    g_mutex_unlock(&lock);
    return d ? finish_send(id, sent, error) : 0;
}

int AxEvents_Fire_JSON(const char* id, cJSON* data) {
    if (!data) return 0;
    AXEventKeyValueSet* values = ax_event_key_value_set_new();
    cJSON* item;
    cJSON_ArrayForEach(item, data) {
        gboolean added = FALSE;
        if (cJSON_IsBool(item)) {
            gboolean b = cJSON_IsTrue(item);
            added = ax_event_key_value_set_add_key_value(values, item->string, NULL, &b, AX_VALUE_TYPE_BOOL, NULL);
        } else if (cJSON_IsNumber(item)) {
            gdouble n = item->valuedouble;
            added = ax_event_key_value_set_add_key_value(values, item->string, NULL, &n, AX_VALUE_TYPE_DOUBLE, NULL);
        } else if (cJSON_IsString(item)) {
            added = ax_event_key_value_set_add_key_value(values, item->string, NULL, item->valuestring,
                                                         AX_VALUE_TYPE_STRING, NULL);
        }
        if (!added) LOG_WARN("Event %s: could not add %s", id ? id : "", item->string ? item->string : "");
    }

    GError* error = NULL;
    g_mutex_lock(&lock);
    Declared* d = lookup(id);
    gboolean sent = d ? send(d, values, &error) : FALSE;
    g_mutex_unlock(&lock);
    if (!d) ax_event_key_value_set_free(values);
    return d ? finish_send(id, sent, error) : 0;
}

int AxEvents_Data_Field_Count(const char* id) {
    g_mutex_lock(&lock);
    Declared* d = declared && id ? g_hash_table_lookup(declared, id) : NULL;
    int count = d ? (int)d->fields->len : 0;
    g_mutex_unlock(&lock);
    return count;
}

int AxEvents_Fire_Values(const char* id, cJSON* values, int state, char* err, size_t err_size) {
    char unused[1];
    if (!err || !err_size) {
        err = unused;
        err_size = sizeof(unused);
    }
    err[0] = '\0';

    g_mutex_lock(&lock);
    Declared* d = declared && id ? g_hash_table_lookup(declared, id) : NULL;
    if (!d) {
        g_mutex_unlock(&lock);
        snprintf(err, err_size, "event '%s' is not declared", id ? id : "");
        return 0;
    }

    AXEventKeyValueSet* set = ax_event_key_value_set_new();
    for (guint i = 0; i < d->fields->len; i++) {
        const Field* f = g_ptr_array_index(d->fields, i);
        const char* text = cJSON_GetStringValue(cJSON_GetObjectItem(values, f->name));
        Value v;
        if (!convert(f->type, text ? text : "", &v)) {
            snprintf(err, err_size, "'%s' is not a valid %s for field %s", text ? text : "", f->type_name, f->name);
        } else if (!ax_event_key_value_set_add_key_value(set, f->name, NULL, value_pointer(f->type, &v),
                                                         value_type(f->type), NULL)) {
            snprintf(err, err_size, "could not set field %s", f->name);
        } else {
            continue;
        }
        g_mutex_unlock(&lock);
        ax_event_key_value_set_free(set);
        return 0;
    }
    gboolean on = state < 0 ? d->state : state != 0;
    if (d->stateful)
        ax_event_key_value_set_add_key_value(set, "state", NULL, &on, AX_VALUE_TYPE_BOOL, NULL);

    GError* error = NULL;
    gboolean sent = send(d, set, &error);
    if (sent && d->stateful) d->state = on;
    g_mutex_unlock(&lock);
    if (!sent) {
        snprintf(err, err_size, "could not send event %s: %s", id, error ? error->message : "unknown error");
        g_clear_error(&error);
    }
    return sent;
}

/*-----------------------------------------------------
 * Setup
 *-----------------------------------------------------*/

int AxEvents_Init(const char* app_name, const char* friendly_name) {
    snprintf(app_topic, sizeof(app_topic), "%s", app_name ? app_name : "");
    snprintf(app_label, sizeof(app_label), "%s", friendly_name && *friendly_name ? friendly_name : app_topic);
    declared = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, declared_free);
    active = g_hash_table_new(g_direct_hash, g_direct_equal);

    handler = ax_event_handler_new();
    if (!handler) {
        LOG_WARN("Could not connect to the event service");
        return 0;
    }
    cJSON* events = Files_Read("settings/events.json");
    if (!events) LOG_WARN("Cannot load event list");
    cJSON* event;
    cJSON_ArrayForEach(event, events) AxEvents_Declare(event);
    cJSON_Delete(events);
    return 1;
}

void AxEvents_Stopping(void) {
    shutting_down = TRUE;
}

/* Not ax_event_handler_free(): with the main loop stopped it never returns,
 * so systemd would kill the app at its stop timeout. The process is exiting;
 * the event service drops the declarations and subscriptions. */
void AxEvents_Cleanup(void) {
    g_mutex_lock(&lock);
    handler = NULL;
    g_mutex_unlock(&lock);
}
