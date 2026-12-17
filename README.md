# idea os in my pocket — VoiceCompanion

A pocket-sized ESP32-C3 voice companion. Speak an idea into the device, watch the OLED character react, and review everything later on a web dashboard served directly by the board — no cloud required.

## Features

- **I2S microphone recording** — capture voice notes on the ESP32-C3
- **OLED animated character** — live expressions while recording and idle
- **Own Wi-Fi hotspot** — the device hosts its own network
- **Embedded web dashboard** — browse and play back recorded ideas from any phone or laptop
- **LittleFS storage** — recordings stored on the device flash

## Hardware

- ESP32-C3 board
- SSD1306-class OLED display
- I2S microphone module

## Firmware

The firmware lives in `VoiceCompanion/`:

```
VoiceCompanion/
├── VoiceCompanion.ino   # Full firmware (recording, OLED, Wi-Fi, web server)
└── README.md            # Detailed wiring and usage guide
```

Open `VoiceCompanion/VoiceCompanion.ino` in the Arduino IDE, select your ESP32-C3 board, and upload.

## System diagram

```mermaid
graph LR
    M["I2S microphone"] --> C["ESP32-C3<br/>VoiceCompanion firmware"]
    C --> O["OLED character<br/>live expressions"]
    C --> FS["LittleFS<br/>recorded ideas"]
    C -. "hosts its own Wi-Fi hotspot" .-> P["Phone / laptop browser<br/>embedded dashboard"]
```

## Notes

- The device runs its own access point; default credentials are set in the firmware (change them before regular use).
- See `VoiceCompanion/README.md` for wiring details and the dashboard walkthrough.

---

**About the author:** I'm Aarav, a 15-year-old developer, and this project is one of my self-taught experiments. Found a bug or have an idea? Open an issue — I'd love to hear it.