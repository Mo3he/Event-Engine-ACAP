#include <glib.h>
#include "settings.h"

#include <stdlib.h>
#include <string.h>

#include "files.h"
#include "http.h"

#define DEFAULTS_FILE "settings/settings.json"
#define SAVED_FILE    "localdata/settings.json"

static cJSON* settings = NULL;
static Settings_Callback on_change = NULL;
static void (*secrets_hook)(cJSON* settings_copy) = NULL;
/* Rules read settings on worker threads while the HTTP thread changes them.
 * Recursive: change callbacks may read settings back. */
static GRecMutex lock;

cJSON* Settings_Get(void) {
    return settings;
}

cJSON* Settings_Copy(const char* key) {
    g_rec_mutex_lock(&lock);
    cJSON* item = settings ? cJSON_GetObjectItem(settings, key) : NULL;
    cJSON* copy = item ? cJSON_Duplicate(item, 1) : NULL;
    g_rec_mutex_unlock(&lock);
    return copy;
}

int Settings_Save(void) {
    return Files_Write(SAVED_FILE, settings);
}

void Settings_Set_Secrets_Hook(void (*hook)(cJSON* settings_copy)) {
    secrets_hook = hook;
}

/* Saved values only replace keys the defaults have, so settings that were
 * removed from the app don't come back. */
static void apply_saved(cJSON* saved) {
    cJSON* item;
    cJSON_ArrayForEach(item, saved) {
        cJSON* current = cJSON_GetObjectItem(settings, item->string);
        if (!current) continue;
        if (cJSON_IsObject(item) && cJSON_IsObject(current)) {
            cJSON* sub;
            cJSON_ArrayForEach(sub, item)
                if (cJSON_GetObjectItem(current, sub->string))
                    cJSON_ReplaceItemInObject(current, sub->string, cJSON_Duplicate(sub, 1));
        } else {
            cJSON_ReplaceItemInObject(settings, item->string, cJSON_Duplicate(item, 1));
        }
    }
}

static int want_secrets(const HttpRequest* request) {
    char* value = Http_Param(request, "include_secrets");
    int yes = value && (strcmp(value, "1") == 0 || strcmp(value, "true") == 0);
    free(value);
    return yes;
}

static void post_settings(HttpResponse* response, const HttpRequest* request) {
    const char* type = Http_Content_Type(request);
    if (!type || strcmp(type, "application/json") != 0) {
        Http_Respond_Error(response, 415, "Unsupported Media Type - Use application/json");
        return;
    }
    if (!Http_Body(request)) {
        Http_Respond_Error(response, 400, "Missing POST data");
        return;
    }
    cJSON* changes = cJSON_Parse(Http_Body(request));
    if (!changes) {
        Http_Respond_Error(response, 400, "Invalid JSON data");
        return;
    }

    g_rec_mutex_lock(&lock);
    cJSON* change;
    cJSON_ArrayForEach(change, changes) {
        cJSON* current = cJSON_GetObjectItem(settings, change->string);
        if (!current) continue;
        if (cJSON_IsObject(current) && cJSON_IsObject(change)) {
            cJSON* sub;
            cJSON_ArrayForEach(sub, change) {
                if (cJSON_GetObjectItem(current, sub->string))
                    cJSON_ReplaceItemInObject(current, sub->string, cJSON_Duplicate(sub, 1));
                else
                    cJSON_AddItemToObject(current, sub->string, cJSON_Duplicate(sub, 1));
            }
        } else {
            cJSON_ReplaceItemInObject(settings, change->string, cJSON_Duplicate(change, 1));
            current = cJSON_GetObjectItem(settings, change->string);
        }
        if (on_change) on_change(change->string, current);
    }
    cJSON_Delete(changes);

    Settings_Save();
    g_rec_mutex_unlock(&lock);
    Http_Respond_Text(response, "Settings updated successfully");
}

static void http_settings(HttpResponse* response, const HttpRequest* request) {
    const char* method = Http_Method(request);
    if (strcmp(method, "GET") == 0) {
        if (want_secrets(request) && secrets_hook) {
            cJSON* copy = cJSON_Duplicate(settings, 1);
            secrets_hook(copy);
            Http_Respond_JSON(response, copy);
            cJSON_Delete(copy);
        } else {
            Http_Respond_JSON(response, settings);
        }
    } else if (strcmp(method, "POST") == 0) {
        post_settings(response, request);
    } else {
        Http_Respond_Error(response, 405, "Method Not Allowed - Use GET or POST");
    }
}

cJSON* Settings_Init(Settings_Callback callback) {
    on_change = callback;
    settings = Files_Read(DEFAULTS_FILE);
    if (!settings) settings = cJSON_CreateObject();
    cJSON* saved = Files_Read(SAVED_FILE);
    if (saved) {
        apply_saved(saved);
        cJSON_Delete(saved);
    }

    Http_Node("settings", http_settings);

    if (on_change) {
        cJSON* item;
        cJSON_ArrayForEach(item, settings) on_change(item->string, item);
    }
    return settings;
}
