/* App settings: settings/settings.json defaults overlaid with the saved
 * localdata/settings.json, served at /settings (GET, POST to change). */
#ifndef SETTINGS_H
#define SETTINGS_H

#include "cJSON.h"

/* Called with each top-level key and its value: once for every key from
 * Settings_Init(), then for each key a POST changes (on the HTTP thread). */
typedef void (*Settings_Callback)(const char* service, cJSON* data);

/* Loads the settings and adds the /settings endpoint. Returns the settings,
 * owned by this module. */
cJSON* Settings_Init(Settings_Callback callback);
cJSON* Settings_Get(void);
/* A copy of one section (free with cJSON_Delete), safe from any thread. */
cJSON* Settings_Copy(const char* key);
int    Settings_Save(void);
/* Adds secrets to a copy of the settings for GET /settings?include_secrets=1. */
void   Settings_Set_Secrets_Hook(void (*hook)(cJSON* settings_copy));

#endif
