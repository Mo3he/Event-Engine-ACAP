'use strict';

/* ===================================================
 * State
 * =================================================== */
let allRules = [];
let editingRule = null;       // null = new, object = editing
let pollTimer = null;
let triggerRows = [];
let conditionRows = [];
let actionRows = [];
let vapixEventCatalog = null; /* null = not yet fetched */
let ptzPresets = null;        /* null=loading, []=no PTZ, [{channel,presets:[name,...]},...] */
let audioClips = null;        /* null=loading, []=none,   [{id,name},...] */
let overlayImages = null;     /* null=loading, []=none,   ['/etc/overlays/x.ovl',...] */
let sirenProfiles = null;     /* null=loading, []=none or not supported, [{name,label},...] */
let acapApps = null;          /* null=loading, []=none,   [{package,niceName},...] */
let privacyMasks = null;      /* null=loading, []=none,   [{name},...] */
let deviceParams = null;      /* null=loading, []=none,   ['root.X.Y.Z',...] */
let guardTours = null;        /* null=loading, []=none,   [{id,name},...] */
let aoaScenarios = null;      /* null=loading, []=none or not available, [{id,name,type},...] */
let ioOutputs = null;         /* null=loading, []=none, [{port,name},...] (1-based output ports) */
let acapEvents = null;        /* null=loading, []=none, [{id,name,state,system},...] */
let tlsProfiles = null;       /* null=loading, []=none, [{name,ca,cert,key,insecure,expires,used_by},...] */
let pagingActions = null;     /* null=loading, []=none or not a paging device, [{id,label},...] */
let pagingPages   = null;     /* null=loading, []=none, [{id,name},...] */
let knownVarNames = [];       /* variable names loaded at startup for hint display */
let knownCounterNames = [];   /* counter names loaded at startup for hint display */
let engineLat = 0;            /* engine settings latitude — used as default for astronomical triggers */
let engineLon = 0;            /* engine settings longitude */
let bulkSelected = new Set(); /* selected rule IDs for bulk actions */
let lastLoadedEvents = [];    /* cached for CSV export */
let liveTailTimer = null;     /* live tail interval ID */
let ruleErrorMap = {};        /* rule_id → true if recent event had error */

function showFatalUiError(message) {
  const subtitle = document.getElementById('header-subtitle');
  if (subtitle) subtitle.textContent = 'UI error';

  let box = document.getElementById('ui-fatal-error');
  if (!box) {
    box = document.createElement('div');
    box.id = 'ui-fatal-error';
    box.style.cssText =
      'position:fixed;left:12px;right:12px;top:64px;z-index:1200;' +
      'background:#fff1f1;border:1px solid #d34a4a;color:#7a1818;' +
      'padding:10px 12px;border-radius:6px;font:12px/1.4 sans-serif;white-space:pre-wrap';
    document.body.appendChild(box);
  }
  box.textContent = `UI failed to initialize:\n${message}`;
}

window.addEventListener('error', e => {
  const msg = e && (e.message || (e.error && e.error.message)) || 'Unknown script error';
  showFatalUiError(msg);
});

window.addEventListener('unhandledrejection', e => {
  const reason = e && e.reason;
  const msg = (reason && (reason.message || String(reason))) || 'Unhandled promise rejection';
  showFatalUiError(msg);
});

/* Backward compatibility: if an old cached index.html loads only app.js,
 * recreate the API object locally so the UI does not stall on "Loading...". */
if (typeof API === 'undefined') {
  const BASE = '/local/acap_event_engine';
  const _apiFetch = (url, opts) => fetch(url, opts).then(r => {
    if (!r.ok) throw new Error(`HTTP ${r.status}`);
    return r;
  });
  window.API = {
    get:  path => _apiFetch(`${BASE}/${path}`).then(r => r.json()),
    post: (path, body) => _apiFetch(`${BASE}/${path}`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body)
    }),
    put: (path, body) => _apiFetch(`${BASE}/${path}`, {
      method: 'PUT',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body)
    }),
    delete: path => _apiFetch(`${BASE}/${path}`, { method: 'DELETE' }),

    getRules:      ()      => API.get('rules'),
    getRule:       id      => API.get(`rules?id=${encodeURIComponent(id)}`),
    exportRules:   secrets => API.get('rules?action=export' + (secrets ? '&include_secrets=1' : '')),
    importRules:   rules   => API.post('rules?action=import', rules).then(r => r.json()),
    addRule:       rule    => API.post('rules', rule),
    updateRule:    (id, r) => API.post(`rules?id=${encodeURIComponent(id)}`, r),
    deleteRule:    id      => API.delete(`rules?id=${encodeURIComponent(id)}`),
    setEnabled:    (id, v) => API.post(`rules?id=${encodeURIComponent(id)}`, { enabled: v }),
    fireRule:      id      => API.post('fire', { id }),
    testAction:    (type, config, from) => API.post('actions', { type, config, ...(from || {}) }),

    getEvents:     (limit, rule, system) => API.get(`events?limit=${limit || 100}${rule ? '&rule=' + encodeURIComponent(rule) : ''}${system ? '&system=' + system : ''}`),
    clearEvents:   ()      => API.delete('events'),
    getStatus:     ()      => API.get('engine'),
    getVariables:  ()      => API.get('variables'),
    getVariablesDetail: () => API.get('variables?detail=1'),
    setVariableOptions: (name, opts) => API.post('variables', { name, ...opts }),
    setVariable:   (name, value, is_counter) => API.post('variables', { name, value, is_counter: !!is_counter }),
    deleteVariable: name   => API.delete(`variables?name=${encodeURIComponent(name)}`),

    getAcapEvents:   ()   => API.get('acapevents'),
    addAcapEvent:    ev   => API.post('acapevents', ev).then(r => r.json()),
    deleteAcapEvent: id   => API.delete(`acapevents?id=${encodeURIComponent(id)}`),

    getCerts:        ()   => API.get('certs'),
    saveCert:        p    => API.post('certs', p).then(r => r.json()),
    deleteCert:      name => API.delete(`certs?name=${encodeURIComponent(name)}`),
  };
}

/* ===================================================
 * Toast
 * =================================================== */
function toast(msg, type = 'info') {
  const el = document.createElement('div');
  el.className = `toast ${type}`;
  if (type === 'error') {
    /* Errors stay until dismissed */
    el.innerHTML = `<span>${escHtml(msg)}</span><button onclick="this.parentElement.remove()" style="background:none;border:none;color:inherit;cursor:pointer;margin-left:10px;font-size:15px;opacity:.8;line-height:1;">&times;</button>`;
  } else {
    el.textContent = msg;
    setTimeout(() => el.remove(), 5000);
  }
  document.getElementById('toast-container').appendChild(el);
}

/* ===================================================
 * Tabs
 * =================================================== */
document.querySelectorAll('.tab-btn[data-tab]').forEach(btn => {
  btn.addEventListener('click', () => {
    document.querySelectorAll('.tab-btn').forEach(b => b.classList.remove('active'));
    document.querySelectorAll('.tab-content').forEach(c => c.classList.remove('active'));
    btn.classList.add('active');
    document.getElementById('tab-' + btn.dataset.tab).classList.add('active');
    if (btn.dataset.tab === 'log')       loadEvents();
    if (btn.dataset.tab === 'variables') loadVariables();
    if (btn.dataset.tab === 'settings')  { loadStatus(); loadAllSettings(); }
    if (btn.dataset.tab !== 'log') {
      toggleLiveTail(false);
      const cb = document.getElementById('log-live-tail');
      if (cb) cb.checked = false;
    }
  });
});

/* ===================================================
 * Utils
 * =================================================== */
function fmtTime(ts) {
  if (!ts) return '—';
  const d = new Date(ts * 1000);
  return d.toLocaleTimeString([], { hour12: false }) + ' ' +
         d.toLocaleDateString([], { month: 'short', day: 'numeric' });
}

const RULE_TYPE_LABELS = {
  trigger: {
    vapix_event: 'Device Event', schedule: 'Schedule', mqtt_message: 'MQTT',
    http_webhook: 'Webhook', io_input: 'I/O Input', counter_threshold: 'Counter',
    rule_fired: 'Rule Fired', aoa_scenario: 'AOA Scenario', manual: 'Manual',
    modbus_read: 'Modbus Read', modbus_error: 'Modbus Error', sparkplug_command: 'Sparkplug Cmd',
    gps_update: 'GPS Update', gps_speed: 'GPS Speed', gps_geofence: 'GPS Geofence', gps_fix: 'GPS Fix'
  },
  condition: {
    time_window: 'Time Window', io_state: 'I/O State', counter: 'Counter',
    variable_compare: 'Variable', http_check: 'HTTP Check', aoa_occupancy: 'AOA Occupancy',
    day_night: 'Day/Night', vapix_event_state: 'Device Event State', trigger_data: 'Trigger Data'
  },
  action: {
    http_request: 'HTTP', mqtt_publish: 'MQTT', recording: 'Recording',
    sparkplug_publish: 'Sparkplug',
    overlay_text: 'Overlay', overlay_image: 'Image', ptz_preset: 'PTZ', io_output: 'I/O Output', io_flash: 'I/O Flash',
    audio_clip: 'Audio', siren_light: 'Siren/Light', vapix_query: 'Event Query',
    set_variable: 'Set Variable', increment_counter: 'Counter', run_rule: 'Run Rule',
    delay: 'Delay', fire_vapix_event: 'ACAP Event', send_syslog: 'Syslog',
    aoa_get_counts: 'AOA Counts', slack_webhook: 'Slack', teams_webhook: 'Teams',
    influxdb_write: 'InfluxDB', telegram: 'Telegram', email: 'Email',
    ftp_upload: 'FTP Upload', digest: 'Digest', snapshot_upload: 'Snapshot',
    guard_tour: 'Guard Tour', ir_cut_filter: 'IR Cut', light_control: 'Light',
    privacy_mask: 'Privacy Mask', wiper: 'Wiper', set_device_param: 'Device Param',
    acap_control: 'ACAP Control', modbus_write: 'Modbus Write',
    speaker_display: 'Speaker Display',
    paging_console_execute: 'Paging Execute',
    paging_console_button: 'Paging Button'
  }
};
function ruleTypeLabel(group, type) {
  return (RULE_TYPE_LABELS[group] && RULE_TYPE_LABELS[group][type]) || type;
}

function escHtml(s) {
  return String(s)
    .replace(/&/g,'&amp;').replace(/</g,'&lt;')
    .replace(/>/g,'&gt;').replace(/"/g,'&quot;').replace(/'/g,'&#39;');
}

/* For a value passed as a JS string argument inside an on*="..." attribute. */
function escJsArg(s) {
  return escHtml(JSON.stringify(String(s)));
}

/* ===================================================
 * Rule Templates
 * =================================================== */
const RULE_TEMPLATES = [
  {
    name: 'Device Event → HTTP Webhook',
    icon: '🌐',
    desc: 'POST to a URL whenever a device event fires',
    rule: {
      name: 'Device Event → HTTP Webhook',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'vapix_event' }],
      conditions: [],
      actions: [{ type: 'http_request', method: 'POST',
                  url: 'https://example.com/webhook',
                  headers: 'Content-Type: application/json',
                  body: '{"camera":"{{camera.serial}}","time":"{{timestamp}}","data":{{trigger_json}}}' }],
    }
  },
  {
    name: 'Daily Schedule → Syslog',
    icon: '🕗',
    desc: 'Log a message every weekday at 08:00',
    rule: {
      name: 'Daily Schedule → Syslog',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'schedule', schedule_type: 'daily_time', time: '08:00', days: [1,2,3,4,5] }],
      conditions: [],
      actions: [{ type: 'send_syslog', message: 'Daily check at {{timestamp}} on {{camera.name}}', level: 'info' }],
    }
  },
  {
    name: 'Device Event → Email Alert',
    icon: '✉️',
    desc: 'Send an email when a device event fires (configure SMTP in Settings first)',
    rule: {
      name: 'Device Event → Email Alert',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'vapix_event' }],
      conditions: [],
      actions: [{ type: 'email', to: 'alerts@example.com',
                  subject: 'Alert from {{camera.name}}',
                  body: 'An event occurred at {{timestamp}}.\nCamera: {{camera.serial}} ({{camera.ip}})' }],
    }
  },
  {
    name: 'Device Event → Slack',
    icon: '💬',
    desc: 'Post a Slack message when a device event fires',
    rule: {
      name: 'Device Event → Slack',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'vapix_event' }],
      conditions: [],
      actions: [{ type: 'slack_webhook', webhook_url: '',
                  message: 'Alert from {{camera.name}} at {{timestamp}}' }],
    }
  },
  {
    name: 'MQTT Message → Set Variable',
    icon: '📡',
    desc: 'Store the payload of an incoming MQTT message as a variable',
    rule: {
      name: 'MQTT Message → Set Variable',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'mqtt_message', topic_filter: 'home/+/status' }],
      conditions: [],
      actions: [{ type: 'set_variable', name: 'last_mqtt_payload', value: '{{trigger.payload}}' }],
    }
  },
  {
    name: 'I/O Input → I/O Output',
    icon: '⚡',
    desc: 'Activate an output port for 5 s when an input port goes high',
    rule: {
      name: 'I/O Input → I/O Output',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'io_input', port: 1, edge: 'rising', hold_secs: 0 }],
      conditions: [],
      actions: [{ type: 'io_output', port: 1, state: 'active', duration: 5 }],
    }
  },
  {
    name: 'Hourly Snapshot → FTP Upload',
    icon: '📷',
    desc: 'Upload a camera snapshot to an FTP server every hour',
    rule: {
      name: 'Hourly Snapshot → FTP Upload',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'schedule', schedule_type: 'cron', cron: '0 * * * *' }],
      conditions: [],
      actions: [{ type: 'ftp_upload',
                  url: 'ftp://server/cameras/{{camera.serial}}/{{date}}_{{time}}.jpg',
                  username: '', password: '' }],
    }
  },
  {
    name: 'Manual → PTZ + Overlay',
    icon: '🎯',
    desc: 'Move to a PTZ preset and show a text overlay — triggered by the Fire button or API',
    rule: {
      name: 'Manual → PTZ + Overlay',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'manual' }],
      conditions: [],
      actions: [
        { type: 'ptz_preset', preset: 'HomePosition', channel: 1 },
        { type: 'overlay_text', text: 'Home at {{time}}', channel: 1, duration: 5, position: 'topLeft', text_color: 'white' }
      ],
    }
  },
  {
    name: 'Device Event → Telegram',
    icon: '✈️',
    desc: 'Send a Telegram message when a device event fires',
    rule: {
      name: 'Device Event → Telegram',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'vapix_event' }],
      conditions: [],
      actions: [{ type: 'telegram', bot_token: '', chat_id: '',
                  message: '📷 Alert from *{{camera.name}}*\nTime: {{timestamp}}\nCamera: {{camera.serial}}',
                  parse_mode: 'Markdown' }],
    }
  },
  {
    name: 'Device Event → Microsoft Teams',
    icon: '🏢',
    desc: 'Post an adaptive card to a Teams channel via Power Automate webhook',
    rule: {
      name: 'Device Event → Microsoft Teams',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'vapix_event' }],
      conditions: [],
      actions: [{ type: 'teams_webhook', webhook_url: '',
                  title: 'Alert from {{camera.name}}',
                  message: 'An event was detected at {{timestamp}} on camera {{camera.serial}} ({{camera.ip}}).' }],
    }
  },
  {
    name: 'Motion → Recording (Business Hours)',
    icon: '📹',
    desc: 'Start a 30 s recording when motion is detected, but only during weekday business hours',
    rule: {
      name: 'Motion → Recording (Business Hours)',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{
        type: 'vapix_event',
        topic0: { tnsaxis: 'VideoAnalytics' },
        topic1: { tnsaxis: 'MotionDetection' },
        filter_key: 'active', filter_value: true
      }],
      conditions: [{ type: 'time_window', start: '08:00', end: '18:00', days: [1,2,3,4,5] }],
      actions: [{ type: 'recording', operation: 'start', duration: 30 }],
      cooldown: 30,
    }
  },
  {
    name: 'Arm System via MQTT',
    icon: '🔒',
    desc: 'Set system.armed = true when an MQTT "arm" command arrives — pair with a condition on other rules',
    rule: {
      name: 'Arm System via MQTT',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'mqtt_message', topic_filter: 'cameras/+/arm', payload_filter: 'arm' }],
      conditions: [],
      actions: [
        { type: 'set_variable', name: 'system.armed', value: 'true' },
        { type: 'send_syslog', message: 'System ARMED via MQTT at {{timestamp}}', level: 'info' }
      ],
    }
  },
  {
    name: 'Disarm System via MQTT',
    icon: '🔓',
    desc: 'Set system.armed = false when an MQTT "disarm" command arrives',
    rule: {
      name: 'Disarm System via MQTT',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'mqtt_message', topic_filter: 'cameras/+/arm', payload_filter: 'disarm' }],
      conditions: [],
      actions: [
        { type: 'set_variable', name: 'system.armed', value: 'false' },
        { type: 'send_syslog', message: 'System DISARMED via MQTT at {{timestamp}}', level: 'info' }
      ],
    }
  },
  {
    name: 'Motion Alert When Armed',
    icon: '🚨',
    desc: 'Fire an MQTT alert on motion, but only when system.armed = true',
    rule: {
      name: 'Motion Alert When Armed',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{
        type: 'vapix_event',
        topic0: { tnsaxis: 'VideoAnalytics' },
        topic1: { tnsaxis: 'MotionDetection' },
        filter_key: 'active', filter_value: true
      }],
      conditions: [{ type: 'variable_compare', name: 'system.armed', op: 'eq', value: 'true' }],
      actions: [{
        type: 'mqtt_publish',
        topic: 'cameras/{{camera.serial}}/alert',
        payload: '{"event":"motion","camera":"{{camera.serial}}","time":"{{timestamp}}"}',
        qos: 1, retain: false
      }],
      cooldown: 30,
    }
  },
  {
    name: 'AOA Object Detection → MQTT',
    icon: '🚗',
    desc: 'Publish to MQTT whenever Object Analytics detects an object in a scenario',
    rule: {
      name: 'AOA Object Detection → MQTT',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'aoa_scenario', scenario_id: 1, object_class: 'any' }],
      conditions: [],
      actions: [{
        type: 'mqtt_publish',
        topic: 'cameras/{{camera.serial}}/aoa',
        payload: '{"scenario":1,"active":"{{trigger.active}}","camera":"{{camera.serial}}","time":"{{timestamp}}"}',
        qos: 0, retain: false
      }],
      cooldown: 5,
    }
  },
  {
    name: 'Schedule → InfluxDB Sensor Write',
    icon: '📈',
    desc: 'Poll a device sensor value every 5 minutes and write it to InfluxDB',
    rule: {
      name: 'Schedule → InfluxDB Sensor Write',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'schedule', schedule_type: 'interval', interval_seconds: 300 }],
      conditions: [],
      actions: [
        { type: 'vapix_query' },
        { type: 'influxdb_write',
          url: 'http://influxdb:8086', version: 'v2',
          org: 'my-org', bucket: 'cameras', token: '',
          measurement: 'camera_sensors',
          tags: 'camera={{camera.serial}},model={{camera.name}}',
          fields: 'value={{trigger.Value}}' }
      ],
    }
  },
  {
    name: 'Device Event → Notification Digest',
    icon: '📨',
    desc: 'Batch events and send one summary message every 5 minutes instead of one alert per event',
    rule: {
      name: 'Device Event → Notification Digest',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'vapix_event' }],
      conditions: [],
      actions: [{
        type: 'digest', deliver_via: 'slack', webhook_url: '',
        interval: 300,
        line: '{{timestamp}} — {{trigger_json}}'
      }],
    }
  },
  {
    name: 'Sunrise → IR Cut Filter Day Mode',
    icon: '🌅',
    desc: 'Switch the IR cut filter to Day mode at sunrise each morning',
    rule: {
      name: 'Sunrise → IR Cut Filter Day Mode',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'schedule', schedule_type: 'astronomical', event: 'sunrise', offset_minutes: 0, latitude: 0, longitude: 0 }],
      conditions: [],
      actions: [{ type: 'ir_cut_filter', mode: 'day', channel: 1 }],
    }
  },
  {
    name: 'Sunset → IR Cut Filter Night Mode',
    icon: '🌙',
    desc: 'Switch the IR cut filter to Night mode at sunset each evening',
    rule: {
      name: 'Sunset → IR Cut Filter Night Mode',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'schedule', schedule_type: 'astronomical', event: 'sunset', offset_minutes: 0, latitude: 0, longitude: 0 }],
      conditions: [],
      actions: [{ type: 'ir_cut_filter', mode: 'night', channel: 1 }],
    }
  },
  {
    name: 'Counter Threshold → Slack Alert',
    icon: '🔢',
    desc: 'Send a Slack message when a counter exceeds a threshold',
    rule: {
      name: 'Counter Threshold → Slack Alert',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'counter_threshold', counter_name: 'my_counter', op: 'gte', value: 10 }],
      conditions: [],
      actions: [{ type: 'slack_webhook', webhook_url: '',
                  message: 'Counter *{{trigger.counter_name}}* reached {{trigger.counter_value}} on {{camera.name}} at {{timestamp}}' }],
      cooldown: 60,
    }
  },
  {
    name: 'I/O Input → Siren + MQTT',
    icon: '🔔',
    desc: 'Trigger the siren/light and publish an MQTT alert when an input port activates',
    rule: {
      name: 'I/O Input → Siren + MQTT',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'io_input', port: 1, edge: 'rising', hold_secs: 0 }],
      conditions: [],
      actions: [
        { type: 'siren_light', signal_action: 'start', profile: '', while_active: true },
        { type: 'mqtt_publish', topic: 'cameras/{{camera.serial}}/io/{{trigger.port}}',
          payload: '{"port":"{{trigger.port}}","state":"{{trigger.state}}","time":"{{timestamp}}"}',
          qos: 0, retain: false }
      ],
    }
  },
  {
    name: 'Device Event → Speaker Display',
    icon: '🖥️',
    desc: 'Show a message on an Axis speaker-display screen while the event is active — clears automatically when the event ends',
    rule: {
      name: 'Device Event → Speaker Display',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'vapix_event' }],
      conditions: [],
      actions: [{
        type: 'speaker_display', operation: 'show',
        message: 'Alert from {{camera.name}} — {{time}}',
        textColor: '#FFFFFF', backgroundColor: '#CC0000',
        textSize: 'large', scrollSpeed: 0, while_active: true
      }],
    }
  },
  {
    name: 'I/O Input → Audio Clip',
    icon: '🔊',
    desc: 'Play an audio clip when an input port activates — e.g. doorbell or alarm',
    rule: {
      name: 'I/O Input → Audio Clip',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'io_input', port: 1, edge: 'rising', hold_secs: 0 }],
      conditions: [],
      actions: [{ type: 'audio_clip', clip_name: '' }],
      cooldown: 5,
    }
  },
  {
    name: 'Schedule → Wiper',
    icon: '🌧️',
    desc: 'Run the camera wiper every morning to clear condensation or debris',
    rule: {
      name: 'Schedule → Wiper',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'schedule', schedule_type: 'daily_time', time: '07:00', days: [1,2,3,4,5,6,0] }],
      conditions: [],
      actions: [{ type: 'wiper', operation: 'start', id: 1 }],
    }
  },
  {
    name: 'Cross-Device: I/O Input → Remote I/O Condition → Speaker Display',
    icon: '🔗',
    desc: 'I/O rising edge + remote I/O state check → alert on a remote speaker display',
    rule: {
      name: 'Cross-Device: I/O Input → Remote I/O Condition → Speaker Display',
      enabled: false, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'io_input', port: 1, edge: 'rising', hold_secs: 0 }],
      conditions: [{
        type: 'io_state', port: 1, state: 'active',
        remote_host: '192.168.1.101', remote_user: 'root', remote_pass: 'pass'
      }],
      actions: [{
        type: 'speaker_display', operation: 'show',
        message: 'ALERT: Door opened on {{camera.name}} at {{time}}',
        textSize: 'large', textColor: '#FFFFFF', backgroundColor: '#C43C3C',
        scrollDirection: 'fromRightToLeft', scrollSpeed: 5,
        duration_type: 'time', duration_value: 15000,
        remote_host: '192.168.1.102', remote_user: 'root', remote_pass: 'pass'
      }],
      cooldown: 30,
    }
  },
  {
    name: 'Cross-Device: AOA Detection → Remote AOA Occupancy → Alert',
    icon: '🔗',
    desc: 'AOA object trigger + remote AOA occupancy condition → speaker display + MQTT alert',
    rule: {
      name: 'Cross-Device: AOA Detection → Remote AOA Occupancy → Alert',
      enabled: false, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'aoa_scenario', scenario_id: 1, object_class: 'any' }],
      conditions: [{
        type: 'aoa_occupancy', scenario_id: 1, object_class: 'human', op: 'gt', value: 0,
        remote_host: '192.168.1.101', remote_user: 'root', remote_pass: 'pass'
      }],
      actions: [
        {
          type: 'speaker_display', operation: 'show',
          message: 'Motion detected — {{camera.name}} at {{time}}',
          textSize: 'medium', textColor: '#FFFFFF', backgroundColor: '#D9A24B',
          duration_type: 'time', duration_value: 10000,
          remote_host: '192.168.1.102', remote_user: 'root', remote_pass: 'pass'
        },
        {
          type: 'mqtt_publish',
          topic: 'cameras/{{camera.serial}}/cross-device-alert',
          payload: '{"camera":"{{camera.serial}}","event":"aoa_scenario","time":"{{timestamp}}"}',
          qos: 0, retain: false
        }
      ],
      cooldown: 60,
    }
  },
  {
    name: 'Cross-Device: Remote Sensor → MQTT',
    icon: '🔗',
    desc: 'Schedule → query remote sensor data → MQTT publish with |N decimal formatting',
    rule: {
      name: 'Cross-Device: Remote Sensor Data Relay',
      enabled: false, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'schedule', schedule_type: 'interval', interval_seconds: 60 }],
      conditions: [],
      actions: [
        {
          type: 'vapix_query',
          topic0: { tns1: 'Environment' }, topic1: { tnsaxis: 'AirQuality' },
          remote_host: '192.168.1.50', remote_user: 'root', remote_pass: 'pass'
        },
        {
          type: 'mqtt_publish',
          topic: 'sensors/{{camera.serial}}/environment',
          payload: '{"temperature":{{trigger.Temperature|2}},"humidity":{{trigger.Humidity|1}},"co2":{{trigger.CO2|0}},"source":"{{camera.serial}}","timestamp":"{{timestamp}}"}',
          qos: 1, retain: true
        }
      ],
      cooldown: 0,
    }
  },
  {
    name: 'HTTP Webhook → Action',
    icon: '🌐',
    desc: 'Fire a rule from any external system with a signed HTTP POST — overlay text while the signal is active',
    rule: {
      name: 'HTTP Webhook → Action',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'http_webhook', token: 'REPLACE_WITH_SECRET_TOKEN' }],
      conditions: [],
      actions: [{ type: 'overlay_text', text: 'Remote trigger at {{time}}', channel: 1, duration: 10, position: 'topLeft', text_color: 'white' }],
    }
  },
  {
    name: 'Rule Fired → Notify (Rule Chain)',
    icon: '🔁',
    desc: 'Trigger this rule whenever another rule executes — useful as a shared "send alert" helper',
    rule: {
      name: 'Rule Fired → Notify',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'rule_fired', rule_id: 'REPLACE_WITH_SOURCE_RULE_ID' }],
      conditions: [],
      actions: [{ type: 'send_syslog', message: 'Rule chain fired at {{timestamp}} on {{camera.name}}', level: 'info' }],
    }
  },
  {
    name: 'Dual Trigger → Alert (AND logic)',
    icon: '⚡',
    desc: 'Fire only when both an I/O input AND motion occur within 10 seconds of each other — not on either alone',
    rule: {
      name: 'Dual-Trigger AND Alert',
      enabled: true, trigger_logic: 'AND', trigger_window: 10, condition_logic: 'AND',
      triggers: [
        { type: 'io_input', port: 1, edge: 'rising' },
        { type: 'vapix_event', topic0: { tns1: 'RuleEngine' }, topic1: { tnsaxis: 'MotionDetection' }, filter_key: 'active', filter_value: true }
      ],
      conditions: [],
      actions: [{ type: 'send_syslog', message: 'Both triggers fired within window at {{timestamp}}', level: 'warning' }],
      cooldown: 30,
    }
  },
  {
    name: 'Simultaneous Presence → Alert (AND_ACTIVE)',
    icon: '🚨',
    desc: 'Fire only while both triggers are simultaneously active — e.g. door open AND motion at the same time',
    rule: {
      name: 'Simultaneous Presence Alert',
      enabled: true, trigger_logic: 'AND_ACTIVE', trigger_window: 0, condition_logic: 'AND',
      triggers: [
        { type: 'io_input', port: 1, edge: 'both' },
        { type: 'vapix_event', topic0: { tns1: 'RuleEngine' }, topic1: { tnsaxis: 'MotionDetection' }, filter_key: 'active', filter_value: true }
      ],
      conditions: [],
      actions: [{ type: 'send_syslog', message: 'Simultaneous breach at {{timestamp}} on {{camera.name}}', level: 'error' }],
      cooldown: 30,
    }
  },
  {
    name: 'Night-Only Action (Day/Night Condition)',
    icon: '🌙',
    desc: 'Perform an action on motion only during actual darkness — adapts to real sunrise/sunset year-round',
    rule: {
      name: 'Night-Only Action',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'vapix_event', topic0: { tns1: 'RuleEngine' }, topic1: { tnsaxis: 'MotionDetection' }, filter_key: 'active', filter_value: true }],
      conditions: [{ type: 'day_night', state: 'night' }],
      actions: [{ type: 'recording', operation: 'start', duration: 30 }],
      cooldown: 30,
    }
  },
  {
    name: 'Counter Threshold + Counter Condition',
    icon: '🔢',
    desc: 'Increment a counter on every motion event; escalate with Slack when both threshold trigger and counter condition agree',
    rule: {
      name: 'Counter Escalation',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'counter_threshold', counter_name: 'motion_count', op: 'gte', value: 10 }],
      conditions: [{ type: 'counter', name: 'motion_count', op: 'gte', value: 10 }],
      actions: [
        { type: 'increment_counter', counter_name: 'motion_count', operation: 'reset' },
        { type: 'slack_webhook', webhook_url: '', message: 'Motion count hit 10 on {{camera.name}} — counter reset.' }
      ],
      cooldown: 60,
    }
  },
  {
    name: 'Network-Gated Action (HTTP Check)',
    icon: '🌐',
    desc: 'Only act if an external endpoint is reachable and healthy — prevents flooding dead queues when offline',
    rule: {
      name: 'Network-Gated Action',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'vapix_event' }],
      conditions: [{ type: 'http_check', url: 'https://health.example.com/ping', method: 'GET', expected_status: 200, expected_body: 'ok' }],
      actions: [{ type: 'slack_webhook', webhook_url: '', message: 'Event from {{camera.name}} at {{timestamp}}', attach_snapshot: true }],
      cooldown: 30,
    }
  },
  {
    name: 'OR Conditions — Morning or Evening Window',
    icon: '🕗',
    desc: 'condition_logic OR: act if the event falls in the morning window OR the evening window',
    rule: {
      name: 'Morning or Evening Alert',
      enabled: true, trigger_logic: 'OR', condition_logic: 'OR',
      triggers: [{ type: 'vapix_event' }],
      conditions: [
        { type: 'time_window', start: '07:00', end: '09:00', days: [1,2,3,4,5] },
        { type: 'time_window', start: '17:00', end: '19:00', days: [1,2,3,4,5] }
      ],
      actions: [{ type: 'send_syslog', message: 'Event in monitored window at {{timestamp}}', level: 'info' }],
      cooldown: 60,
    }
  },
  {
    name: 'Device Event → Snapshot Upload',
    icon: '📷',
    desc: 'POST a raw binary JPEG snapshot to a URL whenever a device event fires',
    rule: {
      name: 'Device Event → Snapshot Upload',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'vapix_event' }],
      conditions: [],
      actions: [{ type: 'snapshot_upload', url: 'https://archive.example.com/api/images', method: 'POST', channel: 1, headers: 'Authorization: Bearer REPLACE_TOKEN' }],
      cooldown: 10,
    }
  },
  {
    name: 'HTTP Request with Fallback (on_failure)',
    icon: '🔄',
    desc: 'POST to primary endpoint; if it fails (network error or non-2xx) automatically fall back to syslog',
    rule: {
      name: 'HTTP Request with Fallback',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'vapix_event' }],
      conditions: [],
      actions: [{
        type: 'http_request', method: 'POST',
        url: 'https://primary.example.com/events',
        headers: 'Content-Type: application/json',
        body: '{"camera":"{{camera.serial}}","time":"{{timestamp}}"}',
        on_failure: [{ type: 'send_syslog', message: 'Primary HTTP failed at {{timestamp}} on {{camera.name}}', level: 'error' }]
      }],
      cooldown: 10,
    }
  },
  {
    name: 'Rate-Limited Rule (max_executions per day)',
    icon: '⏱️',
    desc: 'Cap a rule to fire at most 3 times per day — e.g. limit noisy motion alerts during business hours',
    rule: {
      name: 'Rate-Limited Alert',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      max_executions: 3, max_exec_period: 'day',
      triggers: [{ type: 'vapix_event' }],
      conditions: [{ type: 'time_window', start: '08:00', end: '18:00', days: [1,2,3,4,5] }],
      actions: [{ type: 'slack_webhook', webhook_url: '', message: 'Alert (capped 3/day) from {{camera.name}} at {{timestamp}}' }],
    }
  },
  {
    name: 'Event → Recording (While Active)',
    icon: '📹',
    desc: 'Record for exactly as long as the trigger event stays active — stops automatically on deactivation',
    rule: {
      name: 'Recording While Active',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'vapix_event' }],
      conditions: [],
      actions: [{ type: 'recording', operation: 'start', while_active: true }],
    }
  },
  {
    name: 'MQTT → Enable/Disable Rule',
    icon: '🔧',
    desc: 'Enable or disable another rule by ID when an MQTT command arrives',
    rule: {
      name: 'MQTT → Enable Rule',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'mqtt_message', topic_filter: 'cameras/rules/control', payload_filter: 'enable' }],
      conditions: [],
      actions: [
        { type: 'set_rule_enabled', rule_id: 'REPLACE_WITH_TARGET_RULE_ID', enabled: true },
        { type: 'send_syslog', message: 'Rule enabled via MQTT at {{timestamp}}', level: 'info' }
      ],
    }
  },
  {
    name: 'Motion → Increment Counter',
    icon: '🔢',
    desc: 'Count every motion event — pair with a counter_threshold trigger on another rule to escalate',
    rule: {
      name: 'Motion → Increment Counter',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'vapix_event', topic0: { tns1: 'RuleEngine' }, topic1: { tnsaxis: 'MotionDetection' }, filter_key: 'active', filter_value: true }],
      conditions: [],
      actions: [{ type: 'increment_counter', counter_name: 'motion_count', operation: 'increment', value: 1 }],
      cooldown: 5,
    }
  },
  {
    name: 'Event → Privacy Mask On/Off',
    icon: '🔒',
    desc: 'Enable a privacy mask when an MQTT command arrives — pair with a second rule to disable it',
    rule: {
      name: 'Event → Privacy Mask Enable',
      enabled: true, trigger_logic: 'OR', condition_logic: 'AND',
      triggers: [{ type: 'mqtt_message', topic_filter: 'cameras/+/privacy', payload_filter: 'enable' }],
      conditions: [],
      actions: [{ type: 'privacy_mask', operation: 'enable', window: 1 }],
    }
  },
];

function openTemplateModal() {
  const existing = document.getElementById('_template_panel');
  if (existing) { existing.remove(); return; }

  const panel = document.createElement('div');
  panel.id = '_template_panel';
  panel.style.cssText =
    'position:fixed;z-index:9999;background:var(--surface);border:1px solid var(--border);' +
    'border-radius:8px;box-shadow:var(--shadow);padding:0;min-width:320px;max-width:380px;overflow:hidden;';

  const header = `<div style="padding:12px 16px;border-bottom:1px solid var(--border);font-size:13px;font-weight:600;">
    Create from Template
    <button onclick="document.getElementById('_template_panel').remove()" style="float:right;background:none;border:none;color:var(--text-muted);cursor:pointer;font-size:16px;">&times;</button>
  </div>
  <div style="padding:8px 12px;border-bottom:1px solid var(--border);">
    <input id="_template_search" type="text" placeholder="Search templates…" oninput="filterTemplates()" style="width:100%;background:var(--surface);border:1px solid var(--border);color:var(--text);padding:6px 10px;border-radius:6px;font-size:12px;">
  </div>`;
  const templateIconByTrigger = {
    vapix_event: '<svg xmlns="http://www.w3.org/2000/svg" height="18px" viewBox="0 -960 960 960" width="18px" fill="currentColor"><path d="M480-280q83 0 141.5-58.5T680-480q0-83-58.5-141.5T480-680q-83 0-141.5 58.5T280-480q0 83 58.5 141.5T480-280Zm0 120q-134 0-227-93t-93-227q0-134 93-227t227-93q134 0 227 93t93 227q0 134-93 227t-227 93Zm0-200q50 0 85-35t35-85q0-50-35-85t-85-35q-50 0-85 35t-35 85q0 50 35 85t85 35Zm0-120Z"/></svg>',
    schedule: '<svg xmlns="http://www.w3.org/2000/svg" height="18px" viewBox="0 -960 960 960" width="18px" fill="currentColor"><path d="M200-80q-33 0-56.5-23.5T120-160v-560q0-33 23.5-56.5T200-800h40v-80h80v80h320v-80h80v80h40q33 0 56.5 23.5T840-720v560q0 33-23.5 56.5T760-80H200Zm0-80h560v-400H200v400Zm280-120q17 0 28.5-11.5T520-320q0-17-11.5-28.5T480-360q-17 0-28.5 11.5T440-320q0 17 11.5 28.5T480-280Zm-40-160h80v-200h-80v200ZM200-640h560v-80H200v80Zm0 0v-80 80Z"/></svg>',
    mqtt_message: '<svg xmlns="http://www.w3.org/2000/svg" height="18px" viewBox="0 -960 960 960" width="18px" fill="currentColor"><path d="M480-120q-17 0-28.5-11.5T440-160q0-17 11.5-28.5T480-200q17 0 28.5 11.5T520-160q0 17-11.5 28.5T480-120Zm-40-120v-240h80v240h-80Zm-85-325-57-57q37-37 83-57.5T480-700q53 0 99.5 20.5T663-622l-57 57q-26-26-58.5-40.5T480-620q-35 0-67.5 14.5T355-565Zm-113-113-57-57q60-60 134-92.5T480-860q87 0 161 32.5T775-735l-57 57q-48-48-106.5-75T480-780q-73 0-131.5 27T242-678Z"/></svg>',
    io_input: '<svg xmlns="http://www.w3.org/2000/svg" height="18px" viewBox="0 -960 960 960" width="18px" fill="currentColor"><path d="M280-80v-360H120l320-440v360h160L280-80Z"/></svg>',
    manual: '<svg xmlns="http://www.w3.org/2000/svg" height="18px" viewBox="0 -960 960 960" width="18px" fill="currentColor"><path d="M320-200v-560l440 280-440 280Z"/></svg>',
    aoa_scenario: '<svg xmlns="http://www.w3.org/2000/svg" height="18px" viewBox="0 -960 960 960" width="18px" fill="currentColor"><path d="M480-120q-75 0-140.5-28.5t-114-77q-48.5-48.5-77-114T120-480q0-75 28.5-140.5t77-114q48.5-48.5 114-77T480-840q75 0 140.5 28.5t114 77q48.5 48.5 77 114T840-480q0 75-28.5 140.5t-77 114q-48.5 48.5-114 77T480-120Zm0-80q117 0 198.5-81.5T760-480q0-117-81.5-198.5T480-760q-117 0-198.5 81.5T200-480q0 117 81.5 198.5T480-200Zm0-120q67 0 113.5-46.5T640-480q0-67-46.5-113.5T480-640q-67 0-113.5 46.5T320-480q0 67 46.5 113.5T480-320Z"/></svg>',
    counter_threshold: '<svg xmlns="http://www.w3.org/2000/svg" height="18px" viewBox="0 -960 960 960" width="18px" fill="currentColor"><path d="M280-200h160v-80H280v80Zm0-160h400v-80H280v80Zm0-160h400v-80H280v80ZM200-80q-33 0-56.5-23.5T120-160v-640q0-33 23.5-56.5T200-880h560q33 0 56.5 23.5T840-800v640q0 33-23.5 56.5T760-80H200Z"/></svg>',
    speaker_display: '<svg xmlns="http://www.w3.org/2000/svg" height="18px" viewBox="0 -960 960 960" width="18px" fill="currentColor"><path d="M160-160q-33 0-56.5-23.5T80-240v-480q0-33 23.5-56.5T160-800h640q33 0 56.5 23.5T880-720v480q0 33-23.5 56.5T800-160H160Zm0-80h640v-480H160v480Zm160-80h320v-80H320v80Zm-80-160h480v-80H240v80Zm0-160h480v-80H240v80Zm-80 400v-480 480Z"/></svg>',
    default: '<svg xmlns="http://www.w3.org/2000/svg" height="18px" viewBox="0 -960 960 960" width="18px" fill="currentColor"><path d="M320-240h320v-80H320v80Zm0-160h320v-80H320v80Zm0-160h200v-80H320v80ZM240-80q-33 0-56.5-23.5T160-160v-640q0-33 23.5-56.5T240-880h320l240 240v480q0 33-23.5 56.5T720-80H240Zm280-520v-200H240v640h480v-440H520Z"/></svg>'
  };

  const items = RULE_TEMPLATES.map((t, i) => {
    const triggerType = t.rule && t.rule.triggers && t.rule.triggers[0] && t.rule.triggers[0].type;
    const iconSvg = templateIconByTrigger[triggerType] || templateIconByTrigger.default;
    return (
    `<div class="_tmpl_item" data-search="${escHtml((t.name + ' ' + t.desc).toLowerCase())}" onclick="applyTemplate(${i})" style="padding:10px 16px;cursor:pointer;border-bottom:1px solid var(--border);display:flex;gap:12px;align-items:flex-start;"
          onmouseover="this.style.background='var(--surface2)'" onmouseout="this.style.background=''">
      <span style="display:inline-flex;align-items:center;justify-content:center;flex-shrink:0;margin-top:1px;color:var(--accent);">${iconSvg}</span>
      <div>
        <div style="font-size:13px;font-weight:500;">${escHtml(t.name)}</div>
        <div style="font-size:11px;color:var(--text-muted);margin-top:2px;">${escHtml(t.desc)}</div>
      </div>
    </div>`
    );
  }).join('');
  panel.innerHTML = header + `<div id="_tmpl_list" style="max-height:380px;overflow-y:auto;">${items}</div>`;
  document.body.appendChild(panel);

  const btn = document.getElementById('btn-template') || document.getElementById('btn-template-empty');
  if (btn) {
    const rect = btn.getBoundingClientRect();
    const pw = 380;
    const left = Math.min(rect.left, window.innerWidth - pw - 10);
    panel.style.left = Math.max(10, left) + 'px';
    panel.style.top  = (rect.bottom + 4) + 'px';
  } else {
    panel.style.left = '50%';
    panel.style.top  = '80px';
    panel.style.transform = 'translateX(-50%)';
  }

  setTimeout(() => {
    document.addEventListener('click', function _close(e) {
      const p = document.getElementById('_template_panel');
      if (p && !p.contains(e.target) &&
          e.target.id !== 'btn-template' && e.target.id !== 'btn-template-empty') {
        p.remove();
      }
      document.removeEventListener('click', _close);
    });
    const searchInput = document.getElementById('_template_search');
    if (searchInput) searchInput.focus();
  }, 0);
}

function filterTemplates() {
  const input = document.getElementById('_template_search');
  const q = input ? input.value.toLowerCase().trim() : '';
  const items = document.querySelectorAll('._tmpl_item');
  items.forEach(el => {
    const text = el.getAttribute('data-search') || '';
    el.style.display = (!q || text.includes(q)) ? '' : 'none';
  });
}

function applyTemplate(i) {
  const p = document.getElementById('_template_panel');
  if (p) p.remove();
  const tmpl = RULE_TEMPLATES[i];
  if (!tmpl) return;
  /* Deep-copy so each use is independent */
  openRuleEditor(JSON.parse(JSON.stringify(tmpl.rule)));
}

/* ===================================================
 * Tags & Rule Order — synced to camera via settings API
 * =================================================== */
let _uiSettings = { rule_order: [], rule_tags: {} };
let _uiSettingsLoaded = false;
let _uiSaveTimer = null;

async function loadUiSettings() {
  try {
    const s = await API.get('settings');
    const eng = (s && s.engine) || {};
    if (eng.latitude  !== undefined) engineLat = eng.latitude;
    if (eng.longitude !== undefined) engineLon = eng.longitude;
    if (s && s.ui) {
      _uiSettings.rule_order = s.ui.rule_order || [];
      _uiSettings.rule_tags  = s.ui.rule_tags  || {};
    }
    _uiSettingsLoaded = true;
  } catch(_) {}
}

function _saveUiSettingsDebounced() {
  if (_uiSaveTimer) clearTimeout(_uiSaveTimer);
  _uiSaveTimer = setTimeout(() => {
    API.post('settings', { ui: _uiSettings }).catch(() => {});
  }, 500);
}

function getRuleTag(id) {
  return _uiSettings.rule_tags[id] || '';
}
function setRuleTag(id, tag) {
  if (tag) _uiSettings.rule_tags[id] = tag; else delete _uiSettings.rule_tags[id];
  _saveUiSettingsDebounced();
}
function getAllTags() {
  return [...new Set(Object.values(_uiSettings.rule_tags))].sort();
}
function refreshTagFilter() {
  const sel = document.getElementById('rule-tag-filter');
  if (!sel) return;
  const cur = sel.value;
  const tags = getAllTags();
  sel.innerHTML = '<option value="">All Tags</option>' +
    tags.map(t => `<option value="${escHtml(t)}" ${cur === t ? 'selected' : ''}>${escHtml(t)}</option>`).join('');
}

/* ===================================================
 * Rule Sort Order — synced to camera
 * =================================================== */
function getRuleSortOrder() {
  return _uiSettings.rule_order || [];
}
function setRuleSortOrder(ids) {
  _uiSettings.rule_order = ids;
  _saveUiSettingsDebounced();
}
function sortRulesByStoredOrder(rules) {
  const order = getRuleSortOrder();
  if (!order.length) return rules;
  const posMap = {};
  order.forEach((id, i) => posMap[id] = i);
  return [...rules].sort((a, b) => {
    const pa = posMap[a.id] !== undefined ? posMap[a.id] : 99999;
    const pb = posMap[b.id] !== undefined ? posMap[b.id] : 99999;
    return pa - pb;
  });
}

/* ===================================================
 * Error indicator — build a map of rule IDs with recent errors
 * =================================================== */
function buildRuleErrorMap(events) {
  ruleErrorMap = {};
  if (!events) return;
  for (const e of events) {
    if (e.actions_failed > 0 && e.action_error && e.rule_id) {
      ruleErrorMap[e.rule_id] = true;
    }
  }
}

/* ===================================================
 * Rules Tab
 * =================================================== */
async function loadRules() {
  try {
    allRules = await API.getRules();
    allRules = sortRulesByStoredOrder(allRules);
    renderRules();
    updateLogFilter();
    refreshTagFilter();
    API.getEvents(200, '').then(ev => { buildRuleErrorMap(ev); renderRules(); }).catch(() => {});
  } catch(e) {
    toast('Failed to load rules', 'error');
  }
}

function renderRules() {
  const list = document.getElementById('rules-list');
  const count = document.getElementById('rule-count');
  const enabled = allRules.filter(r => r.enabled).length;
  count.textContent = `(${enabled} / ${allRules.length} enabled)`;

  if (!allRules.length) {
    list.innerHTML = `<div class="empty-state">
      <div class="empty-icon">⚡</div>
      <h3>No rules yet</h3>
      <p style="margin-bottom:20px;">Create your first rule from scratch or start with a ready-made template.</p>
      <div style="display:flex;gap:12px;justify-content:center;flex-wrap:wrap;">
        <button class="btn btn-template" onclick="openTemplateModal()" id="btn-template-empty"><svg xmlns="http://www.w3.org/2000/svg" height="18px" viewBox="0 -960 960 960" width="18px" fill="currentColor"><path d="M320-240q-33 0-56.5-23.5T240-320v-480q0-33 23.5-56.5T320-880h400q33 0 56.5 23.5T800-800v80h80q33 0 56.5 23.5T960-640v400q0 33-23.5 56.5T880-160H400q-33 0-56.5-23.5T320-240Zm0-80h400v-480H320v480Zm480 0v-400H400v80h320q33 0 56.5 23.5T800-560v320h-80Z"/></svg> From Template</button>
        <button class="btn btn-primary" onclick="openRuleEditor(null)">+ New Rule</button>
      </div>
    </div>`;
    return;
  }

  const searchEl = document.getElementById('rule-search');
  const search = searchEl ? searchEl.value.toLowerCase().trim() : '';
  const tagFilterEl = document.getElementById('rule-tag-filter');
  const tagFilter = tagFilterEl ? tagFilterEl.value : '';

  let visibleRules = allRules;
  if (search) visibleRules = visibleRules.filter(r => r.name.toLowerCase().includes(search));
  if (tagFilter) visibleRules = visibleRules.filter(r => getRuleTag(r.id) === tagFilter);

  if (!visibleRules.length) {
    list.innerHTML = `<div style="text-align:center;padding:40px;color:var(--text-muted);">No rules match the current filter</div>`;
    return;
  }

  list.innerHTML = visibleRules.map((r, idx) => {
    const jsId = escJsArg(r.id);
    const isManualOnly = (r.trigger_types||[]).length > 0 && (r.trigger_types||[]).every(t => t === 'manual');
    const fireBtn = isManualOnly
      ? `<button class="btn btn-primary btn-sm" onclick="testRule(${jsId})" title="Fire rule now"><svg xmlns="http://www.w3.org/2000/svg" height="18px" viewBox="0 -960 960 960" width="18px" fill="currentColor"><path d="M320-200v-560l440 280-440 280Z"/></svg> Fire</button>`
      : `<button class="btn btn-ghost btn-sm btn-icon" onclick="testRule(${jsId})" title="Test / Fire now"><svg xmlns="http://www.w3.org/2000/svg" height="24px" viewBox="0 -960 960 960" width="24px" fill="currentColor"><path d="M320-200v-560l440 280-440 280Z"/></svg></button>`;
    const tag = getRuleTag(r.id);
    const hasError = !!ruleErrorMap[r.id];
    const isSelected = bulkSelected.has(r.id);
    const isFirst = idx === 0;
    const isLast = idx === visibleRules.length - 1;
    return `
    <div class="rule-card ${r.enabled ? '' : 'disabled'} ${isSelected ? 'bulk-selected' : ''}" id="rule-card-${escHtml(r.id)}">
      <div class="reorder-arrows">
        <button class="btn btn-ghost btn-sm btn-icon" onclick="moveRuleUp(${jsId})" title="Move up" ${isFirst ? 'disabled' : ''}>↑</button>
        <button class="btn btn-ghost btn-sm btn-icon" onclick="moveRuleDown(${jsId})" title="Move down" ${isLast ? 'disabled' : ''}>↓</button>
      </div>
      <input type="checkbox" class="bulk-cb" ${isSelected ? 'checked' : ''} onchange="bulkToggle(${jsId}, this.checked)" onclick="event.stopPropagation()" title="Select for bulk action">
      <label class="toggle" title="${r.enabled ? 'Disable' : 'Enable'} rule">
        <input type="checkbox" ${r.enabled ? 'checked' : ''} onchange="toggleRule(${jsId}, this.checked)">
        <span class="toggle-slider"></span>
      </label>
      <div class="rule-meta">
        <div class="rule-name-row">
          ${hasError ? '<span class="rule-error-dot" title="Recent action error"></span>' : ''}
          <div class="rule-name">${escHtml(r.name)}</div>
          <code class="rule-uuid" onclick="copyRuleId(${jsId})" title="${escHtml(r.id)}">UUID: ${escHtml(r.id.slice(0, 8))}</code>
        </div>
        <div class="rule-badges">
          ${tag ? `<span class="badge badge-tag">${escHtml(tag)}</span>` : ''}
          ${(r.trigger_types||[]).map(t => `<span class="badge badge-trigger">${escHtml(ruleTypeLabel('trigger',t))}</span>`).join('')}
          ${(r.condition_types||[]).map(t => `<span class="badge badge-cond">${escHtml(ruleTypeLabel('condition',t))}</span>`).join('')}
          ${(r.action_types||[]).map(t => `<span class="badge badge-action">${escHtml(ruleTypeLabel('action',t))}</span>`).join('')}
          ${r.cooldown ? `<span class="badge">cooldown ${escHtml(r.cooldown)}s</span>` : ''}
        </div>
      </div>
      <div class="rule-fired-time">${r.last_fired ? '<svg xmlns="http://www.w3.org/2000/svg" height="16px" viewBox="0 -960 960 960" width="16px" fill="currentColor" style="vertical-align:middle;margin-right:4px"><path d="M280-80v-360H120l320-440v360h160L280-80Z"/></svg>' + fmtTime(r.last_fired) : 'Never fired'}</div>
      <div class="rule-actions">
        ${fireBtn}
        <button class="btn btn-ghost btn-sm btn-icon" onclick="editRule(${jsId})" title="Edit"><svg xmlns="http://www.w3.org/2000/svg" height="24px" viewBox="0 -960 960 960" width="24px" fill="currentColor"><path d="M200-200h57l391-391-57-57-391 391v57Zm-80 80v-170l528-527q12-12 27-17.5t30-5.5q16 0 31 5.5t27 17.5l57 57q12 12 18 27.5t6 30.5q0 15-6 30t-18 27L290-120H120Zm640-583-57-57 57 57ZM619-619l-28-29 57 57-29-28Z"/></svg></button>
        <button class="btn btn-ghost btn-sm btn-icon" onclick="exportRule(${jsId})" title="Export"><svg xmlns="http://www.w3.org/2000/svg" height="24px" viewBox="0 -960 960 960" width="24px" fill="currentColor"><path d="M240-80q-33 0-56.5-23.5T160-160v-400q0-33 23.5-56.5T240-640h120v80H240v400h480v-400H600v-80h120q33 0 56.5 23.5T800-560v400q0 33-23.5 56.5T720-80H240Zm200-240v-447l-64 64-56-57 160-160 160 160-56 57-64-64v447h-80Z"/></svg></button>
        <button class="btn btn-ghost btn-sm btn-icon" onclick="duplicateRule(${jsId})" title="Duplicate"><svg xmlns="http://www.w3.org/2000/svg" height="24px" viewBox="0 -960 960 960" width="24px" fill="currentColor"><path d="M360-240q-33 0-56.5-23.5T280-320v-480q0-33 23.5-56.5T360-880h360q33 0 56.5 23.5T800-800v480q0 33-23.5 56.5T720-240H360Zm0-80h360v-480H360v480ZM200-80q-33 0-56.5-23.5T120-160v-560h80v560h440v80H200Zm160-240v-480 480Z"/></svg></button>
        <button class="btn btn-ghost btn-sm btn-icon" onclick="deleteRule(${jsId})" title="Delete"><svg xmlns="http://www.w3.org/2000/svg" height="24px" viewBox="0 -960 960 960" width="24px" fill="currentColor"><path d="M280-120q-33 0-56.5-23.5T200-200v-520h-40v-80h120v-40h440v40h120v80h-40v520q0 33-23.5 56.5T680-120H280Zm400-600H280v520h400v-520ZM360-280h80v-360h-80v360Zm160 0h80v-360h-80v360ZM280-720v520-520Z"/></svg></button>
      </div>
    </div>`;
  }).join('');

  updateBulkBar();
}

/* ===================================================
 * Bulk Actions
 * =================================================== */
function bulkToggle(id, checked) {
  if (checked) bulkSelected.add(id); else bulkSelected.delete(id);
  updateBulkBar();
  const card = document.getElementById('rule-card-' + id);
  if (card) card.classList.toggle('bulk-selected', checked);
}

function updateBulkBar() {
  const bar = document.getElementById('bulk-bar');
  const cnt = document.getElementById('bulk-count');
  if (!bar) return;
  const shouldShow = bulkSelected.size > 0;
  const isShown = bar.style.display === 'flex';
  if (shouldShow && !isShown) {
    bar.style.display = 'flex';
    bar.style.animation = 'none';
    bar.offsetHeight; /* force reflow */
    bar.style.animation = '';
  } else if (!shouldShow) {
    bar.style.display = 'none';
  }
  if (cnt) cnt.textContent = bulkSelected.size + ' selected';
}

function bulkDeselectAll() {
  bulkSelected.clear();
  renderRules();
}

async function bulkEnable(enabled) {
  const ids = [...bulkSelected];
  if (!ids.length) return;
  try {
    await Promise.all(ids.map(id => API.setEnabled(id, enabled)));
    toast(`${ids.length} rule(s) ${enabled ? 'enabled' : 'disabled'}`, 'success');
    bulkSelected.clear();
    loadRules();
  } catch(e) { toast('Bulk update failed', 'error'); }
}

async function bulkDelete() {
  const ids = [...bulkSelected];
  if (!ids.length) return;
  if (!confirm(`Delete ${ids.length} rule(s)?`)) return;
  try {
    await Promise.all(ids.map(id => API.deleteRule(id)));
    toast(`${ids.length} rule(s) deleted`, 'success');
    bulkSelected.clear();
    loadRules();
  } catch(e) { toast('Bulk delete failed', 'error'); }
}

/* ===================================================
 * Rule Reorder (Up / Down Arrows)
 * =================================================== */

function moveRuleUp(id) {
  const idx = allRules.findIndex(r => r.id === id);
  if (idx <= 0) return;
  [allRules[idx - 1], allRules[idx]] = [allRules[idx], allRules[idx - 1]];
  setRuleSortOrder(allRules.map(r => r.id));
  renderRules();
}

function moveRuleDown(id) {
  const idx = allRules.findIndex(r => r.id === id);
  if (idx < 0 || idx >= allRules.length - 1) return;
  [allRules[idx], allRules[idx + 1]] = [allRules[idx + 1], allRules[idx]];
  setRuleSortOrder(allRules.map(r => r.id));
  renderRules();
}

async function toggleRule(id, enabled) {
  try {
    await API.setEnabled(id, enabled);
    const r = allRules.find(r => r.id === id);
    if (r) r.enabled = enabled;
    renderRules();
  } catch(e) {
    toast('Failed to update rule', 'error');
  }
}

async function testRule(id) {
  try {
    await API.fireRule(id);
    toast('Rule fired', 'success');
    setTimeout(loadRules, 500);
  } catch(e) {
    toast('Failed to fire rule', 'error');
  }
}

async function editRule(id) {
  try {
    const rule = await API.getRule(id);
    openRuleEditor(rule);
  } catch(e) {
    toast('Failed to load rule: ' + e.message, 'error');
  }
}

async function duplicateRule(id) {
  try {
    const rule = await API.getRule(id);
    const { id: _id, execution_count: _ec, last_fired: _lf, ...copy } = rule;
    copy.name = copy.name + ' (copy)';
    copy.enabled = true;
    copy._secrets_from = id; /* the camera fills in the masked secrets from the original */
    openRuleEditor(copy);
  } catch(e) {
    toast('Failed to duplicate rule', 'error');
  }
}

async function deleteRule(id) {
  const r = allRules.find(r => r.id === id);
  if (!confirm(`Delete rule "${r ? r.name : id}"?`)) return;
  try {
    await API.deleteRule(id);
    toast('Rule deleted', 'success');
    loadRules();
  } catch(e) {
    toast('Failed to delete rule', 'error');
  }
}

/* Ask whether an export should include passwords and tokens. Resolves to
 * true (include), false (leave out) or null (cancelled). */
const EXPORT_SECRETS_TEXT = {
  rules: {
    contents: 'Rules can contain passwords, API tokens, webhook URLs and authorization headers.',
    without: 'Without secrets, each value is replaced with <code>__REDACTED__</code> and has to be entered again after importing the file.',
  },
  settings: {
    contents: 'Settings can contain the MQTT and SMTP passwords.',
    without: 'Without secrets, the passwords are left empty. Importing the file keeps the passwords already saved on the camera.',
  },
};

function askIncludeSecrets(what) {
  const text = EXPORT_SECRETS_TEXT[what === 'settings' ? 'settings' : 'rules'];
  return new Promise(resolve => {
    const overlay = document.createElement('div');
    overlay.className = 'modal-overlay';
    overlay.innerHTML = `
      <div class="modal" role="dialog" aria-modal="true" aria-labelledby="_secrets_title"
           style="height:auto;max-width:480px;">
        <div class="modal-header">
          <span class="modal-title" id="_secrets_title">Export ${escHtml(what)}</span>
          <button class="modal-close" data-choice="cancel" aria-label="Close">&times;</button>
        </div>
        <div class="modal-body">
          <p style="margin:0 0 10px;">${text.contents} Include them in the file?</p>
          <div class="form-warning">A file with secrets gives anyone who has it access to those
            devices and services. Store it like a password and don't share it.</div>
          <div class="form-hint" style="margin-top:10px;">${text.without}</div>
        </div>
        <div class="modal-footer">
          <button class="btn btn-ghost" data-choice="cancel">Cancel</button>
          <button class="btn btn-danger" data-choice="include">Include secrets</button>
          <button class="btn btn-primary" data-choice="exclude">Export without secrets</button>
        </div>
      </div>`;
    const close = choice => {
      document.removeEventListener('keydown', onEscape);
      overlay.remove();
      resolve(choice === 'include' ? true : choice === 'exclude' ? false : null);
    };
    const onEscape = ev => { if (ev.code === 'Escape') close('cancel'); };
    overlay.addEventListener('click', ev => {
      if (ev.target === overlay) return close('cancel');
      const btn = ev.target.closest('[data-choice]');
      if (btn) close(btn.dataset.choice);
    });
    document.addEventListener('keydown', onEscape);
    document.body.appendChild(overlay);
    overlay.querySelector('[data-choice="exclude"]').focus();
  });
}

/* Warn after an import when masked secrets could not be restored. */
function reportMissingSecrets(result) {
  const imported = (result && result.imported) || [];
  const missing = imported.filter(i => i.missing_secrets && i.missing_secrets.length).map(i => i.rule_name);
  const newTokens = imported.filter(i => i.regenerated_tokens && i.regenerated_tokens.length).map(i => i.rule_name);
  if (missing.length) {
    toast(`Enter passwords and tokens again in: ${missing.join(', ')} (they were left out of the export)`, 'warning');
  }
  if (newTokens.length) {
    toast(`New webhook tokens were generated for: ${newTokens.join(', ')}. Update the webhook callers.`, 'warning');
  }
}

async function exportRule(id) {
  try {
    const r = allRules.find(r => r.id === id);
    const ruleName = r ? r.name : id;
    const secrets = await askIncludeSecrets('rule');
    if (secrets === null) return;
    const response = await fetch(`/local/acap_event_engine/rules?id=${encodeURIComponent(id)}&action=export${secrets ? '&include_secrets=1' : ''}`);
    if (!response.ok) {
      toast('Failed to export rule', 'error');
      return;
    }
    const blob = await response.blob();
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = ruleName.replace(/[^a-z0-9_-]/gi, '_') + '.json';
    document.body.appendChild(a);
    a.click();
    document.body.removeChild(a);
    URL.revokeObjectURL(url);
    toast('Rule exported', 'success');
  } catch(e) {
    toast('Failed to export rule: ' + e.message, 'error');
  }
}

/* ===================================================
 * Event Log Tab
 * =================================================== */
async function loadEvents() {
  const filterEl = document.getElementById('log-rule-filter');
  const rule = filterEl ? filterEl.value : '';
  const timeEl = document.getElementById('log-time-filter');
  const since = timeEl && timeEl.value ? Math.floor(Date.now() / 1000) - parseInt(timeEl.value) : 0;
  try {
    /* "" = everything, "__rules__" = rule entries only, "__system__" = system
     * messages only, otherwise one rule's entries. */
    let events = rule === '__system__' ? await API.getEvents(500, '', 'only')
               : rule === '__rules__'  ? await API.getEvents(500, '')
               : rule                  ? await API.getEvents(500, rule)
               :                         await API.getEvents(500, '', '1');
    if (since) events = events.filter(e => logLatest(e) >= since);
    lastLoadedEvents = events;
    renderEventLog(events);
  } catch(e) {
    toast('Failed to load events', 'error');
  }
}

/* ===== Live Tail ===== */
function toggleLiveTail(on) {
  if (liveTailTimer) { clearInterval(liveTailTimer); liveTailTimer = null; }
  if (on) {
    loadEvents();
    liveTailTimer = setInterval(loadEvents, 3000);
  }
}

/* When an entry last happened: a repeated system message counts from its latest repeat. */
function logLatest(e) { return e.last_timestamp || e.timestamp || 0; }

/* Local time with milliseconds, e.g. "14:03:07.215 Nov 11". */
function fmtLogTime(ts) {
  const d = new Date(ts * 1000);
  return d.toLocaleTimeString([], { hour12: false }) + '.' + String(d.getMilliseconds()).padStart(3, '0') + ' ' +
         d.toLocaleDateString([], { month: 'short', day: 'numeric' });
}
const LOG_SOURCE_NAMES = { mqtt: 'MQTT', engine: 'Engine', variables: 'Variables', acap: 'Device API', system: 'Event Log',
  actions: 'Actions', conditions: 'Conditions', triggers: 'Triggers', rule_engine: 'Rule engine', scheduler: 'Scheduler',
  sparkplug: 'Sparkplug', modbus_pool: 'Modbus', alert_stream: 'Alert stream' };

/* ===== CSV Export ===== */
function exportLogCSV() {
  if (!lastLoadedEvents.length) { toast('No events to export', 'warning'); return; }
  const rows = [['Time', 'Kind', 'Rule / Source', 'Result', 'Error', 'Details']];
  for (const e of lastLoadedEvents) {
    const time = new Date(logLatest(e) * 1000).toISOString();
    if (e.kind === 'system') {
      rows.push([time, 'system', e.source || '', e.level || '', '',
                 e.message + (e.repeats > 1 ? ` (x${e.repeats} since ${new Date(e.timestamp * 1000).toISOString()})` : '')]);
      continue;
    }
    const ruleName = e.rule_name || e.rule_id || '';
    const fired = e.fired ? 'Fired' : (e.block_reason || 'Blocked');
    const error = e.action_error || '';
    const details = e.trigger_data ? JSON.stringify(e.trigger_data) : '';
    rows.push([time, 'rule', ruleName, fired, error, details]);
  }
  const csv = rows.map(r => r.map(c => '"' + String(c).replace(/"/g, '""') + '"').join(',')).join('\n');
  const blob = new Blob([csv], { type: 'text/csv' });
  const url = URL.createObjectURL(blob);
  const a = document.createElement('a');
  a.href = url; a.download = 'event_log.csv'; a.click();
  URL.revokeObjectURL(url);
  toast('Event log exported', 'success');
}

async function clearEventLog() {
  if (!confirm('Clear all event log entries?')) return;
  try {
    await API.clearEvents();
    renderEventLog([]);
    toast('Event log cleared', 'success');
  } catch(e) {
    toast('Failed to clear log', 'error');
  }
}

function renderEventLog(events) {
  const tbody = document.getElementById('event-log-body');
  if (!events.length) {
    tbody.innerHTML = '<tr><td colspan="4" style="text-align:center;padding:30px;color:var(--text-muted);">No events yet</td></tr>';
    return;
  }
  /* Preserve which rows are currently expanded before rebuilding */
  const openIds = new Set();
  tbody.querySelectorAll('tr[id^="log-detail-"]').forEach(tr => {
    if (tr.style.display !== 'none') openIds.add(tr.id);
  });

  events.sort((a, b) => logLatest(b) - logLatest(a));
  tbody.innerHTML = events.map((e) => {
    const time = fmtLogTime(logLatest(e));
    if (e.kind === 'system') {
      const lvl = ['error', 'warning'].includes(e.level) ? e.level : 'info';
      const label = { error: 'Error', warning: 'Warning', info: 'Info' }[lvl];
      const repeats = e.repeats > 1 ? ` <span style="color:var(--text-muted)">×${e.repeats} since ${escHtml(fmtLogTime(e.timestamp))}</span>` : '';
      return `<tr class="log-system-row">
        <td style="white-space:nowrap;color:var(--text-muted)">${time}</td>
        <td><span style="color:var(--text-muted)">${escHtml(LOG_SOURCE_NAMES[e.source] || e.source || 'System')}</span></td>
        <td><span class="badge event-badge-${lvl}">${label}</span></td>
        <td><code style="font-size:11px;white-space:pre-wrap;word-break:break-word;color:${lvl === 'info' ? 'var(--text-muted)' : 'var(--error,#f87171)'}">${escHtml(e.message || '')}</code>${repeats}</td>
      </tr>`;
    }
    const badge = e.fired
      ? '<span class="badge event-badge-fired">Fired</span>'
      : `<span class="badge event-badge-blocked">${escHtml(e.block_reason || 'Blocked')}</span>`;
    const detailObj = e.trigger_data || null;
    const detailStr = detailObj ? JSON.stringify(detailObj, null, 2) : '';
    const hasError = e.actions_failed > 0 && e.action_error;
    /* Use a stable ID based on timestamp + rule so expand state survives refreshes */
    const stableKey = `${e.timestamp}-${(e.rule_id || '').replace(/[^a-z0-9]/gi, '')}`;
    const expandId = `log-detail-${stableKey}`;
    const hasDetail = !!(detailStr || hasError);
    let shortDetail = '';
    if (hasError) shortDetail = e.action_error;
    else if (detailStr) shortDetail = JSON.stringify(detailObj).slice(0, 80) + (JSON.stringify(detailObj).length > 80 ? '…' : '');
    let expandedHtml = '';
    if (hasError) expandedHtml += `<div style="color:var(--error,#f87171);margin-bottom:${detailStr ? '8px' : '0'};font-size:12px;"><svg xmlns="http://www.w3.org/2000/svg" height="16px" viewBox="0 -960 960 960" width="16px" fill="currentColor" style="vertical-align:middle;margin-right:4px"><path d="M40-120l440-760 440 760H40Zm138-80h604L480-720 178-200Zm302-40q17 0 28.5-11.5T520-280q0-17-11.5-28.5T480-320q-17 0-28.5 11.5T440-280q0 17 11.5 28.5T480-240Zm-40-120h80v-200h-80v200Z"/></svg> ${escHtml(e.action_error)}</div>`;
    if (detailStr) expandedHtml += `<pre style="font-size:11px;color:var(--text-muted);margin:0;white-space:pre-wrap;word-break:break-all;">${escHtml(detailStr)}</pre>`;
    return `<tr style="${hasDetail ? 'cursor:pointer;' : ''}" onclick="${hasDetail ? `toggleLogDetail('${expandId}')` : ''}">
      <td style="white-space:nowrap;color:var(--text-muted)">${time}</td>
      <td>${escHtml(e.rule_name || e.rule_id)}</td>
      <td>${badge}</td>
      <td><code style="font-size:11px;color:${hasError ? 'var(--error,#f87171)' : 'var(--text-muted)'}">​${escHtml(shortDetail)}</code>${hasDetail ? ' <svg xmlns="http://www.w3.org/2000/svg" height="14px" viewBox="0 -960 960 960" width="14px" fill="currentColor" style="vertical-align:-2px;opacity:.4"><path d="M480-345 240-585l56-56 184 184 184-184 56 56-240 240Z"/></svg>' : ''}</td>
    </tr>
    ${hasDetail ? `<tr id="${expandId}" style="display:none;">
      <td colspan="4" style="padding:8px 16px 12px;background:var(--surface);border-top:none;">
        ${expandedHtml}
      </td>
    </tr>` : ''}`;
  }).join('');

  openIds.forEach(id => {
    const el = document.getElementById(id);
    if (el) el.style.display = '';
  });
}

function toggleLogDetail(id) {
  const el = document.getElementById(id);
  if (el) el.style.display = el.style.display === 'none' ? '' : 'none';
}

function updateLogFilter() {
  const sel = document.getElementById('log-rule-filter');
  if (!sel) return;
  const cur = sel.value;
  sel.innerHTML = '<option value="">Everything</option>' +
    `<option value="__rules__" ${cur === '__rules__' ? 'selected' : ''}>Rules only</option>` +
    `<option value="__system__" ${cur === '__system__' ? 'selected' : ''}>System messages</option>` +
    allRules.map(r => `<option value="${escHtml(r.id)}" ${cur === r.id ? 'selected' : ''}>${escHtml(r.name)}</option>`).join('');
}

/* ===================================================
 * Variables Tab
 * =================================================== */
async function loadVariables() {
  try {
    const vars = await API.getVariablesDetail();
    renderVariables(vars);
  } catch(e) {
    toast('Failed to load variables', 'error');
  }
}

function renderVariables(vars) {
  const tbody = document.getElementById('variables-body');
  if (!Array.isArray(vars) || !vars.length) {
    tbody.innerHTML = '<tr><td colspan="4" style="text-align:center;padding:30px;color:var(--text-muted);">No variables set</td></tr>';
    return;
  }
  tbody.innerHTML = vars.map(v => `
    <tr data-var="${escHtml(v.name)}">
      <td><code>${escHtml(v.name)}</code>${v.is_counter ? ' <span style="color:var(--text-muted);font-size:11px;">counter</span>' : ''}</td>
      <td class="var-value-cell">${escHtml(String(v.value))}</td>
      <td style="white-space:nowrap;">
        <select class="var-persist" onchange="setVariablePersistence(${escJsArg(v.name)}, this)" title="What happens to this value when Event Engine restarts">
          <option value="keep" ${v.persistent ? 'selected' : ''}>Keep value</option>
          <option value="reset" ${v.persistent ? '' : 'selected'}>Reset to</option>
        </select>
        <input type="text" class="var-initial" value="${escHtml(v.initial || '')}" placeholder="${v.is_counter ? '0' : 'empty'}"
               style="width:90px;${v.persistent ? 'display:none;' : ''}"
               onchange="setVariableInitial(${escJsArg(v.name)}, this.value)" title="Value after a restart">
      </td>
      <td style="text-align:right;">
        <button class="btn btn-ghost btn-sm" onclick="deleteVariable(${escJsArg(v.name)})">Delete</button>
      </td>
    </tr>
  `).join('');
}

async function setVariablePersistence(name, sel) {
  const persistent = sel.value === 'keep';
  const input = sel.parentElement.querySelector('.var-initial');
  if (input) input.style.display = persistent ? 'none' : '';
  try {
    await API.setVariableOptions(name, persistent ? { persistent } : { persistent, initial: input ? input.value : '' });
    toast(persistent ? `"${name}" keeps its value on restart` : `"${name}" resets on restart`, 'success');
  } catch(e) {
    toast('Failed: ' + e.message, 'error');
  }
}

async function setVariableInitial(name, initial) {
  try {
    await API.setVariableOptions(name, { initial });
    toast(`"${name}" resets to "${initial}" on restart`, 'success');
  } catch(e) {
    toast('Failed: ' + e.message, 'error');
  }
}

async function deleteVariable(name) {
  if (!confirm(`Delete variable "${name}"?`)) return;
  try {
    await API.deleteVariable(name);
    toast('Variable deleted', 'success');
    loadVariables();
  } catch(e) {
    toast('Failed', 'error');
  }
}

/* ===================================================
 * ACAP Events — custom event declarations
 * =================================================== */
async function loadAcapEvents() {
  try {
    acapEvents = await API.getAcapEvents();
  } catch(e) {
    acapEvents = [];
  }
}

/* ===================================================
 * Import / Export
 * =================================================== */
function downloadJSON(filename, data) {
  const blob = new Blob([JSON.stringify(data, null, 2)], { type: 'application/json' });
  const url = URL.createObjectURL(blob);
  const a = document.createElement('a');
  a.href = url; a.download = filename; a.click();
  URL.revokeObjectURL(url);
}

async function exportRules() {
  try {
    const secrets = await askIncludeSecrets('rules');
    if (secrets === null) return;
    const full = await API.exportRules(secrets);
    const rules = Array.isArray(full) ? full : [full];
    for (const r of rules) {
      const tag = getRuleTag(r.id);
      if (tag) r.tag = tag;
    }
    const order = getRuleSortOrder();
    const exportData = { rules, rule_order: order.length ? order : undefined };
    downloadJSON('event_engine_rules.json', exportData);
  } catch(e) {
    toast('Export failed: ' + e.message, 'error');
  }
}

async function importRules(input) {
  const file = input.files[0];
  if (!file) return;
  input.value = '';
  try {
    const text = await file.text();
    const parsed = JSON.parse(text);
    /* Support both new format { rules, rule_order } and legacy array format */
    const rawRules = Array.isArray(parsed) ? parsed : (parsed.rules || [parsed]);
    const importedOrder = Array.isArray(parsed.rule_order) ? parsed.rule_order : [];
    const tagMap = {};
    for (const r of rawRules) {
      if (r.tag && r.id) tagMap[r.id] = r.tag;
    }
    /* Strip ids so the engine assigns new ones */
    const list = rawRules.map(({ id: _id, tag: _tag, ...r }) => r);
    const result = await API.importRules(list);
    /* If tags or order were present, remap old IDs → new IDs by matching rule name */
    if (Object.keys(tagMap).length || importedOrder.length) {
      const newRules = await API.getRules();
      const idMap = {};
      for (const nr of newRules) {
        const orig = rawRules.find(r => r.name === nr.name && r.id && !idMap[r.id]);
        if (orig) idMap[orig.id] = nr.id;
      }
      for (const [oldId, tag] of Object.entries(tagMap)) {
        if (idMap[oldId]) setRuleTag(idMap[oldId], tag);
      }
      if (importedOrder.length) {
        const newOrder = importedOrder.map(oldId => idMap[oldId]).filter(Boolean);
        if (newOrder.length) setRuleSortOrder(newOrder);
      }
    }
    toast(`Imported ${result.success} rule(s)${result.failed ? ', ' + result.failed + ' failed' : ''}`);
    reportMissingSecrets(result);
    loadRules();
  } catch(e) {
    toast('Import failed: ' + e.message, 'error');
  }
}

async function exportSettings() {
  try {
    const secrets = await askIncludeSecrets('settings');
    if (secrets === null) return;
    const settings = await API.get(secrets ? 'settings?include_secrets=1' : 'settings');
    downloadJSON('event_engine_settings.json', settings);
  } catch(e) {
    toast('Export failed: ' + e.message, 'error');
  }
}

async function importSettings(input) {
  const file = input.files[0];
  if (!file) return;
  input.value = '';
  try {
    const text = await file.text();
    const settings = JSON.parse(text);
    const resp = await API.post('settings', settings);
    toast('Settings imported — reloading…');
    setTimeout(loadStatus, 500);
    setTimeout(async () => { await loadUiSettings(); loadAllSettings(); }, 600);
  } catch(e) {
    toast('Import failed: ' + e.message, 'error');
  }
}

/* ===================================================
 * Misc helpers
 * =================================================== */
function generateToken() {
  return Math.random().toString(36).slice(2, 10) + Math.random().toString(36).slice(2, 10);
}

function copyRuleId(id) {
  if (navigator.clipboard && navigator.clipboard.writeText) {
    navigator.clipboard.writeText(id).then(() => toast('Rule ID copied', 'success')).catch(() => _copyFallback(id));
  } else {
    _copyFallback(id);
  }
}
function _copyFallback(id) {
  const ta = document.createElement('textarea');
  ta.value = id; ta.style.position = 'fixed'; ta.style.opacity = '0';
  document.body.appendChild(ta); ta.select();
  document.execCommand('copy');
  document.body.removeChild(ta);
  toast('Rule ID copied', 'success');
}

/* ===================================================
 * Auto-refresh
 * =================================================== */
function startPoll() {
  if (pollTimer) clearInterval(pollTimer);
  pollTimer = setInterval(() => {
    const activeTab = document.querySelector('.tab-btn.active');
    if (!activeTab) return;
    const tab = activeTab.dataset.tab;
    if (tab === 'rules')    loadRules();
    else if (tab === 'log') loadEvents();
    /* settings tab: only refresh the status widgets, not the forms */
    else if (tab === 'settings') {
      loadStatus();
      API.getStatus().then(s => updateMqttStatusBadge((s && s.mqtt) || {})).catch(() => {});
    }
  }, 10000);
}

/* ===================================================
 * Theme
 * =================================================== */
function updateThemeButton(theme) {
  const btn = document.getElementById('theme-toggle');
  if (btn) btn.textContent = theme === 'dark' ? '☀' : '☾';
}

function toggleTheme() {
  const current = document.documentElement.getAttribute('data-theme') || 'dark';
  const next = current === 'dark' ? 'light' : 'dark';
  document.documentElement.setAttribute('data-theme', next);
  localStorage.setItem('theme', next);
  updateThemeButton(next);
  const fav = document.getElementById('favicon');
  if (fav) fav.href = next === 'light' ? 'event_engine_icon_dark.svg' : 'event_engine_icon_light.svg';
  const appIcon = document.getElementById('app-icon');
  if (appIcon) appIcon.src = next === 'light' ? 'event_engine_icon_dark.svg' : 'event_engine_icon_light.svg';
}

document.addEventListener('keydown', e => {
  if (e.key === 'Escape') {
    const overlay = document.getElementById('modal-overlay');
    if (overlay && !overlay.classList.contains('hidden')) closeModal();
  }
});

window.addEventListener('DOMContentLoaded', () => {
  try {
    const subtitle = document.getElementById('header-subtitle');
    if (subtitle) subtitle.textContent = 'Initializing...';

    const initTheme = document.documentElement.getAttribute('data-theme') || 'dark';
    updateThemeButton(initTheme);
    const appIcon = document.getElementById('app-icon');
    if (appIcon) appIcon.src = initTheme === 'light' ? 'event_engine_icon_dark.svg' : 'event_engine_icon_light.svg';

    /* The camera slows down when many requests run at once, so show the
     * rules first and only then fetch status and device capabilities. */
    loadUiSettings().then(() => loadRules()).finally(() => loadSecondaryData());

    window.__appBooted = true;
  } catch (e) {
    showFatalUiError(e && e.message ? e.message : String(e));
  }
});

function loadSecondaryData() {
  try {
    loadStatus();
    startPoll();
    loadVapixEventCatalog();
    loadAcapEvents();
    loadTlsProfiles();

    API.getStatus().then(s => {
      if (s && s.engine_version) checkForUpdate(s.engine_version);
    }).catch(() => {});
    Promise.all([
      loadPtzPresets(),
      loadAudioClips(),
      loadOverlayImages(),
      loadSirenProfiles(),
      loadAcapApps(),
      loadPrivacyMasks(),
      loadDeviceParams(),
      loadGuardTours(),
      loadAoaScenarios(),
      loadIoOutputs(),
      loadPagingConsoleData()
    ]).then(() => renderDeviceCapabilities()).catch(() => {});

    API.getVariables().then(v => {
      knownVarNames     = Object.keys(v || {}).filter(k => !(v[k] && v[k].is_counter));
      knownCounterNames = Object.keys(v || {}).filter(k =>   v[k] && v[k].is_counter);
    }).catch(() => {});
  } catch (e) {
    showFatalUiError(e && e.message ? e.message : String(e));
  }
}
