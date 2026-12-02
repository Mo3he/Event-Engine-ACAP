<img src="event_engine_icon_dark.svg" alt="Event Engine" width="72" align="right">

# Event Engine ACAP for Axis Cameras

[![Release](https://img.shields.io/github/v/release/Mo3he/Event-Engine-ACAP?style=flat)](https://github.com/Mo3he/Event-Engine-ACAP/releases)
[![License](https://img.shields.io/github/license/Mo3he/Event-Engine-ACAP?style=flat)](LICENSE)
[![Build](https://github.com/Mo3he/Event-Engine-ACAP/actions/workflows/build.yml/badge.svg)](https://github.com/Mo3he/Event-Engine-ACAP/actions/workflows/build.yml)
[![Super-Linter](https://github.com/Mo3he/Event-Engine-ACAP/actions/workflows/super-linter.yml/badge.svg)](https://github.com/Mo3he/Event-Engine-ACAP/actions/workflows/super-linter.yml)
[![Sponsor](https://img.shields.io/badge/Sponsor%20My%20Work-EA4AAA?style=flat&logo=github&logoColor=white)](https://github.com/sponsors/Mo3he)
[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-FFDD00?style=flat&logo=buy-me-a-coffee&logoColor=black)](https://www.buymeacoffee.com/mo3he)

A powerful If-This-Then-That style automation engine that runs directly on your
Axis camera. Build rules that react to camera events, schedules, MQTT messages,
or webhooks and respond with HTTP requests, MQTT publishes, recordings, PTZ
moves, overlays, I/O outputs, siren/light signals, and more.

**[Visit the Homepage](https://mo3he.github.io/Event-Engine-ACAP/)**

> **Disclaimer:** Independent, community-developed ACAP package. Not an official
> Axis product and not affiliated with, endorsed by, or supported by Axis
> Communications AB. Use at your own risk.

A full user manual is built into the ACAP and is also available online as the
[User Manual](https://mo3he.github.io/Event-Engine-ACAP/help.html). API
documentation is in the
[API Docs](https://petstore.swagger.io/?url=https://raw.githubusercontent.com/Mo3he/Event-Engine-ACAP/main/app/html/openapi.json),
and example scenarios are in [Use Cases](https://mo3he.github.io/Event-Engine-ACAP/use-cases.html).

If you find something that doesn't work the way it should, open an
[Issue](https://github.com/Mo3he/Event-Engine-ACAP/issues); to request a feature,
start a [Discussion](https://github.com/Mo3he/Event-Engine-ACAP/discussions).

## Table of Contents

- [Overview](#overview)
- [Compatibility](#compatibility)
- [Installation](#installation)
- [Configuration](#configuration)
- [Triggers](#triggers)
- [Conditions](#conditions)
- [Actions](#actions)
- [Cross-device automation](#cross-device-automation)
- [Rule settings](#rule-settings)
- [Dynamic variables](#dynamic-variables)
- [MQTT](#mqtt)
- [Sparkplug B](#sparkplug-b)
- [Use case templates](#use-case-templates)
- [API](#api)
- [Ports & security](#ports--security)
- [Persistence](#persistence)
- [Project structure](#project-structure)
- [Build from source](#build-from-source)
- [Roadmap](#roadmap)
- [Links](#links)
- [License](#license)

## Overview

Event Engine replaces and extends the built-in Axis event system with a flexible
**If This Then That** rule engine.

Each rule has:

- **Triggers:** what starts the rule (one or more)
- **Conditions:** optional checks that must pass before actions run (one or more)
- **Actions:** what happens when the rule fires (one or more, run in sequence)

**Trigger logic** can be set to `OR` (any trigger fires the rule), `AND` (all
triggers must fire within a configurable time window), or `AND_ACTIVE` (all
triggers must be simultaneously in their active state). Conditions can be combined
as `AND` (all must pass) or `OR` (any passes).

Rules are built in a clean web UI.

<img width="410" height="591" alt="Rule editor screenshot" src="https://github.com/user-attachments/assets/a01a9021-0cda-4d38-bd5a-27a52ec13a61">

## Compatibility

- **AXIS OS:** 11.11 through 13.
- **Architectures:** `aarch64` and `armv7hf`.

On firmware without the asynchronous event-unsubscribe API (including
11.11.238), Event Engine uses the older API on a worker thread so rule saves
do not block the main event loop.

### Tested on

Device tests of v1.10.8 (2026-12-01) on real cameras:

| Device | AXIS OS | Architecture | Result |
|---|---|---|---|
| AXIS P7304 Video Encoder | 11.11.238 | armv7hf | passed |
| AXIS P3288-LV Dome Camera | 12.11.77 | aarch64 | passed |
| AXIS D6310 Air Quality Sensor | 13.0.114 | aarch64 | passed |
| AXIS M3098-LV Dome Camera | 13.0.114 | aarch64 | passed |

## Installation

> **Signed packages:** Release `.eap` files are signed with the Axis ACAP
> signing service and install normally on AXIS OS 12.10 and later.
>
> **Upgrading from an earlier version?** The signing vendor changed, so
> installing over a previously installed unsigned build can fail with
> **"Couldn't install: app"** (device log: *"Vendor ID in manifest does not
> match the vendor ID of the previous version"*). To upgrade: back up your app
> configuration, **uninstall** the old version, then install the signed one.

Download the latest `.eap` from [Releases](https://github.com/Mo3he/Event-Engine-ACAP/releases) and install via the
camera's web interface:

1. Go to `http://<camera-ip>/#settings/apps`.
2. Click **Add app** and upload the `.eap` for your camera's architecture.
3. Start the app.

## Configuration

The web UI is accessible at
`http://<camera-ip>/local/acap_event_engine/index.html`:

- **Rules:** create, edit, duplicate, enable/disable, delete, import/export, and
  tag rules.
- **Event Log:** per-rule firing history with timestamps and result codes.
- **Variables:** view and manage named variables and counters.
- **Settings:** location (used for sunrise/sunset), SMTP configuration, MQTT
  broker configuration, GPS/NMEA input, SOCKS5 proxy, device info, and
  backup/restore.

## Triggers

| Type | Description |
|------|-------------|
| **Device Event** | Any device event (motion, thermometry, tampering, I/O, analytics, air quality, etc.) selected from a live dropdown. Supports an optional value condition: boolean match, or numeric threshold (is above / is below / equals / is between) with an optional hold duration requiring the condition to persist for N seconds before firing |
| **Schedule** | Cron expression, fixed interval, daily time with day-of-week selection, or **Sunrise/Sunset** (astronomical events: sunrise, sunset, civil dawn, civil dusk with optional offset in minutes and configurable latitude/longitude) |
| **MQTT Message** | Incoming MQTT message on a topic (wildcards `+`/`#` supported, optional payload filter) |
| **HTTP Webhook** | External POST request with a secret token (max 120 characters). Requires admin-level camera credentials. All keys in the JSON `payload` object are flattened and injected as `{{trigger.KEY}}` variables |
| **I/O Input** | Digital input port state change (rising/falling/both edges) with optional hold duration. Supervised inputs also support **cut** (open-circuit/wire cut) and **short** (short-circuit) fault states |
| **Counter Threshold** | When a named counter crosses a configured value (polled every second) |
| **Rule Chain** | Fires when another named rule executes |
| **AOA Scenario** | Fires when an Axis Object Analytics scenario generates an event. Optional object-class filter (human, car, truck, bus, bike, other vehicle, or any). Injects `{{trigger.scenario_id}}`, `{{trigger.active}}`, and `{{trigger.reason}}` |
| **Manual** | Fired via the **Fire Now** button in the UI or `POST /fire` with a rule ID. Useful for testing and one-shot actions |
| **Modbus Read** | Poll Modbus TCP or RTU/RS-485 registers and coils on an interval. Read single values or a register map into variables; supports signed/unsigned 16/32/64-bit integers, 32/64-bit floats, strings in UTF-8, ASCII, ISO-8859-1/2 or Windows-1250/1252, word order, scale and offset. Large maps are read in several requests. Fires on a threshold edge or whenever values change |
| **Modbus Error** | Fire when a Modbus device starts failing requests, or on every failed request, and again when it recovers. Can filter by device and slave ID; the trigger includes the error details |
| **Sparkplug Command** | Fires when a Sparkplug B host writes a metric to this edge node via `NCMD`/`DCMD`. Optional metric-name and exact-value filters. Injects `{{trigger.metric}}` and `{{trigger.value}}`. Lets a SCADA host command the device, not just read from it |
| **GPS Update** | Fires on each fresh NMEA GPS fix, optionally rate-limited |
| **GPS Speed** | Fires when speed crosses a configured threshold, with optional hysteresis and unit selection |
| **GPS Geofence** | Fires on entry to or exit from a circular or polygon geofence |
| **GPS Fix** | Fires when a GPS fix is acquired, lost, or becomes stale |

## Conditions

| Type | Description |
|------|-------------|
| **Time Window** | Only allow firing between two times of day on specified days. Supports wraparound (e.g. 22:00–06:00) |
| **Day / Night** | Pass only during daytime (after sunrise) or nighttime (after sunset). Uses the sunrise/sunset engine with latitude/longitude from Settings. Optional sunrise/sunset offsets in minutes (e.g. +60 to stay "night" until an hour after sunrise). The UI shows today's resulting times as you type. Optional per-condition lat/lon override |
| **I/O State** | Check the current state of an I/O port. Supports **remote device** target |
| **Counter Compare** | Compare a counter value against a threshold |
| **Variable Compare** | Compare a named variable against a value |
| **Trigger Data** | Compare a field of the event that fired the rule (any `{{trigger.KEY}}`) against a value: equals, not equals, contains, does not contain, or a numeric comparison. The value can contain variables such as `{{var.NAME}}`, so a rule can compare the event with state saved by an earlier firing (e.g. one alarm per ALPV `carID`) |
| **HTTP Check** | Make an HTTP request; pass only if the response matches an expected status, body substring, or **JSONPath value** (dot-notation path into a JSON response, e.g. `data.temperature`) |
| **AOA Occupancy** | Poll Axis Object Analytics occupancy for a scenario and pass only if the count satisfies a threshold (gt / gte / lt / lte / eq). Filters by object class or uses the total count. Supports **remote device** target; use Load to fetch available scenarios from the remote device |
| **Device Event State** | Check the current state of any device event by polling event instances. Match a topic substring and verify that a data key equals an expected value (e.g. is motion currently active?). Supports **remote device** target; use Load to fetch the full event catalog from the remote device |

## Actions

Actions are grouped by category in the rule editor. Actions that support
**while_active** automatically undo themselves when the trigger deactivates (e.g.
stop a siren when motion ends).

### Notifications

| Type | Description |
|------|-------------|
| **HTTP Request** | GET, POST, PUT, or DELETE to any URL. Optional **snapshot attachment** (fetches a JPEG and makes it available as `{{trigger.snapshot_base64}}`). Optional **Attach ALPV image**: for AXIS License Plate Verifier events, fetches the image ALPV saved for the car (vehicle crop, plate crop or frame, per ALPV's *Save full frame* setting) as `{{trigger.alpv_image_base64}}`. Optional **fallback action** executed when the request fails (non-2xx or network error): log, MQTT publish, or secondary HTTP request |
| **MQTT Publish** | Publish a message to a topic with configurable QoS (0 or 1) and retain flag |
| **Slack** | Send a message to a Slack channel via incoming webhook. Optional channel and username override |
| **Teams** | Send an Adaptive Card to Microsoft Teams via Power Automate / Workflows webhook. Optional title and theme color |
| **Telegram** | Send a message via Telegram Bot API with Markdown or HTML formatting and link preview toggle |
| **Email (SMTP)** | Send an email with template-aware subject and body. Optional **snapshot attachment**. SMTP server, credentials, and from address are configured once in the Settings tab, so each action only needs the recipient, subject, and body |
| **Snapshot Upload** | Capture a JPEG from the camera and POST or PUT it to a URL with optional Basic Auth |
| **FTP Upload** | Capture a JPEG and upload it to an FTP or SFTP server. Template-aware path (e.g. `ftp://server/{{camera.serial}}/{{date}}_{{time}}.jpg`). Directories are created automatically. Optional **fallback action** on upload failure |
| **Send Syslog** | Write a message to the system log |

### Camera

| Type | Description |
|------|-------------|
| **Recording** | Start or stop a recording. Supports `while_active` auto-stop |
| **Overlay Text** | Write text to the video stream with an optional auto-remove duration. Position via preset, custom X/Y coordinates, or keep the camera's current position. Optional font size, background and outline colour. Name an overlay to show and clear it from different rules (*Clear* operation). Only changes overlays Event Engine created. Supports `while_active` auto-clear |
| **Overlay Image** | Show an image uploaded to the camera (for example a transparent alert frame). Same naming, *Clear*, duration and `while_active` as Overlay Text |
| **PTZ Preset** | Move the camera to a named preset position |
| **Guard Tour** | Start or stop a configured PTZ guard tour. Available tours are loaded from the camera and shown in a dropdown |
| **IR Cut Filter** | Force the IR cut filter **On** (day mode), **Off** (night mode), or restore **Auto** switching |
| **Privacy Mask** | Enable or disable a named privacy mask |
| **Wiper** | Trigger the windshield wiper |
| **Light Control** | Control an Axis illuminator (white light or IR LED): turn **On**/**Off**, restore **Auto**, or **Flash** a sub-second strobe (configurable pulse duration, count, and gap) with optional intensity |

### Audio / Visual

| Type | Description |
|------|-------------|
| **Audio Clip** | Play a named media clip on the camera with configurable volume (0–100), loop count, and output channel. Set `while_active` to loop indefinitely and auto-stop when the trigger deactivates |
| **Paging Console Execute** | Execute a pre-configured action on an Axis Paging Console (e.g. Axis C6110) by action UUID. Supports **remote device** target |
| **Paging Console Button** | Update a button slot on a Paging Console page to a specified action UUID, or clear it. GET the current layout, patch the slot, PUT it back atomically. Supports **remote device** target |
| **Siren / Light** | Start or stop a named siren/LED profile on devices that support it (e.g. Axis D6310). Supports `while_active` auto-stop |
| **Speaker Display** | Show text or a scrolling message on an Axis speaker display (e.g. Axis C1710). Configurable foreground/background color, text size, scroll speed, and duration. Supports `{{variable}}` substitution and `while_active` auto-clear. Supports **remote device** target |

### I/O

| Type | Description |
|------|-------------|
| **I/O Output** | Set one or more digital output ports high or low in a single request, with an optional duration. Supports `while_active` auto-reset. Supports **remote device** target |
| **I/O Flash** | Flash one or more output ports together or one after another (e.g. red/blue alternating) with millisecond timing, for a number of flashes, a time, or until the rule is disabled. Ports are left off when it stops. Supports **remote device** target |

### Logic

| Type | Description |
|------|-------------|
| **Notification Digest** | Buffer events and send a batched summary at a configurable interval (minimum 30 seconds). Delivers via Slack, Teams, Telegram, Email, or MQTT. Each event adds one line using a template; all lines are combined into a single message on flush |
| **Delay** | Pause the action sequence for N seconds before continuing |
| **Set Variable** | Create or update a named persistent variable |
| **Increment Counter** | Add, subtract, reset, or set a named counter |
| **Run Rule** | Immediately trigger another rule by name |
| **Enable / Disable Rule** | Enable or disable another rule by ID: use it to activate seasonal rules, switch operational profiles, or suppress alerts from a central control system |

### Advanced

| Type | Description |
|------|-------------|
| **Fire ACAP Event** | Fire an ACAP event visible to the built-in event system and other Axis applications. Useful as a VMS bridge |
| **Device Event Query** | Fetch the latest data from a device event and inject it as `{{trigger.FIELD}}` variables for subsequent actions. Supports querying a **remote Axis device** (via IP/credentials) or the local passive subscription cache |
| **Set Device Parameter** | Update any camera parameter via `param.cgi`. Tab out of the parameter field to look up the current value, allowed values, type, and range directly from the camera. **Expert users only: incorrect values can disrupt camera operation** |
| **ACAP Control** | Start, stop, or restart another installed ACAP application |

### Data

| Type | Description |
|------|-------------|
| **InfluxDB Write** | Write a data point to InfluxDB v1 or v2 using line protocol. Template-aware measurement, tags, and fields. v1 authenticates with username/password, v2 with API token |

### Modbus

| Type | Description |
|------|-------------|
| **Modbus Write** | Write typed values or blocks over Modbus TCP or RTU/RS-485. Supports FC05/FC15 coil writes and FC06/FC16 register writes, including adjacent-register batching (split at the 123-register limit), data types, word order, scaling and strings in several encodings, padded with NUL or with spaces (text left, right or centered) |

### Industrial

| Type | Description |
|------|-------------|
| **Sparkplug B Publish** | Publish declared metrics as a Sparkplug B `NDATA` (or `DDATA`). Metrics are entered one `MetricName=value` per line and values are template-aware. Names must already be declared in **Settings → Sparkplug B** so they appear in the birth certificate. See [Sparkplug B](#sparkplug-b) |

### Analytics

| Type | Description |
|------|-------------|
| **AOA Get Counts** | Fetch accumulated crossline counts from an Axis Object Analytics scenario and inject them as template variables: `{{aoa_total}}`, `{{aoa_human}}`, `{{aoa_car}}`, `{{aoa_truck}}`, `{{aoa_bus}}`, `{{aoa_bike}}`, `{{aoa_otherVehicle}}`, `{{aoa_timestamp}}`. Optional **Reset after fetch** to zero the counters after reading |

## Cross-device automation

Conditions and actions marked **remote device** can target any reachable Axis
device on the network instead of the local camera. Supply an IP/hostname,
username, and password in the condition or action block. This enables rules that
detect on one device, verify state on a second, and act on a third, with no server or
middleware required.

**Conditions:** I/O State, AOA Occupancy (Load button fetches scenarios from
remote), Device Event State (Load button fetches event catalog from remote).

**Actions:** Recording, Overlay Text, Overlay Image, PTZ Preset, Guard Tour, IR Cut Filter,
Privacy Mask, Wiper, Light Control, Audio Clip, Siren / Light, Speaker Display,
I/O Output, I/O Flash, Paging Console Execute, Paging Console Button, Device Event Query, Set
Device Parameter, ACAP Control.

## Rule settings

Each rule has two optional execution controls:

- **Cooldown:** minimum seconds between firings. Prevents alert floods when a
  trigger fires repeatedly.
- **Max Executions:** limit how many times the rule can fire, with a configurable
  period: per minute, per hour, per day, or lifetime total.

### Arm / disarm pattern

Use the **Variable Compare** condition with a variable named `system.armed` (value
`"true"` or `"false"`) to make rules only fire when the system is armed. Example
rules shipped in the templates:

1. **Arm System via MQTT:** subscribe to `cameras/<serial>/arm`, set
   `system.armed = "true"`.
2. **Disarm System via MQTT:** same topic, set `system.armed = "false"`.
3. **Motion Alert When Armed:** motion trigger with a Variable Compare condition
   on `system.armed = "true"`.

## Dynamic variables

Action fields (URL, body, MQTT payload, overlay text, syslog message, etc.)
support `{{variable}}` substitution. Use the **Insert variable** button in the
rule editor to pick from available values.

| Variable | Value |
|----------|-------|
| `{{timestamp}}` | RFC 3339 timestamp in device local time (e.g. `2026-04-30T13:00:00+02:00`) |
| `{{date}}` | YYYY-MM-DD |
| `{{time}}` | HH:MM:SS |
| `{{camera.serial}}` | Camera serial number |
| `{{camera.name}}` | Camera model name |
| `{{camera.ip}}` | Camera IP address |
| `{{trigger_json}}` | Full trigger event data as a compact JSON string |
| `{{trigger.KEY}}` | Individual field from the trigger event (e.g. `{{trigger.CO2}}`) |
| `{{trigger.KEY\|N}}` | Numeric value rounded to N decimal places (e.g. `{{trigger.Temperature\|2}}` -> `20.35`) |
| `{{trigger.KEY\|xml}}` | Value with `&` `<` `>` `"` `'` escaped for XML bodies (works on any variable) |
| `{{var.NAME}}` | Value of a named variable |
| `{{counter.NAME}}` | Value of a named counter |
| `{{trigger.snapshot_base64}}` | Base64-encoded JPEG snapshot (only when **Attach snapshot** is enabled on the HTTP Request action) |
| `{{trigger.alpv_image_base64}}` | Base64-encoded JPEG that ALPV saved for the car (only when **Attach ALPV image** is enabled on the HTTP Request action) |
| `{{gps.latitude}}`, `{{gps.longitude}}` | Latest coordinates from a fresh GPS fix |
| `{{gps.speed_kmh}}`, `{{gps.speed_mph}}`, `{{gps.speed_knots}}`, `{{gps.speed_mps}}` | Latest speed in the requested units |
| `{{gps.heading}}`, `{{gps.heading_cardinal}}`, `{{gps.altitude_m}}` | Heading, compass direction, and altitude |
| `{{gps.satellites}}`, `{{gps.fix_quality}}`, `{{gps.fix}}`, `{{gps.utc}}`, `{{gps.date}}` | Fix metadata and UTC date/time |
| `{{gps.age}}` | Seconds since the latest valid fix (`--` if none has been received) |

GPS values other than age resolve to `--` unless GPS is enabled and a fresh fix
is available. Configure the NMEA input in **Settings → GPS**; the reader
supports the camera serial port, UDP and TCP listeners, and a TCP client.

The rule editor shows which `{{trigger.*}}` keys are available for the selected
trigger type.

**Example: MQTT payload with sensor data:**

```text
Camera {{camera.serial}} at {{timestamp}}: {{trigger_json}}
```

## MQTT

The built-in MQTT client supports MQTT 3.1.1 with the following features:

- QoS 0 and QoS 1 publish and subscribe
- Wildcard topic subscriptions (`+` and `#`)
- Automatic reconnect with exponential backoff
- Keepalive with PINGREQ/PINGRESP
- **TLS/SSL encryption** for secure broker connections, with an option to skip
  certificate verification for brokers with self-signed certificates
- **SOCKS5 proxy** support for broker connections behind a proxy
- Thread-safe publish (mutex protected)
- Password stored separately from the API response and never exposed via GET

Configure broker, port, credentials, client ID, and TLS/proxy settings in the
**MQTT** tab.

## Sparkplug B

Event Engine can act as a **Sparkplug B edge node**, turning the device into its
own IIoT gateway. A Sparkplug host (Ignition, Honeywell EBI, Cirrus Link, any
Tahu-compatible SCADA system) can then consume device data and send commands back
without an industrial gateway sitting in between.

Sparkplug rides on the broker configured in the **MQTT** section, so enable MQTT
first. Payloads are protobuf-encoded; no additional libraries are bundled.

### What is implemented

- `NBIRTH` / `NDATA` / `NDEATH` at node level, and `DBIRTH` / `DDATA` when a
  device id is set
- `NCMD` / `DCMD` inbound, including `Node Control/Rebirth`
- The full session state machine: `bdSeq` (persisted across restarts so a late
  `NDEATH` cannot kill a new session), a 0-255 `seq` reset on every birth, and a
  hard guarantee that no `NDATA` is emitted before its birth certificate
- `NDEATH` registered as the MQTT Will **and** published explicitly on a graceful
  shutdown, since a clean MQTT DISCONNECT suppresses the will
- Optional primary host `STATE` tracking, which triggers a rebirth when the host
  comes back online
- Selectable **Sparkplug 3.0** or **Sparkplug B 2.2** (only the host `STATE`
  topic and payload differ)
- Metrics collected while the broker is unreachable are buffered in memory and
  replayed on reconnect with `is_historical` set

### Edge node configuration

Settings → **Sparkplug B Edge Node**:

| Field | Description |
|-------|-------------|
| **Group ID** | Required. Sparkplug group namespace, e.g. `Building1` |
| **Edge Node ID** | Defaults to the device serial number so two devices never collide |
| **Device ID** | Optional. Set it to expose the metrics as a child device (`DBIRTH`/`DDATA`) instead of at node level |
| **Primary Host ID** | Optional. Rebirth when this host announces itself online, and stop publishing data while it reports itself offline |
| **Specification** | `3.0` or `2.2` |

Ids must not contain `/`, `+` or `#`.

When a Primary Host ID is set, the node follows that host's `STATE` topic. While
the host is offline there is nobody to receive telemetry, so data is buffered
instead of published and replayed as historical once the host returns. A node
with no Primary Host ID always publishes, and so does a node whose host has never
published a `STATE` message, so a misconfigured host id cannot silently mute a
device.

### Metrics

Every metric is declared centrally so the birth certificate is stable and aliases
are consistent for the life of a session. Each metric has a name, a datatype, and
one of two sources:

- **Bound to a device event:** published automatically whenever the value
  changes (report by exception). Pick the event and the field to read.
- **Unbound:** driven by a **Sparkplug B Publish** rule action, which lets you
  attach conditions, schedules, templates and any other engine feature.

Changing the metric list or the node identity forces a new birth certificate.
`bdSeq` and `Node Control/Rebirth` are reserved and added automatically.

Topics follow the standard namespace:

```text
spBv1.0/{group_id}/NBIRTH|NDATA|NDEATH|NCMD/{edge_node_id}
spBv1.0/{group_id}/DBIRTH|DDATA|DDEATH|DCMD/{edge_node_id}/{device_id}
```

Live session state and current metric values are available at
`GET /local/acap_event_engine/sparkplug` and are shown in the Settings tab.

### Testing without a SCADA system

[`tools/sparkplug_host.py`](tools/sparkplug_host.py) is a minimal validation host.
It decodes the protobuf itself (only `paho-mqtt` is required) and checks the parts
of the spec that are easy to get wrong: birth before data, `seq` continuity,
`bdSeq` matching between `NBIRTH` and `NDEATH`, and alias resolution.

```bash
pip install paho-mqtt

# Watch an edge node and validate its traffic
./tools/sparkplug_host.py --broker 192.168.1.10 --group Building1

# Request a rebirth
./tools/sparkplug_host.py --broker 192.168.1.10 --group Building1 \
    --node B8A44F000000 --rebirth

# Write a metric back to the device (fires a Sparkplug Command trigger)
./tools/sparkplug_host.py --broker 192.168.1.10 --group Building1 \
    --node B8A44F000000 --write "Speaker/Play=true" --write-type Boolean
```

### Delivery guarantees

Sparkplug uses QoS 1 for birth and death certificates. Unacknowledged QoS 1
publishes are resent with the DUP flag until the broker acknowledges them or the
retry budget is exhausted, and the number still in flight is reported as
`qos1_inflight` in the status endpoint.

Sessions are always clean, as Sparkplug requires, so anything still
unacknowledged when a connection drops is discarded rather than replayed. The
reconnect publishes a fresh birth certificate, which resynchronises the host.

If a command arrives more than once because a rule subscribes to a topic filter
that also matches the node's own command topic, only the first copy is acted on.

### Redundant brokers

Settings → **MQTT** → **Backup Brokers** takes one `host` or `host:port` per
line, up to seven. They are tried in order whenever the broker above them cannot
be reached, one second apart, and the usual backoff only grows after a full sweep
of the list. A settings change always restarts from the primary. The broker in
use is reported as `active_host` in the MQTT status.

Each broker is a separate MQTT session, so the node republishes its birth
certificate after every switch. Brokers must not be clustered behind a shared
session store unless that store replicates the will message, otherwise a
failover can leave a stale `NDEATH` undelivered.

## Use case templates

The [`use-cases/`](use-cases/) directory contains 57 ready-to-import JSON rule
templates across 8 categories:

1. **Notifications & Data:** sensor data to Power BI, InfluxDB, MQTT/Home
   Assistant; multi-platform motion alerts; daily activity digests
2. **Camera Control:** sunrise/sunset day/night mode switching; privacy mask
   scheduling; PTZ track-and-resume; motion-triggered audio; scheduled wiper
3. **Security & Access:** perimeter intrusion response; business-hours access
   control with after-hours alerts; occupancy warnings
4. **Signage & Displays:** queue/ticket display; air quality monitoring on
   speaker displays; webhook-driven signage
5. **System Integration:** arm/disarm via MQTT; daily counter reset; MQTT
   heartbeat; maintenance mode; enable/disable rules via MQTT
6. **Cross-Device:** multi-device I/O with conditions, speaker display, and
   paging console orchestration
7. **Advanced Patterns:** counter-driven escalation; tailgate detection;
   night-only recording; snapshot FTP with fallback; ACAP watchdog; VMS event
   bridge; security audit logger; network-gated alerts; dual-zone AND_ACTIVE logic
8. **License Plate Verification (ALPV):** push plate reads only while an I/O
   alarm is active, or when a loud vehicle is detected at the same time; switch
   ALPV's own push (e.g. UTMC) on and off from an input; block-list plates to
   Milestone XProtect alarms

Import a template: open the web UI -> Rules tab -> Import, or POST the JSON to
`/local/acap_event_engine/rules?action=import`. See
[`use-cases/USE_CASES.md`](use-cases/USE_CASES.md) for full descriptions and setup
instructions.

## API

All endpoints are under `/local/acap_event_engine/` and require Digest Auth
(admin credentials).

| Method | Path | Description |
|--------|------|-------------|
| GET / POST / DELETE | `/rules` | Rule CRUD: POST without `id` creates, POST with `?id=` updates, `?action=export` exports all, `?action=import` bulk imports. Exports replace secrets with `__REDACTED__` unless `&include_secrets=1` is given |
| POST | `/fire` | Fire a rule manually (`{"id":"UUID"}`) or via webhook token (`{"token":"...", "payload":{...}}`) |
| GET | `/triggers` | Available trigger types and their schemas |
| GET / POST | `/actions` | Available action types (GET) or test a single action (POST) |
| GET / POST / DELETE | `/variables` | Named variables and counters |
| GET / DELETE | `/events` | Event log (most recent rule firings). Optional `?limit=N&rule=UUID` filter |
| GET | `/engine` | Engine status, uptime, rule counts, events today, MQTT status, device info |
| GET | `/aoa` | List configured Axis Object Analytics scenarios (id, name, type) |
| GET / POST / DELETE | `/acapevents` | User-defined ACAP events (system events: RuleFired, RuleError, EngineReady) |
| GET / POST | `/settings` | Engine, MQTT, SMTP, and UI configuration |
| POST | `/remote-caps` | Proxy capability queries to remote Axis devices (ptz, audio, siren, privacy, guardtour, acap, param, aoa, vapix_events, paging) |
| GET | `/alertStream` | Real-time multipart/mixed event stream, see [Alert stream](#alert-stream) |

Full spec: `app/html/openapi.json`. Interactive docs:
`http://<camera-ip>/local/acap_event_engine/swagger.html`. AI automation guide:
[`AI_RULE_GUIDE.md`](AI_RULE_GUIDE.md), a complete reference for programmatically
creating and uploading rules via the API.

### Alert stream

A long-lived HTTP endpoint that pushes rule-fire events in real-time as
`multipart/mixed` JSON chunks, no polling required. Digest Auth is handled by the
camera's Apache proxy.

```bash
curl --digest -u admin:pass -N \
  "http://<camera-ip>/local/acap_event_engine/alertStream"
```

The first chunk arrives immediately on connect (`{"connected":true}`). Each
subsequent chunk fires when a rule executes and includes:

| Field | Description |
|-------|-------------|
| `ipAddress` | Camera IP |
| `macAddress` | Camera serial number |
| `dateTime` | ISO 8601 UTC timestamp |
| `eventType` | Always `RuleFired` |
| `eventDescription` | Rule name |
| `rule_id` / `rule_name` | Rule identity |
| `trigger_data` | Raw trigger event fields (vary by trigger type) |

Up to 8 clients can be connected simultaneously. The stream URL is shown in the
Settings tab of the web UI.

### Webhook example

Trigger a rule from any external system:

```bash
curl -u admin:pass -X POST \
  "http://<camera-ip>/local/acap_event_engine/fire" \
  -H "Content-Type: application/json" \
  -d '{"token": "my-secret-token", "payload": {"source": "doorbell"}}'
```

## Ports & security

Event Engine does not open its own network ports. Its web UI and API are served
through the camera's own web server and are **reverse-proxied through the camera's
authentication** (Digest Auth, admin credentials). The internal alert-stream
server binds to `localhost:2217` only. The optional MQTT client is outbound and
supports TLS and a SOCKS5 proxy. HTTP Webhook triggers require a secret token plus
admin-level camera credentials.

## Persistence

Rules and settings are stored in `localdata/` on the camera and survive in-place
application updates. To preserve data across a full uninstall/reinstall, use the
**Export** buttons in the Settings tab to download your rules and settings as JSON
files before uninstalling. Each export asks whether to include passwords and
tokens; without them, they have to be entered again after importing.

## Project structure

```text
app/
├── main.c                  # HTTP endpoints, initialization, event dispatch
├── http.c                  # REST API server (127.0.0.1:2218, behind the manifest's reverse proxies)
├── axevents.c              # Axis event subscriptions, declarations and firing
├── vapix.c                 # Local VAPIX client (D-Bus service account)
├── settings.c              # Settings defaults, saved values and the /settings endpoint
├── files.c / device.c      # App data files, device identity and local time
├── cJSON.c / cJSON.h       # Bundled JSON library
├── manifest.json           # ACAP package manifest (schema v2)
├── Makefile
├── engine/
│   ├── rule_engine.c       # Rule store, trigger dispatch, cooldown, rate limiting
│   ├── triggers.c          # All trigger types: subscribe, match, threshold, hold duration
│   ├── conditions.c        # Condition evaluation (lightweight + heavy split)
│   ├── actions.c           # All action types + {{variable}} template engine
│   ├── scheduler.c         # Cron, interval, daily-time, and astronomical scheduler
│   ├── mqtt_client.c       # MQTT 3.1.1 client over POSIX sockets (TLS + SOCKS5)
│   ├── variables.c         # Named variables and counters (persistent)
│   ├── event_log.c         # In-memory ring-buffer event log (500 entries)
│   └── alert_stream.c      # Real-time multipart HTTP event stream (TCP on localhost:2217)
├── html/
│   ├── index.html          # Web UI shell
│   ├── api.js              # API client layer
│   ├── app.js              # Main UI logic and event dispatcher
│   ├── device-capabilities.js # Camera capability detection (PTZ, audio, AOA, etc.)
│   ├── ui-settings.js      # Settings tab and device integration
│   ├── rule-editor.js      # Full rule editor
│   ├── style.css           # Light and dark theme
│   ├── swagger.html        # Swagger UI
│   └── openapi.json        # OpenAPI 3.0 spec
└── settings/
    ├── settings.json       # Default settings
    ├── events.json         # Declared VAPIX events (RuleFired, RuleError, EngineReady)
    └── default_rules.json  # Example rules loaded on first run
use-cases/
├── USE_CASES.md            # Detailed use-case descriptions
└── templates/              # 57 ready-to-import JSON rule templates
```

## Build from source

```bash
./build.sh            # builds both aarch64 and armv7hf
./build.sh aarch64    # build only aarch64
./build.sh armv7hf    # build only armv7hf
```

Requires Docker or Podman. The build pulls `axisecp/acap-native-sdk:12.10.0`
automatically and produces `.eap` files.

## Roadmap

### AXIS OS 13 compatibility: verified (v1.9.14+)

AXIS OS 13 introduces several breaking changes. Event
Engine is built and validated against them, and has been verified running on
AXIS OS 13.0.0 (aarch64) hardware (full details in the
[migration notes](OS13_MIGRATION.md)):

- **Rebuilt against the OS 13 SDK** (`acap-native-sdk:12.10.0`) for the 64-bit
  `time_t` ABI break. Two toolchain symbol-version traps were pinned so the single
  binary still runs on older firmware: GLib 2.76's `g_string_free_and_steal` and
  glibc 2.42's `cfsetispeed`/`cfsetospeed`. Verified running on AXIS OS 11.11,
  12.10, and 13.0 (aarch64).
- **Recording migrated off `record/record.cgi` + `record/stop.cgi`** (removed in
  OS 13) to the Edge Storage continuous-recording API, with an automatic fallback
  to the legacy CGIs on products that don't support continuous-recording profiles.
- **Manifest updated to schema v2** with a `compatibleOsVersions` declaration of
  `11.11`-`13`.
- **Remaining for production OS 13 use:** the `.eap` must be signed via the Axis
  ACAP Portal (OS 13 rejects unsigned apps).

### Remote camera HTTPS support, added in v1.9.14

Cameras factory-reset on AXIS OS 13 default to HTTPS-only. The cross-device remote
host feature now has a per-target **Use HTTPS** toggle. When enabled, Event Engine
reaches the remote device over HTTPS and accepts its self-signed certificate.
Leave it off for remote cameras still served over HTTP, so mixed fleets work
either way.

## Links

- [Homepage](https://mo3he.github.io/Event-Engine-ACAP/)
- [User manual](https://mo3he.github.io/Event-Engine-ACAP/help.html)
- [Use cases](https://mo3he.github.io/Event-Engine-ACAP/use-cases.html)
- [Axis Communications](https://www.axis.com/)

## License

The packaging and app code in this repository is licensed under BSD 3-Clause (see
[LICENSE](LICENSE)). The bundled cJSON library (MIT) is listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
