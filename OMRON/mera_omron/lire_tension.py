#!/usr/bin/env python3
"""Mera - lecture tension Omron M4 Connect AFib HEM-7196T1-FLE (BLE, session sécurisée).

Autonome : utilise le paquet local ./omron_ble (snapshot MIT de hass-omron,
voir THIRD_PARTY_NOTICES.md). Plus besoin de cloner le dépôt.

Installation :
  pip install -r requirements.txt

Utilisation :
  1) Appairage, une seule fois, mode -P- clignotant :
       python lire_tension.py --pair
  2) Lecture (après une mesure) :
       python lire_tension.py
       python lire_tension.py --history
"""
import argparse
import asyncio
import dataclasses
import logging
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
CRED_FILE = Path.home() / ".omron_m4_credential.hex"

from omron_ble import devices, session as session_mod, driver as driver_mod

ADDRESS = "C1:45:20:E6:5A:E6"
BLOCK = 0x10  # petits blocs : le FLE refuse les lectures 0x38 au-delà de 0x0314


def build_config():
    """Transport 'session sécurisée' du 7188T1 + mémoire du 7196T1."""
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


def cursor_slot(cfg, user_idx: int, index: bytes):
    """Décode le curseur d'écriture -> dernier slot occupé (None si vide)."""
    users = cfg.index_pointer_layout["users"]
    u = users[user_idx]
    off = int(u.get("write_cursor_offset", -1))
    width = int(u.get("cursor_width", 2))
    raw = int.from_bytes(index[off:off + width], "little")
    if raw == int(u.get("clear_value", 0x8000)):
        return None
    slot = (raw & int(u.get("write_cursor_mask", 0xFF))) + int(u.get("slot_index_bias", -1))
    if not int(u.get("slot_index_min", 0)) <= slot <= int(u.get("slot_index_max", 59)):
        return None
    return slot


def show(records):
    for r in records:
        flags = []
        if r.get("ihb"):
            flags.append("IHB")
        if r.get("mov"):
            flags.append("mouvement")
        if r.get("cuff"):
            flags.append("brassard")
        extra = f"  [{' '.join(flags)}]" if flags else ""
        print(f"  {r.get('datetime')}  {r.get('sys')}/{r.get('dia')} mmHg"
              f"  pouls {r.get('bpm')}{extra}")


async def main(args):
    from bleak import BleakScanner

    cfg = build_config()
    OmronDeviceSession = session_mod.OmronDeviceSession
    OmronDeviceDriver = driver_mod.OmronDeviceDriver

    credential = None
    if not args.pair:
        if not CRED_FILE.exists():
            sys.exit("Pas d'identifiant : lancez d'abord avec --pair (mode -P-).")
        credential = bytes.fromhex(CRED_FILE.read_text().strip())

    print("Recherche de l'appareil (30 s)...")
    dev = await BleakScanner.find_device_by_address(args.address, timeout=30)
    if dev is None:
        sys.exit("Appareil non visible.")

    sess = OmronDeviceSession(dev, cfg, pairing_session=args.pair, credential=credential)
    driver = OmronDeviceDriver(cfg)

    async with sess:
        async with sess.memory_session_after_unlock():
            if sess.new_credential:
                CRED_FILE.write_text(sess.new_credential.hex())
                print("Identifiant enregistré.")
            layout = cfg.index_pointer_layout
            index = await sess.memory.read_memory_range(
                cfg.settings_read_address, int(layout["index_region_byte_size"]), BLOCK)
            for u in range(len(cfg.user_start_addresses)):
                slot = cursor_slot(cfg, u, bytes(index))
                if slot is None:
                    print(f"Utilisateur {u + 1} : vide")
                    continue
                slots = [slot] if not args.history else list(range(slot + 1))
                recs = []
                base = cfg.user_start_addresses[u]
                for s in slots:
                    try:
                        raw = await sess.memory.read_memory_range(
                            base + s * cfg.record_byte_size, cfg.record_byte_size, BLOCK)
                    except Exception:
                        continue
                    if bytes(raw) == b"\xff" * cfg.record_byte_size:
                        continue
                    try:
                        recs.append(cfg.parse_record(bytes(raw)))
                    except Exception:
                        continue
                recs.sort(key=lambda r: r.get("datetime") or 0)
                print(f"Utilisateur {u + 1} : {len(recs)} mesure(s)")
                show(recs)
    print("Terminé.")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--address", default=ADDRESS)
    ap.add_argument("--pair", action="store_true", help="premier appairage (mode -P-)")
    ap.add_argument("--history", action="store_true", help="tout l'historique")
    ap.add_argument("--debug", action="store_true")
    a = ap.parse_args()
    logging.basicConfig(level=logging.DEBUG if a.debug else logging.WARNING,
                        format="%(asctime)s %(name)s: %(message)s")
    try:
        asyncio.run(main(a))
    except KeyboardInterrupt:
        print("\nArrêté.")
