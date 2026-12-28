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
- uses that port as a bidirectional UART console on the same board wiring, at 9600 to 921600 baud;
- runs single I2C transactions on pins 15/16 (the Flipper's internal pull-ups on) with one of
  two engines: **bit-bang** (works like Linux i2c-algo-bit, ~20/50/100 kHz) or the
  STM32 **hardware** I2C (20/100/400 kHz, with 400 kHz selected at startup);
- shows USB and ISP state, byte and error counters, and the latest I2C transfer;
- walks you through **Start SigmaStar ISP**: it catches the board's power-on and enables the ISP
  before the boot loader starts (needed on boards that boot normally, such as the Aqara G3);
- asks before an exit, a mode switch or an ISP start that would interrupt the host.

## Firmware

The app builds from the same source for both firmware versions below. Each needs its own FAP.
On official 1.5.1, the loader rejects the Momentum build with `ApiTooOld`.

| Firmware | API | Build target | FAP |
|---|---|---|---|
| Official 1.5.1 | 88.2 | `official` | `dist/official-1.5.1/microsnander.fap` |
| Momentum `mntm-011` | 86.0 | `momentum` | `dist/momentum-mntm-011/microsnander.fap` |

Checked on official 1.5.1 with a SigmaStar board on 28 December 2026, partly on test builds of the
same code: screens, menus and dialogs; a 128 KiB NAND read at 400 kHz with 10 kΩ pull-ups,
compared with a reference; the ISP start from I2C and from UART; the UART boot log (at 115200); and
**Vibro & sound** (the failure signal was not observed on the device). UART TX to the board was
not rechecked, and other [baud rates](#baud-rate) were checked only inside the Flipper. On Momentum
`mntm-011`, the app starts and enables the SigmaStar ISP; flash reads and the UART console were not
checked there with this version. The pull-up measurements below were made on Momentum `mntm-011`
with an earlier version of the app.

## Build and install

Built FAPs for both firmware versions are on the
[Releases](https://github.com/SergeyZh/flipper-microsnander/releases) page.

Building them needs Python 3 and [ufbt](https://github.com/flipperdevices/flipperzero-ufbt).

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

Both modes use 3.3 V logic. The **Wiring** item in the app's menu shows this table on the Flipper.

### UART console

In the app, press **OK** to open the menu and choose **Switch to UART console**. The app swaps
LPUART1 TX and RX in hardware to match the wiring above. Keep the same three wires and any 10 kΩ
I2C pull-ups connected.

Once the USB serial port reappears, open it in a terminal at the board's rate, usually
**115200 baud**, with flow control disabled. You can read the board's boot log and type into its
console. For example, run `picocom --baud 115200 /dev/cu.usbmodemflip_XXXX1` on macOS, using the
port for your Flipper.
The **TX** and **RX** counters show bytes sent and received by the Flipper's UART since the app
started. The display backlight stays on while the app runs on USB power.

Close the terminal and choose **Switch to I2C** to return. USB reconnects on each switch.
**Start SigmaStar ISP** also works from UART mode: it switches the app to I2C, where it stays.

microsnander needs no manual switch: close the terminal and run it. If the first packet after the
port is opened is exactly microsnander's greeting (`01 00`), the app switches to I2C by itself,
without reconnecting USB; the greeting does not go to the board. Anything else, and the same bytes
later, goes to the board as usual. The app does not return to UART by itself.

#### Baud rate

The menu item **Baud rate** (Left/Right) sets the UART rate; it takes effect at once:

- **Auto** (the default): the rate of the serial port on the computer, also when it changes while
  the port is open. Any rate from 9600 to 921600 works, not only the usual ones; outside this range
  the previous rate stays. Until the computer sets a rate it is 115200.
- **9600, 19200, 38400, 57600, 115200, 230400, 460800 or 921600**: this rate, whatever the
  computer sets.

The UART screen shows the rate in use. The format is always 8N1, whatever the port settings on the
computer. The choice is not kept between launches.

Data that the Flipper has received from the computer before a change still goes out at the old rate.
Data still queued on the computer may go out at the new one, so in a script pause before changing it.

Measured inside the Flipper (UART output looped back, not through a board) on official 1.5.1 with
macOS, continuous flows of 3 s at 230400, 460800 and 921600 and of 60 s at 921600: no byte lost in
either direction, with both directions busy too. Limits:

- From the computer to the board, the Flipper slows the computer down instead of losing data. At
  921600 it sent at about 75% of the line rate, and at about half while its menu was in use.
- The board cannot be slowed down. If the computer stops taking data, the app's buffer lasts for
  44 ms at 921600 (0.35 s at 115200); later bytes are lost and the UART screen shows how many (see
  [Screens and menu](#screens-and-menu)). macOS took everything even from a port that the
  program did not read for 8 s. With the port closed, received bytes are dropped.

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

## Screens and menu

The top line of the I2C and UART screens shows the USB state: `USB: off`, `USB: on` (connected) or
`USB: open` (the host has the port open).

**I2C screen:**

- `ISP: OK` or `ISP: ?` (not confirmed), see below;
- engine and speed (`HW 400 kHz`, `BB 100 kHz`) and the latest transfer: `W` (write), `R` (read)
  or `P` (address probe), the address and `OK`, `NACK` or `BUS ERR`; `No transfers` at first;
- `WR` and `RD`: data bytes of the host's successful writes and reads;
- `NACK` and `ERR` (bus errors) since launch; above 99 shown as `NACK>99`, `ERR>99`.

**UART screen:** the [baud rate](#baud-rate) in use (`Auto 115200 8N1`, or `921600 8N1` if chosen in
the menu), then `TX` (pin 16) and `RX` (pin 15) byte counters. `Lost 1 234` instead of `Bytes`: so
many bytes from the board (`Lost>9 999`: more than that) came while the port was open but did not
reach the computer, because it did not take them in time. `RX` includes them. The count starts anew
each time the port is opened and stays on the screen after it is closed. Errors on the UART line
itself are not counted.

**Menu** (**OK**; Up/Down to move, **Back** to close):

| I2C mode | UART mode |
|---|---|
| Start SigmaStar ISP | Switch to I2C |
| Switch to UART console | Start SigmaStar ISP |
| Engine: Hardware / Bit-bang | Baud rate |
| Speed | Vibro & sound: On / Off |
| Vibro & sound: On / Off | Wiring |
| Wiring | |

Left/Right changes **Engine**, **Speed**, [**Baud rate**](#baud-rate) and
[**Vibro & sound**](#vibro--sound); **OK** runs the other items. With 400 kHz selected, the
highlighted **Speed** row reads `400 kHz, ext. PU`: add [external pull-ups](#pull-ups).

**Back** on the I2C or UART screen exits the app. The app asks first, on exit, mode switch and ISP
start (including **Retry**), if the host is busy: in I2C mode, its latest transfer is less than
2 s old; in UART mode, it has the port open. **Left** or **Back** is **Stay**, **Right** confirms.
The host's EXIT command does not ask.

Two messages (close with **OK** or **Back**):

- `ISP start cancelled`: the host sent an I2C read, write or probe while the app was waiting for
  the board, and took over the bus;
- `UART unavailable`: the system is using LPUART; the app stays in I2C mode.

### `ISP: OK`

It is set when the app finds the ISP bridge already on at launch (it reads the flash ID), or when
**Start SigmaStar ISP** succeeds. It is cleared when a new start begins (even if you then cancel
it) or fails, and when a host read or probe of 0x49 fails (NACK or bus error). A failed write does
not clear it. The app does not poll the board: after a power-off `ISP: OK` stays until such a read
or probe. A start done by the host does not set it. When the app checks the flash ID for
microsnander (see [Use with microsnander](#use-with-microsnander)), the result sets or clears it.

`ISP: ?` means that the app has not confirmed the ISP, not that the ISP is off.

### Vibro & sound

`On` (the default): the app vibrates and plays sounds during an ISP start. `Off`: it does neither,
and only the LED shows success (three green flashes) or failure (three red flashes), visible over
the charging indicator while USB powers the Flipper. The Flipper's own notification settings are
not changed and still apply.

This is the only setting kept between launches. The app writes it on exit, if it has changed, to
`apps_data/microsnander/settings` on the SD card (the folder is named after the FAP file). Without
an SD card or a readable file it is `On`.

## Start SigmaStar ISP

A board that boots normally (Aqara G3, SSC336Q) echoes the I2C clock on its console once the boot
loader runs, which blocks the ISP, so it has to be enabled within a few ms of power-on. Choose
**Start SigmaStar ISP** in the menu:

1. **Step 1/2, `Turn board power OFF`.** The app waits until 0x49 has been silent for 300 ms
   (`0x49 still answers` while it has not). With the board already off this step passes at once.
   If 0x49 still answers after 10 s, the screen adds `Already off? Check wiring`: with nothing
   connected, noise on SDA can look like an answer.
2. **Step 2/2, `Turn board power ON`.** The screen shows how long the app has waited for 0x49;
   after 10 s it adds `No answer? Check wiring`.
3. `Starting ISP`: the app has detected the board and runs the start sequence.
4. **`ISP ready`** with the flash ID. Close it with **OK** or **Back**; the first host read, write
   or probe closes it too.

The Flipper vibrates at step 2 and signals success or failure (subject to its notification
settings and [**Vibro & sound**](#vibro--sound)), so you can watch the board. **Left** or **Back**
cancels the wait and returns to the menu. The app polls 0x49 every ~0.2 ms (back to back at the
slower speeds) and always uses bit-bang at the current speed code, then restores the selected
engine.

**`ISP start failed`** (no valid flash ID) shows the sequence time, the results for the debug port
(0x59) and the ISP bridge (0x49), `OK` or the number of steps passed, and the flash ID or its
error. **Left** (or **Back**) returns to the menu, **OK** retries, **Right** opens the **ISP log**:
all 18 transactions with their results, starting where the first unexpected failure is visible.
Up/Down scrolls, **Left** or **Back** closes it. `NACK (usual)` on `59 W 45` is normal. A host
read, write or probe switches either screen to the I2C screen.

## Use with microsnander

The `-P flipper` programmer comes with the microsnander fork
[SergeyZh/microsnander](https://github.com/SergeyZh/microsnander/tree/flipper), branch `flipper`
(offered to OpenIPC/microsnander as a pull request).

1. Start the **microsnander** app on the Flipper. If it shows `ISP: OK`, go to step 3. UART mode is
   fine too: microsnander switches the app to I2C.
2. Run [Start SigmaStar ISP](#start-sigmastar-isp).
3. Once `ISP ready` or `ISP: OK` appears, run microsnander on the host, for example:

   ```sh
   microsnander -P flipper -m sigmastar -S 400K <the usual microsnander options>
   ```

   An ISP that is on already refuses microsnander's own start, and the debug port 0x59 may be
   silent. The app then reads the flash ID and, if it is valid, answers OK, so microsnander prints
   no false errors. With the ISP off, microsnander gets the real answers and stops with its message.
   If the board was printing without pauses when microsnander switched the app from UART mode, it
   may say `does not answer as the microsnander app`: run it again, the app is in I2C mode by then.
4. Press **Back** on the Flipper to leave the app (it asks first right after a transfer); the CLI
   comes back on the USB port.

The app starts in hardware mode at 400 kHz. Use the [10 kΩ pull-ups](#pull-ups) at that speed.
The speed can be changed in the menu (**Speed**, Left/Right) or by the host (SPEED command).

## Test script

`tools/bridge_test.py` (Python 3 + pyserial) checks the app over USB: HELLO, SPEED, a scan of
0x00–0x7F with the address probe, STATE and a set of malformed requests. If the CLI answers
instead of the app, it says so.

```sh
.venv/bin/python tools/bridge_test.py                 # autodetects /dev/cu.usbmodemflip_*
.venv/bin/python tools/bridge_test.py --port /dev/ttyACM0 --speed 0
.venv/bin/python tools/bridge_test.py --exit          # end with EXIT: quits without asking, CLI returns
```

In your own host scripts, open the port once and keep it open: on official 1.5.1, opening and
closing it several times in quick succession while the app is closed (right after its exit too)
reboots the Flipper with `furi_check failed`. Six reopenings in a row with the app running caused
no failure, which is no guarantee.

## Protocol

[PROTOCOL.md](PROTOCOL.md): framing, commands, statuses, pins and the SigmaStar start sequence.

## Releasing

1. Set `fap_version` in `application.fam` (`major.minor`), commit and push `main`.
2. Push a tag with the same version: `git tag -s v1.2 -m "1.2" && git push origin v1.2`.
3. GitHub Actions builds both FAPs and creates a draft release. Check it and publish it.

## License

[MIT](LICENSE).

The FAP includes two fonts from [u8g2](https://github.com/olikraus/u8g2):

- `u8g2_font_t0_11b_mr`, derived from
  [UW ttyp0](https://people.mpi-inf.mpg.de/~uwe/misc/uw-ttyp0/): its license,
  [LICENSE-ttyp0.txt](LICENSE-ttyp0.txt), must accompany copies, including copies of the FAP;
- `u8g2_font_4x6_mn`, from X11 misc-fixed: "Public domain font. Share and enjoy."
