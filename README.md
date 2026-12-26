# Tote Inbound - Tote Filling Control System

Embedded automatic control system for filling totes with water and ice, with integration to Marel M2200 scale and communication with Silo Stir system for ice dispensing control.

## 📋 General Description

This system controls the automated process of filling totes (containers) with precise amounts of water and ice. The system:

- **Controls sequential filling** of water and ice through a state machine
- **Communicates with a Marel M2200 scale** via Ethernet for real-time weight measurements
- **Sends DOT commands to the Silo Stir machine** to control ice dispensing
- **Records data** for each tote (ID, water weight, ice weight, tote weight) for database submission
- **Provides web interface** for remote monitoring and control via WiFi
- **Supports manual control** through physical buttons and serial commands

## 🏭 System Architecture

### Hardware

- **Microcontroller**: ESP32 (EdgeBox ESP-100)
- **Scale**: Marel M2200 (Ethernet Communication)
- **Silo Stir Interface**: DOT commands for ice control
- **Digital Inputs** (4):
  - `DI_0`: START Button
  - `DI_1`: STOP Button
  - `DI_2`: MANUAL WATER Button
  - `DI_3`: MANUAL ICE Button
  
- **Digital Outputs** (3):
  - `DO_0`: Ice pump control (START)
  - `DO_1`: Ice pump control (STOP)
  - `DO_2`: Water pump control

### Software

- **Framework**: Arduino/PlatformIO
- **Communication**: WiFi (AsyncWebServer + WebSockets), Ethernet (Marel)
- **Scheduler**: TaskScheduler for asynchronous tasks
- **OTA**: Over-The-Air update enabled

## 🔄 State Machine

### Controller States (ControllerState)

```dot
digraph ControllerStates {
    rankdir=LR;
    node [shape=box, style=rounded];
    
    IDLE [label="IDLE\n(Waiting for start)", style="rounded,filled", fillcolor="#e1f5e1"];
    WATER_FILLING [label="WATER_FILLING\n(Filling water)", style="rounded,filled", fillcolor="#e3f2fd"];
    ICE_FILLING [label="ICE_FILLING\n(Filling ice)", style="rounded,filled", fillcolor="#fff3e0"];
    TOTE_READY [label="TOTE_READY\n(Tote complete)", style="rounded,filled", fillcolor="#f3e5f5"];
    
    IDLE -> ICE_FILLING [label="START pressed\n& weight valid"];
    ICE_FILLING -> WATER_FILLING [label="Ice target reached\npredictive stop + settling"];
    WATER_FILLING -> TOTE_READY [label="Water target reached\nsettling complete"];
    TOTE_READY -> IDLE [label="Tote ID confirmed\n& data sent"];
    
    WATER_FILLING -> IDLE [label="STOP pressed", color=red];
    ICE_FILLING -> IDLE [label="STOP pressed", color=red];
    TOTE_READY -> IDLE [label="STOP pressed", color=red];
}
```

### Tote States (ToteState) - New Implementation

```dot
digraph ToteStates {
    rankdir=TB;
    node [shape=box, style=rounded];
    
    IDLE [label="IDLE\n(System at rest)", style="rounded,filled", fillcolor="#e8e8e8"];
    DISPENSING_ICE [label="DISPENSING_ICE\n(Dispensing ice\nDOT Command to Silo)", style="rounded,filled", fillcolor="#b2ebf2"];
    SETTLING_ICE [label="SETTLING_ICE\n(Residual ice/scale settling)", style="rounded,filled", fillcolor="#d1f2eb"];
    DISPENSING_WATER [label="DISPENSING_WATER\n(Dispensing water)", style="rounded,filled", fillcolor="#b3e5fc"];
    SETTLING_WATER [label="SETTLING_WATER\n(Water/scale settling)", style="rounded,filled", fillcolor="#d6eaf8"];
    WAITING_TOTE_ID [label="WAITING_TOTE_ID\n(Waiting for ID)", style="rounded,filled", fillcolor="#ffe0b2"];
    PAUSED [label="PAUSED\n(Operator correction)", style="rounded,filled", fillcolor="#e1bee7"];
    COMPLETED [label="COMPLETED\n(Sending to DB)", style="rounded,filled", fillcolor="#c8e6c9"];
    CANCELED [label="CANCELED\n(Process canceled)", style="rounded,filled", fillcolor="#ffccbc"];
    ERROR [label="ERROR\n(System error)", style="rounded,filled", fillcolor="#ffcdd2"];
    
    IDLE -> DISPENSING_ICE [label="START command\nweight valid"];
    DISPENSING_ICE -> SETTLING_ICE [label="Predictive ice stop"];
    SETTLING_ICE -> DISPENSING_WATER [label="Final ice saved"];
    DISPENSING_WATER -> SETTLING_WATER [label="Water target reached"];
    SETTLING_WATER -> WAITING_TOTE_ID [label="Final water saved"];
    WAITING_TOTE_ID -> COMPLETED [label="ID from camera (read early\nor now) or via Web"];
    COMPLETED -> IDLE [label="Data sent to DB\nSystem restarted"];
    
    DISPENSING_WATER -> CANCELED [label="STOP pressed", color=red];
    DISPENSING_ICE -> CANCELED [label="STOP pressed", color=red];
    SETTLING_WATER -> CANCELED [label="STOP pressed", color=red];
    SETTLING_ICE -> CANCELED [label="STOP pressed", color=red];
    CANCELED -> IDLE [label="System cleaned"];

    DISPENSING_WATER -> PAUSED [label="START pressed"];
    DISPENSING_ICE -> PAUSED [label="START pressed"];
    PAUSED -> DISPENSING_WATER [label="START pressed\nresume water"];
    PAUSED -> DISPENSING_ICE [label="START pressed\nresume ice"];
    
    DISPENSING_WATER -> ERROR [label="Error detected", color=red];
    DISPENSING_ICE -> ERROR [label="Error detected", color=red];
    ERROR -> IDLE [label="Error resolved\nManual intervention"];
}
```

## 📊 Process Flow

```dot
digraph ProcessFlow {
    rankdir=TB;
    node [shape=box, style=rounded];
    
    start [label="Start", shape=ellipse, style=filled, fillcolor="#4CAF50"];
    check_weight [label="Check weight\n(>5kg)", shape=diamond];
    save_tote [label="Save tote weight\nApply TARE"];
    ice_start [label="Send DOT START command\nto Silo Stir"];
    fill_ice [label="Dispense ice by weight\npredictive stop threshold"];
    ice_stop [label="Send DOT STOP command\nto Silo Stir"];
    settle_ice [label="Wait DISPENSE_SETTLING_MS\nmeasure final ice"];
    tare_water [label="Apply TARE after ice"];
    fill_water [label="Activate water pump\nuntil water target"];
    stop_water [label="Stop water pump"];
    settle_water [label="Wait DISPENSE_SETTLING_MS\nmeasure final water"];
    wait_id [label="Wait for tote ID\n(web interface)"];
    send_db [label="Send data to DB:\n- Tote ID\n- Tote weight\n- Water weight\n- Ice weight\n- Total weight"];
    reset [label="Reset system\nApply TARE"];
    end [label="End", shape=ellipse, style=filled, fillcolor="#f44336"];
    
    start -> check_weight;
    check_weight -> save_tote [label="Valid weight"];
    check_weight -> start [label="Weight < 5kg", color=red];
    save_tote -> ice_start;
    ice_start -> fill_ice;
    fill_ice -> ice_stop;
    ice_stop -> settle_ice;
    settle_ice -> tare_water;
    tare_water -> fill_water;
    fill_water -> stop_water;
    stop_water -> settle_water;
    settle_water -> wait_id;
    wait_id -> send_db;
    send_db -> reset;
    reset -> end;
}
```

## 🔌 Silo Stir Communication

The system communicates with the Silo Stir machine using **DOT commands** to control ice dispensing:

### DOT Command Protocol

- **START ICE**: 200ms pulse on `DO_0` (ICE_PUMP HIGH → LOW)
  - Starts ice dispensing from Silo Stir
  
- **STOP ICE**: 200ms pulse on `DO_1` (ICE_STOP HIGH → LOW)
  - Stops ice dispensing from Silo Stir

### Control Sequence

```
1. System enters `DISPENSING_ICE`
2. Sends START command → Silo Stir begins dispensing
3. Monitors Marel weight and requests STOP when `current_ice + expected_tail >= target_ice`
4. Sends STOP command → Silo Stir stops dispensing
5. Waits `DISPENSE_SETTLING_MS` so residual ice can fall
6. Measures final ice weight and updates the learned tail estimate
```

### Predictive Ice Compensation

The auger keeps dropping ice after the STOP pulse. To compensate, the firmware stops before the target:

```text
stop_threshold = target_ice_kg - expected_ice_tail_kg
```

`expected_ice_tail_kg` starts at `ICE_TAIL_KG_DEFAULT` and is persisted in NVS as `ice_tail`. After each tote, the firmware compares the weight at STOP request with the settled final weight and updates the estimate with `ICE_TAIL_LEARN_ALPHA`.

## 📡 Marel M2200 Scale Integration

### Communication Protocol

The system communicates with the Marel M2200 scale via **Ethernet TCP/IP** using proprietary commands:

#### Available Commands

| Command | Format | Description | Example |
|---------|---------|-------------|---------|
| **READ** | `.R<ID>:<dimension>\n` | Reads model value | `.R85:2\n` (weight) |
| **WRITE** | `.W<ID>:<value>\n` | Writes value | `.W113:0.00\n` (tare) |

#### Model IDs

- **WEIGHT_ID (85)**: Current weight reading
- **TARE_ID (113)**: Tare configuration

#### Response Example

```
Command: .R85:2\n
Response: .D.85.2:76.40kg
Parsed: 76.40
```

### Network Configuration

```cpp
Server IP: 192.168.1.7
Server Port: 5200
Client IP: 192.168.1.29
MAC Address: DE:AD:BE:EF:FE:ED
```

## 💾 Data Structure

### `tote_data` Structure

```cpp
typedef struct {
  char id[32];              // Unique tote ID
  float water_kg;           // Settled inbound water weight (kg)
  float ice_kg;             // Settled inbound ice weight (kg)
  float tote_kg;            // Initial tote weight (kg)
  float raw_kg;             // Current total weight (kg)
  float initial_weight;     // Initial weight before dispensing
} tote_data;
```

### Data Sent to Database

When completing a cycle, the system collects and prepares the following data for database submission:

- **Tote ID**: read by the camera QR reader (during ice, water or at the end), or scanned/typed on the station page
- **Empty Tote Weight**: Measured at process start
- **Water Weight**: Settled water weight after `SETTLING_WATER`
- **Ice Weight**: Settled ice weight after `SETTLING_ICE`
- **Total Weight**: Sum of all components
- **Timestamp**: Record date and time (future)

## 🌐 Web Interface

### Features

1. **Real-Time Monitoring**
   - Current weight display via WebSocket
   - Update every 200ms (if changes)
   - Process status

2. **Tote ID Input**
   - Input field for unique ID
   - Validation (max. 32 characters)
   - Visual confirmation

3. **Remote Control** (future)
   - Virtual START/STOP buttons
   - Manual pump control
   - State visualization

### WiFi Configuration

- Network: **CFPP-Iot** (`U_SSID` / `U_PASS` in `include/config.h`), station IP `192.168.100.21`.
- Backend: `BACKEND_HOST` `10.20.30.100` — REST on port 3000, WebSocket on port 3001.
- Hostname / mDNS: `tote-inbound`.
- WiFi modem sleep is **off** (`WIFI_PS_NONE`) since `net-2.0.3`: it cut the ping to the station from ~190 ms to ~70 ms and made OTA reliable.

### Endpoints

- `/`: Main page
- `/ws`: WebSocket for real-time data
- `/settings`, `/update_settings`: dispensing settings
- `POST /update`: firmware upload (HTTP basic auth, `www_username` / `www_password` in `config.h`) — see *OTA Updates*
- `POST /reset`: restart the board (basic auth)
- ArduinoOTA: port 3232 (unreliable on the plant WiFi, prefer `POST /update`)

## 📶 Network, backend link and BLE reader (`net-2.0.x`)

Since November 2026 (current firmware **`net-2.0.10`**, `FW_NET_VERSION` in `config.h`, on the inbound since 2026-12-26) nothing that talks to the network can block the machine. The control loop (core 1: scale, pumps, buttons, lamps) only exchanges queues and flags with three tasks on core 0:

| Task | Does |
|---|---|
| `net` (`NetLink`) | WiFi supervision (non-blocking reconnect, driver reset as last resort), OTA, the backend WebSocket, and a **heartbeat every 15 s** with diagnostics |
| `http` (`NetLink`) | Tote ID validation and the **Outbox** |
| `bleqr` (`BLEQRClient`) | The link to the camera QR reader (`QR-Reader`, Raspberry Pi running `Rspi_QR_BLE`) |

### Outbox (records are not lost when the network is down)

Every `POST`/`PUT` for the backend goes into a persistent FIFO in NVS (24 items, survives a reboot). The `http` task sends the oldest one:

- **2xx** → sent (`outbox_ok` event).
- **No answer, 5xx, 408 or 429** → retried with backoff from 2 s doubling up to 60 s (`outbox_retry`).
- **Any other 4xx** → the backend refused the record: it is **dropped** and reported as `outbox_rejected` (also shown as an error on the station page). The record is **not saved** — check the event text for the reason (e.g. `water_kg must be a non-negative integer`).
- When the Outbox is full the oldest item is dropped and counted in `outbox_lost`.

### Diagnostics on the backend

The heartbeat carries firmware version, uptime, WiFi (RSSI, channel, BSSID, power-save, drops and reason), WebSocket counters, BLE state (`ble`, `ble_step`, `ble_ups`, `ble_drops`, `ble_reason`, `ble_addr` = stored reader address, `ble_rx_ms`), Outbox size/lost, heap and task stacks, and the last reset reason. Events (`boot`, `wifi_up`, `ws_up/down`, `ble_up/down`, `ble_scan_found`, `ble_scan_none`, `ble_connect_failed`, `ble_setup_failed`, `outbox_*`, …) are sent as `net_event`. Both are visible at:

```bash
curl http://10.20.30.100:3000/api/stations/health
```

### BLE reader link

- The station remembers the address of the last reader it connected to (NVS namespace `bleqr`) and tries it first. A connect attempt waits up to **33 s**, longer than Bluedroid's own 30 s timeout: giving up earlier (as before `net-2.0.9`) left the connection request uncancelled in the radio and every later attempt failed at once with `0x85`.
- If nobody answers at that address, or after 3 failed attempts, it **scans for 15 s** (50 % duty) by name `QR-Reader` / service UUID, connects to what it finds and stores the new address. So replacing the reader Pi needs no change on the station (verified 2026-11-25 when `cam-inbound` moved from a Pi Zero 2 W to a Pi 3B+).
- Service discovery has its own 8 s timeout; once subscribed the station sends `PING` every 5 s and the reader answers `PONG`; 15 s of silence means the link is dead and it reconnects. Measured: back online 12–14 s after the reader service restarts.

### Tote ID from the camera (`net-2.0.10`)

The station asks the camera reader for the tote ID up to **three times per cycle**, instead of only at the end:

| When | How |
|---|---|
| 1. While the **ice** pours (`DISPENSING_ICE`) | One `GET`, as soon as the reader is connected in that phase |
| 2. While the **water** pours (`DISPENSING_WATER`) | One `GET`, only if the first one did not get the ID |
| 3. At **`WAITING_TOTE_ID`** | As before: a `GET` every 3 s until the ID arrives (camera, phone or typed) |

- An ID read during ice or water (or while settling or paused) is kept, sent to the station page at once (`tote_validated`, so the phone shows the tote), and reported as the event **`qr_early id=… at=<state>`** in `GET /api/stations/health`.
- The cycle order does not change: ice and water are still measured and saved first. When the cycle reaches `WAITING_TOTE_ID` with an ID already read, it completes straight away, so the station no longer waits there.
- The camera only hands over a code it saw in the last 5 s (`QR_FRESH_MS` on the reader). If the tote label is not in view when the ice starts, the first attempt answers `NO_QR` and the water attempt or the final wait picks it up.
- START (new cycle), STOP and a cancel clear an early ID, so it never passes to the next tote.
- **Known case:** after a STOP, if the canceled cycle had already read the ID and the tote is not moved, the reader will not hand the same code out again until the label has been out of view for ~1.2 s (`QR_DISAPPEAR_RESET_MS`). The next cycle then waits at `WAITING_TOTE_ID`: turn or move the tote briefly, or type the ID on the phone.

### Self-restarts

Only while the station is `IDLE` (never mid-cycle) and after 2 min of uptime. The reason is saved and reported at the next boot (`boot reset=software why=…`):

| Reason | When |
|---|---|
| `ble_down_150s` | Reader link down > 150 s (only after 8 min of uptime, in case the reader is simply off) |
| `ble_task_stuck@<step>` | BLE task did not tick for 45 s |
| `net_task_stuck` / `http_task_stuck` | Network task silent for 120 s / 180 s |
| `wifi_down_15min` | WiFi down for 15 min |

## 🔧 Installation and Configuration

### Prerequisites

- ⚠️ **Git** installed
- ⚠️ **PlatformIO** installed (VS Code extension or CLI)
- The platform is **pinned** in `platformio.ini` to pioarduino `54.03.20` (Arduino-ESP32 3.2.0, ESP-IDF 5.4.1), downloaded on the first build. Do not unpin it: from Arduino 3.3.x the ESP32-S3 libraries only ship NimBLE, and `BLEQRClient` uses the Bluedroid GATT client (`esp_gattc_api.h`), so the build fails (seen 2026-12-26).
- ESP32 toolchain configured

### Installation Steps

1. **Clone the repository**
```bash
git clone https://github.com/ayam-brand-IOT/Water_ice.git
cd Water_ice
git checkout new_structure
```

2. **Open in PlatformIO**
```bash
code .
```

3. **Configure parameters in `include/config.h`**
   - WiFi credentials
   - Marel scale IP
   - Process parameters

4. **Compile and upload**
```bash
pio run -t upload
```

5. **Monitor Serial**
```bash
pio device monitor -b 115200
```

### Network Configuration

Edit `include/config.h`:

```cpp
// WiFi
#define U_SSID "YOUR_SSID"
#define U_PASS "YOUR_PASSWORD"

// Marel M2200
#define SERVER_IP "192.168.1.7"
#define SERVER_PORT 5200
#define CLIENT_IP {192, 168, 1, 29}
```

## 🎮 System Usage

### Automatic Mode

1. Place empty tote on scale
2. Verify weight is > 5kg
3. Press **START** (physical button or serial command `1`)
4. System will automatically execute:
   - Ice dispensing with Silo Stir command and predictive stop (Stage 1)
   - Ice settling and final ice measurement
   - Water filling by weight (Stage 2)
   - Water settling and final water measurement
   - Tote ID: asked to the camera while the ice and the water pour; if neither got it, the station waits for it at the end (Stage 3)
5. If the station is waiting for the ID: let the camera read the label, or scan or type it on the phone
6. System will send data to DB and return to IDLE

### Pause / Resume

- Press **START** while in `DISPENSING_ICE` or `DISPENSING_WATER` to pause the active dispenser.
- Press **START** again while in `PAUSED` to resume the same dispenser and continue from the current weight.
- START does not pause during `SETTLING_ICE`, `SETTLING_WATER`, `WAITING_TOTE_ID`, `COMPLETED`, `CANCELED`, or `ERROR`.
- STOP still cancels the active cycle and returns the system to `IDLE` after cleanup.

### Manual Mode

- **Manual Water**: Press `DI_2` button or send `3` via serial (5 seconds)
- **Manual Ice**: Press `DI_3` button or send `2` via serial (5 seconds)
- **Stop**: Press `DI_1` button or send `0` via serial

### Serial Commands

Send numbers via Serial at 115200 baud:

| Command | Action |
|---------|--------|
| `0` | STOP |
| `1` | START / pause / resume |
| `2` | Manual Ice (5s) |
| `3` | Manual Water (5s) |

## 📁 Project Structure

```
tote_inbound/
├── include/
│   ├── config.h              # General system configuration
│   └── Types.h               # Structure and enum definitions
├── lib/
│   ├── DISPLAY/              # Display library (not currently used)
│   └── SD/                   # SD library (not currently used)
├── src/
│   ├── main.cpp              # Main loop, state logic and health-check restarts
│   ├── NetLink.cpp / .h      # Network tasks: WiFi, WebSocket, heartbeat, HTTP + Outbox
│   ├── Outbox.cpp / .h       # Persistent FIFO (NVS) of backend POST/PUT requests
│   ├── BLEQRClient.cpp / .h  # BLE link to the camera QR reader (own task)
│   ├── websocket_client.cpp  # Backend WebSocket (queued sends, any task)
│   ├── Settings.cpp / .h     # NVS-persisted dispensing settings
│   ├── Debug.h               # Per-module serial logging switches
│   ├── main.h                # Main function declarations
│   ├── IceCompensation.cpp   # Predictive ice stop and tail learning
│   ├── IceCompensation.h     # Ice compensation API
│   ├── marel.cpp             # Marel M2200 client
│   ├── marel.h               # Marel client header
│   ├── Stage.cpp             # Stage implementation
│   ├── Stage.h               # Stage class for phase management
│   └── hardware/
│       ├── Controller.cpp    # Main hardware controller
│       ├── Controller.h      # Controller header
│       ├── WIFI.cpp          # WiFi and WebServer management
│       ├── WIFI.h            # WiFi header
│       └── resources/
│           ├── WebFiles.cpp  # Embedded HTML/CSS/JS files
│           └── WebFiles.h    # Web resources header
├── platformio.ini            # PlatformIO configuration
└── README.md                 # This file
```

## 🔍 Debugging

### Debug Messages

The system prints detailed messages via Serial:

```
[Controller]: State changed from 0 to 1
[Stage]: Current step: 1
Raw Weight: 76.40
Parsed Weight: 76.40
Stage 1 Filling Water
Water: 15 kg
Water filling completed
```

### Real-Time Weight Monitoring

Connect to WebSocket at `ws://tote-inbound.local/ws` to receive weight updates:

```json
{
  "type": "weight",
  "value": 76.40
}
```

## 🚀 OTA Updates

Upload over HTTP, **only while the station is `IDLE`** (check `GET /api/stations/health` or the station page), one attempt at a time:

```bash
pio run -e edgebox-esp-100        # build
curl -u admin:<www_password> -H "Expect:" -F "firmware=@.pio/build/edgebox-esp-100/firmware.bin;type=application/octet-stream" http://192.168.100.21/update
```

- From off site, copy the `.bin` to a machine on CFPP-Iot (the `ffa-station` Pi, through remote.it) and run the `curl` there. `net-2.0.10` went in that way on 2026-12-26: 1.8 MB in 40 s.
- A failed `pio run` deletes the previous `firmware.bin`: copy a known-good one aside before rebuilding.

- It answers `OK` when the image was written (since `net-2.0.3` it reports a failed write instead of a false `OK`), then reboots. Takes ~45–120 s on the plant WiFi.
- `curl: (55) Send failure: Broken pipe` means the upload was cut and nothing was written: the station keeps the old firmware. Retry once.
- Confirm with the `fw` field in `GET /api/stations/health` after the reboot.
- If it keeps failing, flash by USB: `pio run -e edgebox-esp-100 -t upload`.
- ArduinoOTA / espota (`pio run -t upload --upload-port tote-inbound.local`, port 3232) still works on a good network but timed out repeatedly on the plant WiFi.

## 📊 Future Implementations

### Database

- [x] Implement HTTP client for data submission
- [ ] Add RTC timestamp
- [x] Implement data queue in case of connection loss (Outbox, `net-2.0.x`)
- [ ] Historical visualization dashboard

### ToteState Improvements

- [x] Complete `handleToteState()` implementation
- [x] Add settling states for ice and water
- [x] Add START pause/resume during dispensing states
- [ ] Add specific error handling
- [ ] Implement timeouts per state

### Silo Stir Control

- [ ] Add DOT command reception confirmation
- [ ] Implement Silo status feedback
- [x] Predictive ice stop compensation with learned residual tail
- [ ] Variable ice flow control

## 🤝 Contributions

This project is part of the plant processing automation system.

**Developer**: ayam-brand-IOT  
**Repository**: Water_ice  
**Current Branch**: new_structure

## 📝 Additional Notes

- The system uses **TaskScheduler** to avoid blocking delays
- WiFi communications run on a **separate Core** (Core 0)
- Marel scale requires **stable Ethernet connection**
- DOT commands to Silo Stir are **200ms pulses**
- The system records **automatic tare** between stages for precise measurements
- Ice and water final values are recorded after `DISPENSE_SETTLING_MS`, not immediately at pump stop
- The learned ice residual tail is persisted in NVS as `ice_tail`

## � Visual Indicators

Two LED indicators (DO_0 and DO_1) provide real-time status without needing a serial monitor:

### INDICATOR_1 (DO_0) — System state

| Pattern | State |
|---|---|
| OFF | `IDLE` — waiting for tote |
| Fast blink (500 ms) | `DISPENSING_ICE` / `DISPENSING_WATER` — process active |
| Medium blink (1 s) | `SETTLING_ICE` / `SETTLING_WATER` — pump off, weight settling |
| Short flash | `PAUSED` — dispenser stopped, START resumes |
| Slow blink (1 s) | `WAITING_TOTE_ID` — waiting for QR scan |
| ON solid | `COMPLETED` — tote done |
| Triple flash + 2 s OFF (5 s cycle) | `CANCELED` / `ERROR` — intervention required |

### INDICATOR_2 (DO_1) — BLE QR reader state

| Pattern | State |
|---|---|
| ON solid | `CONNECTED` — QR-Reader ready |
| Slow blink (1 s) | `SCANNING` / `CONNECTING` / `LOST` — searching |
| OFF | `IDLE` (not yet initialized) |

Both indicators are driven by a non-blocking `indicator_task` (TaskScheduler, 250 ms tick) — no `delay()` involved.

## �🐛 Troubleshooting

### Scale not responding

- Verify Ethernet connection (cable and switch)
- Verify scale IP (ping 192.168.1.7)
- Check timeout in `MarelClient` (5000ms)

### WiFi won't connect

- Verify credentials in `config.h`
- Verify ESP32 is in range
- Check serial for error messages
- Check `wifi_drops` / `wifi_reason` / `rssi` in `GET /api/stations/health`

### BLE reader never connects

- Look at the station events in `GET /api/stations/health`:
  - `ble_scan_none` → the station does not hear the reader: is the reader service running and advertising? Distance / metal between them?
  - `ble_scan_found addr=… ` followed by `ble_connect_failed` → the reader is heard but the connection fails; the event carries the GATT status.
  - `ble_setup_failed discovery timeout` on firmware older than `net-2.0.9` after replacing the reader Pi → update the firmware (see *BLE reader link*).
- `ble_addr` in the heartbeat is the reader address the station has stored.

### Records missing in the backend

- Look for `outbox_rejected` events: the backend refused the record and it was dropped (the event text says why).

### Silo Stir not responding to DOT commands

- Verify digital outputs connection `DO_0` and `DO_1`
- Verify 200ms pulses are sufficient
- Check Silo Stir configuration to accept commands

---

**Version**: 1.0.0  
**Date**: November 2025  
**Hardware**: EdgeBox ESP-100 + Marel M2200 + Silo Stir
