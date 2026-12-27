[![en](https://img.shields.io/badge/lang-en-blue.svg)](README.md)
[![ru](https://img.shields.io/badge/lang-ru-green.svg)](README.ru.md)

# microsnander programmer for Flipper Zero

A Flipper Zero app (FAP) that turns the Flipper into a USB → I2C master for
[microsnander](https://github.com/OpenIPC/microsnander)'s `-P flipper` programmer, first of all to
read and write the SPI NAND of SigmaStar SoCs through their I2C ISP (bridge at 0x49, debug port
at 0x59). The host talks to the app over the Flipper's USB serial port with a small binary
protocol, see [PROTOCOL.md](PROTOCOL.md).

What the app does:

- takes the Flipper's USB serial port (CDC channel 0) from the CLI while it runs and gives it
  back on exit;
- uses that port as a bidirectional UART console at 115200 baud on the same board wiring;
- runs single I2C transactions on pins 15/16 (the Flipper's internal pull-ups on) with one of
  two engines: **bit-bang** (works like Linux i2c-algo-bit, ~20/50/100 kHz) or the
  STM32 **hardware** I2C (20/100/400 kHz, with 400 kHz selected at startup);
- shows USB and bus activity, byte and error counters, and the most recent I2C request;
- has a menu item **SigmaStar: start at power-on** that catches the board's power-on and enables
  the ISP before the boot loader starts (needed on boards that boot normally, such as the
  Aqara G3).

## Firmware

The app builds from the same source for both firmware versions below. Each needs its own FAP.
On official 1.5.1, the loader rejects the Momentum build with `ApiTooOld`.

| Firmware | API | Build target | FAP |
|---|---|---|---|
| Official 1.5.1 | 88.2 | `official` | `dist/official-1.5.1/microsnander.fap` |
| Momentum `mntm-011` | 86.0 | `momentum` | `dist/momentum-mntm-011/microsnander.fap` |

On official 1.5.1, testing covered the USB protocol, return to the CLI, UART boot output and TX
on pin 16, and switching from UART to SigmaStar power-on start followed by a verified 128 KiB
NAND read over hardware I2C at 400 kHz. The pull-up measurements below were made on Momentum
`mntm-011`.

## Build and install

Needs Python 3 and [ufbt](https://github.com/flipperdevices/flipperzero-ufbt).

```sh
python3 -m venv .venv
.venv/bin/pip install ufbt pyserial
sh tools/build_fap.sh official
sh tools/build_fap.sh momentum
```

The script downloads the SDK for the selected firmware into `.ufbt/` and writes the FAP to
the corresponding directory in `dist/`. For a different firmware version, build with its
matching SDK using `ufbt`.

Copy the matching `microsnander.fap` to `apps/GPIO/` on the SD card with qFlipper or a card reader.
The app is then under **Apps → GPIO → microsnander**. To upload and launch over USB, set
`FLIP_PORT` to the intended Flipper's serial port. For example, with the official SDK installed:

```sh
UFBT_HOME="$PWD/.ufbt/official-1.5.1" FBT_TOOLCHAIN_PATH="$PWD/.ufbt" \
  .venv/bin/ufbt launch FLIP_PORT=/dev/cu.usbmodemflip_XXXX1
```

The app reconnects USB on startup, so `ufbt launch` may report `Device not configured`
after a successful launch.

## Wiring to a SigmaStar board

The SigmaStar ISP sits on the UART console pins: the board's TX is SDA, its RX is SCL.

| Board | Flipper | I2C mode | UART mode |
|---|---|---|---|
| TX | pin 15 (PC1) | SDA | Flipper RX |
| RX | pin 16 (PC0) | SCL | Flipper TX |
| GND | pin 8, 11 or 18 | GND | GND |

Both modes use 3.3 V logic.

### UART console

In microsnander, press **OK** to open the menu and select **Mode** to change from **I2C** to
**UART**. The app swaps LPUART1 TX and RX in hardware to match the wiring above. Keep the
same three wires and any 10 kΩ I2C pull-ups connected.

Once the USB serial port reappears, open it in a terminal at **115200 baud, 8N1**, with flow
control disabled. You can read the board's boot log and type into its console. For example,
run `picocom --baud 115200 /dev/cu.usbmodemflip_XXXX1` on macOS, using the port for your Flipper.
The **TX** and **RX** counters show bytes sent and received by the Flipper's UART since the app
started. The display backlight stays on while the app runs on USB power.

Close the terminal and select **Mode** again to return to **I2C**. USB reconnects on each switch.
**SigmaStar: start at power-on** also switches directly from UART to bit-bang I2C before probing
the board. When it finishes or you cancel, the app returns to the selected I2C engine and speed.
Wait for `Power the board ON now` before powering the board for ISP.

### Pull-ups

The app turns on the Flipper's internal pull-ups (~40 kΩ) on both lines. They are enough up to
100 kHz. At 400 kHz they are too weak: the lines rise slowly, the clock runs at roughly 280 kHz,
and a bit that is 1 is sometimes read as 0. Nothing checks the bytes on the I2C wires, so a read
can end with wrong data and no error.

For 400 kHz add a 10 kΩ resistor from SDA (pin 15) to 3.3 V (pin 9) and another from SCL
(pin 16) to 3.3 V. Do not add strong pull-ups: on the Aqara G3 the SoC's TX pad cannot pull a
1.8 kΩ pull-up low. 4.7 kΩ was not tried.

Measured on an Aqara G3 with the hardware engine, the same 128 KB block read again and again:

| Pull-ups | Clock | Reads | Right | Wrong, no error | Stopped by a bus error |
|---|---|---|---|---|---|
| internal only | 100 kHz | 7 | 7 | 0 | 0 |
| internal only | 400 kHz | 11 | 8 | 2 | 1 |
| 10 kΩ external | 400 kHz | 60 | 60 | 0 | 0 |

In the wrong reads every wrong bit was a 1 read as 0. With the 10 kΩ pull-ups the flash reads at
about 25 KB/s. Read with `-v` in microsnander all the same: it reads twice and compares, and
nothing else checks the bytes.

## I2C engines

| SPEED code | bit-bang | hardware (default) |
|---|---|---|
| 0 | ~20 kHz | 20 kHz |
| 1 | ~50 kHz | 100 kHz |
| 2 (default) | ~100 kHz | 400 kHz |

- **Bit-bang** drives the pins as GPIO the way Linux i2c-algo-bit does (i2c-gpio on a Raspberry
  Pi): it releases a line and waits for it, samples SDA while SCL is high and does not check for
  lost arbitration. SigmaStar's slave around power-on needs this, so the on-device start always
  uses it.
- **Hardware** is the STM32 I2C3. It is strict (bus errors, lost arbitration, busy bus): on the
  Aqara G3 it cannot catch the ISP at power-on and reports bus errors at 0x59–0x5B, but once the
  ISP bridge is on it reads the flash fastest (~16 KB/s at 400 kHz with the internal pull-ups,
  ~25 KB/s with 10 kΩ external ones; 400 kHz needs them, see [Pull-ups](#pull-ups)).

The engine is chosen in the menu (**Engine**); the protocol's SPEED codes keep their meaning per
engine, see [PROTOCOL.md](PROTOCOL.md).

## Use with microsnander

The `-P flipper` programmer comes with the microsnander fork
[SergeyZh/microsnander](https://github.com/SergeyZh/microsnander/tree/flipper), branch `flipper`
(offered to OpenIPC/microsnander as a pull request).

1. Start the **microsnander** app on the Flipper. The I2C screen shows the engine, speed and USB
   status. **WRITE** and **READ** count payload bytes from successful USB requests. The line
   below shows the latest write, read or address probe, its address, requested size and result.
   **Active** appears briefly after each bus operation. **NACK** and **ERR** count errors since
   launch and display up to `999+`. At startup the app attempts to read the flash ID through
   the ISP bridge. If **ISP OK** appears, proceed to step 3.
2. Board that boots normally (Aqara G3, SSC336Q): its console echoes the clock and blocks the
   ISP once the boot loader runs, so the ISP has to be enabled within a few ms of power-on.
   With the board powered off, press **OK** (menu) → **SigmaStar: start at power-on**. Wait for
   `Turn board ON now` (0x49 silent for 300 ms), then power the board on. The app polls
   0x49 every ~0.2 ms (back to back at the slower speeds) and runs the start sequence using
   bit-bang at the current speed code. On success it restores the selected engine and returns
   to the I2C screen with **ISP OK**. On failure it summarizes the debug port, bridge and flash
   ID results. Press **OK** to retry or **Right** for step-by-step details. **Back** cancels the
   wait.
3. Once **ISP OK** appears, run microsnander on the host, for example:

   ```sh
   microsnander -P flipper -m sigmastar -S 400K <the usual microsnander options>
   ```

   After the on-device start microsnander's own MSTAR is refused ("bridge on already"); it goes
   on, that is expected.
   If a host read or write arrives during the wait, it takes over the bus with the selected
   engine and the app switches to the I2C screen.
4. Press **Back** on the Flipper to leave the app; the CLI comes back on the USB port.

The app starts in hardware mode at 400 kHz. Use the [10 kΩ pull-ups](#pull-ups) at that speed.
The speed can be changed in the menu (**Speed**, Left/Right) or by the host (SPEED command).

## Test script

`tools/bridge_test.py` (Python 3 + pyserial) checks the app over USB: HELLO, SPEED, a scan of
0x00–0x7F with the address probe, STATE and a set of malformed requests. If the CLI answers
instead of the app, it says so.

```sh
.venv/bin/python tools/bridge_test.py                 # autodetects /dev/cu.usbmodemflip_*
.venv/bin/python tools/bridge_test.py --port /dev/ttyACM0 --speed 0
.venv/bin/python tools/bridge_test.py --exit          # end with EXIT: the app quits, CLI returns
```

## Protocol

[PROTOCOL.md](PROTOCOL.md): framing, commands, statuses, pins and the SigmaStar start sequence.

## License

[MIT](LICENSE).
