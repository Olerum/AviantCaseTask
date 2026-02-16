# PX4-ParamSync Aviant Project 🚁


> **Note:** This repository contains the exact same code as the ZIP file submitted before the deadline.  
> It has been structured as a Git repository for improved readability and easier review.


This project builds and runs three binaries together with PX4 SITL ⚙️:

- `flight_controller` (Program A) 🛩️
- `web_scraper_companion` (Program B) 🌐
- `main_tester` (Program C) 🧪

## How the code works 🧠

### Program A — Controller/Applier 🛩️

- Connects to PX4 through built-in UDP endpoints.
- Maintains a baseline of live PX4 params.
- While landed/disarmed, detects snapshot changes and computes diffs.
- Applies only changed values.
- Writes update diagnostics to `data/parameter_update_breakdown.json`.

### Program B — Scraper/Publisher 🌐

- Polls the reference URL every 500 ms.
- Parses parameters and computes a stable snapshot hash.
- Writes `shared/params_snapshot.json` atomically.
- Sends snapshot hash over MAVLink STATUSTEXT to the controller side.

### Program C — Tester/Monitor 🧪

- Reads latest snapshot names from `shared/params_snapshot.json`.
- Reads controller breakdown from `data/parameter_update_breakdown.json`.
- Tracks the requirement on ground:
	- PX4 must sync to each reference update within 10 seconds.
- Shows a live X11 dashboard and writes runtime state to:
	- `data/param_sync_debug.ndjson`
	- `data/main_tester_results.json`

## Build 🔧

```bash
cd PX4-ParamSync
cmake -S . -B build
cmake --build build -j
```

## Run (4 terminals) 🖥️🖥️🖥️🖥️

### Terminal 1: PX4 SITL 🚁

```bash
make px4_sitl jmavsim_standard_vtol
```
Wait until properly started. Then to start a second MAVLink instance that sends to `14560` for the tester node, run:

```bash
mavlink start -u 14610 -o 14560 -t 127.0.0.1 -m onboard
```



### Terminal 2: Program A (flight controller) 🛩️

```bash
./build/flight_controller
```

Built-in links 🔌:

- RX from PX4: `udpin://0.0.0.0:14540`
- TX to PX4: `udpout://127.0.0.1:14580`

### Terminal 3: Program B (web scraper companion) 🌐

```bash
./build/web_scraper_companion
```

### Terminal 4: Program C (sync requirement tester) 🧪

```bash
./build/main_tester
```

Built-in links 🔌:

- RX from PX4: `udpin://0.0.0.0:14560`
- TX to PX4: `udpout://127.0.0.1:14610`

## Important runtime files 📁

- [shared/params_snapshot.json](shared/params_snapshot.json) — latest scraped reference snapshot
- [data/parameter_update_breakdown.json](data/parameter_update_breakdown.json) — latest controller apply breakdown
- [data/non_matched_params_cache.txt](data/non_matched_params_cache.txt) — persistent non-matched parameter cache
- [data/reboot_params.json](data/reboot_params.json) — reboot-relevant parameter list used by scraper metrics
- [data/param_sync_debug.ndjson](data/param_sync_debug.ndjson) — tester debug stream
- [data/main_tester_results.json](data/main_tester_results.json) — tester render snapshot

## Source layout 🧱

- [src/main_controller.cpp](src/main_controller.cpp)
- [src/main_scraper.cpp](src/main_scraper.cpp)
- [src/main_tester.cpp](src/main_tester.cpp)
- [src_controller/param_update.cpp](src_controller/param_update.cpp)
- [src_scraper/web_scraper.cpp](src_scraper/web_scraper.cpp)
- [src_tester/param_sync_monitor.cpp](src_tester/param_sync_monitor.cpp)
- [src_shared/snapshot_utils.cpp](src_shared/snapshot_utils.cpp)
- [src_shared/hash_utils.cpp](src_shared/hash_utils.cpp)

## Troubleshooting 🛠️

If SITL artifacts are corrupted, run:

```bash
make distclean
```

If problems with simulator, run:

```bash
# (CI/headless/timing behavior)
export HEADLESS=1
export LOCKSTEP=0
make px4_sitl jmavsim_standard_vtol
```