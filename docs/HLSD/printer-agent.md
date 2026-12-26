# Printer agents

Printer agents isolate printer-specific communication from the rest of OrcaSlicer. The GUI and
`DeviceManager` operate on a shared set of printer operations and device state; a selected printer
agent implements those operations for a particular printer ecosystem. The agent boundary allows
Bambu, Moonraker-based printers, built-in integrations, and Python-provided integrations to use the
same application workflow without making the GUI understand every printer protocol.

The current boundary is an adapter boundary around the existing application contract. In particular,
some request fields and message payloads still use the Bambu-shaped representation that existing
`MachineObject` and `DeviceManager` code consumes. The printer agent is responsible for translating
that representation into the protocol spoken by its printer. This is an intentional compatibility
constraint of the current design; the interface is not yet a neutral printer protocol.

The v1 dialect migration path is deliberately narrow. `DeviceManager` currently speaks the Bambu JSON
dialect because that is the payload shape already used throughout the command and state workflow. The
v1 `OrcaPrinterAgent` also accepts that Bambu dialect. Its transport path places the small translation
needed for the target printer at `deliver_to_sink`, keeping the compatibility code at the edge rather
than spreading it through `DeviceManager` or the agent interface.

The eventual direction is for `DeviceManager` to produce an Orca JSON dialect. The Bambu agent will then
own the translation from Orca JSON to Bambu's protocol, while `OrcaPrinterAgent` can forward the Orca
payload directly to its sink. The v1 translation at `deliver_to_sink` can then be removed without
changing `DeviceManager`, the command callers, or the rest of the agent workflow.

## Components

The system has four relevant layers:

```text
GUI / DeviceManager / MachineObject
              |
        NetworkAgent
          /       \
 IPrinterAgent   ICloudServiceAgent
      |                 |
 printer protocol   authentication and cloud services
```

### `DeviceManager` and `MachineObject`

`DeviceManager` owns the application-facing printer workflow. It maintains `MachineObject` instances,
updates their state, filters devices for the active printer agent, and initiates operations such as
homing, temperature changes, printing, subscriptions, and camera playback.

`MachineObject` remains the shared state model used by the GUI. It does not contain the implementation
of a printer protocol. When a device is discovered or returned by a cloud query, the device is tagged
with the active `printer_agent_id`. Device lists and selected-machine operations use that tag to avoid
sending an operation through an agent that does not own the device.

### `NetworkAgent`

`NetworkAgent` is the façade used by the GUI and `DeviceManager`. It owns:

- the currently selected `IPrinterAgent`;
- the registered cloud-service instances, indexed by provider;
- callbacks shared by the active printer agent and the application;
- the forwarding methods for printer commands and cloud operations.

There is one active printer agent for the currently selected printer preset. Switching the preset
increments the machine-list generation, disconnects the old printer agent, removes its callbacks, and
installs the newly selected agent. The façade then forwards printer operations to that agent.

Cloud operations are selected separately using a provider key. `NetworkAgent` forwards a cloud request
to the matching `ICloudServiceAgent`, and forwards cloud camera operations with a device ID. The
printer agent receives a cloud-agent pointer through `set_cloud_agent()` when it is created, allowing
printer communication to obtain cloud tokens without depending on a concrete cloud implementation.

### `IPrinterAgent`

`IPrinterAgent` is the printer-facing contract. It covers:

- cloud-relay and direct-LAN message delivery;
- LAN connection, discovery, binding, and certificates;
- printer subscriptions and callbacks;
- print operations;
- filament synchronization;
- camera capability and local camera URL reporting, the camera list and selection, and camera
  orientation;
- optional device-scoped web interface URL reporting;
- printer command methods.

Concrete built-in implementations include the Bambu wrapper, the native Orca/Moonraker path, and
other printer-agent implementations registered by the application. A printer agent may use either
the cloud agent, a direct LAN connection, or both.

#### Cameras

`get_camera_stream_mode()`, `get_camera_url()` and `get_camera_orientation()` describe the camera the
Device tab plays. An agent for a printer with several cameras also lists them with `get_cameras()`, a
vector of `CameraInfo`:

- `name` is shown in the camera picker; when it is empty the Device tab labels the camera with the
  translated "Camera N";
- `uid` is stable across connections and never shown; the Device tab saves it per printer to restore
  the user's choice on the next connection, falling back to `name` when it is empty;
- `mode`, `url` and `orientation` are the same values the single-camera getters return for it.

`get_selected_camera_index()` is the index in `get_cameras()` that the single-camera getters describe,
and `select_camera(index)` changes it, returning whether the selection changed. The Device tab shows the
camera picker only when the list has more than one camera, and restarts playback on the newly selected
camera when one was playing. The defaults list no cameras, so agents with one camera need not implement
them.

`CameraOrientation` describes how a camera is mounted: its picture is turned clockwise by `rotation`
degrees (0, 90, 180 or 270), then mirrored by `flip_horizontal` and `flip_vertical`, matching
Moonraker's webcam settings and the web frontends. `wxMediaCtrl3` applies it to every decoded frame of
a stream it plays and reports the turned video size, while `WebMediaController` applies the same order
with CSS. The default is the identity orientation. The minimum stream width check in `MediaPlayCtrl`
uses the width the camera sends, before rotation, so a camera turned a quarter is not rejected.

The Device sidebar shows a web interface only when the selected printer's agent returns a URL.
Moonraker returns the connected host and scheme, including the connection port when present.
The Elegoo Centauri Carbon 2 agent returns the ElegooLink panel of the printer the edited preset
points at, the same page the legacy Device tab loads.

### `ICloudServiceAgent`

`ICloudServiceAgent` owns authentication and services provided by a cloud backend. It covers login
state, tokens, user and printer lists, settings synchronization, model services, cloud messages, and
cloud camera operations.

Cloud camera operations are device-scoped:

- `get_camera_url(dev_id, callback)` obtains a stream URL for one device;
- `create_camera_signaling_channel(dev_id)` creates signaling for one device where the provider
  supports it.

This is separate from the local camera URL exposed by `IPrinterAgent`, which is currently scoped to
the active printer agent because a normal LAN agent represents one physical printer connection.

## Agent registration and selection

`NetworkAgentFactory` maintains the printer-agent registry. Each registry entry contains an agent ID,
a display name, and a factory function. Built-in agents register during application initialization.
Python printer-agent capabilities register dynamically and contribute an agent ID and factory entry.

The selected printer preset contains the printer-agent choice. If no explicit choice is stored, the
application preserves the existing default behavior: Bambu presets select the Bambu agent and other
presets select the native Orca agent. When a preset is changed, `GUI_App` resolves the effective agent
ID, obtains the corresponding cloud agent, creates the printer agent through the registry, and installs
it in `NetworkAgent`.

The registry rejects conflicting agent IDs. This matters for Python plugins because an agent ID is the
stable identity used by presets and device ownership; two enabled plugin capabilities must not claim
the same ID.

## Message and command flow

There are two low-level message paths:

- `send_message()` publishes a command through the printer's cloud relay;
- `send_message_to_printer()` sends a command directly to the printer over the LAN path.

Both paths accept a JSON string, quality-of-service and flag values, and return the existing network
status code domain. The agent owns the conversion from that JSON contract to its native transport.

The typed `command_*` methods are the application-facing convenience layer. The five generic defaults
currently implemented by `IPrinterAgent` construct the existing JSON dialect and route through the
same message path:

| Method | Default operation |
| --- | --- |
| `command_xyz_abs()` | Send `G90` for absolute positioning |
| `command_auto_leveling()` | Send `G29` for bed leveling |
| `command_go_home()` | Use the supported homing operation or send `G28` |
| `command_set_bed()` | Use the supported bed control or send `M140` |
| `command_set_nozzle()` | Send `M104` for nozzle temperature |

These are compatibility defaults for common printer workflows, not a guarantee that every firmware
implements every command identically. An agent can override a method when its protocol needs another
operation. For example, a Klipper configuration may use `BED_MESH_CALIBRATE` instead of `G29`.

The remaining common command methods default to `ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED` because their
existing behavior is vendor-specific or has no portable implementation:

- AMS RFID refresh;
- AMS calibration;
- AMS tray selection;
- camera start;
- axis control.

The methods remain on the common interface so an agent that supports them can override them explicitly.
`sequence_id` remains part of the command contract because `DeviceManager` creates and tracks it as
the command ID.

## Device ownership and stale responses

Printer-agent ownership is represented by `printer_agent_id` on device records and `MachineObject`
instances. The active agent ID is attached when a device is discovered, returned by a cloud list, or
reused after a preset switch. Local-machine configuration also persists the agent ID so a saved LAN
device is not silently reused by an unrelated agent.

Cloud printer-list responses carry three pieces of request context added by `NetworkAgent`:

```text
provider   cloud provider used for the request
agent_id   active printer agent when the request was made
generation machine-list generation when the request was made
```

`DeviceManager` accepts the response only when those values still match the current provider, active
agent, and generation. This prevents a slow response from the previous preset or provider from
repopulating the current device list.

The provider mapping is currently selected by `GUI_App`: the Bambu agent maps to the Bambu cloud
provider and other agents map to the Orca cloud provider. The generation check protects that existing
selection from races; it does not make cloud-provider ownership intrinsic to an agent. Cloud-printer
ownership and the broader Orca cloud services are therefore still separate architectural concerns.

## Filament snapshots from pull agents

A pull agent (`FilamentSyncMode::pull`) reads the printer's filament slots when the user synchronizes
filaments, through `fetch_filament_info()`, instead of receiving them with status pushes. While such an agent
has no push stream, `MachineObject::is_info_ready()`, which depends on firmware versions,
push counters and the time of the last push, stays false. After a complete read the agent calls
`MachineObject::set_filament_snapshot_ready(true)`, and the AMS mapping dialog checks
`is_filament_info_ready()`, which accepts either the snapshot or a full status. The agent does not
fake push counters or firmware data instead, because other code reads those as real printer status.
A failed read and `MachineObject::reset()` clear the flag.

`FilamentSync` holds the vendor-neutral part of such an agent: it builds the AMS document that
`DevFilaSystemParser::ParseV1_0` reads from per-slot data, and matches a reported spool (vendor,
product and type) to a visible, compatible filament preset. A vendor agent keeps only its protocol.

## Python printer agents

`PrinterAgentPluginCapability` implements `IPrinterAgent` directly. The live capability object is
registered with `NetworkAgentFactory` and handed out as the printer agent when its agent ID is selected.
The plugin receives the selected `ICloudServiceAgent` through `set_cloud_agent()` just like a built-in
printer agent.

Python plugins must implement the core communication and lifecycle methods required by the interface,
including agent metadata, printer connection, discovery callbacks, and the two message-send methods.
Methods that are meaningful only to a particular printer are optional overrides where the C++ base
class provides a default.

All ten `command_*` methods are available in the Python binding and in the trampoline. Their override
status is intentionally optional:

- the five generic commands use the C++ default when Python does not override them;
- the five vendor-specific commands return `NOT_SUPPORTED` unless Python supplies an implementation;
- a Python implementation can replace either behavior for its own protocol.

The Python camera binding exposes HTTP, HTTPS, RTSP, and HTTP-snapshot modes. WebRTC remains a
built-in C++ camera mode, but is not exposed as a Python mode because the current Python capability
does not provide the corresponding cloud signaling-channel contract.

### Device panel capabilities

Agents can advertise `print.support_chamber_temp_display` alongside the numeric `print.chamber_temper`
to display the measured chamber temperature, independently of target-temperature control. The Device
panel also accepts the optional boolean `print.support_external_spool`. A value of false omits the
external spool from the AMS panel; it defaults to true for compatibility with existing agents.
As with other device capabilities, partial status updates retain the last reported value. Real AMS
slots remain available in either case.

An agent for a printer with several toolheads that are not a Bambu `DevExtderSystem`, such as a Klipper
toolchanger, can report them in the optional `print.toolheads` object, which `DevAgentToolheads` parses
separately from the Bambu extruder system:

- `list` is an array of `{ "id", "temp", "target" }` objects, one per toolhead, with integer values; at
  most `DevAgentToolheads::MAX_TOOLHEADS` are shown;
- `active` is the id of the active toolhead, defaulting to the first listed;
- `switch_state` is a `DevExtderSwitchState` value: 0 idle, 1 busy, 2 switching, 3 the last switch failed.

When toolheads are reported, the Device tab shows a toolhead selector and sends
`{ "print": { "command": "select_extruder", "extruder_index": <id> } }` when the user picks one. The
agent reports `switch_state` as switching while the change runs, then the new `active` toolhead, or
the failed state when the printer refuses the change. The Device tab treats the switch as ended when
`active` changes, switching stops, or the switch fails.

## Camera playback boundary

The camera stream mode describes how a stream is obtained; it does not by itself define ownership of
the wxWidgets view that renders it. `MediaPlayCtrl` selects and tears down the active backend, while
the wx parent owns the child window or renderer. This is important because a web view, native media
control, and frame-based/WebRTC renderer have different wx window-lifetime requirements.

Cloud URL and signaling requests are routed through `NetworkAgent` to the cloud provider selected for
the device. Local URL requests are routed to the active printer agent. The distinction keeps cloud
account services device-scoped while preserving the current one-LAN-agent/one-printer model.

## Elegoo Centauri Carbon 2 agent

The `elegoo_cc2` agent talks to the printer over its LAN API: `GET /system/info` for identity, MQTT over
WebSocket on port 9001 for status and commands, and `PUT /upload` for files. The access code comes only
from the printer preset; an empty one is sent as the printer's default. In both modes below, a CANVAS read that finds
no connected CANVAS unit succeeds with no slots, so a printer feeding from its external spool is not reported as
unreachable and the slots of an unplugged CANVAS are cleared.

**Flag off.** With `use_printer_agents` off the agent keeps no connection. `fetch_filament_info()` opens a
short MQTT session that reads the CANVAS slots, and without a connected CANVAS the external spool (1061), and
closes again within the GUI thread's three-second budget; Print and Send go through ElegooLink, and the agent's print entry points return
`ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED`. A read that finds the session of a flag just turned off still open closes it and
fails, as closing may take the whole budget; the next read opens its short session. Whichever notices the flag off
first, that read, a connect or the session's ten-second check, withdraws the session printer's slots and empties its
Ext tray until a short session reads them again.

**Flag on: one persistent session.** `connect_printer()` starts `ElegooCC2Session`, one connection per
printer under one client id, `client_id_for(slicer_uuid)`: `orca` and the first six hex digits of the
installation id, the same across runs (random only when the id has fewer), and the same for the short
session with the flag off. The printer drops a client whose id connects again, so the CANVAS read for
the print dialog goes through this session instead of a short one. A connection is announced only after the full status (1002), the CANVAS (2005), the storage (1048) and the
external spool (1061) reads settle. Each connection has a generation; the agent's queued GUI callbacks and guarded commands check it when
they run, so work from an earlier connection or a different printer at the same address is dropped. The check ends where
the agent hands a message to the application: `GUI_App` queues it once more before `MachineObject` parses it, so a status
handed over just before a reconnect can still show after it, as for every LAN agent. Such a status is only shown: the
agent decides on the session's own model. The session's request ids never repeat within
the process and never are 1, the id of the short session's only request: the reply topic is the same for all of
them, and an answer to an earlier connection must match no request of the new one. MQTT keepalive pings and an application `PING` every ten seconds keep the registration alive; no `PONG` for
65 s reconnects. The flag is read only on the GUI thread, and a ten-second check closes the session once it is
off. Each failed session attempt logs its cause and the next retry delay, or that retries have ended. The printer holds a few
registrations, each until about a minute after its client's last request. A registration refused with `too many clients` is not reported to the GUI as a failure, which would deselect the
printer and so end the session: the printer stays selected and offline, the session registers again after
30 s or more, and the existing connection-failure notice shows once per series of refusals, the first after a
connection or a selection, and not for a refusal the GUI learns of only after a retry got in. Deselecting the
printer, turning the flag off or closing the application ends the retries. The short session with the flag off
does not retry. The printer sends status deltas at no guaranteed rate, sparsely while it is idle, and
`MachineObject::is_connected()` expires after 30 s, so the session repeats the last status every ten seconds while it is
alive. A repeated status is no newer than the last delta or answer, so it proves nothing to a command or a start.

**Status.** `ElegooCC2Status` merges the full status and the 6000 deltas (objects recursively, arrays
replaced whole; a gap in the delta ids requests a new full status, see below) and renders the Bambu-shaped
`push_status` that `MachineObject` parses. The printer clears the job about 70 ms after a print ends,
so FINISH is latched from the end-of-print frames until the next job, with the finished job's name.
`start_allowed()` is a whitelist: the printer reports status 1 (idle) and shows Idle without a job or with a superseded
job ID, Finish, or a stopped print. Every other
state, including a printer still filing an upload (status 11), refuses a start. The status must also be
`consistent()`: the job's uuid is a string, empty only where neither the status nor the state speaks of a print, and an idle
printer does not say that it prints or is paused. A state other than the ones seen on a printer ("", "printing",
"paused", "complete") confirms nothing, nor does "complete" from a printer that still prints. The end of the job before (2503, 2504, 2077,
status 14, "complete") neither allows a start nor shows as FINISH once the printer names another job, until that job runs or reports its own end. A job's file name counts only
once a frame reports it for the current run, even when the previous run kept the same job ID. `MachineObject` keeps
what a message leaves out, so every status says a name and the job's ID, empty while there is none: neither a job whose
name has not arrived nor a new connection shows the job before. Only a failed print whose job the printer has cleared
leaves the name out, and so keeps it. The remaining minutes are capped where `MachineObject` computes the seconds from
them as an `int`.

The name shown is not always the name a decision rests on. An idle printer without a job may still name a file, and the
status passes that name on to the Device tab. `job_filename()`, which Print and Send compare with, gives only the name
reported for the job the printer names by its uuid, and nothing while there is none. Pause, resume and stop compare the
job's uuid and no name.

The printer says why it paused only in an exception code, which can come seconds after the pause, and some codes only
tell the user what to check. Until a code names a cause that a Bambu stage has, the stage is Orca's own "paused"
(see Shared opt-ins).

A job ends when the printer reports its end or is idle; initialization (0), a file transfer (11) and video
composing (12) interrupt it, whatever sub status is left over, and the print that goes on after one is a new
run of the same job. The printer may keep the uuid of a job that is over into the next run. That run is not
confirmed: its job is known only once its own uuid arrives. A full status that repeats the old uuid does not
confirm it; a delta that names it does. A run whose uuid the printer clears is not confirmed until it is named
again. A job is over also when only its end was seen, not its run, and stays so while the printer is idle. An end
(2077, 2503, 2504) that stays in the status after another job is named, or under a status that returns to printing,
begins no run: the next job's first phase does. The same holds for a phase or a pause left in the status by a job
that ended with "complete" alone or with status 1 alone. A job may prepare under status 1, but printing (2075)
reported together with it is a print that has ended. The printer says "complete" for up to a second into the next
print, so a full status that repeats it next to a phase reported since ends nothing.

**Gaps and their repair.** The deltas are numbered, and one whose id does not follow the last one received starts a
repair: the session reads a full status (1002) and then the CANVAS (2005), which a full status does not carry. A delta
without a valid id shows no loss before it, so one that changes the job or the CANVAS starts a repair too, and any other
such delta is ignored. Before the first numbered delta of a connection a loss cannot be seen at all: neither the
registration nor a full status gives the current number.

The full status that repairs a gap does not say which jobs ran and ended in the gap, nor in which order.
The deltas received until it comes are therefore kept and followed in their order before it is taken, and so are those
received before the first full status of a connection. An end among them is that of the job that ran until then, so a
job that began after it is confirmed until its own end. The deltas that were lost leave some of it open, the uuid
first of all. When only the full status names a new job, an end that belongs to no known job counts as that job's,
and so does a print seen in the gap when the full status shows no print any more, unless another job named in the
gap still ran. A job in such doubt is over, and a run under its uuid is not confirmed until a delta names it. When a
gap loses every trace of a job, its name, its print and its end, an idle status that names it looks like the
announcement of a new job, and a later run under that uuid counts as confirmed.

The deltas and the answers come on different topics, so an answer may be older than a delta received before it.
What the printer answers to a request sent after the delta is newer. A full status requested before a delta that
changes the job (status, sub status, uuid, state, file name) therefore counts for nothing, and the same holds
for a full status or a CANVAS answer (2005) requested before a gap was found or before a read already
answered. The session reads again within the time limit of the overtaken read, so a caller gets either an
answer that the model has taken or a timeout; only a run's own CANVAS read for its tray is not repeated. While
a gap is being repaired the model may miss a change of job, so nothing is decided on it until a full status newer than
every such change arrives; the Device tab keeps showing the last status meanwhile. A job command given then is refused,
and one whose own full status read is under way waits and reads again after the repair, within its deadline. A Print or
Send that needs the status then ends with an error, an upload under way included, and a start is refused until the
CANVAS read of the repair has ended as well. When the time limit of the repair passes, the session reconnects. A
full status answer without a valid `machine_status.status` fails the read that asked for it.

**Activities outside a print.** Filament loading (status 3) and unloading (4) from the printer's panel, bed
leveling (5), PID calibration (6), the resonance test (7), the self-check (8), a firmware update (9), homing (10),
extruder loading or unloading (13) and any status this code does not know show as RUNNING with an existing Bambu
stage where one fits (Filament loading or unloading, Heating nozzle, Auto bed leveling, Vibration compensation,
Homing toolhead) and Orca's own "busy" otherwise. They show no job: the status says `orca_outside_print` (below) and leaves out
progress, time and layer, which the printer still reports for the last print. The first frame of an activity carries the status alone, over the sub status of what came
before, so that sub status is ignored until a delta reports a sub status, the same one included; a full status
repeating it does not end that. The frame that ends an activity likewise carries status 1 alone, over the
activity's last step, which a print's preparation also reports (1150-1166 of a load, 1045): until a delta reports a
sub status, that step cannot block a start, report a pause or failure, or reopen the preceding run. A failure or a pause
reported during the activity shows as such, and a later delta repeating the activity's status does not hide it. Such a status releases the FINISH latch, and until the next run or job the
last print's "complete", which the printer keeps reporting, does not set the latch again. A full status read
during the activity shows the activity (RUNNING with its stage); one that shows the return to status 1, the first
one included, shows IDLE, not the finished print. A new connection starts a new model, so its first full status
shows what the printer reports: idle with "complete" after an activity reads as FINISH of that print, as for other
printers. A filament change window of a
print neither opens nor stays open during an activity. `start_allowed()` refuses them all.

**CANVAS during a print.** The CANVAS info lives in the merged status: the 2005 read at connect, then the
deltas, which carry `canvas_info.active_tray_id` and, with a change of trays, the whole `canvas_list`. A full
status has no `canvas_info`, so it keeps the last one, and a resync after a gap reads 2005 once more; no start is
sent until that read ends, since the lost deltas may have changed a slot. The CANVAS info of deltas received while a
2005 read waits is newer than its answer and replaces the same fields in it, for the model and for the caller. A delta
with the list refreshes the slots through the same path as a 2005 answer, without another read; one that
arrives during the connect reads is in the first list the slots show, and a failed connect read does not
erase it. The slots show only CANVAS info with a list. A full status without a sub status keeps the last one
of the same job, so a manual filament change still ends with a CANVAS read, while another job's pause or
failure does not carry over. `tray_now`
comes from `active_tray_id` (-1 sends 255), and is 255 while the CANVAS info lists no connected unit: the printer
keeps the trays and the active tray of an unplugged CANVAS in its 2005 answer. Unplugging takes the tray out without
opening a filament change window and ends one that is open, and a run's own read then gives it no tray. Plugged in again
during the run, the CANVAS has the tray the printer names, though its delta carries the list alone, so that tray's
unload is a change; a delta with the list alone gives a run no tray otherwise. `tray_now` and `hw_switch_state`, from the toolhead filament sensor,
together let the Device tab draw the path from the active slot. An unload ends in one delta that carries
both the tray leaving (-1) and the sensor going off, so the agent opts in to clearing the path without a tray
(see Shared opt-ins). An automatic colour change reports no
filament-change sub status: the tray leaves the toolhead (-1), the new one arrives about 5 s later, and the
nozzle then waits twice, once at once and once 14-22 s for the new filament's temperature, each wait a
1045/1066 pair of sub-second pulses. The status shows Bambu stage 4 "Changing filament" from the tray
leaving until the 2075 after a 1066 ending a wait of 5 s or more from its 1045, for 120 s at most, which the ten-second
status repeat also honours when no delta comes; a pause, a failure, the end of the print or a manual load or
unload (1150-1166 in the merged status, which shows its own stage) closes it. The status follows one run of a
job: it begins with the first frame that shows it printing or paused and ends with a frame that shows neither
(idle, finished, failed or an activity outside a print). A run is preparing until a frame carries 2075, and
after a resume again until the next 2075, so 1045 shows "Heating nozzle" before it and is a pulse after it. The
tray a run remembers is one reported during the run; a tray reported between runs is not the next run's. A run
begun without a uuid (the printer clears it at the end of a print) takes the first uuid that comes, keeping its
stage and window; any other uuid is a new job whose end was not seen and clears them. The window opens only when
a printing run's tray leaves, so a print from the external spool, a new job's first frames and a preparation never
open it. A run that prints without knowing its tray reads the CANVAS once (unless a read went out during the run),
so its first colour change shows even when the printer reported no tray; the answer counts only while that run
still needs it. Every CANVAS answer belongs to the run its read went out in. The connect read, a resync's, the
one at the end of a manual filament change and a caller's read that are answered after another run began still
refresh the slots, but give that run no tray and open or close no window. The run's own read is dropped entirely,
slots included, when it is answered after another run began, after a delta reported the tray, or with a failure,
and it is not repeated. If a caller or resync fails to read the CANVAS during a run, the slots lose their
readiness and the run can request its tray again, unless a read sent later has already succeeded. The last
reported tray stays visible while it waits.
The end of a manual filament change reads the CANVAS only within the run that reported it;
its nozzle heating (1045, 1066) is one of its steps, so a load or unload, from the printer's panel outside a print
too, reads the CANVAS once, at its end.

**External spool.** The CC2 names the filament on its external spool only in the answer to 1061
(`mono_filament_info`), which no status carries. The session reads it with the connect reads, after a resync, and when
a status, with or without an id, or a CANVAS answer shows a CANVAS plugged in or out or another `external_device.type`;
the filament read of the Print dialog and of the sync reads it beside the CANVAS, without failing or waiting past its
budget for it, and checks the connection's generation once both answered. Of all these reads only the answer to the
latest one counts, whichever arrives first: a caller gets it in place of its own, and an update queued for the GUI
that a later answer replaced changes nothing. A CANVAS plugged in or out, or another external device, also ends every
read sent before it: the answer may describe the state before, so only the read the change makes, or a later one, counts,
and until one is answered no spool is known. The filament read takes the latest answer once it stops waiting, together
with the CANVAS state at that moment, which its own CANVAS answer is merged into, so a change while it waited does not
pair an old CANVAS state with a newer spool; its own read, still unanswered then, ends without data and its late
answer counts no more. One rule
publishes the answer as `vt_slot[0]`, the Ext tray of the Device tab, the mapping and the sync, whether the short
session of the flag off or the persistent one read it: only while no CANVAS unit is connected, as the CANVAS answer or,
for the session, its merged CANVAS state shows it, since the printer names the set filament with a CANVAS plugged in too.
The tray then gets the type, the colour, the nozzle temperature (tenths of a degree above 500, degrees otherwise: PLA
answered 2300, TPU 240) and the matching filament preset's id, so the sync takes the project's filament from Ext and,
with no CANVAS plugged in, a plate filament of that type maps to Ext without the unknown external filament warning. A
spool no preset matches keeps its type and colour without a preset id. A CANVAS connected or not yet known, a failed or
unanswered read, or one without a type and a colour, leaves the tray empty. In session mode a failed CANVAS read, the
session's own or a caller's such as the check before a start, a failed filament read and leaving session mode empty it
too, unless a later read has succeeded by then, with the readiness withdrawn, so no spool of an older
state stays on it; the flag-off read keeps the tray as it is when it fails. A CANVAS update shows the latest spool
answer with it, so plugging the CANVAS in or out changes Ext at once, before the new 1061 answer comes. The agent sets
the tray's fields rather than parse a `vt_tray` status key, which looks the type up through the running application.

**Commands.** Pause, resume and stop become 1021, 1023 and 1022. Those methods name no job, so the printer
would apply a late one to whatever it runs by then; the agent therefore opts in to `binds_job_commands()` (see
Shared opt-ins) and sends a command only for the job its envelope names. An envelope without a `job_id`, or with
one that is empty or not a string, is refused: the agent never fills in the job that happens to run. The merged
status drives what the GUI shows, but it can miss a lost delta, so it alone allows no command. Before the session
queues one, it reads a full status (1002) within the command's deadline, and that answer by itself must show the
command's job running: status 2, the job's uuid, a run that is preparing, printing or paused, and a state that does
not contradict it. A resume needs a completed pause (2502 or 2505), not one still under way (2501). An answer
overtaken by a delta that changes the job is read again, so nothing newer is known where the command is queued,
under the state mutex. The first delta of a connection overtakes it too: no id shows whether deltas were lost
before that one. The merged status must confirm the job's run as well (see Status), before the read and with
its answer: the printer may keep the uuid of a finished job into the next run, and a pause may be left from the job
before. Nor is a command sent for an earlier generation, or while a gap is repaired. A refused command is reported
like one for another job. So is any command while the printer recovers from a power loss (status 15), or in the
first second of a print, while the full status still says "complete" of the one before. These checks cannot make a
command exact: the printer gets it some time after the answer that allowed it, and applies it to the job it runs by
then. A command's deadline holds
in the transport too: a request still queued then is dropped, and one only partly written ends the connection, so a
command reported as unanswered does not leave later. Bytes the operating system has already taken cannot be
recalled. The same command for the same job is not sent again while it waits for an answer.
The command is not awaited on the GUI thread; a refusal, a malformed answer or no answer becomes a
notification the agent raises itself through `GUI_App::push_notification`, since the Bambu command path
has no channel back for a command that was accepted and then failed. "No answer" says nothing of what the printer did.

The CC2 can wait for the action to finish before answering. The ten-second deadline covers the full status read,
dispatch and the reply. Once a fresh status for the same run reports pausing (2501), resuming (2401 or 2402)
or stopping (2503) after dispatch, the session allows up to ten minutes from dispatch, including intermediate
steps such as nozzle reheating. A matching reply settles the command immediately, even during gap repair.
A status can also confirm the command first and retire its request id on pause (2502), printing (2075) or
stop (2504, finish or idle). For Stop, clearing the job UUID in a continuous stream of deltas also confirms
success. After a gap, status can confirm success only if the full read identifies the same run. A change of
job or connection ends the wait. If a resume returns to paused (2502 or 2505) or a pause returns to printing
(2075) after its transition began, the agent reports refusal and allows an immediate retry.

Four more envelopes are answered from the session without a request to the printer: `pushing.pushall` with the merged
status, `info.get_version` with the firmware version of `GET /system/info`, and `pushing.start` and `pushing.stop`, which
turn the delivery of statuses on and off. Every other command envelope returns `ORCA_NETWORK_ERR_CMD_NOT_SUPPORTED`.

**A preset that points elsewhere.** Emptying or changing the host of the selected preset does not end the session. Until
the preset points at the connected printer again, or a printer is selected, the session only shows its status: job
commands are refused with a notice, as Print and Send are, and CANVAS reads, the slots a read of the session's own
brings, and the camera URL are withheld. The host and port decide this; a changed access code names no other printer.

**Camera.** With the flag on the agent reports `CameraStreamMode::http` and the URL
`http://<preset host>:8080/?action=stream`, the CC2's fixed MJPEG endpoint, which needs no access code. The
host is the preset's, never one the printer reports, and method 1042, which returns the same URL on the current
firmware, is not sent. The URL exists only once the session has confirmed the printer with `GET /system/info` and
a registration; it stays through the session's own reconnects and a new connection to the same target, and ends
with the session. A different serial number in a new identity check withdraws the URL immediately. It returns
when that printer registers and completes the initial reads. The URL is also withheld while the selected preset
points elsewhere.
Without a URL the mode is `none`, so with the flag off as well. The agent opts in to `camera_autoplay()` while it has a
URL (see Shared opt-ins). The camera serves a few viewers at a time; the preview holds one connection only while it
shows.

**Web interface.** `get_printer_web_url()` returns the ElegooLink panel only for the printer that the edited preset
points at, as the URL can carry that preset's access code.

**Print and Send.** The job holds the session and the agent's shared state itself, so releasing the agent
ends the job with an error instead of freeing what it uses. One job runs per printer serial number in this
application; another Orca, the printer's panel or another client is not held back. Before
the transfer it checks on the GUI thread that the selected preset still resolves to the connected target. Before
the first byte it reads the status and the free storage (1048). Both go ahead where
`start_allowed()` holds, an idle printer without a job included. Where it does not, a Print is refused, while a Send
still goes to a printer whose status is consistent and names a job with a file of another name, such as one that prints
it. So a Send is refused over a status that contradicts itself, over a job with a file of the same name, and where no job
file is known, as while the printer loads filament or files an upload. The PUT goes to the preset's address over a connection
of its own, so right before the first 1 MiB chunk `GET /system/info` must report the same model and
serial number as the session; the local checks are repeated after that request. Every later chunk checks whether a job
of the same file name runs, which another client may have started since, and ends the upload then. It also ends while the
session cannot tell: while it repairs a gap in the deltas, over a status that contradicts itself, or over a run whose job
or file is not known. Nothing else stops it, as the printer may report the upload itself. Chunks are not retried. A
client that starts the file after the check before the last chunk goes unnoticed.

A Print maps the plate type to a side of the CC2's plate, and one that is not among the six Orca knows is refused before
the upload. After the upload it waits for status 11 to clear and reads the file's details (1046), whose name and size
must be those of the file sent. Before every start (1020), after the reads below, it reads the details again, and a file
whose name, size, filaments or stored time has changed, or whose details the printer refuses, is not started. The stored
time is by the printer's clock, which may be wrong, so it is compared between those reads and not with the time of the
upload. A detail the printer never reports is not compared.

The job also reads the status and the CANVAS again before every start and compares the mapped trays with the ones the
Print dialog showed. The dialog reads them through `fetch_filament_info_for_print()`, by default the ordinary read; the
CC2 agent keeps that read for the dialog's job. The dialog maps again after each of its reads that succeeds, so only such
a read replaces the one kept, and a job that has begun keeps its own. It counts only over the connection it came over:
after a reconnect the Print is refused before the upload until the dialog reads the slots again. The trays must hold the
same, known type and colour, and the first connected module must be CANVAS 0, the one a start names. Where the session
queues 1020, its guard requires the generation, the job (an idle printer's empty job included) and
`start_allowed()` under the state mutex. It also checks the merged CANVAS status there: the used slots of a mapped
start are unchanged, and a start without a slot map still finds no connected CANVAS. Otherwise the user is asked to
remap. Before the first delta of a connection this guard cannot know of a lost change, and unlike a job command a start
does not read the status again there: what changed unseen between its reads and 1020 is missed.

A start that never reached the connection is a refusal. A start that did, without an answer, is not written again by that
job: the job polls the status for a new job of its file and otherwise reports that the start is unconfirmed. Error 1026
(no bed mesh) is the printer's refusal of the start, so it allows exactly one more, with forced leveling, after every check
above is made again.

An unconfirmed start is not safe to repeat. The job is over then, and with it the lock on the printer, so the next Print
is a new operation that nothing ties to the one before; an idle status only says that the first start has not begun yet.
The agent's message therefore asks the user to check the printer first. `PrintJob` shows it only as additional
information, under its general "Failed to send the print job. Please try again.", which is written for every agent.
What narrows the risk is the transport's deadline (see Commands), which holds for 1020 as well: a start that still
waits in Orca when its time is up is not sent later.

An upload goes to the root of the printer's storage. The agent leaves `supports_upload_directories()` at `false`, as it is
not known what the firmware does with a directory in the name, so the dialogs refuse a name with a slash. It leaves
`requires_upload_check()` at `true`: the `verify_job` probe that Print and Send begin with compares the address with the
preset's and reads `GET /system/info`, with the preset's access code, so it leaves no file on the printer.

`GET /system/info` takes the access code in the query and `PUT /upload` in the `X-Token` header: the
firmware accepts each the way Elegoo's own clients send it. Uploads follow the shared `Http` redirect
behaviour, as every other agent's requests do, so a redirect answered to the PUT can take the file and the access code to
another host; the receiver check before the first chunk does not cover that.

**Shared opt-ins.** The Device tab is shared by every printer, so it changes only for an agent that
asks; with the defaults it behaves as it does for Bambu printers. What the agent knows of itself it
says through `IPrinterAgent` methods; what depends on the latest status it says through keys
in its status messages: those of [Device panel capabilities](#device-panel-capabilities) and Orca-only ones.

- `supports_firmware_update()`, default `true`. `false` hides the Update page's update button,
  release-notes link and beta and new-version marks, and shows the firmware version the printer
  reports (`ota` module), or a dash, without "(Latest version)": Orca cannot check that printer for a
  newer firmware.
- `display_picture()`, default none. An image file the Update page shows for the printer, scaled to the
  usual box; none, or a file that does not load, keeps the picture chosen by printer type. It is an
  agent method and not a `resources/printers/*.json` descriptor, because those descriptors have other
  readers: the preset updater copies them, `json_diff::load_compatible_settings` merges a model's
  settings for its firmware version from them, and they make up the Bambu manual-IP model list.
- `display_serial(dev_id)`, default none. The device information panel shows it instead of the device
  ID, which for LAN printers is the host address; the agent returns the serial number of its live
  session. The serial number never travels in a status message because `MachineObject::parse_json`
  logs message payloads.
- `supports_fan_control()`, default `true`. `false` makes the fan popup's cards read-only: each shows
  its fan's name and speed without the toggle, speed buttons or slider, and a click sends no command
  and opens no dialog, not even an "unsupported" notice: the popup runs modally, and the non-modal
  `SecondaryCheckDialog` the Device tab shows such notices in could not be used from it. Which cards
  the popup has is a separate matter, decided by the printer's status flags as for any printer. The
  CC2 agent sends `support_aux_fan` and `support_chamber_fan` both as `true`, since the printer has
  both fans, which gives the popup the part, auxiliary and chamber fan cards before any fan has a
  reading.
- `reports_speed_percent()`, default `true`. `false` has the speed button name the printer's speed mode
  (`spd_lvl`), or show a dash while that is unknown, instead of a percent the printer never reported. The button then only
  shows the mode: a click opens no choice of speeds.
- `camera_autoplay()`, default `false`. `true` has the Device tab start the camera preview by itself
  when it shows and the agent has a camera URL, and a click on the picture stops and restarts it; a
  stop by click lasts until the view is left. Leaving the view, the printer coming back online and the
  camera coming back each let the preview start at once instead of after an earlier failure's wait.
  Failed starts are retried with a growing wait for the stream modes that play the agent's URL
  (`plays_agent_camera_url()`: `http`, `https`, `http_snapshot` and `rtsp`), which `MediaPlayCtrl::Stop()`
  handles locally. The opt-in is remembered for the camera that played, since an agent may
  turn it off together with its URL: when the stream mode leaves the local URL, that URL and a stop by
  click are forgotten, so the camera coming back plays by itself. After three failed starts in a row the preview waits
  for a click, or for one of the events above; with `liveview/auto_retry` off it waits after the first. Every refresh of the Device tab, before
  it stops at a printer that connects or is offline, compares the camera's printer with the selected one,
  so selecting another printer, from the Device tab or anywhere else, stops the camera at once.
- `supports_ams_slot_refresh()`, default `true`, shared with the other agents. The CC2 agent returns `false`: the
  CANVAS reads a spool's RFID only during a load started on the printer, and no request re-reads a slot.
- `clears_filament_path_without_tray()`, default `false`. The AMS view clears a filament path only for the
  AMS a status names, so a printer that reports no tray (`tray_now` 255) and no filament in the same
  status would leave the path of the unloaded slot drawn. `true` clears the path drawn last in that case.
- `binds_job_commands()`, default `false`. `true` binds a pause, resume or stop to the job the user saw when
  it was offered. The Stop confirmation is not modal, so the print it asks about can end, another can begin or
  another printer can be selected before the user answers, and the buttons are refreshed later than the status
  they show. `MachineObject::shown_job()` gives the device ID, the job ID and `DeviceManager`'s selection serial;
  the Device tab and the calibration pages keep it when they are refreshed, copy it when a confirmation opens and
  pass it to the command. `MachineObject::is_shown_job()` compares it with what is shown when the command is
  given: on a difference nothing is published and the confirmation closes, otherwise the message carries the
  `job_id`. The serial changes with every change of the selected printer, so a confirmation is void for good once
  another printer was selected, also when the first one is selected again and still runs the same job. A command
  given without a job, or while the printer shows none, is not published either, so a caller that does not keep
  the job cannot stop a print by mistake. `false` leaves `shown_job()` empty, and the messages and their timing are those of a Bambu printer.
- `reports_chamber_temperature()`, default `false`. `true` has `Ops::printer_status()`, which the MCP server's
  `printer_status` tool returns, give the chamber's current temperature while `support_chamber_temp_display` is set.
  Otherwise it gives only that of an X1 series printer, whatever the key says. The Device tab follows the key for every
  agent.
- Stages `ORCA_STAGE_BUSY` and `ORCA_STAGE_PAUSED` in `stg` and `stg_cur`, for a printer that says that it is busy or
  paused but not with what or why. Their numbers are far above Bambu's, and `get_stage_string()` gives them the texts
  "Busy" and "Printing Pause".
- `fetch_filament_info_for_print()`, by default `fetch_filament_info()`. The Print dialog reads the slots it maps from
  through it, so an agent that checks them before the start can tell that read from every other one (see Print and Send).
- `support_chamber_temp_display` status key (see Device panel capabilities). The CC2 agent sends it in every status,
  `true` while the printer reports a chamber temperature and `false` otherwise. It does not send
  `support_external_spool`, so the AMS view shows the external spool.
- `orca_fan_speeds_read` status key, default absent. The speed (0–255) of each fan in `fan_gear` byte
  order (part, auxiliary and chamber fan), or `null` for a fan with no reading yet; a read-only card
  shows that speed, or a dash instead of 0% for `null` or for anything but a whole number from 0 to
  255. Absent, or without an entry for a fan, the card shows the speed `DevFan` holds, as for every
  other printer. `fan_gear` packs
  three speeds into one number and has no way to say a byte is missing, so the CC2 agent sends it
  only once all three fans have a reading and carries the speeds read so far in this key, which lets
  each card show its own speed as soon as it arrives. The key is Orca's own so `DevFan` parses
  `fan_gear` the same way for every printer.
- `orca_outside_print` status key, read only from a status push, where absent reads as `false`. `true`, for
  a printer busy outside a print, has the Device tab show the stage alone, with the job name, progress,
  remaining time and layers not available and the job buttons disabled, as for an idle printer. A status
  cannot do this otherwise: `MachineObject` keeps the progress of the last print once one was reported,
  and no remaining time shows as not available in both the remaining and the end time.

`MachineObject` keeps a key a message leaves out, so the CC2 agent sends these status keys in every
status, with `false` or `null` for what has no reading: the first full status of a new connection, a
reconnect of the same session included, replaces them, while deltas within a connection keep the last
reading. `MachineObject::reset()` also clears the Orca-only ones, for another connection or agent.

## Compatibility constraints

The printer-agent boundary intentionally preserves several existing application contracts:

- Bambu-shaped JSON is still the shared command representation;
- existing network status codes are reused, with Orca-specific unsupported/capability errors added
  in the Orca-reserved range;
- `MachineObject` remains the shared device-state model;
- preset and local-machine data retain compatibility with the existing agent-selection behavior;
- Python plugins use the existing capability and pybind11 registration system.

The agent abstraction is therefore responsible for containing vendor differences, not for pretending
that all vendor protocols are identical. The planned Orca JSON dialect is the protocol-neutral command
model for the `DeviceManager`/agent boundary. Once it is introduced, Bambu-specific translation remains
inside the Bambu agent and the Orca agent's v1 sink adapter can be removed as a self-contained cleanup.

## Main implementation locations

- [`IPrinterAgent`](../../src/slic3r/Utils/IPrinterAgent.hpp) — printer-agent contract and generic command defaults
- [`ICloudServiceAgent`](../../src/slic3r/Utils/ICloudServiceAgent.hpp) — cloud service and per-device
  cloud camera contract
- [`NetworkAgent`](../../src/slic3r/Utils/NetworkAgent.hpp) — façade and dispatch between active agents
- [`NetworkAgentFactory`](../../src/slic3r/Utils/NetworkAgentFactory.hpp) — built-in and Python agent registry
- [`FilamentSync`](../../src/slic3r/Utils/FilamentSync.hpp) — vendor-neutral AMS document builder and filament
  preset matcher for pull agents
- [`DeviceManager`](../../src/slic3r/GUI/DeviceCore/DevManager.cpp) — device ownership, filtering, and
  stale-response checks
- [`PrinterAgentPluginCapability`](../../src/slic3r/plugin/pluginTypes/printerAgent/PrinterAgentPluginCapability.cpp)
  — Python bindings
- [`MediaPlayCtrl`](../../src/slic3r/GUI/MediaPlayCtrl.cpp) — camera backend selection and playback lifecycle
- [`ElegooCC2PrinterAgent`](../../src/slic3r/Utils/ElegooCC2PrinterAgent.cpp) — Elegoo CC2 agent: CANVAS reads,
  commands, and the Print and Send jobs
- [`ElegooCC2Session`](../../src/slic3r/Utils/ElegooCC2Session.hpp) — persistent CC2 connection, generation and
  write-time guards
- [`ElegooCC2Status`](../../src/slic3r/Utils/ElegooCC2Status.hpp) — CC2 status model rendered as `push_status`
- [`ElegooCC2Start`](../../src/slic3r/Utils/ElegooCC2Start.hpp) and [`ElegooCC2Upload`](../../src/slic3r/Utils/ElegooCC2Upload.hpp)
  — start parameters and slot checks, chunked upload
- [`PrinterAgentJob`](../../src/slic3r/Utils/PrinterAgentJob.hpp) — vendor-neutral parts of a Print or Send: the plate's
  G-code, the file name, the AMS mapping and the `verify_job` probe
