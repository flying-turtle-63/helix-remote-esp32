# helix-remote-esp32

A wireless remote for the **Helix V EIGHT DSP MK2** (and, in theory, other Audiotec Fischer ACO-platform DSP amplifiers: Helix, Match, Brax). An **M5Stack AtomS3 Lite** (ESP32-S3) plugged into the amplifier's USB port bridges to Bluetooth LE, and a web page on your iPhone controls volume, mute, subwoofer level, balance and preset, shows supply voltage and temperature, and writes the output EQ. Once installed in the car, nothing needs to be taken apart to adjust it.

> **Independent, unofficial project**, not affiliated with Audiotec Fischer. It writes directly into the DSP's memory: a wrong value can damage speakers. Use at your own risk. See "Safety" below.

## Why
The official DSP PC-Tool is a desktop application that needs a computer plugged into the amplifier's USB port. Here the Atom talks to the amplifier over USB (the amplifier is the USB device, the Atom is the host; a USB-C adapter with a data port and a power-only port feeds the Atom its own 5 V), and the phone talks to the Atom over BLE, so everything can be adjusted from the phone without a computer.

## Smartphone interface
<img src="docs/screenshot-en.png" alt="Smartphone interface: volume, mute, subwoofer, balance, presets, voltage and temperature" width="320">

The interface is available in English and French. It follows the phone's language, and the **EN / FR** button in the *Advanced* section switches it (`?lang=en` or `?lang=fr` in the address forces it). The French version is in `docs/screenshot.png`.

Screenshot rendered with sample values and no amplifier connected. From top to bottom: connection status, volume with ±3 dB steps and quick presets 0 / −10 / −20 / −30 dB, mute, subwoofer level and left/right balance, preset buttons 1 to 4, supply voltage and temperature tiles with alerts, and an *Advanced* section (reload the preset, language, log). Output EQ is not in the interface yet: use `tools/ble_v8.py eqdip` / `eqflat`.

## Architecture
```mermaid
flowchart LR
    P["iPhone<br/>Bluefy + index.html<br/>(Web Bluetooth)"] -- "BLE GATT<br/>CTRL / STATE / CMD / OTA" --> A["AtomS3 Lite<br/>ESP32-S3<br/>USB host + NimBLE"]
    A -- "USB CDC-ACM<br/>42/43 frames" --> V["Helix V EIGHT DSP MK2<br/>ADAU1452 DSP"]
    S["5 V USB supply<br/>(power only)"] --> AD["USB-C adapter<br/>data + power ports"] --> A
    V --> O["Outputs A to H<br/>amplifiers / speakers"]
    M["Mac / Python<br/>ble_v8.py, ble_ota.py"] -. "BLE (one connection at a time)" .-> A
```

The Atom keeps the state (volume, mute, preset, base gains) in NVS, applies it to the DSP gain cells and only lets whitelisted frames through. The phone never talks to the V8 directly.

## Tested hardware and software
| Item | Version tested |
|---|---|
| Amplifier | Helix V EIGHT DSP MK2, firmware `2026.11.09-15:50` |
| Bridge | M5Stack AtomS3 Lite (ESP32-S3), USB host mode (CDC-ACM), ESP-IDF 5.5.4 + NimBLE firmware |
| Phone | iPhone 17, **Bluefy** app (Safari does not support Web Bluetooth), full-screen mode |
| Development computer | MacBook Pro (macOS), Python 3, `bleak`, `atf-dsp-sdk` |
| Measurement | UMIK-1 microphone, WiiM Mini streamer over Toslink into the V8 |

The V8 identifies itself with `08 01`: model `VEIGHTMK2`. Other ACO models share the same protocol but were **not tested here** (Match, Helix DSP Ultra, etc.).

## What was tested (bench, a single speaker on output A)
- **Protocol**: framing, identify, current preset read (`28 40`), telemetry (`28 50`), and all 14 read-only GET commands of the SDK ran without error.
- **Volume, mute, subwoofer level**: written to the per-output gain cells (`MOD_OUTPUTMUTE_ALG0_MUTE0..7`), confirmed by ear. The SDK's "remote volume" cells have no effect.
- **Digital routing** (input matrix): write and read-back OK.
- **Presets**: switching between two presets stored in the amplifier, with gains muted, waiting for the load, reading the base gains back and ramping the volume up. Fixed bug: the V8 ignores re-selecting the preset that is already active.
- **Persistence**: volume, preset and base gains are saved in the Atom's NVS and restored when the V8 starts.
- **Signed OTA update over BLE** (HMAC-SHA256 + SHA-256, automatic rollback if the firmware does not validate itself within 20 s), about 4 minutes.
- **Output EQ**: writing the 5 coefficients of a biquad into `MOD_EQUALIZER_EQ_<out>1_ALG0_STAGE<n>_{B0,B1,B2,A1,A2}`. Test: a −9 dB notch at 1.6 kHz on output A, measured with a microphone. The peak of +7.5 dB (relative to 1 kHz) became −1.9 dB, about −9.4 dB. Return to flat verified.
- **iPhone page**: dark theme, full screen in Bluefy, voltage and temperature tiles with alerts, preset buttons.

## What is NOT validated
- Left/right **balance** direction (assumption: outputs A, C, E are left, B, D, F are right), **subwoofer** level and the contents of presets 3 and 4: only one speaker on the bench, to be checked by ear in the car.
- **Temperature**: the value `0x010E` is read as 27.0 °C, not cross-checked with a probe.
- **Voltage**: a −0.30 V offset calibrated at a single point (12.19 V on a multimeter versus 12.49 V read). To be rechecked around 13.8 V.
- Volume recovery after the Atom reboots: implemented, not confirmed by ear.
- Internal sample rate (48 kHz assumed): consistent with the 1.6 kHz notch measurement, not confirmed otherwise.
- Level meters read over the serial port stay frozen (the PC-Tool triggers an update we do not send), and the `2A 03` block is static configuration.

## Safety
- **The firmware only allows whitelisted writes**: output gains capped at −10 dB, input matrix capped at 0 dB, preset selection, and output EQ with bounds. Any other frame is refused.
- **Never write an EQ coefficient without muting the output.** A biquad is written as 5 cells, and the intermediate states can be unstable. A loud "pop" happened during a manual test. The firmware therefore mutes the output, writes A2, A1, B2, B1, B0 with a read-back of each cell, rejects an unstable biquad, and resets the stage to flat on failure before restoring the gain.
- **Do not use the `29 …` commands** (the V8's remote mode): they mute the amplifier. `0E` (reset) and `07` (unlock) are not exposed.
- Writes go to the **DSP RAM**: they are lost when the V8 loses power and overwritten when a preset is loaded.
- Only one BLE connection at a time: close the page before using a Python client.

**Step-by-step setup: see [INSTALL.md](INSTALL.md).**

## Repository contents
- `index.html`: the page (Web Bluetooth), served by GitHub Pages. Open the site's address in Bluefy.
- `firmware/`: AtomS3 Lite firmware (ESP-IDF 5.5, NimBLE, USB host). Build with `bash firmware/build.sh` (adapt the ESP-IDF paths). Copy `main/secret.h.example` to `main/secret.h` with a random 32-byte HMAC key: it signs OTA updates and must never be published. First flash over cable with the Atom in download mode (hold the button while plugging in), then `esptool … write_flash "@flash_args"`.
- `tools/ble_v8.py`: Python client (bleak): status, volume, presets, `eqdip <output> <Hz> <dB> <Q>`, `eqflat <output>`. `tools/ble_ota.py`: signed OTA update.

Atom LED: orange = waiting for the V8, green = V8 open, red = error, purple = OTA in progress, brief blue = BLE client connected.

## Protocol
Command frame `42 LEN ~LEN 01 payload SUM` (LEN = payload + 1, SUM = sum of the payload modulo 256), response `43 LEN ~LEN 01 payload SUM`. Cell read `02 00 hi lo 00 00 00 00`, cell write `03 00 00 hi lo d0 d1 d2 d3` (8.24 fixed point: `0x01000000` = 0 dB), preset select `1F 00 00 09 00 idx 00 00`. Cell addresses come from the SDK's parameter file for the model.

## Credits and inspiration
This project builds on the protocol reverse-engineering published by **Christian Probst**: [sqdk/atf-dsp-sdk](https://github.com/sqdk/atf-dsp-sdk) (Python SDK, MIT license). Without its frame format, per-model parameter tables and encoding documentation, this bridge would not exist. The SDK was used to validate every command on the hardware before it went into the Atom firmware.

## License
See `LICENSE`. No warranty; not affiliated with Audiotec Fischer GmbH.
