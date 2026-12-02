#include "files.h"

#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include "engine/event_log.h"

#define LOG_WARN(fmt, args...) EventLog_Syslog(LOG_WARNING, "acap", fmt, ## args)

static char app_path[256] = "";

int Files_Init(const char* package) {
    if (!package || !package[0]) return 0;
    snprintf(app_path, sizeof(app_path), "/usr/local/packages/%s/", package);
    return 1;
}

const char* Files_AppPath(void) {
    return app_path;
}

static gchar* full_path(const char* path) {
    return path ? g_strconcat(app_path, path, NULL) : NULL;
}

cJSON* Files_Read(const char* path) {
    gchar* full = full_path(path);
    if (!full) return NULL;
    gchar* text = NULL;
    gsize length = 0;
    gboolean read = g_file_get_contents(full, &text, &length, NULL);
    g_free(full);
    if (!read) return NULL;

    cJSON* object = NULL;
    if (length < 2)
        LOG_WARN("%s is empty", path);
    else if (!(object = cJSON_Parse(text)))
        LOG_WARN("%s is not valid JSON", path);
    g_free(text);
    return object;
}

int Files_Write(const char* path, cJSON* object) {
    if (!path || !object) return 0;
    char* text = cJSON_Print(object);
    if (!text) {
        LOG_WARN("Could not serialize %s", path);
        return 0;
    }

    gchar* full = full_path(path);
    gchar* tmp = g_strconcat(full, ".tmp", NULL);
    int ok = 0;
    FILE* file = fopen(tmp, "w");
    if (file) {
        /* Synced before the rename, or a power cut can leave the new name
         * pointing at data that never reached flash. */
        ok = fputs(text, file) >= 0 && fflush(file) == 0 && fdatasync(fileno(file)) == 0;
        ok = (fclose(file) == 0) && ok;
        ok = ok && rename(tmp, full) == 0;
        if (!ok) unlink(tmp);
    }
    if (!ok) LOG_WARN("Could not save %s", path);

    free(text);
    g_free(tmp);
    g_free(full);
    return ok;
}

int Files_Exists(const char* path) {
    gchar* full = full_path(path);
    int exists = full && access(full, F_OK) == 0;
    g_free(full);
    return exists;
}
