# GNSS-Independent Navigation

**ME 74 Senior Capstone Design, Tufts University, Fall 2026**
Team: Brett Cavanaugh, Emma Gall, Cecilia LaBarge, Caden Tan
Client: Tom Jakel, AEVEX Aerospace · Instructor: Prof. Briana Bouchard

When GPS is jammed or spoofed, aircraft lose the signal they rely on to know where they are and how far apart they are. This project tests whether low-cost radios and inertial sensors can estimate the separation between two moving vehicles without GNSS. Our test bed uses LoRa radio signal strength (RSSI) to range against fixed nodes and between the moving nodes, fuses it with IMU dead reckoning, and scores every estimate against GPS recorded on the same boards.

## How it works

```mermaid
flowchart LR
    A["Fixed node A<br/>(beacon, 5 Hz)"] -- LoRa RSSI --> D1
    B["Fixed node B<br/>(beacon, 5 Hz)"] -- LoRa RSSI --> D1
    A -- LoRa RSSI --> D2
    B -- LoRa RSSI --> D2
    D1["Moving node D1<br/>LoRa + IMU + GPS<br/>logs to flash"] <-- "peer link" --> D2["Moving node D2<br/>LoRa + IMU + GPS<br/>logs to flash"]
    D1 -- USB after trial --> DB["Dashboard<br/>radio, IMU, radio+IMU<br/>vs. GPS"]
    D2 -- USB after trial --> DB
```

1. Two **fixed nodes** (A and B, 70 m apart) broadcast short LoRa beacons.
2. Two **moving nodes** (D1 and D2), carried on handles along planned routes, log the signal strength of every beacon and of each other, plus IMU at 50 Hz and GPS as ground truth.
3. After each trial the logs are downloaded over USB into the **dashboard**, which converts signal strength to distance with a calibrated path loss model, locates each node from the two fixed nodes, fuses radio and IMU with a Kalman filter, and reports position and separation error against GPS.

The moving nodes are called "drones" in the code and the dashboard because they were designed to fly on drones. All final trials were walked by hand.

## Repository map

| Folder | What's in it |
|---|---|
| [`prototype2/`](prototype2/) | **Final design.** Firmware for the fixed and moving nodes, the post-trial dashboard, the peer calibration calculator, and the field procedure. |
| [`prototype1/`](prototype1/) | First prototype: combined LoRa + ESP-NOW + IMU + GPS firmware and live dashboards, radio-only and two-IMU variants, the GPS baseline, and the Prototype 1 field-test analysis. |

## Quick start (Prototype 2)

1. **Flash the boards** with VS Code + PlatformIO, one board at a time:

   | Board | Project | Environment |
   |---|---|---|
   | Fixed node A | `prototype2/firmware/fixed_anchors` | `node1` |
   | Fixed node B | `prototype2/firmware/fixed_anchors` | `node2` |
   | Moving node D1 | `prototype2/firmware/moving_nodes` | `drone1` |
   | Moving node D2 | `prototype2/firmware/moving_nodes` | `drone2` |

   ```
   cd prototype2/firmware/moving_nodes
   pio run -e drone1 -t upload
   ```
2. **Open** `prototype2/dashboard/ME74_P2_dashboard.html` in Chrome or Edge (no install needed).
3. **Follow** [`prototype2/docs/field_procedure.pdf`](prototype2/docs/field_procedure.pdf) for setup, calibration, running trials and downloading logs.

Full details are in [`prototype2/README.md`](prototype2/README.md) and in the User Guide appendix of our final report.

## Hardware

| Part | Used for |
|---|---|
| Seeed XIAO ESP32-S3 | Microcontroller on every node |
| Adafruit RFM95W LoRa breakout, 915 MHz, with SMA whip antenna | Beacons and ranging (500 kHz bandwidth, SF7, 13 dBm) |
| Adafruit ICM-20948 9-DoF IMU | Dead reckoning on the moving nodes |
| Adafruit PA1616S GPS breakout | Ground truth only; never used by the radio or IMU estimates |
| 3.7 V LiPo batteries | Power (soldered to the moving nodes) |

## Results in brief

Over six walked trials (opposing and crossing routes), separation errors averaged 12 to 21 m against GPS, well short of our accuracy target, mainly because a few decibels of signal noise or bias become tens of meters at our ranges. The radio + IMU estimate did track how the separation changed over time (correlation 0.91 to 0.97 in the crossing trials), and the analysis points to time-of-flight ranging and more fixed nodes as the next steps. See the final report for the full analysis.
