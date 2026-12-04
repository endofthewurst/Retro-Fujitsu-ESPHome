# Features and Home Assistant entities

> Moved out of the README on 3 Nov 2026 when it was restructured. Some passages carry dated update notes from earlier in the project. Where this page and the code disagree, the code wins.

## Features

### Confirmed and working
- **State decode** — Power, Mode, Target Temperature (all modes, including HEAT/AUTO),
  **Fan Speed**, current (room) temperature, and Economy mode all read correctly off the
  bus and published to Home Assistant as a climate entity (plus dedicated diagnostic
  sensors/entities for several of them).
- **Fan Speed** — decoded and live-confirmed: Auto=0, Low=2, Medium=3, High=4 (Quiet=1
  inferred from enum spacing, not independently button-tested). Exposed both via the
  climate entity's `fan_mode` and a dedicated HA `select` entity.
- **Control from Home Assistant** — power, mode, target temperature, fan speed, and
  Economy mode have all been exercised live via the HA API against the real unit, gated
  behind an "Aircon Control Enabled" switch that is **on by default** (restored on every boot);
  turn it off at any time from HA or the web UI to drop back to read-only monitoring. See
  `state-of-play.md`'s "4A" sessions for the live-confirmation history of each field.
- **Diagnostic sensors** — IP address, WiFi signal strength, uptime, free heap, bus
  status/alive, status LED pattern.
- **Control Sensor** (fw 4A.14) — which thermistor the unit is controlling to: **Wired Remote**
  (Thermo Sensor icon shown) or **Air Handler** (icon off; the label is the
  `control_sensor_off_label` substitution, for installs with the optional remote sensor fitted
  in its place), or **Unknown** before the first frame / while the bus is down. Derived from the
  **Thermo Sensor Icon** binary sensor (byte 5 bit 7 of the frame addressed to us,
  live-confirmed 28 Oct 2026), which is kept in Diagnostic for history and automations.
- **Use Air Handler Sensor** (fw 4A.14) — one-shot button that switches the unit to the air
  handler's thermistor (~2 s). There is **no** "use room sensor" command: only the wired
  remote's own Thermo Sensor button can select the room sensor. See
  [issue #6](https://github.com/endofthewurst/Retro-Fujitsu-ESPHome/issues/6) for why, and for
  what this means for RoomMind or other external thermostat control.
- **Swing Icon** — read-only On/Off for the swing icon (byte 5 bit 2). Matches the wired
  remote's icon while the unit is running; with the unit off/standby the remote hides the icon
  but the entity still reads On (known quirk, tested 28 Oct 2026).
- **Defrost Active** — binary sensor from byte 2 bit 3 of the frame not addressed to us
  (fw 4A.10); identified on one live defrost cycle, a second is still to do.
- **Sync and attribution** — In Sync / Sync Mismatch / Out of Sync Since (requested vs actual
  state) and Last Change Source / Detail (who changed what: HA, Human or Boot).
- **Tidy Home Assistant page** — entities grouped as Controls / Sensors / Diagnostic with
  nothing in "Configuration" (see [Home Assistant](#home-assistant)).
- **Status LED** — Visual feedback on the ESP32 board (GPIO2); read-only diagnostic, not
  a controllable entity.
- **Web interface** — ESPHome's built-in web server for local access.
- **Non-invasive installation** — connects as a secondary (slave) controller; the existing
  wired controller keeps working normally, with no modification to the heat pump or the controller.

### Experimental / in progress
- **Selecting the room sensor from HA** — not possible from a secondary controller (10 reply
  variants tried, 4A.11 and 4A.14-exp1). Documented as a limitation in
  [issue #6](https://github.com/endofthewurst/Retro-Fujitsu-ESPHome/issues/6); the only route is
  pressing the wired remote's button (physically, or with a button pusher/relay).
- **Defrost / oil recovery detection** — Defrost Active exists but rests on one live cycle;
  whether Oil Recovery sets the same bit is untested. See the Roadmap below.
- **OTA updates** — works, with one caveat: native ESPHome OTA fails if `logger: level:
  VERBOSE` is set (use the curl route below instead in that case).

### Climate Controls (see status above for what's actually reliable today)
| Control | Options | Status |
|---------|---------|--------|
| Power | On / Off | Decoded and control both live-confirmed |
| Mode | Auto (shown in HA as Heat/Cool), Cool, Heat, Dry, Fan Only | Decoded and control both live-confirmed |
| Target Temperature | 16°C – 30°C | Decoded and control both live-confirmed, all modes including HEAT/AUTO |
| Fan Speed | Auto, Low, Medium, High (Quiet optional, off by default) | Decoded and live-confirmed; exposed via a dedicated select entity |
| Economy | On / Off | Decoded and control both live-confirmed, both as a climate preset and a standalone switch |

> **Quiet fan speed is off by default.** On the tested ART30LUAK with its AR-3TA3 / UTB-TUB wired controller it does not work: the
> indoor unit briefly obeys it, then the wired controller (which has no Quiet state) overwrites
> it with High a second later, so the display shows High while the fan runs at Low. Quiet also
> cannot be selected from the wired remote. If your unit supports Quiet, set
> `quiet_fan_mode: true` on the `climate:` block in `retrofujitsu.yaml` and add `- "Quiet"` to
> the Fan Speed select.

### Sensors
| Sensor | Description | Status |
|--------|-------------|--------|
| Target Temperature | Current setpoint | Working, all modes including HEAT/AUTO |
| Current Temperature | Room temperature (wired controller's own thermistor) | Working — see Protocol |
| Fan Speed | Auto/Low/Medium/High (Quiet optional) | Working |
| Economy | On/Off | Working, decoded and controllable |
| Thermo Sensor Icon | Wired controller is using its own sensor | Working, live-confirmed 28 Oct 2026; read-only (two-way control is a future task) |
| Swing Icon | Wired remote's swing icon (On/Off) | Working while the unit is running; reads On when off/standby (known quirk) |
| Defrost Active | Defrost / oil-recovery icon | Working (fw 4A.10), from one live cycle |
| In Sync / Sync Mismatch / Out of Sync Since | Requested vs actual unit state | Working |
| Last Change Source / Detail | Who last changed the state (HA / Human / Boot) and what changed | Working (fw 4A.12a) |
| Raw Frame To Us / Other | Last raw frame addressed to us / to others (diagnostic) | Working (fw 4A.9) |
| WiFi Signal | RSSI in dBm | Working |
| IP Address | Device IP on local network | Working |
| Uptime | Time since last reboot | Working |
| Free Heap | ESP32 memory (for diagnostics) | Working |

---


## LED Status Indicators

The onboard LED (GPIO2) shows the current status:

| Pattern | Meaning |
|---------|---------|
| 3 quick flashes | Boot sequence |
| Single flash every 2s | WiFi connected |
| Slow blink (500ms/1500ms) | WiFi OK, waiting for HA |
| Medium blink (300ms/700ms) | HA disconnected |
| Fast blink (200ms/200ms) | WiFi error |

---

## Home Assistant

Once connected, the **Aircon** device appears in Home Assistant. Entity IDs are prefixed
with the device name (`aircon`), e.g.:

```yaml
type: thermostat
entity: climate.aircon_fujitsu_heat_pump
```

### Device page layout

The **Aircon** device page is grouped as **Controls / Sensors / Diagnostic**. Home Assistant
builds these groups from each entity's `entity_category` (custom groups are not possible), and
the firmware never uses `config`, so there is no "Configuration" group.

| Group | Entities |
|---|---|
| Controls | Fujitsu Heat Pump (climate), Fan Speed, Economy Mode, Aircon Control Enabled, Use Air Handler Sensor |
| Sensors | Control Sensor, Room Temp, Swing Icon, Defrost Active, In Sync, Sync Mismatch, Out of Sync Since, Last Change Source, Last Change Detail |
| Diagnostic | Firmware Version, Uptime, Uptime Seconds, Thermo Sensor Icon, Bus Alive, Bus Status, Raw Frame To Us / Other, Setpoint, Restart, Safe Mode Boot, Status, Status LED Pattern, ESPHome Version, GitHub Repository, Free Heap Memory, WiFi Signal / SSID, IP / MAC Address |

Fw 4A.14 changes: **Fujitsu Auto is reported to HA as `heat_cool`, not `auto`.** HA treats
`auto` as "the device picks its own setpoint" and hides the target temperature on the thermostat
card; `heat_cool` ("heat or cool automatically to my setpoint") is what Fujitsu Auto actually
does, so the card now shows and sets the target in Auto like any other mode. Automations or
RoomMind settings that used mode `auto` must use `heat_cool`. Because of this the Set Temperature
number entity (a workaround for the hidden target) is removed. Thermo Sensor Experiment and Thermo Sensor Write Test removed (replaced by
the Use Air Handler Sensor button); Restart is a button instead of a switch; Free Heap Memory is
in kB; "Uptime" is now readable text ("5h 47m") and the numeric one is "Uptime Seconds"; Sync
Mismatch / Out of Sync Since / Last Change Detail read "None" instead of an empty string (update
any automation that tested for `""`).

### Local web page

Since fw 4A.14 the ESP32's own web page (`web_server` version 3) is grouped too:

| Section | Entities, in order |
|---|---|
| Controls | Aircon Control Enabled, Fujitsu Heat Pump, Fan Speed, Economy Mode, Use Air Handler Sensor |
| Status | Control Sensor, Room Temp, Setpoint, Defrost Active, Swing Icon, In Sync, Sync Mismatch, Out of Sync Since, Last Change Source, Last Change Detail, Bus Alive, Bus Status |
| Diagnostics | Firmware Version, Uptime, WiFi Signal, Free Heap Memory, Status LED Pattern, Status, IP Address, WiFi SSID, MAC Address, ESPHome Version, GitHub Repository, Thermo Sensor Icon, Raw Frame To Us / Other, Uptime Seconds, Restart, Safe Mode Boot |

The section is named "Diagnostics" because a group named "Diagnostic" clashes with the page's
built-in Diagnostic category and is shown first whatever its weight. The earlier reason for staying on
version 2 (v3 only showed entities that republished after the page loaded) no longer applies on
ESPHome 2026.10.1: the board sends every entity's state when the page connects.

---
