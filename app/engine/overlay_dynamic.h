#ifndef OVERLAY_DYNAMIC_H
#define OVERLAY_DYNAMIC_H

#include <stddef.h>

#include "../cJSON.h"

/* Dynamic text for the overlay_text action (VAPIX Overlay API, "dynamic
 * text"). The overlay shows the modifier #D<n> and is never changed; the text
 * goes to dynamicoverlay.cgi?action=settext, which redraws only the text.
 * Updating a text overlay with setText recreates it, which flashes. */
#define OVERLAY_DYN_MAX 16

/* The rule's "dynamic_index" (a number or a numeric string) when it is 1 to
 * OVERLAY_DYN_MAX, otherwise 0 = dynamic text off. */
int Overlay_Dynamic_Index(cJSON* cfg);

/* Writes the settext request, relative to /axis-cgi/, with text
 * percent-encoded. Returns its length, or -1 if it does not fit in n bytes. */
int Overlay_Settext_Query(char* out, size_t n, int index, int camera, const char* text);

#endif
