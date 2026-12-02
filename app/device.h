/* Device identity, read once at startup, and local time helpers. */
#ifndef DEVICE_H
#define DEVICE_H

void        Device_Init(const char* package);
/* "serial", "model", "firmware" or "IPv4"; NULL for anything else. */
const char* Device_Prop(const char* name);

/* Each returns a buffer owned by the calling thread, valid until its next
 * call to the same function. */
const char* Device_ISOTime(void); /* RFC 3339 local time, e.g. 2026-01-31T13:45:00+01:00 */
const char* Device_Date(void);    /* YYYY-MM-DD */
const char* Device_Time(void);    /* HH:MM:SS */

int         Device_Seconds_Since_Midnight(void);
double      Device_Uptime(void);

#endif
