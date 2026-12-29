#!/usr/bin/env python3
"""
Omron M4 Connect AFib (HEM-7196T1-FLE) - lecture des mesures par BLE (session securisee).

POURQUOI CA PEUT MARCHER
  Le chiffrement (ECDH P-256 + AES-CCM) n'a pas besoin d'une cle que vous ne possedez pas :
  la cle de session est calculee PAR LE CLIENT pendant la poignee de main (c'est ce que fait
  l'app OMRON). Le projet open source hass-omron (MIT) implemente cette poignee de main et
  l'a verifiee sur le HEM-7188T1 (meme service FE4A + meme caracteristique 8858eb40).
  Pour le HEM-7196T1 ce mode n'est PAS encore verifie : ce script est un test.

INSTALLATION (Fedora, Python >= 3.13 requis par la lib 'blesession')
  git clone --depth 1 https://github.com/eigger/hass-omron.git
  python3 -m venv venv && source venv/bin/activate
  pip install bleak bleak-retry-connector dbus-fast blesession \
              sensor-state-data bluetooth-sensor-state-data home-assistant-bluetooth cryptography

UTILISATION
  1) Fermez l'app OMRON connect et OUBLIEZ le tensiometre dans le Bluetooth du telephone
     (un Omron ne parle qu'a un seul appareil). Retirez-le aussi de bluetoothctl :
         bluetoothctl remove C1:45:20:E6:5A:E6
  2) PREMIERE FOIS (appairage) : maintenez le bouton Bluetooth jusqu'a "-P-" clignotant, puis
         python omron_7196_secure.py --pair
     Le script enregistre un identifiant dans omron_credential.hex.
     ATTENTION : l'appairage ECRIT dans la memoire du tensiometre (heure + parametres),
     comme le fait l'app officielle.
  3) Ensuite (apres une mesure, l'appareil emet un instant) :
         python omron_7196_secure.py
  Ajoutez --debug pour un journal detaille, a me transmettre en cas d'echec.
"""
import argparse
import asyncio
import dataclasses
import importlib
import logging
import sys
import types
from pathlib import Path

ADDRESS = "C1:45:20:E6:5A:E6"
HERE = Path(__file__).resolve().parent
CRED_FILE = HERE / "omron_credential.hex"


def load_omron_ble(repo: Path):
    """Charge hass-omron/custom_components/omron/omron_ble sans Home Assistant."""
    base = repo / "custom_components" / "omron" / "omron_ble"
    if not base.is_dir():
        sys.exit(f"hass-omron introuvable : {base}\n"
                 "-> git clone --depth 1 https://github.com/eigger/hass-omron.git")
    pkg = types.ModuleType("omron_ble")
    pkg.__path__ = [str(base)]
    sys.modules["omron_ble"] = pkg
    return {m: importlib.import_module(f"omron_ble.{m}")
            for m in ("devices", "session", "driver")}


def build_config(devices):
    """Profil du 7196T1 mais avec le transport 'session securisee' du 7188T1 (verifie)."""
    secure = devices.get_device_config("HEM-7188T1")   # reference verifiee (SECURE_SESSION)
    mine = devices.get_device_config("HEM-7196T1")     # memoire / enregistrements du 7196T1
    return dataclasses.replace(
        secure,
        model="HEM-7196T1",
        user_start_addresses=mine.user_start_addresses,
        per_user_records_count=mine.per_user_records_count,
        index_pointer_layout=mine.index_pointer_layout,
        equivalent_model_ids=mine.equivalent_model_ids,
    )


async def main(args):
    mods = load_omron_ble(Path(args.repo))
    from bleak import BleakScanner

    cfg = build_config(mods["devices"])
    OmronDeviceSession = mods["session"].OmronDeviceSession
    OmronDeviceDriver = mods["driver"].OmronDeviceDriver

    credential = None
    if not args.pair:
        if not CRED_FILE.exists():
            sys.exit("Pas d'identifiant enregistre : lancez d'abord avec --pair "
                     "(tensiometre en mode -P-).")
        credential = bytes.fromhex(CRED_FILE.read_text().strip())

    print(f"Recherche de {args.address} (30 s)...")
    print("  -> mode appairage : '-P-' clignotant" if args.pair
          else "  -> faites une mesure ou appuyez brievement sur le bouton Bluetooth")
    dev = await BleakScanner.find_device_by_address(args.address, timeout=30)
    if dev is None:
        sys.exit("Appareil non visible. Reveillez-le (mode -P- ou fin de mesure) et reessayez.")

    session = OmronDeviceSession(dev, cfg, pairing_session=args.pair, credential=credential)
    driver = OmronDeviceDriver(cfg)

    async with session:
        print("Connecte. Poignee de main securisee (ECDH + AES-CCM)...")
        async with session.memory_session_after_unlock():
            print("Session securisee OK. Lecture de la memoire...")
            all_users = await driver.get_all_records(session)

        if session.new_credential:
            CRED_FILE.write_text(session.new_credential.hex())
            print(f"Identifiant enregistre dans {CRED_FILE.name}")

    total = 0
    for i, records in enumerate(all_users, 1):
        records = sorted(records, key=lambda r: r.get("datetime") or 0)
        print(f"\n=== Utilisateur {i} : {len(records)} mesure(s) ===")
        for r in records:
            total += 1
            flags = []
            if r.get("ihb"):
                flags.append("POULS IRREGULIER (AFib/IHB)")
            if r.get("mov"):
                flags.append("mouvement")
            if r.get("cuff"):
                flags.append("brassard mal ajuste")
            print(f"{r.get('datetime')}  {r.get('sys')}/{r.get('dia')} mmHg  "
                  f"pouls {r.get('bpm')} bpm  {' | '.join(flags)}")
    print(f"\nTermine : {total} mesure(s).")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--address", default=ADDRESS)
    ap.add_argument("--repo", default=str(HERE / "hass-omron"))
    ap.add_argument("--pair", action="store_true", help="premier appairage (mode -P-)")
    ap.add_argument("--debug", action="store_true")
    a = ap.parse_args()
    logging.basicConfig(level=logging.DEBUG if a.debug else logging.WARNING,
                        format="%(asctime)s %(name)s: %(message)s")
    try:
        asyncio.run(main(a))
    except KeyboardInterrupt:
        print("\nArrete.")
