#!/usr/bin/env python3
"""Generate the OTA signing key: writes main/secret.h (compiled into the firmware) and ota.key (used by tools/ble_ota.py).
Both files are git-ignored. Whoever holds this key can push firmware to your Atom over BLE: keep it private and back it up."""
import secrets, pathlib
here = pathlib.Path(__file__).resolve().parent
if (here / "ota.key").exists() or (here / "main" / "secret.h").exists():
    raise SystemExit("ota.key or main/secret.h already exists: refusing to overwrite (delete both to start over)")
k = secrets.token_bytes(32)
(here / "ota.key").write_text(k.hex() + "\n")
(here / "main" / "secret.h").write_text("static const uint8_t OTA_KEY[32] = {" + ", ".join("0x%02x" % b for b in k) + "};\n")
print("Wrote firmware/ota.key and firmware/main/secret.h (never publish them)")
