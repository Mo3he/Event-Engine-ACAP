#include "vapix.h"

#include <curl/curl.h>
#include <gio/gio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

#include "engine/event_log.h"

#define LOG_WARN(fmt, args...) EventLog_Syslog(LOG_WARNING, "acap", fmt, ## args)

/* The service account is only accepted on this loopback alias. */
#define SERVICE_HOST    "127.0.0.12"
#define ANONYMOUS_HOST  "127.0.0.1"
#define CONNECT_TIMEOUT 5L
#define REQUEST_TIMEOUT 30L

/* "user:password", read once at startup and never changed afterwards. */
static char* credentials = NULL;
static __thread long last_http = -1;

typedef enum {
    LOG_NONE,
    LOG_ERRORS,
    LOG_ERRORS_EXCEPT_404, /* 404: the API or app isn't installed, which is normal */
} Logging;

typedef struct {
    const char* method;
    const char* path;
    const char* body;
    const char* content_type;
    int         service_account_only;
    int         track_status;
    Logging     logging;
} Request;

typedef struct {
    char*  data;
    size_t size;
} Buffer;

static size_t on_data(char* ptr, size_t size, size_t count, void* user_data) {
    Buffer* buffer = user_data;
    size_t chunk = size * count;
    char* grown = realloc(buffer->data, buffer->size + chunk + 1);
    if (!grown) return 0;
    memcpy(grown + buffer->size, ptr, chunk);
    buffer->data = grown;
    buffer->size += chunk;
    buffer->data[buffer->size] = '\0';
    return chunk;
}

/* NULL when nothing came back, even on success. */
static char* perform(const Request* r, size_t* size, long* status_out) {
    if (r->track_status) last_http = -1;
    if (size) *size = 0;
    if (status_out) *status_out = 0;
    if (!r->path || (r->service_account_only && !credentials)) {
        if (r->logging != LOG_NONE) LOG_WARN("VAPIX %s %s: no service account", r->method, r->path ? r->path : "");
        return NULL;
    }

    CURL* curl = curl_easy_init();
    if (!curl) return NULL;

    gchar* url = g_strdup_printf("http://%s%s", credentials ? SERVICE_HOST : ANONYMOUS_HOST, r->path);
    Buffer buffer = {NULL, 0};
    struct curl_slist* headers = NULL;

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, CONNECT_TIMEOUT);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, REQUEST_TIMEOUT);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_data);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);
    if (credentials) {
        curl_easy_setopt(curl, CURLOPT_USERPWD, credentials);
        curl_easy_setopt(curl, CURLOPT_HTTPAUTH, (long)CURLAUTH_BASIC);
    }
    if (r->body) {
        gchar* type = g_strdup_printf("Content-Type: %s", r->content_type);
        headers = curl_slist_append(headers, type);
        g_free(type);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, r->body);
        if (strcmp(r->method, "POST") != 0)
            curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, r->method);
    }

    CURLcode res = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    g_free(url);

    if (status_out) *status_out = status;
    if (res != CURLE_OK) {
        if (r->logging != LOG_NONE)
            LOG_WARN("VAPIX %s %s: %s", r->method, r->path, curl_easy_strerror(res));
        free(buffer.data);
        return NULL;
    }
    if (r->track_status) last_http = status;
    if (status >= 300 && r->logging != LOG_NONE) {
        if (status == 404 && r->logging == LOG_ERRORS_EXCEPT_404)
            syslog(LOG_INFO, "VAPIX %s %s returned 404 (not installed)", r->method, r->path);
        else
            LOG_WARN("VAPIX %s %s returned HTTP %ld", r->method, r->path, status);
    }
    if (status >= 300 && !status_out) {
        free(buffer.data);
        return NULL;
    }
    if (size) *size = buffer.size;
    return buffer.data;
}

static char* cgi_request(const char* method, const char* cgi, const char* body, Logging logging,
                         int service_account_only) {
    if (!cgi) return NULL;
    gchar* path = g_strconcat("/axis-cgi/", cgi, NULL);
    Request r = {method, path, body, "application/json", service_account_only, 1, logging};
    char* result = perform(&r, NULL, NULL);
    g_free(path);
    return result;
}

char* Vapix_Get(const char* cgi) {
    return cgi_request("GET", cgi, NULL, LOG_ERRORS, 0);
}

char* Vapix_Post(const char* cgi, const char* body) {
    if (!body) return NULL;
    return cgi_request("POST", cgi, body, LOG_ERRORS_EXCEPT_404, 1);
}

char* Vapix_Get_Path(const char* path) {
    Request r = {"GET", path, NULL, NULL, 0, 1, LOG_ERRORS};
    return perform(&r, NULL, NULL);
}

char* Vapix_Post_Path(const char* path, const char* body) {
    if (!body) return NULL;
    Request r = {"POST", path, body, "application/json", 0, 1, LOG_ERRORS_EXCEPT_404};
    return perform(&r, NULL, NULL);
}

char* Vapix_Put_Path(const char* path, const char* body) {
    if (!body) return NULL;
    Request r = {"PUT", path, body, "application/json", 0, 1, LOG_ERRORS};
    return perform(&r, NULL, NULL);
}

char* Vapix_Soap_Post(const char* path, const char* soap_body) {
    if (!soap_body) return NULL;
    Request r = {"POST", path, soap_body, "application/soap+xml; charset=utf-8", 0, 0, LOG_NONE};
    return perform(&r, NULL, NULL);
}

char* Vapix_Post_Path_Raw(const char* path, const char* body, long* http_code) {
    if (!body) return NULL;
    long status = 0;
    Request r = {"POST", path, body, "application/json", 0, 0, LOG_NONE};
    char* result = perform(&r, NULL, &status);
    if (http_code) *http_code = status;
    return result;
}

char* Vapix_Get_Binary_Path(const char* path, size_t* size) {
    if (!size) return NULL;
    Request r = {"GET", path, NULL, NULL, 0, 1, LOG_ERRORS};
    return perform(&r, size, NULL);
}

char* Vapix_Get_Binary(const char* cgi, size_t* size) {
    if (!cgi || !size) return NULL;
    gchar* path = g_strconcat("/axis-cgi/", cgi, NULL);
    char* result = Vapix_Get_Binary_Path(path, size);
    g_free(path);
    return result;
}

long Vapix_Last_HTTP(void) {
    return last_http;
}

static char* fetch_credentials(void) {
    GError* error = NULL;
    GDBusConnection* connection = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    if (!connection) {
        syslog(LOG_INFO, "VAPIX: no system bus: %s", error ? error->message : "unknown error");
        g_clear_error(&error);
        return NULL;
    }

    GVariant* result = g_dbus_connection_call_sync(
        connection, "com.axis.HTTPConf1", "/com/axis/HTTPConf1/VAPIXServiceAccounts1",
        "com.axis.HTTPConf1.VAPIXServiceAccounts1", "GetCredentials", g_variant_new("(s)", "acap"),
        NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, &error);
    g_object_unref(connection);
    if (!result) {
        LOG_WARN("VAPIX service account unavailable: %s", error ? error->message : "unknown error");
        g_clear_error(&error);
        return NULL;
    }

    const char* value = NULL;
    g_variant_get(result, "(&s)", &value);
    char* parsed = value && strchr(value, ':') ? g_strdup(value) : NULL;
    if (!parsed) LOG_WARN("VAPIX service account: unexpected credential format");
    g_variant_unref(result);
    return parsed;
}

/* Before any thread uses curl: curl_global_init() isn't thread-safe. The
 * credentials are kept until exit, as worker threads may still be using them
 * during shutdown. */
void Vapix_Init(void) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    credentials = fetch_credentials();
}
