/* The app's REST API: a small HTTP/1.1 server on 127.0.0.1, reached through
 * the reverseProxy entries in manifest.json, which also enforce access.
 *
 * Requests are handled one at a time on the server's own thread, so a handler
 * never runs concurrently with another handler, but does with the main loop.
 * Every handler must send exactly one response. */
#ifndef HTTP_H
#define HTTP_H

#include <stddef.h>

#include "cJSON.h"

#define HTTP_MAX_BODY (1024 * 1024)

typedef struct HttpRequest HttpRequest;
typedef struct HttpResponse HttpResponse;
typedef void (*Http_Handler)(HttpResponse* response, const HttpRequest* request);

/* Serves /local/<app>/<name>, which the manifest proxies here. Call before
 * Http_Start(). */
int  Http_Node(const char* name, Http_Handler handler);
int  Http_Start(const char* package, unsigned short port);
/* Waits a few seconds for a request in progress to finish. */
void Http_Stop(void);

const char* Http_Method(const HttpRequest* request);
/* NULL when not given. */
const char* Http_Content_Type(const HttpRequest* request);
/* NUL-terminated; NULL when there is none. */
const char* Http_Body(const HttpRequest* request);
size_t      Http_Body_Length(const HttpRequest* request);
/* Overwrites the body, e.g. once the secrets in it are stored. */
void        Http_Wipe_Body(const HttpRequest* request);
/* From a form-encoded POST body, then the query string; decoded. NULL when
 * absent, otherwise free() it. */
char*       Http_Param(const HttpRequest* request, const char* name);

void Http_Respond_JSON(HttpResponse* response, cJSON* object);
void Http_Respond_Text(HttpResponse* response, const char* text);
/* text/plain; 5xx are also logged as warnings. */
void Http_Respond_Error(HttpResponse* response, int code, const char* message);
/* As a download named filename. */
void Http_Respond_File(HttpResponse* response, const char* filename, const char* content_type,
                       const void* data, size_t size);

#endif
