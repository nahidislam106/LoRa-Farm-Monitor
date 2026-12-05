<p align="center">
  <img src="docs/banner.svg" alt="LoRa Farm Monitor banner" width="100%">
</p>

# LoRa Farm Monitor

An ESP32 field monitor that reads **soil moisture, rain, temperature and humidity**, sends every reading over **LoRa**, and serves a **login-protected live dashboard** from its own WiFi network. No router, no internet and no cloud account needed.

> Built by Nahid's IoT & Software Solutions.

## Dashboard preview

<p align="center">
  <img src="docs/banner.svg" alt="Dashboard demo: login, LoRa section, sensor charts" width="720">
</p>

<p align="center"><sub>Recorded from the real dashboard page with simulated data.</sub></p>

## Features

- **LoRa section at the top of the dashboard**: packets sent, time since last packet, airtime, duty cycle, channel RSSI, TX power, radio settings and the last payload, each with a matching graph.
- **Honest module status**: the firmware reads the SX127x version register (`0x12`). The page shows *Connected* or *Not detected* from that real check, and retries every 10 s if the module drops out.
- **Sensor dashboard**: live cards, line graphs, donut gauges, a pie chart and a bar chart. Charts are drawn locally, so the page works with no internet.
- **Login page**: username and password are checked on the ESP32; the dashboard and data are not sent before login.
- **Single plain-HTML page** embedded in the sketch. Nothing to host or install.
- **Optional LoRa receiver sketch** for a second ESP32 + LoRa module (shows RSSI, SNR and packet loss).

## Hardware

| Part | Qty | Price (BDT) |
|---|---|---|
| ESP32 microcontroller | 2 | 1000 |
| Soil moisture sensor | 1 | 200 |
| Temperature and humidity sensor (DHT22) | 1 | 260 |
| Rain sensor | 1 | 100 |
| LoRa module (SX127x / Ra-02) | 1 | 950 |
| Battery | 3 | 300 |
| Battery case | 1 | 100 |
| Voltage converter | 2 | 110 |
| Connecting wire | 3 | 150 |
| Breadboard | 1 | 100 |
| Jumper wire | 1 | 150 |
| Micro USB cable | 1 | 150 |
| **Total** | | **3570** |

One ESP32 + one LoRa module runs the dashboard and transmits. The second ESP32 and a second LoRa module are only needed to **receive** the packets.

## Wiring

Power every sensor and the LoRa module from the ESP32 **3V3** pin and join all grounds. The LoRa module is **3.3 V only**: never connect it to 5 V, and attach the antenna before power.

| Device | Pin | ESP32 |
|---|---|---|
| LoRa | SCK | GPIO18 (D18) |
| | MISO | GPIO19 (D19) |
| | MOSI | GPIO23 (D23) |
| | NSS (CS) | GPIO5 (D5) |
| | RST | GPIO14 (D14) |
| | DIO0 | GPIO26 (D26) |
| | 3.3V / GND | 3V3 / GND |
| DHT22 | DATA | GPIO4 (D4) |
| Soil moisture | AOUT | GPIO34 (D34) |
| Rain sensor | AO | GPIO35 (D35) |

Avoid GPIO1 and GPIO3 (USB serial) and GPIO6 to GPIO11 (flash). For battery use: battery pack, then voltage converter set to 5 V, then ESP32 `VIN`.

## Quick start

1. Install the **ESP32 board package** in the Arduino IDE and pick **ESP32 Dev Module**.
2. Install these libraries from Library Manager:
   - `LoRa` by Sandeep Mistry
   - `DHT sensor library` by Adafruit, and `Adafruit Unified Sensor`
3. Open `farm_dashboard/farm_dashboard.ino`, set `LORA_FREQ` for your module (433 MHz default for Ra-02/SX1278; 868 or 915 MHz for other boards) and upload.
4. On your phone, join the WiFi **`Nahid-Farm`** (password `12345678`).
5. Open **http://192.168.4.1** and sign in with **`admin` / `1234`**.

> Change `AP_PASS`, `WEB_USER` and `WEB_PASS` at the top of the sketch before real use.

## Calibration

Soil and rain readings are mapped from raw ADC values. Read the raw numbers at the bottom of the dashboard with each sensor dry (in air) and wet (in water), then set these constants:

```cpp
#define SOIL_DRY_RAW 3200   // sensor in air
#define SOIL_WET_RAW 1400   // sensor in water
#define RAIN_DRY_RAW 4000   // board dry
#define RAIN_WET_RAW 1500   // board wet
```

## LoRa settings

Both ends must use identical settings, or no packets are received.

| Setting | Default |
|---|---|
| Frequency | 433 MHz |
| Spreading factor | SF9 |
| Bandwidth | 125 kHz |
| Coding rate | 4/5 |
| Sync word | `0xF3` |
| TX power | 17 dBm |
| Interval | every 15 s |

Packet format (plain text):

```
ID,seq,temp,hum,soil%,rain%,interval
N1,42,28.4,70.1,45,0,15
```

Temperature or humidity of `-99` means the DHT sensor did not answer.

## Project structure

```
farm_dashboard/farm_dashboard.ino   ESP32 with sensors + LoRa TX + WiFi + login dashboard
lora_node/lora_node.ino             Battery node: sensors + LoRa TX with deep sleep
lora_gateway/lora_gateway.ino       Receiver ESP32 + LoRa: RSSI, SNR, packet loss dashboard
docs/banner.svg                     Repository banner
```

## Troubleshooting

| Problem | Fix |
|---|---|
| `Permission denied: /dev/ttyUSB0` on Linux | `sudo usermod -aG dialout $USER`, then log out and in. Quick fix: `sudo chmod 666 /dev/ttyUSB0` |
| Upload stuck on `Connecting...` | Hold the **BOOT** button while it connects. Use a data USB cable, not charge-only |
| Port busy | Close Serial Monitor. On Ubuntu, `sudo apt remove brltty` |
| Dashboard shows LoRa *Not detected* | Check 3.3 V, antenna and the six SPI/control wires; Serial Monitor should print `LoRa ready` |
| Receiver gets nothing | Make frequency, SF, bandwidth, coding rate and sync word identical on both boards |
| Soil or rain value looks wrong | Recalibrate the `*_RAW` constants |

## Roadmap

- Battery voltage monitoring in the dashboard
- Data logging to SD card or a cloud service
- Multiple field nodes with a node selector
- Irrigation relay control based on soil moisture

## License

MIT. Change this if your project uses a different license.
