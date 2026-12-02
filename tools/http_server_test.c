/* Tests for app/http.c: routing with and without the /local/<app> prefix,
 * parameters from the query and form bodies, Content-Length and chunked
 * bodies, Expect: 100-continue, the body limit, file downloads and handlers
 * that never respond. Talks to the server over a real socket. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <glib.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../app/http.h"

#define PORT 22180

static int failures;

void EventLog_Syslog(int priority, const char* source, const char* fmt, ...) {
    (void)priority;
    (void)source;
    (void)fmt;
}

static void check(int ok, const char* what) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", what);
        failures++;
    }
}

/* Echoes what the handler saw. */
static void echo(HttpResponse* response, const HttpRequest* request) {
    char* name = Http_Param(request, "name");
    char* id = Http_Param(request, "id");
    cJSON* out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "method", Http_Method(request));
    cJSON_AddStringToObject(out, "name", name ? name : "(none)");
    cJSON_AddStringToObject(out, "id", id ? id : "(none)");
    cJSON_AddStringToObject(out, "type", Http_Content_Type(request) ? Http_Content_Type(request) : "(none)");
    cJSON_AddStringToObject(out, "body", Http_Body(request) ? Http_Body(request) : "(none)");
    cJSON_AddNumberToObject(out, "length", (double)Http_Body_Length(request));
    Http_Respond_JSON(response, out);
    cJSON_Delete(out);
    free(name);
    free(id);
}

static void download(HttpResponse* response, const HttpRequest* request) {
    (void)request;
    static const char data[] = "{\"a\":1}\0binary";
    Http_Respond_File(response, "rules.json", "application/json", data, sizeof(data) - 1);
}

static void fail(HttpResponse* response, const HttpRequest* request) {
    (void)request;
    Http_Respond_Error(response, 409, "Already exists");
}

static void silent(HttpResponse* response, const HttpRequest* request) {
    (void)response;
    (void)request;
}

/* Sends request (with an optional pause before body) and returns the whole
 * response. */
static char* exchange(const char* head, const char* body, int wait_for_continue) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        close(fd);
        return g_strdup("");
    }
    if (write(fd, head, strlen(head)) < 0) {}
    GString* reply = g_string_new(NULL);
    char buffer[4096];
    if (wait_for_continue) {
        ssize_t n = read(fd, buffer, sizeof(buffer));
        if (n > 0) g_string_append_len(reply, buffer, n);
    }
    if (body && write(fd, body, strlen(body)) < 0) {}
    ssize_t n;
    while ((n = read(fd, buffer, sizeof(buffer))) > 0) g_string_append_len(reply, buffer, n);
    close(fd);
    return g_string_free(reply, FALSE);
}

static const char* body_of(const char* reply) {
    const char* end = strstr(reply, "\r\n\r\n");
    while (end && g_str_has_prefix(reply, "HTTP/1.1 100")) { /* skip interim response */
        reply = end + 4;
        end = strstr(reply, "\r\n\r\n");
    }
    return end ? end + 4 : "";
}

static void expect(const char* what, const char* reply, const char* status, const char* needle) {
    int before = failures;
    char label[256];
    snprintf(label, sizeof(label), "%s: status %s", what, status);
    const char* last = reply;
    while (g_str_has_prefix(last, "HTTP/1.1 100") && strstr(last, "\r\n\r\n")) last = strstr(last, "\r\n\r\n") + 4;
    check(g_str_has_prefix(last, status), label);
    if (needle) {
        snprintf(label, sizeof(label), "%s: contains %s", what, needle);
        check(strstr(body_of(reply), needle) != NULL || strstr(reply, needle) != NULL, label);
    }
    if (failures > before) fprintf(stderr, "  reply was: %.300s\n", reply);
}

int main(void) {
    Http_Node("echo", echo);
    Http_Node("download", download);
    Http_Node("fail", fail);
    Http_Node("silent", silent);
    check(!Http_Node("echo", echo), "duplicate node refused");
    if (!Http_Start("test_app", PORT)) {
        fprintf(stderr, "server did not start\n");
        return 1;
    }
    check(!Http_Node("late", echo), "node after start refused");

    char* r;
    r = exchange("GET /echo?id=a%2Fb&name=x+y HTTP/1.1\r\nHost: x\r\n\r\n", NULL, 0);
    expect("query", r, "HTTP/1.1 200", "\"id\":\"a/b\"");
    check(strstr(r, "\"name\":\"x y\"") != NULL, "query: + decodes to a space");
    check(strstr(r, "Content-Type: application/json") != NULL, "query: JSON content type");
    g_free(r);

    r = exchange("GET /local/test_app/echo?xid=1&id=2 HTTP/1.1\r\n\r\n", NULL, 0);
    expect("prefixed path", r, "HTTP/1.1 200", "\"id\":\"2\"");
    g_free(r);

    r = exchange("GET //local/test_app/echo HTTP/1.1\r\n\r\n", NULL, 0);
    expect("doubled slash", r, "HTTP/1.1 200", NULL);
    g_free(r);

    r = exchange("GET /echo/ HTTP/1.1\r\n\r\n", NULL, 0);
    expect("trailing slash", r, "HTTP/1.1 200", NULL);
    g_free(r);

    r = exchange("GET /echo/more HTTP/1.1\r\n\r\n", NULL, 0);
    expect("sub path", r, "HTTP/1.1 404", NULL);
    g_free(r);

    r = exchange("GET /nothing HTTP/1.1\r\n\r\n", NULL, 0);
    expect("unknown node", r, "HTTP/1.1 404", "Not Found");
    g_free(r);

    r = exchange("POST /echo?id=q HTTP/1.1\r\nContent-Type: application/x-www-form-urlencoded\r\n"
                 "Content-Length: 14\r\n\r\nid=form&name=n", NULL, 0);
    expect("form body", r, "HTTP/1.1 200", "\"id\":\"form\"");
    check(strstr(r, "\"name\":\"n\"") != NULL, "form body: second field");
    g_free(r);

    r = exchange("POST /echo HTTP/1.1\r\nContent-Type: application/json\r\nContent-Length: 11\r\n\r\n",
                 "{\"a\":\"b c\"}", 0);
    expect("JSON body", r, "HTTP/1.1 200", "\"length\":11");
    check(strstr(r, "\"type\":\"application/json\"") != NULL, "JSON body: content type");
    g_free(r);

    r = exchange("POST /echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n",
                 "5\r\nhello\r\n6;ext=1\r\n world\r\n0\r\n\r\n", 0);
    expect("chunked body", r, "HTTP/1.1 200", "\"body\":\"hello world\"");
    g_free(r);

    r = exchange("POST /echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n",
                 "1\r\nA\r\nFFFFFFFFFFFFFFFF\r\nB\r\n0\r\n\r\n", 0);
    expect("huge chunk size", r, "HTTP/1.1 413", NULL);
    g_free(r);

    r = exchange("POST /echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n", "1\r\nA\r\n-1\r\nB\r\n0\r\n\r\n", 0);
    expect("negative chunk size", r, "HTTP/1.1 400", NULL);
    g_free(r);

    r = exchange("POST /echo HTTP/1.1\r\nExpect: 100-continue\r\nContent-Length: 4\r\n\r\n", "data", 1);
    check(g_str_has_prefix(r, "HTTP/1.1 100 Continue\r\n\r\n"), "Expect: 100 Continue sent first");
    expect("Expect body", r, "HTTP/1.1 200", "\"body\":\"data\"");
    g_free(r);

    char head[128];
    snprintf(head, sizeof(head), "POST /echo HTTP/1.1\r\nContent-Length: %d\r\n\r\n", HTTP_MAX_BODY + 1);
    r = exchange(head, NULL, 0);
    expect("too large", r, "HTTP/1.1 413", "Request too large");
    g_free(r);

    r = exchange("DELETE /echo?id=7 HTTP/1.1\r\n\r\n", NULL, 0);
    expect("no body", r, "HTTP/1.1 200", "\"body\":\"(none)\"");
    g_free(r);

    r = exchange("GET /download HTTP/1.1\r\n\r\n", NULL, 0);
    expect("download", r, "HTTP/1.1 200", "Content-Disposition: attachment; filename=\"rules.json\"");
    check(strstr(r, "Content-Length: 14\r\n") != NULL, "download: binary-safe length");
    g_free(r);

    r = exchange("GET /fail HTTP/1.1\r\n\r\n", NULL, 0);
    expect("error", r, "HTTP/1.1 409", "Already exists");
    g_free(r);

    r = exchange("GET /silent HTTP/1.1\r\n\r\n", NULL, 0);
    expect("no response", r, "HTTP/1.1 500", NULL);
    g_free(r);

    r = exchange("garbage\r\n\r\n", NULL, 0);
    expect("bad request line", r, "HTTP/1.1 400", NULL);
    g_free(r);

    Http_Stop();
    if (failures) {
        fprintf(stderr, "%d HTTP server test(s) failed\n", failures);
        return 1;
    }
    puts("all HTTP server tests passed");
    return 0;
}
