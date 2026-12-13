# Smart Room

A small smart room on one ESP32, built with FreeRTOS for our **ITCE331 Embedded Systems** term project at the University of Bahrain.

The room does three things:

- **Keeps you safe.** A gas sensor watches the air, and a buzzer goes off if it finds a leak. A button mutes the alarm for 60 seconds, and it rings again if the gas is still there.
- **Knows who is inside.** Tap an RFID card to check in, tap it again to check out. Unknown cards are refused.
- **Makes itself comfortable.** Once you're in, a night LED turns on when it gets dark and a fan follows the speed you set with a knob.

A 16x2 LCD shows what is going on at all times.

![The finished system](docs/images/system.jpg)

## Hardware

| Part | ESP32 pin |
| --- | --- |
| MQ gas sensor (AO), through a voltage divider (5 V module → 3.3 V max) | GPIO 35 |
| Active buzzer | GPIO 26 |
| Push button (to GND, internal pull-up) | GPIO 27 |
| RC522 RFID reader | SDA 5, SCK 18, MOSI 23, MISO 19, RST 4 (3.3 V only) |
| LDR voltage divider | GPIO 34 |
| Night LED + resistor | GPIO 32 |
| Potentiometer (wiper) | GPIO 36 |
| DC fan through a PN2222 transistor + flyback diode | GPIO 13 (PWM, 1 kHz) |
| 16x2 LCD with I2C backpack | SDA 21, SCL 22 |

![Block diagram](docs/images/block-diagram.png)

![Full wiring diagram](docs/images/wiring-diagram.png)

## How the software works
Gas safety: the alarm fires when a reading goes more than MARGIN above the clean-air baseline measured at startup, or above GAS_ABSOLUTE_MAX at any time, even during warm-up. Calibrate both for your sensor.

Check-in rule: only the card that checked in can check out. Another allowed card shows "Room occupied".

The program is split into eight FreeRTOS tasks. Safety gets the highest priorities, and the slow parts run on the other core so they can never delay the alarm.

| Task | Job | Priority | Core |
| --- | --- | --- | --- |
| buzzerTask | Controls the buzzer | 5 | 0 |
| buttonTask | Handles the mute button | 4 | 0 |
| alarmTask | Decides if there is a leak | 3 | 0 |
| gasTask | Reads the gas sensor every 500 ms | 3 | 0 |
| rfidTask | Reads cards, check in / check out | 2 | 0 |
| lightTask | Night LED | 1 | 1 |
| fanTask | Fan speed from the knob | 1 | 1 |
| displayTask | Updates the LCD | 1 | 1 |

FreeRTOS features we used:

- **Queue**: gas readings go from `gasTask` to `alarmTask`.
- **Interrupt + binary semaphore**: the button interrupt wakes `buttonTask`.
- **Mutex**: protects the shared status that the LCD reads.
- **Task notifications**: commands to the buzzer, and "button pressed" / "snooze over" bits to the alarm.
- **Event group**: one "someone is checked in" bit that wakes the light and fan tasks.
- **Software timer**: the 60-second snooze after muting.
- **`vTaskDelayUntil`**: exact timing for the sensor tasks.

## Build and upload

1. Install [PlatformIO](https://platformio.org/) (the VS Code extension is easiest).
2. Put your own card IDs in `ALLOWED_UIDS` at the top of `src/main.cpp`. The Serial Monitor prints the ID of every card you tap.
3. Plug in the ESP32 and run:

```
pio run -t upload -t monitor
```

## Team

- **Hussain Ali Merza Shamlooh**: gas safety (Part 1)
- **Ali Ismaeel**: card access (Part 2)
- **Mahmood Abdulghani**: comfort and display (Part 3)

Instructor: Dr. Ali Ebrahim
