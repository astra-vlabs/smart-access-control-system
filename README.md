# Smart Access Control System for Telecom Base Stations

ESP32 firmware for RFID-based access control at an unmanned telecom base-station (BTS) site. Every card
presentation is checked against an allowlist. The firmware unlocks or keeps the door locked, signals the
result locally, and reports the event to the site operator by **voice call and SMS** through a SIM800L
GSM module.

## Behaviour

| Event | Door (servo) | LEDs | Buzzer | Remote alert |
|---|---|---|---|---|
| Authorized card | Unlocks to 90° for 5 s, then relocks automatically | Green solid | Two short beeps | ~15 s call to the operator, then an "access granted" SMS (holder, UID, timestamp) |
| Unknown card | Stays locked at 0° | Red blinking | Repeating intruder alarm until the alert completes | ~15 s call, then an "access denied" SMS (UID, timestamp) |

- All waits (door relock, call duration, modem timeouts) are non-blocking and based on `millis()`, so
  LEDs, buzzer and door timing keep running during GSM traffic.
- Repeated reads of the same card are ignored for 3 s.
- Every step, including raw AT traffic, is logged to the serial monitor at **115200 baud**.

## Hardware

| Component | ESP32 DevKit V1 pin | Notes |
|---|---|---|
| RC522 RFID (VSPI) | SS 5, RST 22, SCK 18, MOSI 23, MISO 19 | Power from **3.3 V** |
| SG90 servo (door lock) | GPIO13 | Power from an external 5 V supply |
| Green / red LED | GPIO26 / GPIO27 | Each through a 220 Ω resistor |
| Buzzer | GPIO4 | Active by default; set `BUZZER_IS_PASSIVE 1` for a piezo disc |
| SIM800L | RX2 16 ← TXD, TX2 17 → RXD (9600 baud) | External ~4.0 V supply rated for 2 A bursts |

Tie all grounds together. Never power the SIM800L from the ESP32 3.3 V pin: it browns out and resets the
board when transmitting. Full component list and wiring diagram: `docs/wiring.md`.

## Software requirements

- Arduino IDE with the **ESP32 core** (board: *ESP32 Dev Module*)
- Libraries (Library Manager): **MFRC522** (GithubCommunity) and **ESP32Servo**

## Configuration

Edit `smart_access_control/smart_access_control.ino` before flashing:

| Section | Setting |
|---|---|
| Site / operator | `SITE_NAME`, `OPERATOR_NUMBER` (international format). **Set your own operator number.** |
| Timing | `DOOR_UNLOCK_MS` (5 s), `CALL_DURATION_MS` (15 s), `SCAN_COOLDOWN_MS` (3 s), GSM timeouts |
| Allowlist | `AUTHORIZED_CARDS[]`: 4-byte UIDs with a holder name. Keep `cards.md` in sync. |
| Hardware | Pin numbers, servo angles, buzzer type |

`cards.md` records the card UIDs used during testing (one accepted card and one known-bad test card).

## Build and upload

```bash
arduino-cli compile --fqbn esp32:esp32:esp32 smart_access_control
arduino-cli upload  --fqbn esp32:esp32:esp32 -p <PORT> smart_access_control
```

Or open the sketch in the Arduino IDE, select **ESP32 Dev Module**, and upload.

## RC522 bench test

`hardware_tests/rfid_test/rfid_test.ino` is a stand-alone **Arduino Uno** sketch for checking the RC522
reader and test cards before the full build. It needs the MFRC522 library. It prints each card UID at
9600 baud and lights a green LED (D6) for the accepted test card, a red LED (D7) for the known-bad card,
and nothing for unknown cards. Wiring: SS D10, RST D9, SPI on D11–D13.

## Documentation

- `docs/system-guide.pdf` / `docs/system-guide.html`: system guide
- `docs/system-overview.pdf`: system overview
- `docs/wiring.md`: components and wiring
- `docs/chapter-1-introduction.docx`: project report chapter 1
