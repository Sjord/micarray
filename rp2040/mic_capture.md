# Sipeed 6+1 microphone array on RP2040 / Pico

Notes from bringing up the Sipeed R6+1 I2S microphone array with a Raspberry Pi Pico.

## Hardware

- Board: Sipeed 6+1 MicArray, 7 × MSM261S4030H0R digital MEMS microphones.
- 12 × SK9822 LEDs (unused so far).
- On-board 3.3 V LDO marked `662K` (XC6206-3V3 class), fed from the board's `5V` pin.
- Mic logic and data are 3.3 V.
- The board has two 5-pin headers, `P2` and `P1`. They are **not** in the same
  order as the FPC connector or the schematic's `J4` representation.

### Board header pinout (from the silkscreen)

`P2` (top to bottom):

| Pin | Signal |
|---|---|
| 1 | `LED_CK` |
| 2 | `MIC_D0` |
| 3 | `MIC_D2` |
| 4 | `MIC_WS` |
| 5 | `5V` |

`P1` (top to bottom):

| Pin | Signal |
|---|---|
| 1 | `LED_DA` |
| 2 | `MIC_D1` |
| 3 | `MIC_D3` |
| 4 | `MIC_CK` |
| 5 | `GND` |

The on-board schematic shows `CHIPEN` tied high for all mics, so there is no
enable pin to drive. The mic `L/R` pins are hard-wired: `MIC_D0`/`D1`/`D2`
carry a left/right pair, `MIC_D3` carries only the center mic on the right
channel.

The schematic has no external 100 kΩ pull-downs on the shared `SD` data lines,
although the MSM261 datasheet recommends them. The Pico's internal pull-downs
were used during bring-up. For a permanent board, add about 10 kΩ from each
`MIC_D*` line to GND, or fit the recommended 100 kΩ.

### Pico wiring used

| Pico | Mic board | Notes |
|---|---|---|
| `GP6` | `P2 pin 2` — `MIC_D0` | M0 left / M1 right |
| `GP7` | `P1 pin 2` — `MIC_D1` | M2 left / M3 right |
| `GP8` | `P2 pin 3` — `MIC_D2` | M4 left / M5 right |
| `GP9` | `P1 pin 3` — `MIC_D3` | M6 right only |
| `GP10` | `P1 pin 4` — `MIC_CK` | Pico-generated bit clock |
| `GP11` | `P2 pin 4` — `MIC_WS` | Pico-generated word select |
| `VBUS` | `P2 pin 5` — `5V` | Input to the 662K regulator |
| `GND` | `P1 pin 5` — `GND` | Common ground, essential |

The LED pins are left unconnected.

## I2S format

From the MSM261S4030H0R datasheet:

- I2S slave, MSB-first, 24-bit data in a 32-bit word.
- 64 SCK cycles per stereo frame, 32 per channel.
- `WS = 0`: left channel. `WS = 1`: right channel.
- The MSB is delayed one SCK cycle from the start of the half-frame.
- SD changes on the **falling** SCK edge; the receiver samples on the
  **rising** edge.
- SD is tri-stated after its LSB so two mics can share one data line.
- Nominal SCK is 3.072 MHz for 48 kHz.

The working Pico clock is about 3.125 MHz, giving roughly 47–48 kHz frame rate.
The WS generator adds a few instructions of overhead per half-frame, so the
actual rate is slightly below 48 kHz.

## Channel mapping

Each 32-bit captured word is one half-frame:

```
bit 31      delay bit (unused, usually 0)
bits 30..7  24-bit signed sample, MSB-first
bits 6..0   padding/tristate
```

Convert to a signed 24-bit value with:

```c
int32_t sample = (int32_t)(word << 1) >> 8;
```

The slots map to the microphones as:

| Data line | Left slot | Right slot |
|---|---|---|
| `MIC_D0` | M0 | M1 |
| `MIC_D1` | M2 | M3 |
| `MIC_D2` | M4 | M5 |
| `MIC_D3` | unused | M6 (center) |

`D3 L` being zero is normal.

## PIO implementation

The working test firmware is in `/Users/sjoerd/dev/pico/micarray/rp2040/mic_test`.

### Clocks

Two state machines on PIO0:

1. `i2s_ck`: free-running 50 % square wave on GP10.
2. `i2s_ws`: waits for exactly 32 CK rising edges, then toggles WS on GP11.

This is important. An earlier single-SM clock generator produced exactly 32 CK
risings per half but made the WS period 65 CK periods long because of extra low
instructions at the half-frame transition. WS then slowly slipped relative to
the CK grid, and every captured 32-bit word slid by one bit.

Using a separate WS state machine that counts CK edges keeps `WS = CK/64`
exactly.

### Receivers

PIO1 has four state machines, one per data line. Each receiver:

- waits for the WS edge,
- waits for the first CK rising edge,
- samples 32 bits on successive CK rising edges,
- pushes exactly one 32-bit word with an explicit `push block`.

PIO `wait` pin numbers are **relative to the state machine's `in_base`** unless
you write `gpio` explicitly. This caused a long debugging detour:

```pio
wait 1 pin 11    ; actual GPIO = in_base + 11, NOT GPIO 11
wait 1 gpio 11   ; absolute GPIO 11
```

Use `wait ... gpio N` for CK/WS when the data base pin is different.

Autopush with a 32-bit threshold also did not give a stable word boundary in
this program. An explicit `push block` after the 32 `in` instructions fixed it.
Keep autopush disabled and push explicitly.

### Capture word rate

At `CLOCK_DIV 20.0`, the test firmware captures about 94.6 kwords/s, i.e. about
47.3 kframes/s for stereo (two words per frame).

## Test firmware

Path: `/Users/sjoerd/dev/pico/micarray/rp2040/mic_test`

Build:

```sh
export PATH=/Users/sjoerd/opt/arm-gnu-toolchain-14.2.rel1-darwin-x86_64-arm-none-eabi/bin:$PATH
cd /Users/sjoerd/dev/pico/micarray/rp2040/mic_test
cmake -S . -B build -DPICO_BOARD=pico -DPICO_TOOLCHAIN_PATH=/Users/sjoerd/opt/arm-gnu-toolchain-14.2.rel1-darwin-x86_64-arm-none-eabi
cmake --build build -j
```

Flash with the Pico in BOOTSEL mode, or force reboot with `picotool`:

```sh
picotool load -f -x build/mic_test.uf2
```

Serial output is USB CDC at 115200 (baud is irrelevant for USB CDC). It prints
peak-to-peak and mean absolute level for each data line's left/right slot. With
all four data lines connected, all seven microphones respond:

```
D0 L ...  D0 R ...
D1 L ...  D1 R ...
D2 L ...  D2 R ...
D3 L ...  D3 R ...
```

## Continuous capture and USB microphone

A second firmware is in `/Users/sjoerd/dev/pico/micarray/rp2040`:

- Captures all four data lines (`MIC_D0`..`MIC_D3`) continuously.
- Uses four PIO state machines enabled in sync, each feeding its own DMA
  channel and 2048-word ring (about 21 ms).
- Converts the 24-bit samples to signed 16-bit PCM and interleaves all seven
  microphones in order M0..M6.
- Fills the TinyUSB audio endpoint from `tud_audio_tx_done_pre_load_cb`,
  one 1 ms packet at a time.
- Presents a seven-channel, 48 kHz UAC2 microphone over USB.
- Also exposes a CDC serial port that prints capture diagnostics once a
  second (`cap=`, `peak=`, `pkt=`, `frames=`), plus a vendor reset interface.

Channel order: `ch0=M0, ch1=M1, ch2=M2, ch3=M3, ch4=M4, ch5=M5, ch6=M6`.
M6 is the right slot of D3; D3's left slot is unused.

The USB descriptors are in `usb_descriptors.c`; the seven-channel UAC2
descriptor is a modified version of TinyUSB's microphone descriptor with a
custom seven-channel feature unit. macOS names the device
`Pico 6+1 Mic Array` (some tools display the `+` as `_`).

Build:

```sh
export PATH=/Users/sjoerd/opt/arm-gnu-toolchain-14.2.rel1-darwin-x86_64-arm-none-eabi/bin:$PATH
cd /Users/sjoerd/dev/pico/micarray/rp2040
cmake -S . -B build -DPICO_BOARD=pico -DPICO_TOOLCHAIN_PATH=/Users/sjoerd/opt/arm-gnu-toolchain-14.2.rel1-darwin-x86_64-arm-none-eabi
cmake --build build -j
```

Record from macOS with an explicit 48 kHz rate:

```sh
ffmpeg -f avfoundation -i ":2" -t 5 -ar 48000 -ac 7 out.wav
```

Confirmed working end to end with real audio from all seven channels
(`seven4.wav`: 7 ch, 48 kHz, every channel non-zero). Channel RMS in one
music test, for reference: ch0 322, ch1 309, ch2 355, ch3 442, ch4 436,
ch5 343, ch6 409. Neighbouring channels correlate strongly (0.93-0.98), as
expected for a compact array.

Notes:

- The device supports 48 kHz only. Apps that insist on 44.1 kHz fail, e.g.
  Audacity reports PortAudio error `-9997 Invalid sample rate` unless its
  Project Rate is set to 48000, and QuickTime can report "The operation could
  not be completed".
- `ffmpeg` launched from a detached/non-GUI shell can hang on any input
  device because macOS microphone permission (TCC) is attributed to a
  process without a usage description. Recording from Terminal.app or a GUI
  app works.
- Bit depth: capture is 24-bit, but USB is 16-bit. Seven channels at 48 kHz
  cannot carry 24-bit samples in one full-speed isochronous endpoint (the
  nominal 1008 bytes/ms plus TinyUSB's headroom becomes 1029, over the
  1023-byte limit). `MIC_USB_GAIN_DB` (default 12 dB) is applied to the
  24-bit value before the final `>> 8`, with saturation, so the extra
  resolution is used rather than discarded first.
- Frame parity matters. Each I2S frame is two words: even ring index = left
  slot, odd = right slot. Every resynchronisation of `read_idx` must keep it
  even. The backlog-drop path (`avail > CAP_WORDS / 2`) used to derive
  `read_idx` from the DMA write pointer, which can be odd; that silently
  swapped every stereo pair and made the mono channel (D3 right) read D3's
  always-zero left slot. Symptom: one channel (M6/ch6) exact zero, often
  starting or ending mid-recording when the host stalled for >10 ms. Fixed by
  masking `read_idx &= ~1u` on every path that sets it.
- The audio packet writer must run in `tud_audio_tx_done_pre_load_cb`.
  TinyUSB schedules the first isochronous transfer immediately when the host
  sends `SET_INTERFACE(alt=1)`; an empty endpoint FIFO makes that initial
  transfer fail and the host hangs on open.
- If M4/M5 (ch4/ch5) go silent while the rest work, check the `MIC_D2`
  wire and the GP8 header pin. A marginal D2 connection reads as a constant
  zero on that whole line; reseating it fixed this during development.
- The RP2040 USB device driver (TinyUSB 0.18) leaves the isochronous IN
  endpoint in a stale state when the host stops streaming, so a second open
  of the device hangs until replug. The firmware works around this by
  disconnecting and reconnecting from the main loop after streaming stops
  (`MIC_USB_RECONNECT_ON_CLOSE`, on by default). On macOS the audio device
  briefly disappears and reappears between recording sessions.

## Next steps

- Tune the actual capture rate closer to 48 kHz.
- Support 44.1 kHz (software resampling or a different I2S clock) so apps
  that demand it work without changing their project rate.
- Investigate and replace the re-enumerate-on-close workaround with a proper
  endpoint reset if TinyUSB/RP2040 support improves.
- Validate the seven-channel interleaving and relative levels with a
  multichannel recording.
- Decide whether to expose stereo, multichannel, or a beamformed output as the
  default device.

