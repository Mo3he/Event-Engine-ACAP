#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <syslog.h>
#include <glib.h>
#include <curl/curl.h>
#include <time.h>
#include <errno.h>
#include <math.h>

#include "actions.h"
#include "triggers.h"
#include "variables.h"
#include "gps.h"
#include "overlay_dynamic.h"
#include "mqtt_client.h"
#include "sparkplug.h"
#include "event_log.h"
#include "rule_engine.h"
#include "modbus_codec.h"
#include "modbus_pool.h"
#include "certs.h"
#include "../files.h"
#include "../device.h"
#include "../vapix.h"
#include "../axevents.h"
#include "../settings.h"
#include "runner.h"

#define LOG(fmt, args...)      syslog(LOG_INFO,    "actions: " fmt, ## args)
#define LOG_WARN(fmt, args...) EventLog_Syslog(LOG_WARNING, "actions", fmt, ## args)

/* LOG_ACTION_ERR: logs to syslog, writes to event log for the current rule, and
 * captures into g_action_error so the test endpoint can return it to the UI.
 * Per thread: rules fire on other threads than the test endpoint, and one
 * rule's failure must not become another action's result. */
static __thread char        g_action_error[512] = "";
static __thread const char* g_current_rule_id = NULL;

static void action_error_setf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_action_error, sizeof(g_action_error), fmt, ap);
    va_end(ap);
    if (g_current_rule_id)
        EventLog_Set_Action_Error(g_current_rule_id, g_action_error);
}

#define LOG_ACTION_ERR(fmt, args...) do { \
    syslog(LOG_WARNING, "actions: " fmt, ## args); \
    action_error_setf(fmt, ## args); \
} while(0)

const char* Actions_Get_Last_Error(void) {
    return g_action_error[0] ? g_action_error : NULL;
}

static char g_socks5_proxy[256] = "";

static GMutex proxy_lock;

void Actions_Set_Proxy(const char* proxy) {
    g_mutex_lock(&proxy_lock);
    snprintf(g_socks5_proxy, sizeof(g_socks5_proxy), "%s", proxy ? proxy : "");
    g_mutex_unlock(&proxy_lock);
}

/* Actions run on several threads; curl copies the string. */
static void curl_apply_proxy(CURL* curl) {
    g_mutex_lock(&proxy_lock);
    if (g_socks5_proxy[0]) {
        curl_easy_setopt(curl, CURLOPT_PROXY, g_socks5_proxy);
        curl_easy_setopt(curl, CURLOPT_PROXYTYPE, (long)CURLPROXY_SOCKS5_HOSTNAME);
    }
    g_mutex_unlock(&proxy_lock);
}

extern void RuleEngine_Dispatch_RuleFired(const char* rule_id);

/* Forward declarations needed by while_active_undo (defined later in this file) */
static void overlay_clear(int kind, const char* host, int camera, const char* name, const char* why);
static void overlay_init(void);
static char* remote_vapix_post(const char* host, const char* user, const char* pass, const char* cgi, const char* body);
static char* remote_vapix_get(const char* host, const char* user, const char* pass, const char* cgi_and_query);
static char* remote_vapix_post_path(const char* host, const char* user, const char* pass, const char* path, const char* body);
static char* remote_vapix_put_path(const char* host, const char* user, const char* pass, const char* path, const char* body);
static char* remote_vapix_get_path(const char* host, const char* user, const char* pass, const char* path);
static int   stop_active_recordings_from_xml(const char* xml, const char* remote_host, const char* remote_user, const char* remote_pass);
static gboolean recording_stop_timeout_cb(gpointer user_data);
static int   resolve_clip_id(const char* clip_name);
static int   recording_host_uses_continuous(const char* host, const char* user, const char* pass);
static void  recording_stop_id(const char* host, const char* user, const char* pass, const char* id);
static void  io_flash_stop_rule(const char* rule_id);
static int   continuous_remove_ours(const char* host, const char* user, const char* pass, const char* diskid);

/* Global recording ID table — maps diskid → recording_id for active recordings.
 * Populated on every start regardless of while_active so that explicit "stop"
 * actions in separate rules can find the right recording ID. */
#define MAX_ACTIVE_RECORDINGS 8
static struct {
    char host[128];        /* empty = local device */
    char diskid[64];
    char recording_id[64];
} active_recordings[MAX_ACTIVE_RECORDINGS];
static int active_recording_count = 0;

/* Rules run on several threads (runner.c): state_lock guards the active
 * recordings and while_active tables. It is never held over a request. */
static GMutex state_lock;

static void active_recording_store(const char* host, const char* diskid, const char* recording_id) {
    const char* h = host ? host : "";
    g_mutex_lock(&state_lock);
    for (int i = 0; i < active_recording_count; i++) {
        if (strcmp(active_recordings[i].host, h) == 0 &&
            strcmp(active_recordings[i].diskid, diskid) == 0) {
            snprintf(active_recordings[i].recording_id, 64, "%s", recording_id);
            g_mutex_unlock(&state_lock);
            return;
        }
    }
    if (active_recording_count < MAX_ACTIVE_RECORDINGS) {
        snprintf(active_recordings[active_recording_count].host,         128, "%s", h);
        snprintf(active_recordings[active_recording_count].diskid,        64, "%s", diskid);
        snprintf(active_recordings[active_recording_count].recording_id,  64, "%s", recording_id);
        active_recording_count++;
    }
    g_mutex_unlock(&state_lock);
}

static void active_recording_remove(const char* host, const char* diskid) {
    const char* h = host ? host : "";
    g_mutex_lock(&state_lock);
    for (int i = 0; i < active_recording_count; i++) {
        if (strcmp(active_recordings[i].host, h) == 0 &&
            strcmp(active_recordings[i].diskid, diskid) == 0) {
            active_recordings[i] = active_recordings[--active_recording_count];
            break;
        }
    }
    g_mutex_unlock(&state_lock);
}

static void active_recording_remove_by_id(const char* recording_id) {
    g_mutex_lock(&state_lock);
    for (int i = 0; i < active_recording_count; i++) {
        if (strcmp(active_recordings[i].recording_id, recording_id) == 0) {
            active_recordings[i] = active_recordings[--active_recording_count];
            break;
        }
    }
    g_mutex_unlock(&state_lock);
}

/* Generic "while_active" tracking — one entry per active rule/action pair */
#define MAX_WHILE_ACTIVE 64
#define IO_OUT_MAX_PORTS 16
typedef struct { int port; int closed; } IoOutPort; /* 1-based port, 1 = closed (active) */
static void io_output_body(char* body, size_t sz, const IoOutPort* ps, int n);
typedef struct {
    char rule_id[64];
    char atype[24];        /* "siren_light", "recording", "overlay_text", "io_output", "io_flash", "speaker_display", "audio_clip" */
    char siren_profile[128];
    int  overlay_channel;
    char overlay_name[64];
    int  io_port;          /* first port, for logging */
    int  io_n;             /* io_output: ports to restore and their original states */
    IoOutPort io_restore[IO_OUT_MAX_PORTS];
    char recording_id[64]; /* legacy recording ID or continuous-recording profile number */
    char clip_name[128];   /* audio clip name for audio_clip while_active stop */
    char remote_host[128]; /* empty = local device */
    char remote_user[64];
    char remote_pass[128];
} WhileActiveEntry;
static WhileActiveEntry while_active_entries[MAX_WHILE_ACTIVE];
static int while_active_count = 0;

/* Register a while_active entry, replacing any existing one for the same rule and action type */
static void while_active_register(WhileActiveEntry* e) {
    g_mutex_lock(&state_lock);
    for (int i = 0; i < while_active_count; i++) {
        WhileActiveEntry* x = &while_active_entries[i];
        /* A rule may drive several overlays; each keeps its own undo entry. */
        int other_overlay = (strcmp(e->atype, "overlay_text") == 0 || strcmp(e->atype, "overlay_image") == 0) &&
            (x->overlay_channel != e->overlay_channel ||
             strcmp(x->overlay_name, e->overlay_name) != 0 ||
             strcmp(x->remote_host, e->remote_host) != 0);
        if (strcmp(x->rule_id, e->rule_id) == 0 &&
            strcmp(x->atype,   e->atype)   == 0 && !other_overlay) {
            while_active_entries[i] = *e;
            g_mutex_unlock(&state_lock);
            return;
        }
    }
    int full = while_active_count >= MAX_WHILE_ACTIVE;
    if (!full)
        while_active_entries[while_active_count++] = *e;
    g_mutex_unlock(&state_lock);
    if (full)
        LOG_WARN("while_active table full (%d) — undo action will not be registered for rule %s", MAX_WHILE_ACTIVE, e->rule_id);
}

static void while_active_undo(WhileActiveEntry* e) {
    int is_remote = (e->remote_host[0] != '\0');
    if (strcmp(e->atype, "siren_light") == 0) {
        cJSON* req = cJSON_CreateObject();
        cJSON_AddStringToObject(req, "apiVersion", "1.0");
        cJSON_AddStringToObject(req, "method", "stop");
        cJSON* p = cJSON_AddObjectToObject(req, "params");
        cJSON_AddStringToObject(p, "profile", e->siren_profile);
        char* body = cJSON_PrintUnformatted(req); cJSON_Delete(req);
        char* resp = is_remote
            ? remote_vapix_post(e->remote_host, e->remote_user, e->remote_pass, "siren_and_light.cgi", body)
            : Vapix_Post("siren_and_light.cgi", body);
        free(body); if (resp) free(resp);
        LOG("while_active: stopped siren '%s' for rule %s", e->siren_profile, e->rule_id);
    } else if (strcmp(e->atype, "recording") == 0) {
        /* Stop exactly our recording via its stored handle (see recording_stop_id). */
        if (e->recording_id[0]) {
            recording_stop_id(is_remote ? e->remote_host : NULL,
                              e->remote_user, e->remote_pass, e->recording_id);
            active_recording_remove_by_id(e->recording_id);
            LOG("while_active: stopped recording %s for rule %s", e->recording_id, e->rule_id);
        } else {
            LOG_WARN("while_active: no recording_id stored for rule %s", e->rule_id);
        }
    } else if (strcmp(e->atype, "overlay_text") == 0 || strcmp(e->atype, "overlay_image") == 0) {
        overlay_clear(strcmp(e->atype, "overlay_image") == 0, e->remote_host, e->overlay_channel,
                      e->overlay_name, "trigger no longer active");
        LOG("while_active: cleared overlay '%s' ch%d for rule %s",
            e->overlay_name[0] ? e->overlay_name : "(default)", e->overlay_channel, e->rule_id);
    } else if (strcmp(e->atype, "io_output") == 0) {
        char body[1024];
        io_output_body(body, sizeof(body), e->io_restore, e->io_n);
        char* resp = is_remote
            ? remote_vapix_post(e->remote_host, e->remote_user, e->remote_pass,
                                "io/portmanagement.cgi", body)
            : Vapix_Post("io/portmanagement.cgi", body);
        if (resp) free(resp);
        LOG("while_active: restored I/O output(s) from port %d for rule %s", e->io_port, e->rule_id);
    } else if (strcmp(e->atype, "io_flash") == 0) {
        io_flash_stop_rule(e->rule_id);
        LOG("while_active: stopped I/O flash for rule %s", e->rule_id);
    } else if (strcmp(e->atype, "speaker_display") == 0) {
        char* resp = is_remote
            ? remote_vapix_post_path(e->remote_host, e->remote_user, e->remote_pass,
                                     "/config/rest/speaker-display-notification/v1/stop", "{\"data\":{}}")
            : Vapix_Post_Path("/config/rest/speaker-display-notification/v1/stop", "{\"data\":{}}");
        if (resp) free(resp);
        LOG("while_active: stopped speaker display for rule %s", e->rule_id);
    } else if (strcmp(e->atype, "audio_clip") == 0) {
        char req[256];
        int stop_id = resolve_clip_id(e->clip_name);
        if (stop_id >= 0)
            snprintf(req, sizeof(req), "mediaclip.cgi?action=stop&clip=%d", stop_id);
        else
            snprintf(req, sizeof(req), "mediaclip.cgi?action=stop&clip=%s", e->clip_name);
        char* resp = is_remote
            ? remote_vapix_get(e->remote_host, e->remote_user, e->remote_pass, req)
            : Vapix_Get(req);
        if (resp) free(resp);
        LOG("while_active: stopped audio clip '%s' for rule %s", e->clip_name, e->rule_id);
    }
}

/* On the rule's lane: take the rule's entries out, then undo them (requests)
 * without the lock. */
static void while_active_undo_rule(gpointer data) {
    const char* rule_id = data;
    WhileActiveEntry* undo = NULL;
    int n = 0;
    g_mutex_lock(&state_lock);
    for (int i = 0; i < while_active_count; ) {
        if (strcmp(while_active_entries[i].rule_id, rule_id) == 0) {
            undo = realloc(undo, (size_t)(n + 1) * sizeof(*undo));
            undo[n++] = while_active_entries[i];
            while_active_entries[i] = while_active_entries[--while_active_count];
        } else {
            i++;
        }
    }
    g_mutex_unlock(&state_lock);
    for (int i = 0; i < n; i++)
        while_active_undo(&undo[i]);
    free(undo);
}

void Actions_Stop_Active_Siren(const char* rule_id) {
    if (!rule_id) return;
    /* Undo every while_active action for this rule; called when the backing trigger goes inactive. */
    Runner_Post(rule_id, while_active_undo_rule, g_strdup(rule_id), g_free);
}

void Actions_ForEach_Active_Siren(int (*cb)(const char* rule_id, void* userdata), void* userdata) {
    char (*ids)[64] = NULL;
    int n = 0;
    g_mutex_lock(&state_lock);
    if (while_active_count > 0)
        ids = calloc((size_t)while_active_count, sizeof(*ids));
    for (int i = 0; ids && i < while_active_count; i++) {
        int seen = 0;
        for (int j = 0; j < n; j++)
            if (strcmp(ids[j], while_active_entries[i].rule_id) == 0) seen = 1;
        if (!seen) g_strlcpy(ids[n++], while_active_entries[i].rule_id, sizeof(ids[0]));
    }
    g_mutex_unlock(&state_lock);
    for (int i = 0; i < n; i++)
        if (!cb(ids[i], userdata))
            Actions_Stop_Active_Siren(ids[i]);
    free(ids);
}

void Actions_Init(void) {
    while_active_count = 0;
    overlay_init();
}

/*-----------------------------------------------------
 * Template engine
 *
 * Replaces {{key}} tokens in tmpl.
 * Supported tokens:
 *   {{timestamp}}        ISO-8601 timestamp
 *   {{date}}             YYYY-MM-DD
 *   {{time}}             HH:MM:SS
 *   {{camera.name}}      device model
 *   {{camera.serial}}    device serial
 *   {{camera.ip}}        device IPv4
 *   {{trigger.KEY}}      individual key from trigger_data (e.g. {{trigger.AverageTemp}})
 *   {{trigger_json}}     all trigger data as a compact JSON object
 *   {{var.NAME}}         variable value
 *   {{counter.NAME}}     counter value
 *   {{gps.KEY}}          latest GPS field (e.g. latitude, speed_kmh, heading)
 * Any variable may end in |N (round to N decimals) or |xml (escape & < > " ').
 *-----------------------------------------------------*/
/* Large enough for a full-resolution snapshot in base64 plus the rest of a body */
#define MAX_TEMPLATE_OUTPUT (2 * 1024 * 1024)

/* Escape the five XML special characters. Returns malloc'd string or NULL. */
static char* xml_escape(const char* s) {
    size_t n = 0;
    for (const char* p = s; *p; p++) {
        switch (*p) {
            case '&': n += 5; break;
            case '<': case '>': n += 4; break;
            case '"': case '\'': n += 6; break;
            default: n++;
        }
    }
    char* out = malloc(n + 1);
    if (!out) return NULL;
    char* o = out;
    for (const char* p = s; *p; p++) {
        switch (*p) {
            case '&':  memcpy(o, "&amp;", 5);  o += 5; break;
            case '<':  memcpy(o, "&lt;", 4);   o += 4; break;
            case '>':  memcpy(o, "&gt;", 4);   o += 4; break;
            case '"':  memcpy(o, "&quot;", 6); o += 6; break;
            case '\'': memcpy(o, "&apos;", 6); o += 6; break;
            default:   *o++ = *p;
        }
    }
    *o = '\0';
    return out;
}

/* How values substituted into a template are escaped. URL mode percent-encodes
 * so a '+' (timezone offset) is not decoded as a space by form-urlencoded
 * servers. InfluxDB line protocol escapes per element: measurement (comma,
 * space), tag key/value (comma, =, space), and quoted field strings (" and \). */
enum { TPL_ESC_NONE, TPL_ESC_URL, TPL_ESC_INFLUX_MEASUREMENT, TPL_ESC_INFLUX_TAG,
       TPL_ESC_INFLUX_STRING };

static char* backslash_escape(const char* s, const char* specials) {
    size_t n = 0;
    for (const char* p = s; *p; p++) n += strchr(specials, *p) ? 2 : 1;
    char* out = malloc(n + 1);
    if (!out) return NULL;
    char* o = out;
    for (const char* p = s; *p; p++) {
        if (strchr(specials, *p)) *o++ = '\\';
        *o++ = *p;
    }
    *o = '\0';
    return out;
}

static char* expand_template_impl(const char* tmpl, cJSON* trigger_data, int escape_mode) {
    if (!tmpl) return strdup("");

    gps_snapshot_t gps;
    Gps_Get_Snapshot(&gps);
    int gps_valid = gps.enabled && gps.fresh && gps.fix.has_fix && gps.fix.has_position;

    size_t out_cap = strlen(tmpl) * 2 + 256;
    char* out = malloc(out_cap);
    if (!out) return strdup(tmpl);
    out[0] = '\0';
    size_t out_len = 0;

    const char* p = tmpl;
    while (*p) {
        if (p[0] == '{' && p[1] == '{') {
            const char* end = strstr(p + 2, "}}");
            if (!end) { /* no closing — copy rest literally */
                size_t rem = strlen(p);
                if (out_len + rem + 1 > out_cap) {
                    out_cap = out_len + rem + 256;
                    out = realloc(out, out_cap);
                }
                memcpy(out + out_len, p, rem);
                out_len += rem;
                out[out_len] = '\0';
                break;
            }
            size_t key_len = end - (p + 2);
            char key[128] = "";
            if (key_len < sizeof(key)) {
                memcpy(key, p + 2, key_len);
                key[key_len] = '\0';
            }

            /* Split optional |N decimal format or |xml escape specifier BEFORE lookup.
             * e.g. "trigger.Temperature|2" → key="trigger.Temperature", dp=2 */
            int has_fmt = 0;
            int xml_esc = 0;
            int dp = 0;
            char* pipe = strchr(key, '|');
            if (pipe) {
                *pipe = '\0';
                if (strcmp(pipe + 1, "xml") == 0) {
                    xml_esc = 1;
                } else {
                    dp = atoi(pipe + 1);
                    if (dp < 0) dp = 0;
                    if (dp > 15) dp = 15;
                    has_fmt = 1;
                }
            }

            const char* replacement = NULL;
            char  tmp[256];
            char* dyn_replacement = NULL; /* malloc'd; freed after copying */

            if (strcmp(key, "timestamp") == 0) {
                replacement = Device_ISOTime();
            } else if (strcmp(key, "date") == 0) {
                replacement = Device_Date();
            } else if (strcmp(key, "time") == 0) {
                replacement = Device_Time();
            } else if (strcmp(key, "camera.name") == 0) {
                replacement = Device_Prop("model");
            } else if (strcmp(key, "camera.serial") == 0) {
                replacement = Device_Prop("serial");
            } else if (strcmp(key, "camera.ip") == 0) {
                replacement = Device_Prop("IPv4");
            } else if (strncmp(key, "trigger.", 8) == 0 && trigger_data) {
                cJSON* v = cJSON_GetObjectItem(trigger_data, key + 8);
                if (v) {
                    if (cJSON_IsString(v)) replacement = v->valuestring;
                    else { cJSON_PrintPreallocated(v, tmp, sizeof(tmp), 0); replacement = tmp; }
                }
            } else if (strcmp(key, "trigger_json") == 0 && trigger_data) {
                /* Serialize the full trigger data object, dropping the internal "type" key */
                cJSON* copy = cJSON_Duplicate(trigger_data, 1);
                if (copy) {
                    cJSON_DeleteItemFromObject(copy, "type");
                    dyn_replacement = cJSON_PrintUnformatted(copy);
                    cJSON_Delete(copy);
                    if (dyn_replacement) replacement = dyn_replacement;
                }
            } else if (strncmp(key, "gps.", 4) == 0) {
                const char* field = key + 4;
                if (strcmp(field, "age") == 0 || strcmp(field, "age_seconds") == 0) {
                    if (gps.age_seconds >= 0.0) {
                        snprintf(tmp, sizeof(tmp), "%.1f", gps.age_seconds);
                        replacement = tmp;
                    } else replacement = "--";
                } else if (!gps_valid) {
                    replacement = "--";
                } else if (strcmp(field, "lat") == 0 || strcmp(field, "latitude") == 0) {
                    snprintf(tmp, sizeof(tmp), "%.6f", gps.fix.latitude);
                    replacement = tmp;
                } else if (strcmp(field, "lon") == 0 || strcmp(field, "longitude") == 0) {
                    snprintf(tmp, sizeof(tmp), "%.6f", gps.fix.longitude);
                    replacement = tmp;
                } else if (strcmp(field, "speed_kmh") == 0) {
                    if (gps.fix.has_speed) { snprintf(tmp, sizeof(tmp), "%.1f", gps.fix.speed_kmh); replacement = tmp; }
                    else replacement = "--";
                } else if (strcmp(field, "speed_mph") == 0) {
                    if (gps.fix.has_speed) { snprintf(tmp, sizeof(tmp), "%.1f", gps.fix.speed_kmh / 1.609344); replacement = tmp; }
                    else replacement = "--";
                } else if (strcmp(field, "speed_knots") == 0) {
                    if (gps.fix.has_speed) { snprintf(tmp, sizeof(tmp), "%.1f", gps.fix.speed_knots); replacement = tmp; }
                    else replacement = "--";
                } else if (strcmp(field, "speed_mps") == 0) {
                    if (gps.fix.has_speed) { snprintf(tmp, sizeof(tmp), "%.1f", gps.fix.speed_kmh / 3.6); replacement = tmp; }
                    else replacement = "--";
                } else if (strcmp(field, "heading") == 0) {
                    if (gps.fix.has_heading) { snprintf(tmp, sizeof(tmp), "%.0f", gps.fix.heading); replacement = tmp; }
                    else replacement = "--";
                } else if (strcmp(field, "heading_cardinal") == 0) {
                    static const char* const cardinal[] = {
                        "N", "NNE", "NE", "ENE", "E", "ESE", "SE", "SSE",
                        "S", "SSW", "SW", "WSW", "W", "WNW", "NW", "NNW"
                    };
                    replacement = gps.fix.has_heading
                        ? cardinal[((int)floor((gps.fix.heading + 11.25) / 22.5)) % 16]
                        : "--";
                } else if (strcmp(field, "altitude_m") == 0) {
                    if (gps.fix.has_altitude) { snprintf(tmp, sizeof(tmp), "%.1f", gps.fix.altitude_m); replacement = tmp; }
                    else replacement = "--";
                } else if (strcmp(field, "satellites") == 0) {
                    snprintf(tmp, sizeof(tmp), "%d", gps.fix.satellites);
                    replacement = tmp;
                } else if (strcmp(field, "fix_quality") == 0) {
                    snprintf(tmp, sizeof(tmp), "%d", gps.fix.fix_quality);
                    replacement = tmp;
                } else if (strcmp(field, "fix") == 0) {
                    replacement = gps.fix.fix_quality >= 4 ? "rtk"
                                : gps.fix.fix_quality == 2 ? "dgps"
                                : gps.fix.fix_quality > 0 ? "fix" : "valid";
                } else if (strcmp(field, "utc") == 0) {
                    replacement = gps.fix.utc;
                } else if (strcmp(field, "date") == 0) {
                    replacement = gps.fix.date;
                } else if (strcmp(field, "has_fix") == 0) {
                    replacement = "true";
                }
            } else if (strncmp(key, "var.", 4) == 0) {
                dyn_replacement = Variables_Get(key + 4);
                if (dyn_replacement) replacement = dyn_replacement;
            } else if (strncmp(key, "counter.", 8) == 0) {
                snprintf(tmp, sizeof(tmp), "%g", Counter_Get(key + 8));
                replacement = tmp;
            }

            if (has_fmt && replacement && replacement[0]) {
                char* endp;
                double numval = strtod(replacement, &endp);
                if (endp != replacement && *endp == '\0') {
                    snprintf(tmp, sizeof(tmp), "%.*f", dp, numval);
                    /* Safe even if dyn_replacement is set: it is freed after the copy below */
                    replacement = tmp;
                }
            }

            if (!replacement) replacement = "";

            char* xml_escaped = NULL;
            if (xml_esc && replacement[0]) {
                xml_escaped = xml_escape(replacement);
                if (xml_escaped) replacement = xml_escaped;
            }

            char* escaped = NULL;
            if (escape_mode == TPL_ESC_URL && replacement[0]) {
                escaped = curl_easy_escape(NULL, replacement, 0);
                if (escaped) replacement = escaped;
            }
            char* bs_escaped = NULL;
            if (replacement[0] && escape_mode >= TPL_ESC_INFLUX_MEASUREMENT) {
                bs_escaped = backslash_escape(replacement,
                    escape_mode == TPL_ESC_INFLUX_MEASUREMENT ? ", " :
                    escape_mode == TPL_ESC_INFLUX_TAG ? ",= " : "\"\\");
                if (bs_escaped) replacement = bs_escaped;
            }

            size_t rlen = strlen(replacement);
            if (out_len + rlen + 1 > MAX_TEMPLATE_OUTPUT) {
                LOG_WARN("template expansion exceeded %d bytes, truncating", MAX_TEMPLATE_OUTPUT);
                curl_free(escaped);
                free(xml_escaped);
                free(bs_escaped);
                free(dyn_replacement);
                break;
            }
            if (out_len + rlen + 1 > out_cap) {
                out_cap = out_len + rlen + 256;
                out = realloc(out, out_cap);
            }
            memcpy(out + out_len, replacement, rlen);
            out_len += rlen;
            out[out_len] = '\0';
            curl_free(escaped);
            free(xml_escaped);
            free(bs_escaped);
            free(dyn_replacement);
            p = end + 2;
        } else {
            if (out_len + 2 > out_cap) {
                out_cap = out_len + 256;
                out = realloc(out, out_cap);
            }
            out[out_len++] = *p++;
            out[out_len]   = '\0';
        }
    }
    return out;
}

char* Actions_Expand_Template(const char* tmpl, cJSON* trigger_data) {
    return expand_template_impl(tmpl, trigger_data, TPL_ESC_NONE);
}

/* URL-safe variant: percent-encodes each substituted value. */
static char* expand_url_template(const char* tmpl, cJSON* trigger_data) {
    return expand_template_impl(tmpl, trigger_data, TPL_ESC_URL);
}

/*-----------------------------------------------------
 * Individual action implementations
 *-----------------------------------------------------*/

static void execute_from(const char* rule_id, cJSON* actions_array,
                         int start_index, cJSON* trigger_data);
static void execute_from_ex(const char* rule_id, cJSON* actions_array,
                            int start_index, cJSON* trigger_data, int alpv_attempt);

/* Base64 encoding for snapshot attachment */
static const char b64_chars[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static char* base64_encode(const unsigned char* data, size_t len) {
    size_t out_len = 4 * ((len + 2) / 3);
    char* out = malloc(out_len + 1);
    if (!out) return NULL;
    size_t i = 0, j = 0;
    while (i < len) {
        unsigned int a = (i < len) ? (unsigned char)data[i++] : 0;
        unsigned int b = (i < len) ? (unsigned char)data[i++] : 0;
        unsigned int c = (i < len) ? (unsigned char)data[i++] : 0;
        unsigned int triple = (a << 16) | (b << 8) | c;
        out[j++] = b64_chars[(triple >> 18) & 0x3F];
        out[j++] = b64_chars[(triple >> 12) & 0x3F];
        out[j++] = b64_chars[(triple >>  6) & 0x3F];
        out[j++] = b64_chars[(triple      ) & 0x3F];
    }
    if (len % 3 >= 1) out[out_len - 1] = '=';
    if (len % 3 == 1) out[out_len - 2] = '=';
    out[out_len] = '\0';
    return out;
}

static char* base64_wrap_lines(const char* b64, size_t line_len) {
    if (!b64 || !line_len) return NULL;
    size_t in_len = strlen(b64);
    size_t lines = (in_len + line_len - 1) / line_len;
    size_t out_len = in_len + (lines * 2) + 1; /* +CRLF per line +NUL */
    char* out = malloc(out_len);
    if (!out) return NULL;

    size_t i = 0, j = 0;
    while (i < in_len) {
        size_t chunk = in_len - i;
        if (chunk > line_len) chunk = line_len;
        memcpy(out + j, b64 + i, chunk);
        j += chunk;
        out[j++] = '\r';
        out[j++] = '\n';
        i += chunk;
    }
    out[j] = '\0';
    return out;
}

/* Some models (e.g. door stations) return black/low-detail JPEGs while the
 * imaging pipeline warms up, so grab 6 frames 200 ms apart and keep the largest. */
static char* capture_snapshot_jpeg_warm_channel(int channel, size_t* out_len) {
    if (out_len) *out_len = 0;

    const int attempts = 6;
    const int delay_us = 200000;
    char* best = NULL;
    size_t best_len = 0;

    for (int i = 0; i < attempts; i++) {
        char endpoint[128];
        snprintf(endpoint, sizeof(endpoint), "jpg/image.cgi?camera=%d&_=%lld", channel,
                 (long long)(g_get_real_time() + i));
        size_t snap_len = 0;
        char* snap = Vapix_Get_Binary(endpoint, &snap_len);
        if (snap && snap_len > 0) {
            if (!best || snap_len > best_len) {
                free(best);
                best = snap;
                best_len = snap_len;
            } else {
                free(snap);
            }
        } else {
            free(snap);
        }
        if (best_len > 60000 && i >= 1) break;
        if (i < attempts - 1) g_usleep(delay_us);
    }

    if (!best) {
        for (int i = 0; i < 2; i++) {
            char endpoint[96];
            snprintf(endpoint, sizeof(endpoint), "jpg/image.cgi?_=%lld",
                     (long long)(g_get_real_time() + i));
            size_t snap_len = 0;
            char* snap = Vapix_Get_Binary(endpoint, &snap_len);
            if (snap && snap_len > 0) {
                if (!best || snap_len > best_len) {
                    free(best);
                    best = snap;
                    best_len = snap_len;
                } else {
                    free(snap);
                }
            } else {
                free(snap);
            }
            if (i < 1) g_usleep(delay_us);
        }
    }

    if (!best || best_len == 0) {
        free(best);
        return NULL;
    }
    if (out_len) *out_len = best_len;
    return best;
}

static char* capture_snapshot_jpeg_warm(size_t* out_len) {
    return capture_snapshot_jpeg_warm_channel(1, out_len);
}

/* Records why a snapshot could not be taken (a recorder has no image.cgi).
 * what is the action for an upload that needs it, or NULL when the message is
 * sent without the picture; a later send failure replaces this error. */
static void snapshot_failed(const char* what) {
    long http = Vapix_Last_HTTP();
    char why[64];
    if (http < 0) snprintf(why, sizeof(why), "no answer from the camera");
    else snprintf(why, sizeof(why), "the camera answered HTTP %ld", http);
    if (what) LOG_ACTION_ERR("%s: could not take a snapshot (%s)", what, why);
    else LOG_ACTION_ERR("sent without the snapshot: could not take one (%s)", why);
}

static cJSON* build_trigger_data_with_snapshot(cJSON* cfg, cJSON* trigger_data) {
    cJSON* snap_j = cJSON_GetObjectItem(cfg, "attach_snapshot");
    if (!snap_j || !cJSON_IsTrue(snap_j)) return NULL;

    size_t snap_len = 0;
    char* snap_raw = capture_snapshot_jpeg_warm(&snap_len);
    if (!snap_raw || snap_len == 0) {
        free(snap_raw);
        snapshot_failed(NULL);
        return NULL;
    }

    char* snap_b64 = base64_encode((unsigned char*)snap_raw, snap_len);
    free(snap_raw);
    if (!snap_b64) return NULL;

    cJSON* td = trigger_data ? cJSON_Duplicate(trigger_data, 1) : cJSON_CreateObject();
    if (td)
        cJSON_AddStringToObject(td, "snapshot_base64", snap_b64);
    free(snap_b64);
    return td;
}

/* http_request */
static size_t curl_discard(void* p, size_t sz, size_t n, void* ud) {
    (void)p; (void)ud; return sz * n;
}

/* One non-blocking attempt to fetch the image AXIS License Plate Verifier saved
 * for a car (ROI_BMP: plate crop, vehicle crop, 480x270 or full frame, per
 * ALPV's "Save full frame" setting). ALPV saves it a few seconds after it first
 * sees the car, so the caller retries. Returns base64 (malloc'd) or NULL and
 * sets *status: 1 = not saved yet (car known), 0 = car not listed yet,
 * -1 = failed. */
static char* alpv_try_image_base64(const char* car_id, int* status) {
    *status = 0;
    char needle[96];
    snprintf(needle, sizeof(needle), "<CAR_ID>%s</CAR_ID>", car_id);

    char* xml = Vapix_Get_Path("/local/fflprapp/events.cgi?limit=30");
    if (!xml) { *status = -1; return NULL; }

    char* hit = strstr(xml, needle);
    if (!hit) { free(xml); return NULL; }
    *status = 1;
    char* evt_end = strstr(hit, "</event>");
    char* roi = strstr(hit, "<ROI_BMP>");
    if (!roi || (evt_end && roi > evt_end)) { free(xml); return NULL; }
    roi += strlen("<ROI_BMP>");
    char* roi_end = strstr(roi, "</ROI_BMP>");
    if (!roi_end || roi_end == roi) { free(xml); return NULL; }

    /* The XML escapes '&' in the relative URL */
    char path[512];
    int n = snprintf(path, sizeof(path), "/local/fflprapp/");
    for (char* p = roi; p < roi_end && n < (int)sizeof(path) - 1; ) {
        if (strncmp(p, "&amp;", 5) == 0) { path[n++] = '&'; p += 5; }
        else path[n++] = *p++;
    }
    path[n] = '\0';
    free(xml);

    size_t len = 0;
    char* img = Vapix_Get_Binary_Path(path, &len);
    if (!img || len == 0) {
        free(img);
        LOG_WARN("alpv image: could not fetch %s", path);
        *status = -1;
        return NULL;
    }
    char* b64 = base64_encode((unsigned char*)img, len);
    free(img);
    return b64;
}

/* Common curl setup: timeout, discard-write, follow-redirects, proxy */
static void curl_apply_base(CURL* curl, long timeout) {
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_discard);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_apply_proxy(curl);
}

/* Apply TLS options to a curl handle: a TLS profile and/or skipping server
 * verification. Returns 0, with the error recorded, when the profile does not
 * exist: the request must not go out without the certificates the user asked for. */
static int curl_apply_tls_opts(CURL* curl, const char* name, int insecure, const char* what) {
    if (insecure) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    if (!name || !name[0]) return 1;
    Certs_Paths cp;
    if (!Certs_Get_Paths(name, &cp)) {
        LOG_ACTION_ERR("%s: TLS profile '%s' does not exist", what, name);
        return 0;
    }
    if (cp.has_ca) {
        /* Only the profile's CAs, not the system bundle */
        curl_easy_setopt(curl, CURLOPT_CAINFO, cp.ca);
        curl_easy_setopt(curl, CURLOPT_CAPATH, NULL);
    }
    if (cp.has_cert) {
        curl_easy_setopt(curl, CURLOPT_SSLCERT, cp.cert);
        curl_easy_setopt(curl, CURLOPT_SSLCERTTYPE, "PEM");
        curl_easy_setopt(curl, CURLOPT_SSLKEY, cp.key);
        curl_easy_setopt(curl, CURLOPT_SSLKEYTYPE, "PEM");
    }
    if (cp.insecure) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    return 1;
}

/* The action's own TLS options: cfg.tls_profile and cfg.allow_insecure */
static int curl_apply_tls(CURL* curl, cJSON* cfg, const char* what) {
    return curl_apply_tls_opts(curl,
                               cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "tls_profile")),
                               cJSON_IsTrue(cJSON_GetObjectItem(cfg, "allow_insecure")), what);
}

/* curl's detailed message when it has one (e.g. which TLS check failed) */
static const char* curl_err_text(CURLcode res, const char* errbuf) {
    return errbuf && errbuf[0] ? errbuf : curl_easy_strerror(res);
}

/* ---------- Remote-device VAPIX helpers ----------
 * Detect and strip an http(s):// scheme prefix from a remote host string.
 * Returns 1 for https (caller should disable TLS cert verification for the
 * self-signed certificates Axis cameras use by default), 0 for http. */
static int remote_scheme(const char** host) {
    if (strncmp(*host, "https://", 8) == 0) { *host += 8; return 1; }
    if (strncmp(*host, "http://",  7) == 0) { *host += 7; return 0; }
    return 0;
}

/* AXIS OS 12 offers only Basic over HTTPS; never allow Basic over plain HTTP. */
#define REMOTE_AUTH(https) ((https) ? (CURLAUTH_DIGEST | CURLAUTH_BASIC) : CURLAUTH_DIGEST)

/* Read remote_host from cfg, prefixing "https://" when the per-target
 * remote_https flag is set. Writes into buf; returns buf if a remote host is
 * configured, or NULL for a local target. */
static const char* remote_host_scheme(cJSON* cfg, char* buf, size_t n) {
    const char* h = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_host"));
    if (!h || !h[0]) return NULL;
    cJSON* s = cJSON_GetObjectItem(cfg, "remote_https");
    if (s && cJSON_IsTrue(s)) snprintf(buf, n, "https://%s", h);
    else                      snprintf(buf, n, "%s", h);
    return buf;
}

/* Extract remote target from a cJSON action config into a caller buffer.
 * The host is written scheme-prefixed (https:// when remote_https is set).
 * Returns 1 if remote fields are present and non-empty, 0 for local. */
static int get_remote_target(cJSON* cfg, char* host_buf, size_t host_sz,
                             const char** out_user,
                             const char** out_pass) {
    if (!remote_host_scheme(cfg, host_buf, host_sz)) return 0;
    const char* u = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_user"));
    const char* p = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_pass"));
    if (out_user) *out_user = u ? u : "";
    if (out_pass) *out_pass = p ? p : "";
    return 1;
}

/* Build a topic path string from topic0–topic3 in a cfg object.
 * Each topicN is { "ns": "value" } — concatenated as "ns:value/ns:value/…".
 * Returns the number of characters written (excluding NUL). */
static int build_topic_path(cJSON* cfg, char* buf, size_t size) {
    buf[0] = '\0';
    size_t pos = 0;
    const char* keys[] = {"topic0","topic1","topic2","topic3",NULL};
    for (int i = 0; keys[i]; i++) {
        cJSON* t = cJSON_GetObjectItem(cfg, keys[i]);
        if (!t || !t->child || !t->child->valuestring || !t->child->valuestring[0]) continue;
        const char* ns  = t->child->string ? t->child->string : "";
        const char* val = t->child->valuestring;
        if (pos > 0 && pos < size - 1) buf[pos++] = '/';
        int n;
        if (ns[0])
            n = snprintf(buf + pos, size - pos, "%s:%s", ns, val);
        else
            n = snprintf(buf + pos, size - pos, "%s", val);
        if (n > 0) pos += (size_t)n;
    }
    return (int)pos;
}

/* Accumulate response into a dynamically growing buffer */
/* Outcome of the last remote request on this thread, so a caller that got an
 * unusable answer can say why (wrong password, missing API, timeout ...). */
static __thread struct {
    CURLcode res;
    long     http;
    char     err[CURL_ERROR_SIZE];
} remote_last;

static CURLcode remote_perform(CURL* curl) {
    remote_last.err[0] = '\0';
    remote_last.http   = 0;
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, remote_last.err);
    remote_last.res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &remote_last.http);
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, NULL);
    return remote_last.res;
}

/* Why the last remote request on this thread gave no usable answer. */
static const char* remote_failure_text(char* buf, size_t n) {
    if (remote_last.res != CURLE_OK)
        snprintf(buf, n, "%s", curl_err_text(remote_last.res, remote_last.err));
    else if (remote_last.http == 401)
        snprintf(buf, n, "wrong username or password");
    else if (remote_last.http == 403)
        snprintf(buf, n, "the account isn't allowed to do this (needs operator or administrator)");
    else if (remote_last.http == 404)
        snprintf(buf, n, "the device doesn't support this (HTTP 404)");
    else if (remote_last.http >= 300)
        snprintf(buf, n, "the device answered HTTP %ld", remote_last.http);
    else
        snprintf(buf, n, "unexpected answer from the device");
    return buf;
}

static size_t remote_write_cb(void* ptr, size_t sz, size_t n, void* ud) {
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

/* POST JSON to a remote Axis device's axis-cgi endpoint (e.g. "record.cgi") */
static char* remote_vapix_post(const char* host, const char* user, const char* pass,
                                const char* cgi, const char* body) {
    int https = remote_scheme(&host);
    char url[512];
    snprintf(url, sizeof(url), https ? "https://%s/axis-cgi/%s" : "http://%s/axis-cgi/%s", host, cgi);
    char userpwd[512];
    snprintf(userpwd, sizeof(userpwd), "%s:%s", user, pass);

    CURL* curl = curl_easy_init();
    if (!curl) return NULL;
    char* response = NULL;
    struct curl_slist* hdrs = curl_slist_append(NULL, "Content-Type: application/json");
    curl_easy_setopt(curl, CURLOPT_URL, url);
    if (https) { curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L); curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L); }
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_USERPWD, userpwd);
    curl_easy_setopt(curl, CURLOPT_HTTPAUTH, REMOTE_AUTH(https));
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, remote_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    CURLcode res = remote_perform(curl);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    explicit_bzero(userpwd, sizeof(userpwd));
    if (res != CURLE_OK) { free(response); return NULL; }
    return response;
}

/* GET from a remote Axis device's axis-cgi endpoint (e.g. "io/port.cgi?action=...") */
static char* remote_vapix_get(const char* host, const char* user, const char* pass,
                               const char* cgi_and_query) {
    int https = remote_scheme(&host);
    char url[1024];
    snprintf(url, sizeof(url), https ? "https://%s/axis-cgi/%s" : "http://%s/axis-cgi/%s", host, cgi_and_query);
    char userpwd[512];
    snprintf(userpwd, sizeof(userpwd), "%s:%s", user, pass);

    CURL* curl = curl_easy_init();
    if (!curl) return NULL;
    char* response = NULL;
    curl_easy_setopt(curl, CURLOPT_URL, url);
    if (https) { curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L); curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L); }
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_USERPWD, userpwd);
    curl_easy_setopt(curl, CURLOPT_HTTPAUTH, REMOTE_AUTH(https));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, remote_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    CURLcode res = remote_perform(curl);
    curl_easy_cleanup(curl);
    explicit_bzero(userpwd, sizeof(userpwd));
    if (res != CURLE_OK) { free(response); return NULL; }
    return response;
}

/* POST to an arbitrary path (not under axis-cgi/) on a remote device */
static char* remote_vapix_post_path(const char* host, const char* user, const char* pass,
                                     const char* path, const char* body) {
    int https = remote_scheme(&host);
    char url[512];
    snprintf(url, sizeof(url), https ? "https://%s%s" : "http://%s%s", host, path);
    char userpwd[512];
    snprintf(userpwd, sizeof(userpwd), "%s:%s", user, pass);

    CURL* curl = curl_easy_init();
    if (!curl) return NULL;
    char* response = NULL;
    struct curl_slist* hdrs = curl_slist_append(NULL, "Content-Type: application/json");
    curl_easy_setopt(curl, CURLOPT_URL, url);
    if (https) { curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L); curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L); }
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_USERPWD, userpwd);
    curl_easy_setopt(curl, CURLOPT_HTTPAUTH, REMOTE_AUTH(https));
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, remote_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    CURLcode res = remote_perform(curl);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    explicit_bzero(userpwd, sizeof(userpwd));
    if (res != CURLE_OK) { free(response); return NULL; }
    return response;
}

/* PUT to an arbitrary path on a remote Axis device */
static char* remote_vapix_put_path(const char* host, const char* user, const char* pass,
                                    const char* path, const char* body) {
    int https = remote_scheme(&host);
    char url[512];
    snprintf(url, sizeof(url), https ? "https://%s%s" : "http://%s%s", host, path);
    char userpwd[512];
    snprintf(userpwd, sizeof(userpwd), "%s:%s", user, pass);

    CURL* curl = curl_easy_init();
    if (!curl) return NULL;
    char* response = NULL;
    struct curl_slist* hdrs = curl_slist_append(NULL, "Content-Type: application/json");
    curl_easy_setopt(curl, CURLOPT_URL, url);
    if (https) { curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L); curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L); }
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_USERPWD, userpwd);
    curl_easy_setopt(curl, CURLOPT_HTTPAUTH, REMOTE_AUTH(https));
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, remote_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    CURLcode res = remote_perform(curl);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    explicit_bzero(userpwd, sizeof(userpwd));
    if (res != CURLE_OK) { free(response); return NULL; }
    return response;
}

/* GET from a remote Axis device at an arbitrary path (not under /axis-cgi/) */
static char* remote_vapix_get_path(const char* host, const char* user, const char* pass,
                                    const char* path) {
    int https = remote_scheme(&host);
    char url[512];
    snprintf(url, sizeof(url), https ? "https://%s%s" : "http://%s%s", host, path);
    char userpwd[512];
    snprintf(userpwd, sizeof(userpwd), "%s:%s", user, pass);

    CURL* curl = curl_easy_init();
    if (!curl) return NULL;
    char* response = NULL;
    curl_easy_setopt(curl, CURLOPT_URL, url);
    if (https) { curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L); curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L); }
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_USERPWD, userpwd);
    curl_easy_setopt(curl, CURLOPT_HTTPAUTH, REMOTE_AUTH(https));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, remote_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    CURLcode res = remote_perform(curl);
    curl_easy_cleanup(curl);
    explicit_bzero(userpwd, sizeof(userpwd));
    if (res != CURLE_OK) { free(response); return NULL; }
    return response;
}

/* POST SOAP to a remote Axis device (e.g. /vapix/services) */
static char* remote_soap_post(const char* host, const char* user, const char* pass,
                               const char* path, const char* soap_body) {
    int https = remote_scheme(&host);
    char url[512];
    snprintf(url, sizeof(url), https ? "https://%s%s" : "http://%s%s", host, path);
    char userpwd[512];
    snprintf(userpwd, sizeof(userpwd), "%s:%s", user, pass);

    CURL* curl = curl_easy_init();
    if (!curl) return NULL;
    char* response = NULL;
    struct curl_slist* hdrs = curl_slist_append(NULL,
        "Content-Type: application/soap+xml; charset=utf-8");
    curl_easy_setopt(curl, CURLOPT_URL, url);
    if (https) { curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L); curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L); }
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_USERPWD, userpwd);
    curl_easy_setopt(curl, CURLOPT_HTTPAUTH, REMOTE_AUTH(https));
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, soap_body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, remote_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    CURLcode res = remote_perform(curl);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    explicit_bzero(userpwd, sizeof(userpwd));
    if (res != CURLE_OK) { free(response); return NULL; }
    return response;
}

/* Copy the quoted value of attr="..." found within [xml, end) into out.
 * Returns length written, or 0 on failure. */
static size_t xml_extract_attr(const char* xml, const char* end,
                                const char* attr, char* out, size_t out_sz) {
    char needle[64];
    snprintf(needle, sizeof(needle), "%s=\"", attr);
    const char* p = strstr(xml, needle);
    if (!p || p >= end) return 0;
    p += strlen(needle);
    const char* q = strchr(p, '"');
    if (!q || q >= end) return 0;
    size_t len = (size_t)(q - p);
    if (len >= out_sz) len = out_sz - 1;
    memcpy(out, p, len);
    out[len] = '\0';
    return len;
}

/* Query current event state from a remote Axis device using ONVIF PullPoint.
 * Creates a temporary subscription, pulls state messages, finds the first
 * NotificationMessage whose Topic contains topic_filter, and returns all
 * SimpleItem Name/Value pairs as a flat cJSON object.
 * Returns NULL on failure or no match. */
static cJSON* remote_pullpoint_query(const char* host, const char* user,
                                      const char* pass, const char* topic_filter) {
    /* Step 1: CreatePullPointSubscription (unfiltered — Axis devices do not
     * reliably support topic filters for vendor-specific root topics). */
    static const char create_soap[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<soap:Envelope xmlns:soap=\"http://www.w3.org/2003/05/soap-envelope\""
        " xmlns:tev=\"http://www.onvif.org/ver10/events/wsdl\">"
        "<soap:Body><tev:CreatePullPointSubscription>"
        "<tev:InitialTerminationTime>PT60S</tev:InitialTerminationTime>"
        "</tev:CreatePullPointSubscription></soap:Body></soap:Envelope>";

    char* resp = remote_soap_post(host, user, pass, "/vapix/services", create_soap);
    if (!resp) return NULL;

    char* sid_tag = strstr(resp, "SubscriptionId");
    if (!sid_tag || strstr(resp, "Fault")) { free(resp); return NULL; }
    char* sid_gt = strchr(sid_tag, '>');
    if (!sid_gt) { free(resp); return NULL; }
    sid_gt++;
    char* sid_lt = strchr(sid_gt, '<');
    if (!sid_lt) { free(resp); return NULL; }
    char sub_id[32];
    size_t sid_len = (size_t)(sid_lt - sid_gt);
    if (sid_len >= sizeof(sub_id)) sid_len = sizeof(sub_id) - 1;
    memcpy(sub_id, sid_gt, sid_len);
    sub_id[sid_len] = '\0';
    free(resp);
    /* sub_id is spliced into the next SOAP bodies, so allow digits only */
    if (strspn(sub_id, "0123456789") != sid_len) return NULL;

    /* Step 2: PullMessages. Drain the initial property state with PT1S pulls
     * until one returns empty, then poll with PT5S until the next empty pull
     * (53 pulls max) to catch periodic/transient events. */
    cJSON* result = NULL;
    int drained = 0;
    for (int attempt = 0; attempt < 53 && !result; attempt++) {
        const char* timeout_str;
        if (!drained)
            timeout_str = "PT1S";
        else
            timeout_str = "PT5S";
        char pull_soap[1024];
        snprintf(pull_soap, sizeof(pull_soap),
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<soap:Envelope xmlns:soap=\"http://www.w3.org/2003/05/soap-envelope\""
            " xmlns:tev=\"http://www.onvif.org/ver10/events/wsdl\""
            " xmlns:dom0=\"http://www.axis.com/2009/event\">"
            "<soap:Header><dom0:SubscriptionId>%s</dom0:SubscriptionId></soap:Header>"
            "<soap:Body><tev:PullMessages>"
            "<tev:Timeout>%s</tev:Timeout>"
            "<tev:MessageLimit>200</tev:MessageLimit>"
            "</tev:PullMessages></soap:Body></soap:Envelope>",
            sub_id, timeout_str);

        resp = remote_soap_post(host, user, pass, "/vapix/services", pull_soap);
        if (!resp) break;
        if (strstr(resp, "Fault")) { free(resp); break; }

        /* Scan for NotificationMessage blocks with matching topic */
        const char* pos = resp;
        while ((pos = strstr(pos, "<wsnt:NotificationMessage")) != NULL) {
            const char* msg_end = strstr(pos + 1, "</wsnt:NotificationMessage>");
            if (!msg_end) break;
            msg_end += strlen("</wsnt:NotificationMessage>");

            const char* t_start = strstr(pos, "<wsnt:Topic");
            if (!t_start || t_start >= msg_end) { pos = msg_end; continue; }
            t_start = strchr(t_start, '>');
            if (!t_start) { pos = msg_end; continue; }
            t_start++;
            const char* t_end = strchr(t_start, '<');
            if (!t_end || t_end >= msg_end) { pos = msg_end; continue; }

            char topic[512];
            size_t tlen = (size_t)(t_end - t_start);
            if (tlen >= sizeof(topic)) tlen = sizeof(topic) - 1;
            memcpy(topic, t_start, tlen);
            topic[tlen] = '\0';

            if (!strstr(topic, topic_filter)) { pos = msg_end; continue; }

            /* Matched — collect all SimpleItem Name/Value pairs */
            result = cJSON_CreateObject();
            const char* si = pos;
            while ((si = strstr(si, "SimpleItem")) != NULL && si < msg_end) {
                /* Skip the tag name itself, find the enclosing < > */
                const char* tag_lt = si;
                while (tag_lt > pos && *tag_lt != '<') tag_lt--;
                const char* tag_gt = strchr(si, '>');
                if (!tag_gt || tag_gt >= msg_end) break;

                char name[128] = "", value[256] = "";
                xml_extract_attr(tag_lt, tag_gt + 1, "Name", name, sizeof(name));
                xml_extract_attr(tag_lt, tag_gt + 1, "Value", value, sizeof(value));
                if (name[0] && value[0]) {
                    cJSON_DeleteItemFromObject(result, name);
                    cJSON_AddStringToObject(result, name, value);
                }
                si = tag_gt + 1;
            }
            break; /* use first matching message */
        }

        /* Empty pull: initial state fully drained — switch to long waits */
        if (!strstr(resp, "NotificationMessage")) {
            free(resp);
            if (drained) break;
            drained = attempt + 1;
            continue;
        }
        free(resp);
    }

    /* Step 3: Unsubscribe */
    char unsub_soap[512];
    snprintf(unsub_soap, sizeof(unsub_soap),
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<soap:Envelope xmlns:soap=\"http://www.w3.org/2003/05/soap-envelope\""
        " xmlns:wsnt=\"http://docs.oasis-open.org/wsn/b-2\""
        " xmlns:dom0=\"http://www.axis.com/2009/event\">"
        "<soap:Header><dom0:SubscriptionId>%s</dom0:SubscriptionId></soap:Header>"
        "<soap:Body><wsnt:Unsubscribe/></soap:Body></soap:Envelope>",
        sub_id);
    char* unsub_resp = remote_soap_post(host, user, pass, "/vapix/services", unsub_soap);
    if (!unsub_resp || strstr(unsub_resp, "Fault"))
        LOG_WARN("PullPoint unsubscribe failed for %s (sub %s)", host, sub_id);
    free(unsub_resp);

    return result;
}

/* Convenience macros: call remote or local VAPIX based on cfg */
#define VAPIX_POST(cfg, cgi, body) \
    ({ char _hb[192]; const char*_u,*_p; \
       get_remote_target((cfg),_hb,sizeof(_hb),&_u,&_p) \
         ? remote_vapix_post(_hb,_u,_p,(cgi),(body)) \
         : Vapix_Post((cgi),(body)); })

#define VAPIX_GET(cfg, req) \
    ({ char _hb[192]; const char*_u,*_p; \
       get_remote_target((cfg),_hb,sizeof(_hb),&_u,&_p) \
         ? remote_vapix_get(_hb,_u,_p,(req)) \
         : Vapix_Get((req)); })

#define VAPIX_POST_PATH(cfg, path, body) \
    ({ char _hb[192]; const char*_u,*_p; \
       get_remote_target((cfg),_hb,sizeof(_hb),&_u,&_p) \
         ? remote_vapix_post_path(_hb,_u,_p,(path),(body)) \
         : Vapix_Post_Path((path),(body)); })

#define VAPIX_GET_PATH(cfg, path) \
    ({ char _hb[192]; const char*_u,*_p; \
       get_remote_target((cfg),_hb,sizeof(_hb),&_u,&_p) \
         ? remote_vapix_get_path(_hb,_u,_p,(path)) \
         : Vapix_Get_Path((path)); })

#define VAPIX_PUT_PATH(cfg, path, body) \
    ({ char _hb[192]; const char*_u,*_p; \
       get_remote_target((cfg),_hb,sizeof(_hb),&_u,&_p) \
         ? remote_vapix_put_path(_hb,_u,_p,(path),(body)) \
         : Vapix_Put_Path((path),(body)); })

/* Did the VAPIX request this action just made (same thread) succeed? Checks
 * the HTTP status (no answer, wrong password, missing API), a JSON "error"
 * (VAPIX JSON and REST APIs) and param.cgi's "# Error" reply. On failure the
 * reason is recorded as the action error and 0 is returned. */
static int vapix_ok(cJSON* cfg, const char* what, const char* resp) {
    const char* host = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_host"));
    int remote = host && host[0];
    long http = remote ? (remote_last.res == CURLE_OK ? remote_last.http : -1) : Vapix_Last_HTTP();
    const char* on = remote ? " on " : "";
    if (!remote) host = "";
    char why[CURL_ERROR_SIZE + 64];
    if (http < 200 || http >= 300) {
        if (remote) remote_failure_text(why, sizeof(why));
        else if (http < 0) snprintf(why, sizeof(why), "no answer from the camera");
        else snprintf(why, sizeof(why), "the camera answered HTTP %ld", http);
        LOG_ACTION_ERR("%s failed%s%s: %s", what, on, host, why);
        return 0;
    }
    if (!resp) return 1;
    cJSON* j = cJSON_Parse(resp);
    if (j) {
        cJSON* e = cJSON_GetObjectItem(j, "error");
        const char* status = cJSON_GetStringValue(cJSON_GetObjectItem(j, "status"));
        int failed = e || (status && strcmp(status, "error") == 0);
        if (failed) {
            const char* m = cJSON_IsString(e) ? e->valuestring
                          : cJSON_GetStringValue(cJSON_GetObjectItem(e, "message"));
            cJSON* code = cJSON_GetObjectItem(e, "code");
            if (cJSON_IsNumber(code))
                LOG_ACTION_ERR("%s failed%s%s: %s (error %d)", what, on, host,
                               m ? m : "error", (int)code->valuedouble);
            else
                LOG_ACTION_ERR("%s failed%s%s: %s", what, on, host, m ? m : "the device reported an error");
        }
        cJSON_Delete(j);
        return !failed;
    }
    const char* t = resp;
    while (*t == ' ' || *t == '\r' || *t == '\n') t++;
    if (strncmp(t, "# Error", 7) == 0 || strncmp(t, "Error", 5) == 0) {
        snprintf(why, sizeof(why), "%s", t);
        why[strcspn(why, "\r\n")] = '\0';
        LOG_ACTION_ERR("%s failed%s%s: %s", what, on, host, why);
        return 0;
    }
    return 1;
}

/* Fill remote_host/user/pass into a WhileActiveEntry from a cfg JSON object.
 * The stored host is scheme-prefixed (https:// when remote_https is set) so the
 * later undo call reaches the device over the same transport. */
#define WA_SET_REMOTE(e, cfg) do { \
    char _hb[sizeof((e).remote_host)]; \
    const char* _h = remote_host_scheme((cfg), _hb, sizeof(_hb)); \
    const char* _u = cJSON_GetStringValue(cJSON_GetObjectItem((cfg), "remote_user")); \
    const char* _p = cJSON_GetStringValue(cJSON_GetObjectItem((cfg), "remote_pass")); \
    snprintf((e).remote_host, sizeof((e).remote_host), "%s", _h ? _h : ""); \
    snprintf((e).remote_user, sizeof((e).remote_user), "%s", _u ? _u : ""); \
    snprintf((e).remote_pass, sizeof((e).remote_pass), "%s", _p ? _p : ""); \
} while(0)

static void action_http_request(const char* rule_id, cJSON* cfg, cJSON* trigger_data) {
    const char* url_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "url"));
    if (!url_tmpl || !url_tmpl[0]) { LOG_ACTION_ERR("http_request: no url"); return; }

    /* Optional snapshot attachment, exposed as {{trigger.snapshot_base64}} */
    cJSON* snap_j = cJSON_GetObjectItem(cfg, "attach_snapshot");
    char* snap_b64 = NULL;
    cJSON* td_with_snap = NULL;
    if (snap_j && cJSON_IsTrue(snap_j)) {
        size_t snap_len = 0;
        char* snap_raw = capture_snapshot_jpeg_warm(&snap_len);
        if (snap_raw && snap_len > 0) {
            snap_b64 = base64_encode((unsigned char*)snap_raw, snap_len);
            free(snap_raw);
        } else {
            free(snap_raw);
            snapshot_failed(NULL);
        }
        if (snap_b64) {
            td_with_snap = trigger_data ? cJSON_Duplicate(trigger_data, 1) : cJSON_CreateObject();
            if (td_with_snap)
                cJSON_AddStringToObject(td_with_snap, "snapshot_base64", snap_b64);
        }
    }

    cJSON* effective_td = td_with_snap ? td_with_snap : trigger_data;

    char* url    = expand_url_template(url_tmpl, effective_td);
    char* body   = NULL;
    const char* method = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "method"));
    if (!method) method = "GET";

    const char* body_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "body"));
    if (body_tmpl) body = Actions_Expand_Template(body_tmpl, effective_td);

    if (td_with_snap) cJSON_Delete(td_with_snap);
    free(snap_b64);

    CURL* curl = curl_easy_init();
    if (!curl) { free(url); free(body); return; }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_apply_base(curl, 10L);
    int tls_ok = curl_apply_tls(curl, cfg, "http_request");
    char errbuf[CURL_ERROR_SIZE] = "";
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);

    /* HTTP Basic/Digest authentication */
    const char* username = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "username"));
    const char* password = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "password"));
    if (username && *username) {
        char userpwd[512];
        snprintf(userpwd, sizeof(userpwd), "%s:%s", username, password ? password : "");
        curl_easy_setopt(curl, CURLOPT_USERPWD, userpwd);
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_ANY);
    }

    struct curl_slist* hdrs = NULL;
    const char* hdrs_str = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "headers"));
    if (hdrs_str) {
        /* Each header on its own line */
        char* hcopy = strdup(hdrs_str);
        char* line;
        char* saveptr;
        line = strtok_r(hcopy, "\n", &saveptr);
        while (line) {
            while (*line == ' ' || *line == '\r') line++;
            char* end = line + strlen(line) - 1;
            while (end > line && (*end == ' ' || *end == '\r' || *end == '\n')) *end-- = '\0';
            if (*line) hdrs = curl_slist_append(hdrs, line);
            line = strtok_r(NULL, "\n", &saveptr);
        }
        free(hcopy);
    }

    if (strcmp(method, "POST") == 0) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        if (body) {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
        } else {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, "");
        }
    } else if (strcmp(method, "PUT") == 0) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
        if (body) curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    } else if (strcmp(method, "DELETE") == 0) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
    }

    if (hdrs) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);

    CURLcode res = tls_ok ? curl_easy_perform(curl) : CURLE_SSL_CERTPROBLEM;
    long http_code = 0;
    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        if (http_code < 200 || http_code >= 300)
            LOG_ACTION_ERR("http_request to %s returned HTTP %ld", url, http_code);
    } else if (tls_ok) {
        LOG_ACTION_ERR("http_request to %s failed: %s", url, curl_err_text(res, errbuf));
    }

    if (hdrs) curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    free(url);
    free(body);

    /* On failure (curl error or non-2xx), run on_failure actions if defined */
    int failed = (res != CURLE_OK) || (http_code < 200) || (http_code >= 300);
    if (failed) {
        cJSON* on_failure = cJSON_GetObjectItem(cfg, "on_failure");
        if (on_failure && cJSON_IsArray(on_failure) && cJSON_GetArraySize(on_failure) > 0) {
            LOG("http_request failed (curl=%d, http=%ld) — running on_failure actions", (int)res, http_code);
            execute_from(rule_id, on_failure, 0, trigger_data);
        }
    }
}

/* recording
 * Uses the VAPIX Recording API. record.cgi / stop.cgi are removed in AXIS OS 13,
 * so on products that support continuous recording profiles
 * (Properties.LocalStorage.ContinuousRecording=yes) we drive recordings through
 * record/continuous/{add,remove}configuration.cgi instead:
 *   Start: addconfiguration.cgi?diskid=<id>&eventid=eventengine[&options=streamprofile%3D<p>]
 *            → <configure profile="N" result="OK"/>   (profile N tracked like a rec ID)
 *   Stop:  removeconfiguration.cgi?profile=N
 * Products without continuous-profile support fall back to the legacy CGIs:
 *   Start: GET /axis-cgi/record/record.cgi?diskid=<id>[&options=streamprofile%3D<profile>]
 *     → returns XML with recordingid attribute
 *   Stop:  GET /axis-cgi/record/stop.cgi?recordingid=<id>
 */

/* Extract a quoted XML attribute value of the form  attr="value"  from xml. */
static int extract_xml_attr(const char* xml, const char* attr, char* out, size_t out_size) {
    if (!xml || !attr || !out) return 0;
    char needle[64];
    snprintf(needle, sizeof(needle), "%s=\"", attr);
    const char* p = strstr(xml, needle);
    if (!p) return 0;
    p += strlen(needle);
    const char* end = strchr(p, '"');
    if (!end) return 0;
    size_t len = (size_t)(end - p);
    if (len >= out_size) len = out_size - 1;
    memcpy(out, p, len);
    out[len] = '\0';
    return 1;
}

/* ---------------------------------------------------------------------------
 * Continuous recording helpers (OS 13 replacement for record.cgi / stop.cgi)
 * ------------------------------------------------------------------------- */
#define REC_EVENTID "eventengine"

/* Returns 1 if the product supports continuous recording profiles. The result
 * for the local device is cached; remote hosts are queried each time. */
static int recording_host_uses_continuous(const char* host, const char* user, const char* pass) {
    static int local_cache = -1; /* -1 unknown, 0 no, 1 yes (local device only) */
    int is_remote = (host && host[0]);
    if (!is_remote && local_cache >= 0) return local_cache;

    const char* req = "param.cgi?action=list&group=Properties.LocalStorage.ContinuousRecording";
    char* resp = is_remote ? remote_vapix_get(host, user ? user : "", pass ? pass : "", req)
                           : Vapix_Get(req);
    int yes = 0;
    if (resp) {
        char* p = strstr(resp, "ContinuousRecording=");
        if (p && strncmp(p + strlen("ContinuousRecording="), "yes", 3) == 0) yes = 1;
        free(resp);
    }
    if (!is_remote) local_cache = yes;
    return yes;
}

/* cfg-based convenience wrapper around recording_host_uses_continuous(). */
static int recording_use_continuous(cJSON* cfg) {
    char hb[192];
    const char* rh = remote_host_scheme(cfg, hb, sizeof(hb));
    const char* ru = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_user"));
    const char* rp = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_pass"));
    return recording_host_uses_continuous(rh, ru, rp);
}

/* Stop handles: a continuous-recording profile is a number; a record.cgi
 * recording ID is not (e.g. "20261127_180320_DC1E_B8A44F305E20"). Both kinds
 * can exist on one camera: record.cgi is the fallback when the camera's
 * continuous profiles are all in use. */
static int recording_id_is_profile(const char* id) {
    if (!id || !id[0]) return 0;
    for (const char* p = id; *p; p++)
        if (!isdigit((unsigned char)*p)) return 0;
    return 1;
}

/* Stop a single recording identified by the stored handle. */
static void recording_stop_id(const char* host, const char* user, const char* pass, const char* id) {
    if (!id || !id[0]) return;
    char req[128];
    if (recording_id_is_profile(id) && recording_host_uses_continuous(host, user, pass))
        snprintf(req, sizeof(req), "record/continuous/removeconfiguration.cgi?profile=%s", id);
    else
        snprintf(req, sizeof(req), "record/stop.cgi?recordingid=%s", id);
    char* r = (host && host[0]) ? remote_vapix_get(host, user ? user : "", pass ? pass : "", req)
                                : Vapix_Get(req);
    if (r) free(r);
}

/* Remove all continuous-recording profiles created by Event Engine (eventid
 * "eventengine") on the given disk (or all disks if diskid is NULL/empty).
 * Returns the number of profiles removed. */
static int continuous_remove_ours(const char* host, const char* user, const char* pass, const char* diskid) {
    int is_remote = (host && host[0]);
    char* list = is_remote
        ? remote_vapix_get(host, user ? user : "", pass ? pass : "", "record/continuous/listconfiguration.cgi")
        : Vapix_Get("record/continuous/listconfiguration.cgi");
    if (!list) return 0;

    int removed = 0;
    const char* p = list;
    const char* elem_needle = "<continuousrecordingconfiguration";
    while ((p = strstr(p, elem_needle)) != NULL) {
        /* Bound the element to the next '>' so attributes don't leak across entries */
        const char* end = strchr(p, '>');
        size_t elen = end ? (size_t)(end - p) : strlen(p);
        char elem[512];
        if (elen >= sizeof(elem)) elen = sizeof(elem) - 1;
        memcpy(elem, p, elen);
        elem[elen] = '\0';

        char eid[64] = {0}, did[64] = {0}, prof[64] = {0};
        extract_xml_attr(elem, "eventid", eid,  sizeof(eid));
        extract_xml_attr(elem, "diskid",  did,  sizeof(did));
        extract_xml_attr(elem, "profile", prof, sizeof(prof));

        if (strcmp(eid, REC_EVENTID) == 0 &&
            (!diskid || !diskid[0] || strcmp(did, diskid) == 0) && prof[0]) {
            char req[128];
            snprintf(req, sizeof(req), "record/continuous/removeconfiguration.cgi?profile=%s", prof);
            char* r = is_remote ? remote_vapix_get(host, user ? user : "", pass ? pass : "", req)
                                : Vapix_Get(req);
            if (r) { free(r); removed++; }
            active_recording_remove_by_id(prof);
            LOG("recording: removed continuous profile %s", prof);
        }
        p = end ? end : p + strlen(elem_needle);
    }
    free(list);
    return removed;
}

/* Stop all recordings that are currently in recordingstatus="recording" in the given list.cgi XML.
 * Returns the number of recordings stopped. */
static int stop_active_recordings_from_xml(const char* xml,
                                            const char* remote_host,
                                            const char* remote_user,
                                            const char* remote_pass) {
    int stopped = 0;
    const char* p = xml;
    const char* status_needle = "recordingstatus=\"recording\"";
    while ((p = strstr(p, status_needle)) != NULL) {
        /* Backtrack to the '<' that starts this element */
        const char* elem = p;
        while (elem > xml && *elem != '<') elem--;
        char rid[64] = {0};
        extract_xml_attr(elem, "recordingid", rid, sizeof(rid));
        if (rid[0]) {
            char req[128];
            snprintf(req, sizeof(req), "record/stop.cgi?recordingid=%s", rid);
            char* sr = (remote_host && remote_host[0])
                ? remote_vapix_get(remote_host, remote_user, remote_pass, req)
                : Vapix_Get(req);
            if (sr) { free(sr); stopped++; }
            LOG("recording: stopped active recording %s", rid);
            active_recording_remove_by_id(rid);
        }
        p++;
    }
    return stopped;
}

typedef struct { char rid[64]; char host[128]; char user[64]; char pass[128]; } RecStopCtx;

static gboolean recording_stop_timeout_cb(gpointer user_data) {
    RecStopCtx* ctx = (RecStopCtx*)user_data;
    recording_stop_id(ctx->host[0] ? ctx->host : NULL, ctx->user, ctx->pass, ctx->rid);
    LOG("recording: max-duration stop of %s", ctx->rid);
    active_recording_remove_by_id(ctx->rid);
    free(ctx);
    return G_SOURCE_REMOVE;
}

static void action_recording(const char* rule_id, cJSON* cfg) {
    const char* op = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "operation"));
    if (!op) op = "start";
    int starting = strcmp(op, "stop") != 0;

    const char* diskid = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "diskid"));
    if (!diskid || !diskid[0]) diskid = "SD_DISK";

    int use_continuous = recording_use_continuous(cfg);

    if (starting) {
        char req[512];
        const char* profile = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "profile"));
        const char* opts    = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "options"));
        /* Precedence: explicit `options` (e.g. "resolution=1920x1080&fps=15"),
         * then `profile` (streamprofile=NAME); percent-encoded into options=. */
        char opt_raw[256] = "";
        int have_opt = 0;
        if (opts && opts[0])            { snprintf(opt_raw, sizeof(opt_raw), "%s", opts); have_opt = 1; }
        else if (profile && profile[0]) { snprintf(opt_raw, sizeof(opt_raw), "streamprofile=%s", profile); have_opt = 1; }

        char legacy_req[512];
        if (have_opt) {
            char* opt_enc = curl_easy_escape(NULL, opt_raw, 0);
            snprintf(legacy_req, sizeof(legacy_req), "record/record.cgi?diskid=%s&options=%s",
                     diskid, opt_enc ? opt_enc : "");
            if (opt_enc) curl_free(opt_enc);
        } else {
            snprintf(legacy_req, sizeof(legacy_req), "record/record.cgi?diskid=%s", diskid);
        }
        if (use_continuous) {
            /* OS 13: addconfiguration.cgi REQUIRES the options parameter. When the
             * user specified none we default to videocodec=h264, which keeps the
             * sensor's native resolution/frame rate. */
            if (!have_opt) snprintf(opt_raw, sizeof(opt_raw), "videocodec=h264");
            char* opt_enc = curl_easy_escape(NULL, opt_raw, 0);
            snprintf(req, sizeof(req),
                     "record/continuous/addconfiguration.cgi?diskid=%s&eventid=%s&options=%s",
                     diskid, REC_EVENTID, opt_enc ? opt_enc : "videocodec%3Dh264");
            if (opt_enc) curl_free(opt_enc);
        } else {
            snprintf(req, sizeof(req), "%s", legacy_req);
        }

        /* Continuous: <configure profile="N" result="OK"/>, or result="ERROR"
         * errormsg="..." (e.g. when the camera's continuous profiles are all in
         * use by the user's own continuous recording).
         * Legacy: <record recordingid="..." result="OK"/> */
        char recording_id[64] = {0};
        char why[256] = "";
        char* resp = VAPIX_GET(cfg, req);
        if (resp) {
            extract_xml_attr(resp, use_continuous ? "profile" : "recordingid",
                             recording_id, sizeof(recording_id));
            if (!recording_id[0] && !extract_xml_attr(resp, "errormsg", why, sizeof(why)))
                snprintf(why, sizeof(why), "unexpected answer from the camera");
            free(resp);
        } else {
            snprintf(why, sizeof(why), "the camera did not accept the request");
        }

        /* record.cgi records alongside a continuous recording (until AXIS OS 13) */
        if (!recording_id[0] && use_continuous) {
            LOG("recording: continuous profile refused on %s (%s), trying record.cgi", diskid, why);
            resp = VAPIX_GET(cfg, legacy_req);
            if (resp) {
                extract_xml_attr(resp, "recordingid", recording_id, sizeof(recording_id));
                free(resp);
            }
        }
        if (!recording_id[0]) {
            LOG_ACTION_ERR("recording: could not start on disk %s: %s", diskid, why);
            return;
        }

        LOG("recording: started on %s, %s=%s", diskid,
            recording_id_is_profile(recording_id) ? "profile" : "id", recording_id);

        /* Always store so an explicit "stop" rule in a separate trigger can find it */
        {
            char _hb[192];
            const char* _rh = remote_host_scheme(cfg, _hb, sizeof(_hb));
            active_recording_store(_rh ? _rh : "", diskid, recording_id);
        }

        if (rule_id) {
            cJSON* wa = cJSON_GetObjectItem(cfg, "while_active");
            if (wa && cJSON_IsTrue(wa)) {
                WhileActiveEntry e = {0};
                snprintf(e.rule_id,      sizeof(e.rule_id),      "%s", rule_id);
                snprintf(e.atype,        sizeof(e.atype),        "recording");
                snprintf(e.recording_id, sizeof(e.recording_id), "%s", recording_id);
                WA_SET_REMOTE(e, cfg);
                while_active_register(&e);
            }
        }

        /* Max duration: auto-stop after N seconds if specified */
        cJSON* dur_j = cJSON_GetObjectItem(cfg, "duration");
        int dur_s = dur_j ? (int)dur_j->valuedouble : 0;
        if (dur_s > 0 && recording_id[0]) {
            RecStopCtx* ctx = calloc(1, sizeof(RecStopCtx));
            if (ctx) {
                snprintf(ctx->rid,  sizeof(ctx->rid),  "%s", recording_id);
                char _hb2[sizeof(ctx->host)];
                const char* _rh2 = remote_host_scheme(cfg, _hb2, sizeof(_hb2));
                const char* _ru2 = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_user"));
                const char* _rp2 = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_pass"));
                if (_rh2) snprintf(ctx->host, sizeof(ctx->host), "%s", _rh2);
                if (_ru2) snprintf(ctx->user, sizeof(ctx->user), "%s", _ru2);
                if (_rp2) snprintf(ctx->pass, sizeof(ctx->pass), "%s", _rp2);
                Runner_Timeout_Add_Seconds((guint)dur_s, recording_stop_timeout_cb, ctx, NULL);
            }
        }
    } else {
        /* Stop. On products with continuous-recording support (OS 13) we remove all
         * Event Engine continuous profiles on this disk. On older firmware we query
         * list.cgi for active recordings and stop them (this also stops recordings
         * started by the camera itself or any other source). */
        const char* _ru = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_user"));
        const char* _rp = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_pass"));
        char _hb[192];
        const char* host = remote_host_scheme(cfg, _hb, sizeof(_hb)); /* NULL if local */

        int stopped = -1; /* -1 = query failed */
        if (use_continuous) {
            stopped = continuous_remove_ours(host, _ru ? _ru : "", _rp ? _rp : "", diskid);
            /* A record.cgi fallback recording (started because the continuous
             * profiles were all in use) is stopped with stop.cgi. */
            char legacy_id[64] = "";
            g_mutex_lock(&state_lock);
            for (int i = 0; i < active_recording_count; i++) {
                if (strcmp(active_recordings[i].host, host ? host : "") == 0 &&
                    strcmp(active_recordings[i].diskid, diskid) == 0 &&
                    active_recordings[i].recording_id[0] &&
                    !recording_id_is_profile(active_recordings[i].recording_id)) {
                    g_strlcpy(legacy_id, active_recordings[i].recording_id, sizeof(legacy_id));
                    break;
                }
            }
            g_mutex_unlock(&state_lock);
            if (legacy_id[0]) {
                recording_stop_id(host, _ru ? _ru : "", _rp ? _rp : "", legacy_id);
                LOG("recording: stopped recording %s", legacy_id);
                stopped++;
            }
        } else {
            char list_req[256];
            snprintf(list_req, sizeof(list_req),
                     "record/list.cgi?recordingid=all&startstoptime=yes");
            char* list_resp = host
                ? remote_vapix_get(host, _ru ? _ru : "", _rp ? _rp : "", list_req)
                : Vapix_Get(list_req);
            if (list_resp) {
                stopped = stop_active_recordings_from_xml(list_resp, host,
                                                          _ru ? _ru : "", _rp ? _rp : "");
                free(list_resp);
            }
        }

        if (stopped < 0) {
            LOG_WARN("recording: could not query recording list on disk %s host %s",
                     diskid, host ? host : "local");
        } else {
            if (stopped == 0)
                LOG_WARN("recording: no active recordings found on disk %s host %s",
                         diskid, host ? host : "local");
            active_recording_remove(host ? host : "", diskid);
            g_mutex_lock(&state_lock);
            for (int i = 0; i < while_active_count; i++) {
                if (strcmp(while_active_entries[i].atype, "recording") == 0 &&
                    strcmp(while_active_entries[i].rule_id, rule_id ? rule_id : "") == 0) {
                    while_active_entries[i] = while_active_entries[--while_active_count];
                    break;
                }
            }
            g_mutex_unlock(&state_lock);
        }
    }
}

/* overlay_text / overlay_image
 * VAPIX Dynamic Overlay API. Each overlay lives in a slot keyed by kind (text or
 * image), target device, camera and an optional name; actions with the same key
 * share one overlay. The camera hands out the lowest free identity, so a stored
 * identity may since have been given to someone else's overlay: before every
 * update or remove, a list call confirms the identity still shows the text (or
 * image file) we last wrote.
 */
#define MAX_OVERLAY_CAMERAS 8
#define MAX_OVERLAY_SLOTS   32
#define OVERLAY_TEXT_MAX    520
#define OVERLAY_CGI         "dynamicoverlay/dynamicoverlay.cgi"
#define OVERLAY_STATE_FILE  "localdata/overlays.json"
#define OVL_NAME(s)         ((s)->name[0] ? (s)->name : "(default)")
#define OVL_TEXT            0
#define OVL_IMAGE           1
#define OVL_KIND(s)         ((s)->kind == OVL_IMAGE ? "image overlay" : "overlay")
/* Where list reports each kind, and which field identifies what we wrote. */
#define OVL_LIST_KEY(k)     ((k) == OVL_IMAGE ? "imageOverlays" : "textOverlays")
#define OVL_CONTENT_KEY(k)  ((k) == OVL_IMAGE ? "overlayPath" : "text")

typedef struct {
    int      used;
    char     host[128];          /* scheme-prefixed; empty = this device */
    char     user[64];
    char     pass[128];
    int      kind;               /* OVL_TEXT or OVL_IMAGE */
    int      camera;
    char     name[64];           /* empty = the camera's default overlay */
    int      identity;           /* -1 = none on the camera */
    char     text[OVERLAY_TEXT_MAX]; /* last text written, or the image's overlayPath */
    char     pos[48];            /* image position we set ("topLeft", "x,y"); "" = unknown */
    guint    timer;              /* pending duration removal, 0 = none */
    unsigned gen;                /* bumped on every change so stale timers do nothing */
    int      stale;              /* left by a previous run, removal still to be retried */
} OverlaySlot;

static OverlaySlot overlay_slots[MAX_OVERLAY_SLOTS];
static GMutex      overlay_lock;
static int         overlay_dirty = 0;

static char* overlay_post(const OverlaySlot* s, const char* body) {
    return s->host[0] ? remote_vapix_post(s->host, s->user, s->pass, OVERLAY_CGI, body)
                      : Vapix_Post(OVERLAY_CGI, body);
}

/* 1 = the slot's identity still shows our text, 0 = it is gone or belongs to
 * another overlay, -1 = could not tell (device unreachable or odd response),
 * 2 = the device rejects "list" (firmware we haven't seen): the identity is
 * trusted as before ownership checks existed. */
/* A position as list reports it: a preset name, or "x,y" for coordinates. */
static void overlay_pos_str(cJSON* pos, char* out, size_t n) {
    out[0] = '\0';
    if (cJSON_IsString(pos)) {
        snprintf(out, n, "%s", pos->valuestring);
    } else if (cJSON_IsArray(pos) && cJSON_GetArraySize(pos) == 2) {
        cJSON* x = cJSON_GetArrayItem(pos, 0);
        cJSON* y = cJSON_GetArrayItem(pos, 1);
        if (cJSON_IsNumber(x) && cJSON_IsNumber(y))
            snprintf(out, n, "%.4g,%.4g", x->valuedouble, y->valuedouble);
    }
}

/* The file alone doesn't identify an image overlay (an overlay added in the
 * camera's settings can show the same file), so images must also be where we
 * put them. Text is identified by its text alone. */
static int overlay_matches(const OverlaySlot* s, cJSON* o) {
    const char* t = cJSON_GetStringValue(cJSON_GetObjectItem(o, OVL_CONTENT_KEY(s->kind)));
    if (!t || strcmp(t, s->text) != 0) return 0;
    if (s->kind != OVL_IMAGE || !s->pos[0]) return 1;
    char pos[48];
    overlay_pos_str(cJSON_GetObjectItem(o, "position"), pos, sizeof(pos));
    return strcmp(pos, s->pos) == 0;
}

static int overlay_owned(const OverlaySlot* s) {
    if (s->identity < 0) return 0;
    char body[96];
    snprintf(body, sizeof(body),
             "{\"apiVersion\":\"1.0\",\"method\":\"list\",\"params\":{\"camera\":%d}}", s->camera);
    char* resp = overlay_post(s, body);
    if (!resp) return -1;
    cJSON* j = cJSON_Parse(resp);
    free(resp);
    if (!j) return -1;
    int owned = cJSON_GetObjectItem(j, "error") ? 2 : -1;
    cJSON* list = cJSON_GetObjectItem(cJSON_GetObjectItem(j, "data"), OVL_LIST_KEY(s->kind));
    if (cJSON_IsArray(list)) {
        owned = 0;
        cJSON* o;
        cJSON_ArrayForEach(o, list) {
            cJSON* id = cJSON_GetObjectItem(o, "identity");
            if (!cJSON_IsNumber(id) || (int)id->valuedouble != s->identity) continue;
            owned = overlay_matches(s, o);
            break;
        }
    }
    cJSON_Delete(j);
    return owned;
}

/* Returns the ownership check result (see overlay_owned). */
static int overlay_remove_owned(const OverlaySlot* s, const char* why) {
    if (s->identity < 0) return 0;
    int owned = overlay_owned(s);
    if (owned == 1 || owned == 2) {
        char body[96];
        snprintf(body, sizeof(body),
                 "{\"apiVersion\":\"1.0\",\"method\":\"remove\",\"params\":{\"identity\":%d}}", s->identity);
        char* resp = overlay_post(s, body);
        if (resp) free(resp);
        LOG("%s '%s' (camera %d%s%s): removed identity %d, %s", OVL_KIND(s), OVL_NAME(s), s->camera,
            s->host[0] ? " on " : "", s->host, s->identity, why);
    } else if (owned == 0) {
        LOG("%s '%s' (camera %d%s%s): identity %d already gone or reused by another overlay, left untouched",
            OVL_KIND(s), OVL_NAME(s), s->camera, s->host[0] ? " on " : "", s->host, s->identity);
    } else {
        LOG_WARN("%s '%s' (camera %d%s%s): could not check identity %d, not removed",
                 OVL_KIND(s), OVL_NAME(s), s->camera, s->host[0] ? " on " : "", s->host, s->identity);
    }
    return owned;
}

/* Caller holds overlay_lock. */
static OverlaySlot* overlay_slot_find(int kind, const char* host, int camera, const char* name, int create) {
    OverlaySlot* free_slot = NULL;
    for (int i = 0; i < MAX_OVERLAY_SLOTS; i++) {
        OverlaySlot* s = &overlay_slots[i];
        if (!s->used) { if (!free_slot) free_slot = s; continue; }
        if (s->kind == kind && s->camera == camera && strcmp(s->host, host) == 0 && strcmp(s->name, name) == 0)
            return s;
    }
    if (!create || !free_slot) return NULL;
    unsigned gen = free_slot->gen;
    memset(free_slot, 0, sizeof(*free_slot));
    free_slot->gen = gen + 1; /* a timer of the slot's previous use must not match */
    free_slot->used = 1;
    free_slot->identity = -1;
    free_slot->kind = kind;
    free_slot->camera = camera;
    snprintf(free_slot->host, sizeof(free_slot->host), "%s", host);
    snprintf(free_slot->name, sizeof(free_slot->name), "%s", name);
    return free_slot;
}

/* Remove the slot's overlay (if still ours) and forget the slot. Caller holds overlay_lock. */
static void overlay_slot_release(OverlaySlot* s, const char* why) {
    if (s->timer) { Runner_Timeout_Cancel(s->timer); s->timer = 0; }
    overlay_remove_owned(s, why);
    unsigned gen = s->gen;
    memset(s, 0, sizeof(*s));
    s->identity = -1;
    s->gen = gen + 1;
    overlay_dirty = 1;
}

static void overlay_clear(int kind, const char* host, int camera, const char* name, const char* why) {
    g_mutex_lock(&overlay_lock);
    OverlaySlot* s = overlay_slot_find(kind, host, camera, name, 0);
    if (s) overlay_slot_release(s, why);
    g_mutex_unlock(&overlay_lock);
}

typedef struct { int idx; unsigned gen; } OverlayTimer;

static gboolean overlay_timer_cb(gpointer user_data) {
    OverlayTimer* t = (OverlayTimer*)user_data;
    g_mutex_lock(&overlay_lock);
    OverlaySlot* s = &overlay_slots[t->idx];
    if (s->used && s->gen == t->gen) {
        s->timer = 0;
        overlay_slot_release(s, "duration elapsed");
    }
    g_mutex_unlock(&overlay_lock);
    return G_SOURCE_REMOVE;
}

static void overlay_save_locked(void) {
    cJSON* arr = cJSON_CreateArray();
    for (int i = 0; i < MAX_OVERLAY_SLOTS; i++) {
        OverlaySlot* s = &overlay_slots[i];
        if (!s->used || s->identity < 0) continue;
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "host", s->host);
        cJSON_AddStringToObject(o, "user", s->user);
        cJSON_AddStringToObject(o, "pass", s->pass);
        if (s->kind == OVL_IMAGE) cJSON_AddStringToObject(o, "kind", "image");
        cJSON_AddNumberToObject(o, "camera", s->camera);
        cJSON_AddStringToObject(o, "name", s->name);
        cJSON_AddNumberToObject(o, "identity", s->identity);
        cJSON_AddStringToObject(o, "text", s->text);
        if (s->pos[0]) cJSON_AddStringToObject(o, "pos", s->pos);
        cJSON_AddItemToArray(arr, o);
    }
    Files_Write(OVERLAY_STATE_FILE, arr);
    cJSON_Delete(arr);
    overlay_dirty = 0;
}

/* Called from the main-loop tick: never wait for the lock (an overlay action may
 * hold it across network calls); the state is saved on a later tick instead. */
void Actions_Overlay_Flush(void) {
    if (!g_mutex_trylock(&overlay_lock)) return;
    if (overlay_dirty) overlay_save_locked();
    g_mutex_unlock(&overlay_lock);
}

/* The camera renumbers overlays when it restarts, so after an unexpected exit
 * our overlay may carry another identity. Returns the identity of the only
 * overlay on the camera showing the slot's text that no slot holds, -1 if
 * there is none or more than one, -2 if the device could not be asked.
 * take_lock: the caller does not hold overlay_lock (taken only to read the table). */
static int overlay_find_by_text(const OverlaySlot* s, int take_lock) {
    if (s->kind == OVL_IMAGE && !s->pos[0]) return -1; /* the file alone could be anyone's */
    char body[96];
    snprintf(body, sizeof(body),
             "{\"apiVersion\":\"1.0\",\"method\":\"list\",\"params\":{\"camera\":%d}}", s->camera);
    char* resp = overlay_post(s, body);
    if (!resp) return -2;
    cJSON* j = cJSON_Parse(resp);
    free(resp);
    cJSON* list = j ? cJSON_GetObjectItem(cJSON_GetObjectItem(j, "data"), OVL_LIST_KEY(s->kind)) : NULL;
    if (!cJSON_IsArray(list)) { cJSON_Delete(j); return -2; }
    int found = -1, matches = 0;
    cJSON* o;
    cJSON_ArrayForEach(o, list) {
        cJSON* id = cJSON_GetObjectItem(o, "identity");
        if (!cJSON_IsNumber(id) || !overlay_matches(s, o)) continue;
        int held = 0;
        if (take_lock) g_mutex_lock(&overlay_lock);
        for (int i = 0; i < MAX_OVERLAY_SLOTS; i++) {
            const OverlaySlot* x = &overlay_slots[i];
            if (x->used && x->kind == s->kind && x->identity == (int)id->valuedouble && x->camera == s->camera &&
                strcmp(x->host, s->host) == 0) held = 1;
        }
        if (take_lock) g_mutex_unlock(&overlay_lock);
        if (held) continue;
        found = (int)id->valuedouble;
        matches++;
    }
    cJSON_Delete(j);
    return matches == 1 ? found : -1;
}

/* Remove an overlay left by a previous run that ended without cleaning up.
 * Returns 0 when done (removed, or nothing of ours left), -1 when its device
 * could not be asked. locked: the caller holds overlay_lock. */
static int overlay_recover_try(OverlaySlot* s, int locked) {
    int owned = overlay_owned(s);
    if (owned == 2) return 0; /* can't verify: never remove blindly after a restart */
    if (owned == 0) {
        int id = overlay_find_by_text(s, !locked);
        if (id == -2) return -1;
        if (id < 0) return 0;
        LOG("%s '%s' (camera %d%s%s): identity %d was renumbered to %d by a camera restart",
            OVL_KIND(s), OVL_NAME(s), s->camera, s->host[0] ? " on " : "", s->host, s->identity, id);
        s->identity = id;
    } else if (owned == -1) {
        return -1;
    }
    return overlay_remove_owned(s, "left over from the previous run") == -1 ? -1 : 0;
}

/* Keep a saved entry whose device couldn't be reached in the table (marked
 * stale) so it is retried, reused by the next update, or removed at the next
 * stop. Returns 1 if kept. Caller holds overlay_lock. */
static int overlay_keep_stale(const OverlaySlot* s) {
    overlay_dirty = 1;
    OverlaySlot* t = overlay_slot_find(s->kind, s->host, s->camera, s->name, 1);
    if (!t || t->identity >= 0) return 0;
    unsigned gen = t->gen;
    *t = *s;
    t->used = 1;
    t->timer = 0;
    t->gen = gen;
    t->stale = 1;
    LOG_WARN("%s '%s' (camera %d%s%s): device not reachable, removal of identity %d will be retried",
             OVL_KIND(s), OVL_NAME(s), s->camera, s->host[0] ? " on " : "", s->host, s->identity);
    return 1;
}

static int overlay_entry_parse(cJSON* o, OverlaySlot* s) {
    memset(s, 0, sizeof(*s));
    const char* h = cJSON_GetStringValue(cJSON_GetObjectItem(o, "host"));
    const char* u = cJSON_GetStringValue(cJSON_GetObjectItem(o, "user"));
    const char* p = cJSON_GetStringValue(cJSON_GetObjectItem(o, "pass"));
    const char* n = cJSON_GetStringValue(cJSON_GetObjectItem(o, "name"));
    const char* t = cJSON_GetStringValue(cJSON_GetObjectItem(o, "text"));
    cJSON* c  = cJSON_GetObjectItem(o, "camera");
    cJSON* id = cJSON_GetObjectItem(o, "identity");
    if (!cJSON_IsNumber(c) || !cJSON_IsNumber(id) || !t) return 0;
    snprintf(s->host, sizeof(s->host), "%s", h ? h : "");
    snprintf(s->user, sizeof(s->user), "%s", u ? u : "");
    snprintf(s->pass, sizeof(s->pass), "%s", p ? p : "");
    snprintf(s->name, sizeof(s->name), "%s", n ? n : "");
    snprintf(s->text, sizeof(s->text), "%s", t);
    const char* ps = cJSON_GetStringValue(cJSON_GetObjectItem(o, "pos"));
    snprintf(s->pos, sizeof(s->pos), "%s", ps ? ps : "");
    const char* k = cJSON_GetStringValue(cJSON_GetObjectItem(o, "kind"));
    s->kind     = (k && strcmp(k, "image") == 0) ? OVL_IMAGE : OVL_TEXT;
    s->camera   = (int)c->valuedouble;
    s->identity = (int)id->valuedouble;
    return 1;
}

/* Remote leftovers are handled on their own thread so an unreachable device
 * cannot hold up startup, then anything not yet removed (for example while the
 * camera's overlay service was still starting) is retried for two minutes. */
static gpointer overlay_recover_thread(gpointer user_data) {
    cJSON* arr = (cJSON*)user_data;
    cJSON* o;
    cJSON_ArrayForEach(o, arr) {
        OverlaySlot s;
        if (!overlay_entry_parse(o, &s)) continue;
        int r = overlay_recover_try(&s, 0);
        g_mutex_lock(&overlay_lock);
        if (r == -1) overlay_keep_stale(&s);
        else overlay_dirty = 1;
        g_mutex_unlock(&overlay_lock);
    }
    cJSON_Delete(arr);

    /* Network calls run on copies without the lock; a slot changed meanwhile
     * (its generation moved on) is left to whoever changed it. */
    for (int attempt = 0; attempt < 12; attempt++) {
        g_usleep(10 * G_USEC_PER_SEC);
        OverlaySlot copy[MAX_OVERLAY_SLOTS];
        int idx[MAX_OVERLAY_SLOTS], n = 0, pending = 0;
        g_mutex_lock(&overlay_lock);
        for (int i = 0; i < MAX_OVERLAY_SLOTS; i++)
            if (overlay_slots[i].used && overlay_slots[i].stale) { copy[n] = overlay_slots[i]; idx[n++] = i; }
        g_mutex_unlock(&overlay_lock);
        for (int k = 0; k < n; k++) {
            int r = overlay_recover_try(&copy[k], 0);
            g_mutex_lock(&overlay_lock);
            OverlaySlot* s = &overlay_slots[idx[k]];
            if (s->used && s->stale && s->gen == copy[k].gen) {
                if (r == -1) {
                    pending++;
                } else {
                    unsigned gen = s->gen;
                    memset(s, 0, sizeof(*s));
                    s->identity = -1;
                    s->gen = gen + 1;
                    overlay_dirty = 1;
                }
            }
            g_mutex_unlock(&overlay_lock);
        }
        if (!pending) break;
    }
    return NULL;
}

static void overlay_init(void) {
    g_mutex_lock(&overlay_lock);
    for (int i = 0; i < MAX_OVERLAY_SLOTS; i++) {
        if (overlay_slots[i].timer) Runner_Timeout_Cancel(overlay_slots[i].timer);
        memset(&overlay_slots[i], 0, sizeof(overlay_slots[i]));
        overlay_slots[i].identity = -1;
    }
    /* Local leftovers go before any rule can fire, so a fresh overlay with the
     * same text is never taken for a stale one. */
    cJSON* saved = Files_Read(OVERLAY_STATE_FILE);
    cJSON* remote = cJSON_CreateArray();
    int kept = 0;
    cJSON* o;
    if (cJSON_IsArray(saved)) {
        cJSON_ArrayForEach(o, saved) {
            OverlaySlot s;
            if (!overlay_entry_parse(o, &s)) continue;
            if (s.host[0]) cJSON_AddItemToArray(remote, cJSON_Duplicate(o, 1));
            else if (overlay_recover_try(&s, 1) == -1) kept += overlay_keep_stale(&s);
            else overlay_dirty = 1;
        }
    }
    cJSON_Delete(saved);
    g_mutex_unlock(&overlay_lock);
    if (kept || cJSON_GetArraySize(remote) > 0) {
        GThread* th = g_thread_new("overlay-cleanup", overlay_recover_thread, remote);
        g_thread_unref(th);
    } else {
        cJSON_Delete(remote);
    }
}

/* Remove every overlay we still show; called on shutdown. Ones on devices that
 * can't be reached stay in the saved state and are retried at the next start. */
void Actions_Overlay_Cleanup(void) {
    g_mutex_lock(&overlay_lock);
    for (int i = 0; i < MAX_OVERLAY_SLOTS; i++) {
        OverlaySlot* s = &overlay_slots[i];
        if (!s->used) continue;
        if (s->timer) { Runner_Timeout_Cancel(s->timer); s->timer = 0; }
        if (overlay_remove_owned(s, "Event Engine stopping") == -1) continue;
        unsigned gen = s->gen;
        memset(s, 0, sizeof(*s));
        s->identity = -1;
        s->gen = gen + 1;
    }
    overlay_save_locked();
    g_mutex_unlock(&overlay_lock);
}

/* Optional text styling (font_size, bg_color, outline_color). Each one is sent
 * only when set, so existing rules keep the camera's defaults, and an update
 * without it leaves the overlay's current style as it is. The camera checks the
 * values (font size range: getOverlayCapabilities). */
static void overlay_add_text_style(cJSON *params, cJSON *cfg) {
    cJSON *fs = cJSON_GetObjectItem(cfg, "font_size");
    int font_size = 0;
    if (cJSON_IsNumber(fs))
        font_size = (int)fs->valuedouble;
    else if (cJSON_IsString(fs))
        font_size = atoi(fs->valuestring);
    if (font_size > 0)
        cJSON_AddNumberToObject(params, "fontSize", font_size);

    const char *bg = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "bg_color"));
    if (bg && bg[0])
        cJSON_AddStringToObject(params, "textBGColor", bg);
    const char *ol = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "outline_color"));
    if (ol && ol[0])
        cJSON_AddStringToObject(params, "textOLColor", ol);
}

static void action_overlay(const char* rule_id, cJSON* cfg, cJSON* trigger_data, int kind) {
    const char* atype = kind == OVL_IMAGE ? "overlay_image" : "overlay_text";
    int camera = 1;
    cJSON* ch = cJSON_GetObjectItem(cfg, "channel");
    if (ch) camera = (int)(cJSON_IsString(ch) ? atof(ch->valuestring) : ch->valuedouble);
    if (camera < 1 || camera > MAX_OVERLAY_CAMERAS) camera = 1;

    /* Slots store at most 63 bytes of the name; look it up the same way. */
    char name[64];
    const char* name_cfg = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "overlay"));
    snprintf(name, sizeof(name), "%s", name_cfg ? name_cfg : "");
    const char* op = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "operation"));
    int clearing = (op && strcmp(op, "clear") == 0);

    char host[128] = "";
    const char* ruser = "";
    const char* rpass = "";
    if (!get_remote_target(cfg, host, sizeof(host), &ruser, &rpass)) host[0] = '\0';

    if (clearing) {
        overlay_clear(kind, host, camera, name, "cleared by action");
        return;
    }

    /* text holds what is shown: the overlay text, or the image's overlayPath */
    const char* text_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, kind == OVL_IMAGE ? "image" : "text"));
    if (!text_tmpl || (kind == OVL_IMAGE && !text_tmpl[0])) {
        if (kind == OVL_IMAGE) LOG_ACTION_ERR("overlay_image: no image selected");
        return;
    }
    char* text = Actions_Expand_Template(text_tmpl, trigger_data);
    if (kind == OVL_IMAGE && !strchr(text, '/')) {
        /* The camera wants the full path; accept a bare file name too. */
        size_t n = strlen(text) + sizeof("/etc/overlays/");
        char* full = malloc(n);
        if (full) { snprintf(full, n, "/etc/overlays/%s", text); free(text); text = full; }
    }

    /* Dynamic text: the overlay shows the marker, the expanded text goes to settext. */
    int dyn = kind == OVL_TEXT ? Overlay_Dynamic_Index(cfg) : 0;
    char* message = NULL;
    if (dyn) {
        char marker[8];
        snprintf(marker, sizeof(marker), "#D%d", dyn);
        message = text;
        text = strdup(marker);
        if (!text) { free(message); return; }
    }

    const char* position   = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "position"));
    const char* text_color = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "text_color"));
    if (!position)   position   = "topLeft";
    if (!text_color) text_color = "white";

    /* "keep" leaves the overlay's current position untouched; "custom" uses
     * explicit normalized coordinates (pos_x/pos_y, range -1..1). Otherwise a
     * preset name (topLeft, bottomRight, …) is sent. */
    int keep_position   = (strcmp(position, "keep")   == 0);
    int custom_position = (strcmp(position, "custom") == 0);

    cJSON* dur_j = cJSON_GetObjectItem(cfg, "duration");
    int duration = dur_j ? (int)(cJSON_IsString(dur_j) ? atof(dur_j->valuestring) : dur_j->valuedouble) : 0;

    g_mutex_lock(&overlay_lock);
    OverlaySlot* s = overlay_slot_find(kind, host, camera, name, 1);
    if (!s) {
        g_mutex_unlock(&overlay_lock);
        free(text);
        free(message);
        LOG_ACTION_ERR("%s: more than %d overlays in use, '%s' not shown", atype, MAX_OVERLAY_SLOTS, name);
        return;
    }
    snprintf(s->user, sizeof(s->user), "%s", ruser);
    snprintf(s->pass, sizeof(s->pass), "%s", rpass);

    /* Only update an overlay that is still ours. If we can't tell (-1), update
     * it anyway rather than leave a duplicate behind. */
    int reuse = 0;
    if (s->identity >= 0) {
        int owned = overlay_owned(s);
        if (owned == 0) {
            LOG("%s '%s' (camera %d): identity %d is gone or now another overlay's, creating a new one",
                OVL_KIND(s), OVL_NAME(s), s->camera, s->identity);
            s->identity = -1;
        }
        reuse = (owned != 0);
    }

    char* err = NULL;
    char sent_pos[48] = "";
    /* An overlay already showing the marker needs no call: only its text changes. */
    int attempts = (dyn && reuse && strcmp(s->text, text) == 0) ? 0 : 2;
    for (int attempt = 0; attempt < attempts; attempt++) {
        cJSON* req = cJSON_CreateObject();
        cJSON_AddStringToObject(req, "apiVersion", "1.0");
        cJSON_AddStringToObject(req, "method", kind == OVL_IMAGE ? (reuse ? "setImage" : "addImage")
                                                                 : (reuse ? "setText"  : "addText"));
        cJSON* params = cJSON_AddObjectToObject(req, "params");
        cJSON_AddNumberToObject(params, "camera", camera);
        cJSON_AddStringToObject(params, OVL_CONTENT_KEY(kind), text);
        if (reuse)
            cJSON_AddNumberToObject(params, "identity", s->identity);
        /* Send position and textColor on setText too — the overlay may be cleared
         * and need repositioning. When "keep" is selected, omit position so the
         * camera retains whatever position the user set manually. */
        if (custom_position) {
            cJSON* px = cJSON_GetObjectItem(cfg, "pos_x");
            cJSON* py = cJSON_GetObjectItem(cfg, "pos_y");
            double x = px ? (cJSON_IsString(px) ? atof(px->valuestring) : px->valuedouble) : -0.99;
            double y = py ? (cJSON_IsString(py) ? atof(py->valuestring) : py->valuedouble) : -0.99;
            cJSON* pos = cJSON_AddArrayToObject(params, "position");
            cJSON_AddItemToArray(pos, cJSON_CreateNumber(x));
            cJSON_AddItemToArray(pos, cJSON_CreateNumber(y));
        } else if (strcmp(position, "top") == 0 || strcmp(position, "bottom") == 0) {
            /* Camera firmware ignores "top"/"bottom" string presets (falls back to
             * left), so send centre as normalized coordinates instead. */
            cJSON* pos = cJSON_AddArrayToObject(params, "position");
            cJSON_AddItemToArray(pos, cJSON_CreateNumber(0.0));
            cJSON_AddItemToArray(pos, cJSON_CreateNumber(strcmp(position, "top") == 0 ? -0.95 : 0.95));
        } else if (!keep_position) {
            cJSON_AddStringToObject(params, "position", position);
        }
        if (kind == OVL_TEXT) {
            cJSON_AddStringToObject(params, "textColor", text_color);
            overlay_add_text_style(params, cfg);
        }
        overlay_pos_str(cJSON_GetObjectItem(params, "position"), sent_pos, sizeof(sent_pos));

        char* body = cJSON_PrintUnformatted(req);
        cJSON_Delete(req);
        char* resp_str = overlay_post(s, body);
        free(body);

        free(err);
        err = NULL;
        cJSON* resp_j = resp_str ? cJSON_Parse(resp_str) : NULL;
        free(resp_str);
        cJSON* e = resp_j ? cJSON_GetObjectItem(resp_j, "error") : NULL;
        if (!resp_j || e) {
            const char* m = e ? cJSON_GetStringValue(cJSON_GetObjectItem(e, "message")) : NULL;
            char why[CURL_ERROR_SIZE];
            if (!m) m = s->host[0] ? remote_failure_text(why, sizeof(why)) : "no response from the device";
            err = strdup(m);
            cJSON_Delete(resp_j);
            /* setText also fails on a bad value; only start over if the overlay
             * really went away, otherwise the one on screen would be orphaned. */
            if (reuse && overlay_owned(s) == 0) { reuse = 0; s->identity = -1; continue; }
            break;
        }
        if (!reuse) {
            cJSON* id_j = cJSON_GetObjectItem(cJSON_GetObjectItem(resp_j, "data"), "identity");
            s->identity = cJSON_IsNumber(id_j) ? (int)id_j->valuedouble : -1;
            if (s->identity < 0) err = strdup("no identity returned");
        }
        cJSON_Delete(resp_j);
        break;
    }

    if (!err && dyn) {
        char req[OVERLAY_TEXT_MAX * 3 + 96]; /* every byte may become %XX */
        if (Overlay_Settext_Query(req, sizeof(req), dyn, camera, message) < 0) {
            err = strdup("text too long");
        } else {
            char* resp = VAPIX_GET(cfg, req);
            if (!resp) {
                char why[CURL_ERROR_SIZE];
                err = strdup(host[0] ? remote_failure_text(why, sizeof(why)) : "no response from the device");
            } else {
                if (strstr(resp, "\"error\"")) err = strdup(resp);
                free(resp);
            }
        }
        /* The overlay exists even if the text could not be sent: keep it, report it. */
        if (err && s->identity >= 0) {
            snprintf(s->text, sizeof(s->text), "%s", text);
            overlay_dirty = 1;
        }
    }
    if (err) {
        if (s->identity < 0) overlay_slot_release(s, "failed");
        g_mutex_unlock(&overlay_lock);
        LOG_ACTION_ERR("%s: camera %d%s%s: %s", atype, camera, host[0] ? " on " : "", host, err);
        free(err);
        free(text);
        free(message);
        return;
    }
    /* With "keep" the position of an updated overlay is unchanged, and that of a
     * new one is the camera's default, which we don't know. */
    int added = (s->identity >= 0 && !reuse);
    if (sent_pos[0] || added)
        snprintf(s->pos, sizeof(s->pos), "%s", sent_pos);
    snprintf(s->text, sizeof(s->text), "%s", text);
    free(text);
    free(message);
    s->stale = 0;
    overlay_dirty = 1;

    /* Re-firing restarts the duration rather than letting the earlier timer end it. */
    if (s->timer) { Runner_Timeout_Cancel(s->timer); s->timer = 0; }
    s->gen++;
    if (duration > 0) {
        OverlayTimer* t = g_new(OverlayTimer, 1);
        t->idx = (int)(s - overlay_slots);
        t->gen = s->gen;
        s->timer = Runner_Timeout_Add_Seconds((guint)duration, overlay_timer_cb, t, g_free);
    }
    g_mutex_unlock(&overlay_lock);

    if (duration == 0 && rule_id) {
        cJSON* wa = cJSON_GetObjectItem(cfg, "while_active");
        if (wa && cJSON_IsTrue(wa)) {
            WhileActiveEntry e = {0};
            snprintf(e.rule_id, sizeof(e.rule_id), "%s", rule_id);
            snprintf(e.atype,   sizeof(e.atype),   "%s", atype);
            snprintf(e.overlay_name, sizeof(e.overlay_name), "%s", name);
            e.overlay_channel = camera;
            WA_SET_REMOTE(e, cfg);
            while_active_register(&e);
        }
    }
}

static void action_overlay_text(const char* rule_id, cJSON* cfg, cJSON* trigger_data) {
    action_overlay(rule_id, cfg, trigger_data, OVL_TEXT);
}

static void action_overlay_image(const char* rule_id, cJSON* cfg, cJSON* trigger_data) {
    action_overlay(rule_id, cfg, trigger_data, OVL_IMAGE);
}

/* ptz_preset */
static void action_ptz_preset(cJSON* cfg) {
    int channel = 1;
    cJSON* ch = cJSON_GetObjectItem(cfg, "channel");
    if (ch) channel = (int)ch->valuedouble;

    const char* preset = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "preset"));
    if (!preset) {
        cJSON* pid = cJSON_GetObjectItem(cfg, "preset_id");
        if (!pid) {
            LOG_ACTION_ERR("ptz_preset: neither preset name nor preset_id provided");
            return;
        }
        char req[128];
        snprintf(req, sizeof(req), "com/ptz.cgi?camera=%d&gotoserverpresetno=%d",
                 channel, (int)pid->valuedouble);
        char* resp = VAPIX_GET(cfg, req);
        if (resp) free(resp);
    } else {
        char req[256];
        snprintf(req, sizeof(req), "com/ptz.cgi?camera=%d&gotoserverpresetname=%s",
                 channel, preset);
        char* resp = VAPIX_GET(cfg, req);
        if (resp) free(resp);
    }
}

/* io_flash — flash one or more output ports with millisecond timing.
 * "sequence" lights the ports one after another (A, B, A, B, ...), "together"
 * lights them all at once. A run ends when its flash count or time limit is
 * reached or, with neither set, when its rule is disabled, edited or deleted;
 * every port is left inactive when it ends. Each run is driven by its own
 * worker thread; runs are started from the main loop or the HTTP thread
 * (manual fire / Test) and stopped from either, so the run table is guarded
 * by io_flash_lock. */
#define IO_FLASH_MAX_RUNS  16
#define IO_FLASH_MAX_PORTS 8
#define IO_FLASH_TEST_US   (10 * G_USEC_PER_SEC) /* cap for unlimited runs started by Test */

/* No VAPIX call is ever made while holding io_flash_lock: the worker marks
 * its run busy, copies what it needs, and unlocks for the request. Whoever
 * ends a run waits for an in-flight request (busy) to finish, frees the slot,
 * and sends the final all-off itself after unlocking, so that request always
 * lands before anything the caller sets next. */
typedef struct {
    int     used;
    int     busy;             /* worker has a VAPIX request in flight */
    int     stop_req;         /* an ender is waiting: start no further request */
    guint   gen;              /* identifies this run to its worker thread */
    char    rule_id[64];      /* "" = started by the action Test button */
    int     check_enabled;    /* rule was enabled at start: stop if it gets disabled */
    char    host[192];        /* "" = local device */
    char    user[64];
    char    pass[128];
    int     ports[IO_FLASH_MAX_PORTS]; /* 1-based, in flash order */
    int     nports;
    guint32 mask;
    int     together;
    int     on_ms;
    int     off_ms;
    int     cycles_left;      /* -1 = no count limit */
    gint64  end_us;           /* monotonic deadline, 0 = no time limit */
    int     idx;              /* sequence position of the port lit next / now */
    int     lit;              /* 1 = inside an on period */
} IoFlashRun;

/* What is needed to switch a run's ports without holding the lock. */
typedef struct {
    char host[192];
    char user[64];
    char pass[128];
    int  ports[IO_FLASH_MAX_PORTS];
    int  nports;
} IoFlashSnap;

static IoFlashRun io_flash_runs[IO_FLASH_MAX_RUNS];
static GMutex     io_flash_lock;
static GCond      io_flash_cond;   /* broadcast whenever a run ends or a request completes */
static guint      io_flash_gen;

static void io_flash_snap(const IoFlashRun* r, IoFlashSnap* s) {
    memcpy(s->host, r->host, sizeof(s->host));
    memcpy(s->user, r->user, sizeof(s->user));
    memcpy(s->pass, r->pass, sizeof(s->pass));
    memcpy(s->ports, r->ports, sizeof(s->ports));
    s->nports = r->nports;
}

/* One setPorts call per edge. The camera switches the listed ports in order,
 * about 20 ms apart, so the ports turning off are listed first: at a colour
 * change the previous output goes off just before the next comes on, so two
 * colours are never mixed (at the cost of a ~20 ms dark moment).
 * lit_idx: -1 = all off, -2 = all on, otherwise the single port index to light. */
static int io_flash_apply(const IoFlashSnap* r, int lit_idx) {
    char body[768];
    size_t n = (size_t)snprintf(body, sizeof(body),
        "{\"apiVersion\":\"1.0\",\"method\":\"setPorts\",\"params\":{\"ports\":[");
    int first = 1;
    for (int want_on = 0; want_on < 2; want_on++) {
        for (int i = 0; i < r->nports && n < sizeof(body); i++) {
            int on = (lit_idx == -2 || lit_idx == i);
            if (on != want_on) continue;
            n += (size_t)snprintf(body + n, sizeof(body) - n,
                "%s{\"port\":\"%d\",\"state\":\"%s\"}",
                first ? "" : ",", r->ports[i] - 1, on ? "closed" : "open");
            first = 0;
        }
    }
    if (n < sizeof(body)) snprintf(body + n, sizeof(body) - n, "]}}");
    char* resp = r->host[0]
        ? remote_vapix_post(r->host, r->user, r->pass, "io/portmanagement.cgi", body)
        : Vapix_Post("io/portmanagement.cgi", body);
    int ok = resp && !strstr(resp, "\"error\"");
    if (resp) free(resp);
    return ok;
}

/* Caller holds io_flash_lock. Ends run r: waits for its in-flight request,
 * frees the slot and appends its ports to offs[] for the caller to switch off
 * (with io_flash_send_offs) after unlocking. Returns 0 if r had already ended. */
static int io_flash_end_locked(IoFlashRun* r, const char* why, IoFlashSnap* offs, int* noffs) {
    guint gen = r->gen;
    if (r->used) r->stop_req = 1;
    while (r->used && r->gen == gen && r->busy)
        g_cond_wait(&io_flash_cond, &io_flash_lock);
    if (!r->used || r->gen != gen) return 0;
    io_flash_snap(r, &offs[(*noffs)++]);
    LOG("io_flash: stopped for rule %s (%s)", r->rule_id[0] ? r->rule_id : "test", why);
    r->used = 0;
    g_cond_broadcast(&io_flash_cond);
    return 1;
}

static void io_flash_send_offs(const IoFlashSnap* offs, int noffs) {
    for (int i = 0; i < noffs; i++) io_flash_apply(&offs[i], -1);
}

/* Caller holds io_flash_lock. Sleeps until deadline_us (monotonic); returns 0
 * if the run ended or a stop was requested in the meantime. */
static int io_flash_wait(IoFlashRun* r, guint gen, gint64 deadline_us) {
    while (r->used && r->gen == gen && !r->stop_req) {
        if (g_get_monotonic_time() >= deadline_us) return 1;
        g_cond_wait_until(&io_flash_cond, &io_flash_lock, deadline_us);
    }
    return 0;
}

/* Each run has a worker thread so the blocking VAPIX call of every edge (about
 * 80 ms on the device) never stalls the main loop. Edges follow an absolute
 * monotonic schedule so that call time does not accumulate as drift. The
 * first on period is already lit when the thread starts. */
typedef struct { IoFlashRun* r; guint gen; } IoFlashThreadArg;

static gpointer io_flash_thread(gpointer data) {
    IoFlashThreadArg* arg = (IoFlashThreadArg*)data;
    IoFlashRun* r = arg->r;
    guint gen = arg->gen;
    free(arg);
    g_mutex_lock(&io_flash_lock);
    gint64 next = g_get_monotonic_time() + (gint64)r->on_ms * 1000;

    for (;;) {
        gint64 due = (r->end_us && next > r->end_us) ? r->end_us : next;
        if (!io_flash_wait(r, gen, due)) break;

        const char* why = NULL;
        int lit_idx = -1;
        if (r->check_enabled && !RuleEngine_IsEnabled(r->rule_id)) {
            why = "rule disabled or removed";
        } else if (r->end_us && g_get_monotonic_time() >= r->end_us) {
            why = "time limit reached";
        } else {
            int light_now = 1;
            if (r->lit) {
                r->lit = 0;
                int cycle_done = r->together || r->idx == r->nports - 1;
                r->idx = r->together ? 0 : (r->idx + 1) % r->nports;
                if (cycle_done && r->cycles_left > 0 && --r->cycles_left == 0) {
                    why = "flash count reached";
                    light_now = 0;
                } else if (r->off_ms > 0) {
                    next += (gint64)r->off_ms * 1000;
                    light_now = 0;
                }
            }
            if (light_now) {
                lit_idx = r->together ? -2 : r->idx;
                r->lit = 1;
                next += (gint64)r->on_ms * 1000;
            }
        }

        IoFlashSnap snap;
        io_flash_snap(r, &snap);
        r->busy = 1;
        g_mutex_unlock(&io_flash_lock);
        io_flash_apply(&snap, why ? -1 : lit_idx);
        g_mutex_lock(&io_flash_lock);
        r->busy = 0;
        if (why && r->used && r->gen == gen) {
            LOG("io_flash: stopped for rule %s (%s)", r->rule_id[0] ? r->rule_id : "test", why);
            r->used = 0;
        }
        g_cond_broadcast(&io_flash_cond);
        if (why) break;

        gint64 now = g_get_monotonic_time();
        if (next < now - G_USEC_PER_SEC) next = now; /* stalled: resync, don't burst */
    }
    g_mutex_unlock(&io_flash_lock);
    return NULL;
}

/* Caller holds io_flash_lock. Ends every run on host that drives a port in mask. */
static void io_flash_end_ports_locked(const char* host, guint32 mask, const char* why,
                                      IoFlashSnap* offs, int* noffs) {
    for (int i = 0; i < IO_FLASH_MAX_RUNS; i++) {
        IoFlashRun* r = &io_flash_runs[i];
        if (r->used && (r->mask & mask) && strcmp(r->host, host) == 0)
            io_flash_end_locked(r, why, offs, noffs);
    }
}

/* Ends every run on host that drives a port in mask; ports are off on return. */
static void io_flash_end_ports(const char* host, guint32 mask, const char* why) {
    IoFlashSnap offs[IO_FLASH_MAX_RUNS];
    int noffs = 0;
    g_mutex_lock(&io_flash_lock);
    io_flash_end_ports_locked(host, mask, why, offs, &noffs);
    g_mutex_unlock(&io_flash_lock);
    io_flash_send_offs(offs, noffs);
}

static void io_flash_stop_rule(const char* rule_id) {
    if (!rule_id || !rule_id[0]) return;
    IoFlashSnap offs[IO_FLASH_MAX_RUNS];
    int noffs = 0;
    g_mutex_lock(&io_flash_lock);
    for (int i = 0; i < IO_FLASH_MAX_RUNS; i++) {
        IoFlashRun* r = &io_flash_runs[i];
        if (r->used && strcmp(r->rule_id, rule_id) == 0)
            io_flash_end_locked(r, "stopped", offs, &noffs);
    }
    g_mutex_unlock(&io_flash_lock);
    io_flash_send_offs(offs, noffs);
}

void Actions_IoFlash_Stop_Rule(const char* rule_id) {
    io_flash_stop_rule(rule_id);
}

void Actions_IoFlash_Stop_All(void) {
    IoFlashSnap offs[IO_FLASH_MAX_RUNS];
    int noffs = 0;
    g_mutex_lock(&io_flash_lock);
    for (int i = 0; i < IO_FLASH_MAX_RUNS; i++)
        if (io_flash_runs[i].used)
            io_flash_end_locked(&io_flash_runs[i], "engine stopping", offs, &noffs);
    g_mutex_unlock(&io_flash_lock);
    io_flash_send_offs(offs, noffs);
}

/* Accepts "ports": [1, 3] or "ports": "1,3". Returns the number of ports parsed. */
static int io_flash_parse_ports(cJSON* ports_j, int* ports, guint32* mask) {
    int n = 0;
    *mask = 0;
    char buf[128] = "";
    if (cJSON_IsArray(ports_j)) {
        cJSON* p;
        size_t len = 0;
        cJSON_ArrayForEach(p, ports_j) {
            int v = cJSON_IsNumber(p) ? (int)p->valuedouble
                  : (cJSON_IsString(p) ? atoi(p->valuestring) : 0);
            len += (size_t)snprintf(buf + len, sizeof(buf) - len, "%d,", v);
            if (len >= sizeof(buf)) break;
        }
    } else if (cJSON_IsString(ports_j)) {
        snprintf(buf, sizeof(buf), "%s", ports_j->valuestring);
    }
    char* save = NULL;
    for (char* tok = strtok_r(buf, ", ;", &save); tok && n < IO_FLASH_MAX_PORTS;
         tok = strtok_r(NULL, ", ;", &save)) {
        int v = atoi(tok);
        if (v < 1 || v > 32 || (*mask & (1u << (v - 1)))) continue;
        ports[n++] = v;
        *mask |= 1u << (v - 1);
    }
    return n;
}

static int io_flash_clamp(cJSON* j, int def, int lo, int hi) {
    int v = (j && cJSON_IsNumber(j)) ? (int)j->valuedouble
          : (j && cJSON_IsString(j) && j->valuestring[0]) ? atoi(j->valuestring) : def;
    return v < lo ? lo : (v > hi ? hi : v);
}

static void action_io_flash(const char* rule_id, cJSON* cfg) {
    IoFlashRun nr;
    memset(&nr, 0, sizeof(nr));
    nr.nports = io_flash_parse_ports(cJSON_GetObjectItem(cfg, "ports"), nr.ports, &nr.mask);
    if (nr.nports == 0) { LOG_ACTION_ERR("io_flash: no valid output ports (1-32) selected"); return; }

    const char* mode = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "mode"));
    nr.together = (mode && strcmp(mode, "together") == 0) || nr.nports == 1;
    nr.on_ms  = io_flash_clamp(cJSON_GetObjectItem(cfg, "on_ms"), 500, 100, 60000);
    nr.off_ms = io_flash_clamp(cJSON_GetObjectItem(cfg, "off_ms"),
                               nr.together ? nr.on_ms : 0, 0, 60000);

    gint64 now = g_get_monotonic_time();
    const char* stop = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "stop"));
    if (!stop) stop = "count";
    nr.cycles_left = -1;
    if (strcmp(stop, "time") == 0) {
        int secs = io_flash_clamp(cJSON_GetObjectItem(cfg, "duration"), 60, 1, 86400);
        nr.end_us = now + (gint64)secs * G_USEC_PER_SEC;
    } else if (strcmp(stop, "disabled") != 0) {
        nr.cycles_left = io_flash_clamp(cJSON_GetObjectItem(cfg, "count"), 10, 1, 100000);
    }
    if (!rule_id && nr.cycles_left < 0 && !nr.end_us)
        nr.end_us = now + IO_FLASH_TEST_US;

    char hb[sizeof(nr.host)];
    const char* rh = remote_host_scheme(cfg, hb, sizeof(hb));
    const char* ru = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_user"));
    const char* rp = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_pass"));
    if (rh) snprintf(nr.host, sizeof(nr.host), "%s", rh);
    if (ru) snprintf(nr.user, sizeof(nr.user), "%s", ru);
    if (rp) snprintf(nr.pass, sizeof(nr.pass), "%s", rp);
    snprintf(nr.rule_id, sizeof(nr.rule_id), "%s", rule_id ? rule_id : "");
    /* A disabled rule can still be fired by hand; only a change to disabled
     * during the run stops it (edits and deletes stop runs explicitly). */
    nr.check_enabled = rule_id && RuleEngine_IsEnabled(rule_id);

    IoFlashSnap offs[IO_FLASH_MAX_RUNS];
    int noffs = 0;
    g_mutex_lock(&io_flash_lock);

    /* Re-firing the same rule on the same ports refreshes the limits of the
     * running flash without restarting it, so a repeating trigger (e.g. a
     * schedule interval) keeps an unbroken rhythm. */
    int refreshed = 0;
    for (int i = 0; i < IO_FLASH_MAX_RUNS && !refreshed; i++) {
        IoFlashRun* r = &io_flash_runs[i];
        if (!r->used || !rule_id || strcmp(r->rule_id, rule_id) != 0 ||
            r->mask != nr.mask || strcmp(r->host, nr.host) != 0) continue;
        memcpy(r->ports, nr.ports, sizeof(r->ports));
        r->together      = nr.together;
        r->on_ms         = nr.on_ms;
        r->off_ms        = nr.off_ms;
        r->cycles_left   = nr.cycles_left;
        r->end_us        = nr.end_us;
        r->check_enabled = nr.check_enabled;
        refreshed = 1;
    }
    if (refreshed) {
        g_mutex_unlock(&io_flash_lock);
    } else {
        /* A new flash takes over its ports from any other flash driving them. */
        io_flash_end_ports_locked(nr.host, nr.mask, "ports taken over by another flash", offs, &noffs);

        IoFlashRun* slot = NULL;
        for (int i = 0; i < IO_FLASH_MAX_RUNS && !slot; i++)
            if (!io_flash_runs[i].used) slot = &io_flash_runs[i];
        if (!slot) {
            g_mutex_unlock(&io_flash_lock);
            io_flash_send_offs(offs, noffs);
            LOG_ACTION_ERR("io_flash: too many flashes running (max %d)", IO_FLASH_MAX_RUNS);
            return;
        }
        *slot = nr;
        slot->used = 1;
        slot->busy = 1;  /* first edge below is sent without the lock */
        slot->gen  = ++io_flash_gen;
        slot->lit  = 1;
        guint gen = slot->gen;
        IoFlashSnap snap;
        io_flash_snap(slot, &snap);
        g_mutex_unlock(&io_flash_lock);

        io_flash_send_offs(offs, noffs);
        int ok = io_flash_apply(&snap, nr.together ? -2 : 0);

        g_mutex_lock(&io_flash_lock);
        slot->busy = 0;
        g_cond_broadcast(&io_flash_cond);
        const char* err = NULL;
        if (!slot->used || slot->gen != gen || slot->stop_req) {
            /* Stopped while the first edge was in flight; whoever stopped it switches it off. */
        } else if (!ok) {
            err = "io_flash: could not set output ports — check they exist and are configured as outputs";
        } else {
            IoFlashThreadArg* targ = malloc(sizeof(*targ));
            GThread* th = NULL;
            if (targ) {
                targ->r   = slot;
                targ->gen = gen;
                th = g_thread_try_new("io_flash", io_flash_thread, targ, NULL);
            }
            if (th) {
                g_thread_unref(th);
                LOG("io_flash: started for rule %s (%d port%s, %s, %d/%d ms)",
                    rule_id ? rule_id : "test", nr.nports, nr.nports == 1 ? "" : "s",
                    nr.together ? "together" : "sequence", nr.on_ms, nr.off_ms);
            } else {
                free(targ);
                err = "io_flash: could not start worker thread";
            }
        }
        IoFlashSnap fail_off[1];
        int nfail = 0;
        if (err) io_flash_end_locked(slot, "start failed", fail_off, &nfail);
        g_mutex_unlock(&io_flash_lock);
        if (err) {
            io_flash_send_offs(fail_off, nfail);
            LOG_ACTION_ERR("%s", err);
            return;
        }
    }

    if (rule_id) {
        cJSON* wa = cJSON_GetObjectItem(cfg, "while_active");
        if (wa && cJSON_IsTrue(wa)) {
            WhileActiveEntry e = {0};
            snprintf(e.rule_id, sizeof(e.rule_id), "%s", rule_id);
            snprintf(e.atype,   sizeof(e.atype),   "io_flash");
            WA_SET_REMOTE(e, cfg);
            while_active_register(&e);
        }
    }
}

/* io_output via io/portmanagement.cgi. Ports are 1-based in the UI and 0-based
 * strings in the API; UI "active" = "closed", "inactive" = "open".
 * Takes one port ("port" + "state") or several ("ports": [{"port":1,"state":
 * "active"}, ...]). All ports are set by one setPorts call with the inactive
 * ones listed first: the camera switches listed ports in order, so a colour
 * change never shows a wrong colour on the way. With a duration or
 * while_active the ports return to the states they had before the action; a
 * single timed port uses setStateSequence so the camera restores it, several
 * are restored together by one setPorts call from a timer. */
static int io_output_parse(cJSON* cfg, IoOutPort* out) {
    int n = 0;
    cJSON* arr = cJSON_GetObjectItem(cfg, "ports");
    cJSON* single = NULL;
    if (!cJSON_IsArray(arr)) {
        single = cJSON_CreateArray();
        cJSON* one = cJSON_CreateObject();
        cJSON* p = cJSON_GetObjectItem(cfg, "port");
        cJSON_AddNumberToObject(one, "port", p ? p->valuedouble : 0);
        const char* st = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "state"));
        cJSON_AddStringToObject(one, "state", st ? st : "active");
        cJSON_AddItemToArray(single, one);
        arr = single;
    }
    cJSON* it;
    cJSON_ArrayForEach(it, arr) {
        cJSON* p = cJSON_GetObjectItem(it, "port");
        int port = !p ? 0 : cJSON_IsNumber(p) ? (int)p->valuedouble
                 : cJSON_IsString(p) ? atoi(p->valuestring) : 0;
        if (port < 1 || port > 32) continue;
        const char* st = cJSON_GetStringValue(cJSON_GetObjectItem(it, "state"));
        int closed = !st || strcmp(st, "inactive") != 0;
        int k = 0;
        while (k < n && out[k].port != port) k++;
        if (k == n) {
            if (n == IO_OUT_MAX_PORTS) break;
            out[n++].port = port;
        }
        out[k].closed = closed;
    }
    if (single) cJSON_Delete(single);
    return n;
}

/* setPorts body for ps, ports turning off listed first. */
static void io_output_body(char* body, size_t sz, const IoOutPort* ps, int n) {
    size_t len = (size_t)snprintf(body, sz,
        "{\"apiVersion\":\"1.0\",\"method\":\"setPorts\",\"params\":{\"ports\":[");
    int first = 1;
    for (int want_closed = 0; want_closed < 2; want_closed++) {
        for (int i = 0; i < n && len < sz; i++) {
            if (ps[i].closed != want_closed) continue;
            len += (size_t)snprintf(body + len, sz - len,
                "%s{\"port\":\"%d\",\"state\":\"%s\"}",
                first ? "" : ",", ps[i].port - 1, ps[i].closed ? "closed" : "open");
            first = 0;
        }
    }
    if (len < sz) snprintf(body + len, sz - len, "]}}");
}

/* Fills restore[k] with port k's current state for every port not yet known. */
static void io_output_current_states(cJSON* cfg, const IoOutPort* ps, int n,
                                     IoOutPort* restore, int* known) {
    char* resp = VAPIX_POST(cfg, "io/portmanagement.cgi", "{\"apiVersion\":\"1.0\",\"method\":\"getPorts\"}");
    cJSON* root = resp ? cJSON_Parse(resp) : NULL;
    free(resp);
    cJSON* item;
    cJSON_ArrayForEach(item, cJSON_GetObjectItem(cJSON_GetObjectItem(root, "data"), "items")) {
        const char* p  = cJSON_GetStringValue(cJSON_GetObjectItem(item, "port"));
        const char* st = cJSON_GetStringValue(cJSON_GetObjectItem(item, "state"));
        if (!p || !st) continue;
        for (int k = 0; k < n; k++)
            if (!known[k] && atoi(p) == ps[k].port - 1) {
                restore[k].closed = strcmp(st, "closed") == 0;
                known[k] = 1;
            }
    }
    cJSON_Delete(root);
}

/* Restore bookkeeping. A port changed by a timed or while_active io_output
 * returns to the state it had before the first of any overlapping actions,
 * whichever rules they belong to; reading the port again during another
 * action's pulse would record that pulse as the state to return to and leave
 * the port stuck. Pending timed restores are tracked per device and port. */
#define IO_OUT_MAX_PENDING 32

typedef struct {
    int       used;
    guint     source;
    int       restore_by_timer; /* 0 = the camera restores (single-port setStateSequence) */
    char      host[192];
    char      user[64];
    char      pass[128];
    int       n;
    IoOutPort restore[IO_OUT_MAX_PORTS];
} IoOutPending;

static IoOutPending io_out_pending[IO_OUT_MAX_PENDING];
static GMutex       io_out_lock;

static void io_output_post_restore(const char* host, const char* user, const char* pass,
                                   const IoOutPort* restore, int n) {
    char body[1024];
    io_output_body(body, sizeof(body), restore, n);
    char* resp = host[0]
        ? remote_vapix_post(host, user, pass, "io/portmanagement.cgi", body)
        : Vapix_Post("io/portmanagement.cgi", body);
    if (resp) free(resp);
}

static gboolean io_out_pending_cb(gpointer data) {
    IoOutPending* p = (IoOutPending*)data;
    guint me = Runner_Current_Timer();
    IoOutPending copy;
    int fire = 0;
    g_mutex_lock(&io_out_lock);
    if (p->used && p->source == me) {
        fire = p->restore_by_timer && p->n > 0;
        copy = *p;
        p->used = 0;
    }
    g_mutex_unlock(&io_out_lock);
    if (fire) io_output_post_restore(copy.host, copy.user, copy.pass, copy.restore, copy.n);
    return G_SOURCE_REMOVE;
}

static gboolean io_out_lone_cb(gpointer data) {
    IoOutPending* p = (IoOutPending*)data;
    io_output_post_restore(p->host, p->user, p->pass, p->restore, p->n);
    free(p);
    return G_SOURCE_REMOVE;
}

/* Fills restore[k] for each port another action on host is still holding (a
 * pending timed restore or an active while_active) and sets known[k]. */
static void io_output_held_states(const char* host, const IoOutPort* ps, int n,
                                  IoOutPort* restore, int* known) {
    g_mutex_lock(&io_out_lock);
    for (int i = 0; i < IO_OUT_MAX_PENDING; i++) {
        IoOutPending* p = &io_out_pending[i];
        if (!p->used || strcmp(p->host, host) != 0) continue;
        for (int j = 0; j < p->n; j++)
            for (int k = 0; k < n; k++)
                if (!known[k] && p->restore[j].port == ps[k].port) {
                    restore[k].closed = p->restore[j].closed;
                    known[k] = 1;
                }
    }
    g_mutex_unlock(&io_out_lock);
    g_mutex_lock(&state_lock);
    for (int i = 0; i < while_active_count; i++) {
        WhileActiveEntry* e = &while_active_entries[i];
        if (strcmp(e->atype, "io_output") != 0 || strcmp(e->remote_host, host) != 0) continue;
        for (int j = 0; j < e->io_n; j++)
            for (int k = 0; k < n; k++)
                if (!known[k] && e->io_restore[j].port == ps[k].port) {
                    restore[k].closed = e->io_restore[j].closed;
                    known[k] = 1;
                }
    }
    g_mutex_unlock(&state_lock);
}

/* Removes ps' ports from every other pending timed restore on host, so this
 * action alone restores them. Ports a running camera sequence would still
 * restore are written to seq_ports[]; returns how many. */
static int io_out_pending_claim(const char* host, const IoOutPort* ps, int n, int* seq_ports) {
    int ns = 0;
    g_mutex_lock(&io_out_lock);
    for (int i = 0; i < IO_OUT_MAX_PENDING; i++) {
        IoOutPending* p = &io_out_pending[i];
        if (!p->used || strcmp(p->host, host) != 0) continue;
        int w = 0;
        for (int j = 0; j < p->n; j++) {
            int taken = 0;
            for (int k = 0; k < n; k++) if (p->restore[j].port == ps[k].port) taken = 1;
            if (!taken) p->restore[w++] = p->restore[j];
            else if (!p->restore_by_timer && ns < IO_OUT_MAX_PORTS) seq_ports[ns++] = p->restore[j].port;
        }
        p->n = w;
        if (w == 0) {
            if (p->source) Runner_Timeout_Cancel(p->source);
            p->used = 0;
        }
    }
    g_mutex_unlock(&io_out_lock);
    return ns;
}

static void io_out_pending_add(const char* host, const char* user, const char* pass,
                               const IoOutPort* restore, int n, int restore_by_timer, guint ms) {
    g_mutex_lock(&io_out_lock);
    IoOutPending* p = NULL;
    for (int i = 0; i < IO_OUT_MAX_PENDING && !p; i++)
        if (!io_out_pending[i].used) p = &io_out_pending[i];
    if (!p) {
        g_mutex_unlock(&io_out_lock);
        LOG_WARN("io_output: too many timed outputs pending (%d)", IO_OUT_MAX_PENDING);
        /* Still restore, just without overlap tracking. */
        if (restore_by_timer) {
            IoOutPending* lone = calloc(1, sizeof(*lone));
            if (!lone) return;
            lone->n = n;
            snprintf(lone->host, sizeof(lone->host), "%s", host);
            snprintf(lone->user, sizeof(lone->user), "%s", user);
            snprintf(lone->pass, sizeof(lone->pass), "%s", pass);
            memcpy(lone->restore, restore, sizeof(IoOutPort) * (size_t)n);
            Runner_Timeout_Add(ms, io_out_lone_cb, lone, NULL);
        }
        return;
    }
    memset(p, 0, sizeof(*p));
    p->used = 1;
    p->restore_by_timer = restore_by_timer;
    snprintf(p->host, sizeof(p->host), "%s", host);
    snprintf(p->user, sizeof(p->user), "%s", user);
    snprintf(p->pass, sizeof(p->pass), "%s", pass);
    p->n = n;
    memcpy(p->restore, restore, sizeof(IoOutPort) * (size_t)n);
    p->source = Runner_Timeout_Add(ms, io_out_pending_cb, p, NULL);
    g_mutex_unlock(&io_out_lock);
}

static void action_io_output(const char* rule_id, cJSON* cfg) {
    IoOutPort ps[IO_OUT_MAX_PORTS];
    int n = io_output_parse(cfg, ps);
    if (n == 0) { LOG_ACTION_ERR("io_output: no valid port (1-32) selected"); return; }

    char hb[192];
    const char* rh = remote_host_scheme(cfg, hb, sizeof(hb));
    const char* ru = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_user"));
    const char* rp = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_pass"));
    const char* host = rh ? rh : "";

    /* Setting a port directly takes it over from any flash driving it. */
    guint32 mask = 0;
    for (int i = 0; i < n; i++) mask |= 1u << (ps[i].port - 1);
    io_flash_end_ports(host, mask, "port set by an I/O Output action");

    cJSON* dur = cJSON_GetObjectItem(cfg, "duration");
    int timed = dur && cJSON_IsNumber(dur) && dur->valuedouble > 0;
    guint ms = timed ? (guint)(dur->valuedouble * 1000) : 0;
    cJSON* wa = cJSON_GetObjectItem(cfg, "while_active");
    int want_wa = !timed && rule_id && wa && cJSON_IsTrue(wa);

    /* States to return to: those from before the first of any overlapping
     * actions, else the current ones, else the opposite of what is set now. */
    IoOutPort restore[IO_OUT_MAX_PORTS];
    int known[IO_OUT_MAX_PORTS] = {0};
    if (timed || want_wa) {
        int all = 1;
        for (int k = 0; k < n; k++) { restore[k].port = ps[k].port; restore[k].closed = !ps[k].closed; }
        io_output_held_states(host, ps, n, restore, known);
        for (int k = 0; k < n; k++) all &= known[k];
        if (!all) io_output_current_states(cfg, ps, n, restore, known);
    }

    if (timed) {
        int seq_ports[IO_OUT_MAX_PORTS];
        int ns = io_out_pending_claim(host, ps, n, seq_ports);
        /* A camera-timed pulse from another action would override setPorts
         * when it ends; replace it (a single port is replaced by its own
         * sequence below). */
        for (int i = 0; i < ns && n > 1; i++) {
            int closed = 0;
            for (int k = 0; k < n; k++) if (ps[k].port == seq_ports[i]) closed = ps[k].closed;
            char cancel[256];
            snprintf(cancel, sizeof(cancel),
                "{\"apiVersion\":\"1.0\",\"method\":\"setStateSequence\",\"params\":{\"port\":\"%d\","
                "\"sequence\":[{\"state\":\"%s\",\"time\":0}]}}",
                seq_ports[i] - 1, closed ? "closed" : "open");
            char* r = VAPIX_POST(cfg, "io/portmanagement.cgi", cancel);
            if (r) free(r);
        }
    }

    char body[1024];
    if (timed && n == 1) {
        snprintf(body, sizeof(body),
            "{\"apiVersion\":\"1.0\",\"method\":\"setStateSequence\","
            "\"params\":{\"port\":\"%d\",\"sequence\":["
            "{\"state\":\"%s\",\"time\":%u},"
            "{\"state\":\"%s\",\"time\":0}]}}",
            ps[0].port - 1, ps[0].closed ? "closed" : "open", ms,
            restore[0].closed ? "closed" : "open");
    } else {
        io_output_body(body, sizeof(body), ps, n);
    }
    char* resp = VAPIX_POST(cfg, "io/portmanagement.cgi", body);
    int ok = resp && !strstr(resp, "\"error\"");
    if (resp) free(resp);
    if (!ok) {
        LOG_ACTION_ERR("io_output: could not set port(s) — check they exist and are configured as outputs");
        return;
    }

    if (timed)
        io_out_pending_add(host, ru ? ru : "", rp ? rp : "", restore, n, n > 1, ms);

    if (want_wa) {
        WhileActiveEntry e = {0};
        snprintf(e.rule_id, sizeof(e.rule_id), "%s", rule_id);
        snprintf(e.atype,   sizeof(e.atype),   "io_output");
        e.io_port = ps[0].port;
        e.io_n = n;
        memcpy(e.io_restore, restore, sizeof(IoOutPort) * (size_t)n);
        WA_SET_REMOTE(e, cfg);
        while_active_register(&e);
    }
}

/* audio_clip */

/* Resolve a clip name to its numeric MediaClip ID (firmware 12.x+ requires
 * clip=<int>). Returns -1 if not found so callers can fall back to the name. */
static int resolve_clip_id(const char* clip_name) {
    char* resp = Vapix_Get("param.cgi?action=list&group=MediaClip");
    if (!resp) return -1;
    /* Parse lines like: root.MediaClip.M40.Name=Alarm */
    int found_id = -1;
    char* strtok_save1 = NULL;
    char* line = strtok_r(resp, "\n", &strtok_save1);
    int candidate_id = -1;
    while (line) {
        char* cr = strchr(line, '\r');
        if (cr) *cr = '\0';
        const char* prefix = "root.MediaClip.M";
        if (strncmp(line, prefix, strlen(prefix)) == 0) {
            const char* after_prefix = line + strlen(prefix);
            char* dot = strchr(after_prefix, '.');
            if (dot) {
                int mid = 0;
                for (const char* p = after_prefix; p < dot; p++) {
                    if (*p < '0' || *p > '9') { mid = -1; break; }
                    mid = mid * 10 + (*p - '0');
                }
                if (mid >= 0) {
                    const char* field = dot + 1;
                    if (strncmp(field, "Name=", 5) == 0) {
                        const char* val = field + 5;
                        if (strcmp(val, clip_name) == 0)
                            found_id = mid;
                    }
                }
            }
        }
        line = strtok_r(NULL, "\n", &strtok_save1);
    }
    free(resp);
    (void)candidate_id;
    return found_id;
}

static void action_audio_clip(const char* rule_id, cJSON* cfg) {
    const char* clip = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "clip_name"));
    if (!clip || !clip[0]) { LOG_ACTION_ERR("audio_clip: no clip_name"); return; }

    cJSON* volume_j  = cJSON_GetObjectItem(cfg, "volume");
    cJSON* loop_j    = cJSON_GetObjectItem(cfg, "loop_count");
    cJSON* wa_j      = cJSON_GetObjectItem(cfg, "while_active");
    int loop_count   = (loop_j && cJSON_IsNumber(loop_j)) ? (int)loop_j->valuedouble : 1;

    int clip_id = resolve_clip_id(clip);

    char req[512];
    int n;
    if (clip_id >= 0)
        n = snprintf(req, sizeof(req), "mediaclip.cgi?action=play&clip=%d", clip_id);
    else
        n = snprintf(req, sizeof(req), "mediaclip.cgi?action=play&clip=%s", clip);
    if (volume_j  && cJSON_IsNumber(volume_j))
        n += snprintf(req + n, sizeof(req) - n, "&volume=%d", (int)volume_j->valuedouble);
    if (loop_j    && cJSON_IsNumber(loop_j))
        n += snprintf(req + n, sizeof(req) - n, "&repeat=%d", loop_count);
    /* "channel" in older rules is ignored: the Media Clip API has no such
     * parameter, and unknown parameters can make a device refuse the request. */
    (void)n;

    char* resp = VAPIX_GET(cfg, req);
    int ok = vapix_ok(cfg, "audio_clip", resp);
    free(resp);
    if (!ok) return;

    /* Register while_active only for infinite-loop clips (loop_count == 0) */
    if (rule_id && wa_j && cJSON_IsTrue(wa_j) && loop_count == 0) {
        WhileActiveEntry e = {0};
        snprintf(e.rule_id,   sizeof(e.rule_id),   "%s", rule_id);
        snprintf(e.atype,     sizeof(e.atype),     "audio_clip");
        snprintf(e.clip_name, sizeof(e.clip_name), "%s", clip);
        WA_SET_REMOTE(e, cfg);
        while_active_register(&e);
    }
}

/* send_syslog */
static void action_send_syslog(cJSON* cfg, cJSON* trigger_data) {
    const char* msg_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "message"));
    if (!msg_tmpl) { LOG_ACTION_ERR("send_syslog: no message"); return; }
    char* msg = Actions_Expand_Template(msg_tmpl, trigger_data);
    int priority = LOG_INFO;
    const char* lvl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "level"));
    if (lvl) {
        if (strcmp(lvl, "warning") == 0) priority = LOG_WARNING;
        else if (strcmp(lvl, "error") == 0) priority = LOG_ERR;
    }
    syslog(priority, "EventEngine: %s", msg);
    free(msg);
}

/* paging_console_execute — POST /config/rest/paging-console-actions/v1/actions/{id}/execute
 * Fields: action_id (UUID), remote_host (optional, local device if empty), remote_user, remote_pass
 */
static void action_paging_console_execute(cJSON* cfg) {
    const char* action_id = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "action_id"));
    if (!action_id || !action_id[0]) {
        LOG_ACTION_ERR("paging_console_execute: no action_id"); return;
    }
    /* Alphanumerics and hyphens only: the id is spliced into the URL path */
    for (const char* p = action_id; *p; p++) {
        if (!isalnum((unsigned char)*p) && *p != '-') {
            LOG_ACTION_ERR("paging_console_execute: invalid action_id"); return;
        }
    }

    char path[256];
    snprintf(path, sizeof(path),
             "/config/rest/paging-console-actions/v1/actions/%s/execute", action_id);

    char* resp = VAPIX_POST_PATH(cfg, path, "{}");
    if (resp) free(resp);
    else LOG_ACTION_ERR("paging_console_execute: failed for action %s", action_id);
}

/* paging_console_button — GET page, update actionLayout[slot-1], PUT back with {"data":{...}}
 * Fields: page_id (UUID), slot (integer, 1-based), action_id (UUID, empty = clear slot to null),
 *         remote_host (optional), remote_user, remote_pass
 */
static void action_paging_console_button(cJSON* cfg) {
    const char* page_id   = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "page_id"));
    const char* action_id = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "action_id"));
    cJSON* slot_j = cJSON_GetObjectItem(cfg, "slot");

    if (!page_id || !page_id[0]) { LOG_ACTION_ERR("paging_console_button: no page_id"); return; }
    if (!slot_j)                  { LOG_ACTION_ERR("paging_console_button: no slot"); return; }
    int slot = (int)slot_j->valuedouble;
    if (slot < 1 || slot > 32)    { LOG_ACTION_ERR("paging_console_button: slot %d out of range", slot); return; }

    /* Alphanumerics and hyphens only (page_id is spliced into the URL path) */
    for (const char* p = page_id; *p; p++) {
        if (!isalnum((unsigned char)*p) && *p != '-') {
            LOG_ACTION_ERR("paging_console_button: invalid page_id"); return;
        }
    }
    if (action_id && action_id[0]) {
        for (const char* p = action_id; *p; p++) {
            if (!isalnum((unsigned char)*p) && *p != '-') {
                LOG_ACTION_ERR("paging_console_button: invalid action_id"); return;
            }
        }
    }

    /* Step 1: GET the current page to read the full actionLayout array */
    char get_path[256];
    snprintf(get_path, sizeof(get_path),
             "/config/rest/paging-console-button-layout/v1/pages/%s", page_id);

    char* page_json = VAPIX_GET_PATH(cfg, get_path);
    if (!page_json) {
        LOG_ACTION_ERR("paging_console_button: GET page failed"); return;
    }

    /* Step 2: Parse actionLayout from {"status":"success","data":{"actionLayout":[...]}} */
    cJSON* root = cJSON_Parse(page_json);
    free(page_json);
    if (!root) { LOG_ACTION_ERR("paging_console_button: invalid page JSON"); return; }

    cJSON* data_obj = cJSON_GetObjectItem(root, "data");
    cJSON* layout   = data_obj ? cJSON_GetObjectItem(data_obj, "actionLayout") : NULL;
    if (!cJSON_IsArray(layout)) {
        cJSON_Delete(root);
        LOG_ACTION_ERR("paging_console_button: no actionLayout in page"); return;
    }

    /* Step 3: Update the target slot (0-based index) */
    int idx = slot - 1;
    while (cJSON_GetArraySize(layout) <= idx)
        cJSON_AddItemToArray(layout, cJSON_CreateNull());
    cJSON_ReplaceItemInArray(layout, idx,
        (action_id && action_id[0]) ? cJSON_CreateString(action_id) : cJSON_CreateNull());

    /* Step 4: PUT back {"data":{"actionLayout":[...]}} */
    cJSON* put_body = cJSON_CreateObject();
    cJSON* put_data = cJSON_CreateObject();
    cJSON_DetachItemFromObject(data_obj, "actionLayout");
    cJSON_AddItemToObject(put_data, "actionLayout", layout);
    cJSON_AddItemToObject(put_body, "data", put_data);
    char* body_str = cJSON_PrintUnformatted(put_body);
    cJSON_Delete(put_body);
    cJSON_Delete(root);

    if (!body_str) { LOG_ACTION_ERR("paging_console_button: JSON encode failed"); return; }

    char* put_resp = VAPIX_PUT_PATH(cfg, get_path, body_str);
    free(body_str);

    if (put_resp) {
        free(put_resp);
    } else {
        LOG_ACTION_ERR("paging_console_button: PUT failed for page %s slot %d",
                       page_id, slot);
    }
}

/* fire_vapix_event */
static void action_fire_vapix_event(cJSON* cfg, cJSON* trigger_data) {
    const char* id = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "event_id"));
    if (!id || !*id) { LOG_ACTION_ERR("fire_vapix_event: no event_id specified"); return; }
    cJSON* state = cJSON_GetObjectItem(cfg, "state");
    int ok;
    if (AxEvents_Data_Field_Count(id) > 0) {
        /* Event declared with data fields: expand each field's template and
         * send it as the field's declared type. */
        cJSON* values = cJSON_CreateObject();
        cJSON* item;
        cJSON_ArrayForEach(item, cJSON_GetObjectItem(cfg, "data")) {
            const char* tmpl = cJSON_GetStringValue(item);
            if (!item->string || !tmpl) continue;
            char* v = Actions_Expand_Template(tmpl, trigger_data);
            cJSON_AddStringToObject(values, item->string, v ? v : "");
            free(v);
        }
        char err[256];
        ok = AxEvents_Fire_Values(id, values, state ? (cJSON_IsTrue(state) ? 1 : 0) : -1, err, sizeof(err));
        cJSON_Delete(values);
        if (!ok) LOG_ACTION_ERR("fire_vapix_event: %s", err);
        return;
    }
    if (state) {
        ok = AxEvents_Fire_State(id, cJSON_IsTrue(state) ? 1 : 0);
    } else {
        ok = AxEvents_Fire(id);
    }
    if (!ok) LOG_ACTION_ERR("fire_vapix_event: event '%s' not registered or failed to send", id);
}

/* set_variable */
static void action_set_variable(cJSON* cfg, cJSON* trigger_data) {
    const char* name     = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "name"));
    const char* val_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "value"));
    if (!name || !name[0] || !val_tmpl) { LOG_ACTION_ERR("set_variable: needs a name and a value"); return; }
    char* val = Actions_Expand_Template(val_tmpl, trigger_data);
    Variables_Set(name, val);
    free(val);
}

/* increment_counter */
static void action_increment_counter(cJSON* cfg) {
    const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "name"));
    if (!name || !name[0]) { LOG_ACTION_ERR("increment_counter: no name"); return; }
    cJSON* delta_j = cJSON_GetObjectItem(cfg, "delta");
    double delta = delta_j ? delta_j->valuedouble : 1.0;
    const char* op = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "operation"));
    if (op && strcmp(op, "reset") == 0)
        Counter_Reset(name);
    else if (op && strcmp(op, "set") == 0)
        Counter_Set(name, delta);
    else if (op && strcmp(op, "decrement") == 0)
        Counter_Increment(name, -delta);
    else
        Counter_Increment(name, delta);
}

/* mqtt_publish */
static void action_mqtt_publish(const char* rule_id, cJSON* cfg, cJSON* trigger_data) {
    const char* topic_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "topic"));
    if (!topic_tmpl || !topic_tmpl[0]) { LOG_ACTION_ERR("mqtt_publish: no topic"); return; }

    cJSON* td_with_snap = build_trigger_data_with_snapshot(cfg, trigger_data);
    cJSON* effective_td = td_with_snap ? td_with_snap : trigger_data;

    char* topic = Actions_Expand_Template(topic_tmpl, effective_td);

    char* payload = NULL;
    const char* payload_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "payload"));
    if (payload_tmpl) payload = Actions_Expand_Template(payload_tmpl, effective_td);

    cJSON* retain_j = cJSON_GetObjectItem(cfg, "retain");
    int retain = retain_j && cJSON_IsTrue(retain_j) ? 1 : 0;

    cJSON* qos_j = cJSON_GetObjectItem(cfg, "qos");
    int qos = qos_j ? (int)qos_j->valuedouble : 0;
    if (qos < 0 || qos > 1) qos = 0;

    if (!MQTT_Publish(topic, payload, retain, qos)) {
        LOG_ACTION_ERR("mqtt_publish failed (not connected?)");
        cJSON* on_failure = cJSON_GetObjectItem(cfg, "on_failure");
        if (on_failure && cJSON_IsArray(on_failure) && cJSON_GetArraySize(on_failure) > 0) {
            LOG("mqtt_publish failed — running on_failure actions for rule %s", rule_id ? rule_id : "");
            execute_from(rule_id, on_failure, 0, trigger_data);
        }
    }

    if (td_with_snap) cJSON_Delete(td_with_snap);
    free(topic);
    free(payload);
}

/* sparkplug_publish */
static void action_sparkplug_publish(cJSON* cfg, cJSON* trigger_data) {
    cJSON* list = cJSON_GetObjectItem(cfg, "metrics");
    if (!list || !cJSON_IsArray(list) || cJSON_GetArraySize(list) == 0) {
        LOG_ACTION_ERR("sparkplug_publish: no metrics configured");
        return;
    }

    cJSON* out = cJSON_CreateArray();
    cJSON* item;
    cJSON_ArrayForEach(item, list) {
        const char* name = cJSON_GetStringValue(cJSON_GetObjectItem(item, "name"));
        if (!name || !name[0]) continue;
        const char* tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(item, "value"));
        char* value = Actions_Expand_Template(tmpl ? tmpl : "", trigger_data);

        cJSON* m = cJSON_CreateObject();
        cJSON_AddStringToObject(m, "name",  name);
        cJSON_AddStringToObject(m, "value", value ? value : "");
        cJSON_AddItemToArray(out, m);
        free(value);
    }

    if (cJSON_GetArraySize(out) == 0)
        LOG_ACTION_ERR("sparkplug_publish: every metric row is missing a name");
    else if (!Sparkplug_Publish(out))
        LOG_ACTION_ERR("sparkplug_publish failed — edge node disabled, or metric not declared in Settings");

    cJSON_Delete(out);
}

/* Did a chat service accept the message? Reports a transport error or an
 * HTTP error status (a revoked webhook URL answers 404; Telegram answers 401
 * or 404 for a bad bot token), with the service's own reason when it gives
 * one (Telegram: {"ok":false,"description":...}). */
static int chat_reply_ok(CURL* curl, CURLcode res, const char* what, const char* reply) {
    if (res != CURLE_OK) {
        LOG_ACTION_ERR("%s failed: %s", what, curl_easy_strerror(res));
        return 0;
    }
    long http = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http);
    cJSON* j = reply ? cJSON_Parse(reply) : NULL;
    cJSON* ok_j = j ? cJSON_GetObjectItem(j, "ok") : NULL;
    if (http >= 200 && http < 300 && !cJSON_IsFalse(ok_j)) { cJSON_Delete(j); return 1; }
    const char* desc = j ? cJSON_GetStringValue(cJSON_GetObjectItem(j, "description")) : NULL;
    char text[128] = "";
    if (!desc && reply && !j) {
        snprintf(text, sizeof(text), "%s", reply);
        text[strcspn(text, "\r\n")] = '\0';
        desc = text[0] ? text : NULL;
    }
    if (desc) LOG_ACTION_ERR("%s failed: HTTP %ld: %s", what, http, desc);
    else      LOG_ACTION_ERR("%s failed: HTTP %ld", what, http);
    cJSON_Delete(j);
    return 0;
}

/* slack_webhook */
static void action_slack_webhook(cJSON* cfg, cJSON* trigger_data) {
    const char* url = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "webhook_url"));
    if (!url || !url[0]) { LOG_ACTION_ERR("slack_webhook: no webhook_url"); return; }

    const char* msg_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "message"));
    if (!msg_tmpl) msg_tmpl = "";

    cJSON* td_with_snap = build_trigger_data_with_snapshot(cfg, trigger_data);
    cJSON* effective_td = td_with_snap ? td_with_snap : trigger_data;
    char* msg = Actions_Expand_Template(msg_tmpl, effective_td);

    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "text", msg);
    const char* channel = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "channel"));
    if (channel && channel[0]) cJSON_AddStringToObject(body, "channel", channel);
    const char* username = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "username"));
    if (username && username[0]) cJSON_AddStringToObject(body, "username", username);

    char* json_str = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (td_with_snap) cJSON_Delete(td_with_snap);
    free(msg);

    CURL* curl = curl_easy_init();
    if (!curl) { free(json_str); return; }
    struct curl_slist* hdrs = curl_slist_append(NULL, "Content-Type: application/json");
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_apply_base(curl, 10L);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_str);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    char* reply = NULL;
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, remote_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &reply);

    CURLcode res = curl_easy_perform(curl);
    chat_reply_ok(curl, res, "slack_webhook", reply);
    free(reply);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    free(json_str);
}

/* teams_webhook — Adaptive Card via Power Automate / Workflows connector */
static void action_teams_webhook(cJSON* cfg, cJSON* trigger_data) {
    const char* url = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "webhook_url"));
    if (!url || !url[0]) { LOG_ACTION_ERR("teams_webhook: no webhook_url"); return; }

    const char* title_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "title"));
    const char* msg_tmpl   = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "message"));
    if (!msg_tmpl) msg_tmpl = "";

    cJSON* td_with_snap = build_trigger_data_with_snapshot(cfg, trigger_data);
    cJSON* effective_td = td_with_snap ? td_with_snap : trigger_data;

    char* title = title_tmpl ? Actions_Expand_Template(title_tmpl, effective_td) : NULL;
    char* msg   = Actions_Expand_Template(msg_tmpl, effective_td);

    cJSON* card_body = cJSON_CreateArray();
    if (title && title[0]) {
        cJSON* tb = cJSON_CreateObject();
        cJSON_AddStringToObject(tb, "type", "TextBlock");
        cJSON_AddStringToObject(tb, "text", title);
        cJSON_AddStringToObject(tb, "weight", "bolder");
        cJSON_AddStringToObject(tb, "size", "medium");
        cJSON_AddItemToArray(card_body, tb);
    }
    {
        cJSON* tb = cJSON_CreateObject();
        cJSON_AddStringToObject(tb, "type", "TextBlock");
        cJSON_AddStringToObject(tb, "text", msg);
        cJSON_AddBoolToObject(tb, "wrap", 1);
        cJSON_AddItemToArray(card_body, tb);
    }

    cJSON* card = cJSON_CreateObject();
    cJSON_AddStringToObject(card, "$schema", "http://adaptivecards.io/schemas/adaptive-card.json");
    cJSON_AddStringToObject(card, "type", "AdaptiveCard");
    cJSON_AddStringToObject(card, "version", "1.4");
    cJSON_AddItemToObject(card, "body", card_body);

    const char* theme_color = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "theme_color"));
    if (theme_color && theme_color[0])
        cJSON_AddStringToObject(card, "accentColor", theme_color);

    cJSON* attachment = cJSON_CreateObject();
    cJSON_AddStringToObject(attachment, "contentType", "application/vnd.microsoft.card.adaptive");
    cJSON_AddItemToObject(attachment, "content", card);

    cJSON* attachments = cJSON_CreateArray();
    cJSON_AddItemToArray(attachments, attachment);

    cJSON* envelope = cJSON_CreateObject();
    cJSON_AddStringToObject(envelope, "type", "message");
    cJSON_AddItemToObject(envelope, "attachments", attachments);

    char* json_str = cJSON_PrintUnformatted(envelope);
    cJSON_Delete(envelope);
    if (td_with_snap) cJSON_Delete(td_with_snap);
    free(title);
    free(msg);

    CURL* curl = curl_easy_init();
    if (!curl) { free(json_str); return; }
    struct curl_slist* hdrs = curl_slist_append(NULL, "Content-Type: application/json");
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_apply_base(curl, 10L);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_str);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    char* reply = NULL;
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, remote_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &reply);

    CURLcode res = curl_easy_perform(curl);
    chat_reply_ok(curl, res, "teams_webhook", reply);
    free(reply);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    free(json_str);
}

/* influxdb_write — write a data point to InfluxDB v1 or v2 */
static void action_influxdb_write(cJSON* cfg, cJSON* trigger_data) {
    const char* base_url = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "url"));
    if (!base_url || !base_url[0]) { LOG_ACTION_ERR("influxdb_write: no url"); return; }

    const char* version = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "version"));
    if (!version || !version[0]) version = "v2";
    if (strcmp(version, "v1") != 0 && strcmp(version, "v2") != 0) {
        LOG_ACTION_ERR("influxdb_write: version must be v1 or v2, not '%.16s'", version);
        return;
    }
    int is_v1 = strcmp(version, "v1") == 0;

    const char* meas_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "measurement"));
    if (!meas_tmpl || !meas_tmpl[0]) { LOG_ACTION_ERR("influxdb_write: no measurement"); return; }
    const char* fields_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "fields"));
    if (!fields_tmpl || !fields_tmpl[0]) { LOG_ACTION_ERR("influxdb_write: no fields"); return; }

    /* Template values are escaped for their place in the line; the template's
     * own commas, = and quotes stay as written. */
    char* measurement = expand_template_impl(meas_tmpl, trigger_data, TPL_ESC_INFLUX_MEASUREMENT);
    char* fields      = expand_template_impl(fields_tmpl, trigger_data, TPL_ESC_INFLUX_STRING);
    const char* tags_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "tags"));
    char* tags = tags_tmpl ? expand_template_impl(tags_tmpl, trigger_data, TPL_ESC_INFLUX_TAG) : NULL;

    /* Build line protocol: measurement[,tags] fields */
    char line[2048];
    if (tags && tags[0])
        snprintf(line, sizeof(line), "%s,%s %s", measurement, tags, fields);
    else
        snprintf(line, sizeof(line), "%s %s", measurement, fields);

    free(measurement);
    free(fields);
    free(tags);

    char write_url[1024];
    if (is_v1) {
        const char* db = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "database"));
        snprintf(write_url, sizeof(write_url), "%s/write?db=%s", base_url, db ? db : "");
    } else {
        const char* org    = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "org"));
        const char* bucket = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "bucket"));
        snprintf(write_url, sizeof(write_url), "%s/api/v2/write?org=%s&bucket=%s",
                 base_url, org ? org : "", bucket ? bucket : "");
    }

    CURL* curl = curl_easy_init();
    if (!curl) return;

    struct curl_slist* hdrs = curl_slist_append(NULL, "Content-Type: text/plain");
    /* v2 token auth */
    const char* token = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "token"));
    if (!is_v1 && token && token[0]) {
        char auth_hdr[512];
        snprintf(auth_hdr, sizeof(auth_hdr), "Authorization: Token %s", token);
        hdrs = curl_slist_append(hdrs, auth_hdr);
    }

    curl_easy_setopt(curl, CURLOPT_URL, write_url);
    curl_apply_base(curl, 10L);
    int tls_ok = curl_apply_tls(curl, cfg, "influxdb_write");
    char errbuf[CURL_ERROR_SIZE] = "";
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, line);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);

    /* v1 basic auth */
    if (is_v1) {
        const char* user = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "username"));
        if (user && user[0]) {
            char userpwd[512];
            snprintf(userpwd, sizeof(userpwd), "%s:%s", user, token ? token : "");
            curl_easy_setopt(curl, CURLOPT_USERPWD, userpwd);
        }
    }

    CURLcode res = tls_ok ? curl_easy_perform(curl) : CURLE_SSL_CERTPROBLEM;
    if (res != CURLE_OK) {
        if (tls_ok) LOG_ACTION_ERR("influxdb_write failed: %s", curl_err_text(res, errbuf));
    } else {
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        if (http_code != 204 && http_code != 200)
            LOG_ACTION_ERR("influxdb_write: unexpected HTTP %ld", http_code);
    }

    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
}

/* Shared upload buffer for SMTP and FTP read callbacks */
typedef struct { const char* data; size_t pos; size_t len; } UploadBuf;

static size_t curl_read_buf(char* ptr, size_t sz, size_t n, void* ud) {
    UploadBuf* u = (UploadBuf*)ud;
    size_t avail = u->len - u->pos;
    size_t want = sz * n;
    size_t copy = avail < want ? avail : want;
    memcpy(ptr, u->data + u->pos, copy);
    u->pos += copy;
    return copy;
}

/* email via SMTP. Server/credentials come from the global "smtp" settings;
 * the action only carries to, subject, body and attach_snapshot. */
static void action_email_smtp(cJSON* cfg, cJSON* trigger_data, cJSON* smtp_cfg) {
    const char* smtp_server = smtp_cfg ? cJSON_GetStringValue(cJSON_GetObjectItem(smtp_cfg, "server")) : NULL;
    const char* from     = smtp_cfg ? cJSON_GetStringValue(cJSON_GetObjectItem(smtp_cfg, "from"))   : NULL;
    if (!smtp_server || !smtp_server[0]) { LOG_ACTION_ERR("email: SMTP server not configured in settings"); return; }
    if (!from || !from[0]) { LOG_ACTION_ERR("email: 'from' address not configured in SMTP settings"); return; }

    cJSON* use_tls_j = smtp_cfg ? cJSON_GetObjectItem(smtp_cfg, "use_tls") : NULL;
    int use_tls = (!use_tls_j || cJSON_IsTrue(use_tls_j)) ? 1 : 0;

    char smtp_url_buf[768];
    const char* smtp_url = smtp_server;
    if (!strstr(smtp_server, "://")) {
        /* Accept plain host:port input from the UI and default to SMTP transport URL */
        snprintf(smtp_url_buf, sizeof(smtp_url_buf), "smtp://%s", smtp_server);
        smtp_url = smtp_url_buf;
    }

    const char* to = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "to"));
    if (!to || !to[0]) { LOG_ACTION_ERR("email: no 'to' address"); return; }

    /* Optional snapshot attachment: include JPEG as MIME attachment and expose {{trigger.snapshot_base64}} */
    cJSON* snap_j = cJSON_GetObjectItem(cfg, "attach_snapshot");
    int attach_snapshot = snap_j && cJSON_IsTrue(snap_j);
    char* snap_b64 = NULL;
    char* snap_b64_wrapped = NULL;
    cJSON* td_with_snap = NULL;
    if (attach_snapshot) {
        size_t snap_len = 0;
        char* snap_raw = capture_snapshot_jpeg_warm(&snap_len);
        if (snap_raw && snap_len > 0) {
            snap_b64 = base64_encode((unsigned char*)snap_raw, snap_len);
            free(snap_raw);
        } else {
            free(snap_raw);
            snapshot_failed(NULL);
        }
        if (snap_b64) {
            td_with_snap = trigger_data ? cJSON_Duplicate(trigger_data, 1) : cJSON_CreateObject();
            if (td_with_snap)
                cJSON_AddStringToObject(td_with_snap, "snapshot_base64", snap_b64);
            snap_b64_wrapped = base64_wrap_lines(snap_b64, 76);
        } else {
            LOG_ACTION_ERR("email: attach_snapshot requested but snapshot capture failed");
        }
    }
    cJSON* effective_td = td_with_snap ? td_with_snap : trigger_data;

    const char* subj_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "subject"));
    const char* body_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "body"));
    char* subject = subj_tmpl ? Actions_Expand_Template(subj_tmpl, effective_td) : strdup("Event Engine Alert");
    char* body    = body_tmpl ? Actions_Expand_Template(body_tmpl, effective_td) : strdup("");
    if (td_with_snap) cJSON_Delete(td_with_snap);
    free(snap_b64);

    /* Build RFC 5322 message dynamically (plain text or multipart with snapshot attachment) */
    const char* boundary = "----ACAP_EVENT_ENGINE_BOUNDARY";
    int has_attachment = attach_snapshot && snap_b64_wrapped && snap_b64_wrapped[0];
    size_t msg_len;
    if (has_attachment) {
        msg_len = strlen(from) + strlen(to) + strlen(subject) + strlen(body) +
                  strlen(boundary) * 4 + strlen(snap_b64_wrapped) + 1024;
    } else {
        msg_len = strlen(from) + strlen(to) + strlen(subject) + strlen(body) + 128;
    }
    char* msg = malloc(msg_len);
    if (!msg) { free(subject); free(body); free(snap_b64_wrapped); return; }

    if (has_attachment) {
        snprintf(msg, msg_len,
            "From: %s\r\n"
            "To: %s\r\n"
            "Subject: %s\r\n"
            "MIME-Version: 1.0\r\n"
            "Content-Type: multipart/mixed; boundary=\"%s\"\r\n"
            "\r\n"
            "--%s\r\n"
            "Content-Type: text/plain; charset=UTF-8\r\n"
            "\r\n"
            "%s\r\n"
            "\r\n"
            "--%s\r\n"
            "Content-Type: image/jpeg; name=\"snapshot.jpg\"\r\n"
            "Content-Transfer-Encoding: base64\r\n"
            "Content-Disposition: attachment; filename=\"snapshot.jpg\"\r\n"
            "\r\n"
            "%s"
            "\r\n"
            "--%s--\r\n",
            from, to, subject, boundary,
            boundary,
            body,
            boundary,
            snap_b64_wrapped,
            boundary);
    } else {
        snprintf(msg, msg_len,
            "From: %s\r\n"
            "To: %s\r\n"
            "Subject: %s\r\n"
            "Content-Type: text/plain; charset=UTF-8\r\n"
            "\r\n"
            "%s\r\n", from, to, subject, body);
    }
    free(subject);
    free(body);
    free(snap_b64_wrapped);

    UploadBuf upload = { msg, 0, strlen(msg) };

    CURL* curl = curl_easy_init();
    if (!curl) { free(msg); return; }

    curl_easy_setopt(curl, CURLOPT_URL, smtp_url);
    curl_easy_setopt(curl, CURLOPT_MAIL_FROM, from);

    /* Recipients are comma- or semicolon-separated */
    struct curl_slist* recipients = NULL;
    char to_copy[1024];
    snprintf(to_copy, sizeof(to_copy), "%s", to);
    char* saveptr = NULL;
    char* addr = strtok_r(to_copy, ",;", &saveptr);
    while (addr) {
        while (*addr == ' ') addr++;
        if (*addr) recipients = curl_slist_append(recipients, addr);
        addr = strtok_r(NULL, ",;", &saveptr);
    }
    curl_easy_setopt(curl, CURLOPT_MAIL_RCPT, recipients);

    curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, curl_read_buf);
    curl_easy_setopt(curl, CURLOPT_READDATA, &upload);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);

    const char* user = smtp_cfg ? cJSON_GetStringValue(cJSON_GetObjectItem(smtp_cfg, "username")) : NULL;
    /* Password is stored separately (stripped from settings on save) */
    char smtp_pw[256] = "";
    {
        cJSON* pw_file = Files_Read("localdata/smtp_password.txt");
        if (pw_file) {
            const char* pw = cJSON_GetStringValue(cJSON_GetObjectItem(pw_file, "pw"));
            if (pw) snprintf(smtp_pw, sizeof(smtp_pw), "%s", pw);
            cJSON_Delete(pw_file);
        }
    }
    if (user && user[0]) {
        curl_easy_setopt(curl, CURLOPT_USERNAME, user);
        curl_easy_setopt(curl, CURLOPT_PASSWORD, smtp_pw);
    }

    if (use_tls)
        curl_easy_setopt(curl, CURLOPT_USE_SSL, (long)CURLUSESSL_ALL);
    int tls_ok = curl_apply_tls_opts(curl,
        cJSON_GetStringValue(cJSON_GetObjectItem(smtp_cfg, "tls_profile")),
        cJSON_IsTrue(cJSON_GetObjectItem(smtp_cfg, "tls_insecure")), "email");
    char errbuf[CURL_ERROR_SIZE] = "";
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);

    curl_apply_proxy(curl);

    CURLcode res = tls_ok ? curl_easy_perform(curl) : CURLE_SSL_CERTPROBLEM;
    if (res != CURLE_OK && tls_ok) LOG_ACTION_ERR("email failed: %s", curl_err_text(res, errbuf));
    explicit_bzero(smtp_pw, sizeof(smtp_pw));
    curl_slist_free_all(recipients);
    curl_easy_cleanup(curl);
    free(msg);
}

static void action_email(cJSON* cfg, cJSON* trigger_data) {
    cJSON* smtp_cfg = Settings_Copy("smtp");
    action_email_smtp(cfg, trigger_data, smtp_cfg);
    cJSON_Delete(smtp_cfg);
}

/* telegram — Telegram Bot API sendMessage */
static void action_telegram(cJSON* cfg, cJSON* trigger_data) {
    const char* bot_token = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "bot_token"));
    const char* chat_id   = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "chat_id"));
    if (!bot_token || !chat_id) { LOG_ACTION_ERR("telegram: missing bot_token/chat_id"); return; }

    const char* msg_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "message"));
    if (!msg_tmpl) msg_tmpl = "";

    /* Optionally expose {{trigger.snapshot_base64}} in templates when attach_snapshot is enabled */
    cJSON* td_with_snap = build_trigger_data_with_snapshot(cfg, trigger_data);
    cJSON* effective_td = td_with_snap ? td_with_snap : trigger_data;
    char* msg = Actions_Expand_Template(msg_tmpl, effective_td);
    if (td_with_snap) cJSON_Delete(td_with_snap);

    cJSON* snap_j = cJSON_GetObjectItem(cfg, "attach_snapshot");
    int attach_snapshot = snap_j && cJSON_IsTrue(snap_j);

    CURL* curl = curl_easy_init();
    if (!curl) { free(msg); return; }
    curl_apply_base(curl, 20L);

    const char* parse_mode = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "parse_mode"));

    if (attach_snapshot) {
        size_t snap_len = 0;
        char* snap_raw = capture_snapshot_jpeg_warm(&snap_len);
        if (snap_raw && snap_len > 0) {
            char url[512];
            snprintf(url, sizeof(url), "https://api.telegram.org/bot%s/sendPhoto", bot_token);
            curl_easy_setopt(curl, CURLOPT_URL, url);

            curl_mime* form = curl_mime_init(curl);
            curl_mimepart* part = curl_mime_addpart(form);
            curl_mime_name(part, "chat_id");
            curl_mime_data(part, chat_id, CURL_ZERO_TERMINATED);

            part = curl_mime_addpart(form);
            curl_mime_name(part, "caption");
            curl_mime_data(part, msg, CURL_ZERO_TERMINATED);

            if (parse_mode && parse_mode[0]) {
                part = curl_mime_addpart(form);
                curl_mime_name(part, "parse_mode");
                curl_mime_data(part, parse_mode, CURL_ZERO_TERMINATED);
            }

            part = curl_mime_addpart(form);
            curl_mime_name(part, "photo");
            curl_mime_filename(part, "snapshot.jpg");
            curl_mime_type(part, "image/jpeg");
            curl_mime_data(part, snap_raw, (curl_off_t)snap_len);

            curl_easy_setopt(curl, CURLOPT_MIMEPOST, form);
            char* reply = NULL;
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, remote_write_cb);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &reply);
            CURLcode res = curl_easy_perform(curl);
            chat_reply_ok(curl, res, "telegram sendPhoto", reply);
            free(reply);

            curl_mime_free(form);
            free(snap_raw);
            curl_easy_cleanup(curl);
            free(msg);
            return;
        }
        free(snap_raw);
        LOG_ACTION_ERR("telegram: attach_snapshot requested but snapshot capture failed; falling back to sendMessage");
    }

    {
        char url[512];
        snprintf(url, sizeof(url), "https://api.telegram.org/bot%s/sendMessage", bot_token);
        curl_easy_setopt(curl, CURLOPT_URL, url);

        cJSON* body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "chat_id", chat_id);
        cJSON_AddStringToObject(body, "text", msg);
        if (parse_mode && parse_mode[0])
            cJSON_AddStringToObject(body, "parse_mode", parse_mode);
        cJSON* disable_preview = cJSON_GetObjectItem(cfg, "disable_preview");
        if (disable_preview && cJSON_IsTrue(disable_preview))
            cJSON_AddBoolToObject(body, "disable_web_page_preview", 1);

        char* json_str = cJSON_PrintUnformatted(body);
        cJSON_Delete(body);

        struct curl_slist* hdrs = curl_slist_append(NULL, "Content-Type: application/json");
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_str);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
        char* reply = NULL;
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, remote_write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &reply);

        CURLcode res = curl_easy_perform(curl);
        chat_reply_ok(curl, res, "telegram", reply);
        free(reply);

        curl_slist_free_all(hdrs);
        free(json_str);
    }

    curl_easy_cleanup(curl);
    free(msg);
}

/* ftp_upload — Upload a snapshot to FTP/SFTP via libcurl */
static void action_ftp_upload(cJSON* cfg, cJSON* trigger_data) {
    const char* url_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "url"));
    if (!url_tmpl || !url_tmpl[0]) { LOG_ACTION_ERR("ftp_upload: no url"); return; }

    char* url = Actions_Expand_Template(url_tmpl, trigger_data);

    size_t snap_len = 0;
    char* snap = capture_snapshot_jpeg_warm(&snap_len);
    if (!snap || snap_len == 0) {
        snapshot_failed("ftp_upload");
        free(url); free(snap);
        return;
    }

    UploadBuf upload = { snap, 0, snap_len };

    CURL* curl = curl_easy_init();
    if (!curl) { free(url); free(snap); return; }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_UPLOAD, 1L);
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, curl_read_buf);
    curl_easy_setopt(curl, CURLOPT_READDATA, &upload);
    curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, (curl_off_t)snap_len);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_FTP_CREATE_MISSING_DIRS, 1L);

    const char* user = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "username"));
    const char* pass = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "password"));
    if (user && user[0]) {
        char userpwd[512];
        snprintf(userpwd, sizeof(userpwd), "%s:%s", user, pass ? pass : "");
        curl_easy_setopt(curl, CURLOPT_USERPWD, userpwd);
    }

    curl_apply_proxy(curl);
    /* use_tls: explicit FTPS (AUTH TLS) on an ftp:// URL; ftps:// is always TLS */
    if (cJSON_IsTrue(cJSON_GetObjectItem(cfg, "use_tls")))
        curl_easy_setopt(curl, CURLOPT_USE_SSL, (long)CURLUSESSL_ALL);
    int tls_ok = curl_apply_tls(curl, cfg, "ftp_upload");
    char errbuf[CURL_ERROR_SIZE] = "";
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    CURLcode res = tls_ok ? curl_easy_perform(curl) : CURLE_SSL_CERTPROBLEM;
    if (res != CURLE_OK && tls_ok) LOG_ACTION_ERR("ftp_upload to %s failed: %s", url, curl_err_text(res, errbuf));
    curl_easy_cleanup(curl);
    free(url);
    free(snap);
}

/* siren_light — control Axis Siren and Light via VAPIX */
static void action_siren_light(const char* rule_id, cJSON* cfg) {
    const char* signal_action = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "signal_action"));
    const char* profile        = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "profile"));
    if (!profile || profile[0] == '\0') { LOG_ACTION_ERR("siren_light: no profile specified"); return; }
    int stopping = (signal_action && strcmp(signal_action, "stop") == 0);
    const char* method = stopping ? "stop" : "start";

    cJSON* req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "apiVersion", "1.0");
    cJSON_AddStringToObject(req, "method", method);
    cJSON* params = cJSON_AddObjectToObject(req, "params");
    cJSON_AddStringToObject(params, "profile", profile);
    char* body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    char* resp = VAPIX_POST(cfg, "siren_and_light.cgi", body);
    free(body);
    int ok = vapix_ok(cfg, "siren_light", resp);
    free(resp);
    if (!ok) return;

    if (!stopping && rule_id) {
        cJSON* wa = cJSON_GetObjectItem(cfg, "while_active");
        if (wa && cJSON_IsTrue(wa)) {
            WhileActiveEntry e = {0};
            snprintf(e.rule_id, sizeof(e.rule_id), "%s", rule_id);
            snprintf(e.atype,   sizeof(e.atype),   "siren_light");
            snprintf(e.siren_profile, sizeof(e.siren_profile), "%s", profile);
            WA_SET_REMOTE(e, cfg);
            while_active_register(&e);
        }
    }
}

/* run_rule — forward to rule engine */
static void action_run_rule(cJSON* cfg) {
    const char* rid = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "rule_id"));
    if (!rid || !rid[0]) { LOG_ACTION_ERR("run_rule: no rule_id"); return; }
    if (!RuleEngine_IsEnabled(rid)) {
        LOG("run_rule: skipping disabled rule %s", rid);
        return;
    }
    if (RuleEngine_Run(rid, NULL) < 0)
        LOG("run_rule: conditions of rule %s not met, actions skipped", rid);
}

/* set_rule_enabled — enable or disable another rule by ID */
static void action_set_rule_enabled(cJSON* cfg) {
    const char* rid = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "rule_id"));
    if (!rid || !rid[0]) { LOG_ACTION_ERR("set_rule_enabled: no rule_id specified"); return; }
    cJSON* en_item = cJSON_GetObjectItem(cfg, "enabled");
    int enabled = en_item ? (cJSON_IsTrue(en_item) ? 1 : 0) : 1;
    if (!RuleEngine_SetEnabled(rid, enabled))
        LOG_WARN("set_rule_enabled: rule '%s' not found", rid);
    else
        LOG("set_rule_enabled: rule '%s' %s", rid, enabled ? "enabled" : "disabled");
}

/* vapix_query — fetch cached VAPIX event data and inject into trigger_data
 * so subsequent actions in the same rule can use {{trigger.FIELD}} tokens.
 * Local: uses a passive subscription cache (registered at rule load time).
 * Remote: uses ONVIF PullPoint to get current event state from the device. */
typedef struct {
    cJSON* cfg;
    cJSON* copy;
} CachedQuery;

static void copy_cached_trigger_data(gpointer data) {
    CachedQuery* q = data;
    cJSON* cached = Triggers_Get_Cached(q->cfg);
    q->copy = cached ? cJSON_Duplicate(cached, 1) : NULL;
}

static void action_vapix_query(cJSON* cfg, cJSON* trigger_data) {
    char host[192]; const char* user; const char* pass;
    if (get_remote_target(cfg, host, sizeof(host), &user, &pass)) {
        /* ---- Remote path: ONVIF PullPoint subscription ---- */
        char topic_path[256];
        if (!build_topic_path(cfg, topic_path, sizeof(topic_path)) || !topic_path[0]) {
            LOG_WARN("vapix_query remote: no topic path configured");
            return;
        }
        cJSON* fields = remote_pullpoint_query(host, user, pass, topic_path);
        if (!fields) {
            LOG_WARN("vapix_query remote: no event matching '%s' on %s",
                     topic_path, host);
            return;
        }
        cJSON* field;
        cJSON_ArrayForEach(field, fields) {
            if (!field->string) continue;
            cJSON_DeleteItemFromObject(trigger_data, field->string);
            cJSON_AddStringToObject(trigger_data, field->string,
                cJSON_IsString(field) ? field->valuestring : "");
        }
        cJSON_Delete(fields);
        return;
    }

    /* ---- Local path: passive subscription cache (main-loop state, so copied there) ---- */
    CachedQuery q = {cfg, NULL};
    Runner_Main_Call(copy_cached_trigger_data, &q, 5000);
    cJSON* cached = q.copy;
    if (!cached) {
        LOG_WARN("vapix_query: no cached data yet (event may not have fired since startup)");
        return;
    }
    cJSON* item;
    cJSON_ArrayForEach(item, cached) {
        if (!item->string) continue;
        /* Overwrite with latest data so subsequent actions get fresh values */
        cJSON_DeleteItemFromObject(trigger_data, item->string);
        cJSON_AddItemToObject(trigger_data, item->string, cJSON_Duplicate(item, 1));
    }
    cJSON_Delete(cached);
}

/* Finds the param.cgi slot <prefix><n> whose .Name is name (n < 32). A
 * missing slot answers "# Error", which ends the list. Returns the slot, or
 * -1 with the action error set: not found, or param.cgi unavailable. */
static int param_find_named_slot(cJSON* cfg, const char* what, const char* prefix, const char* name) {
    for (int n = 0; n < 32; n++) {
        char req[160];
        snprintf(req, sizeof(req), "param.cgi?action=list&group=%s%d.Name", prefix, n);
        char* resp = VAPIX_GET(cfg, req);
        const char* t = resp ? resp + strspn(resp, " \r\n") : "";
        if (resp && strncmp(t, "# Error", 7) == 0) { free(resp); break; }
        if (!vapix_ok(cfg, what, resp)) { free(resp); return -1; }
        char* eq = resp ? strchr(resp, '=') : NULL;
        int match = 0;
        if (eq) {
            char* v = eq + 1;
            v[strcspn(v, "\r\n")] = '\0';
            match = strcmp(v, name) == 0;
        }
        free(resp);
        if (match) return n;
    }
    LOG_ACTION_ERR("%s: '%s' not found", what, name);
    return -1;
}

/* guard_tour — start or stop a configured PTZ guard tour via param.cgi
 * Tours are stored as root.GuardTour.G<n>.Name / .Running.
 * We scan up to 32 slots to find the tour by name, then set Running=yes/no. */
static void action_guard_tour(cJSON* cfg) {
    const char* op = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "operation"));
    int starting = (!op || strcmp(op, "stop") != 0);

    /* channel is accepted but ignored: guard tours are global in VAPIX */
    cJSON* ch_j = cJSON_GetObjectItem(cfg, "channel");
    if (ch_j) LOG_WARN("guard_tour: 'channel' field is stored but not implemented (all tours are global)");

    const char* tour_name = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "tour_id"));
    if (starting && (!tour_name || !tour_name[0])) {
        LOG_ACTION_ERR("guard_tour: no tour_id specified for start"); return;
    }

    /* If stopping with no name, stop all running tours */
    if (!starting && (!tour_name || !tour_name[0])) {
        for (int n = 0; n < 32; n++) {
            char running_req[128];
            snprintf(running_req, sizeof(running_req),
                     "param.cgi?action=update&root.GuardTour.G%d.Running=no", n);
            char* resp = VAPIX_GET(cfg, running_req);
            const char* t = resp ? resp + strspn(resp, " \r\n") : "";
            int end = resp && strncmp(t, "# Error", 7) == 0;  /* no more slots */
            int ok = end || vapix_ok(cfg, "guard_tour", resp);
            free(resp);
            if (end || !ok) break;
        }
        return;
    }

    int n = param_find_named_slot(cfg, "guard_tour", "root.GuardTour.G", tour_name);
    if (n < 0) return;
    char run_req[128];
    snprintf(run_req, sizeof(run_req), "param.cgi?action=update&root.GuardTour.G%d.Running=%s",
             n, starting ? "yes" : "no");
    char* r2 = VAPIX_GET(cfg, run_req);
    if (vapix_ok(cfg, "guard_tour", r2))
        LOG("guard_tour: %s tour '%s' (G%d)", starting ? "started" : "stopped", tour_name, n);
    free(r2);
}

/* set_device_param — update a camera parameter via param.cgi. The value may
 * come from trigger data, so both parts are URL-encoded: a '&' in the value
 * must not set other parameters. */
static void action_set_device_param(cJSON* cfg, cJSON* trigger_data) {
    const char* param = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "parameter"));
    const char* value_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "value"));
    if (!param || !param[0] || !value_tmpl) { LOG_ACTION_ERR("set_device_param: missing parameter or value"); return; }

    char full_param[256];
    if (strncmp(param, "root.", 5) == 0)
        snprintf(full_param, sizeof(full_param), "%s", param);
    else
        snprintf(full_param, sizeof(full_param), "root.%s", param);

    char* value = Actions_Expand_Template(value_tmpl, trigger_data);
    char* name_enc  = curl_easy_escape(NULL, full_param, 0);
    char* value_enc = curl_easy_escape(NULL, value ? value : "", 0);
    free(value);
    if (!name_enc || !value_enc) {
        curl_free(name_enc); curl_free(value_enc);
        LOG_ACTION_ERR("set_device_param: out of memory");
        return;
    }
    char* req = g_strdup_printf("param.cgi?action=update&%s=%s", name_enc, value_enc);
    curl_free(name_enc);
    curl_free(value_enc);
    char* resp = VAPIX_GET(cfg, req);
    g_free(req);
    if (vapix_ok(cfg, "set_device_param", resp))
        LOG("set_device_param: %s updated", full_param);
    free(resp);
}

/* snapshot_upload — capture a JPEG snapshot and POST/PUT it to a URL */
static void action_snapshot_upload(cJSON* cfg, cJSON* trigger_data) {
    const char* url_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "url"));
    if (!url_tmpl || !url_tmpl[0]) { LOG_ACTION_ERR("snapshot_upload: no url specified"); return; }

    cJSON* ch_j = cJSON_GetObjectItem(cfg, "channel");
    int channel = ch_j ? (int)ch_j->valuedouble : 1;

    size_t snap_len = 0;
    char* snap_raw = capture_snapshot_jpeg_warm_channel(channel, &snap_len);
    if (!snap_raw || snap_len == 0) {
        snapshot_failed("snapshot_upload");
        if (snap_raw) free(snap_raw);
        return;
    }

    char* url = expand_url_template(url_tmpl, trigger_data);
    const char* method = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "method"));
    if (!method) method = "POST";

    CURL* curl = curl_easy_init();
    if (!curl) { free(url); free(snap_raw); return; }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_apply_base(curl, 30L);
    int tls_ok = curl_apply_tls(curl, cfg, "snapshot_upload");
    char errbuf[CURL_ERROR_SIZE] = "";
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);

    const char* username = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "username"));
    const char* password = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "password"));
    if (username && *username) {
        char userpwd[512];
        snprintf(userpwd, sizeof(userpwd), "%s:%s", username, password ? password : "");
        curl_easy_setopt(curl, CURLOPT_USERPWD, userpwd);
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_ANY);
        explicit_bzero(userpwd, sizeof(userpwd));
    }

    struct curl_slist* hdrs = curl_slist_append(NULL, "Content-Type: image/jpeg");
    const char* hdrs_str = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "headers"));
    if (hdrs_str) {
        char* hcopy = strdup(hdrs_str);
        char* line; char* saveptr;
        line = strtok_r(hcopy, "\n", &saveptr);
        while (line) {
            while (*line == ' ' || *line == '\r') line++;
            char* end = line + strlen(line) - 1;
            while (end > line && (*end == ' ' || *end == '\r' || *end == '\n')) *end-- = '\0';
            if (*line) hdrs = curl_slist_append(hdrs, line);
            line = strtok_r(NULL, "\n", &saveptr);
        }
        free(hcopy);
    }
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);

    if (strcmp(method, "PUT") == 0)
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
    else
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, snap_raw);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)snap_len);

    CURLcode res = tls_ok ? curl_easy_perform(curl) : CURLE_SSL_CERTPROBLEM;
    long http_code = 0;
    if (res == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        if (http_code < 200 || http_code >= 300)
            LOG_ACTION_ERR("snapshot_upload to %s returned HTTP %ld", url, http_code);
        else
            LOG("snapshot_upload: sent %zu bytes to %s (HTTP %ld)", snap_len, url, http_code);
    } else if (tls_ok) {
        LOG_ACTION_ERR("snapshot_upload to %s failed: %s", url, curl_err_text(res, errbuf));
    }

    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);
    free(url);
    free(snap_raw);
}

/* ir_cut_filter — force day/night mode or restore auto switching */
static void action_ir_cut_filter(cJSON* cfg) {
    const char* mode = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "mode"));
    if (!mode) mode = "auto";
    cJSON* ch_j = cJSON_GetObjectItem(cfg, "channel");
    int channel = ch_j ? (int)ch_j->valuedouble : 1;
    int idx = channel - 1;  /* param index: channel 1 → I0, channel 2 → I1, … */

    /* IrCutFilter values: yes = filter in (day), no = filter out (night), auto = automatic */
    const char* val;
    if (strcmp(mode, "day") == 0)       val = "yes";
    else if (strcmp(mode, "night") == 0) val = "no";
    else                                 val = "auto";

    char req[128];
    snprintf(req, sizeof(req),
             "param.cgi?action=update&root.ImageSource.I%d.DayNight.IrCutFilter=%s", idx, val);
    char* resp = VAPIX_GET(cfg, req);
    if (vapix_ok(cfg, "ir_cut_filter", resp))
        LOG("ir_cut_filter: channel %d set to %s", channel, mode);
    free(resp);
}

/* privacy_mask — enable or disable a named privacy mask, or all of them.
 * Masks live under root.Image.I<ch-1>.Overlay.MaskWindows.M<n>.
 * We scan by name to find the right slot, then set Enabled=yes/no.
 * mask_id "*" uses privacymask.cgi enable_all/disable_all: one request
 * that switches every mask together. */
static void action_privacy_mask(cJSON* cfg) {
    const char* mask_name = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "mask_id"));
    if (!mask_name || !mask_name[0]) { LOG_ACTION_ERR("privacy_mask: no mask_id specified"); return; }
    cJSON* ch_j = cJSON_GetObjectItem(cfg, "channel");
    cJSON* en_j = cJSON_GetObjectItem(cfg, "enabled");
    int idx     = ch_j ? (int)ch_j->valuedouble - 1 : 0;
    int enabled = (!en_j || cJSON_IsTrue(en_j)) ? 1 : 0;

    if (strcmp(mask_name, "*") == 0) {
        const char* what = enabled ? "privacy_mask: enable all masks" : "privacy_mask: disable all masks";
        char* resp = VAPIX_GET(cfg, enabled ? "privacymask.cgi?action=enable_all"
                                            : "privacymask.cgi?action=disable_all");
        if (vapix_ok(cfg, what, resp)) {
            if (resp && strncmp(resp, "Error", 5) == 0)
                LOG_ACTION_ERR("%s failed: %s", what, resp);
            else
                LOG("privacy_mask: %s all masks", enabled ? "enabled" : "disabled");
        }
        free(resp);
        return;
    }

    char prefix[96];
    snprintf(prefix, sizeof(prefix), "root.Image.I%d.Overlay.MaskWindows.M", idx);
    int n = param_find_named_slot(cfg, "privacy_mask", prefix, mask_name);
    if (n < 0) return;
    char set_req[160];
    snprintf(set_req, sizeof(set_req), "param.cgi?action=update&%s%d.Enabled=%s",
             prefix, n, enabled ? "yes" : "no");
    char* r2 = VAPIX_GET(cfg, set_req);
    if (vapix_ok(cfg, "privacy_mask", r2))
        LOG("privacy_mask: %s mask '%s' (I%d M%d)", enabled ? "enabled" : "disabled", mask_name, idx, n);
    free(r2);
}

/* speaker_display — send or stop a notification on an Axis speaker-display device.
 * Uses the VAPIX Speaker Display Notification REST API:
 *   POST /config/rest/speaker-display-notification/v1/simple
 *   POST /config/rest/speaker-display-notification/v1/stop
 *
 * Config fields:
 *   operation       "show" (default) or "stop"
 *   message         Display text (template-expanded); max 1000 chars
 *   textColor       "#RRGGBB" (default #FFFFFF)
 *   backgroundColor "#RRGGBB" (optional)
 *   textSize        "small", "medium" (default), or "large"
 *   scrollDirection "fromRightToLeft" or "fromBottomToTop" (optional)
 *   scrollSpeed     0–10 (0 = static, default 5)
 *   duration_type   "repetitions", "time", or "timeCompleteMessage" (optional)
 *   duration_value  integer — repetitions count OR milliseconds
 */
static void action_speaker_display(const char* rule_id, cJSON* cfg, cJSON* trigger_data) {
    const char* op = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "operation"));
    if (!op) op = "show";

    if (strcmp(op, "stop") == 0) {
        char* resp = VAPIX_POST_PATH(cfg,
            "/config/rest/speaker-display-notification/v1/stop",
            "{\"data\":{}}");
        vapix_ok(cfg, "speaker_display stop", resp);
        free(resp);
        return;
    }

    cJSON* data = cJSON_CreateObject();

    const char* msg_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "message"));
    if (!msg_tmpl) msg_tmpl = "";
    char* msg = Actions_Expand_Template(msg_tmpl, trigger_data);
    cJSON_AddStringToObject(data, "message", msg);
    free(msg);

    const char* text_color = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "textColor"));
    if (text_color && text_color[0])
        cJSON_AddStringToObject(data, "textColor", text_color);

    const char* bg_color = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "backgroundColor"));
    if (bg_color && bg_color[0])
        cJSON_AddStringToObject(data, "backgroundColor", bg_color);

    const char* text_size = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "textSize"));
    if (text_size && text_size[0])
        cJSON_AddStringToObject(data, "textSize", text_size);

    const char* scroll_dir = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "scrollDirection"));
    if (scroll_dir && scroll_dir[0])
        cJSON_AddStringToObject(data, "scrollDirection", scroll_dir);

    cJSON* speed_j = cJSON_GetObjectItem(cfg, "scrollSpeed");
    if (speed_j && cJSON_IsNumber(speed_j)) {
        /* Only send non-zero speed when a scroll direction is set; otherwise force 0 (static) */
        double speed = (scroll_dir && scroll_dir[0]) ? speed_j->valuedouble : 0;
        cJSON_AddNumberToObject(data, "scrollSpeed", speed);
    }

    const char* dur_type = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "duration_type"));
    cJSON* dur_val_j = cJSON_GetObjectItem(cfg, "duration_value");
    if (dur_type && dur_type[0] && dur_val_j && cJSON_IsNumber(dur_val_j)) {
        cJSON* dur_obj = cJSON_AddObjectToObject(data, "duration");
        cJSON_AddStringToObject(dur_obj, "type",  dur_type);
        cJSON_AddNumberToObject(dur_obj,  "value", dur_val_j->valuedouble);
    }

    cJSON* req = cJSON_CreateObject();
    cJSON_AddItemToObject(req, "data", data);

    char* body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);

    char* resp = VAPIX_POST_PATH(cfg,
        "/config/rest/speaker-display-notification/v1/simple", body);
    free(body);
    int ok = vapix_ok(cfg, "speaker_display", resp);
    free(resp);
    if (!ok) return;

    if (rule_id) {
        cJSON* wa = cJSON_GetObjectItem(cfg, "while_active");
        if (wa && cJSON_IsTrue(wa)) {
            WhileActiveEntry e = {0};
            snprintf(e.rule_id, sizeof(e.rule_id), "%s", rule_id);
            snprintf(e.atype,   sizeof(e.atype),   "speaker_display");
            WA_SET_REMOTE(e, cfg);
            while_active_register(&e);
        }
    }
}

/* wiper — trigger the camera clear view (wiper/speed dry) via clearviewcontrol.cgi */
static void action_wiper(cJSON* cfg) {
    const char* op = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "operation"));
    cJSON* id_j  = cJSON_GetObjectItem(cfg, "id");
    /* Clear View numbers its services from 0: usually 0 = wiper, 1 = speed dry. */
    int id = cJSON_IsNumber(id_j) ? (int)id_j->valuedouble : 0;

    cJSON* req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "apiVersion", "1.0");
    cJSON_AddStringToObject(req, "method", (op && strcmp(op, "stop") == 0) ? "stop" : "start");
    cJSON* p = cJSON_AddObjectToObject(req, "params");
    cJSON_AddNumberToObject(p, "id", id);

    /* Optional duration (seconds) for variable-duration wiper services */
    cJSON* dur_j = cJSON_GetObjectItem(cfg, "duration");
    if (dur_j && dur_j->valuedouble > 0)
        cJSON_AddNumberToObject(p, "duration", dur_j->valuedouble);

    char* body = cJSON_PrintUnformatted(req); cJSON_Delete(req);
    char* resp = VAPIX_POST(cfg, "clearviewcontrol.cgi", body);
    free(body);
    vapix_ok(cfg, "wiper", resp);
    free(resp);
}

/* light_control — control an Axis illuminator (white/IR LED) */

/* Deferred strobe engine for the "flash" operation. Drives the LED directly
 * (activateLight / deactivateLight) on a single re-armed millisecond timer,
 * bypassing the firmware light-schedule 1s minimum. Stores its own remote
 * target and light ID because cfg is not guaranteed to live until the timer
 * fires. Set intensity is sticky on the device, so re-activation keeps it. */
typedef struct {
    char host[128];
    char user[64];
    char pass[128];
    char light_id[64];
    int  on_ms;        /* on-time per pulse */
    int  gap_ms;       /* off-time between pulses */
    int  pulses_left;  /* ON pulses still to emit after the current one */
    int  phase_off;    /* 1 = next edge turns light OFF, 0 = turns it ON */
} LightStrobeCtx;

static gboolean light_strobe_cb(gpointer user_data) {
    LightStrobeCtx* ctx = (LightStrobeCtx*)user_data;
    const char* method = ctx->phase_off ? "deactivateLight" : "activateLight";
    char body[192];
    snprintf(body, sizeof(body),
        "{\"apiVersion\":\"1.0\",\"method\":\"%s\","
        "\"params\":{\"lightID\":\"%s\"}}", method, ctx->light_id);
    char* resp = ctx->host[0]
        ? remote_vapix_post(ctx->host, ctx->user, ctx->pass, "lightcontrol.cgi", body)
        : Vapix_Post("lightcontrol.cgi", body);
    if (resp) free(resp);

    if (ctx->phase_off) {
        /* Light just turned off. Done if no more pulses remain. */
        if (ctx->pulses_left <= 0) { free(ctx); return G_SOURCE_REMOVE; }
        ctx->phase_off = 0;
        Runner_Timeout_Add((guint)ctx->gap_ms, light_strobe_cb, ctx, NULL);
    } else {
        /* Light just turned on (a new pulse). Turn off after on_ms. */
        ctx->pulses_left--;
        ctx->phase_off = 1;
        Runner_Timeout_Add((guint)ctx->on_ms, light_strobe_cb, ctx, NULL);
    }
    return G_SOURCE_REMOVE;
}

static void action_light_control(cJSON* cfg) {
    const char* op = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "operation"));
    if (!op) op = "on";
    const char* light_id = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "light_id"));
    if (!light_id || !light_id[0]) light_id = "led0";

    cJSON* req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "apiVersion", "1.0");
    cJSON* p = cJSON_AddObjectToObject(req, "params");
    cJSON_AddStringToObject(p, "lightID", light_id);

    if (strcmp(op, "off") == 0) {
        cJSON_AddStringToObject(req, "method", "deactivateLight");
    } else if (strcmp(op, "auto") == 0) {
        cJSON_AddStringToObject(req, "method", "setAutomaticIntensityMode");
        cJSON_AddBoolToObject(p, "enabled", 1);
    } else {
        /* "on" or "flash" — activate light; optionally set manual intensity first.
         * "flash" additionally drives a timed strobe of one or more pulses. */
        cJSON* intensity_j = cJSON_GetObjectItem(cfg, "intensity");
        if (intensity_j) {
            cJSON_AddStringToObject(req, "method", "setManualIntensity");
            cJSON_AddNumberToObject(p, "intensity", intensity_j->valuedouble);
            char* body = cJSON_PrintUnformatted(req);
            char* resp = VAPIX_POST(cfg, "lightcontrol.cgi", body);
            free(body);
            int ok = vapix_ok(cfg, "light_control intensity", resp);
            free(resp);
            if (!ok) { cJSON_Delete(req); return; }
            cJSON_SetValuestring(cJSON_GetObjectItem(req, "method"), "activateLight");
            cJSON_DeleteItemFromObject(p, "intensity");
        } else {
            cJSON_AddStringToObject(req, "method", "activateLight");
        }
    }

    char* body = cJSON_PrintUnformatted(req); cJSON_Delete(req);
    char* resp = VAPIX_POST(cfg, "lightcontrol.cgi", body);
    free(body);
    int ok = vapix_ok(cfg, "light_control", resp);
    free(resp);
    if (!ok) return;

    /* The call above emitted the first ON pulse; the strobe timer handles its
     * OFF edge and the remaining (count-1) pulses. Driving the LED directly
     * bypasses the firmware light schedule's 1 s minimum. */
    if (strcmp(op, "flash") == 0) {
        cJSON* dur_j = cJSON_GetObjectItem(cfg, "duration_ms");
        int on_ms = dur_j ? (int)dur_j->valuedouble : 300;
        if (on_ms < 50)   on_ms = 50;
        if (on_ms > 5000) on_ms = 5000;

        cJSON* gap_j = cJSON_GetObjectItem(cfg, "gap_ms");
        int gap_ms = gap_j ? (int)gap_j->valuedouble : on_ms;
        if (gap_ms < 50)   gap_ms = 50;
        if (gap_ms > 5000) gap_ms = 5000;

        cJSON* cnt_j = cJSON_GetObjectItem(cfg, "count");
        int count = cnt_j ? (int)cnt_j->valuedouble : 1;
        if (count < 1)  count = 1;
        if (count > 20) count = 20;

        LightStrobeCtx* ctx = calloc(1, sizeof(LightStrobeCtx));
        if (ctx) {
            snprintf(ctx->light_id, sizeof(ctx->light_id), "%s", light_id);
            char _hb[sizeof(ctx->host)];
            const char* _rh = remote_host_scheme(cfg, _hb, sizeof(_hb));
            const char* _ru = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_user"));
            const char* _rp = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "remote_pass"));
            if (_rh) snprintf(ctx->host, sizeof(ctx->host), "%s", _rh);
            if (_ru) snprintf(ctx->user, sizeof(ctx->user), "%s", _ru);
            if (_rp) snprintf(ctx->pass, sizeof(ctx->pass), "%s", _rp);
            ctx->on_ms       = on_ms;
            ctx->gap_ms      = gap_ms;
            ctx->pulses_left = count - 1; /* first pulse already emitted */
            ctx->phase_off   = 1;         /* next edge turns the light off */
            Runner_Timeout_Add((guint)on_ms, light_strobe_cb, ctx, NULL);
        }
    }
}

/* aoa_get_counts: inject accumulated crossline counts into trigger_data so later
 * actions can use {{trigger.aoa_total}}, {{trigger.aoa_human}}, etc. */
static void action_aoa_get_counts(cJSON* cfg, cJSON* trigger_data) {
    cJSON* sid_j = cJSON_GetObjectItem(cfg, "scenario_id");
    if (!sid_j) { LOG_ACTION_ERR("aoa_get_counts: no scenario_id"); return; }
    int scenario_id = (int)sid_j->valuedouble;

    char body[256];
    snprintf(body, sizeof(body),
        "{\"method\":\"getAccumulatedCounts\",\"apiVersion\":\"1.0\","
        "\"params\":{\"scenario\":%d}}", scenario_id);

    char* raw = Vapix_Post_Path("/local/objectanalytics/control.cgi", body);
    /* Object Analytics answers 200 with {"error": ...} for a scenario that
     * does not exist or does not count crossings. */
    if (!vapix_ok(cfg, "aoa_get_counts", raw)) { free(raw); return; }
    if (!raw) { LOG_ACTION_ERR("aoa_get_counts: no answer from Object Analytics"); return; }

    cJSON* root = cJSON_Parse(raw);
    free(raw);
    if (!root) { LOG_ACTION_ERR("aoa_get_counts: invalid JSON response"); return; }

    cJSON* data = cJSON_GetObjectItem(root, "data");
    if (data) {
        static const struct { const char* api; const char* token; } map[] = {
            {"total",             "aoa_total"},
            {"totalHuman",        "aoa_human"},
            {"totalCar",          "aoa_car"},
            {"totalTruck",        "aoa_truck"},
            {"totalBus",          "aoa_bus"},
            {"totalBike",         "aoa_bike"},
            {"totalOtherVehicle", "aoa_otherVehicle"},
            {NULL, NULL}
        };
        for (int i = 0; map[i].api; i++) {
            cJSON* v = cJSON_GetObjectItem(data, map[i].api);
            if (v && cJSON_IsNumber(v)) {
                cJSON_DeleteItemFromObject(trigger_data, map[i].token);
                cJSON_AddNumberToObject(trigger_data, map[i].token, v->valuedouble);
            }
        }
        const char* ts = cJSON_GetStringValue(cJSON_GetObjectItem(data, "timestamp"));
        if (ts) {
            cJSON_DeleteItemFromObject(trigger_data, "aoa_timestamp");
            cJSON_AddStringToObject(trigger_data, "aoa_timestamp", ts);
        }
    }
    cJSON_Delete(root);

    cJSON* reset_j = cJSON_GetObjectItem(cfg, "reset_after");
    if (reset_j && cJSON_IsTrue(reset_j)) {
        char rbody[256];
        snprintf(rbody, sizeof(rbody),
            "{\"method\":\"resetAccumulatedCounts\",\"apiVersion\":\"1.0\","
            "\"params\":{\"scenario\":%d}}", scenario_id);
        char* rresp = Vapix_Post_Path("/local/objectanalytics/control.cgi", rbody);
        vapix_ok(cfg, "aoa_get_counts reset", rresp);
        free(rresp);
    }
}

/* acap_control — start, stop, or restart another installed ACAP application */
static void action_acap_control(cJSON* cfg) {
    const char* package = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "package"));
    if (!package || !package[0]) { LOG_ACTION_ERR("acap_control: no package specified"); return; }
    for (const char* c = package; *c; c++) {
        if (!isalnum((unsigned char)*c) && *c != '_' && *c != '-') {
            LOG_ACTION_ERR("acap_control: invalid package name '%.64s'", package);
            return;
        }
    }
    const char* op = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "operation"));
    if (!op) op = "start";
    if (strcmp(op, "start") != 0 && strcmp(op, "stop") != 0 && strcmp(op, "restart") != 0) {
        LOG_ACTION_ERR("acap_control: operation must be start, stop or restart, not '%.32s'", op);
        return;
    }
    /* AXIS OS 13 restarts an app that is told to start while running (and
     * only then answers "already running"), so a running app is left alone. */
    if (strcmp(op, "start") == 0) {
        char* list = VAPIX_GET(cfg, "applications/list.cgi");
        if (!vapix_ok(cfg, "acap_control", NULL)) { free(list); return; }
        char needle[96];
        snprintf(needle, sizeof(needle), "<application Name=\"%s\"", package);
        const char* app = list ? strstr(list, needle) : NULL;
        const char* app_end = app ? strchr(app, '>') : NULL;
        const char* status = app ? strstr(app, " Status=\"") : NULL;
        int running = status && app_end && status < app_end &&
                      strncmp(status + 9, "Running\"", 8) == 0;
        int listed = list && strstr(list, "<application ") != NULL;
        free(list);
        if (running) return;
        if (listed && !app) { LOG_ACTION_ERR("acap_control: %s is not installed", package); return; }
    }

    char req[256];
    snprintf(req, sizeof(req), "applications/control.cgi?package=%s&action=%s", package, op);
    char* resp = VAPIX_GET(cfg, req);
    if (!vapix_ok(cfg, "acap_control", NULL)) { free(resp); return; }

    /* control.cgi answers 200 with "Error: N": 4 = not installed, 6 = already
     * running, 7 = not running. Starting a running app or stopping a stopped
     * one already has the wanted result. */
    const char* t = resp ? resp : "";
    while (*t == ' ' || *t == '\r' || *t == '\n') t++;
    int code = strncmp(t, "Error:", 6) == 0 ? atoi(t + 6) : 0;
    if (code == 4)
        LOG_ACTION_ERR("acap_control: %s is not installed", package);
    else if (!((code == 6 && strcmp(op, "start") == 0) || (code == 7 && strcmp(op, "stop") == 0)))
        vapix_ok(cfg, "acap_control", resp);
    free(resp);
}

/*-----------------------------------------------------
 * Async delay support
 *-----------------------------------------------------*/
typedef struct {
    char    rule_id[37];
    cJSON*  remaining_actions; /* cJSON array slice (we own this) */
    cJSON*  trigger_data;      /* duplicated */
} DelayCtx;

static gboolean delay_resume(gpointer user_data);

static gboolean delay_resume(gpointer user_data) {
    DelayCtx* ctx = (DelayCtx*)user_data;
    execute_from(ctx->rule_id, ctx->remaining_actions, 0, ctx->trigger_data);
    cJSON_Delete(ctx->remaining_actions);
    cJSON_Delete(ctx->trigger_data);
    free(ctx);
    return G_SOURCE_REMOVE;
}

/* Waiting for ALPV to save a car's image must not block the main loop, so the
 * HTTP Request and the actions after it are re-run from a 1 s timer. */
#define ALPV_IMAGE_MAX_ATTEMPTS 15

typedef struct {
    DelayCtx d;
    int      attempt;
} AlpvRetryCtx;

static gboolean alpv_retry_resume(gpointer user_data) {
    AlpvRetryCtx* ctx = (AlpvRetryCtx*)user_data;
    execute_from_ex(ctx->d.rule_id, ctx->d.remaining_actions, 0, ctx->d.trigger_data, ctx->attempt);
    cJSON_Delete(ctx->d.remaining_actions);
    cJSON_Delete(ctx->d.trigger_data);
    free(ctx);
    return G_SOURCE_REMOVE;
}

/*-----------------------------------------------------
 * Notification Digest — buffer messages and flush
 * periodically instead of sending one per event.
 *-----------------------------------------------------*/
#define MAX_DIGEST_BUFFERS 32
#define MAX_DIGEST_LINES   200

typedef struct {
    char   rule_id[37];
    char   deliver_via[16]; /* "slack", "teams", "email", "mqtt", "telegram" */
    cJSON* config;          /* retained delivery config (webhook_url, etc.) */
    char*  lines[MAX_DIGEST_LINES];
    int    line_count;
    int    interval;        /* flush interval in seconds */
    time_t last_flush;
} DigestBuf;

static DigestBuf digest_bufs[MAX_DIGEST_BUFFERS];
static int       digest_buf_count = 0;
/* Rules are edited from API threads while the 1 s tick flushes buffers. */
static GMutex    digest_lock;

/* Takes the rule's current digest settings, keeping the queued lines, so an
 * edit applies to the next delivery. */
static void digest_apply_config_locked(DigestBuf* d, cJSON* cfg) {
    const char* via = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "deliver_via"));
    snprintf(d->deliver_via, sizeof(d->deliver_via), "%s", via ? via : "slack");
    cJSON_Delete(d->config);
    d->config = cJSON_Duplicate(cfg, 1);
    cJSON* iv = cJSON_GetObjectItem(cfg, "interval");
    d->interval = cJSON_IsNumber(iv) ? (int)iv->valuedouble : 300;
    if (d->interval < 30) d->interval = 30;
}

static DigestBuf* digest_find_locked(const char* rule_id) {
    for (int i = 0; i < digest_buf_count; i++)
        if (strcmp(digest_bufs[i].rule_id, rule_id) == 0) return &digest_bufs[i];
    return NULL;
}

static void digest_free_locked(DigestBuf* d) {
    for (int i = 0; i < d->line_count; i++) free(d->lines[i]);
    cJSON_Delete(d->config);
    int index = (int)(d - digest_bufs);
    if (index < digest_buf_count - 1)
        digest_bufs[index] = digest_bufs[digest_buf_count - 1];
    digest_buf_count--;
}

/* Moves the queued lines into a delivery payload (caller owns it), or NULL. */
static cJSON* digest_take_locked(DigestBuf* d) {
    if (d->line_count == 0) return NULL;

    size_t total_len = 0;
    for (int i = 0; i < d->line_count; i++)
        total_len += strlen(d->lines[i]) + 1;
    char* combined = malloc(total_len + 64);
    if (!combined) return NULL;
    int n = snprintf(combined, 64, "[%d events]\n", d->line_count);
    char* o = combined + n;
    for (int i = 0; i < d->line_count; i++) {
        size_t len = strlen(d->lines[i]);
        memcpy(o, d->lines[i], len);
        o += len;
        *o++ = '\n';
        free(d->lines[i]);
        d->lines[i] = NULL;
    }
    *o = '\0';
    d->line_count = 0;
    d->last_flush = time(NULL);

    cJSON* payload = cJSON_Duplicate(d->config, 1);
    cJSON_DeleteItemFromObject(payload, "type");
    cJSON_AddStringToObject(payload, "type", d->deliver_via);
    /* Fill every text field a handler may read: message (chat), body (email), payload (MQTT) */
    cJSON_DeleteItemFromObject(payload, "message");
    cJSON_AddStringToObject(payload, "message", combined);
    cJSON_DeleteItemFromObject(payload, "body");
    cJSON_AddStringToObject(payload, "body", combined);
    cJSON_DeleteItemFromObject(payload, "payload");
    cJSON_AddStringToObject(payload, "payload", combined);
    free(combined);
    return payload;
}

static void digest_deliver(cJSON* payload) {
    const char* via = cJSON_GetStringValue(cJSON_GetObjectItem(payload, "type"));
    cJSON* empty_td = cJSON_CreateObject();
    if (strcmp(via, "slack") == 0)
        action_slack_webhook(payload, empty_td);
    else if (strcmp(via, "teams") == 0)
        action_teams_webhook(payload, empty_td);
    else if (strcmp(via, "email") == 0)
        action_email(payload, empty_td);
    else if (strcmp(via, "mqtt") == 0)
        action_mqtt_publish(NULL, payload, empty_td);
    else if (strcmp(via, "telegram") == 0)
        action_telegram(payload, empty_td);
    else
        LOG_WARN("digest: unknown deliver_via '%s'", via);
    cJSON_Delete(empty_td);
    cJSON_Delete(payload);
}

static void action_digest(const char* rule_id, cJSON* cfg, cJSON* trigger_data) {
    const char* line_tmpl = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "line"));
    if (!line_tmpl) line_tmpl = "{{timestamp}} — {{trigger_json}}";
    char* line = Actions_Expand_Template(line_tmpl, trigger_data);

    /* A test run (no rule) delivers its one line at once, to check delivery. */
    if (!rule_id) {
        DigestBuf once;
        memset(&once, 0, sizeof(once));
        digest_apply_config_locked(&once, cfg);
        once.lines[once.line_count++] = line;
        cJSON* payload = digest_take_locked(&once);
        cJSON_Delete(once.config);
        if (payload) digest_deliver(payload);
        return;
    }

    g_mutex_lock(&digest_lock);
    DigestBuf* d = digest_find_locked(rule_id);
    if (!d && digest_buf_count < MAX_DIGEST_BUFFERS) {
        d = &digest_bufs[digest_buf_count++];
        memset(d, 0, sizeof(*d));
        snprintf(d->rule_id, sizeof(d->rule_id), "%s", rule_id);
        d->last_flush = time(NULL);
    }
    if (d) {
        digest_apply_config_locked(d, cfg);
        if (d->line_count < MAX_DIGEST_LINES) {
            d->lines[d->line_count++] = line;
            line = NULL;
        }
    }
    g_mutex_unlock(&digest_lock);

    if (!d) LOG_ACTION_ERR("digest: more than %d rules are collecting digests", MAX_DIGEST_BUFFERS);
    free(line); /* buffer full: dropped */
}

void Actions_Digest_Rule_Changed(const char* rule_id, cJSON* actions) {
    if (!rule_id) return;
    cJSON* cfg = NULL;
    cJSON* action;
    cJSON_ArrayForEach(action, actions) {
        const char* type = cJSON_GetStringValue(cJSON_GetObjectItem(action, "type"));
        if (type && strcmp(type, "digest") == 0) {
            cfg = action;
            break;
        }
    }
    g_mutex_lock(&digest_lock);
    DigestBuf* d = digest_find_locked(rule_id);
    if (d) {
        if (cfg) digest_apply_config_locked(d, cfg);
        else     digest_free_locked(d); /* rule deleted or its digest removed */
    }
    g_mutex_unlock(&digest_lock);
}

/* Called from the 1 s Engine_Tick timer in main.c */
static void digest_deliver_job(gpointer data) {
    digest_deliver(data);
}

void Actions_Digest_Tick(void) {
    time_t now = time(NULL);
    cJSON* due[MAX_DIGEST_BUFFERS];
    int ndue = 0;
    g_mutex_lock(&digest_lock);
    for (int i = 0; i < digest_buf_count; i++) {
        DigestBuf* d = &digest_bufs[i];
        if (d->line_count > 0 && (now - d->last_flush) >= d->interval) {
            cJSON* payload = digest_take_locked(d);
            if (payload) due[ndue++] = payload;
        }
    }
    g_mutex_unlock(&digest_lock);
    for (int i = 0; i < ndue; i++)
        Runner_Post("_digest_", digest_deliver_job, due[i], NULL);
}

/* A value to write as text: templates expanded, numbers as written. */
static char* mb_value_text(cJSON* v, cJSON* trigger_data) {
    char buf[64];
    if (cJSON_IsNumber(v)) {
        snprintf(buf, sizeof(buf), "%.17g", v->valuedouble);
        return strdup(buf);
    }
    if (cJSON_IsBool(v)) return strdup(cJSON_IsTrue(v) ? "1" : "0");
    if (cJSON_IsString(v)) return Actions_Expand_Template(v->valuestring, trigger_data);
    return strdup("0");
}

static int mb_parse_number(const char* text, double* out) {
    while (*text == ' ') text++;
    char* end;
    *out = strtod(text, &end);
    while (*end == ' ') end++;
    return end != text && *end == '\0' ? 0 : -1;
}

/* Encode one value into f->nregs registers (one 0/1 for a coil). */
static int mb_encode_value(cJSON* v, const mb_field_t* f, int bits, cJSON* trigger_data,
                           uint16_t* regs, char* err, size_t err_size) {
    char* text = mb_value_text(v, trigger_data);
    if (!text) { snprintf(err, err_size, "out of memory"); return -1; }
    int rc = 0;
    double d;
    if (bits) {
        if (strcasecmp(text, "true") == 0 || strcasecmp(text, "on") == 0) regs[0] = 1;
        else if (strcasecmp(text, "false") == 0 || strcasecmp(text, "off") == 0 || !text[0]) regs[0] = 0;
        else if (mb_parse_number(text, &d) == 0) regs[0] = d != 0;
        else { snprintf(err, err_size, "'%.40s' is not on/off or a number", text); rc = -1; }
    } else if (f->type == MB_T_STRING) {
        if (mb_encode_string(text, f->nregs, f->order, f->charset, f->fill, regs, NULL) != 0) {
            snprintf(err, err_size, "text is %d bytes in %s; %d registers hold %d",
                     (int)mb_text_encode(text, f->charset, NULL, 0, NULL, NULL),
                     mb_charset_name(f->charset), f->nregs, f->nregs * 2);
            rc = -1;
        }
    } else if (mb_parse_number(text, &d) != 0) {
        snprintf(err, err_size, "'%.40s' is not a number", text);
        rc = -1;
    } else if (mb_encode_field(d, f, regs) != 0) {
        snprintf(err, err_size, "%.40s is out of range for %s", text, mb_type_name(f->type));
        rc = -1;
    }
    free(text);
    return rc;
}

typedef struct {
    mb_field_t f;
    uint16_t   regs[MB_MAX_STRING_REGS];
} MbWriteValue;

static int mb_write_value_cmp(const void* a, const void* b) {
    return ((const MbWriteValue*)a)->f.reg - ((const MbWriteValue*)b)->f.reg;
}

/* Set while Actions_Test runs on this thread: Modbus writes then wait for
 * the device's answer so the test reports it. */
static __thread int g_action_testing = 0;
#define MB_TEST_TIMEOUT_MS 10000

/* modbus_write — write one typed value, or a block of "values", to Modbus
 * holding registers or coils (TCP or RTU/RS-485). Values are encoded here on
 * the main loop; the requests run on the Modbus worker thread so a device that
 * doesn't answer can't stall the main loop. Writes keep their order. Adjacent
 * registers share a request (FC16/FC15) up to the Modbus limit, and a value
 * longer than that (a long string) is split; a single register or coil uses
 * FC06/FC05 unless the function says otherwise. */
static void action_modbus_write(cJSON* cfg, cJSON* trigger_data) {
    char err[160], ferr[160];
    if (!mb_validate_write(cfg, err, sizeof(err))) {
        LOG_ACTION_ERR("modbus_write: %s", err);
        return;
    }
    const char* rtype = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "register_type"));
    int bits = rtype && strcmp(rtype, "coil") == 0;
    cJSON* slave_j = cJSON_GetObjectItem(cfg, "slave_id");
    int slave_id = cJSON_IsNumber(slave_j) ? (int)slave_j->valuedouble
                 : cJSON_IsString(slave_j) ? atoi(slave_j->valuestring) : 1;
    const char* fn = cJSON_GetStringValue(cJSON_GetObjectItem(cfg, "function"));
    int force_multi = fn && (strcmp(fn, "fc15") == 0 || strcmp(fn, "fc16") == 0);

    cJSON* values = cJSON_GetObjectItem(cfg, "values");
    int block = cJSON_IsArray(values) && cJSON_GetArraySize(values) > 0;
    int n = block ? cJSON_GetArraySize(values) : 1;
    MbWriteValue* wv = calloc((size_t)n, sizeof(*wv));
    mb_field_t* fs = calloc((size_t)n, sizeof(*fs));
    if (!wv || !fs) { LOG_ACTION_ERR("modbus_write: out of memory"); free(wv); free(fs); return; }
    int ok = 1;
    if (block) {
        int i = 0;
        cJSON* e;
        cJSON_ArrayForEach(e, values) {
            if (mb_field_parse(e, "type", "order", bits, &wv[i].f, ferr, sizeof(ferr)) != 0 ||
                mb_encode_value(cJSON_GetObjectItem(e, "value"), &wv[i].f, bits, trigger_data,
                                wv[i].regs, ferr, sizeof(ferr)) != 0) {
                snprintf(err, sizeof(err), "values entry %d: %.120s", i + 1, ferr);
                ok = 0;
                break;
            }
            i++;
        }
        qsort(wv, (size_t)n, sizeof(*wv), mb_write_value_cmp);
    } else if (mb_field_parse(cfg, "data_type", "word_order", bits, &wv[0].f, ferr, sizeof(ferr)) != 0 ||
               mb_encode_value(cJSON_GetObjectItem(cfg, "value"), &wv[0].f, bits, trigger_data,
                               wv[0].regs, ferr, sizeof(ferr)) != 0) {
        snprintf(err, sizeof(err), "%s", ferr);
        ok = 0;
    }
    if (!ok) {
        LOG_ACTION_ERR("modbus_write: register %d not written: %s", wv[0].f.reg, err);
        free(wv);
        free(fs);
        return;
    }

    for (int i = 0; i < n; i++) fs[i] = wv[i].f;
    mb_span_t spans[MB_MAX_REQUESTS];
    int nspans = mb_plan_writes(fs, n, bits ? MB_MAX_WRITE_BITS : MB_MAX_WRITE_REGS, spans, MB_MAX_REQUESTS);
    free(fs);
    uint16_t run[MB_MAX_WRITE_BITS];
    for (int si = 0; si < nspans; si++) {
        const mb_span_t* sp = &spans[si];
        /* The registers of this request, from the values that overlap it */
        for (int i = 0; i < n; i++) {
            int lo = wv[i].f.reg > sp->address ? wv[i].f.reg : sp->address;
            int hi = wv[i].f.reg + wv[i].f.nregs < sp->address + sp->count
                   ? wv[i].f.reg + wv[i].f.nregs : sp->address + sp->count;
            if (lo < hi)
                memcpy(run + (lo - sp->address), wv[i].regs + (lo - wv[i].f.reg),
                       (size_t)(hi - lo) * sizeof(uint16_t));
        }
        int fc = bits ? (sp->count == 1 && !force_multi ? 0x05 : 0x0F)
                      : (sp->count == 1 && !force_multi ? 0x06 : 0x10);
        if (!g_action_testing) {
            if (modbus_submit_write(cfg, slave_id, fc, sp->address, sp->count, run) != 0) {
                LOG_ACTION_ERR("modbus_write: could not queue write to register %d", sp->address);
                break;
            }
            continue;
        }
        mb_status_t st;
        int rc = modbus_write_wait(cfg, slave_id, fc, sp->address, sp->count, run, MB_TEST_TIMEOUT_MS, &st);
        if (rc == -2) {
            LOG_ACTION_ERR("modbus_write: no answer within %d s (register %d)", MB_TEST_TIMEOUT_MS / 1000, sp->address);
            break;
        }
        if (rc != 0) {
            LOG_ACTION_ERR("modbus_write: could not queue write to register %d", sp->address);
            break;
        }
        if (!st.ok) {
            char desc[128];
            mb_err_describe(&st.err, desc, sizeof(desc));
            LOG_ACTION_ERR("modbus_write: %s, slave %d, FC%02d register %d: %s",
                           st.device, slave_id, fc, sp->address, desc);
            break;
        }
    }
    free(wv);
}

static void execute_from(const char* rule_id, cJSON* actions_array,
                         int start_index, cJSON* trigger_data) {
    execute_from_ex(rule_id, actions_array, start_index, trigger_data, 0);
}

static void execute_from_ex(const char* rule_id, cJSON* actions_array,
                            int start_index, cJSON* trigger_data, int alpv_attempt) {
    g_current_rule_id = rule_id;
    int total = cJSON_GetArraySize(actions_array);
    for (int i = start_index; i < total; i++) {
        cJSON* action = cJSON_GetArrayItem(actions_array, i);
        if (!action) continue;
        const char* type = cJSON_GetStringValue(cJSON_GetObjectItem(action, "type"));
        if (!type) continue;

        if (strcmp(type, "delay") == 0) {
            cJSON* sec_j = cJSON_GetObjectItem(action, "seconds");
            int seconds = sec_j ? (int)sec_j->valuedouble : 1;
            if (seconds < 1) seconds = 1;

            cJSON* remaining = cJSON_CreateArray();
            for (int j = i + 1; j < total; j++)
                cJSON_AddItemToArray(remaining, cJSON_Duplicate(cJSON_GetArrayItem(actions_array, j), 1));

            DelayCtx* ctx = malloc(sizeof(DelayCtx));
            snprintf(ctx->rule_id, sizeof(ctx->rule_id), "%s", rule_id ? rule_id : "");
            ctx->remaining_actions = remaining;
            ctx->trigger_data = trigger_data ? cJSON_Duplicate(trigger_data, 1) : cJSON_CreateNull();
            Runner_Timeout_Add_Seconds((guint)seconds, delay_resume, ctx, NULL);
            return; /* stop synchronous execution */
        }

        /* http_request with "attach_alpv_image": add the image ALPV saved for
         * the car as {{trigger.alpv_image_base64}}, retrying until it exists */
        cJSON* alpv_j = cJSON_GetObjectItem(action, "attach_alpv_image");
        if (strcmp(type, "http_request") == 0 && alpv_j && cJSON_IsTrue(alpv_j)) {
            int attempt = (i == start_index) ? alpv_attempt : 0;
            const char* car_id = trigger_data ? cJSON_GetStringValue(cJSON_GetObjectItem(trigger_data, "carID")) : NULL;
            int status = -1;
            char* b64 = car_id ? alpv_try_image_base64(car_id, &status) : NULL;
            if (!car_id) LOG_WARN("http_request: attach_alpv_image needs an ALPV event with carID");

            if (!b64 && status >= 0 && attempt + 1 < ALPV_IMAGE_MAX_ATTEMPTS) {
                cJSON* remaining = cJSON_CreateArray();
                for (int j = i; j < total; j++)
                    cJSON_AddItemToArray(remaining, cJSON_Duplicate(cJSON_GetArrayItem(actions_array, j), 1));
                AlpvRetryCtx* ctx = malloc(sizeof(AlpvRetryCtx));
                snprintf(ctx->d.rule_id, sizeof(ctx->d.rule_id), "%s", rule_id ? rule_id : "");
                ctx->d.remaining_actions = remaining;
                ctx->d.trigger_data = cJSON_Duplicate(trigger_data, 1);
                ctx->attempt = attempt + 1;
                Runner_Timeout_Add_Seconds(1, alpv_retry_resume, ctx, NULL);
                return; /* resume from this action once ALPV has saved the image */
            }
            if (!b64 && car_id)
                LOG_WARN("alpv image: none for car %s after %d s, sending without it",
                         car_id, attempt + 1);

            cJSON* td = trigger_data ? cJSON_Duplicate(trigger_data, 1) : cJSON_CreateObject();
            if (b64) { cJSON_AddStringToObject(td, "alpv_image_base64", b64); free(b64); }
            action_http_request(rule_id, action, td);
            cJSON_Delete(td);
            continue;
        }

        /* Synchronous actions */
        if      (strcmp(type, "http_request")      == 0) action_http_request(rule_id, action, trigger_data);
        else if (strcmp(type, "recording")         == 0) action_recording(rule_id, action);
        else if (strcmp(type, "overlay_text")      == 0) action_overlay_text(rule_id, action, trigger_data);
        else if (strcmp(type, "overlay_image")     == 0) action_overlay_image(rule_id, action, trigger_data);
        else if (strcmp(type, "ptz_preset")        == 0) action_ptz_preset(action);
        else if (strcmp(type, "io_output")         == 0) action_io_output(rule_id, action);
        else if (strcmp(type, "io_flash")          == 0) action_io_flash(rule_id, action);
        else if (strcmp(type, "audio_clip")              == 0) action_audio_clip(rule_id, action);
        else if (strcmp(type, "paging_console_execute")    == 0) action_paging_console_execute(action);
        else if (strcmp(type, "paging_console_button")     == 0) action_paging_console_button(action);
        else if (strcmp(type, "siren_light")               == 0) action_siren_light(rule_id, action);
        else if (strcmp(type, "send_syslog")       == 0) action_send_syslog(action, trigger_data);
        else if (strcmp(type, "fire_vapix_event")  == 0) action_fire_vapix_event(action, trigger_data);
        else if (strcmp(type, "set_variable")      == 0) action_set_variable(action, trigger_data);
        else if (strcmp(type, "increment_counter") == 0) action_increment_counter(action);
        else if (strcmp(type, "mqtt_publish")      == 0) action_mqtt_publish(rule_id, action, trigger_data);
        else if (strcmp(type, "sparkplug_publish") == 0) action_sparkplug_publish(action, trigger_data);
        else if (strcmp(type, "slack_webhook")    == 0) action_slack_webhook(action, trigger_data);
        else if (strcmp(type, "teams_webhook")    == 0) action_teams_webhook(action, trigger_data);
        else if (strcmp(type, "influxdb_write")   == 0) action_influxdb_write(action, trigger_data);
        else if (strcmp(type, "email")            == 0) action_email(action, trigger_data);
        else if (strcmp(type, "telegram")         == 0) action_telegram(action, trigger_data);
        else if (strcmp(type, "ftp_upload")       == 0) action_ftp_upload(action, trigger_data);
        else if (strcmp(type, "digest")           == 0) action_digest(rule_id, action, trigger_data);
        else if (strcmp(type, "run_rule")          == 0) action_run_rule(action);
        else if (strcmp(type, "set_rule_enabled")  == 0) action_set_rule_enabled(action);
        else if (strcmp(type, "vapix_query")       == 0) action_vapix_query(action, trigger_data);
        else if (strcmp(type, "guard_tour")        == 0) action_guard_tour(action);
        else if (strcmp(type, "set_device_param")  == 0) action_set_device_param(action, trigger_data);
        else if (strcmp(type, "snapshot_upload")   == 0) action_snapshot_upload(action, trigger_data);
        else if (strcmp(type, "ir_cut_filter")     == 0) action_ir_cut_filter(action);
        else if (strcmp(type, "privacy_mask")      == 0) action_privacy_mask(action);
        else if (strcmp(type, "wiper")             == 0) action_wiper(action);
        else if (strcmp(type, "light_control")     == 0) action_light_control(action);
        else if (strcmp(type, "acap_control")      == 0) action_acap_control(action);
        else if (strcmp(type, "aoa_get_counts")    == 0) action_aoa_get_counts(action, trigger_data);
        else if (strcmp(type, "speaker_display")    == 0) action_speaker_display(rule_id, action, trigger_data);
        else if (strcmp(type, "modbus_write")       == 0) action_modbus_write(action, trigger_data);
        else LOG_WARN("unknown action type '%s'", type);
    }
}

void Actions_Execute(const char* rule_id, cJSON* actions_array, cJSON* trigger_data) {
    if (!actions_array) return;
    execute_from(rule_id, actions_array, 0, trigger_data);
}

static int actions_test_here(const char* type, cJSON* config) {

    cJSON* action = cJSON_Duplicate(config, 1);
    cJSON_DeleteItemFromObject(action, "type");
    cJSON_AddStringToObject(action, "type", type);
    cJSON* arr = cJSON_CreateArray();
    cJSON_AddItemToArray(arr, action);

    /* Failures reported via LOG_ACTION_ERR land in g_action_error */
    g_action_error[0] = '\0';
    cJSON* td = cJSON_CreateObject();
    cJSON_AddStringToObject(td, "type", "test");
    g_action_testing = 1;
    execute_from(NULL, arr, 0, td);
    g_action_testing = 0;

    int failed = g_action_error[0] ? 1 : 0;
    char rname[128];
    snprintf(rname, sizeof(rname), "Test: %s", type);
    EventLog_Append("_test_", rname, 1, NULL, td, 1, failed);
    if (failed) EventLog_Set_Action_Error("_test_", g_action_error);

    cJSON_Delete(td);
    cJSON_Delete(arr);
    return failed ? -1 : 0;
}

typedef struct {
    const char* type;
    cJSON* config;
    int result;
    char error[sizeof(g_action_error)];
} TestJob;

static void test_job(gpointer data) {
    TestJob* job = data;
    job->result = actions_test_here(job->type, job->config);
    snprintf(job->error, sizeof(job->error), "%s", g_action_error);
}

/* Runs on a worker like rule actions do (its own lane, so it never waits
 * behind a rule); the error comes back to the caller's thread. */
int Actions_Test(const char* type, cJSON* config) {
    if (!type || !config) return -1;
    static gint seq;
    char lane[32];
    snprintf(lane, sizeof(lane), "_test_%d", g_atomic_int_add(&seq, 1));
    TestJob job = {type, config, -1, ""};
    Runner_Call(lane, test_job, &job);
    snprintf(g_action_error, sizeof(g_action_error), "%s", job.error);
    return job.result;
}
