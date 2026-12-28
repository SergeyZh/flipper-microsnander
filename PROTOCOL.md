# Flipper I2C bridge protocol, version 1

The Flipper Zero app ("microsnander", repo ~/IdeaProjects/flipper-microsnander) turns the Flipper
into a USB→I2C master for microsnander (`-P flipper`), first of all for the SigmaStar ISP
(`-m sigmastar`, bridge at 0x49, debug port 0x59).

## Transport

The commands below are available in **I2C** mode. In **UART** mode the same CDC port carries
raw serial bytes in both directions, always 8N1; there the port's line coding sets the UART rate
(9600 to 921600), unless a rate is chosen in the app's menu. The app reconnects USB when switching
modes. Starting the SigmaStar ISP from the menu in UART mode switches the app to I2C mode, where it
stays.

A host can also leave UART mode by greeting the app: if the first USB packet after the port is
opened (DTR goes on), or after UART mode begins, is exactly a HELLO request (`01 00`, nothing more,
not split), the app switches to I2C mode and answers it. USB does not reconnect, the port stays
open, and the greeting does not go to the board. Any other first packet, and a HELLO after it, are
serial data for the board. The app does not return to UART mode by itself.

Data from the board that the app has not passed to USB by then is dropped. What it has passed (up to
one packet of 64 bytes in the endpoint, and whatever the host's system has buffered) cannot be taken
back and comes before the answer. So a host should drain the port before HELLO, and if the board
keeps printing, a first HELLO may still get a wrong answer; a second attempt is then in I2C mode.

- USB CDC ACM of the Flipper, VID:PID 0483:5740, **CDC channel 0** in the single-CDC config.
  While the app runs it takes channel 0 away from the CLI (as the GPIO → USB-UART bridge app
  does for channel 0) and gives it back on exit. Host side: the data interface's two bulk
  endpoints; in I2C mode the line coding / baud rate do not matter. The host may set DTR; the app
  must not depend on it.
- Strict request/response: the host sends one request, waits for its response (timeout 1 s),
  only then sends the next. Bytes are raw binary, no framing beyond the headers below.

## Frames

Request:  `cmd` (1) · `len` (1) · payload (`len` bytes, 0..255)
Response: `cmd | 0x80` (1) · `status` (1) · `len` (1) · payload (`len` bytes)

Status: 0 OK · 1 NACK (the address or a data byte was not acknowledged) · 2 bad request
(unknown cmd, wrong length, over the limit) · 3 bus error / timeout · 4 unsupported.

A host that gets anything else (for example the CLI banner/prompt of a Flipper with the app not
running) must say so plainly: "start the microsnander app on the Flipper".

## Commands

| cmd | name | request payload | response payload (status 0) |
|---|---|---|---|
| 0x01 | HELLO | — | `"I2CB"` · proto version (1) = 1 · max data bytes per transaction (1) = 64 |
| 0x02 | SPEED | code (1): 0, 1, 2 (see "I2C engines" below); 3 (750 kHz) → status 4 | — |
| 0x03 | WRITE | addr7 (1) · data (1..64) | — |
| 0x04 | READ | addr7 (1) · n (1) = 0..64 | n bytes |
| 0x05 | STATE | — | isp_started (1): 1 if the on-device SigmaStar start (below) succeeded since the app started, else 0 |
| 0x06 | EXIT | — | — (the app sends the response, then exits and gives CDC channel 0 back to the CLI, as Back does) |

- One WRITE or READ is exactly one I2C transaction: START, address, data, STOP. No repeated
  start, no combined transactions. There are two exceptions, see "An ISP that is on already".
- READ with n = 0 is the address probe: the address goes with the **read** bit, one byte is
  read and NACKed, the data is dropped; status 0 if the address was ACKed, 1 if not. (A
  zero-length transfer is not used: some controllers report it as done for every address.)
- WRITE with no data is a bad request (status 2).
- Default after the app starts: hardware I2C3, speed code 2 (400 kHz).
- EXIT (0x06) is an addition to version 1 made in the app repo (the version stays 1; a host that
  does not use it is not affected). It lets a script give the port back to the CLI without
  pressing Back on the Flipper; unlike Back, it never asks for confirmation. On start and on
  exit the app reconnects USB, so the port disappears and comes back (about a second).
- A request cut off partway (a killed host, or a modem manager sending "AT\r", which reads as
  cmd 0x41 len 0x54) is dropped once no new bytes have come for ~100 ms, so the next request
  is parsed from its first byte.

## An ISP that is on already

An ISP bridge that is on refuses to be started again, and its debug port may not answer. For a host
that attaches to it these are not errors, so in two cases the app checks the ISP before it answers:

- WRITE of exactly `"MSTAR"` to 0x49 that fails;
- the address probe of 0x59 that fails, if the app shows **ISP: OK** and the host's previous WRITE
  or READ was a successful probe of 0x49. (In a scan of all addresses the previous one is 0x58, so a
  scan gets the real answer.)

The request itself always goes to the bus first; if it succeeds, nothing is added. The check is 0x49
WRITE 12 (the end of a command that may be open), and only if that is acknowledged 0x49 WRITE
10 9F 00, WRITE 11, READ 2, WRITE 12, on the selected engine and speed. If all of it passes and the
flash ID is not FF FF or 00 00, the response has status 0 and the app shows **ISP: OK**. Otherwise
the response has the status of the original request and the app shows **ISP: ?**. The check adds
at most ~0.1 s. The app counts the request once, with the status that the host got.

These transactions are sent to 0x49 in no other case, except the check at app launch and the
on-device start: an ordinary I2C device may have this address.

## I2C engines (app side)

The app has two I2C engines on the same pins. The engine is chosen in the app's menu, not by the
protocol; SPEED codes mean different clocks per engine:

| code | bit-bang | hardware (STM32 I2C3, default) |
|---|---|---|
| 0 | ~20 kHz | 20 kHz |
| 1 | ~50 kHz | 100 kHz |
| 2 | ~100 kHz | 400 kHz (~280 kHz with the internal pull-ups only) |

- **Bit-bang** works like Linux i2c-algo-bit: lines are driven low or released, SCL is waited
  for after release (clock stretching, 10 ms timeout → status 3), SDA is sampled while SCL is
  high, no arbitration or bus-busy checks. Status 3 means only "SCL stayed low". The bit-bang
  clocks are nominal (half-period 25/10/5 µs); the real clock is a little slower.
- **Hardware** is the STM32 I2C3: it reports bus errors and lost arbitration (status 3) and
  waits for a busy bus. On the Aqara G3 it cannot catch the ISP at power-on, and while the
  bridge is on it gives status 3 at 0x59–0x5B where the Raspberry Pi's i2c-gpio got ACK at
  0x59. With the bridge already on it reads the flash fastest: ~16 KB/s at 400 kHz against
  ~6.7 KB/s at 100 kHz.

## Electrical (app side)

- External I2C of the Flipper: SDA = PC1 = **pin 15**, SCL = PC0 = **pin 16**, GND = pin 8/11/18, 3.3 V.
- The app enables the internal pull-ups on PC0/PC1 (open drain, ~40 kΩ). They are enough up to
  100 kHz. For 400 kHz add 10 kΩ from SDA and from SCL to 3.3 V (pin 9): with the internal ones
  alone a bit that is 1 is sometimes read as 0, with no error (on the G3, hardware engine, a
  128 KB block: 3 bad reads of 11; with 10 kΩ, 60 right of 60, about 25 KB/s). No strong
  external pull-ups: on the G3 the SoC's TX pad cannot pull a 1.8 kΩ pull-up low (seen on a
  Raspberry Pi). 4.7 kΩ was not tried. A host should read twice and compare (microsnander `-v`):
  nothing checks the bytes on the wires.
- Wiring to a SigmaStar board: board TX → SDA (pin 15), board RX → SCL (pin 16), GND → GND.

## On-device SigmaStar start (app menu, not a protocol command)

On a board that boots normally (Aqara G3, SSC336Q) the console echoes the SCL clocks back on
SDA once it runs, and every write fails. What works (verified on the G3 with a Raspberry Pi):
start the bridge within a few ms of power-on, before the IPL prints. The app's menu item
**Start SigmaStar ISP** does that:

0. always uses the bit-bang engine at the current speed code, whatever engine is selected (the
   selected engine is back once the start is done or cancelled);
1. polls 0x49 with the address probe (READ n = 0) every ~0.2 ms (or back to back when a probe
   takes longer: ~0.4 ms at ~50 kHz);
2. once 0x49 has been silent ≥ 300 ms (the screen then asks to turn the board on) and answers
   again (the board was just powered on), runs at once, ignoring individual failures (on the G3
   the write of 0x45 fails, the rest pass):
   - 0x59 WRITE "SERDB"
   - 0x59 WRITE 81, 83, 84, 53, 7F, 35, 71 (each a separate one-byte write)
   - 0x59 WRITE 10 00 00 0E 12 00 00; 0x59 WRITE 10 00 00 0E 12 00; 0x59 READ 1 (expect 00)
   - 0x59 WRITE 34; 0x59 WRITE 45
   - 0x49 WRITE "MSTAR"
   - check: 0x49 WRITE 10 9F 00; 0x49 WRITE 11; 0x49 READ 2 (the G3 gives 2C 24); 0x49 WRITE 12
3. restores the selected engine. The start succeeds if the flash ID read is ACKed and is not
   FF FF or 00 00: the app sets isp_started = 1 and shows "ISP ready". Otherwise it shows
   "ISP start failed", with a log of all the steps.

A valid USB WRITE or READ, including an address probe, takes the bus from the start screens:

- while waiting for the board, it ends the wait, restores the selected engine before touching the
  bus, and the app shows "ISP start cancelled";
- on "ISP ready", "ISP start failed" or the log, the app switches to the I2C status screen.

HELLO, SPEED and STATE do not end the wait. The start sequence itself is not interrupted: requests
that arrive while it runs are handled after it. Before a start from the menu (or a retry), the app
asks for confirmation if the host's last I2C transaction is less than 2 s old (in UART mode: if
the host has the port open).

The I2C status screen shows **ISP: OK** after a successful start, or if at app launch the flash ID
reads through an already-active bridge. It changes to **ISP: ?** when a new start begins or fails,
or when a USB READ or probe of 0x49 ends with status 1 or 3 (a failed WRITE does not count). A check
for the host (see "An ISP that is on already") sets it either way. `?` means that the app has not
confirmed the ISP, not that it is off. STATE is separate: isp_started reports only a successful
on-device start and is not cleared while the app runs.

The bus stays usable over USB after it: microsnander's own attach then gets OK for its MSTAR,
although the bridge refuses it (see "An ISP that is on already").

Measured on the G3 through a Raspberry Pi (i2c-gpio, ~25-40 kHz): with the old microsnander,
which sent 0x11 before every read call, the SPI NAND read as `24 24 24`; one 0x11 per command
fixes it (commit a09a124 on branch rpi-i2c). Expected chip: MICRON MT29F2G01, ID 2C 24,
256 MB; block 0 starts with "MSTARSEMIUSFDCIS".
