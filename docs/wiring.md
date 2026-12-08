For your **prototype**, the **ESP32 DevKit V1** is a much better choice than an Arduino because it has enough processing power, multiple UARTs for the GSM module, and built-in Wi-Fi (which you can later use for a web dashboard).

## Components

| Component                               | Quantity |
| --------------------------------------- | -------: |
| ESP32 DevKit V1                         |        1 |
| MFRC522 RFID Module                     |        1 |
| RFID Cards/Tags                         |       2+ |
| SG90 Servo Motor                        |        1 |
| SIM800L GSM Module                      |        1 |
| Green LED                               |        1 |
| Red LED                                 |        1 |
| Buzzer (active, 3.3–5V)                 |        1 |
| 220Ω Resistors                          |        2 |
| External 5V Supply (Servo)              |        1 |
| 4.0V Power Supply (SIM800L recommended) |        1 |
| Jumper Wires                            |     Many |
| Breadboard                              |        1 |

---

# System Flow

```
             Scan RFID Card
                    │
         ┌──────────┴──────────┐
         │                     │
     Authorized           Unauthorized
         │                     │
 Green LED ON          Red LED ON
 Servo Unlock         Door Locked
         │               │
SMS:
"Authorized Access"
                     SMS:
                "Unauthorized Access!"
```

---

# ESP32 Wiring

## RC522 RFID

| RC522    | ESP32  |
| -------- | ------ |
| SDA (SS) | GPIO5  |
| SCK      | GPIO18 |
| MOSI     | GPIO23 |
| MISO     | GPIO19 |
| RST      | GPIO22 |
| 3.3V     | 3.3V   |
| GND      | GND    |

---

## Servo

**Power the servo from an external 5V supply.**

| Servo  | ESP32       |
| ------ | ----------- |
| Orange | GPIO13      |
| Red    | External 5V |
| Brown  | GND         |

**Important:** Connect the external 5V supply GND to the ESP32 GND.

---

## LEDs

### Green LED

```
GPIO26
   │
220Ω
   │
Anode
LED
Cathode
   │
 GND
```

### Red LED

```
GPIO27
   │
220Ω
   │
Anode
LED
Cathode
   │
 GND
```

---

## Buzzer

```
GPIO4 (D4)
   │
Buzzer (+)
Buzzer (−)
   │
 GND
```

An **active** buzzer (the sealed cylinder with a sticker on top) sounds as soon
as the pin is driven HIGH, and is what the firmware expects by default. If a
**passive** piezo disc is used instead it will only click, and
`BUZZER_IS_PASSIVE` must be set to `1` in the sketch so the pin is driven with a
tone instead.

Drive the buzzer directly from GPIO4 only if it draws under about 30 mA. A
larger or louder buzzer must be switched through an NPN transistor, with the
GPIO feeding the base through a 1 kΩ resistor.

---

## SIM800L

**Do not power the SIM800L from the ESP32's 3.3V pin.** It requires a stable supply (around 4.0V) capable of delivering high current bursts.

| SIM800L | ESP32                |
| ------- | -------------------- |
| TXD     | GPIO16 (RX2)         |
| RXD     | GPIO17 (TX2)         |
| GND     | GND                  |
| VCC     | External 4.0V supply |

---

# Complete Pin Map

| Device     | ESP32 Pin |
| ---------- | --------- |
| RC522 SDA  | GPIO5     |
| RC522 SCK  | GPIO18    |
| RC522 MOSI | GPIO23    |
| RC522 MISO | GPIO19    |
| RC522 RST  | GPIO22    |
| Servo      | GPIO13    |
| Green LED  | GPIO26    |
| Red LED    | GPIO27    |
| SIM800 TX  | GPIO16    |
| SIM800 RX  | GPIO17    |
| Buzzer     | GPIO4     |

---

# Functional Operation

### 1. Power On

* Green LED blinks once.
* GSM initializes.
* RFID reader starts.
* Servo remains locked (0°).

---

### 2. Authorized RFID

If the UID matches one stored in memory:

* Green LED ON
* Servo rotates to 90°
* GSM sends an SMS such as:

```
AUTHORIZED ACCESS

Technician:
John Doe

Card:
04 A7 C2 8B

Time:
10:32 AM
```

After a delay (for example, 5 seconds):

* Servo returns to 0°
* Green LED OFF

---

### 3. Unauthorized RFID

If the UID is not recognized:

* Red LED flashes.
* Servo remains locked.
* GSM sends an SMS such as:

```
WARNING

Unauthorized access attempt.

Unknown RFID card detected.

Time:
10:35 AM
```

---

### 4. Logging

The ESP32 can print all events to the serial monitor, for example:

```
System Started

Waiting for Card...

UID:
04 A7 C2 8B

ACCESS GRANTED

Door Open

SMS Sent

Door Locked
```

or

```
UID:
12 99 FF 73

ACCESS DENIED

Alert SMS Sent
```

---

# Prototype Features

Your prototype will demonstrate the following project objectives:

* RFID authentication.
* Automatic door locking and unlocking using a servo.
* Green LED for authorized access.
* Red LED for unauthorized access.
* GSM SMS alerts for both authorized and unauthorized events.
* Event logging via the serial monitor.
* Expandable to Wi-Fi monitoring because the ESP32 has built-in wireless connectivity.

---

## Suggested Future Enhancements

To align even more closely with your project objectives, you could later add:

* A 4×4 keypad for RFID + PIN two-factor authentication.
* An I2C LCD or OLED display to show system status.
* A buzzer for audible alarms.
* An SD card module for local logging.
* A Wi-Fi dashboard hosted on the ESP32 to display:

  * Door status (Locked/Unlocked)
  * Last RFID card scanned
  * Access history
  * GSM signal strength
  * Number of authorized and unauthorized attempts
  * Remote lock/unlock control (administrator only)

This architecture closely matches your project's aim of providing **secure authentication, access monitoring, real-time GSM alerts, and event logging** for a telecom base station access control prototype.
