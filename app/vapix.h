/* Local VAPIX over loopback with the app's D-Bus service account.
 *
 * "cgi" functions take a path under /axis-cgi/ (e.g. "io/port.cgi"), the
 * "_Path" variants a full path (e.g. "/config/rest/..."). Bodies are sent as
 * application/json. Results are NUL-terminated and must be free()d; NULL on a
 * transport error or an HTTP status of 300 or more, except where noted. Safe
 * to call from any thread. */
#ifndef VAPIX_H
#define VAPIX_H

#include <stddef.h>

void  Vapix_Init(void);

char* Vapix_Get(const char* cgi);
char* Vapix_Post(const char* cgi, const char* body);
char* Vapix_Get_Path(const char* path);
char* Vapix_Post_Path(const char* path, const char* body);
char* Vapix_Put_Path(const char* path, const char* body);
/* ONVIF SOAP 1.2. Never logs. */
char* Vapix_Soap_Post(const char* path, const char* soap_body);
/* Returns the body whatever the status, which goes to *http_code. Never logs. */
char* Vapix_Post_Path_Raw(const char* path, const char* body, long* http_code);
/* Binary-safe; the length goes to *size. */
char* Vapix_Get_Binary(const char* cgi, size_t* size);
char* Vapix_Get_Binary_Path(const char* path, size_t* size);

/* HTTP status of this thread's last Get, Post, Put or Get_Binary request;
 * -1 when the device did not answer. */
long  Vapix_Last_HTTP(void);

#endif
