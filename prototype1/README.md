# Prototype 1

Our first prototype compared three ways of measuring the distance between two hand-carried nodes, using GPS as the baseline: LoRa radio signal strength, ESP-NOW signal strength, and IMU dead reckoning. Each node streamed its data over USB to a live browser dashboard. Prototype 1 showed that ESP-NOW lost its link beyond about 30 m and that neither the radios nor the IMU gave usable distances without calibration, which shaped Prototype 2.

| Folder | What it is |
|---|---|
| [`combined_firmware/`](combined_firmware/) | Main Prototype 1 firmware: LoRa + ESP-NOW + IMU + GPS on one XIAO ESP32-S3, with its live dashboard (`ME74_dashboard.html`) and the 2D IMU dead reckoning dashboard (`ME74_dashboard_2D_imu.html`) |
| [`radios_only/`](radios_only/) | LoRa and ESP-NOW only, for two-board radio tests |
| [`two_imus/`](two_imus/) | Combined firmware with a second IMU (SparkFun ISM330DHCX) for comparing IMUs |
| [`gps_baseline/`](gps_baseline/) | GPS baseline firmware and dashboard (Adafruit Ultimate GPS) |
| [`analysis/`](analysis/) | Scripts and graphs for the Prototype 1 field tests (error by sensor and by distance segment), plus the IMU noise test used in our error budget |

Each firmware folder is a PlatformIO project with its own README describing wiring and use.
