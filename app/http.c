#include "http.h"

#include <gio/gio.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

#include "engine/event_log.h"

#define LOG_WARN(fmt, args...) EventLog_Syslog(LOG_WARNING, "acap", fmt, ## args)

#define MAX_NODES       32
#define MAX_HEADER_SIZE (16 * 1024)
#define READ_TIMEOUT_S  10
#define STOP_TIMEOUT_S  5

struct HttpRequest {
    char   method[16];
    char*  path;
    char*  query;
    char*  content_type;
    gboolean from_browser; /* has an Origin header */
    char*  body;
    size_t body_length;
};

struct HttpResponse {
    int      status;
    gboolean responded;
    GString* headers;
    GString* body;
};

typedef struct {
    char         name[64];
    Http_Handler handler;
} Node;

static Node nodes[MAX_NODES];
static int node_count = 0;
static char prefix[96] = "";

static GThread* thread = NULL;
static GMainContext* context = NULL;
static GMainLoop* loop = NULL;
static unsigned short listen_port = 0;
static GMutex state_lock;
static GCond state_cond;
static int state = 0; /* 0 starting, 1 running, -1 failed or stopped */

/*-----------------------------------------------------
 * Routes and request accessors
 *-----------------------------------------------------*/

int Http_Node(const char* name, Http_Handler handler) {
    if (!name || !handler || thread || node_count >= MAX_NODES) {
        LOG_WARN("HTTP: cannot add endpoint %s", name ? name : "");
        return 0;
    }
    for (int i = 0; i < node_count; i++)
        if (strcmp(nodes[i].name, name) == 0) return 0;
    snprintf(nodes[node_count].name, sizeof(nodes[node_count].name), "%s", name);
    nodes[node_count].handler = handler;
    node_count++;
    return 1;
}

const char* Http_Method(const HttpRequest* request) {
    return request ? request->method : "";
}

const char* Http_Content_Type(const HttpRequest* request) {
    return request ? request->content_type : NULL;
}

const char* Http_Body(const HttpRequest* request) {
    return request ? request->body : NULL;
}

size_t Http_Body_Length(const HttpRequest* request) {
    return request ? request->body_length : 0;
}

void Http_Wipe_Body(const HttpRequest* request) {
    if (request && request->body) explicit_bzero(request->body, request->body_length);
}

static char* url_decode(const char* s, size_t length) {
    GString* out = g_string_sized_new(length);
    for (size_t i = 0; i < length; i++) {
        if (s[i] == '+') {
            g_string_append_c(out, ' ');
        } else if (s[i] == '%' && i + 2 < length && g_ascii_isxdigit(s[i + 1]) && g_ascii_isxdigit(s[i + 2])) {
            g_string_append_c(out, (char)(g_ascii_xdigit_value(s[i + 1]) * 16 + g_ascii_xdigit_value(s[i + 2])));
            i += 2;
        } else {
            g_string_append_c(out, s[i]);
        }
    }
    char* result = strdup(out->str);
    g_string_free(out, TRUE);
    return result;
}

static char* find_param(const char* pairs, const char* name) {
    if (!pairs) return NULL;
    size_t name_length = strlen(name);
    const char* cursor = pairs;
    while (*cursor) {
        const char* end = strchr(cursor, '&');
        size_t length = end ? (size_t)(end - cursor) : strlen(cursor);
        if (length > name_length && strncmp(cursor, name, name_length) == 0 && cursor[name_length] == '=')
            return url_decode(cursor + name_length + 1, length - name_length - 1);
        if (!end) break;
        cursor = end + 1;
    }
    return NULL;
}

char* Http_Param(const HttpRequest* request, const char* name) {
    if (!request || !name) return NULL;
    if (strcmp(request->method, "POST") == 0 && request->body && request->content_type &&
        strstr(request->content_type, "application/x-www-form-urlencoded")) {
        char* value = find_param(request->body, name);
        if (value) return value;
    }
    return find_param(request->query, name);
}

/*-----------------------------------------------------
 * Responses
 *-----------------------------------------------------*/

static gboolean begin(HttpResponse* response, int status, const char* content_type) {
    if (response->responded) {
        syslog(LOG_WARNING, "HTTP: a handler responded twice");
        return FALSE;
    }
    response->responded = TRUE;
    response->status = status;
    g_string_append_printf(response->headers, "Content-Type: %s\r\n", content_type);
    return TRUE;
}

void Http_Respond_JSON(HttpResponse* response, cJSON* object) {
    char* json = object ? cJSON_PrintUnformatted(object) : NULL;
    if (!json) {
        Http_Respond_Error(response, 500, "Could not serialize the response");
        return;
    }
    if (begin(response, 200, "application/json; charset=utf-8"))
        g_string_append(response->body, json);
    free(json);
}

void Http_Respond_Text(HttpResponse* response, const char* text) {
    if (begin(response, 200, "text/plain; charset=utf-8"))
        g_string_append(response->body, text ? text : "");
}

void Http_Respond_Error(HttpResponse* response, int code, const char* message) {
    if (!message) message = "";
    if (code >= 500)
        LOG_WARN("HTTP Error %d: %s", code, message);
    else
        syslog(LOG_WARNING, "HTTP Error %d: %s", code, message);
    if (begin(response, code, "text/plain; charset=utf-8"))
        g_string_append(response->body, message);
}

void Http_Respond_File(HttpResponse* response, const char* filename, const char* content_type,
                       const void* data, size_t size) {
    if (!begin(response, 200, content_type ? content_type : "application/octet-stream")) return;
    g_string_append_printf(response->headers, "Content-Disposition: attachment; filename=\"%s\"\r\n",
                           filename ? filename : "download");
    if (data && size) g_string_append_len(response->body, data, (gssize)size);
}

static const char* reason_phrase(int status) {
    switch (status) {
    case 100: return "Continue";
    case 200: return "OK";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 413: return "Content Too Large";
    case 415: return "Unsupported Media Type";
    case 422: return "Unprocessable Content";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default:  return status < 400 ? "OK" : status < 500 ? "Client Error" : "Server Error";
    }
}

static void send_response(GOutputStream* out, HttpResponse* response) {
    if (!response->responded)
        Http_Respond_Error(response, 500, "The endpoint sent no response");
    GString* head = g_string_new(NULL);
    g_string_append_printf(head, "HTTP/1.1 %d %s\r\n", response->status, reason_phrase(response->status));
    g_string_append(head, response->headers->str);
    g_string_append_printf(head,
                           "Content-Length: %" G_GSIZE_FORMAT "\r\n"
                           "Cache-Control: no-cache\r\n"
                           "X-Content-Type-Options: nosniff\r\n"
                           "Connection: close\r\n\r\n",
                           response->body->len);
    g_output_stream_write_all(out, head->str, head->len, NULL, NULL, NULL);
    g_output_stream_write_all(out, response->body->str, response->body->len, NULL, NULL, NULL);
    g_string_free(head, TRUE);
}

/*-----------------------------------------------------
 * Reading requests
 *-----------------------------------------------------*/

typedef struct {
    GInputStream* in;
    GByteArray*   data;
    size_t        pos;
} Reader;

static gboolean fill(Reader* r) {
    guint8 chunk[8192];
    gssize n = g_input_stream_read(r->in, chunk, sizeof(chunk), NULL, NULL);
    if (n <= 0) return FALSE;
    g_byte_array_append(r->data, chunk, (guint)n);
    return TRUE;
}

static gboolean need(Reader* r, size_t count) {
    while (r->data->len - r->pos < count)
        if (!fill(r)) return FALSE;
    return TRUE;
}

/* A line without its CRLF, or NULL when the connection ends or the line
 * would run past max. */
static char* read_line(Reader* r, size_t max) {
    size_t scanned = r->pos;
    for (;;) {
        for (; scanned + 1 < r->data->len; scanned++) {
            if (r->data->data[scanned] == '\r' && r->data->data[scanned + 1] == '\n') {
                char* line = g_strndup((const char*)r->data->data + r->pos, scanned - r->pos);
                r->pos = scanned + 2;
                return line;
            }
        }
        if (r->data->len - r->pos > max || !fill(r)) return NULL;
    }
}

typedef enum { READ_OK, READ_BAD, READ_TOO_LARGE } ReadResult;

static ReadResult read_chunked(Reader* r, GByteArray* body) {
    for (;;) {
        char* line = read_line(r, 256);
        if (!line) return READ_BAD;
        char* end = NULL;
        guint64 size = g_ascii_isxdigit(line[0]) ? g_ascii_strtoull(line, &end, 16) : 0;
        gboolean valid = end && end != line && (*end == '\0' || *end == ';' || *end == ' ');
        g_free(line);
        if (!valid) return READ_BAD;
        if (size == 0) break;
        if (size > HTTP_MAX_BODY - body->len) return READ_TOO_LARGE;
        if (!need(r, (size_t)size + 2)) return READ_BAD;
        g_byte_array_append(body, r->data->data + r->pos, (guint)size);
        r->pos += (size_t)size + 2;
    }
    for (;;) { /* trailers */
        char* line = read_line(r, MAX_HEADER_SIZE);
        if (!line) return READ_BAD;
        gboolean last = line[0] == '\0';
        g_free(line);
        if (last) return READ_OK;
    }
}

static const char* header_value(const char* line, const char* name) {
    size_t length = strlen(name);
    if (g_ascii_strncasecmp(line, name, length) != 0 || line[length] != ':') return NULL;
    const char* value = line + length + 1;
    while (*value == ' ' || *value == '\t') value++;
    return value;
}

/* Fills request; on failure returns the status to answer with. */
static int read_request(Reader* r, GOutputStream* out, HttpRequest* request) {
    char* line = read_line(r, MAX_HEADER_SIZE);
    if (!line) return 400;
    char target[4096] = "";
    if (strlen(line) >= sizeof(target)) {
        g_free(line);
        return 400;
    }
    int parsed = sscanf(line, "%15s %4095s", request->method, target);
    g_free(line);
    if (parsed != 2) return 400;

    char* query = strchr(target, '?');
    if (query) {
        *query = '\0';
        request->query = g_strdup(query + 1);
    }
    request->path = g_strdup(target);

    gint64 content_length = -1;
    gboolean chunked = FALSE;
    gboolean expect_continue = FALSE;
    size_t header_bytes = 0;
    for (;;) {
        line = read_line(r, MAX_HEADER_SIZE);
        if (!line) return 400;
        header_bytes += strlen(line);
        if (line[0] == '\0') {
            g_free(line);
            break;
        }
        const char* value;
        if ((value = header_value(line, "Content-Length"))) {
            char* end = NULL;
            content_length = (gint64)g_ascii_strtoll(value, &end, 10);
            if (end == value || content_length < 0) content_length = -2;
        } else if ((value = header_value(line, "Content-Type"))) {
            g_free(request->content_type);
            request->content_type = g_strdup(value);
        } else if (header_value(line, "Origin")) {
            request->from_browser = TRUE;
        } else if ((value = header_value(line, "Transfer-Encoding"))) {
            chunked = g_ascii_strcasecmp(value, "chunked") == 0;
        } else if ((value = header_value(line, "Expect"))) {
            expect_continue = g_ascii_strcasecmp(value, "100-continue") == 0;
        }
        g_free(line);
        if (header_bytes > MAX_HEADER_SIZE) return 400;
    }
    if (content_length == -2) return 400;
    if (!chunked && content_length > HTTP_MAX_BODY) return 413;

    if (expect_continue && (chunked || content_length > 0)) {
        static const char go_on[] = "HTTP/1.1 100 Continue\r\n\r\n";
        g_output_stream_write_all(out, go_on, sizeof(go_on) - 1, NULL, NULL, NULL);
    }

    GByteArray* body = g_byte_array_new();
    ReadResult result = READ_OK;
    if (chunked) {
        result = read_chunked(r, body);
    } else if (content_length > 0) {
        if (need(r, (size_t)content_length))
            g_byte_array_append(body, r->data->data + r->pos, (guint)content_length);
        else
            result = READ_BAD;
    }
    if (result == READ_OK && body->len > 0) {
        request->body_length = body->len;
        request->body = g_malloc(body->len + 1);
        memcpy(request->body, body->data, body->len);
        request->body[body->len] = '\0';
    }
    if (body->len) explicit_bzero(body->data, body->len);
    g_byte_array_free(body, TRUE);
    return result == READ_OK ? 0 : result == READ_TOO_LARGE ? 413 : 400;
}

/* The proxy appends the request path to its target, so a request for
 * /local/<app>/rules arrives as that; plain /rules is accepted as well. */
static Http_Handler route(const char* path) {
    while (path[0] == '/' && path[1] == '/') path++;
    if (prefix[0] && g_str_has_prefix(path, prefix)) path += strlen(prefix);
    if (*path++ != '/') return NULL;
    size_t length = strcspn(path, "/");
    if (path[length] == '/' && path[length + 1] != '\0') return NULL;
    for (int i = 0; i < node_count; i++)
        if (strlen(nodes[i].name) == length && strncmp(nodes[i].name, path, length) == 0) return nodes[i].handler;
    return NULL;
}

/* A form on another website can POST here with the login of an admin's
 * browser. Browsers then send Origin, and a form can't send JSON (a script on
 * another website can't either: the camera refuses the preflight). The app's
 * pages always send JSON, and scripts and other cameras send no Origin. */
static gboolean from_other_website(const HttpRequest* request) {
    return request->from_browser && strcmp(request->method, "POST") == 0 &&
           (!request->content_type || g_ascii_strncasecmp(request->content_type, "application/json", 16) != 0);
}

static gboolean on_incoming(GSocketService* service, GSocketConnection* connection, GObject* source,
                            gpointer user_data) {
    (void)service;
    (void)source;
    (void)user_data;
    g_socket_set_timeout(g_socket_connection_get_socket(connection), READ_TIMEOUT_S);
    GOutputStream* out = g_io_stream_get_output_stream(G_IO_STREAM(connection));

    Reader reader = {g_io_stream_get_input_stream(G_IO_STREAM(connection)), g_byte_array_new(), 0};
    HttpRequest request = {0};
    HttpResponse response = {0, FALSE, g_string_new(NULL), g_string_new(NULL)};

    int error = read_request(&reader, out, &request);
    if (error == 413) {
        Http_Respond_Error(&response, 413, "Request too large");
    } else if (error) {
        Http_Respond_Error(&response, 400, "Bad request");
    } else if (from_other_website(&request)) {
        syslog(LOG_WARNING, "HTTP: refused %s, a browser request without JSON", request.path);
        Http_Respond_Error(&response, 403, "Browser requests must use application/json");
    } else {
        Http_Handler handler = route(request.path);
        if (handler) {
            handler(&response, &request);
        } else {
            syslog(LOG_INFO, "HTTP: no endpoint for %s %s", request.method, request.path);
            Http_Respond_Error(&response, 404, "Not Found");
        }
    }
    send_response(out, &response);
    g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);

    if (reader.data->len) explicit_bzero(reader.data->data, reader.data->len);
    g_byte_array_free(reader.data, TRUE);
    Http_Wipe_Body(&request);
    g_free(request.body);
    g_free(request.path);
    g_free(request.query);
    g_free(request.content_type);
    g_string_free(response.headers, TRUE);
    g_string_free(response.body, TRUE);
    return TRUE;
}

/*-----------------------------------------------------
 * Server thread
 *-----------------------------------------------------*/

static void set_state(int value) {
    g_mutex_lock(&state_lock);
    state = value;
    g_cond_broadcast(&state_cond);
    g_mutex_unlock(&state_lock);
}

/* The service is created here so that it accepts on this thread's context. */
static gpointer server_thread(gpointer data) {
    (void)data;
    g_main_context_push_thread_default(context);

    GSocketService* service = g_socket_service_new();
    GInetAddress* address = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
    GSocketAddress* socket_address = g_inet_socket_address_new(address, listen_port);
    GError* error = NULL;
    gboolean listening = g_socket_listener_add_address(G_SOCKET_LISTENER(service), socket_address,
                                                       G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL, NULL,
                                                       &error);
    g_object_unref(socket_address);
    g_object_unref(address);

    if (listening) {
        g_signal_connect(service, "incoming", G_CALLBACK(on_incoming), NULL);
        g_socket_service_start(service);
        syslog(LOG_INFO, "HTTP server listening on 127.0.0.1:%u", listen_port);
        set_state(1);
        g_main_loop_run(loop);
        g_socket_service_stop(service);
        g_socket_listener_close(G_SOCKET_LISTENER(service));
        /* The cancelled accept completes through this context; without this
         * its task and the context keep each other alive. */
        while (g_main_context_iteration(context, FALSE)) {
        }
    } else {
        /* Usually another app holds the port, which would then get our API's
         * requests, so this is worth a warning in the Event Log. */
        LOG_WARN("HTTP server cannot listen on 127.0.0.1:%u: %s", listen_port,
                 error ? error->message : "unknown error");
        g_clear_error(&error);
    }
    g_object_unref(service);
    g_main_context_pop_thread_default(context);
    set_state(-1);
    return NULL;
}

int Http_Start(const char* package, unsigned short port) {
    if (thread) return 0;
    snprintf(prefix, sizeof(prefix), "/local/%s", package ? package : "");
    listen_port = port;
    context = g_main_context_new();
    loop = g_main_loop_new(context, FALSE);
    state = 0;
    thread = g_thread_new("http", server_thread, NULL);

    g_mutex_lock(&state_lock);
    while (state == 0) g_cond_wait(&state_cond, &state_lock);
    int running = state == 1;
    g_mutex_unlock(&state_lock);
    return running;
}

void Http_Stop(void) {
    if (!thread) return;
    g_main_loop_quit(loop);

    g_mutex_lock(&state_lock);
    gint64 deadline = g_get_monotonic_time() + STOP_TIMEOUT_S * G_TIME_SPAN_SECOND;
    while (state == 1)
        if (!g_cond_wait_until(&state_cond, &state_lock, deadline)) break;
    int stopped = state != 1;
    g_mutex_unlock(&state_lock);

    /* A handler still running is abandoned; the process is exiting. */
    if (!stopped) {
        syslog(LOG_WARNING, "HTTP: a request was still running at shutdown");
        return;
    }
    g_thread_join(thread);
    thread = NULL;
    g_main_loop_unref(loop);
    g_main_context_unref(context);
    loop = NULL;
    context = NULL;
}
