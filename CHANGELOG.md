# Changelog

## v1.11.7 - Other websites can't change rules through your browser; the menu reduces to icons

### Security in 1.11.7

- **Security:** another website could add or fire rules and change other data
  through the browser of somebody who was logged in to the camera. Requests
  from a browser must now be JSON, which other websites can't send. Scripts and
  other cameras are not affected.
  The camera's own API can still be misused this way, which Axis
  [can't change](https://www.axis.com/files/faq/Advisory_Cross-Site_Request_Forgery.pdf):
  don't open other websites while logged in as an administrator.

### Changes in 1.11.7

- Update check: it compares versions like 1.2.3-1 and 1.2.3-2 correctly and asks
  GitHub at most once a day.
- The menu can be reduced to its icons, with the button at the left of the header.
- *Check for updates* says so when the camera does not tell which version is installed.
- Help page: no longer wider than a phone. The rule search and tag filter have names
  for screen readers, and the time under a rule is easier to read.

## v1.11.6 - Several Modbus RTU rules on one RS-485 bus; the serial server is limited to the camera

### Security in 1.11.6

- **Configure RS-485 limits the serial server to this camera.** The
  PortManager serial server (port 4001) has no login and accepted connections
  from any address, so anyone who could reach the camera could read and write
  the Modbus devices on the bus, such as a door relay. *Configure RS-485* now
  also sets its allowed address to `127.0.0.1`, so only apps on the camera
  can connect. Event Engine reads through it as before. Cameras set up with
  an earlier version keep the open server until *Configure RS-485* is run
  again.

### Fixes in 1.11.6

- **Several Modbus RTU rules on one RS-485 bus.** When two or more Modbus
  Read rules used the same Serial Gateway, every request after the first in
  each poll timed out: the next request went out within a millisecond of the
  previous reply, and the camera's serial server dropped it (seen on an AXIS
  P7304, AXIS OS 11.11, with an Inveo RFID reader). Event Engine now waits
  40 ms after each reply before it sends the next request on the same bus,
  for Serial Gateway and direct RTU connections.

### Changes in 1.11.6

- **Modbus error messages give the register range,** for example
  `registers 0-8` instead of `register 0`, so it is clear which read failed.
- **Docs:** the help page and AI rule guide say to use Serial Gateway for the
  camera's RS-485 port. The port belongs to the camera's PortManager, so an
  `rtu` connection to `/dev/ttyS1` cannot open it.

## v1.11.5 - Overlay text no longer flashes; a new rule is ready when it is saved

### Added

- **Overlay Text: dynamic text slot.** The new `dynamic_index` option (1 to 16,
  "Dynamic text slot" in the editor) creates the overlay once with the text
  `#D<n>` and then sends each update with `dynamicoverlay.cgi?action=settext`.
  Updating a text overlay with `setText` redraws it, which flashed at 1 s
  updates (seen on an AXIS P1465-LE, AXIS OS 11.11); the dynamic text method
  changes only the text. Rules without the option behave as before.

### Fixed

- **A new or changed rule is ready when the save answers.** Its triggers were
  armed a moment later on the app's main loop, so a webhook sent right after
  the save could be missed while the camera was busy (seen on an AXIS
  Q3538-LVE with a busy Object Analytics scene). Saving, importing, enabling
  and deleting rules now wait for that, up to 5 seconds.
- Removed two redundant null checks flagged by CodeQL (cpp/redundant-null-check-simple).

## v1.11.4 - Rules no longer wait for each other; rule list buttons stay in view

### Fixes in 1.11.4

- **A rule waiting on a device or server no longer holds up the others:**
  every rule's conditions and actions ran one after another on the engine's
  main loop, so a request to a camera or server that did not answer (up to
  its 10–30 s timeout) delayed every other rule, its timers and incoming
  events; a recording action on a camera whose SD card had stopped
  responding held up all rules. Each rule now runs on its own queue on a
  pool of worker threads: a rule's actions keep their order, and a rule
  waiting on a device only delays itself. Fire Now and Test Action wait for
  the result as before.
- **Template tokens for VAPIX events:** the rule editor offered
  `{{trigger.active}}` for every VAPIX event, including events without that
  field, such as I/O port events, which use `state`. It expanded to nothing, so a
  payload like `{"state":{{trigger.active}}}` became the invalid JSON
  `{"state":}`. The editor now lists the event's own fields, and offers
  `{{trigger.active}}` only for events whose fields it doesn't know.
- **Rules buttons hidden after scrolling:** since 1.11.2 the source-code footer
  sat below the full-height page, so every page scrolled a little. Scrolled
  down, the sidebar's Rules entry and the Export, Import, Templates and New
  Rule buttons slid under the header. The link now sits at the bottom of the
  Settings page, and the page only scrolls when its content needs it.
- **Rule list buttons stay in view:** the search, tag filter and Export,
  Import, Templates and New Rule buttons now stay at the top while a long rule
  list scrolls (except on phone-sized screens, where they wrap onto several
  lines).

## v1.11.3 - Time-window rules fire after a restart at night

### Fixes in 1.11.3

- **Time windows after a restart at night:** a rule whose trigger holds a
  state (e.g. CO2 below a threshold) and whose time window was closed when the
  rules were loaded (a restart, upgrade or rules restore at night) did not fire
  when the window opened. The re-fire at the window's start now also covers a
  trigger that became active before the engine had first checked the window.

## v1.11.2 - Secrets stay on the camera; no crash when stopping on AXIS OS 11.11

### Fixes in 1.11.2

- **MQTT retries after a settings change:** while the broker could not be
  reached, the wait between connection attempts doubled up to a minute, and
  saving new MQTT settings did not reset it: after the first attempt with the
  corrected address or password, each retry still waited up to a minute. New
  settings now start again at 2 seconds.

- **AOA Scenario trigger object-class filter:** a rule filtered to a class
  (Human, Car, ...) never fired, because the trigger read the class from an
  event field AOA no longer sends: AOA lists the detected classes in
  `classTypes`. A rule set to *Any* in the editor never fired either: the
  editor saves `"any"`, which was taken as a class name.

- **Crash when stopping on AXIS OS 11.11:** stopping or restarting the app
  could crash it (a "pool" thread, signal 11) on AXIS OS 11.11, which unsubscribes
  from device events on a worker thread: the workers queued at shutdown ran after
  the event service was released. The app no longer unsubscribes once it is
  stopping (its subscriptions end with it), and a worker skips the call when
  the event service is gone.

- **Secrets in the rule editor:** reading one rule (`GET /rules?id=`, which
  the rule editor uses) returned its passwords, tokens and webhook URLs. They
  are now replaced with `__REDACTED__` unless `include_secrets=1` is given, as
  exports already were. The editor shows them as empty fields marked *Saved on
  the camera*; left empty, the saved value is kept, and Test and Duplicate use
  the saved values.

### Other changes in 1.11.2

- The page footer links to the source code and the third-party licenses.
- Stopping the built-in web server no longer leaves a small allocation behind.

## v1.11.1 - Accurate action results on recorders

### Fixes in 1.11.1

- **Actions on devices without `param.cgi`:** Guard Tour, Day/Night and
  Privacy Mask reported success on devices without `param.cgi` (recorders
  such as the AXIS S3008 Mk II) without changing anything. They now report
  the failure, also when the device refuses the change or the named tour or
  mask does not exist.
- **Snapshot actions without a snapshot:** Snapshot Upload and FTP Upload
  reported success without uploading when no snapshot could be taken
  (recorders have no image of their own). They now report the failure.
  Webhooks and emails that attach a snapshot are still sent, and the rule's
  log says the snapshot was missing.
- **Camera IP:** `{{camera.ip}}` and the alert stream's `ipAddress` were
  empty on devices without `param.cgi`. The address now comes from the
  network interface with the default route.
- **Test button errors:** a rule failing in the background could make a
  manual action test (**Test**, `POST /actions`) fail with that rule's
  error. Each test now reports only its own result, and a failure is logged
  against the rule that had it.
- **cJSON 1.7.19:** the bundled JSON library is updated with upstream's
  hardening fixes.

## v1.11.0 - Own HTTP server, event and VAPIX layers

### Upgrading to 1.11.0

- The undocumented `GET /app` and `GET /status` endpoints are removed. Use
  `GET /engine` for status and `GET /settings` for the settings.

### Changes in 1.11.0

- **No more SDK wrapper:** the bundled `ACAP.c` library is replaced by the
  app's own modules for the REST API, Axis events, VAPIX, settings and files.
  The API keeps its URLs (`/local/acap_event_engine/<endpoint>`), now served
  by the app's own HTTP server behind the manifest's reverse proxies instead
  of FastCGI.
- **Larger requests:** request bodies up to 1 MB are accepted, so large rule
  imports no longer fail. Larger requests get HTTP 413.
- **Device API calls time out:** local VAPIX requests give up after 30 s, and
  one slow request no longer holds up the others. A request's HTTP status
  could be mixed up with another request's when two ran at once; fixed.
- **Safer saves:** rules, variables, settings and the Event Log are written to
  a temporary file and renamed, so a power cut during a save no longer leaves
  a corrupt file.
- **Shutdown:** the API stops before the engine does, so a request arriving
  during shutdown no longer runs against stopped modules.

## v1.10.8 - I/O Input debounce and all-mask privacy control

### Upgrading to 1.10.8

- **I/O Input** rules now react about 300 ms after the input changes instead
  of at once, because of the new debounce. Set **Debounce (ms)** to `0` on a
  rule to get the old behavior.

### Changes in 1.10.8

- **I/O Input debounce:** a switch or wire contact bounces on and off for a
  moment when it moves, and each bounce ran the rule, so a privacy mask
  flashed. The input must now be steady for **Debounce (ms)**, 300 ms by
  default, before a change counts. The port is then read back directly,
  because events can lag behind the input. A rising and a falling rule on the
  same port now always act on the same state.
- **Privacy Mask: All masks:** choose *All masks* (`"mask_id": "*"`) to switch
  every mask in one request instead of one rule action per mask.
- **Stopping during startup:** AXIS OS restarts the app right after an
  install. A stop that arrived while the app was still starting was missed,
  so the app ran on until it was killed 90 s later. It now stops as soon as
  it has started.
- **MQTT:** a settings change saved while the client was connecting no longer
  drops the new session a moment later for a second, needless reconnect.

## v1.10.7 - Faster event checks and clearer action errors

### Upgrading to 1.10.7

Two changes may affect existing rules:

- **Variable Compare** now compares numbers as numbers when both sides are
  numeric, so `10` is greater than `9`. Before, it compared them as text.
- **Wiper** actions without a wiper id now use id `0`, the wiper, as in the
  Axis documentation. Before, the default was `1`, speed dry.

### Fixes in 1.10.7

- **Device Event State:** the condition asks the camera only for the event
  it needs. On busy cameras (air quality, analytics) one check took about
  22 s and froze the app; it now takes about a second. A remote camera that
  does not answer costs one 30 s timeout per check instead of two.
- **Action errors are reported:** ACAP Control, AXIS Object Analytics and
  actions missing a required setting now show an error in the rule's log
  instead of reporting success.
- **ACAP Control:** starting an app that is already running no longer
  restarts it.
- **InfluxDB Write:** substituted values are escaped for line protocol, so
  spaces, commas and quotes no longer break the write. The version must be
  `v1` or `v2`.
- **Digest:** edits to a digest's delivery settings apply to the next
  delivery, and the **Test** button no longer crashes the app.
- **Audio Clip:** the undocumented `channel` parameter is no longer sent, and
  the Channel field is removed from the editor.
- **Day/Night:** accepts `latitude` and `longitude` as setting names.
- **API documentation:** `openapi.json` is valid OpenAPI 3.0 and now describes
  the actions and conditions it was missing.
- Removed the unused `webhook_token_required` setting.
- **Runs next to MediaMTX:** the internal alert-stream server moved from
  port 8888, MediaMTX's HLS port, to 2217. It is only reached through the
  camera's web server (`/local/acap_event_engine/alertStream`), so nothing
  changes for clients.
- **I/O Input no longer replays a bouncing input:** each port change used to
  run its rule in turn, and actions such as Privacy Mask take about 300 ms,
  so a rising rule and a falling rule kept toggling for seconds after the
  input had settled. Changes that arrive while rules are still running now
  collapse to the latest state, and a rule fires only when the state
  actually changes.

## v1.10.6 - Reliability and correctness fixes

- **AXIS OS 11.11 startup:** fixed the `undefined symbol:
  ax_event_handler_unsubscribe_and_notify` failure introduced in 1.10.3.
  Firmware without this API now uses the older unsubscribe API on a worker
  thread, keeping event handling responsive during rule and Sparkplug saves.
  The minimum supported AXIS OS version remains 11.11.
  Startup and I/O-trigger rule updates/removal verified on 11.11.238 (`aarch64`).
- **Set Device Parameter:** the value can no longer inject other parameters
  into the param.cgi request, and the value now expands `{{trigger.*}}`
  templates.
- **Hardware actions report errors:** Audio Clip, Siren and Light, Speaker
  Display, Wiper and Light Control now fail when the device answers with an
  HTTP or VAPIX error, instead of reporting success.
- **Slack, Teams and Telegram:** a message the service rejects is now reported
  as an error.
- **Recording on cameras that record continuously:** when the camera has no
  free continuous recording profile, the action falls back to a regular
  recording instead of failing, and the camera's error is shown if both fail.
- **Device Event State:** works on cameras without eventhandler.cgi (PullPoint),
  checks every instance of an event, and can be limited to one source with
  the new Source / Source Value fields (for example one virtual input port).
- **Webhook trigger:** rules with an empty token are rejected, and an empty
  token never matches.
- **Run Rule and Fire Now:** the target rule's conditions are now evaluated;
  the rule's actions are skipped when they are not met.
- **API documentation:** openapi.json and the AI rule guide now use the field
  names the app accepts (counter `name`/`value`, `ne`, `run_rule`).

## v1.10.5 - Taller rule editor

The rule editor now uses more of the screen on tall displays, making it easier
to see more of the configuration at once. The header and Save/Cancel buttons
stay visible while longer configurations scroll.

## v1.10.4 - Day/Night offsets and Modbus text padding

The Day / Night condition can shift sunrise and sunset by a number of minutes,
and now works after midnight and in polar regions. Modbus Write can pad text
with spaces for displays that show 0x00 as a character. The Rules page appears
sooner, and the rule editor no longer loses edits while its lists load.

### Upgrading to 1.10.4

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept. Two changes can make
existing rules behave differently:

- Day / Night conditions without coordinates (or with 0, 0), such as those
  created from the Night-Only Action template, now use the camera's Location
  setting instead of 0°N, 0°E.
- During polar night a Night condition now passes, and during midnight sun a
  Day condition passes. Before, neither passed.

### New in 1.10.4

- **Day / Night offsets:** shift sunrise and sunset independently, in
  minutes (up to ±720). For example, if sunrise is 06:44, a sunrise offset of
  `60` keeps the condition at Night until 07:44. The editor shows today's
  resulting times as you type coordinates or offsets.
- **Modbus text padding:** a new **Fill** option on Modbus Write chooses what
  goes in the bytes the text doesn't use: NUL (0x00, the default and the
  previous behavior), or spaces with the text left, right or centered. In the
  API it is `fill`: `nul`, `space_left`, `space_right` or `space_center`.
- **Modbus editor:** Encoding is shown only for text values. The Length hint
  explains that it counts 2-byte registers, not characters, and that a UTF-8
  character can take several bytes.

### Fixes in 1.10.4

- **Location setting ignored:** Day / Night conditions and Sunrise/Sunset
  schedule triggers without their own coordinates read the Location setting
  from the wrong place, so they used 0°N, 0°E.
- **Day / Night after midnight:** where local sunset falls after midnight
  (for example Reykjavik in June), the condition reported Night all day. It
  now stays Day until sunset, also when a sunset offset moves sunset past
  midnight.
- **Day / Night preview:** the sunrise and sunset times shown in the editor
  didn't change when you edited the coordinates; they only updated after
  saving and reopening the rule. They now update as you type.
- **Day / Night in polar regions:** during polar night the condition passed
  for neither Day nor Night, so a Night-Only rule never ran. Polar night now
  counts as Night, and midnight sun as Day.
- **Slow Rules page:** the rule list waited for every device capability
  lookup. It now appears first; editor choices such as device parameters can
  still take a few seconds to fill in.
- **Rule editor lost edits:** when a device list finished loading while the
  editor was open, unsaved changes were discarded. Adding or removing a
  trigger or condition also reset schedule days to Monday to Friday and
  cleared geofence polygons, and saving kept the reset values.
- **Rule cards:** Modbus Write and the GPS triggers showed their internal
  names instead of labels.

## v1.10.3 - No pause after saving; MQTT and Sparkplug B fixes

Saving a rule or the Sparkplug B settings no longer pauses event handling, a
corrected MQTT password takes effect at once, and Sparkplug B hosts get
correct birth and death certificates when the node's identity changes or
Sparkplug B is turned off.

### Upgrading to 1.10.3

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept. A Sparkplug B
`bdSeq` above 255 saved by an earlier version is brought back into range on
first start, so hosts see a new session as usual.

### Fixes in 1.10.3

- **Event handling stalled after saving rules or settings:** removing an event
  subscription blocked Event Engine for about 2 seconds per subscription, so
  events and actions waited after every rule save (2.5 s instead of 0.6 s on a
  P3288-LV) and after a Sparkplug B settings save (14 s with 7 event-bound
  metrics). Subscriptions are now removed in the background, and the app also
  restarts faster (9 s instead of 14 s).
- **MQTT:** after the broker refused a login, or after a lost connection, the
  client waited out its backoff (up to 60 seconds) with a plain sleep, so a
  corrected password or broker address was not used until then, and stopping
  the app could take as long. It now wakes as soon as the settings change. A
  settings change made while a connection attempt was starting could also be
  dropped; it now triggers the next attempt.
- **Sparkplug B:** `bdSeq` kept counting past 255. Sparkplug 3.0 requires 0 to
  255, wrapping to 0; a stored larger value is reduced on start.
- **Sparkplug B:** changing the group, edge node or device ID while connected
  could publish data under the new ID before its birth certificate, and a
  change made while connecting left the broker holding a death certificate for
  the old ID. Data now waits for the new birth, and a change during the
  handshake reconnects so the will matches.
- **Sparkplug B:** turning Sparkplug B off while MQTT stayed on sent no death
  certificate, so hosts kept showing the node online. It now sends NDEATH.

## v1.10.2 - Secrets left out of exports by default

Rule exports and backups used to contain every password and token in plain
text, and the SMTP password could be read back from the settings. Exports now
leave secrets out unless you choose to include them.

### Upgrading to 1.10.2

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept. On first start,
Event Engine removes a saved SMTP password from `settings.json`; the password
itself is kept and email keeps working.

### New in 1.10.2

- **Exports ask about secrets:** Export (all rules or one rule) and Export
  Settings ask whether to include passwords and tokens, with a warning that
  such a file gives access to those accounts. *Export without secrets* is the
  default.
- **Masked rule exports:** without secrets, passwords, API and bot tokens,
  webhook trigger tokens, Slack and Teams webhook URLs and the values of
  credential headers (`Authorization`, `Cookie`, `X-API-Key` and similar)
  are replaced with `__REDACTED__`. Other headers stay readable.
- **Imports handle masked files:** a `__REDACTED__` value keeps the stored
  secret when the rule already exists on the camera. Otherwise the field is
  left empty, the import message names the rules that need their secrets
  entered again, and the Event Log lists each field. A webhook trigger gets a
  new random token instead of an empty one, because an empty token would
  accept every webhook call.
- **API:** add `include_secrets=1` to `GET /rules?action=export`,
  `GET /rules?id=…&action=export`, `POST /rules?action=export` and
  `GET /settings` to include secrets. The create and import responses list
  `missing_secrets` and `regenerated_tokens` when there are any.
  `GET /rules?id=…`, used by the rule editor, is unchanged.

### Fixes in 1.10.2

- **SMTP password no longer returned:** after the SMTP settings were saved,
  the password was put back into the settings, so `GET /settings`,
  `GET /app` and settings exports returned it and it was written to
  `settings.json`. It is now only stored in its own file, as the MQTT
  password already was.

Verified on a P3288-LV (AXIS OS 12.11.77): every export path with and without
`include_secrets`, saving a masked rule over the stored one, imports with and
without a matching rule, webhook token regeneration, the Event Log warnings,
the SMTP password removal on upgrade from 1.10.1, and the export dialog for
rules, a single rule and settings.

## v1.10.1 - Modbus fixes: Test button, encodings, long requests

Follow-up to the Modbus feedback in #20. The Test button now reports what the
device actually did, strings can use other character encodings, and reads and
writes larger than one Modbus request are split automatically.

### Upgrading to 1.10.1

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept.

### New in 1.10.1

- **String encodings:** Modbus strings can be UTF-8 (the default), ASCII,
  ISO-8859-1, ISO-8859-2, Windows-1250 or Windows-1252, set per value and per
  map or block entry. Text such as `Zażółć gęślą jaźń` is converted to the
  selected encoding when written and back to UTF-8 when read. Typed-in text
  with characters the encoding lacks is rejected when the rule is saved; text
  from a template gets `?` instead. The length check counts encoded bytes.
- **Long reads and writes are split:** one request still carries at most
  125 registers on a read and 123 on a write (the Modbus frame limits). A
  register map can now span up to 2000 registers and is read in several
  requests, and a block write or a string of up to 125 registers is written in
  several FC16 requests. Values are only split when one is longer than a
  request.
- **Byte order for 16-bit values and strings:** these types have no words to
  swap, so the editor offers *AB (normal)* and *BA (byte swap)* instead of the
  four word orders, which are kept for 32- and 64-bit values.

### Fixes in 1.10.1

- **Test works on the first click.** A Modbus device that closes idle TCP
  connections made the next write fail while Test still reported OK, so only
  the second click reached the device. Event Engine now notices a closed
  connection before sending, and sends a request once more on a new
  connection if it was lost in transit. This applies to every Modbus read and
  write, not only to Test.
- **Test reports the device's answer.** Test waits for the write to finish
  and shows timeouts, refused connections and Modbus exceptions.
- **Empty values are rejected.** A Modbus Write with no value for a number or
  coil is now an error when saving and testing; it was written as 0 for
  coils. An empty string still clears a text register.
- **Scale and offset accept decimals with a comma.** The fields were number
  inputs, which some browsers left empty when given `0,1` or `-0,5`, so the
  value was silently ignored. They now accept a point or a comma, and text
  that isn't a number is reported instead of dropped.

Verified on a P3288-LV (AXIS OS 12.11.77) with a Modbus TCP test server that
closes idle connections: Test before and after an idle disconnect, an
unreachable device, empty values, NUL padding, 125-register string writes
split into 123 + 2 registers, Windows-1250 writes and reads, register maps
read in several requests, and scaling with a negative fractional offset.

## v1.10.0 - Settings redesign and feature controls

A refreshed web UI and a reorganized Settings page. The interface has a
cleaner, centered layout that sits more naturally next to the camera's own
pages, and each optional feature can now be switched on and off directly
from its section in Settings. Alert Stream can be disabled for the first time.

### Upgrading to 1.10.0

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept, and every feature
stays in the state it was in before the upgrade. Alert Stream stays enabled
unless you turn it off; this also applies when restoring an older settings
backup.

### New in 1.10.0

- **Refreshed interface:** centered page layout, clearer primary buttons,
  green on/off switches, and rounded rule chips with conditions marked in
  orange. The rule editor opens as a centered dialog whose contents scroll
  without moving the page behind it.
- **Feature switches in Settings:** MQTT, Sparkplug B, GPS, Alert Stream and
  RS-485 each have an enable switch in their section header. Turning a feature
  off keeps its configuration, so turning it back on restores the same setup.
  If MQTT or Sparkplug B has not been configured yet, the switch stays off and
  the section opens to show what is missing.
- **Collapsible sections:** collapsing a section only hides it; it does not
  turn the feature off. Email, Location, TLS profiles and Proxy show a short
  summary when collapsed, such as the mail server, coordinates or number of
  profiles.
- **Backup & Restore in the Device section:** rule and settings export/import
  now sit next to *Check for Updates*.
- **Alert Stream on/off:** when disabled, open streams are closed and new
  connections get HTTP 503. `GET /engine` reports `stream_enabled`, and the
  setting is `engine.alert_stream_enabled` (default `true`).
- **RS-485:** 4800 baud can be selected.

### Fixes in 1.10.0

- **Re-enabling an existing RS-485 gateway keeps its serial settings.**
  Turning it off and on only toggles the TCP listener; baud rate, parity, data
  bits, stop bits and port mode are left unchanged.
- **Importing settings refreshes every section** instead of only MQTT.

### API change: partial settings updates

`POST /settings` now merges the fields of a nested object such as `mqtt` or
`engine` into the saved settings, as the API documentation already described.
Previously the whole object was replaced, so a client sending only
`{"engine": {"latitude": 59.3}}` silently dropped every other `engine` field.
Fields you leave out are now kept; to clear a value, send it explicitly (for
example an empty string or `false`).

Verified on a P3288-LV (AXIS OS 12.11.77): in-place upgrade to the signed
package with rules and settings kept, Alert Stream enable/disable with open
streams, and partial settings updates. The test camera has no serial port, so
the RS-485 switch was tested in the browser against simulated camera
responses.

## v1.9.31 - GPS / NMEA input and triggers

Event Engine can now read NMEA 0183 GPS data and use it in rules and video
overlays. This release adds configurable serial and network inputs, live GPS
status, GPS triggers, and `{{gps.*}}` action variables. Rules, triggers, and
overlays were verified on AXIS OS 12.9 and 12.11 with simulated NMEA over UDP; reception
from a receiver connected to the serial port has not yet been verified.

### Upgrading to 1.9.31

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept. GPS is disabled by
default, so existing rules behave as before until it is enabled in Settings.

### New in 1.9.31

- **GPS / NMEA input:** read from the camera serial port, UDP or TCP listener,
  or a TCP client. Settings include the stale-fix timeout and serial device
  configuration.
- **GPS triggers:** react to fresh fixes, speed thresholds, circle/polygon
  geofences, and fix acquisition/loss/staleness.
- **GPS templates and status:** use coordinates, speed, heading, altitude, and
  fix details in actions such as Overlay Text; inspect reader counters and
  recent sentences in Settings or through the admin-only `/gps` endpoint.
- **Live GPS overlay templates (9.1, 9.1b):** show speed and position on video
  and clear it when the fix is lost or becomes stale.
- **NMEA parser and simulator:** support checksummed and checksum-free standard
  NMEA sentences, with parser and UDP reader tests.

## v1.9.30 - Modbus data types, maps, and error triggers

Modbus reads and writes now support typed values, register maps, block
operations, and error/recovery triggers. The rule editor preserves Modbus
settings, and the Rules, Settings and Event Log layouts have been improved.

### Upgrading to 1.9.30

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept.

### New in 1.9.30

- **Modbus typed reads and writes:** read single values or register maps using
  signed/unsigned integers, floats, strings, byte/word order, scaling and
  offset. Map entries can be edited in a table and stored in variables.
  Strings use ASCII, two bytes per register, with NUL padding on writes.
- **Modbus block writes:** write multiple registers or coils with FC16/FC15;
  adjacent values are batched into requests. FC16 can also be selected for a
  single register.
- **Modbus Error trigger:** fire when a device starts failing requests and
  when it recovers, or on every failed request, with details including the
  exception code and failure count.
- **Roomier layouts:** Rules and Settings are wider, Event Log uses the
  available width, and Settings puts common options first.

### Fixes in 1.9.30

- **Modbus settings are preserved when editing a rule.** The rule editor was
  dropping Modbus-specific fields when saving. The editor also now fits dense
  trigger, condition and action forms without horizontal overflow.
- **Modbus writes are validated before encoding.** Oversized strings and
  incompatible functions are rejected; invalid values and writes that cannot
  be queued report an action error.
- **Negative `uint16` writes remain compatible.** Values from -32768 to -1
  are written as two's complement, as in 1.9.29.

Positive fractional integer writes now round to the nearest integer instead of
truncating, so check existing rules that write fractional values. Integer
values above 2^53 may lose precision because numeric values use doubles.

Verified on a P3288-LV (AXIS OS 12.11.77) with a Modbus test server: typed and
scaled reads, register maps, block writes, error and recovery events, and editor
save/reload. The signed 1.9.30 package was installed and checked on the camera;
oversized string writes were rejected and the app remained running.

## v1.9.29 - ALPV block list alert template

A new ready-made use case from
[@ffgroup-usa](https://github.com/ffgroup-usa)
(FF Group, the makers of ALPV): when AXIS License Plate Verifier reads a
block-listed plate, a full-screen alert and the plate appear on the video,
on this camera or on the operator's overview camera, and clear when the
vehicle has gone. Thank you! Errors for remote overlays now also say what
went wrong.

### Upgrading to 1.9.29

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept. Templates are
imported from the use-case gallery; existing rules don't change.

### New in 1.9.29

- **Use case 8.5: ALPV block list alert on the video**
  ([#29](https://github.com/Mo3he/Event-Engine-ACAP/pull/29)
  by [@ffgroup-usa](https://github.com/ffgroup-usa)).
  When AXIS License Plate Verifier reads a block-listed plate, a full-screen
  alert image and the plate are shown on the video and cleared when the
  vehicle has gone. The alert can also be shown on another camera, for example
  the operator's overview camera. Two rules (8.5a, 8.5b) and the alert image
  in 1920×1080 and 3840×2160.

### Fixes in 1.9.29

- **Use case 8.4 matches the block list by `listMode`** instead of a list name
  containing "block", so it works whatever the list is called. Thanks to
  [@ffgroup-usa](https://github.com/ffgroup-usa) for pointing this out.
- **Overlay errors for remote devices say what went wrong**, for example
  *wrong username or password*, *the device doesn't support this* or *could
  not connect*, instead of always *no response from the device*.

Verified on a P3288-LV (AXIS OS 12.11): templates 8.5a and 8.5b import and,
replayed with simulated ALPV events, show the styled alert once per vehicle,
hand over to a second block-listed vehicle in place and clear only when the
vehicle shown has gone (tested with ALPV 3.1.9 by FF Group). Remote overlay
errors checked against AXIS OS 9.80, 10.12 and 13.0 devices.

## v1.9.28 - Overlay Text styling and Modbus fixes

**Overlay Text** can now set the font size, background and outline colour, so
an alert such as a block-listed plate can be large white text on red. This and
the layout fix below were contributed by
[@ffgroup-usa](https://github.com/ffgroup-usa)
(FF Group, the makers of ALPV), their first contribution to Event Engine.
Thank you! This release also makes Modbus more robust and speeds up stopping
and upgrading the app.

### Upgrading to 1.9.28

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept.

### New in 1.9.28

- **Overlay Text styling**
  ([#21](https://github.com/Mo3he/Event-Engine-ACAP/pull/21)
  by [@ffgroup-usa](https://github.com/ffgroup-usa)).
  Optional *Font size*, *Background* and *Outline* colour, for example a large
  plate number in white on red. Each is sent to the camera only when set, so
  existing rules look the same as before.
- API: `font_size`, `bg_color` and `outline_color` on `overlay_text`.

### Fixes in 1.9.28

- **Stopping, restarting or upgrading Event Engine is faster.** The app hung
  at the very end of shutdown, after everything was saved, until the camera
  killed it 15 seconds later.
- **Modbus Read with *Any change (no threshold)*** fired only on the first read.
  It now fires on the first read and then every time the value changes.
- **An unreachable Modbus device no longer slows down the rest of the
  engine.** Each failed connection held everything up for 2 seconds. With a
  short poll interval, saved or deleted rules didn't take effect and incoming
  MQTT messages weren't handled until the app restarted. Modbus reads and
  writes now run in the background, and after a failed connection Event Engine
  waits 5 seconds before trying that device again. Writes still go out in the
  order the actions ran.
- **IPv6 addresses in certificate details** (*Settings → TLS Certificates*)
  are shown in the usual short form, for example `2001:db8::1` instead of
  `2001:db8:0:0:0:0:0:1`. The certificate fingerprint and address list are
  now built without the string handling that code scanning flagged.
- **Remote device fields stay inside the action card**
  ([#22](https://github.com/Mo3he/Event-Engine-ACAP/pull/22)
  by [@ffgroup-usa](https://github.com/ffgroup-usa)).
  The *Use HTTPS* checkbox ended up outside the card; the row now wraps when
  it's narrow.

Verified on a P3288-LV (AXIS OS 12.11), with a Modbus TCP server on a Linux PC
and remote overlays on an M3066-V (AXIS OS 10.12): text styling on show and
update, Modbus changes, outages, write order and rule changes next to an
unreachable device, and a clean stop and restart.

### New contributors

- [@ffgroup-usa](https://github.com/ffgroup-usa)
  made their first contribution in
  [#21](https://github.com/Mo3he/Event-Engine-ACAP/pull/21).

## v1.9.27 - Overlay Image

The new **Overlay Image** action shows an image uploaded to the camera on the
video, for example a transparent alert frame around a block-listed car's plate,
next to an **Overlay Text** action for the plate number. It works like Overlay
Text: name it to show and clear it from different rules, give it a duration or
let *Run while active* clear it, and use it on remote devices.

### Upgrading to 1.9.27

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept.

### New in 1.9.27

- **Overlay Image.** Choose an image uploaded under **Video > Overlays** on the
  camera (or, for a remote device, enter its file name). *Show / update* shows
  or swaps the image, *Clear* removes it. Image and text overlays are named
  separately, so an alert frame and its text can share a name. As with text,
  Event Engine only changes or removes image overlays it created, removes them
  when it stops, and cleans up after a power cut.
- For a frame that covers the whole picture, make the image the size of the
  camera's full resolution and upload it with scaling to the stream resolution
  turned on; a PNG with a transparent background keeps the video visible.
- API: the `overlay_image` action (`image`, `overlay`, `operation`, `position`,
  `duration`, `while_active`).

### Fixes in 1.9.27

- **Custom overlay positions are saved.** *Custom (X,Y)* in Overlay Text was
  lost when the rule was saved, so the text appeared at the top left.

Verified on a P3288-LV (AXIS OS 12.11), with remote image overlays on an
M3098-LV (13.0): images shown, swapped, cleared, timed out and placed at custom
positions, layered under Overlay Text, other overlays (also ones showing the
same image elsewhere) left alone, and cleanup after a power cut with renumbered
overlays.

## v1.9.26 - Named overlays, and overlays that stay Event Engine's own

**Overlay Text** can now show several overlays on one channel and clear them from
any rule, and it no longer touches overlays that aren't its own. For example,
one rule can show `BLOCKED ABC123` when a block-listed plate is read and another
can remove it when the car leaves, while the camera's own date overlay and
other apps' overlays stay as they are.

### Upgrading to 1.9.26

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept, and existing Overlay
Text actions behave as before. Overlays left on screen by 1.9.25 or earlier
can't be identified as Event Engine's; remove them once under
**Settings > Overlays** (a camera restart keeps them).

### New in 1.9.26

- **Overlay name.** Give Overlay Text a name (for example `plate_alert`, up to
  63 characters): every action with the same name and channel, in any rule,
  controls the same overlay. Without a name, the action uses the channel's
  shared overlay as before.
- **Clear.** The new *Clear* operation removes a named (or the shared) overlay.
- API: `overlay` and `operation` (`set` | `clear`) on `overlay_text`.

### Fixes in 1.9.26

- **Only Event Engine's own overlays are changed or removed.** The camera
  reuses overlay numbers, so after Event Engine's overlay was removed, its next
  update or a pending duration could hit an overlay added in the camera's
  settings, by another app, or (with remote targets) on another device. Event
  Engine now checks that an overlay still shows the text it wrote before it
  changes or removes it, and otherwise creates a new one.
- **Overlays no longer stay on screen** after Event Engine stops or is
  upgraded; it removes them when it stops. After a power cut, or when a remote
  device couldn't be reached at shutdown, it removes the ones it left at the
  next start, also when the camera has renumbered them in the meantime.
- **Firing again restarts the duration** instead of the first duration
  removing the overlay early.
- **Local and remote overlays** on the same channel no longer share, and
  overwrite, one overlay.
- **Overlay errors** from the camera (for example an invalid position) are shown
  in the action test and on the rule in the Event Log, and a rejected update
  leaves the overlay on screen.

Verified on a P3288-LV (AXIS OS 12.11) with remote overlays on an M3098-LV
(13.0) and an M3066-V (10.12): named overlays side by side and across rules,
Clear, durations, *Run while active*, overlays added by others left untouched
after their number was reused, and cleanup on stop, after a camera reboot and
after a power cut (with renumbered overlays).

## v1.9.25 - Client certificates (mutual TLS)

Event Engine can now present a client certificate to servers that require one
(mutual TLS) and trust servers that use their own CA, for HTTPS requests,
snapshot uploads, InfluxDB, FTP, email, the HTTP Check condition and MQTT. For
example, a
camera can upload a snapshot every few minutes to a server that only accepts
cameras with a certificate it issued, the equivalent of
`curl --cert --key --cacert`.

### Upgrading to 1.9.25

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept.

### New in 1.9.25

- **TLS certificates.** *Settings → TLS Certificates* stores named profiles,
  each with any of: the CA of the server (used instead of the public CAs), a
  client certificate (optionally with its chain), its private key, and
  *Don't verify server certificate* (the connection stays encrypted and the
  client certificate is still sent, but the server's identity isn't checked).
  Choose a file or paste PEM text; binary `.cer`/`.der` certificates and
  combined certificate-and-key files work too. An encrypted key needs its
  passphrase; it is decrypted when saved, stored readable only by the app, and
  never shown or exported. Saving checks the files and that the key matches
  the certificate, with a clear message when it doesn't.
- **Choose a profile** under *TLS certificates* in *HTTP Request*,
  *Snapshot Upload*, *InfluxDB Write*, *FTP Upload*, the *HTTP Check*
  condition, and the MQTT broker and Email (SMTP) settings. Saving a profile
  that MQTT uses reconnects it with the new certificates.
- **Skip certificate verification everywhere it applies.** *Snapshot Upload*,
  *InfluxDB Write* and *FTP Upload* get the *Allow untrusted certificate*
  option *HTTP Request* already had, and the Email (SMTP) settings get *Skip
  certificate verification*, for servers with self-signed certificates.
- **FTPS.** *FTP Upload* has a *Use TLS (FTPS)* option that encrypts an
  `ftp://` connection (explicit FTPS); `ftps://` URLs already worked.
- **The profile list** shows each client certificate, what the server is
  checked against, when the earliest certificate expires (amber within 30
  days, red once expired), and which rules use it. A profile in use can't be
  deleted until those rules or the MQTT settings use another one.
  Certificates that expire within 30 days are also reported in the Event Log
  at startup and every 12 hours.
- **API:** `GET/POST/DELETE /certs`; `tls_profile` on the actions, the HTTP
  Check condition, `mqtt` and `smtp`; `allow_insecure` on `snapshot_upload`,
  `influxdb_write` and `ftp_upload`; `use_tls` on `ftp_upload`;
  `smtp.tls_insecure`.

### Fixes in 1.9.25

- **Snapshot Upload reports failed uploads.** A response such as 401 or 403
  was logged as sent; it now fails the action, with the status on the rule in
  the Event Log, like *HTTP Request*. Snapshot and FTP upload errors also
  appear on the rule instead of only in the system log.
- **Clearer TLS errors.** HTTP, FTP and email actions report curl's own
  message, such as
  `SSL certificate problem: unable to get local issuer certificate`, and MQTT
  names the verification error.
- **MQTT brokers addressed by IP** are verified against the IP address in the
  broker certificate's subject alternative names (or its CN when it has none),
  and the IP is no longer sent as the TLS server name.

Verified on a P3288-LV against a test CA, an HTTPS server and a Mosquitto
broker that both require a client certificate: uploads, HTTP requests,
InfluxDB writes and HTTP checks succeed with the profile and are refused
without a client certificate or without the CA; MQTT connects, carries
messages both ways, reconnects when the profile is saved and after an app
restart, and the profiles and expiry warning survive the restart.

## v1.9.24 - Axis events with values, system messages in the Event Log

The *Fire ACAP Event* action can now send values with an event, for example a
plate number and a count from an MQTT message, so a VMS or another
application receives them as a typed Axis event
([#13](https://github.com/Mo3he/Event-Engine-ACAP/issues/13)). The Event Log
now also shows Event Engine's own MQTT connection, startup and warnings, with
millisecond timestamps, and variables can be set to reset on restart
([#12](https://github.com/Mo3he/Event-Engine-ACAP/issues/12)). Also stops a
log line appearing every time the rule editor opens on devices without AXIS
Object Analytics ([#14](https://github.com/Mo3he/Event-Engine-ACAP/issues/14)).

### Upgrading to 1.9.24

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept.

### New in 1.9.24

- **Events with data fields.** When creating a custom event (*＋ New* in the
  *Fire ACAP Event* action), list its data fields as `name:type`, for example
  `plate:string, count:int`; types are `string`, `int`, `double` and `bool`.
  The action then shows one input per field, taking text or templates such as
  `{{trigger.KEY}}`, `{{trigger.payload}}` or `{{var.NAME}}`, and sends each
  value as its declared type. A value that is not a valid number or boolean
  fails the action with an error in the event log instead of sending a wrong
  value. In the API, the action takes a `data` object (field name → value).
- **System messages in the Event Log.** Besides rule entries, the Event Log
  shows Event Engine's own status: its MQTT connection (*Connected to
  broker:8883 with TLS*, and disconnects with the reason; this is Event
  Engine's client, not the device's built-in MQTT client), the version at
  startup with the variables loaded from file, and warnings and errors that
  were only in the app log before, such as TLS errors. A message repeated
  within 10 minutes is shown once, at its latest time, with a count (rejected
  API requests stay in the app log only), and at most 20 new system
  messages are added per minute, so they never crowd out rule entries (they
  are kept separately, 200 of them). Filter with *Everything*, *Rules only*
  or *System messages*. In the API: `GET /events?system=1` or `?system=only`;
  without it, `/events` returns rule entries as before.
- **Millisecond timestamps** in the Event Log and its CSV export. API
  timestamps stay epoch seconds, now with three decimals.
- **Volatile variables.** In the *Variables* tab, choose *Keep value* (the
  default, as before) or *Reset to* a value for each variable. A volatile
  variable starts at that value every time Event Engine starts. In the API:
  `"persistent": false` and `"initial"` on `POST /variables`, and
  `GET /variables?detail=1`.

### Changes in 1.9.24

- **JSON fields of an MQTT message are available as `{{trigger.KEY}}`.** For
  a payload such as `{"plate":"ABC123","count":3}`, `{{trigger.plate}}` and
  `{{trigger.count}}` now work in actions and trigger-data conditions, as the
  rule guide already described. `{{trigger.topic}}` and `{{trigger.payload}}`
  are unchanged.
- **Firing a system event that has data fields** (*Rule Fired*, *Rule Error*)
  from the action now sends its declared fields (empty unless filled in)
  instead of an undeclared `value` key.

### Fixes in 1.9.24

- **No log line each time the rule editor opens without AXIS Object
  Analytics.** The editor looks up AOA scenarios to fill a list; when AOA is
  not installed or not running, that lookup is now silent. Other device API
  errors in the log now name the path that failed, e.g.
  `/local/objectanalytics/control.cgi returned HTTP 500`.
- **Device API status codes could be mixed up between concurrent requests**,
  because the code was read from the shared connection after it was released
  to other threads.

## v1.9.23 - MQTT over TLS stays connected

Fixes MQTT over TLS, which has not worked properly since TLS support was added
in v1.8.0: the connection dropped about five seconds after connecting and
messages from the broker were never received
([#11](https://github.com/Mo3he/Event-Engine-ACAP/issues/11)). Plain MQTT
(without TLS) was not affected.

### Upgrading to 1.9.23

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept.

### Fixes in 1.9.23

- **MQTT over TLS stays connected and receives messages.** OpenSSL decrypts a
  whole TLS record at a time, so after the first byte of a packet the rest was
  already in memory, but the client waited for more data on the network
  instead, gave up after five seconds and reconnected. The subscription
  acknowledgements sent right after connecting triggered this every time, so
  *MQTT Message* triggers never fired over TLS and publishing only worked
  between reconnects.
- **The log says why the MQTT connection dropped**, for example
  `disconnected from broker.example.com: connection closed by broker`.

Verified on a P3288-LV against Mosquitto, over TLS and plain TCP: messages in
both directions (single, a burst of 20, 3.5 KB, and an oversized message
followed by a normal one), QoS 1 acknowledgements, keepalives, reconnecting
after a broker restart and an app restart, and the Sparkplug birth. The same
test fails on 1.9.22 over TLS.

## v1.9.22 - MQTT settings fix

Fixes the *Skip certificate verification* switch added in 1.9.21 not being
saved ([#11](https://github.com/Mo3he/Event-Engine-ACAP/issues/11)).

### Upgrading to 1.9.22

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept.

### Fixes in 1.9.22

- **Skip certificate verification is saved.** After upgrading to 1.9.21, a
  browser that had opened the app before could keep running the previous
  version's settings script, which does not know about the switch, so *Save
  MQTT Settings* dropped it. All of the app's scripts and styles are now
  versioned with the app version, so every upgrade loads the new ones, and CI
  checks this. If you are on 1.9.21, a hard refresh (Ctrl+Shift+R, or
  Cmd+Shift+R on a Mac) also works around it.

## v1.9.21 - MQTT self-signed certificates

> [!WARNING]
> **Known issue, fixed in v1.9.22:** after upgrading, a browser that had opened
> the app before can keep using the previous version's settings script, so
> *Save MQTT Settings* does not save *Skip certificate verification*. Install
> 1.9.22 instead, or do a hard refresh of the app page (Ctrl+Shift+R, or
> Cmd+Shift+R on a Mac) before saving.

Adds an option to connect to an MQTT broker over TLS without verifying its
certificate, for brokers with self-signed or private-CA certificates
([#11](https://github.com/Mo3he/Event-Engine-ACAP/issues/11)).

### Upgrading to 1.9.21

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept.

### New in 1.9.21

- **Skip certificate verification for the MQTT broker.** A new *Skip
  certificate verification* switch next to *Use TLS* in the MQTT settings
  (`mqtt.tls_insecure` in the API) accepts the broker's certificate without
  checking who issued it or that it matches the host name. The connection is
  still encrypted, but the broker's identity is not checked, so use it only on
  networks you trust. It is off by default and only applies with TLS on. The
  connect log line and the status badge (*TLS (unverified)*) show when it is
  in use. Verified on a P3288-LV against a broker with a self-signed
  certificate.

## v1.9.20 - I/O Flash

Adds an I/O Flash action that flashes output ports, for example a red and a
blue lamp alternating, and lets one I/O Output action set several ports at
once, so a stack light changes colour in one step.

### Upgrading to 1.9.20

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept.

### New in 1.9.20

- **I/O Flash action.** Pick output ports in order (the editor lists the
  camera's outputs by name) and flash them *one after another* (1, 3, 1, 3, …;
  colours never mix) or *all together*. On time and gap are in milliseconds,
  with a 100 ms minimum on time because each switch takes the camera about
  80 ms. Stop after a number of flashes, after a time, or only when the rule is
  disabled. Ports are always left off when it stops. Disabling, editing or
  deleting the rule stops it straight away, and so does an I/O Output action
  on one of its ports, so manual "colour" and "all off" rules take over from a
  flashing rule. Firing the rule again while it flashes restarts the count or
  time limit without breaking the rhythm. Also supports *Stop early when the
  triggering condition clears* and remote devices. Each flash runs in its own
  thread, so other rules are never held up, even when a remote device is slow
  or offline. Verified on a P5686-LE with lamps on ports 1–3.
- **I/O Output sets several ports at once.** Choose *On*, *Off* or *Leave as
  is* for each output (listed by name) in one action. All ports are set in one
  request, those turning off first. The camera switches the ports about 20 ms
  apart, so a colour change on a stack light (e.g. green to purple = ports 1
  and 3 on, 2 off) completes within about 40 ms instead of one action at a
  time. Existing single-port actions keep working.

### Changes in 1.9.20

- **I/O Output duration and *Run while active* restore the previous state.**
  The ports return to the states they had before the action, instead of being
  flipped to the opposite of what the action set (which turned "off" ports on
  afterwards). When actions overlap on a port, from the same rule or different
  rules, it returns to its state from before the first of them, so a pulse
  that is re-triggered or overlapped can no longer leave a port stuck on.
- **I/O Output reports errors.** A port that does not exist or is not
  configured as an output is now logged and shown in the rule's event log and
  the action Test result; before, the request failed silently.

## v1.9.19 - ALPV to Milestone

Sends AXIS License Plate Verifier block-list plates to Milestone XProtect as
alarms with the plate, country, vehicle details and the vehicle image (new
template 8.4), and fixes large HTTP bodies being cut off at 256 KB.

### Upgrading to 1.9.19

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept. If upgrading from
v1.9.13 or earlier fails with an install error, export your rules, uninstall the
old version and install this one; see the v1.9.15 notes below.

### New in 1.9.19

- **Trigger Data condition.** Compare a field of the event that fired the rule
  (any `{{trigger.KEY}}`) with equals, not equals, contains, does not contain,
  or a numeric comparison. A trigger's Value Condition filters on one field;
  this adds more. The value can contain variables such as `{{var.NAME}}`, so a
  rule can act once per object (e.g. one alarm per ALPV `carID`). Verified on
  a D6310 for every operator, case-insensitive contains, numbers, booleans,
  missing fields and variable comparison.
- **Attach ALPV image** on the HTTP Request action. For AXIS License Plate
  Verifier events, fetches the image ALPV saved for the car (vehicle crop, plate
  crop or frame, per ALPV's *Save full frame* setting) as
  `{{trigger.alpv_image_base64}}`. ALPV saves it a few seconds after first
  seeing the car, so the request waits up to 15 s without blocking other rules.
- **`|xml` on any variable** escapes `&` `<` `>` `"` `'` for XML bodies.

### Fixes in 1.9.19

- **Large bodies were cut off at 256 KB.** A full-resolution snapshot in base64
  is larger than that, so the HTTP body was truncated and the receiver
  rejected it. The limit is now 2 MB.
- **HTTP errors are logged.** A non-2xx response from the server is now written
  to the system log and the rule's event log; before, only network errors were.

### New use case template

- 8.4: AXIS License Plate Verifier block-list plate to a Milestone XProtect
  alarm, as a Milestone Analytics Event with the plate in the Object column,
  the country in the Tag column, vehicle details in the description, and
  ALPV's saved image (vehicle crop recommended) and plate crop as snapshots,
  one alarm per vehicle at its first block-list match. Tested end to end with
  XProtect 2026 R1 and ALPV 3.0.13 on a P3275-LV.

## v1.9.18 - Bug fixes

Fixes rules firing more than once for a single event when several rules (or a
rule and a Device Event Query) use the same event, and adds License Plate
Verifier (ALPV) use case templates. Upgrading is recommended if more than one
rule uses the same device event.

### Upgrading to 1.9.18

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept. If upgrading from
v1.9.13 or earlier fails with an install error, export your rules, uninstall the
old version and install this one; see the v1.9.15 notes below.

### Fixes in 1.9.18

- **Rules no longer fire more than once per event.** Every rule that subscribes
  to a device event gets its own copy of each event, and each copy was handled
  by all rules on that topic. With two rules on the same event, both fired
  twice; a Device Event Query on the same topic as a trigger had the same
  effect. Saving a rule could also re-fire other rules on the same topic once
  for every current state (64 times for virtual inputs). Each copy is now only
  handled by the subscription that received it. Verified on a P1467-LE
  (AXIS OS 12.11.118): two rules on one topic now fire once each per event.
- **AND "All active simultaneously" with I/O Input triggers.** The I/O trigger
  was checked for an `active` field, but port events report `state`, so the
  input counted as active as soon as it had changed once. Events from other
  ports also overwrote the stored state. The check now uses the stored state of
  the trigger's own port.
- **Device Event Query returns the event that fired the rule.** When a rule
  triggered on an event and then queried the same event, the query could
  return the previous one, because the query's copy was stored after the rule
  had already run. Query data is now refreshed before any rule fires. Verified
  with a correlation rule in both orders on a D6310.

### Use case templates

- New category 8, License Plate Verification (ALPV): push plate reads only while
  an I/O alarm is active (8.1), when a loud vehicle is detected at the same
  time (8.2), or switch ALPV's own push profile, for example UTMC, on and off
  from a digital input (8.3a/b).

## v1.9.17 - Security fix

Fixes a cross-site scripting issue in the web interface. Upgrading is
recommended, especially if you import rules from backups or templates you did
not create yourself.

### Upgrading to 1.9.17

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. Rules, settings and variables are kept. If upgrading from
v1.9.13 or earlier fails with an install error, export your rules, uninstall the
old version and install this one; see the v1.9.15 notes below.

### Fixes in 1.9.17

- **Imported rules can no longer run script in the browser.** Some values from
  rules were inserted into the web page without escaping: the rule ID in the
  rules list buttons, about 70 fields in the rule editor (ports, channels,
  durations, scenario IDs and similar), and variable names on the Variables
  tab. An imported rule keeps its own ID and these fields are not type-checked,
  so a crafted rule file could run script with the logged-in admin's rights as
  soon as the rules list was shown. All such values are now escaped, including
  values loaded from remote devices. Verified on a device with a deliberately
  crafted rule and variable: both display as plain text and nothing runs.
- **MQTT status text.** A broker host name containing `&` or `<` was shown with
  HTML entities (`&amp;`) in the Settings status line.

## v1.9.16 - Bug fixes

Fixes for six bugs, all reproduced on a real device (AXIS P3288-LV, AXIS OS 12.11)
before being fixed and verified after.

### Upgrading to 1.9.16

The `signed_*.eap` packages install normally on AXIS OS 12.10 and later, as an
in-place upgrade. If upgrading from v1.9.13 or earlier fails with an install
error, export your rules, uninstall the old version and install this one; see
the v1.9.15 notes below.

### Fixes in 1.9.16

- **I/O Input triggers work.** Rules with an I/O Input trigger could not be
  saved ("missing topic0"), including the built-in and use-case templates that
  use one, and the trigger never had an event subscription of its own. It now
  subscribes to the digital input port event (the supervised input event for the
  cut/short edges) and matches the port number correctly: rules count ports from
  1, while the device event counts from 0.
- **Remote device conditions work.** A `vapix_event_state` condition on a remote
  device always evaluated false, because the device's reply (about 27 KB on a
  camera) exceeded a 4 KB response limit. The same limit made `http_check`
  conditions fail on any response larger than 4 KB. The limit is now 1 MB.
- **Remote devices over HTTPS.** Remote actions and conditions with HTTPS
  enabled were rejected (HTTP 401) by devices that only offer Basic
  authentication over HTTPS, as AXIS OS 12 does by default. Basic is now allowed
  over HTTPS; plain HTTP still uses Digest only, so passwords are never sent in
  clear.
- **"Load" buttons honour "Use HTTPS".** The rule editor's Load buttons for a
  remote device (PTZ presets, audio clips, sirens, events, parameters and so on)
  always connected over plain HTTP, so they failed against devices in HTTPS-only
  mode. They now use HTTPS when the row has it ticked.
- **Event log order after a restart.** The event history was reloaded in
  reverse, so the API returned the oldest events first, `?limit=N` returned the
  oldest N, and once the log filled up the newest entries from before the
  restart were dropped first. The log is now reloaded in time order, which also
  repairs logs saved by earlier versions.
- **Rule edits and event delivery.** Saving, enabling, disabling or deleting a
  rule removed its event subscriptions from the web server thread while events
  could be arriving on the main thread, with no lock between them. That work now
  runs on the main thread, like adding subscriptions already did.

## v1.9.15 — Sparkplug B edge node

Event Engine can now act as a **Sparkplug B edge node**, so an industrial or
building-automation host (Ignition, Honeywell EBI, Cirrus Link and other
Tahu-compatible systems) can consume device data and send commands back. The
usual answer to a Sparkplug requirement is to place an industrial gateway between
the Axis device and the Sparkplug network; with this release the device is the
edge node itself.

### Installation

The `signed_*.eap` packages are signed with the Axis ACAP signing service and
install normally on AXIS OS 12.10 and later.

Upgrading from **v1.9.13 or earlier** (which were unsigned) can fail with
"Couldn't install: app", because the vendor id in the manifest does not match the
previously installed version. Back up your rules first (Rules → Export), then
uninstall the old app before installing this one. Upgrading from v1.9.14 onwards
is a normal in-place install.

Each package is byte-for-byte the built artifact with an armored PGP signature
appended, so you can check one against its build:

```sh
head -c $(( $(stat -f%z signed_Event_Engine_1_9_15_aarch64.eap) - 849 )) \
    signed_Event_Engine_1_9_15_aarch64.eap | shasum -a 256
```

### What is new in 1.9.15

- **Sparkplug B Edge Node** settings section: group / edge node / device /
  primary host ids, a choice of Sparkplug 3.0 or 2.2, and a central metric list.
  Metrics can be bound to a device event (published automatically on change) or
  left unbound and driven from a rule.
- **Sparkplug B Publish** action — publish declared metrics as `NDATA`/`DDATA`
  with template-aware values.
- **Sparkplug Command** trigger — fires when a host writes a metric via
  `NCMD`/`DCMD`, injecting `{{trigger.metric}}` and `{{trigger.value}}`. This is
  what lets a SCADA system command the device, not just read from it.
- `GET /sparkplug` returns the live session state and every metric's current
  value; the Settings tab renders it as a table.
- `tools/sparkplug_host.py`, a dependency-light validation host that decodes the
  protobuf itself and checks birth-before-data, `seq` continuity, `bdSeq`
  matching and alias resolution.
- **Backup brokers.** The MQTT settings take a list of alternate brokers that are
  tried in order when the primary is unreachable, so a Sparkplug node is not tied
  to the availability of a single broker.

Protobuf encoding is implemented in-tree, so no new libraries are bundled.

### Correctness details

- `bdSeq` is persisted across restarts, so a late death certificate from a
  previous session cannot be mistaken for the current one.
- The death certificate is registered as the MQTT will **and** published
  explicitly on a graceful shutdown, because a clean MQTT disconnect suppresses
  the will.
- Sequence numbers are allocated in one place under a lock, so concurrent rules
  cannot interleave them.
- Metrics collected while the broker is unreachable are buffered and replayed on
  reconnect flagged as historical. The same applies while a configured primary
  host reports itself offline. A node with no primary host, or one whose host has
  never published `STATE`, always publishes, so a misconfigured host id cannot
  silently mute a device.
- Commands are accepted only on the node's own command topics, and a command
  delivered twice because a rule subscribes to an overlapping topic filter is
  acted on once.
- Both `Node Control/Rebirth` and `Device Control/Rebirth` are honoured.

### Fixes in 1.9.15

- **MQTT could stop reconnecting permanently after a settings change.** Changing
  the broker host or port closed the worker thread's socket from another thread.
  `select()` does not reliably notice that, and once the file descriptor number
  was reused elsewhere in the process the worker kept operating on an unrelated
  socket: it never reconnected and could write MQTT bytes into another
  connection. Reconnects are now requested through a wakeup pipe so the worker
  always closes its own socket, and a deliberate reconnect no longer waits out
  the failure backoff. Changing the username, password or client ID now also
  triggers a reconnect.
- MQTT: packets larger than the 4 KB receive buffer were parsed past the end of
  that buffer and left the stream unframed. Oversized packets are now drained
  safely.
- MQTT: `MQTT_Publish` measured payloads with `strlen`, which truncated any
  payload containing a NUL byte. Binary publishing is now supported.
- **Turning MQTT off left the broker connection open.** The worker only checked
  the enabled flag before starting a connection, never while one was running, so
  a disabled client kept pinging and receiving until something else dropped the
  socket.
- MQTT: the broker configuration was read by the worker thread while the settings
  thread overwrote it, which could pair a host from one configuration with the
  credentials or TLS setting of another. All access now goes through a lock and
  each connection attempt works from a private snapshot.
- MQTT: correcting the broker address while the client was backing off could take
  up to a minute to apply. Retry waits are now interrupted by a settings change.
- MQTT: a malformed remaining-length field could make the receive loop drain
  hundreds of megabytes and lose framing. It is now rejected.
- MQTT: packet assembly ignored allocation failures and could dereference a null
  pointer under memory pressure.
- Sparkplug: a failed replay of buffered samples discarded them anyway, losing
  exactly the data the buffer exists to protect.
- **Deleting a rule left its MQTT topic subscribed.** The broker kept delivering
  on that topic for the life of the app. Subscriptions are now released when a
  rule is deleted, disabled or edited, and are reference counted so one rule
  releasing a topic cannot cut off another rule or the Sparkplug command feed.
- **Posting a rule whose body carried an existing id created a second rule with
  the same id**, leaving get, update and delete ambiguous. Importing a backup on
  top of the rules it came from duplicated every one of them. Such a request now
  updates the existing rule.
- Sparkplug: `GET /sparkplug` reported a metric binding only as the flattened
  `source_path`, which the settings endpoint does not accept, so posting that
  response back silently dropped every binding. The response now also carries the
  writable `source` object, and a metric that arrives with `source_path` but no
  `source` is reported by name in the log instead of being quietly ignored.
- Settings: repeated no-op settings callbacks no longer cycle ACAP event
  subscriptions.

## v1.9.14-Signed - Signed release

- Packages are now signed with the Axis ACAP signing service and install normally on AXIS OS 12.10 and later.
- Vendor updated to `moshe@mohome.net` with the registered vendor ID.
- Upgrading from an earlier unsigned version can fail with "Couldn't install: app" (device log: "Vendor ID in manifest does not match the vendor ID of the previous version"). Back up your config, uninstall the old version, then install this one.

## v1.9.14 — AXIS OS 13 ready

### AXIS OS 13 compatibility

- Rebuilt against the AXIS OS 13 SDK (`acap-native-sdk:12.10.0`). The manifest was migrated to schema v2 with a `compatibleOsVersions` declaration of **11.11–13**.
- A single binary still runs on older firmware. Two toolchain symbol-version traps introduced by the newer SDK are pinned so the app loads on older AXIS OS:
  - GLib 2.76's `g_string_free_and_steal` (capped via the GLib API version in the Makefile).
  - glibc 2.42's `cfsetispeed` / `cfsetospeed` (pinned to each architecture's glibc baseline).
  - Verified running on **AXIS OS 11.11** and **12.10**.
- SD-card recording was migrated off the removed `record.cgi` / `stop.cgi` to the Edge Storage **continuous-recording API**, with automatic fallback to the legacy CGIs on products that don't support continuous-recording profiles.

### New

- **Per-device HTTPS.** Actions and conditions that target a remote camera now have a **Use HTTPS** toggle (`remote_https`). Required for AXIS OS 13 cameras that are HTTPS-only; the remote device's self-signed certificate is accepted. Leave it off for remotes still served over HTTP, so mixed fleets work either way.
- **Recording stream options.** The recording action gains an advanced **Stream Options** field (`options`), e.g. `resolution=1920x1080&fps=15` or `videocodec=h265`. Takes precedence over the stream profile. When both are blank it defaults to `videocodec=h264` at native resolution (the OS 13 continuous-recording API requires an options value).

### Fixes

- **`io_state` condition** now reads the actual `io/port.cgi` response format (`portN=active`/`portN=inactive`); it previously matched `active=yes`/`active=no`, which no firmware returns, so the condition always evaluated false.
- Light Control Flash strobe cache-bust fix (carried from the in-progress 1.9.14).

### Notes

- Production installs on **AXIS OS 13 require the `.eap` to be signed** via the Axis ACAP Portal (OS 13 rejects unsigned applications).
- Both `aarch64` and `armv7hf` builds are symbol-verified; runtime testing was performed on `aarch64` (OS 11.11 and 12.10).
