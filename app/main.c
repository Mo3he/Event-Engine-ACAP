#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <syslog.h>
#include <time.h>
#include <glib.h>
#include <glib-unix.h>
#include <curl/curl.h>

#include "http.h"
#include "files.h"
#include "device.h"
#include "vapix.h"
#include "axevents.h"
#include "settings.h"
#include "cJSON.h"
#include "engine/rule_engine.h"
#include "engine/runner.h"
#include "engine/event_log.h"
#include "engine/variables.h"
#include "engine/triggers.h"
#include "engine/actions.h"
#include "engine/conditions.h"
#include "engine/mqtt_client.h"
#include "engine/sparkplug.h"
#include "engine/alert_stream.h"
#include "engine/certs.h"
#include "engine/modbus_codec.h"
#include "engine/gps.h"
#include "engine/rule_secrets.h"

#define APP_PACKAGE "acap_event_engine"
/* manifest.json's reverseProxy entries point here. */
#define HTTP_PORT   2218

#define LOG(fmt, args...)      { syslog(LOG_INFO,    fmt, ## args); printf(fmt "\n", ## args); }
#define LOG_WARN(fmt, args...) { EventLog_Syslog(LOG_WARNING, "", fmt, ## args); printf("WARN: " fmt "\n", ## args); }

static GMainLoop* main_loop = NULL;

static int string_in_list(const char* value, const char* const* list) {
    if (!value) return 0;
    for (int i = 0; list[i]; i++) {
        if (strcmp(value, list[i]) == 0) return 1;
    }
    return 0;
}

static int validate_rule_steps(const char* label, cJSON* arr,
                               const char* const* allowed_types,
                               int required, char* error, size_t error_size) {
    if (!arr) {
        if (required) snprintf(error, error_size, "Missing '%s' array", label);
        return required ? 0 : 1;
    }
    if (!cJSON_IsArray(arr)) {
        snprintf(error, error_size, "'%s' must be an array", label);
        return 0;
    }
    int count = cJSON_GetArraySize(arr);
    if (required && count <= 0) {
        snprintf(error, error_size, "'%s' must not be empty", label);
        return 0;
    }
    cJSON* item;
    int idx = 0;
    cJSON_ArrayForEach(item, arr) {
        if (!cJSON_IsObject(item)) {
            snprintf(error, error_size, "%s %d must be an object", label, idx + 1);
            return 0;
        }
        const char* type = cJSON_GetStringValue(cJSON_GetObjectItem(item, "type"));
        if (!type || !type[0]) {
            snprintf(error, error_size, "%s %d is missing 'type'", label, idx + 1);
            return 0;
        }
        if (!string_in_list(type, allowed_types)) {
            snprintf(error, error_size, "%s %d has unknown type '%s'", label, idx + 1, type);
            return 0;
        }
        idx++;
    }
    return 1;
}

static int validate_rule_json(cJSON* rule_json, char* error, size_t error_size) {
    static const char* const trigger_types[] = {
        "vapix_event", "schedule", "mqtt_message", "http_webhook", "io_input",
        "counter_threshold", "rule_fired", "aoa_scenario", "manual", "modbus_read",
        "modbus_error", "sparkplug_command", "gps_update", "gps_speed",
        "gps_geofence", "gps_fix", NULL
    };
    static const char* const condition_types[] = {
        "time_window", "io_state", "counter", "variable_compare", "http_check",
        "aoa_occupancy", "day_night", "vapix_event_state", "trigger_data", NULL
    };
    static const char* const action_types[] = {
        "http_request", "mqtt_publish", "slack_webhook", "teams_webhook", "telegram",
        "email", "snapshot_upload", "ftp_upload", "send_syslog", "recording",
        "overlay_text", "overlay_image", "ptz_preset", "guard_tour", "ir_cut_filter", "privacy_mask",
        "wiper", "light_control", "audio_clip", "siren_light", "io_output", "io_flash", "digest",
        "delay", "set_variable", "increment_counter", "run_rule", "set_rule_enabled",
        "fire_vapix_event", "vapix_query", "set_device_param", "acap_control",
        "influxdb_write", "aoa_get_counts", "speaker_display",
        "paging_console_execute", "paging_console_button",
        "modbus_write", "sparkplug_publish",
        NULL
    };
    static const char* const trigger_logic_values[] = {"OR", "AND", "AND_ACTIVE", NULL};
    static const char* const condition_logic_values[] = {"AND", "OR", NULL};
    static const char* const max_exec_period_values[] = {"", "minute", "hour", "day", NULL};

    if (!rule_json || !cJSON_IsObject(rule_json)) {
        snprintf(error, error_size, "Rule payload must be a JSON object");
        return 0;
    }

    const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(rule_json, "name"));
    if (!name || !name[0]) {
        snprintf(error, error_size, "Rule name is required");
        return 0;
    }
    if (strlen(name) > 100) {
        snprintf(error, error_size, "Rule name must be 100 characters or fewer");
        return 0;
    }

    cJSON* enabled = cJSON_GetObjectItem(rule_json, "enabled");
    if (enabled && !cJSON_IsBool(enabled)) {
        snprintf(error, error_size, "'enabled' must be a boolean");
        return 0;
    }

    const char* trigger_logic = cJSON_GetStringValue(cJSON_GetObjectItem(rule_json, "trigger_logic"));
    if (trigger_logic && !string_in_list(trigger_logic, trigger_logic_values)) {
        snprintf(error, error_size, "'trigger_logic' must be OR, AND, or AND_ACTIVE");
        return 0;
    }

    const char* condition_logic = cJSON_GetStringValue(cJSON_GetObjectItem(rule_json, "condition_logic"));
    if (condition_logic && !string_in_list(condition_logic, condition_logic_values)) {
        snprintf(error, error_size, "'condition_logic' must be AND or OR");
        return 0;
    }

    cJSON* cooldown = cJSON_GetObjectItem(rule_json, "cooldown");
    if (cooldown && (!cJSON_IsNumber(cooldown) || cooldown->valuedouble < 0)) {
        snprintf(error, error_size, "'cooldown' must be a non-negative number");
        return 0;
    }

    cJSON* trigger_window = cJSON_GetObjectItem(rule_json, "trigger_window");
    if (trigger_window && (!cJSON_IsNumber(trigger_window) || trigger_window->valuedouble < 0)) {
        snprintf(error, error_size, "'trigger_window' must be a non-negative number (seconds)");
        return 0;
    }

    cJSON* max_executions = cJSON_GetObjectItem(rule_json, "max_executions");
    if (max_executions && (!cJSON_IsNumber(max_executions) || max_executions->valuedouble < 0)) {
        snprintf(error, error_size, "'max_executions' must be a non-negative number");
        return 0;
    }

    const char* max_exec_period = cJSON_GetStringValue(cJSON_GetObjectItem(rule_json, "max_exec_period"));
    if (max_exec_period && !string_in_list(max_exec_period, max_exec_period_values)) {
        snprintf(error, error_size, "'max_exec_period' must be minute, hour, day, or empty");
        return 0;
    }

    if (!validate_rule_steps("triggers", cJSON_GetObjectItem(rule_json, "triggers"), trigger_types, 1, error, error_size))
        return 0;

    /* vapix_event triggers must have topic0; io_input falls back to the IO port topic */
    {
        cJSON* triggers = cJSON_GetObjectItem(rule_json, "triggers");
        int tidx = 0;
        cJSON* t;
        char mb_err[200];
        cJSON_ArrayForEach(t, triggers) {
            const char* ttype = cJSON_GetStringValue(cJSON_GetObjectItem(t, "type"));
            if (ttype && strcmp(ttype, "vapix_event") == 0) {
                if (!cJSON_GetObjectItem(t, "topic0")) {
                    snprintf(error, error_size, "trigger %d (%s) is missing topic0 — select a device event", tidx + 1, ttype);
                    return 0;
                }
            }
            if (ttype && strcmp(ttype, "http_webhook") == 0) {
                const char* tok = cJSON_GetStringValue(cJSON_GetObjectItem(t, "token"));
                if (!tok || !tok[0]) {
                    snprintf(error, error_size, "trigger %d (http_webhook) requires a non-empty token", tidx + 1);
                    return 0;
                }
            }
            if (ttype && strcmp(ttype, "modbus_read") == 0 && !mb_validate_read(t, mb_err, sizeof(mb_err))) {
                snprintf(error, error_size, "trigger %d (modbus_read): %s", tidx + 1, mb_err);
                return 0;
            }
            if (ttype && strcmp(ttype, "gps_speed") == 0) {
                static const char* const ops[] = {"gt", "gte", "lt", "lte", "between", NULL};
                static const char* const units[] = {"kmh", "mph", "knots", "mps", NULL};
                const char* op = cJSON_GetStringValue(cJSON_GetObjectItem(t, "op"));
                const char* unit = cJSON_GetStringValue(cJSON_GetObjectItem(t, "unit"));
                cJSON* value = cJSON_GetObjectItem(t, "value");
                cJSON* value2 = cJSON_GetObjectItem(t, "value2");
                cJSON* hyst = cJSON_GetObjectItem(t, "hysteresis");
                if (!op || !string_in_list(op, ops) || !cJSON_IsNumber(value) ||
                    (unit && !string_in_list(unit, units)) ||
                    (hyst && (!cJSON_IsNumber(hyst) || hyst->valuedouble < 0)) ||
                    (strcmp(op, "between") == 0 &&
                     (!cJSON_IsNumber(value2) || value2->valuedouble < value->valuedouble))) {
                    snprintf(error, error_size, "trigger %d (gps_speed) has invalid operator, unit, or thresholds", tidx + 1);
                    return 0;
                }
            }
            if (ttype && strcmp(ttype, "gps_geofence") == 0) {
                static const char* const events[] = {"enter", "exit", "both", NULL};
                const char* event = cJSON_GetStringValue(cJSON_GetObjectItem(t, "event"));
                cJSON* points = cJSON_GetObjectItem(t, "points");
                int polygon = cJSON_IsArray(points);
                cJSON* lat = cJSON_GetObjectItem(t, "latitude");
                cJSON* lon = cJSON_GetObjectItem(t, "longitude");
                cJSON* radius = cJSON_GetObjectItem(t, "radius_m");
                if ((event && !string_in_list(event, events)) ||
                    (polygon && (cJSON_GetArraySize(points) < 3 || cJSON_GetArraySize(points) > 32)) ||
                    (!polygon && (!cJSON_IsNumber(lat) || lat->valuedouble < -90 ||
                                  lat->valuedouble > 90 || !cJSON_IsNumber(lon) ||
                                  lon->valuedouble < -180 || lon->valuedouble > 180 ||
                                  !cJSON_IsNumber(radius) || radius->valuedouble <= 0 ||
                                  radius->valuedouble > 100000))) {
                    snprintf(error, error_size, "trigger %d (gps_geofence) requires a valid circle or polygon", tidx + 1);
                    return 0;
                }
                if (polygon) {
                    cJSON* point;
                    cJSON_ArrayForEach(point, points) {
                        cJSON* plat = cJSON_GetArrayItem(point, 0);
                        cJSON* plon = cJSON_GetArrayItem(point, 1);
                        if (!cJSON_IsArray(point) || cJSON_GetArraySize(point) != 2 ||
                            !cJSON_IsNumber(plat) || plat->valuedouble < -90 ||
                            plat->valuedouble > 90 || !cJSON_IsNumber(plon) ||
                            plon->valuedouble < -180 || plon->valuedouble > 180) {
                            snprintf(error, error_size, "trigger %d (gps_geofence) has invalid polygon coordinates", tidx + 1);
                            return 0;
                        }
                    }
                }
            }
            if (ttype && strcmp(ttype, "gps_fix") == 0) {
                static const char* const events[] = {"acquired", "lost", "stale", NULL};
                const char* event = cJSON_GetStringValue(cJSON_GetObjectItem(t, "event"));
                if (event && !string_in_list(event, events)) {
                    snprintf(error, error_size, "trigger %d (gps_fix) event must be acquired, lost, or stale", tidx + 1);
                    return 0;
                }
            }
            if (ttype && strcmp(ttype, "gps_update") == 0) {
                cJSON* interval = cJSON_GetObjectItem(t, "interval_s");
                if (interval && (!cJSON_IsNumber(interval) || interval->valuedouble < 1 ||
                                 interval->valuedouble > 3600)) {
                    snprintf(error, error_size, "trigger %d (gps_update) interval_s must be 1..3600", tidx + 1);
                    return 0;
                }
            }
            tidx++;
        }
    }

    if (!validate_rule_steps("conditions", cJSON_GetObjectItem(rule_json, "conditions"), condition_types, 0, error, error_size))
        return 0;
    if (!validate_rule_steps("actions", cJSON_GetObjectItem(rule_json, "actions"), action_types, 1, error, error_size))
        return 0;

    {
        int aidx = 0;
        cJSON* a;
        char mb_err[200];
        cJSON_ArrayForEach(a, cJSON_GetObjectItem(rule_json, "actions")) {
            const char* atype = cJSON_GetStringValue(cJSON_GetObjectItem(a, "type"));
            if (atype && strcmp(atype, "modbus_write") == 0 && !mb_validate_write(a, mb_err, sizeof(mb_err))) {
                snprintf(error, error_size, "action %d (modbus_write): %s", aidx + 1, mb_err);
                return 0;
            }
            aidx++;
        }
    }

    return 1;
}

static cJSON* manifest = NULL;

static const char* manifest_setup(const char* key) {
    cJSON* setup = cJSON_GetObjectItem(cJSON_GetObjectItem(manifest, "acapPackageConf"), "setup");
    const char* value = cJSON_GetStringValue(cJSON_GetObjectItem(setup, key));
    return value && value[0] ? value : NULL;
}

static const char* app_version(void) {
    const char* version = manifest_setup("version");
    return version ? version : "unknown";
}

/*=====================================================
 * VAPIX event callback (GMainLoop thread)
 *=====================================================*/
static void Event_Callback(cJSON* event, unsigned int subscription, void* user_data) {
    (void)user_data;
    Sparkplug_On_Device_Event(event);
    RuleEngine_Dispatch_Event(event, subscription);
}

/*=====================================================
 * GLib timers
 *=====================================================*/
static gboolean Engine_Tick(gpointer user_data) {
    (void)user_data;
    RuleEngine_Tick();
    Actions_Digest_Tick();
    static int persist_counter = 0;
    if (++persist_counter >= 60) {
        persist_counter = 0;
        EventLog_Persist();
    }
    return G_SOURCE_CONTINUE;
}

/*=====================================================
 * Settings callback
 *=====================================================*/
/* Password is stored separately — never returned by the settings endpoint */
#define MQTT_PASS_FILE "localdata/mqtt_password.txt"

static void save_mqtt_password(const char* pw) {
    if (!pw || !pw[0]) return;
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "pw", pw);
    Files_Write(MQTT_PASS_FILE, obj);
    cJSON_Delete(obj);
}

static void load_mqtt_password(char* out, size_t out_size) {
    cJSON* obj = Files_Read(MQTT_PASS_FILE);
    if (!obj) return;
    const char* pw = cJSON_GetStringValue(cJSON_GetObjectItem(obj, "pw"));
    if (pw) snprintf(out, out_size, "%s", pw);
    cJSON_Delete(obj);
}

/* Fill mc from JSON config. Handles NULL cfg (sets defaults only). */
static void fill_mqtt_config(cJSON* cfg, MQTT_Config* mc) {
    snprintf(mc->client_id, sizeof(mc->client_id), "acap_event_engine");
    mc->port = 1883; mc->keepalive = 60;
    if (!cfg) return;
    const char* host = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "host"));
    snprintf(mc->host,      sizeof(mc->host),      "%s", host ? host : "");
    const char* cid  = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "client_id"));
    if (cid && cid[0]) snprintf(mc->client_id, sizeof(mc->client_id), "%s", cid);
    const char* user = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "username"));
    snprintf(mc->username,  sizeof(mc->username),  "%s", user ? user : "");
    const char* pass = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "password"));
    if (pass && pass[0]) {
        save_mqtt_password(pass);
        snprintf(mc->password, sizeof(mc->password), "%s", pass);
        cJSON* pw_item = cJSON_GetObjectItem(cfg, "password");
        if (pw_item) cJSON_SetValuestring(pw_item, "");
    } else {
        load_mqtt_password(mc->password, sizeof(mc->password));
    }
    cJSON* port = cJSON_GetObjectItem(cfg, "port");
    if (port) mc->port = (int)port->valuedouble;
    cJSON* ka = cJSON_GetObjectItem(cfg, "keepalive");
    if (ka) mc->keepalive = (int)ka->valuedouble;
    mc->use_tls = cJSON_IsTrue(cJSON_GetObjectItem(cfg, "use_tls")) ? 1 : 0;
    mc->tls_insecure = cJSON_IsTrue(cJSON_GetObjectItem(cfg, "tls_insecure")) ? 1 : 0;
    const char* tls_profile = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "tls_profile"));
    snprintf(mc->tls_profile, sizeof(mc->tls_profile), "%s", tls_profile ? tls_profile : "");
    mc->enabled = cJSON_IsTrue(cJSON_GetObjectItem(cfg, "enabled")) ? 1 : 0;

    /* Broker list for Sparkplug-style failover: entry 0 is always the primary
     * above, "servers" holds alternates as "host" or "host:port" strings. */
    snprintf(mc->servers[0].host, sizeof(mc->servers[0].host), "%s", mc->host);
    mc->servers[0].port = mc->port;
    mc->server_count = mc->host[0] ? 1 : 0;

    cJSON* alt;
    cJSON_ArrayForEach(alt, cJSON_GetObjectItem(cfg, "servers")) {
        if (mc->server_count >= MQTT_MAX_SERVERS) break;
        const char* entry = cJSON_GetStringValue(alt);
        if (!entry || !entry[0]) continue;

        MQTT_Server* s = &mc->servers[mc->server_count];
        const char* colon = strrchr(entry, ':');
        if (colon && colon[1]) {
            size_t hlen = (size_t)(colon - entry);
            if (hlen >= sizeof(s->host)) hlen = sizeof(s->host) - 1;
            memcpy(s->host, entry, hlen);
            s->host[hlen] = '\0';
            s->port = atoi(colon + 1);
        } else {
            snprintf(s->host, sizeof(s->host), "%s", entry);
            s->port = mc->port;
        }
        if (s->host[0] && s->port > 0 && s->port < 65536) mc->server_count++;
    }
}

static void apply_mqtt_config(cJSON* mqtt_json) {
    if (!mqtt_json) return;
    MQTT_Config mc;
    memset(&mc, 0, sizeof(mc));
    fill_mqtt_config(mqtt_json, &mc);
    MQTT_Reconfigure(&mc);
    memset(mc.password, 0, sizeof(mc.password));
}

static void mqtt_message_cb(const char* topic, const char* payload,
                             int payload_len, void* user_data) {
    (void)user_data;
    Sparkplug_On_MQTT_Message(topic, payload, payload_len);
    Triggers_On_MQTT_Message(topic, payload, payload_len);
}

/* A Sparkplug host writing a metric via NCMD/DCMD fires rules the same way an
 * inbound MQTT message does. */
static void sparkplug_command_cb(const char* metric, const char* value) {
    Triggers_On_Sparkplug_Command(metric, value);
}

static void apply_sparkplug_config(cJSON* cfg) {
    if (cfg) Sparkplug_Configure(cfg);
}

/* On/off flags added after their settings: a missing flag (older settings
 * file or backup) means on. */
static int setting_enabled(cJSON* cfg, const char* key) {
    return !cJSON_IsFalse(cJSON_GetObjectItem(cfg, key));
}

static void apply_proxy_config(cJSON* engine_cfg) {
    const char* proxy = cJSON_GetStringValue(cJSON_GetObjectItem(engine_cfg, "socks5_proxy"));
    if (!proxy) proxy = "";

    Actions_Set_Proxy(proxy);
    Conditions_Set_Proxy(proxy);

    /* Parse "host:port" for MQTT (raw socket client needs host and port separately) */
    char ph[256] = "";
    int  pp = 1080;
    if (proxy[0]) {
        const char* colon = strrchr(proxy, ':');
        if (colon) {
            size_t hlen = (size_t)(colon - proxy);
            if (hlen >= sizeof(ph)) hlen = sizeof(ph) - 1;
            memcpy(ph, proxy, hlen); ph[hlen] = '\0';
            pp = atoi(colon + 1);
        } else {
            snprintf(ph, sizeof(ph), "%s", proxy);
        }
    }
    MQTT_Set_Proxy(ph[0] ? ph : NULL, pp);
}

static void apply_engine_config(cJSON* engine_cfg) {
    apply_proxy_config(engine_cfg);
    AlertStream_Set_Enabled(setting_enabled(engine_cfg, "alert_stream_enabled"));
}

/* Password is stored separately; action_email() reads it from this file, so
 * it never needs to be in the settings that GET /settings returns. */
#define SMTP_PASS_FILE "localdata/smtp_password.txt"

static void apply_smtp_config(cJSON* smtp_json) {
    if (!smtp_json) return;
    const char* pass = cJSON_GetStringValue(cJSON_GetObjectItem(smtp_json, "password"));
    if (pass && pass[0]) {
        cJSON* obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "pw", pass);
        Files_Write(SMTP_PASS_FILE, obj);
        cJSON_Delete(obj);
        cJSON* pw_item = cJSON_GetObjectItem(smtp_json, "password");
        if (pw_item) cJSON_SetValuestring(pw_item, "");
    }
}

static void add_stored_password(cJSON* settings, const char* service, const char* file) {
    cJSON* cfg = cJSON_GetObjectItem(settings, service);
    cJSON* obj = Files_Read(file);
    const char* pw = obj ? cJSON_GetStringValue(cJSON_GetObjectItem(obj, "pw")) : NULL;
    if (cJSON_IsObject(cfg) && pw && pw[0]) {
        if (cJSON_GetObjectItem(cfg, "password"))
            cJSON_ReplaceItemInObject(cfg, "password", cJSON_CreateString(pw));
        else
            cJSON_AddStringToObject(cfg, "password", pw);
    }
    if (obj) cJSON_Delete(obj);
}

/* GET /settings?include_secrets=1 (settings backup with secrets) */
static void settings_secrets_hook(cJSON* settings_copy) {
    add_stored_password(settings_copy, "mqtt", MQTT_PASS_FILE);
    add_stored_password(settings_copy, "smtp", SMTP_PASS_FILE);
}

/* Versions before 1.10.2 put the SMTP password back into the settings after
 * saving it, so localdata/settings.json may still hold it. The settings were
 * already stripped in memory during Settings_Init(); write them back. */
static void scrub_saved_settings(cJSON* settings) {
    cJSON* saved = Files_Read("localdata/settings.json");
    if (!saved) return;
    int dirty = 0;
    const char* services[] = { "smtp", "mqtt" };
    for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); i++) {
        const char* pw = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(saved, services[i]), "password"));
        if (pw && pw[0]) dirty = 1;
    }
    cJSON_Delete(saved);
    if (dirty) {
        Files_Write("localdata/settings.json", settings);
        LOG("Removed stored passwords from settings.json");
    }
}

static void on_settings_changed(const char* service, cJSON* data) {
    if (strcmp(service, "mqtt") == 0)
        apply_mqtt_config(data);
    else if (strcmp(service, "engine") == 0)
        apply_engine_config(data);
    else if (strcmp(service, "smtp") == 0)
        apply_smtp_config(data);
    else if (strcmp(service, "sparkplug") == 0)
        apply_sparkplug_config(data);
    else if (strcmp(service, "gps") == 0)
        Gps_Reconfigure(data);
}

/*=====================================================
 * HTTP Helpers
 *=====================================================*/
static const char* get_method(const HttpRequest* req) {
    return Http_Method(req);
}

static cJSON* get_body_json(const HttpRequest* req) {
    const char* body = Http_Body(req);
    if (!body || !*body) return NULL;
    return cJSON_Parse(body);
}

/* Exports leave out passwords and tokens unless ?include_secrets=1. */
static int want_secrets(const HttpRequest* req) {
    char* v = Http_Param(req, "include_secrets");
    int yes = v && (strcmp(v, "1") == 0 || strcmp(v, "true") == 0);
    free(v);
    return yes;
}

static cJSON* export_all_rules(int include_secrets) {
    cJSON* summaries = RuleEngine_List();
    cJSON* full_arr = cJSON_CreateArray();
    cJSON* item;
    cJSON_ArrayForEach(item, summaries) {
        const char* rid = cJSON_GetStringValue(cJSON_GetObjectItem(item, "id"));
        if (!rid) continue;
        cJSON* full_rule = RuleEngine_Get(rid);
        if (!full_rule) continue;
        if (!include_secrets) RuleSecrets_Mask(full_rule);
        cJSON_AddItemToArray(full_arr, full_rule);
    }
    cJSON_Delete(summaries);
    return full_arr;
}

/* Replace RULE_SECRET_MASK placeholders in an incoming rule with the saved
 * values of the rule with id (may be NULL). Fields that can't be restored
 * are removed and logged; their paths are added to report when given. */
static void restore_rule_secrets(cJSON* rule, const char* id, cJSON* report) {
    cJSON* stored = (id && *id) ? RuleEngine_Get(id) : NULL;
    cJSON* missing = cJSON_CreateArray();
    cJSON* regenerated = cJSON_CreateArray();
    RuleSecrets_Restore(rule, stored, missing, regenerated);
    if (stored) cJSON_Delete(stored);

    const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(rule, "name"));
    cJSON* p;
    cJSON_ArrayForEach(p, missing)
        EventLog_System("rules", "warning", "Rule '%s': %s was redacted and has no saved value, enter it again",
                        name ? name : "", p->valuestring);
    cJSON_ArrayForEach(p, regenerated)
        EventLog_System("rules", "warning", "Rule '%s': %s was redacted, a new webhook token was generated",
                        name ? name : "", p->valuestring);

    if (report && cJSON_GetArraySize(missing) > 0)
        cJSON_AddItemToObject(report, "missing_secrets", missing);
    else
        cJSON_Delete(missing);
    if (report && cJSON_GetArraySize(regenerated) > 0)
        cJSON_AddItemToObject(report, "regenerated_tokens", regenerated);
    else
        cJSON_Delete(regenerated);
}

/*=====================================================
 * GET/POST/DELETE /local/acap_event_engine/rules
 *
 * GET /rules                          - List all rules
 * GET /rules?id=UUID                  - Get a single rule
 * GET /rules?id=UUID&action=export    - Export one rule as JSON download
 * GET /rules?action=export            - Export all rules as JSON download
 *   Exports replace passwords, tokens, webhook URLs and credential headers
 *   with RULE_SECRET_MASK unless &include_secrets=1 is given. Saving or
 *   importing a rule with the placeholder keeps the stored value.
 *
 * POST /rules                         - Create a new rule
 * POST /rules?id=UUID                 - Update existing rule
 * POST /rules?action=export           - Export all rules as JSON (body response)
 * POST /rules?action=import           - Bulk import rules from JSON array
 *
 * DELETE /rules?id=UUID               - Delete a rule
 *=====================================================*/
static void HTTP_Rules(HttpResponse* resp, const HttpRequest* req) {
    const char* method = get_method(req);

    if (strcmp(method, "GET") == 0) {
        char* id = Http_Param(req, "id");
        char* action = Http_Param(req, "action");
        
        /* GET ?action=export → bulk export all rules (full details) as file download */
        if (!id && action && *action && strcmp(action, "export") == 0) {
            cJSON* full_arr = export_all_rules(want_secrets(req));
            char* json_str = cJSON_Print(full_arr);
            unsigned json_size = json_str ? strlen(json_str) : 0;
            
            if (json_str && json_size > 0) {
                Http_Respond_File(resp, "rules_backup.json", "application/json", json_str, json_size);
                free(json_str);
            } else {
                Http_Respond_Error(resp, 500, "Failed to serialize rules");
            }
            cJSON_Delete(full_arr);
            if (action) free(action);
            if (id) free(id);
            return;
        }
        
        if (id && *id) {
            cJSON* rule = RuleEngine_Get(id);
            if (!rule) { 
                if (id) free(id);
                if (action) free(action);
                Http_Respond_Error(resp, 404, "Rule not found"); 
                return; 
            }

            if (action && *action && strcmp(action, "export") == 0) {
                const char* rule_name = cJSON_GetStringValue(cJSON_GetObjectItem(rule, "name"));
                char filename[256] = "rule.json";
                if (rule_name && *rule_name) {
                    /* Keep [A-Za-z0-9_-], map space/'.'/',' to '_', drop anything else */
                    int fi = 0;
                    for (int si = 0; rule_name[si] && fi < 240; si++) {
                        char c = rule_name[si];
                        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || 
                            (c >= '0' && c <= '9') || c == '_' || c == '-') {
                            filename[fi++] = c;
                        } else if (c == ' ' || c == '.' || c == ',') {
                            filename[fi++] = '_';
                        }
                    }
                    snprintf(filename + fi, sizeof(filename) - fi, ".json");
                }

                if (!want_secrets(req)) RuleSecrets_Mask(rule);
                char* json_str = cJSON_Print(rule);
                unsigned json_size = json_str ? strlen(json_str) : 0;
                
                if (json_str) {
                    Http_Respond_File(resp, filename, "application/json", json_str, json_size);
                    free(json_str);
                } else {
                    Http_Respond_Error(resp, 500, "Failed to serialize rule");
                }
            } else {
                /* The editor loads rules here: secrets stay on the camera
                 * unless asked for; saving the placeholder keeps them. */
                if (!want_secrets(req)) RuleSecrets_Mask(rule);
                Http_Respond_JSON(resp, rule);
            }

            cJSON_Delete(rule);
            if (id) free(id);
            if (action) free(action);
        } else {
            if (id) free(id);
            if (action) free(action);
            cJSON* list = RuleEngine_List();
            Http_Respond_JSON(resp, list);
            cJSON_Delete(list);
        }

    } else if (strcmp(method, "POST") == 0) {
        char* action = Http_Param(req, "action");
        
        /* POST ?action=export → bulk export all rules (JSON response body, full details) */
        if (action && *action && strcmp(action, "export") == 0) {
            cJSON* full_arr = export_all_rules(want_secrets(req));
            Http_Respond_JSON(resp, full_arr);
            cJSON_Delete(full_arr);
            if (action) free(action);
            return;
        }
        
        /* POST ?action=import → bulk import rules from JSON array */
        if (action && *action && strcmp(action, "import") == 0) {
            cJSON* body = get_body_json(req);
            if (!body) { 
                Http_Respond_Error(resp, 400, "Invalid JSON body"); 
                if (action) free(action);
                return; 
            }

            if (!cJSON_IsArray(body)) {
                cJSON_Delete(body);
                Http_Respond_Error(resp, 400, "Import body must be a JSON array of rules");
                if (action) free(action);
                return;
            }

            cJSON* result = cJSON_CreateObject();
            cJSON* imported_array = cJSON_AddArrayToObject(result, "imported");
            cJSON* errors_array = cJSON_AddArrayToObject(result, "errors");
            int total = 0, success = 0;

            cJSON* rule_item = NULL;
            cJSON_ArrayForEach(rule_item, body) {
                total++;
                char error[256] = "";
                
                const char* rname = cJSON_GetStringValue(cJSON_GetObjectItem(rule_item, "name"));
                const char* rid = cJSON_GetStringValue(cJSON_GetObjectItem(rule_item, "id"));
                cJSON* secrets_report = cJSON_CreateObject();
                restore_rule_secrets(rule_item, (rid && RuleEngine_Exists(rid)) ? rid : NULL, secrets_report);

                if (!validate_rule_json(rule_item, error, sizeof(error))) {
                    cJSON_Delete(secrets_report);
                    cJSON* err_obj = cJSON_CreateObject();
                    cJSON_AddNumberToObject(err_obj, "index", total - 1);
                    cJSON_AddStringToObject(err_obj, "rule_name", rname ? rname : "unknown");
                    cJSON_AddStringToObject(err_obj, "error", error);
                    cJSON_AddItemToArray(errors_array, err_obj);
                    continue;
                }

                /* Restoring a backup over the rules it came from should update
                 * them, not clone every id. */
                char new_id[37] = "";
                int added;
                if (rid && RuleEngine_Exists(rid)) {
                    added = RuleEngine_Update(rid, rule_item);
                    snprintf(new_id, sizeof(new_id), "%s", rid);
                } else {
                    added = RuleEngine_Add(rule_item, new_id);
                }
                if (added) {
                    cJSON* imported_obj = cJSON_CreateObject();
                    cJSON_AddNumberToObject(imported_obj, "index", total - 1);
                    cJSON_AddStringToObject(imported_obj, "id", new_id);
                    cJSON_AddStringToObject(imported_obj, "rule_name", rname ? rname : "");
                    cJSON* sr;
                    while ((sr = secrets_report->child)) {
                        cJSON_DetachItemViaPointer(secrets_report, sr);
                        cJSON_AddItemToObject(imported_obj, sr->string, sr);
                    }
                    cJSON_AddItemToArray(imported_array, imported_obj);
                    success++;
                } else {
                    cJSON* err_obj = cJSON_CreateObject();
                    cJSON_AddNumberToObject(err_obj, "index", total - 1);
                    cJSON_AddStringToObject(err_obj, "rule_name", rname ? rname : "unknown");
                    cJSON_AddStringToObject(err_obj, "error", "Failed to import rule");
                    cJSON_AddItemToArray(errors_array, err_obj);
                }
                cJSON_Delete(secrets_report);
            }

            cJSON_Delete(body);
            cJSON_AddNumberToObject(result, "total", total);
            cJSON_AddNumberToObject(result, "success", success);
            cJSON_AddNumberToObject(result, "failed", total - success);
            
            Http_Respond_JSON(resp, result);
            cJSON_Delete(result);
            if (action) free(action);
            return;
        }

        if (action) free(action);
        cJSON* body = get_body_json(req);
        if (!body) { Http_Respond_Error(resp, 400, "Invalid JSON body"); return; }

        char* id = Http_Param(req, "id");
        if (id && *id) {
            /* POST ?id=... → update existing rule */
            cJSON* en   = cJSON_GetObjectItem(body, "enabled");
            cJSON* name = cJSON_GetObjectItem(body, "name");
            if (en && !name) {
                /* Enable/disable shortcut */
                int result = RuleEngine_SetEnabled(id, cJSON_IsTrue(en) ? 1 : 0);
                free(id); cJSON_Delete(body);
                if (!result) { Http_Respond_Error(resp, 404, "Rule not found"); return; }
                Http_Respond_Text(resp, "OK");
                return;
            }
            restore_rule_secrets(body, RuleEngine_Exists(id) ? id : NULL, NULL);
            char error[256] = "";
            if (!validate_rule_json(body, error, sizeof(error))) {
                free(id); cJSON_Delete(body);
                Http_Respond_Error(resp, 400, error);
                return;
            }
            int result = RuleEngine_Update(id, body);
            free(id); cJSON_Delete(body);
            if (!result) { Http_Respond_Error(resp, 404, "Rule not found"); return; }
            Http_Respond_Text(resp, "OK");
        } else {
            /* POST (no id) → create new rule, unless the body names one that
             * already exists, in which case this is an update. */
            if (id) free(id);
            const char* body_id = cJSON_GetStringValue(cJSON_GetObjectItem(body, "id"));
            int exists = body_id && RuleEngine_Exists(body_id);
            /* A duplicated rule names its source, whose secrets it keeps. */
            char* from = cJSON_GetStringValue(cJSON_GetObjectItem(body, "_secrets_from"))
                             ? strdup(cJSON_GetStringValue(cJSON_GetObjectItem(body, "_secrets_from"))) : NULL;
            cJSON_DeleteItemFromObject(body, "_secrets_from");
            cJSON* secrets_report = cJSON_CreateObject();
            restore_rule_secrets(body, exists ? body_id : (from && RuleEngine_Exists(from) ? from : NULL),
                                 secrets_report);
            free(from);
            char error[256] = "";
            if (!validate_rule_json(body, error, sizeof(error))) {
                cJSON_Delete(secrets_report);
                cJSON_Delete(body);
                Http_Respond_Error(resp, 400, error);
                return;
            }
            if (exists) {
                cJSON_Delete(secrets_report);
                int updated = RuleEngine_Update(body_id, body);
                cJSON_Delete(body);
                if (!updated) { Http_Respond_Error(resp, 500, "Failed to update rule"); return; }
                Http_Respond_Text(resp, "OK");
                return;
            }
            char new_id[37] = "";
            if (!RuleEngine_Add(body, new_id)) {
                cJSON_Delete(secrets_report);
                cJSON_Delete(body);
                Http_Respond_Error(resp, 500, "Failed to add rule");
                return;
            }
            cJSON_Delete(body);
            cJSON* result = secrets_report;
            cJSON_AddStringToObject(result, "id", new_id);
            cJSON_AddStringToObject(result, "status", "created");
            Http_Respond_JSON(resp, result);
            cJSON_Delete(result);
        }

    } else if (strcmp(method, "DELETE") == 0) {
        char* id = Http_Param(req, "id");
        if (!id || !*id) {
            if (id) free(id);
            Http_Respond_Error(resp, 400, "Missing id parameter");
            return;
        }
        int result = RuleEngine_Delete(id);
        free(id);
        if (!result) { Http_Respond_Error(resp, 404, "Rule not found"); return; }
        Http_Respond_Text(resp, "OK");

    } else {
        Http_Respond_Error(resp, 405, "Method not allowed");
    }
}

/*=====================================================
 * GET /local/acap_event_engine/triggers
 * Returns catalog of available trigger types
 *=====================================================*/
static void HTTP_Triggers(HttpResponse* resp, const HttpRequest* req) {
    (void)req;
    cJSON* catalog = Triggers_Catalog();
    Http_Respond_JSON(resp, catalog);
    cJSON_Delete(catalog);
}

/*=====================================================
 * GET /local/acap_event_engine/actions
 * Returns catalog of available action types
 * POST /local/acap_event_engine/actions
 * Test a single action without saving a rule
 *=====================================================*/
static void HTTP_Actions(HttpResponse* resp, const HttpRequest* req) {
    const char* method = get_method(req);

    if (strcmp(method, "POST") == 0) {
        cJSON* body = get_body_json(req);
        if (!body) { Http_Respond_Error(resp, 400, "Invalid JSON"); return; }

        const char* type   = cJSON_GetStringValue(cJSON_GetObjectItem(body, "type"));
        cJSON*      config = cJSON_GetObjectItem(body, "config");

        if (!type || !config) {
            cJSON_Delete(body);
            Http_Respond_Error(resp, 400, "Missing 'type' or 'config'");
            return;
        }

        /* A test from the rule editor sends masked secrets; use the saved
         * ones of the same action (rule_id, index). */
        const char* rule_id = cJSON_GetStringValue(cJSON_GetObjectItem(body, "rule_id"));
        cJSON* index = cJSON_GetObjectItem(body, "index");
        if (rule_id && cJSON_IsNumber(index)) {
            cJSON* stored = RuleEngine_Get(rule_id);
            cJSON* stored_actions = stored ? cJSON_GetObjectItem(stored, "actions") : NULL;
            cJSON* one = stored_actions ? cJSON_GetArrayItem(stored_actions, index->valueint) : NULL;
            cJSON* wrap = cJSON_CreateObject();
            cJSON* list = cJSON_AddArrayToObject(wrap, "actions");
            cJSON_AddItemToArray(list, cJSON_DetachItemFromObject(body, "config"));
            cJSON* stored_wrap = cJSON_CreateObject();
            if (one) cJSON_AddItemToArray(cJSON_AddArrayToObject(stored_wrap, "actions"), cJSON_Duplicate(one, 1));
            RuleSecrets_Restore(wrap, one ? stored_wrap : NULL, NULL, NULL);
            cJSON_AddItemToObject(body, "config", cJSON_DetachItemFromArray(list, 0));
            config = cJSON_GetObjectItem(body, "config");
            cJSON_Delete(wrap);
            cJSON_Delete(stored_wrap);
            if (stored) cJSON_Delete(stored);
        }

        int ok = Actions_Test(type, config);
        const char* action_err = Actions_Get_Last_Error();
        cJSON_Delete(body);

        cJSON* result = cJSON_CreateObject();
        cJSON_AddBoolToObject(result, "success", ok == 0 && !action_err);
        if (action_err) cJSON_AddStringToObject(result, "error", action_err);
        Http_Respond_JSON(resp, result);
        cJSON_Delete(result);
        return;
    }

    (void)req;
    cJSON* arr = cJSON_CreateArray();

    const struct { const char* type; const char* label; const char* desc; } action_types[] = {
        {"http_request",      "HTTP Request",      "Make an HTTP GET/POST/PUT request to any URL"},
        {"mqtt_publish",      "MQTT Publish",      "Publish a message to an MQTT topic"},
        {"sparkplug_publish", "Sparkplug B Publish", "Publish declared metrics as Sparkplug B NDATA/DDATA"},
        {"slack_webhook",     "Slack",             "Send a message to a Slack channel via incoming webhook"},
        {"teams_webhook",     "Teams",             "Send an Adaptive Card to Microsoft Teams via webhook"},
        {"telegram",          "Telegram",          "Send a message via Telegram Bot API"},
        {"email",             "Email (SMTP)",      "Send an email via SMTP with optional TLS"},
        {"snapshot_upload",   "Snapshot Upload",   "Capture a JPEG and POST/PUT it to a URL"},
        {"ftp_upload",        "FTP Upload",        "Capture a JPEG and upload it to an FTP/SFTP server"},
        {"send_syslog",       "Send Syslog",       "Write a message to the system log"},
        {"recording",         "Recording",         "Start or stop local camera recording"},
        {"overlay_text",      "Overlay Text",      "Set dynamic text overlay on video stream"},
        {"overlay_image",     "Overlay Image",     "Show an image uploaded to the camera on the video stream"},
        {"ptz_preset",        "PTZ Preset",        "Move camera to a PTZ preset position"},
        {"guard_tour",        "Guard Tour",        "Start or stop a PTZ guard tour"},
        {"ir_cut_filter",     "IR Cut Filter",     "Force IR cut filter On, Off, or Auto"},
        {"privacy_mask",      "Privacy Mask",      "Enable or disable a named privacy mask"},
        {"wiper",             "Wiper",             "Trigger the windshield wiper"},
        {"light_control",     "Light Control",     "Control an Axis illuminator"},
        {"audio_clip",        "Audio Clip",        "Play an audio clip on the camera speaker"},
        {"siren_light",       "Siren / Light",     "Start or stop a siren/LED profile"},
        {"io_output",         "I/O Output",        "Activate or deactivate one or more digital output ports at once"},
        {"io_flash",          "I/O Flash",         "Flash output ports together or one after another, for a count, a time, or until the rule is disabled"},
        {"digest",            "Notification Digest","Buffer events and send a batched summary at an interval"},
        {"delay",             "Delay",             "Wait N seconds before continuing action sequence"},
        {"set_variable",      "Set Variable",      "Store a named variable value"},
        {"increment_counter", "Increment Counter", "Increment, decrement, reset, or set a counter"},
        {"run_rule",          "Run Rule",          "Trigger another rule (rule chaining)"},
        {"fire_vapix_event",  "Fire VAPIX Event",  "Emit a declared VAPIX event"},
        {"vapix_query",       "VAPIX Event Query", "Fetch latest cached VAPIX event data as template variables"},
        {"set_device_param",  "Set Device Parameter", "Update a camera parameter via param.cgi"},
        {"acap_control",      "ACAP Control",      "Start, stop, or restart another ACAP application"},
        {"influxdb_write",    "InfluxDB Write",    "Write a data point to InfluxDB (v1 or v2) in line protocol"},
        {"aoa_get_counts",    "AOA Get Counts",    "Fetch accumulated crossline counts from an Object Analytics scenario"},
        {"modbus_write",      "Modbus Write",      "Write typed values to Modbus registers or coils via TCP or RTU/RS-485 (FC05/06/15/16)"},
        {NULL, NULL, NULL}
    };

    for (int i = 0; action_types[i].type; i++) {
        cJSON* t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "type",        action_types[i].type);
        cJSON_AddStringToObject(t, "label",       action_types[i].label);
        cJSON_AddStringToObject(t, "description", action_types[i].desc);
        cJSON_AddItemToArray(arr, t);
    }

    Http_Respond_JSON(resp, arr);
    cJSON_Delete(arr);
}

/*=====================================================
 * GET/POST/DELETE /local/acap_event_engine/acapevents
 *
 * GET    /acapevents         - List all declared ACAP events
 * POST   /acapevents         - Add a new user-defined ACAP event
 * DELETE /acapevents?id=X    - Remove a user-defined ACAP event
 *=====================================================*/

#define SYSTEM_EVENTS_FILE     "settings/events.json"   /* bundled system events — read only */
#define USER_EVENTS_FILE "localdata/events.json"  /* user-created events — persists across reinstalls */

static int acap_event_is_system(const char* id) {
    return id && (strcmp(id, "RuleFired") == 0 ||
                  strcmp(id, "RuleError") == 0  ||
                  strcmp(id, "EngineReady") == 0);
}

static void HTTP_AcapEvents(HttpResponse* resp, const HttpRequest* req) {
    const char* method = get_method(req);

    if (strcmp(method, "GET") == 0) {
        /* Merge system events + user events into one array */
        cJSON* system_evs = Files_Read(SYSTEM_EVENTS_FILE);
        cJSON* user_evs   = Files_Read(USER_EVENTS_FILE);
        cJSON* merged = cJSON_CreateArray();
        if (system_evs) {
            cJSON* e; cJSON_ArrayForEach(e, system_evs) cJSON_AddItemToArray(merged, cJSON_Duplicate(e, 1));
            cJSON_Delete(system_evs);
        }
        if (user_evs) {
            cJSON* e; cJSON_ArrayForEach(e, user_evs) cJSON_AddItemToArray(merged, cJSON_Duplicate(e, 1));
            cJSON_Delete(user_evs);
        }
        Http_Respond_JSON(resp, merged);
        cJSON_Delete(merged);
        return;
    }

    if (strcmp(method, "POST") == 0) {
        cJSON* body = get_body_json(req);
        if (!body) { Http_Respond_Error(resp, 400, "Invalid JSON body"); return; }

        const char* id   = cJSON_GetStringValue(cJSON_GetObjectItem(body, "id"));
        const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(body, "name"));

        if (!id || !*id) {
            cJSON_Delete(body);
            Http_Respond_Error(resp, 400, "Missing 'id'");
            return;
        }

        for (const char* p = id; *p; p++) {
            if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                  (*p >= '0' && *p <= '9') || *p == '_')) {
                cJSON_Delete(body);
                Http_Respond_Error(resp, 400, "Event id must contain only letters, digits, and underscores");
                return;
            }
        }

        if (acap_event_is_system(id)) {
            cJSON_Delete(body);
            Http_Respond_Error(resp, 409, "Cannot overwrite a system event");
            return;
        }

        cJSON* events = Files_Read(USER_EVENTS_FILE);
        if (!events) events = cJSON_CreateArray();

        /* Check for duplicate across both system and user events */
        cJSON* system_evs = Files_Read(SYSTEM_EVENTS_FILE);
        if (system_evs) {
            cJSON* existing;
            cJSON_ArrayForEach(existing, system_evs) {
                const char* eid = cJSON_GetStringValue(cJSON_GetObjectItem(existing, "id"));
                if (eid && strcmp(eid, id) == 0) {
                    cJSON_Delete(system_evs); cJSON_Delete(events); cJSON_Delete(body);
                    Http_Respond_Error(resp, 409, "Event id already exists");
                    return;
                }
            }
            cJSON_Delete(system_evs);
        }
        {
            cJSON* existing;
            cJSON_ArrayForEach(existing, events) {
                const char* eid = cJSON_GetStringValue(cJSON_GetObjectItem(existing, "id"));
                if (eid && strcmp(eid, id) == 0) {
                    cJSON_Delete(events); cJSON_Delete(body);
                    Http_Respond_Error(resp, 409, "Event id already exists");
                    return;
                }
            }
        }

        cJSON* data_in = cJSON_GetObjectItem(body, "data");
        if (data_in && !cJSON_IsArray(data_in)) {
            cJSON_Delete(events); cJSON_Delete(body);
            Http_Respond_Error(resp, 400, "'data' must be an array of {\"name\",\"type\"}");
            return;
        }
        if (cJSON_GetArraySize(data_in) > 10) {
            cJSON_Delete(events); cJSON_Delete(body);
            Http_Respond_Error(resp, 400, "An event can have at most 10 data fields");
            return;
        }
        {
            cJSON* f;
            cJSON_ArrayForEach(f, data_in) {
                const char* fname = cJSON_GetStringValue(cJSON_GetObjectItem(f, "name"));
                const char* ftype = cJSON_GetStringValue(cJSON_GetObjectItem(f, "type"));
                int name_ok = fname && *fname && strlen(fname) < 64 &&
                              strcmp(fname, "state") != 0 && strcmp(fname, "value") != 0;
                for (const char* p = fname; name_ok && *p; p++)
                    if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                          (*p >= '0' && *p <= '9') || *p == '_')) name_ok = 0;
                int type_ok = ftype && (!strcasecmp(ftype, "string") || !strcasecmp(ftype, "int") ||
                                        !strcasecmp(ftype, "double") || !strcasecmp(ftype, "bool"));
                if (!name_ok || !type_ok) {
                    cJSON_Delete(events); cJSON_Delete(body);
                    Http_Respond_Error(resp, 400,
                        "Each data field needs a name (letters, digits, underscores; not 'state' or 'value') "
                        "and a type of string, int, double or bool");
                    return;
                }
            }
        }

        /* Build event entry — always prefix the display name */
        int is_stateful = cJSON_IsTrue(cJSON_GetObjectItem(body, "state"));
        cJSON* entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "id",   id);
        char prefixed_name[256];
        if (name && *name) {
            if (strncmp(name, "Event Engine: ", 14) == 0)
                snprintf(prefixed_name, sizeof(prefixed_name), "%s", name);
            else
                snprintf(prefixed_name, sizeof(prefixed_name), "Event Engine: %s", name);
        } else {
            snprintf(prefixed_name, sizeof(prefixed_name), "Event Engine: %s", id);
        }
        cJSON_AddStringToObject(entry, "name", prefixed_name);
        cJSON_AddBoolToObject(entry, "state", is_stateful);
        cJSON_AddBoolToObject(entry, "show",  1);

        if (data_in && cJSON_IsArray(data_in))
            cJSON_AddItemToObject(entry, "data", cJSON_Duplicate(data_in, 1));
        else
            cJSON_AddItemToObject(entry, "data", cJSON_CreateArray());

        if (!AxEvents_Declare(entry)) {
            cJSON_Delete(entry);
            cJSON_Delete(events);
            cJSON_Delete(body);
            Http_Respond_Error(resp, 500, "Failed to register event with ACAP SDK");
            return;
        }

        cJSON* response_entry = cJSON_Duplicate(entry, 1);
        cJSON_AddItemToArray(events, entry);
        Files_Write(USER_EVENTS_FILE, events);
        cJSON_Delete(events);
        cJSON_Delete(body);

        Http_Respond_JSON(resp, response_entry);
        cJSON_Delete(response_entry);
        return;
    }

    if (strcmp(method, "DELETE") == 0) {
        char* id = Http_Param(req, "id");
        if (!id || !*id) {
            if (id) free(id);
            Http_Respond_Error(resp, 400, "Missing 'id' parameter");
            return;
        }
        if (acap_event_is_system(id)) {
            free(id);
            Http_Respond_Error(resp, 403, "Cannot delete a system event");
            return;
        }

        cJSON* events = Files_Read(USER_EVENTS_FILE);
        if (!events) {
            free(id);
            Http_Respond_Error(resp, 404, "Event not found");
            return;
        }

        int found = 0, idx = 0;
        cJSON* item;
        cJSON_ArrayForEach(item, events) {
            const char* eid = cJSON_GetStringValue(cJSON_GetObjectItem(item, "id"));
            if (eid && strcmp(eid, id) == 0) { found = 1; break; }
            idx++;
        }

        if (!found) {
            free(id);
            cJSON_Delete(events);
            Http_Respond_Error(resp, 404, "Event not found");
            return;
        }

        cJSON_DeleteItemFromArray(events, idx);
        AxEvents_Undeclare(id);
        Files_Write(USER_EVENTS_FILE, events);
        free(id);
        cJSON_Delete(events);
        Http_Respond_Text(resp, "OK");
        return;
    }

    Http_Respond_Error(resp, 405, "Method not allowed");
}

/* When an entry last happened: a repeated system message counts from its
 * latest repeat. */
static double latest_ts(cJSON* e) {
    cJSON* last = cJSON_GetObjectItem(e, "last_timestamp");
    if (cJSON_IsNumber(last)) return last->valuedouble;
    cJSON* ts = cJSON_GetObjectItem(e, "timestamp");
    return cJSON_IsNumber(ts) ? ts->valuedouble : 0;
}

/* Merge two newest-first arrays into one newest-first array of at most limit
 * entries. Takes ownership of both. */
static cJSON* merge_newest_first(cJSON* a, cJSON* b, int limit) {
    cJSON* out = cJSON_CreateArray();
    cJSON* x = a ? a->child : NULL;
    cJSON* y = b ? b->child : NULL;
    for (int n = 0; (x || y) && n < limit; n++) {
        double tx = x ? latest_ts(x) : -1;
        double ty = y ? latest_ts(y) : -1;
        cJSON* pick = (x && (!y || tx >= ty)) ? x : y;
        if (pick == x) x = x->next; else y = y->next;
        cJSON_AddItemToArray(out, cJSON_Duplicate(pick, 1));
    }
    cJSON_Delete(a);
    cJSON_Delete(b);
    return out;
}

/*=====================================================
 * GET/DELETE /local/acap_event_engine/events
 *   ?rule=ID      entries of one rule
 *   ?system=1     rule and system entries, newest first
 *   ?system=only  system entries only
 *=====================================================*/
static void HTTP_Events(HttpResponse* resp, const HttpRequest* req) {
    const char* method = get_method(req);

    if (strcmp(method, "DELETE") == 0) {
        EventLog_Clear();
        EventLog_Persist();
        cJSON* ok = cJSON_CreateObject();
        cJSON_AddBoolToObject(ok, "success", 1);
        Http_Respond_JSON(resp, ok);
        cJSON_Delete(ok);
        return;
    }

    int limit = 50;
    char* limit_str = Http_Param(req, "limit");
    if (limit_str) { limit = atoi(limit_str); free(limit_str); }
    if (limit <= 0 || limit > EVENT_LOG_SIZE) limit = 50;

    char* rule_id = Http_Param(req, "rule");
    char* system = Http_Param(req, "system");
    int with_system = system && *system && strcmp(system, "0") != 0;
    int system_only = system && strcmp(system, "only") == 0;
    free(system);
    cJSON* result;
    if (rule_id && *rule_id) {
        result = EventLog_Get_For_Rule(rule_id, limit);
    } else if (system_only) {
        result = EventLog_Get_System(limit);
    } else if (with_system) {
        result = merge_newest_first(EventLog_Get_Recent(limit), EventLog_Get_System(limit), limit);
    } else {
        result = EventLog_Get_Recent(limit);
    }
    if (rule_id) free(rule_id);

    Http_Respond_JSON(resp, result);
    cJSON_Delete(result);
}

/*=====================================================
 * GET /local/acap_event_engine/engine
 *=====================================================*/
static void HTTP_Status(HttpResponse* resp, const HttpRequest* req) {
    (void)req;
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "uptime",         Device_Uptime());
    cJSON_AddNumberToObject(obj, "rules_total",    RuleEngine_Count());
    cJSON_AddNumberToObject(obj, "rules_enabled",  RuleEngine_Count_Enabled());
    cJSON_AddNumberToObject(obj, "events_today",   EventLog_Count_Today());
    cJSON_AddNumberToObject(obj, "stream_clients", AlertStream_Client_Count());
    cJSON_AddBoolToObject(obj,   "stream_enabled", AlertStream_Is_Enabled());
    cJSON_AddStringToObject(obj, "time",           Device_ISOTime());
    cJSON_AddStringToObject(obj, "engine_version", app_version());

    cJSON* mqtt_st = MQTT_Status();
    cJSON_AddItemToObject(obj, "mqtt", mqtt_st);

    cJSON_AddItemToObject(obj, "sparkplug", Sparkplug_Status());

    cJSON* dev = cJSON_AddObjectToObject(obj, "device");
    const char* dp;
    dp = Device_Prop("serial");   cJSON_AddStringToObject(dev, "serial",   dp ? dp : "");
    dp = Device_Prop("model");    cJSON_AddStringToObject(dev, "model",    dp ? dp : "");
    dp = Device_Prop("IPv4");     cJSON_AddStringToObject(dev, "ip",       dp ? dp : "");
    dp = Device_Prop("firmware"); cJSON_AddStringToObject(dev, "firmware", dp ? dp : "");

    Http_Respond_JSON(resp, obj);
    cJSON_Delete(obj);
}

/*=====================================================
 * GET /local/acap_event_engine/sparkplug
 * Edge node session state plus the declared metrics and their current values
 *=====================================================*/
static void HTTP_Sparkplug(HttpResponse* resp, const HttpRequest* req) {
    (void)req;
    cJSON* obj = Sparkplug_Status();
    cJSON_AddItemToObject(obj, "metrics", Sparkplug_Metrics());
    Http_Respond_JSON(resp, obj);
    cJSON_Delete(obj);
}

static void HTTP_GPS(HttpResponse* resp, const HttpRequest* req) {
    const char* method = get_method(req);
    if (!method) {
        Http_Respond_Error(resp, 400, "Invalid Request Method");
        return;
    }
    if (strcmp(method, "GET") != 0) {
        Http_Respond_Error(resp, 405, "Method not allowed");
        return;
    }
    cJSON* status = Gps_Status_JSON();
    Http_Respond_JSON(resp, status);
    cJSON_Delete(status);
}

/*=====================================================
 * POST /local/acap_event_engine/fire
 * Manual rule fire or webhook dispatch
 *=====================================================*/
static void HTTP_Fire(HttpResponse* resp, const HttpRequest* req) {
    const char* method = get_method(req);

    if (strcmp(method, "POST") != 0) {
        Http_Respond_Error(resp, 405, "POST required");
        return;
    }

    cJSON* body = get_body_json(req);

    /* Webhook mode: ?token=TOKEN or body.token */
    char* token_param = Http_Param(req, "token");
    const char* token = token_param;
    if (!token && body) token = cJSON_GetStringValue(cJSON_GetObjectItem(body, "token"));

    if (token) {
        if (strlen(token) > 120) {
            if (token_param) free(token_param);
            if (body) cJSON_Delete(body);
            Http_Respond_Error(resp, 400, "Token too long (max 120 characters)");
            return;
        }
        cJSON* payload = body ? cJSON_GetObjectItem(body, "payload") : NULL;
        int fired = RuleEngine_Dispatch_Webhook(token, payload);
        if (token_param) free(token_param);
        if (body) cJSON_Delete(body);
        cJSON* result = cJSON_CreateObject();
        cJSON_AddNumberToObject(result, "rules_fired", fired);
        Http_Respond_JSON(resp, result);
        cJSON_Delete(result);
        return;
    }
    if (token_param) free(token_param);

    /* Manual fire mode: body.id */
    const char* id = body ? cJSON_GetStringValue(cJSON_GetObjectItem(body, "id")) : NULL;
    if (!id) {
        if (body) cJSON_Delete(body);
        Http_Respond_Error(resp, 400, "Missing 'id' or 'token' in request");
        return;
    }

    cJSON* trigger_data = body ? cJSON_GetObjectItem(body, "trigger_data") : NULL;
    int ok = RuleEngine_Fire(id, trigger_data);
    if (body) cJSON_Delete(body);

    if (!ok) { Http_Respond_Error(resp, 404, "Rule not found"); return; }
    Http_Respond_Text(resp, "OK");
}

/*=====================================================
 * POST /local/acap_event_engine/remote-caps
 * Proxy VAPIX capability queries to a remote Axis device.
 * Body: { "host":"IP", "user":"root", "pass":"pass", "https":false, "query":"<query>" }
 *   query: ptz|audio|siren|privacy|guardtour|acap|param|allparams|aoa|
 *          vapix_events|paging
 * Returns the parsed capability list as a JSON array.
 *=====================================================*/

static size_t rc_write_cb(void* ptr, size_t sz, size_t n, void* ud) {
    char** buf = (char**)ud;
    size_t add = sz * n;
    size_t cur = *buf ? strlen(*buf) : 0;
    char* nb = realloc(*buf, cur + add + 1);
    if (!nb) return 0;
    memcpy(nb + cur, ptr, add);
    nb[cur + add] = '\0';
    *buf = nb;
    return add;
}

/* Strips an https:// prefix; Axis devices use self-signed certs, so skip verification. */
static int rc_scheme(CURL* curl, const char** host) {
    if (strncmp(*host, "https://", 8) != 0) {
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_DIGEST);
        return 0;
    }
    *host += 8;
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    /* AXIS OS 12 offers only Basic over HTTPS; never allow Basic over plain HTTP. */
    curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_DIGEST | CURLAUTH_BASIC);
    return 1;
}

static char* rc_get(const char* host, const char* user, const char* pass, const char* path) {
    CURL* curl = curl_easy_init();
    if (!curl) return NULL;
    int https = rc_scheme(curl, &host);
    char url[512];
    snprintf(url, sizeof(url), https ? "https://%s%s" : "http://%s%s", host, path);
    char userpwd[512];
    snprintf(userpwd, sizeof(userpwd), "%s:%s", user, pass);
    char* resp = NULL;
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_USERPWD, userpwd);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, rc_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    CURLcode res = curl_easy_perform(curl);
    curl_easy_cleanup(curl);
    explicit_bzero(userpwd, sizeof(userpwd));
    if (res != CURLE_OK) { free(resp); return NULL; }
    return resp;
}

static char* rc_post(const char* host, const char* user, const char* pass,
                     const char* path, const char* body) {
    CURL* curl = curl_easy_init();
    if (!curl) return NULL;
    int https = rc_scheme(curl, &host);
    char url[512];
    snprintf(url, sizeof(url), https ? "https://%s%s" : "http://%s%s", host, path);
    char userpwd[512];
    snprintf(userpwd, sizeof(userpwd), "%s:%s", user, pass);
    char* resp = NULL;
    struct curl_slist* hdrs = curl_slist_append(NULL, "Content-Type: application/json");
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_USERPWD, userpwd);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, rc_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    CURLcode res = curl_easy_perform(curl);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    explicit_bzero(userpwd, sizeof(userpwd));
    if (res != CURLE_OK) { free(resp); return NULL; }
    return resp;
}

static char* rc_post_soap(const char* host, const char* user, const char* pass,
                          const char* path, const char* body) {
    CURL* curl = curl_easy_init();
    if (!curl) return NULL;
    int https = rc_scheme(curl, &host);
    char url[512];
    snprintf(url, sizeof(url), https ? "https://%s%s" : "http://%s%s", host, path);
    char userpwd[512];
    snprintf(userpwd, sizeof(userpwd), "%s:%s", user, pass);
    char* resp = NULL;
    struct curl_slist* hdrs = curl_slist_append(NULL, "Content-Type: application/soap+xml; charset=utf-8");
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_USERPWD, userpwd);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, rc_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    CURLcode res = curl_easy_perform(curl);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    explicit_bzero(userpwd, sizeof(userpwd));
    if (res != CURLE_OK) { free(resp); return NULL; }
    return resp;
}

static void HTTP_RemoteCaps(HttpResponse* resp, const HttpRequest* req) {
    if (strcmp(get_method(req), "POST") != 0) {
        Http_Respond_Error(resp, 405, "POST required");
        return;
    }
    cJSON* body = get_body_json(req);
    if (!body) { Http_Respond_Error(resp, 400, "Invalid JSON"); return; }

    const char* host  = cJSON_GetStringValue(cJSON_GetObjectItem(body, "host"));
    const char* user  = cJSON_GetStringValue(cJSON_GetObjectItem(body, "user"));
    const char* pass  = cJSON_GetStringValue(cJSON_GetObjectItem(body, "pass"));
    const char* query = cJSON_GetStringValue(cJSON_GetObjectItem(body, "query"));

    if (!host || !host[0] || !query || !query[0]) {
        cJSON_Delete(body);
        Http_Respond_Error(resp, 400, "Missing host or query");
        return;
    }
    if (!user) user = "";
    if (!pass) pass = "";

    char https_host[192];
    if (cJSON_IsTrue(cJSON_GetObjectItem(body, "https")) && strncmp(host, "https://", 8) != 0) {
        snprintf(https_host, sizeof(https_host), "https://%s", host);
        host = https_host;
    }

    cJSON* result = cJSON_CreateArray();

    if (strcmp(query, "ptz") == 0) {
        char* raw = rc_get(host, user, pass, "/axis-cgi/com/ptz.cgi?query=presetposall");
        if (raw) {
            char* strtok_save10 = NULL;
            char* line = strtok_r(raw, "\n", &strtok_save10);
            cJSON* cur_ch = NULL;
            while (line) {
                int ch = 0;
                if (sscanf(line, "Preset Positions for camera %d", &ch) == 1) {
                    cur_ch = cJSON_CreateObject();
                    cJSON_AddNumberToObject(cur_ch, "channel", ch);
                    cJSON* presets = cJSON_AddArrayToObject(cur_ch, "presets");
                    (void)presets;
                    cJSON_AddItemToArray(result, cur_ch);
                } else if (cur_ch) {
                    char pname[256];
                    if (sscanf(line, "presetposno%*d=%255[^\r\n]", pname) == 1) {
                        cJSON* presets = cJSON_GetObjectItem(cur_ch, "presets");
                        if (presets) cJSON_AddItemToArray(presets, cJSON_CreateString(pname));
                    }
                }
                line = strtok_r(NULL, "\n", &strtok_save10);
            }
            free(raw);
        }
    } else if (strcmp(query, "audio") == 0) {
        char* raw = rc_get(host, user, pass, "/axis-cgi/param.cgi?action=list&group=MediaClip");
        if (raw) {
            cJSON* byid = cJSON_CreateObject();
            char* strtok_save11 = NULL;
            char* line = strtok_r(raw, "\n", &strtok_save11);
            while (line) {
                char key[32], prop[32], val[256];
                if (sscanf(line, "root.MediaClip.%31[^.].%31[^=]=%255[^\r\n]", key, prop, val) == 3) {
                    cJSON* obj = cJSON_GetObjectItem(byid, key);
                    if (!obj) { obj = cJSON_CreateObject(); cJSON_AddItemToObject(byid, key, obj); cJSON_AddStringToObject(obj, "id", key + 1); }
                    if (strcmp(prop, "Name") == 0) cJSON_AddStringToObject(obj, "name", val);
                    if (strcmp(prop, "Type") == 0) cJSON_AddStringToObject(obj, "type", val);
                }
                line = strtok_r(NULL, "\n", &strtok_save11);
            }
            free(raw);
            cJSON* child;
            cJSON_ArrayForEach(child, byid) {
                const char* t = cJSON_GetStringValue(cJSON_GetObjectItem(child, "type"));
                const char* n = cJSON_GetStringValue(cJSON_GetObjectItem(child, "name"));
                if (t && strcmp(t, "audio") == 0 && n && n[0])
                    cJSON_AddItemToArray(result, cJSON_Duplicate(child, 1));
            }
            cJSON_Delete(byid);
        }
    } else if (strcmp(query, "siren") == 0) {
        char* raw = rc_post(host, user, pass, "/axis-cgi/siren_and_light.cgi",
                            "{\"apiVersion\":\"1.0\",\"method\":\"getProfiles\"}");
        if (raw) {
            cJSON* root_j = cJSON_Parse(raw); free(raw);
            if (root_j) {
                cJSON* profiles = cJSON_GetObjectItem(cJSON_GetObjectItem(root_j, "data"), "profiles");
                if (profiles && cJSON_IsArray(profiles)) {
                    cJSON* p;
                    cJSON_ArrayForEach(p, profiles) {
                        const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(p, "name"));
                        if (name) { cJSON* item = cJSON_CreateObject(); cJSON_AddStringToObject(item, "name", name); cJSON_AddItemToArray(result, item); }
                    }
                }
                cJSON_Delete(root_j);
            }
        }
    } else if (strcmp(query, "privacy") == 0) {
        char* raw = rc_get(host, user, pass, "/axis-cgi/privacymask.cgi?query=listpxjson");
        if (raw) {
            cJSON* root_j = cJSON_Parse(raw); free(raw);
            if (root_j) {
                cJSON* list = cJSON_GetObjectItem(root_j, "listpx");
                if (list && cJSON_IsArray(list)) {
                    cJSON* m;
                    cJSON_ArrayForEach(m, list) {
                        const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(m, "name"));
                        if (name) { cJSON* item = cJSON_CreateObject(); cJSON_AddStringToObject(item, "name", name); cJSON_AddItemToArray(result, item); }
                    }
                }
                cJSON_Delete(root_j);
            }
        }
    } else if (strcmp(query, "guardtour") == 0) {
        char* raw = rc_get(host, user, pass, "/axis-cgi/param.cgi?action=list&group=GuardTour");
        if (raw) {
            char* strtok_save12 = NULL;
            char* line = strtok_r(raw, "\n", &strtok_save12);
            while (line) {
                int gid; char gname[256];
                if (sscanf(line, "root.GuardTour.G%d.Name=%255[^\r\n]", &gid, gname) == 2 && gname[0]) {
                    cJSON* item = cJSON_CreateObject();
                    cJSON_AddNumberToObject(item, "id", gid);
                    cJSON_AddStringToObject(item, "name", gname);
                    cJSON_AddItemToArray(result, item);
                }
                line = strtok_r(NULL, "\n", &strtok_save12);
            }
            free(raw);
        }
    } else if (strcmp(query, "acap") == 0) {
        char* raw = rc_get(host, user, pass, "/axis-cgi/applications/list.cgi");
        if (raw) {
            /* Parse minimal XML: <application Name="..." NiceName="..." ...> */
            char* p = raw;
            while ((p = strstr(p, "<application")) != NULL) {
                char pkg[128] = "", nice[128] = "";
                char* name_a = strstr(p, "Name=\"");
                char* nice_a = strstr(p, "NiceName=\"");
                char* end_a  = strchr(p, '>');
                if (end_a && name_a && name_a < end_a) {
                    name_a += 6;
                    char* eq = strchr(name_a, '"');
                    if (eq) { size_t l = (size_t)(eq - name_a); if (l < sizeof(pkg)) { memcpy(pkg, name_a, l); pkg[l] = '\0'; } }
                }
                if (end_a && nice_a && nice_a < end_a) {
                    nice_a += 10;
                    char* eq = strchr(nice_a, '"');
                    if (eq) { size_t l = (size_t)(eq - nice_a); if (l < sizeof(nice)) { memcpy(nice, nice_a, l); nice[l] = '\0'; } }
                }
                if (pkg[0]) {
                    cJSON* item = cJSON_CreateObject();
                    cJSON_AddStringToObject(item, "package", pkg);
                    cJSON_AddStringToObject(item, "niceName", nice[0] ? nice : pkg);
                    cJSON_AddItemToArray(result, item);
                }
                p++;
            }
            free(raw);
        }
    } else if (strcmp(query, "param") == 0) {
        const char* param_name = cJSON_GetStringValue(cJSON_GetObjectItem(body, "param_name"));
        if (!param_name || !param_name[0]) {
            cJSON_Delete(result);
            cJSON_Delete(body);
            Http_Respond_Error(resp, 400, "Missing param_name");
            return;
        }
        char full_param[256];
        if (strncmp(param_name, "root.", 5) == 0)
            snprintf(full_param, sizeof(full_param), "%s", param_name);
        else
            snprintf(full_param, sizeof(full_param), "root.%s", param_name);

        char req[512];
        snprintf(req, sizeof(req), "/axis-cgi/param.cgi?action=list&group=%s", full_param);
        char* raw = rc_get(host, user, pass, req);
        char currentVal[512] = "";
        if (raw) {
            char* eq = strchr(raw, '=');
            if (eq) {
                char* nl = strchr(eq + 1, '\n');
                if (nl) *nl = '\0';
                char* v = eq + 1;
                size_t l = strlen(v);
                if (l > 0 && v[l-1] == '\r') v[l-1] = '\0';
                snprintf(currentVal, sizeof(currentVal), "%s", v);
            }
            free(raw);
        }

        char def_req[512];
        snprintf(def_req, sizeof(def_req),
                 "/axis-cgi/param.cgi?action=listdefinitions&group=%s&type=all&listformat=xmlschema",
                 full_param);
        char* def_raw = rc_get(host, user, pass, def_req);

        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "currentValue", currentVal);

        cJSON* enum_arr = cJSON_AddArrayToObject(item, "enumValues");
        char   defValueStr[128] = "";
        if (def_raw) {
            /* Extract enum entries: value="X" patterns inside <entry ...> tags */
            char* p = def_raw;
            while ((p = strstr(p, "<entry")) != NULL) {
                char ev[128] = "", nv[128] = "";
                char* val_a  = strstr(p, "value=\"");
                char* nice_a = strstr(p, "niceValue=\"");
                char* end_a  = strchr(p, '>');
                if (end_a && val_a && val_a < end_a) {
                    val_a += 7;
                    char* q = strchr(val_a, '"');
                    if (q && (q - val_a) < (int)sizeof(ev) - 1) {
                        strncpy(ev, val_a, q - val_a);
                        ev[q - val_a] = '\0';
                    }
                }
                if (end_a && nice_a && nice_a < end_a) {
                    nice_a += 11;
                    char* q = strchr(nice_a, '"');
                    if (q && (q - nice_a) < (int)sizeof(nv) - 1) {
                        strncpy(nv, nice_a, q - nice_a);
                        nv[q - nice_a] = '\0';
                    }
                }
                if (ev[0]) {
                    cJSON* e = cJSON_CreateObject();
                    cJSON_AddStringToObject(e, "value", ev);
                    cJSON_AddStringToObject(e, "label", nv[0] ? nv : ev);
                    cJSON_AddItemToArray(enum_arr, e);
                }
                p++;
            }
            /* Extract default value from <parameter ... value="..." */
            char* param_tag = strstr(def_raw, "<parameter ");
            if (param_tag) {
                char* def_a = strstr(param_tag, "value=\"");
                char* end_t = strchr(param_tag, '>');
                if (def_a && end_t && def_a < end_t) {
                    def_a += 7;
                    char* q = strchr(def_a, '"');
                    if (q && (q - def_a) < (int)sizeof(defValueStr) - 1) {
                        strncpy(defValueStr, def_a, q - def_a);
                        defValueStr[q - def_a] = '\0';
                    }
                }
            }
            free(def_raw);
        }
        cJSON_AddStringToObject(item, "defaultValue", defValueStr);
        cJSON_AddItemToArray(result, item);

    } else if (strcmp(query, "allparams") == 0) {
        /* Return all parameter names from the remote device for datalist autocomplete */
        char* raw = rc_get(host, user, pass, "/axis-cgi/param.cgi?action=list");
        if (raw) {
            char* strtok_save13 = NULL;
            char* line = strtok_r(raw, "\n", &strtok_save13);
            while (line) {
                char* eq = strchr(line, '=');
                if (eq && eq > line) {
                    int len = (int)(eq - line);
                    char name[512];
                    if (len < (int)sizeof(name)) {
                        strncpy(name, line, len);
                        name[len] = '\0';
                        int l2 = len;
                        while (l2 > 0 && (name[l2-1] == '\r' || name[l2-1] == ' ')) name[--l2] = '\0';
                        if (name[0]) {
                            cJSON* it = cJSON_CreateObject();
                            cJSON_AddStringToObject(it, "name", name);
                            cJSON_AddItemToArray(result, it);
                        }
                    }
                }
                line = strtok_r(NULL, "\n", &strtok_save13);
            }
            free(raw);
        }

    } else if (strcmp(query, "aoa") == 0) {
        char* raw = rc_post(host, user, pass,
                            "/local/objectanalytics/control.cgi",
                            "{\"apiVersion\":\"1.0\",\"method\":\"getConfiguration\"}");
        if (raw) {
            cJSON* root_j = cJSON_Parse(raw); free(raw);
            if (root_j) {
                cJSON* data_j = cJSON_GetObjectItem(root_j, "data");
                cJSON* scenarios = data_j ? cJSON_GetObjectItem(data_j, "scenarios") : NULL;
                if (scenarios && cJSON_IsArray(scenarios)) {
                    cJSON* s;
                    cJSON_ArrayForEach(s, scenarios) {
                        cJSON* id_j    = cJSON_GetObjectItem(s, "id");
                        cJSON* name_j  = cJSON_GetObjectItem(s, "name");
                        cJSON* type_j  = cJSON_GetObjectItem(s, "type");
                        if (!id_j) continue;
                        cJSON* item = cJSON_CreateObject();
                        cJSON_AddNumberToObject(item, "id",   id_j->valuedouble);
                        const char* sname = name_j ? cJSON_GetStringValue(name_j) : NULL;
                        const char* stype = type_j ? cJSON_GetStringValue(type_j) : NULL;
                        cJSON_AddStringToObject(item, "name", sname ? sname : "");
                        cJSON_AddStringToObject(item, "type", stype ? stype : "");
                        cJSON_AddItemToArray(result, item);
                    }
                }
                cJSON_Delete(root_j);
            }
        }

    } else if (strcmp(query, "vapix_events") == 0) {
        /* Returns [{soap: "<raw XML>"}] so the UI parses it with the same
         * parseVapixEventCatalog() it uses for the local catalog. */
        const char* soap_body =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<soap:Envelope xmlns:soap=\"http://www.w3.org/2003/05/soap-envelope\""
            " xmlns:tev=\"http://www.onvif.org/ver10/events/wsdl\">"
            "<soap:Body><tev:GetEventProperties/></soap:Body></soap:Envelope>";
        char* raw = rc_post_soap(host, user, pass, "/vapix/services", soap_body);
        if (raw) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "soap", raw);
            cJSON_AddItemToArray(result, item);
            free(raw);
        }

    } else if (strcmp(query, "paging") == 0) {
        /* Fetch paging-console actions and pages from a remote device.
         * Returns [{ "actions": [...], "pages": [...] }]. */
        cJSON* paging = cJSON_CreateObject();
        cJSON* actions_arr = cJSON_AddArrayToObject(paging, "actions");
        cJSON* pages_arr   = cJSON_AddArrayToObject(paging, "pages");

        char* raw_a = rc_get(host, user, pass, "/config/rest/paging-console-actions/v1/actions");
        if (raw_a) {
            cJSON* ja = cJSON_Parse(raw_a); free(raw_a);
            if (ja) {
                cJSON* da = cJSON_GetObjectItem(ja, "data");
                if (!da) da = ja;
                if (cJSON_IsArray(da)) {
                    cJSON* item;
                    cJSON_ArrayForEach(item, da) {
                        const char* id = cJSON_GetStringValue(cJSON_GetObjectItem(item, "id"));
                        const char* lbl = cJSON_GetStringValue(cJSON_GetObjectItem(item, "label"));
                        const char* desc = cJSON_GetStringValue(cJSON_GetObjectItem(item, "description"));
                        const char* tp = cJSON_GetStringValue(cJSON_GetObjectItem(item, "type"));
                        if (!id) continue;
                        cJSON* o = cJSON_CreateObject();
                        cJSON_AddStringToObject(o, "id", id);
                        cJSON_AddStringToObject(o, "label", lbl ? lbl : (desc ? desc : (tp ? tp : id)));
                        cJSON_AddItemToArray(actions_arr, o);
                    }
                }
                cJSON_Delete(ja);
            }
        }

        char* raw_p = rc_get(host, user, pass, "/config/rest/paging-console-button-layout/v1/pages");
        if (raw_p) {
            cJSON* jp = cJSON_Parse(raw_p); free(raw_p);
            if (jp) {
                cJSON* dp = cJSON_GetObjectItem(jp, "data");
                if (!dp) dp = jp;
                if (cJSON_IsArray(dp)) {
                    int pi = 0;
                    cJSON* item;
                    cJSON_ArrayForEach(item, dp) {
                        const char* pid = cJSON_GetStringValue(cJSON_GetObjectItem(item, "id"));
                        if (!pid && cJSON_IsString(item)) pid = item->valuestring;
                        if (!pid) continue;
                        cJSON* o = cJSON_CreateObject();
                        cJSON_AddStringToObject(o, "id", pid);
                        char pname[32]; snprintf(pname, sizeof(pname), "Page %d", ++pi);
                        cJSON_AddStringToObject(o, "name", pname);
                        cJSON_AddItemToArray(pages_arr, o);
                    }
                }
                cJSON_Delete(jp);
            }
        }

        cJSON_AddItemToArray(result, paging);

    } else {
        cJSON_Delete(result);
        cJSON_Delete(body);
        Http_Respond_Error(resp, 400, "Unknown query type");
        return;
    }

    cJSON_Delete(body);
    Http_Respond_JSON(resp, result);
    cJSON_Delete(result);
}

/*=====================================================
 * GET /local/acap_event_engine/aoa
 * Returns list of configured AOA scenarios (id, name, type)
 * by proxying getConfiguration to objectanalytics/control.cgi
 *=====================================================*/
static void HTTP_AOA(HttpResponse* resp, const HttpRequest* req) {
    (void)req;
    const char* body = "{\"apiVersion\":\"1.0\",\"method\":\"getConfiguration\"}";
    /* Only fills the editor's scenario list, so AOA being absent (404) or
     * stopped is not worth a log line every time the editor opens. */
    long code = 0;
    char* raw = Vapix_Post_Path_Raw("/local/objectanalytics/control.cgi", body, &code);
    if (!raw || code < 200 || code >= 300) {
        free(raw);
        Http_Respond_JSON(resp, cJSON_CreateArray());
        return;
    }
    cJSON* root = cJSON_Parse(raw);
    free(raw);
    if (!root) {
        Http_Respond_Error(resp, 502, "Invalid AOA response");
        return;
    }

    cJSON* arr = cJSON_CreateArray();
    cJSON* data = cJSON_GetObjectItem(root, "data");
    cJSON* scenarios = data ? cJSON_GetObjectItem(data, "scenarios") : NULL;
    if (scenarios && cJSON_IsArray(scenarios)) {
        cJSON* s;
        cJSON_ArrayForEach(s, scenarios) {
            cJSON* id_j   = cJSON_GetObjectItem(s, "id");
            cJSON* name_j = cJSON_GetObjectItem(s, "name");
            cJSON* type_j = cJSON_GetObjectItem(s, "type");
            if (!id_j) continue;
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id",   id_j->valuedouble);
            cJSON_AddStringToObject(item, "name", name_j ? name_j->valuestring : "");
            cJSON_AddStringToObject(item, "type", type_j ? type_j->valuestring : "");
            cJSON_AddItemToArray(arr, item);
        }
    }
    cJSON_Delete(root);
    Http_Respond_JSON(resp, arr);
    cJSON_Delete(arr);
}

/*=====================================================
 * GET/POST/DELETE /local/acap_event_engine/variables
 *=====================================================*/
static void HTTP_Variables(HttpResponse* resp, const HttpRequest* req) {
    const char* method = get_method(req);

    if (strcmp(method, "GET") == 0) {
        char* detail = Http_Param(req, "detail");
        cJSON* vars = (detail && *detail && strcmp(detail, "0") != 0) ? Variables_List_Detail() : Variables_List();
        free(detail);
        Http_Respond_JSON(resp, vars);
        cJSON_Delete(vars);

    } else if (strcmp(method, "POST") == 0) {
        cJSON* body = get_body_json(req);
        if (!body) { Http_Respond_Error(resp, 400, "Invalid JSON"); return; }
        const char* name  = cJSON_GetStringValue(cJSON_GetObjectItem(body, "name"));
        const char* value = cJSON_GetStringValue(cJSON_GetObjectItem(body, "value"));
        cJSON* is_counter = cJSON_GetObjectItem(body, "is_counter");
        cJSON* persistent = cJSON_GetObjectItem(body, "persistent");
        cJSON* initial_j  = cJSON_GetObjectItem(body, "initial");
        if (!name || !*name) { cJSON_Delete(body); Http_Respond_Error(resp, 400, "Missing name"); return; }
        if (persistent && !cJSON_IsBool(persistent)) {
            cJSON_Delete(body); Http_Respond_Error(resp, 400, "'persistent' must be true or false"); return;
        }
        char initial_buf[64];
        const char* initial = NULL;
        if (cJSON_IsString(initial_j)) initial = initial_j->valuestring;
        else if (cJSON_IsNumber(initial_j)) { snprintf(initial_buf, sizeof(initial_buf), "%g", initial_j->valuedouble); initial = initial_buf; }
        else if (initial_j && !cJSON_IsNull(initial_j)) {
            cJSON_Delete(body); Http_Respond_Error(resp, 400, "'initial' must be a string or number"); return;
        }
        /* Options first, so a new variable created with a value keeps that value. */
        if (persistent || initial)
            Variables_Set_Options(name, persistent ? (cJSON_IsTrue(persistent) ? 1 : 0) : -1, initial);
        if (is_counter && cJSON_IsTrue(is_counter)) {
            double v = value ? atof(value) : 0.0;
            Counter_Set(name, v);
        } else if (value) {
            Variables_Set(name, value);
        }
        cJSON_Delete(body);
        Http_Respond_Text(resp, "OK");

    } else if (strcmp(method, "DELETE") == 0) {
        char* name = Http_Param(req, "name");
        if (!name || !*name) {
            if (name) free(name);
            Http_Respond_Error(resp, 400, "Missing name parameter");
            return;
        }
        Variables_Delete(name);
        free(name);
        Http_Respond_Text(resp, "OK");

    } else {
        Http_Respond_Error(resp, 405, "Method not allowed");
    }
}

/*=====================================================
 * TLS profiles: GET/POST/DELETE /local/acap_event_engine/certs
 *
 * GET /certs                - profiles (certificate details, never keys) with
 *                             the rules and settings that use each one
 * POST /certs               - create or update {name, ca, cert, key, passphrase, insecure}
 *                             omitted parts are kept, "" removes a part
 * DELETE /certs?name=NAME   - delete, refused (409) while something uses it
 *=====================================================*/
static int json_uses_profile(cJSON* node, const char* name) {
    if (!node) return 0;
    if (node->string && strcmp(node->string, "tls_profile") == 0 &&
        cJSON_IsString(node) && strcmp(node->valuestring, name) == 0)
        return 1;
    cJSON* child;
    cJSON_ArrayForEach(child, node)
        if (json_uses_profile(child, name)) return 1;
    return 0;
}

/* Array of {type:"rule",id,name} / {type:"mqtt"|"smtp",name} that reference the profile */
static cJSON* profile_users(const char* name) {
    cJSON* users = cJSON_CreateArray();
    cJSON* list = RuleEngine_List();
    cJSON* r;
    cJSON_ArrayForEach(r, list) {
        const char* id = cJSON_GetStringValue(cJSON_GetObjectItem(r, "id"));
        cJSON* full = id ? RuleEngine_Get(id) : NULL;
        if (full && (json_uses_profile(cJSON_GetObjectItem(full, "actions"), name) ||
                     json_uses_profile(cJSON_GetObjectItem(full, "conditions"), name))) {
            cJSON* u = cJSON_CreateObject();
            cJSON_AddStringToObject(u, "type", "rule");
            cJSON_AddStringToObject(u, "id", id);
            const char* rn = cJSON_GetStringValue(cJSON_GetObjectItem(full, "name"));
            cJSON_AddStringToObject(u, "name", rn ? rn : id);
            cJSON_AddItemToArray(users, u);
        }
        cJSON_Delete(full);
    }
    cJSON_Delete(list);

    cJSON* settings = Settings_Get();
    static const struct { const char* key; const char* label; } svc[] = {
        { "mqtt", "MQTT broker settings" }, { "smtp", "Email (SMTP) settings" },
    };
    for (size_t i = 0; i < sizeof(svc) / sizeof(svc[0]); i++) {
        cJSON* sc = settings ? cJSON_GetObjectItem(settings, svc[i].key) : NULL;
        const char* sp = sc ? cJSON_GetStringValue(cJSON_GetObjectItem(sc, "tls_profile")) : NULL;
        if (sp && strcmp(sp, name) == 0) {
            cJSON* u = cJSON_CreateObject();
            cJSON_AddStringToObject(u, "type", svc[i].key);
            cJSON_AddStringToObject(u, "name", svc[i].label);
            cJSON_AddItemToArray(users, u);
        }
    }
    return users;
}

static gboolean check_certificate_expiry(gpointer user_data) {
    (void)user_data;
    cJSON* warnings = Certs_Expiry_Warnings(30);
    cJSON* w;
    cJSON_ArrayForEach(w, warnings)
        EventLog_System("certs", "warning", "%s", w->valuestring);
    cJSON_Delete(warnings);
    return G_SOURCE_CONTINUE;
}

static void HTTP_Certs(HttpResponse* resp, const HttpRequest* req) {
    const char* method = get_method(req);

    if (strcmp(method, "GET") == 0) {
        cJSON* list = Certs_List();
        cJSON* p;
        cJSON_ArrayForEach(p, list) {
            const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(p, "name"));
            cJSON_AddItemToObject(p, "used_by", profile_users(name ? name : ""));
        }
        Http_Respond_JSON(resp, list);
        cJSON_Delete(list);

    } else if (strcmp(method, "POST") == 0) {
        cJSON* body = get_body_json(req);
        if (!body) {
            Http_Wipe_Body(req);
            Http_Respond_Error(resp, 400, "Invalid JSON");
            return;
        }
        char err[256] = "";
        int ok = Certs_Save(body, err, sizeof(err));
        /* Keys and passphrases are no longer needed. A key can also arrive inside
         * the certificate field, so wipe every string except the name. */
        cJSON* item;
        cJSON_ArrayForEach(item, body)
            if (cJSON_IsString(item) && item->string && strcmp(item->string, "name") != 0)
                explicit_bzero(item->valuestring, strlen(item->valuestring));
        Http_Wipe_Body(req);
        if (!ok) {
            cJSON_Delete(body);
            Http_Respond_Error(resp, 400, err);
            return;
        }
        const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(body, "name"));
        EventLog_System("certs", "info", "TLS profile '%s' saved", name);
        MQTT_TLS_Profile_Changed(name);
        cJSON* saved = Certs_Get(name);
        cJSON_Delete(body);
        if (saved) {
            Http_Respond_JSON(resp, saved);
            cJSON_Delete(saved);
        } else {
            Http_Respond_Text(resp, "OK");
        }

    } else if (strcmp(method, "DELETE") == 0) {
        char* name = Http_Param(req, "name");
        if (!name || !*name) {
            free(name);
            Http_Respond_Error(resp, 400, "Missing name parameter");
            return;
        }
        if (!Certs_Exists(name)) {
            free(name);
            Http_Respond_Error(resp, 404, "No such TLS profile");
            return;
        }
        cJSON* users = profile_users(name);
        if (cJSON_GetArraySize(users) > 0) {
            char msg[512];
            size_t off = (size_t)snprintf(msg, sizeof(msg), "TLS profile '%s' is used by ", name);
            int i = 0;
            cJSON* u;
            cJSON_ArrayForEach(u, users) {
                const char* type = cJSON_GetStringValue(cJSON_GetObjectItem(u, "type"));
                const char* un = cJSON_GetStringValue(cJSON_GetObjectItem(u, "name"));
                if (off < sizeof(msg))
                    off += (size_t)snprintf(msg + off, sizeof(msg) - off, "%s%s%s%s", i++ ? ", " : "",
                                            strcmp(type, "rule") == 0 ? "rule '" : "", un,
                                            strcmp(type, "rule") == 0 ? "'" : "");
            }
            if (off < sizeof(msg))
                snprintf(msg + off, sizeof(msg) - off, ". Choose another profile there first.");
            cJSON_Delete(users);
            free(name);
            Http_Respond_Error(resp, 409, msg);
            return;
        }
        cJSON_Delete(users);
        Certs_Delete(name);
        EventLog_System("certs", "info", "TLS profile '%s' deleted", name);
        free(name);
        Http_Respond_Text(resp, "OK");

    } else {
        Http_Respond_Error(resp, 405, "Method not allowed");
    }
}

/*=====================================================
 * Signal handler
 *=====================================================*/
static gboolean Signal_Handler(gpointer user_data) {
    (void)user_data;
    LOG("Received SIGTERM, shutting down");
    if (main_loop && g_main_loop_is_running(main_loop))
        g_main_loop_quit(main_loop);
    return G_SOURCE_REMOVE;
}

/*=====================================================
 * main
 *=====================================================*/
int main(void) {
    openlog(APP_PACKAGE, LOG_PID | LOG_CONS, LOG_USER);
    srand((unsigned)time(NULL));

    LOG("------ Starting %s ------", APP_PACKAGE);

    /* First, before any library installs GLib's signal handler: a SIGTERM
     * that arrives during startup (AXIS OS restarts the app right after an
     * install) then waits on this source and stops the app as soon as the
     * main loop runs. Created later, it missed such a signal, and the app ran
     * on until systemd killed it 90 s later. */
    main_loop = g_main_loop_new(NULL, FALSE);
    GSource* sig = g_unix_signal_source_new(SIGTERM);
    if (sig) {
        g_source_set_callback(sig, Signal_Handler, NULL, NULL);
        g_source_attach(sig, NULL);
        g_source_unref(sig);
    }

    Files_Init(APP_PACKAGE);

    /* Before anything else can log a warning, so this boot's entries follow
     * the saved ones. */
    EventLog_Init();
    EventLog_Load();

    manifest = Files_Read("manifest.json");
    EventLog_System("engine", "info", "Event Engine %s started", app_version());

    Vapix_Init();
    Device_Init(APP_PACKAGE);
    const char* app_name = manifest_setup("appName");
    AxEvents_Init(app_name ? app_name : APP_PACKAGE, manifest_setup("friendlyName"));
    cJSON* settings = Settings_Init(on_settings_changed);

    {
        char tls_dir[512];
        snprintf(tls_dir, sizeof(tls_dir), "%slocaldata/tls", Files_AppPath());
        Certs_Init(tls_dir);
        check_certificate_expiry(NULL);
        g_timeout_add_seconds(12 * 3600, check_certificate_expiry, NULL);
    }

    cJSON* eng_cfg = cJSON_GetObjectItem(settings, "engine");
    if (eng_cfg) apply_proxy_config(eng_cfg);

    AxEvents_Set_Callback(Event_Callback);

    Variables_Init();
    {
        char summary[1024];
        Variables_Startup_Summary(summary, sizeof(summary));
        EventLog_System("variables", "info", "%s", summary);
    }

    /* Sparkplug B edge node — registers the MQTT state callback that publishes
     * the birth certificate, so it must exist before the worker thread starts. */
    Sparkplug_Init();
    Sparkplug_Set_Command_Callback(sparkplug_command_cb);

    /* MQTT — must init before RuleEngine so subscriptions can be set up */
    {
        MQTT_Config mc;
        memset(&mc, 0, sizeof(mc));
        fill_mqtt_config(cJSON_GetObjectItem(settings, "mqtt"), &mc);
        MQTT_Init(&mc, mqtt_message_cb, NULL);
    }

    Sparkplug_Configure(cJSON_GetObjectItem(settings, "sparkplug"));

    Settings_Set_Secrets_Hook(settings_secrets_hook);
    scrub_saved_settings(settings);

    RuleEngine_Init();
    Gps_Init(cJSON_GetObjectItem(settings, "gps"), Triggers_On_GPS_Update);

    AlertStream_Init();

    /* Re-register any user-created ACAP events saved in localdata */
    {
        cJSON* user_evs = Files_Read(USER_EVENTS_FILE);
        if (user_evs) {
            cJSON* ev;
            cJSON_ArrayForEach(ev, user_evs) AxEvents_Declare(ev);
            cJSON_Delete(user_evs);
        }
    }

    /* "settings" is served by settings.c. */
    Http_Node("engine",    HTTP_Status);
    Http_Node("rules",     HTTP_Rules);
    Http_Node("triggers",  HTTP_Triggers);
    Http_Node("actions",   HTTP_Actions);
    Http_Node("acapevents", HTTP_AcapEvents);
    Http_Node("events",    HTTP_Events);
    Http_Node("fire",      HTTP_Fire);
    Http_Node("variables", HTTP_Variables);
    Http_Node("aoa",        HTTP_AOA);
    Http_Node("remote-caps", HTTP_RemoteCaps);
    Http_Node("sparkplug",  HTTP_Sparkplug);
    Http_Node("gps",        HTTP_GPS);
    Http_Node("certs",      HTTP_Certs);
    Http_Start(APP_PACKAGE, HTTP_PORT);

    g_timeout_add_seconds(1, Engine_Tick, NULL);

    AxEvents_Fire_State("EngineReady", 1);

    LOG("Event Engine running — %d rules loaded", RuleEngine_Count());
    g_main_loop_run(main_loop);

    LOG("Shutting down %s", APP_PACKAGE);
    AxEvents_Stopping();
    /* First, so no request runs against the modules being stopped. */
    Http_Stop();
    /* Rule work runs on worker threads: let the running jobs finish (a
     * request waits at most its timeout) before their modules stop. */
    Runner_Stop();
    AxEvents_Fire_State("EngineReady", 0);
    Actions_IoFlash_Stop_All();
    Actions_Overlay_Cleanup();
    AlertStream_Cleanup();
    Gps_Cleanup();
    RuleEngine_Cleanup();
    Sparkplug_Cleanup();
    MQTT_Cleanup();
    EventLog_Cleanup();
    Variables_Cleanup();
    AxEvents_Cleanup();
    cJSON_Delete(manifest);
    g_main_loop_unref(main_loop);
    closelog();
    return EXIT_SUCCESS;
}
