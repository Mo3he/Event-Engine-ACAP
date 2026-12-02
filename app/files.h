/* JSON files under the app's install directory, /usr/local/packages/<app>/.
 * Paths are relative to it, e.g. "localdata/rules.json". */
#ifndef FILES_H
#define FILES_H

#include "cJSON.h"

int         Files_Init(const char* package);
/* With a trailing slash. */
const char* Files_AppPath(void);
cJSON*      Files_Read(const char* path);
/* Written to a temporary file, synced and renamed, so a crash or power cut
 * leaves either the old or the new file. */
int         Files_Write(const char* path, cJSON* object);
int         Files_Exists(const char* path);

#endif
