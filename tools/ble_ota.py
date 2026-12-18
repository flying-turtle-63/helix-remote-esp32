"""Mise a jour du firmware de l'Atom par BLE (signee). Usage : python ble_ota.py firmware/build/atom_v8.bin
La cle HMAC est lue dans firmware/ota.key (ou $HELIX_OTA_KEY) (jamais versionnee) ; le firmware refuse toute image non signee."""
import os, asyncio, hashlib, hmac, struct, sys, time
from pathlib import Path
from bleak import BleakScanner, BleakClient
U = lambda n: "45540000-0000-3856-0046-54410001" + "8e1%d" % n
OTAC, OTAD = U(7), U(8)
async def main(path):
    img = Path(path).read_bytes(); key = bytes.fromhex(Path(os.environ.get("HELIX_OTA_KEY", Path(__file__).resolve().parent.parent / "firmware" / "ota.key")).expanduser().read_text().strip())
    sha = hashlib.sha256(img).digest(); size = struct.pack("<I", len(img))
    mac = hmac.new(key, b"OTA1" + size + sha, hashlib.sha256).digest()
    d = await BleakScanner.find_device_by_filter(lambda d, a: (d.name or a.local_name or "") in ("Helix-remote", "TESLA-V8"), timeout=15)
    if not d: raise SystemExit("Helix-remote introuvable")
    async with BleakClient(d) as c:
        await c.write_gatt_char(OTAC, b"S" + size + sha + mac, response=True)
        chunk, t0 = 160, time.time()
        for i in range(0, len(img), chunk):
            await c.write_gatt_char(OTAD, img[i:i + chunk], response=True)
            if (i // chunk) % 200 == 0: print("%d%%" % (100 * i // len(img)), flush=True)
        st = bytes(await c.read_gatt_char(OTAC)); recv = struct.unpack("<I", st[1:5])[0]
        print("recu", recv, "/", len(img), "etat", st[0])
        assert recv == len(img), "transfert incomplet"
        try: await c.write_gatt_char(OTAC, b"E", response=True)
        except Exception as e: print("fin :", e)
        print("OTA envoyee en %.0f s : l'Atom redemarre" % (time.time() - t0))
asyncio.run(main(sys.argv[1]))
