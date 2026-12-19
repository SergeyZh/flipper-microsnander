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
- runs single I2C transactions on pins 15/16 (the Flipper's internal pull-ups on) with one of
  two engines: **bit-bang** (default; works like Linux i2c-algo-bit, ~20/50/100 kHz) or the
  STM32 **hardware** I2C (20/100/400 kHz);
- shows the wiring, the engine and speed, the transaction and error counters and the USB
  state;
- has a menu item **SigmaStar: start at power-on** that catches the board's power-on and enables
  the ISP before the boot loader starts (needed on boards that boot normally, such as the
  Aqara G3).

## Firmware

Tested on Momentum `mntm-011` (API 86.0), built with the SDK of that release. A FAP has to be
built for the API of the firmware it runs on: build it with the SDK matching your firmware
(official, Momentum, Unleashed, …). The app only uses the CDC, CLI VCP, I2C and GPIO calls that
the official firmware has too, but it has not been tried on it.

## Build and install

Needs Python 3 and [ufbt](https://github.com/flipperdevices/flipperzero-ufbt).

```sh
python3 -m venv .venv
.venv/bin/pip install ufbt pyserial
export UFBT_HOME=$PWD/.ufbt          # keep the SDK and toolchain inside the repo

# SDK matching the firmware, one of:
.venv/bin/ufbt update                                    # official release
.venv/bin/ufbt update --hw-target f7 \
  --url=https://github.com/Next-Flip/Momentum-Firmware/releases/download/mntm-011/flipper-z-f7-sdk-mntm-011.zip

.venv/bin/ufbt            # build: dist/microsnander.fap
.venv/bin/ufbt launch     # upload to /ext/apps/GPIO/ and start it over USB
```

`ufbt launch` ends with `Device not configured`: the app reconnects USB when it starts, which is
expected. Instead of `ufbt launch` you can copy `dist/microsnander.fap` to `apps/GPIO/` on the SD
card (qFlipper or a card reader). The app is then under **Apps → GPIO → microsnander**.

## Wiring to a SigmaStar board

The SigmaStar ISP sits on the UART console pins: the board's TX is SDA, its RX is SCL.

| Board | Flipper |
|---|---|
| TX | pin 15 (PC1, SDA) |
| RX | pin 16 (PC0, SCL) |
| GND | pin 8, 11 or 18 (GND) |

Levels are 3.3 V.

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

| SPEED code | bit-bang (default) | hardware |
|---|---|---|
| 0 | ~20 kHz | 20 kHz |
| 1 (default) | ~50 kHz | 100 kHz |
| 2 | ~100 kHz | 400 kHz |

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

1. Start the **microsnander** app on the Flipper. The main screen shows the pins, the engine and
   speed, the counters and `USB: off / on / open` (open = a host program has the port open).
2. Board that boots normally (Aqara G3, SSC336Q): its console echoes the clock and blocks the
   ISP once the boot loader runs, so the ISP has to be enabled within a few ms of power-on.
   With the board powered off, press **OK** (menu) → **SigmaStar: start at power-on**. Wait for
   `Power the board ON now` (0x49 silent for 300 ms), then power the board on. The app polls
   0x49 every ~0.2 ms (back to back at the slower speeds), runs the start sequence and shows
   the result of each step and the flash ID (the G3 gives `2C 24`; the write of 0x45 there
   fails, which is expected). **Back** cancels the wait. The start always runs bit-banged at the
   current speed code; the selected engine comes back afterwards.
3. Run microsnander on the host, for example:

   ```sh
   microsnander -P flipper -m sigmastar <the usual microsnander options>
   ```

   After the on-device start microsnander's own MSTAR is refused ("bridge on already"); it goes
   on, that is expected.
4. Press **Back** on the Flipper to leave the app; the CLI comes back on the USB port.

To read faster once the ISP bridge is on, switch **Engine** to hardware in the menu and use
speed code 2 (400 kHz). The speed can be changed in the menu (**Speed**, Left/Right) or by the
host (SPEED command).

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
