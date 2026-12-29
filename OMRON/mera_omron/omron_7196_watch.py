#!/usr/bin/env python3
"""
Omron HEM-7196T1 (M4 Connect AFib) - surveillance BLE permanente + export CSV.
Lecture seule : rien n'est jamais ecrit dans le tensiometre.

Fonctionnement
  1. Le tensiometre garde ses mesures en memoire (60 par utilisateur) et ne les pousse pas.
     Apres une mesure, il rallume sa radio un moment et emet des annonces BLE.
  2. Le script ecoute ces annonces en permanence. Des qu'il en voit une, il se connecte,
     ouvre la session securisee (code hass-omron), lit l'index puis les slots du plus
     recent au plus ancien, et s'arrete des qu'il retombe sur une mesure deja connue.
  3. Les nouvelles mesures sont ajoutees a omron_mesures.csv (sans doublon). Avec --hook,
     la commande est lancee avec les nouvelles mesures en JSON dans $OMRON_JSON.

Fichiers requis dans le meme dossier : omron_7196_secure.py et omron_credential.hex
(cree une seule fois par : python omron_7196_secure.py --pair).

Utilisation
  python omron_7196_watch.py --repo ~/hass-omron                  # surveillance continue
  python omron_7196_watch.py --repo ~/hass-omron --once           # une synchro puis stop
  python omron_7196_watch.py --repo ~/hass-omron --once --full    # relit tout l'historique
  python omron_7196_watch.py --repo ~/hass-omron --hook "python mon_robot.py"
"""
import argparse
import asyncio
import csv
import importlib
import json
import logging
import os
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from omron_7196_secure import build_config, load_omron_ble  # noqa: E402

CRED_FILE = HERE / "omron_credential.hex"
CSV_FILE = HERE / "omron_mesures.csv"
COLUMNS = ["datetime", "user", "seq", "sys", "dia", "bpm", "ihb", "mov", "cuff", "pos", "raw"]

# Memoire du HEM-7196T1 (catalogue hass-omron, verifie sur vos journaux)
INDEX_ADDR, INDEX_SIZE = 0x0010, 0x18   # bloc d'index : curseurs d'ecriture + compteurs non lus
INDEX_READ_BLOCK = 0x38                 # taille de bloc qui a fonctionne pour l'index
EMPTY_CURSOR = 0x8000                   # curseur d'un utilisateur sans aucune mesure
MAX_REFUSALS = 3                        # refus 0xE3 consecutifs avant d'abandonner un utilisateur
OMRON_COMPANY_ID = 0x020E               # identifiant constructeur dans les annonces BLE

# Declenchement des synchros
NEW_BURST_GAP = 15.0      # s sans annonce = la radio s'etait eteinte -> nouvelle salve = nouvelle mesure
RECENT_ADV = 3.0          # s : on ne tente une connexion que si l'appareil vient d'emettre
RETRY_DELAY = 2.0         # s entre deux tentatives ratees (pas plus : la fenetre radio est courte)
RESYNC_AFTER = 600.0      # s : relecture de securite si l'appareil reste visible longtemps
SCANNER_WATCHDOG = 600.0  # s sans aucune annonce BLE (tous appareils) -> redemarrage du scanner

log = logging.getLogger("omron_watch")


# ------------------------------------------------------------------ CSV
def seq_from_raw(raw_hex):
    """Numero de sequence de la mesure : octets 10-11 du slot (petit-boutiste)."""
    try:
        raw = bytes.fromhex(raw_hex or "")
    except ValueError:
        return ""
    return int.from_bytes(raw[10:12], "little") if len(raw) >= 12 else ""


def key_of(row):
    """Identifiant unique d'une mesure (le numero de sequence seul repart a 0 si la memoire est effacee)."""
    return (str(row["user"]), str(row["seq"]), str(row["datetime"]))


def load_csv():
    if not CSV_FILE.exists():
        return []
    with CSV_FILE.open(newline="", encoding="utf-8") as f:
        rows = list(csv.DictReader(f))
    for r in rows:
        if not r.get("seq"):                 # CSV d'une ancienne version : seq recalcule depuis raw
            r["seq"] = seq_from_raw(r.get("raw"))
    return rows


def save_csv(rows):
    """Ecriture atomique : en cas de coupure, l'ancien CSV reste intact."""
    rows = sorted(rows, key=lambda r: (str(r["datetime"]), str(r["user"])))
    tmp = CSV_FILE.with_suffix(".csv.tmp")
    with tmp.open("w", newline="", encoding="utf-8") as f:
        w = csv.DictWriter(f, fieldnames=COLUMNS, extrasaction="ignore")
        w.writeheader()
        w.writerows(rows)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, CSV_FILE)


# ------------------------------------------------------------------ lecture memoire
def u16(buf, off):
    return int.from_bytes(buf[off:off + 2], "little")


def is_plausible(rec):
    """Memes bornes que le pilote hass-omron : ecarte les slots corrompus."""
    try:
        return (rec.get("datetime") is not None and 60 <= rec["sys"] <= 280
                and 30 <= rec["dia"] <= 180 and 30 <= rec["bpm"] <= 240 and rec["dia"] < rec["sys"])
    except (KeyError, TypeError):
        return False


def to_row(user, rec, raw):
    dt = rec.get("datetime")
    return {
        "datetime": dt.isoformat(" ") if dt else "",
        "user": user,
        "seq": rec.get("_record_id", ""),
        "sys": rec["sys"], "dia": rec["dia"], "bpm": rec["bpm"],
        "ihb": int(bool(rec.get("ihb"))), "mov": int(bool(rec.get("mov"))),
        "cuff": int(bool(rec.get("cuff"))), "pos": rec.get("pos", ""),
        "raw": raw.hex(),
    }


async def read_user(mem, cfg, refused_exc, u, idx_block, known, full):
    """Lit les slots d'un utilisateur, du plus recent au plus ancien.

    S'arrete sur : mesure deja connue (sauf --full), slot vide, sequence qui ne decroit plus
    (donnees perimees), ou MAX_REFUSALS refus consecutifs. Retourne (nouvelles lignes, infos).
    """
    ent = cfg.index_pointer_layout["users"][u]
    cursor = u16(idx_block, ent["write_cursor_offset"])
    info = {"cursor": cursor, "unread": u16(idx_block, ent["unread_counter_offset"])}
    if cursor == EMPTY_CURSOR:
        info["empty"] = True
        return [], info

    smin, smax = ent["slot_index_min"], ent["slot_index_max"]
    nslots = smax - smin + 1
    newest = smin + ((cursor & ent["write_cursor_mask"]) + ent["slot_index_bias"] - smin) % nslots
    info["newest_slot"] = newest
    base, size = cfg.user_start_addresses[u], cfg.record_byte_size

    rows, refusals, prev_seq = [], 0, None
    for n in range(nslots):
        slot = smin + (newest - smin - n) % nslots
        try:
            # Un slot a la fois (16 octets) : les gros blocs ont ete refuses (0xE3) sur cet appareil.
            raw = bytes(await mem.read_memory_block(base + (slot - smin) * size, size))
        except refused_exc:
            refusals += 1
            log.debug("U%d slot %d : lecture refusee", u + 1, slot)
            if refusals >= MAX_REFUSALS:
                break
            continue
        refusals = 0

        try:
            rec = cfg.parse_record(raw)
        except ValueError:                   # slot jamais ecrit : rien de plus ancien
            break
        seq = rec.get("_record_id")
        if prev_seq is not None and seq is not None and seq >= prev_seq:
            break                            # la sequence ne decroit plus : anciennes donnees
        if seq is not None:
            prev_seq = seq
        if not is_plausible(rec):
            log.warning("U%d slot %d ignore (valeurs incoherentes) : %s", u + 1, slot, raw.hex())
            continue

        row = to_row(u + 1, rec, raw)
        if key_of(row) in known:
            if full:
                continue
            break                            # deja dans le CSV : tout ce qui est plus ancien aussi
        rows.append(row)
    return rows, info


async def sync_once(mods, cfg, credential, dev, full):
    """Une connexion complete : lit les nouvelles mesures et les ajoute au CSV. Retourne la liste."""
    from omron_ble.memory_protocol import MemoryReadRefused

    session_cls = mods["session"].OmronDeviceSession
    existing = load_csv()
    known = {key_of(r) for r in existing}
    new_rows = []

    async with session_cls(dev, cfg, credential=credential) as session:
        async with session.memory_session_after_unlock():
            idx = bytes(await session.memory.read_memory_range(INDEX_ADDR, INDEX_SIZE, INDEX_READ_BLOCK))
            log.debug("index : %s", idx.hex())
            for u in range(len(cfg.user_start_addresses)):
                rows, info = await read_user(session.memory, cfg, MemoryReadRefused, u, idx, known, full)
                if info.get("empty"):
                    log.info("  utilisateur %d : vide", u + 1)
                else:
                    log.info("  utilisateur %d : slot recent %d, non lues %d, %d nouvelle(s)",
                             u + 1, info["newest_slot"], info["unread"], len(rows))
                new_rows += rows

    # Le CSV n'est ecrit qu'une fois la lecture terminee sans erreur.
    if new_rows:
        save_csv(existing + new_rows)
    for r in sorted(new_rows, key=lambda r: r["datetime"]):
        flags = [name for name, k in (("IHB", "ihb"), ("mouvement", "mov"), ("brassard", "cuff")) if r[k]]
        log.info("  + %s  U%s  %s/%s mmHg  pouls %s  %s",
                 r["datetime"], r["user"], r["sys"], r["dia"], r["bpm"], " ".join(flags))
    log.info("  -> %d nouvelle(s) mesure(s), total CSV : %d", len(new_rows), len(existing) + len(new_rows))
    return new_rows


# ------------------------------------------------------------------ hook (robot)
async def run_hook(cmd, rows):
    """Lance la commande avec les nouvelles mesures en JSON dans $OMRON_JSON."""
    env = dict(os.environ, OMRON_JSON=json.dumps(rows, ensure_ascii=False))
    try:
        proc = await asyncio.create_subprocess_shell(cmd, env=env)
        code = await proc.wait()
        if code:
            log.warning("hook termine avec le code %d", code)
    except Exception as e:
        log.error("hook impossible a lancer : %r", e)


# ------------------------------------------------------------------ ecoute des annonces
class ScannerStalled(Exception):
    pass


class AdvertWatch:
    """Callback du scanner bleak : memorise la derniere annonce du tensiometre."""

    def __init__(self, address, decode):
        self.address = address.upper()
        self.decode = decode
        self.event = asyncio.Event()
        self.device = None
        self.payload = None             # dernieres donnees constructeur Omron recues
        self.last_seen = -1e9           # time.monotonic() de la derniere annonce du tensiometre
        self.last_any = time.monotonic()  # derniere annonce de n'importe quel appareil
        self.new_burst = False

    def __call__(self, device, adv):
        now = time.monotonic()
        self.last_any = now
        if device.address.upper() != self.address:
            return
        if now - self.last_seen > NEW_BURST_GAP:
            self.new_burst = True
            log.info("Tensiometre visible : %s", self.describe(adv))
        self.last_seen = now
        self.device = device
        payload = (adv.manufacturer_data or {}).get(OMRON_COMPANY_ID)
        if payload is not None:         # les trames iBeacon / nom seul ne portent pas cet identifiant
            self.payload = bytes(payload)
        self.event.set()

    def describe(self, adv):
        payload = (adv.manufacturer_data or {}).get(OMRON_COMPANY_ID)
        if payload is None:
            return "annonce sans donnees Omron"
        text = f"mfg {bytes(payload).hex()}"
        try:
            fields = self.decode(bytes(payload)) if self.decode else None
        except Exception:
            fields = None
        if fields:
            text += " | " + (", ".join(k for k, v in fields.items() if v is True) or "aucun indicateur")
        return text


async def watch_loop(watch, mods, cfg, credential, args, hooks):
    """Boucle de surveillance. Retourne un code de sortie en mode --once, sinon ne rend jamais la main."""
    deadline = time.monotonic() + args.timeout if args.once else None
    pending = True                      # une synchro est a faire des que l'appareil emet
    synced_payload, last_ok, last_try = None, -1e9, -1e9

    while True:
        try:
            await asyncio.wait_for(watch.event.wait(), timeout=5)
        except asyncio.TimeoutError:
            pass
        watch.event.clear()
        now = time.monotonic()

        if deadline and now > deadline:
            log.error("Appareil non lu dans le delai. Faites une mesure puis relancez.")
            return 1
        if now - watch.last_any > SCANNER_WATCHDOG:
            raise ScannerStalled()
        if watch.device is None or now - watch.last_seen > RECENT_ADV:
            continue                    # appareil eteint : rien a tenter

        # Une nouvelle salve d'annonces, un contenu d'annonce different ou une longue
        # periode sans relecture signifient qu'il peut y avoir une nouvelle mesure.
        if watch.new_burst:
            watch.new_burst = False
            pending = True
        if watch.payload is not None and watch.payload != synced_payload:
            pending = True
        if now - last_ok > RESYNC_AFTER:
            pending = True
        if not pending or now - last_try < RETRY_DELAY:
            continue

        last_try = now
        payload_at_start = watch.payload
        log.info("Connexion...")
        try:
            rows = await sync_once(mods, cfg, credential, watch.device, args.full)
        except Exception as e:
            # Pas de longue pause : on retente a l'annonce suivante tant que l'appareil emet.
            log.warning("  echec : %r (nouvel essai a la prochaine annonce)", e)
            continue

        pending = False
        synced_payload, last_ok = payload_at_start, time.monotonic()
        if rows and args.hook:
            task = asyncio.create_task(run_hook(args.hook, rows))
            hooks.add(task)
            task.add_done_callback(hooks.discard)
        if args.once:
            return 0


async def main(args):
    if not CRED_FILE.exists():
        log.error("Pas d'identifiant : lancez d'abord  python omron_7196_secure.py --pair")
        return 2
    credential = bytes.fromhex(CRED_FILE.read_text().strip())
    mods = load_omron_ble(Path(args.repo).expanduser())
    cfg = build_config(mods["devices"])
    try:
        decode = importlib.import_module("omron_ble.advertisement")._decode_omron_msd_fields
    except (ImportError, AttributeError):
        decode = None
    from bleak import BleakScanner

    watch = AdvertWatch(args.address, decode)
    hooks = set()
    log.info("Surveillance de %s (Ctrl+C pour arreter). CSV : %s", watch.address, CSV_FILE)
    try:
        while True:                     # le scanner est relance apres toute erreur
            try:
                # Le scanner RESTE actif pendant la connexion : sinon BlueZ "oublie" l'appareil.
                async with BleakScanner(watch):
                    code = await watch_loop(watch, mods, cfg, credential, args, hooks)
                    return code
            except ScannerStalled:
                log.info("Aucune annonce BLE depuis %d s : redemarrage du scanner", SCANNER_WATCHDOG)
                watch.last_any = time.monotonic()
            except Exception as e:
                log.error("Erreur scanner : %r -> redemarrage dans 5 s", e)
                await asyncio.sleep(5)
                watch.last_any = time.monotonic()
    finally:
        if hooks:                       # laisse le robot finir de traiter les dernieres mesures
            await asyncio.gather(*hooks, return_exceptions=True)


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description="Surveillance BLE du tensiometre Omron HEM-7196T1")
    ap.add_argument("--address", default="C1:45:20:E6:5A:E6")
    ap.add_argument("--repo", default=str(HERE / "hass-omron"), help="dossier du depot hass-omron")
    ap.add_argument("--once", action="store_true", help="une seule synchronisation puis stop")
    ap.add_argument("--full", action="store_true", help="relire tout l'historique de l'appareil")
    ap.add_argument("--hook", help="commande lancee a chaque nouvelle mesure ($OMRON_JSON = liste JSON)")
    ap.add_argument("--timeout", type=int, default=120, help="(--once) attente max de l'appareil, en s")
    ap.add_argument("--debug", action="store_true")
    a = ap.parse_args()

    logging.basicConfig(level=logging.DEBUG if a.debug else logging.WARNING,
                        format="%(asctime)s %(message)s", datefmt="%H:%M:%S")
    log.setLevel(logging.DEBUG if a.debug else logging.INFO)
    try:
        sys.exit(asyncio.run(main(a)))
    except KeyboardInterrupt:
        log.info("Arrete.")
