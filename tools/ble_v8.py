"""Client BLE (MacBook) du pont Atom -> V8.
Lecture : python ble_v8.py [--identify | --get40 | --get50]   (sans option : STATUS + LOG)
Pilotage (ecritures RAM plafonnees par le firmware) :
  python ble_v8.py cal            # memorise les gains de sortie du setup courant (a refaire apres un changement de setup)
  python ble_v8.py status
  python ble_v8.py vol -12        # offset dB dans [-60, 0], jamais au-dessus des gains du setup
  python ble_v8.py mute | unmute
  python ble_v8.py setup <1|2>    # selection de setup (1F, sans mute) ; refaire 'cal' ensuite
  python ble_v8.py route <virt 0-9> <L|R|LR|off>   # matrice digitale (source = entree digitale)
"""
import asyncio, json, sys
from pathlib import Path
from bleak import BleakScanner, BleakClient
U = lambda n: "45540000-0000-3856-0046-54410001" + "8e1%d" % n
LOG, CMD, ST, RX, CTRL, STCH = U(1), U(2), U(3), U(4), U(5), U(6)
STATE = Path.home() / ".v8ctl-atom.json"
MUTE0, OPTO0, UNITY = 10290, 6504, 0x01000000
def frame(p):
    return bytes([0x42, len(p) + 1, (~(len(p) + 1)) & 0xFF, 0x01]) + p + bytes([sum(p) & 0xFF])
FRAMES = {"--identify": bytes.fromhex("0801"), "--get40": bytes.fromhex("2840"), "--get50": bytes.fromhex("2850")}
async def xfer(c, f, wait=0.6):
    await c.write_gatt_char(CMD, f, response=True); await asyncio.sleep(wait)
    return bytes(await c.read_gatt_char(RX))
async def rd(c, addr):
    r = await xfer(c, frame(bytes([2, 0, addr >> 8, addr & 255, 0, 0, 0, 0])))
    assert r[0] == 0x43 and r[4] == 0x02 and sum(r[4:-1]) & 255 == r[-1], r.hex()
    return int.from_bytes(r[-5:-1], "big")
async def wr(c, addr, val):
    r = await xfer(c, frame(bytes([3, 0, 0, addr >> 8, addr & 255]) + val.to_bytes(4, "big")))
    assert r[:2] == bytes([0x43, 0x05]) and r[4] == 0x03, "pas d'ACK : " + r.hex()
async def connect():
    d = await BleakScanner.find_device_by_filter(lambda d, a: (d.name or a.local_name or "") in ("Helix-remote", "TESLA-V8"), timeout=15)
    if not d: raise SystemExit("Helix-remote introuvable")
    return BleakClient(d)
async def apply(c, st):
    k = 0.0 if st["mute"] else 10 ** (st["offset_db"] / 20)
    for i, b in enumerate(st["base"]): await wr(c, MUTE0 + i, min(b, round(b * k)))
async def main(a):
    async with await connect() as c:
        if a and a[0] in FRAMES:
            print("STATUS", (await c.read_gatt_char(ST)).hex()); f = frame(FRAMES[a[0]]); print("ENVOI", a[0], f.hex())
            print("REPONSE", (await xfer(c, f, 1.5)).hex()); return
        if not a:
            print("STATUS", (await c.read_gatt_char(ST)).hex()); print("LOG:\n" + (await c.read_gatt_char(LOG)).decode(errors="replace")); return
        cmd = a[0]
        if cmd == "state":
            s = bytes(await c.read_gatt_char(STCH)); sg = lambda v: v - 256 if v > 127 else v
            print("vol", sg(s[0]), "dB, mute", s[1], "caisson", sg(s[2]), "equilibre", sg(s[3]), "profil", s[4], "occupe", s[5], "v8", s[6], "gains connus", s[7]); return
        if cmd == "set":   # set <vol_db> [mute 0/1] [sub_db] [bal_db]
            vol = int(a[1]); mute = int(a[2]) if len(a) > 2 else 0; sub = int(a[3]) if len(a) > 3 else 0; bal = int(a[4]) if len(a) > 4 else 0
            await c.write_gatt_char(CTRL, bytes([1, vol & 255, mute, sub & 255, bal & 255]), response=True); return
        if cmd in ("eqflat", "eqdip"):   # eqflat <sortie A-H> | eqdip <sortie> <Hz> <dB> <Q> [etage]
            import math
            o = ord(a[1].upper()) - 65
            if cmd == "eqflat":
                await c.write_gatt_char(CTRL, bytes([5, o]), response=True); print("EQ a plat demande"); return
            f0, g, q = float(a[2]), float(a[3]), float(a[4]); st = int(a[5]) if len(a) > 5 else 0
            fs = 48000.0; A = 10 ** (g / 40); w = 2 * math.pi * f0 / fs; al = math.sin(w) / (2 * q); cw = math.cos(w)
            b0, b1, b2, a0, a1, a2 = 1 + al * A, -2 * cw, 1 - al * A, 1 + al / A, -2 * cw, 1 - al / A
            co = [b0 / a0, b1 / a0, b2 / a0, -a1 / a0, -a2 / a0]
            wd = b"".join(int(round(x * (1 << 24))).to_bytes(4, "big", signed=True) for x in co)
            await c.write_gatt_char(CTRL, bytes([4, o, st]) + wd, response=True); print("EQ etage", st, "demande", [round(x, 4) for x in co]); return
        if cmd == "profil":
            await c.write_gatt_char(CTRL, bytes([2, int(a[1])]), response=True); print("profil demande"); return
        if cmd == "recal":
            await c.write_gatt_char(CTRL, bytes([3]), response=True); print("recalibration demandee"); return
        if cmd == "cal":
            base = [await rd(c, MUTE0 + i) for i in range(8)]
            if not any(base): raise SystemExit("toutes les sorties a 0 (mute ?) : recharger le setup puis recalibrer")
            STATE.write_text(json.dumps({"base": base, "offset_db": 0.0, "mute": False})); print("gains setup:", [f"{v:08x}" for v in base]); return
        st = json.loads(STATE.read_text()) if STATE.exists() else None
        if cmd != "route" and cmd != "status" and not st: raise SystemExit("pas de calibration : lancer 'cal' d'abord")
        if cmd == "vol":
            db = float(a[1]); assert -60 <= db <= 0, "offset hors [-60, 0] dB"; st["offset_db"] = db; await apply(c, st)
        elif cmd in ("mute", "unmute"): st["mute"] = cmd == "mute"; await apply(c, st)
        elif cmd == "setup":
            n = int(a[1]); assert n in (1, 2)
            r = await xfer(c, frame(bytes([0x1F, 0, 0, 9, 0, n - 1, 0, 0])), 1.5); print("REPONSE", r.hex()); print("setup demande:", n, "- refaire 'cal'"); return
        elif cmd == "route":
            v, how = int(a[1]), a[2].upper(); assert 0 <= v <= 9
            gl = {"L": UNITY, "R": 0, "LR": UNITY // 2, "OFF": 0}[how]; gr = {"L": 0, "R": UNITY, "LR": UNITY // 2, "OFF": 0}[how]
            await wr(c, OPTO0 + 2 * v, gl); await wr(c, OPTO0 + 2 * v + 1, gr)
        elif cmd != "status": raise SystemExit(__doc__)
        if st: STATE.write_text(json.dumps(st))
        cur = [f"{await rd(c, MUTE0 + i):08x}" for i in range(8)]
        print("offset", st and st["offset_db"], "mute", st and st["mute"], "sorties", cur)
asyncio.run(main(sys.argv[1:]))
