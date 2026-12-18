# Installation guide

Read the **Safety** section of the README first. This guide assumes a Helix V EIGHT DSP MK2 with presets already created in the PC-Tool. Other ACO models are untested.

## What you need
- Helix V EIGHT DSP MK2 (the amplifier is the USB device).
- M5Stack **AtomS3 Lite** (ESP32-S3) and a USB data cable between the Atom and the V8 (not a charge-only cable).
- The Atom's only USB port (USB-C) is used as a USB **host** towards the V8, and it also has to be powered. The tested wiring is a USB-C adapter with two USB-A sockets (host plus power pass-through):
  - Atom USB-C → adapter → **USB-A socket 1 (data)** → USB-A to **mini-USB** cable → V8 (the V8's USB port is mini-USB).
  - Adapter → **USB-A socket 2 (power delivery only)** → a regulated 5 V USB supply (a power-only cable or charger, no data lines).
  Use a data-capable cable for the V8 link. Do not power the Atom from the V8's USB port.

  **Alternative wiring with two plain cables** (no adapter):
  - **USB-C to mini-USB** cable: Atom USB-C port → V8 (data).
  - **USB-A to 4-pin PH2.0 (Grove)** cable: a regulated 5 V USB supply → the Atom's Grove port (it carries GND and 5 V; the two signal wires are not used). This is how the Atom is powered.
  Use a data-capable cable for the V8 link. Do not power the Atom from the V8's USB port. Check the Grove cable's pinout against the Atom S3 Lite's Grove port (GND, 5V, G2, G1) before plugging it in: some cables are wired differently. Untested note: the Atom's USB-C VBUS shares the 5 V rail, so the V8's mini-USB VBUS pin may see 5 V; the V8 is self-powered, but if it behaves oddly, use a cable without the VBUS wire.
- A Mac, Linux or Windows computer with Python 3.9+ for the first flash and the BLE tools.
- ESP-IDF **5.5** (tested with 5.5.4): <https://docs.espressif.com/projects/esp-idf/en/v5.5/esp32s3/get-started/>
- An iPhone (or other device) with a Web Bluetooth browser. On iPhone use **Bluefy**; Safari does not support Web Bluetooth.

## 1. Get the code
```bash
git clone https://github.com/flying-turtle-63/helix-remote.git
cd helix-remote
pip install -r tools/requirements.txt
```

## 2. Create your OTA signing key
```bash
python3 firmware/gen_secret.py
```
This writes `firmware/ota.key` and `firmware/main/secret.h`. They are git-ignored. The key is compiled into the firmware and signs every later over-the-air update. Keep it private and back it up: if you lose it you must reflash by cable. The prebuilt images of other people cannot be used with your key, so there is no binary in this repository.

## 3. Build the firmware
```bash
. $HOME/esp/esp-idf/export.sh      # adapt to your ESP-IDF install
bash firmware/build.sh
```
Output: `firmware/build/atom_v8.bin`. The first build downloads the managed components (`usb_host_cdc_acm`, `led_strip`).

## 4. First flash over USB cable
1. Unplug the Atom from the V8. Hold the Atom's button while plugging it into the computer (download mode). Its USB port is a host port, so it only shows up this way.
2. Flash everything:
```bash
cd firmware/build
python -m esptool --chip esp32s3 -b 460800 --before default_reset --after hard_reset write_flash "@flash_args"
```
Add `-p <port>` if the port is not detected. The flash layout (`partitions.csv`) has two OTA slots and rollback: a firmware that does not validate itself within 20 s is rolled back.

## 5. Connect to the V8
1. Connect the adapter as described above (data side to the V8 with the mini-USB cable, power side to the 5 V supply). Power the V8.
2. LED: **orange** = waiting for the V8, **green** = V8 detected. If it stays orange, check the cable (data), power-cycle the V8 once the cable is plugged in.
3. At the V8 start the Atom reads the current preset, restores its saved volume and ramps the sound up.

## 6. Check from the computer
```bash
python3 tools/ble_v8.py --identify      # expect model VEIGHTMK2 and the firmware date
python3 tools/ble_v8.py state           # volume, mute, subwoofer, balance, preset, V8 link
python3 tools/ble_v8.py set -20         # volume -20 dB
```
Only one BLE connection at a time: close the phone page first. The BLE device name is **Helix-remote** (your computer may cache an older name).

## 7. Put the web page on your phone
The page is static (`index.html`). Either use the public site if the author's GitHub Pages is up, or host your own copy: fork the repository, then *Settings, Pages, Deploy from branch `main`*. Open the resulting address in **Bluefy**, tap connect, choose *Helix-remote*. Bluefy has a full-screen mode that gives the page the whole screen. Add `?v=2` to the address to bypass the cache after an update.

## 8. Update the firmware later (over the air)
```bash
bash firmware/build.sh
python3 tools/ble_ota.py firmware/build/atom_v8.bin    # about 4 minutes, signed with firmware/ota.key
```
Keep the phone page closed during the update. The LED is purple while it runs; the Atom reboots on its own.

## Presets
Presets 1 to 10 are the presets stored in the V8. The remote switches with `1F 00 00 09 00 <index>`, then reads the base gains of the new preset and ramps the volume up. Volume, mute, subwoofer and balance are applied on the eight per-output gain cells, capped at the preset's own gain (−10 dB ceiling in this build, see `GAIN_CAP` in `firmware/main/main.c`). Raise the ceiling only when you know what your amplifiers and speakers can take.

## EQ
```bash
python3 tools/ble_v8.py eqdip A 1600 -9 3    # -9 dB notch at 1.6 kHz, Q 3, output A, stage 0
python3 tools/ble_v8.py eqflat A             # all 15 stages of output A back to flat
```
The firmware mutes the output during the write, so expect a short gap in the sound. EQ is held in DSP RAM only: it is lost when the V8 loses power or loads a preset. Put permanent EQ in the PC-Tool presets.

## Troubleshooting
| Symptom | What to check |
|---|---|
| LED stays orange | Data-capable USB cable, V8 powered, replug or power-cycle the V8 after the cable is connected |
| LED red | USB error: replug, then check the Atom logs (`python3 tools/ble_v8.py` prints the log) |
| Page cannot find the device | Use Bluefy, close any other BLE client (single connection), name is *Helix-remote* |
| "gains inconnus" / red LED after a preset change | Use the page's *Advanced* section, reload the preset |
| OTA refused | `firmware/ota.key` must be the key that was compiled into the running firmware |
| No sound after a preset change | Reload the preset from the page; the V8 ignores re-selecting the preset that is already active |
