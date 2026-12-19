#include "overlay_dynamic.h"

#include <stdio.h>
#include <stdlib.h>

int Overlay_Dynamic_Index(cJSON* cfg) {
    cJSON* d = cJSON_GetObjectItem(cfg, "dynamic_index");
    if (!cJSON_IsNumber(d) && !cJSON_IsString(d)) return 0;
    int n = (int)(cJSON_IsString(d) ? atof(d->valuestring) : d->valuedouble);
    return (n >= 1 && n <= OVERLAY_DYN_MAX) ? n : 0;
}

int Overlay_Settext_Query(char* out, size_t n, int index, int camera, const char* text) {
    int len = snprintf(out, n, "dynamicoverlay.cgi?action=settext&text_index=%d&camera=%d&text=", index, camera);
    if (len < 0 || (size_t)len >= n) return -1;
    size_t o = (size_t)len;
    for (const unsigned char* p = (const unsigned char*)text; *p; p++) {
        int plain = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
                    *p == '-' || *p == '.' || *p == '_' || *p == '~';
        if (o + (plain ? 1 : 3) >= n) return -1;
        if (plain) out[o++] = (char)*p;
        else o += (size_t)snprintf(out + o, n - o, "%%%02X", *p);
    }
    out[o] = '\0';
    return (int)o;
}
