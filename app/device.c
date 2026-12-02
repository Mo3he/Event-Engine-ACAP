#include "device.h"

#include <axsdk/axparameter.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysinfo.h>
#include <syslog.h>
#include <time.h>

#include "cJSON.h"
#include "vapix.h"

typedef struct {
    const char* name;
    const char* parameter;
    const char* basicdeviceinfo_key; /* VAPIX fallback, NULL for none */
    const char* fallback;
    char        value[64];
} Property;

static Property properties[] = {
    {"serial",   "root.Properties.System.SerialNumber", "SerialNumber", "000000000000", ""},
    {"model",    "root.Properties.System.ProdNbr",      "ProdNbr",      "Unknown",      ""},
    {"firmware", "root.Properties.Firmware.Version",    "Version",      "0.0.0",        ""},
    {"IPv4",     "root.Network.eth0.IPAddress",         NULL,           "",             ""},
};

static Property* find(const char* name) {
    for (size_t i = 0; name && i < G_N_ELEMENTS(properties); i++)
        if (strcmp(properties[i].name, name) == 0) return &properties[i];
    return NULL;
}

static int read_parameter(AXParameter* handle, const char* name, char* out, size_t size) {
    gchar* value = NULL;
    if (!handle || !ax_parameter_get(handle, name, &value, NULL) || !value) return 0;
    snprintf(out, size, "%s", g_strstrip(value));
    g_free(value);
    return 1;
}

/* Older firmware may not expose every parameter to apps. */
static void read_basicdeviceinfo(void) {
    char* response = Vapix_Post("basicdeviceinfo.cgi",
                                "{\"apiVersion\":\"1.0\",\"context\":\"ACAP\",\"method\":\"getAllProperties\"}");
    cJSON* json = response ? cJSON_Parse(response) : NULL;
    cJSON* list = cJSON_GetObjectItem(cJSON_GetObjectItem(json, "data"), "propertyList");
    for (size_t i = 0; i < G_N_ELEMENTS(properties); i++) {
        Property* p = &properties[i];
        const char* value = p->basicdeviceinfo_key && !p->value[0]
                                ? cJSON_GetStringValue(cJSON_GetObjectItem(list, p->basicdeviceinfo_key))
                                : NULL;
        if (value) snprintf(p->value, sizeof(p->value), "%s", value);
    }
    cJSON_Delete(json);
    free(response);
}

/* After Vapix_Init(), which the fallback needs. */
void Device_Init(const char* package) {
    AXParameter* handle = ax_parameter_new(package, NULL);
    int missing = 0;
    for (size_t i = 0; i < G_N_ELEMENTS(properties); i++) {
        Property* p = &properties[i];
        if (!read_parameter(handle, p->parameter, p->value, sizeof(p->value)) && p->basicdeviceinfo_key)
            missing = 1;
    }
    if (handle) ax_parameter_free(handle);

    if (missing) {
        syslog(LOG_INFO, "Device properties incomplete, trying basicdeviceinfo.cgi");
        read_basicdeviceinfo();
    }

    Property* ip = find("IPv4");
    if (!ip->value[0]) {
        char* response = Vapix_Get("param.cgi?action=list&group=root.Network.eth0.IPAddress");
        const char* eq = response ? strchr(response, '=') : NULL;
        if (eq) snprintf(ip->value, sizeof(ip->value), "%.*s", (int)strcspn(eq + 1, "\r\n"), eq + 1);
        free(response);
    }

    for (size_t i = 0; i < G_N_ELEMENTS(properties); i++)
        if (!properties[i].value[0])
            snprintf(properties[i].value, sizeof(properties[i].value), "%s", properties[i].fallback);
}

const char* Device_Prop(const char* name) {
    Property* p = find(name);
    return p ? p->value : NULL;
}

static struct tm local_now(void) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    return tm;
}

const char* Device_ISOTime(void) {
    static __thread char buffer[40];
    struct tm tm = local_now();
    char zone[8];
    strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%S", &tm);
    strftime(zone, sizeof(zone), "%z", &tm);
    /* %z is +HHMM; RFC 3339 wants +HH:MM. */
    if (strlen(zone) == 5)
        snprintf(buffer + strlen(buffer), sizeof(buffer) - strlen(buffer), "%.3s:%s", zone, zone + 3);
    else
        snprintf(buffer + strlen(buffer), sizeof(buffer) - strlen(buffer), "%s", zone);
    return buffer;
}

const char* Device_Date(void) {
    static __thread char buffer[16];
    struct tm tm = local_now();
    strftime(buffer, sizeof(buffer), "%Y-%m-%d", &tm);
    return buffer;
}

const char* Device_Time(void) {
    static __thread char buffer[16];
    struct tm tm = local_now();
    strftime(buffer, sizeof(buffer), "%H:%M:%S", &tm);
    return buffer;
}

int Device_Seconds_Since_Midnight(void) {
    struct tm tm = local_now();
    return tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec;
}

double Device_Uptime(void) {
    struct sysinfo info;
    return sysinfo(&info) == 0 ? (double)info.uptime : 0;
}
