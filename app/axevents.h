/* Axis event service: subscribing to device events and declaring and firing
 * this app's own events under tnsaxis:CameraApplicationPlatform/<app>/<id>.
 *
 * Received events are passed on as JSON: data and source keys with their
 * values, plus "event", the topic path joined with '/' (topic0
 * CameraApplicationPlatform becomes "acap"), e.g.
 * {"event":"tns1:Device/IO/Port","port":"1","state":true}. */
#ifndef AXEVENTS_H
#define AXEVENTS_H

#include <stddef.h>

#include "cJSON.h"

/* Called on the main loop thread; event is freed after it returns. */
typedef void (*AxEvents_Callback)(cJSON* event, unsigned int subscription, void* user_data);

/* Declares the events in settings/events.json. */
int  AxEvents_Init(const char* app_name, const char* friendly_name);
void AxEvents_Set_Callback(AxEvents_Callback callback);
/* Call when the main loop has ended, before the modules clean up. */
void AxEvents_Stopping(void);
void AxEvents_Cleanup(void);

/* declaration: {"name": "...", "topic0": {"tns1": "Device"}, "topic1": {...}, ...}
 * up to topic3. Returns the subscription id, 0 on failure. Subscribe and
 * Unsubscribe must run on the main loop thread. */
int  AxEvents_Subscribe(cJSON* declaration, void* user_data);
/* 0 unsubscribes everything. Completes asynchronously; events still arriving
 * for the subscription are dropped. */
int  AxEvents_Unsubscribe(int id);

/* event: {"id", "name", "state": bool, "show": bool,
 *         "source": [{"name","type"}], "data": [{"name","type"}]}
 * with types string, int, double and bool. Returns the declaration id or 0. */
int  AxEvents_Declare(cJSON* event);
int  AxEvents_Undeclare(const char* id);

/* A stateless event with value 1. */
int  AxEvents_Fire(const char* id);
/* A stateful event; nothing is sent when the state is unchanged. */
int  AxEvents_Fire_State(const char* id, int state);
/* Keys and values as given: bool, string or double. */
int  AxEvents_Fire_JSON(const char* id, cJSON* data);
/* values: {"field": "text"}, each converted to the field's declared type.
 * state < 0 keeps a stateful event's current state. On failure err says why. */
int  AxEvents_Fire_Values(const char* id, cJSON* values, int state, char* err, size_t err_size);
int  AxEvents_Data_Field_Count(const char* id);

#endif
