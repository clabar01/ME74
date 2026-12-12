# Prototype 2 (final design)

Four Seeed XIAO ESP32-S3 boards with RFM95W LoRa radios: two fixed nodes that beacon, and two hand-carried moving nodes that log radio, IMU and GPS data to flash. A single-file dashboard downloads the logs and computes the estimates after each trial.

## Contents

```
prototype2/
├── dashboard/
│   ├── ME74_P2_dashboard.html          setup, log download, replay, calibration, results
│   └── peer_calibration_calculator.html  fits the moving-to-moving (peer) range models
├── firmware/
│   ├── moving_nodes/     D1 and D2 logger (PlatformIO, envs drone1 / drone2)
│   ├── fixed_anchors/    node A and node B beacon (PlatformIO, envs node1 / node2)
│   ├── common/           shared headers: radio protocol, recording button, GPS, storage checks
│   └── FLASHING_GUIDE.txt
└── docs/
    ├── field_procedure.pdf / .html   test-day procedure, including the three route plans
    └── trial_log_sheet.pdf           printable log for each trial
```

The field procedure was written for the testing kit before it was added here, so it refers to `04_FIRMWARE/01_MOVING_NODES_D1_D2` and `04_FIRMWARE/02_FIXED_ANCHORS_A_B`. In this repository those are `firmware/moving_nodes` and `firmware/fixed_anchors`. Keep `common/` next to both projects: the firmware includes it with a relative path.

## Firmware

| Board | Project | Environment | What it does |
|---|---|---|---|
| Fixed node A | `fixed_anchors` | `node1` | Sends a short LoRa beacon 5 times per second |
| Fixed node B | `fixed_anchors` | `node2` | Same, with its own ID |
| Moving node D1 | `moving_nodes` | `drone1` | Logs every beacon's RSSI, the other moving node's packets (peer link), IMU at 50 Hz and GPS with UTC time |
| Moving node D2 | `moving_nodes` | `drone2` | Same, with its own ID |

All boards use 915 MHz, 500 kHz bandwidth and spreading factor 7. A short press of the BOOT button starts and stops a recording; the user LED blinks slowly while recording. See [`firmware/FLASHING_GUIDE.txt`](firmware/FLASHING_GUIDE.txt) for upload steps and the bench check.

**Wiring (all boards):** RFM95W SCK D8, MISO D9, MOSI D10, CS D3, RST D2, G0 D1. **Moving nodes also:** ICM-20948 SDA D4, SCL D5; GPS TX to D7, GPS RX to D6.

## Dashboard

Open `dashboard/ME74_P2_dashboard.html` in desktop Chrome or Edge. It works offline (satellite imagery needs internet the first time).

- **Setup:** place the fixed nodes on the map, set the IMU direction and which side of the A-B line the routes are on.
- **Read log from drone:** downloads the newest log from a moving node over USB.
- **Calibrate:** fit the path loss model (RSSI at 1 m and exponent n) for each fixed node from tape-measured holds. Fit the peer models with `peer_calibration_calculator.html` and enter them here.
- **Flight:** replay a trial and compare radio only, IMU only and radio + IMU against GPS.
- **Save results:** one ZIP with every result CSV, the raw logs and the setup.

## Running a test

Follow [`docs/field_procedure.pdf`](docs/field_procedure.pdf): bench check, field layout, calibration, the repeated trial loop and data download. Download both logs after every trial, and erase a board only after its logs are saved.
