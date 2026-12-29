#!/usr/bin/env python3
"""Mera - affiche (ou regenere) la cle hex du tensiometre Omron HEM-7196T1-FLE.

  python cle_hex.py              # affiche la cle deja enregistree
  python cle_hex.py --pair       # NOUVEL appairage (mode -P- clignotant) -> nouvelle cle
  python cle_hex.py --c          # sort aussi le tableau C a coller dans l'ESP32

La cle est ecrite dans ~/.omron_m4_credential.hex (16 octets = 32 caracteres hex).
ATTENTION : un nouvel appairage remplace l'ancienne cle ; l'ESP32 devra etre reflashe.
"""
import argparse
import asyncio
import dataclasses
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
CRED_FILE = Path.home() / ".omron_m4_credential.hex"
ADDRESS = "C1:45:20:E6:5A:E6"
RETRY = 5

from omron_ble import devices, session as session_mod


def build_config():
    secure = devices.get_device_config("HEM-7188T1")
    mine = devices.get_device_config("HEM-7196T1")
    return dataclasses.replace(
        secure,
        model="HEM-7196T1",
        user_start_addresses=mine.user_start_addresses,
        per_user_records_count=mine.per_user_records_count,
        index_pointer_layout=mine.index_pointer_layout,
        equivalent_model_ids=mine.equivalent_model_ids,
    )


def afficher(cle: bytes):
    hexa = cle.hex()
    print(f"\nCLE HEX : {hexa}")
    print("\nTableau C pour l'ESP32 :")
    lignes = [", ".join(f"0x{b:02x}" for b in cle[i:i + 8]) for i in range(0, 16, 8)]
    print("static const uint8_t MY_LTK[16] = {" + ",\n                                   ".join(lignes) + "};")
    print(f"\nFichier : {CRED_FILE}")


async def main(args):
    from bleak import BleakScanner

    if not args.pair:
        if not CRED_FILE.exists():
            sys.exit("Aucune cle enregistree. Lancez : python cle_hex.py --pair")
        afficher(bytes.fromhex(CRED_FILE.read_text().strip()))
        return 0

    cfg = build_config()
    Session = session_mod.OmronDeviceSession

    print("Mode appairage : maintenez le bouton Bluetooth du tensiometre jusqu'a '-P-'.")
    print("Recherche (30 s)...")
    dev = await BleakScanner.find_device_by_address(args.address, timeout=30)
    if dev is None:
        sys.exit("Appareil non visible. Mettez-le en -P- et relancez.")

    for attempt in range(1, RETRY + 1):
        try:
            sess = Session(dev, cfg, pairing_session=True, credential=None)
            async with sess:
                async with sess.memory_session_after_unlock():
                    cle = sess.new_credential
                    if not cle:
                        raise RuntimeError("pas de nouvelle cle (appareil deja appaire ?)")
                    CRED_FILE.write_text(cle.hex())
                    afficher(cle)
                    return 0
        except Exception as e:
            print(f"echec tentative {attempt}/{RETRY} : {e!r}")
            await asyncio.sleep(1)
    return 1


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description="Cle hex du tensiometre Omron HEM-7196T1")
    ap.add_argument("--address", default=ADDRESS)
    ap.add_argument("--pair", action="store_true", help="nouvel appairage (mode -P-)")
    ap.add_argument("--c", action="store_true", help="(deja inclus) sortie tableau C")
    a = ap.parse_args()
    try:
        sys.exit(asyncio.run(main(a)))
    except KeyboardInterrupt:
        print("\nArrete.")
