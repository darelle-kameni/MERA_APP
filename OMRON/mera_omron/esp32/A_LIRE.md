# Omron M4 Connect AFib (HEM-7196T1) : lecture BLE automatique

Deux versions qui font la même chose : le **PC Linux** (Python) ou l'**ESP32** (Arduino).
Adresse du tensiomètre : `C1:45:20:E6:5A:E6`.

## 1. Version PC Linux : `omron_7196_watch.py`

Fichiers dans le même dossier : `omron_7196_watch.py`, `omron_7196_secure.py`, `omron_credential.hex`.

Installation (Python 3.13 minimum, à cause de `blesession`) :
```bash
git clone --depth 1 https://github.com/eigger/hass-omron.git ~/hass-omron
python3 -m venv ~/venv && source ~/venv/bin/activate
pip install bleak bleak-retry-connector cryptography blesession
```

Lancement :
```bash
python omron_7196_watch.py --repo ~/hass-omron                 # surveillance continue
python omron_7196_watch.py --repo ~/hass-omron --once --full    # relit tout l'historique
python omron_7196_watch.py --repo ~/hass-omron --hook "python mon_robot.py"
```
- Les mesures vont dans `omron_mesures.csv`, sans doublon. Une nouvelle colonne `seq` est ajoutée ; un ancien CSV est repris tel quel.
- Avec `--hook`, la commande reçoit les nouvelles mesures en JSON dans `$OMRON_JSON`.
- Service permanent : `/etc/systemd/system/omron.service`
  ```ini
  [Unit]
  After=bluetooth.service
  [Service]
  WorkingDirectory=/home/dark-linux
  ExecStart=/home/dark-linux/venv/bin/python omron_7196_watch.py --repo /home/dark-linux/hass-omron
  Restart=always
  RestartSec=5
  [Install]
  WantedBy=multi-user.target
  ```
  puis `sudo systemctl enable --now omron`. Pour voir le journal : `journalctl -u omron -f`.

## 2. Version ESP32 : dossier `omron_esp32/`

Fichiers (tous dans le dossier `omron_esp32`) : `omron_esp32.ino`, `omron_link.h`, `omron_crypto.h`, `omron_record.h`.

Installation dans l'IDE Arduino :
- Gestionnaire de cartes : **esp32 by Espressif, version 3.x**. Carte : *ESP32 Dev Module*.
- Gestionnaire de bibliothèques : **NimBLE-Arduino, version 2.x**.
- Ouvrir `omron_esp32.ino`, téléverser, puis ouvrir le moniteur série à **115200 bauds** avec la fin de ligne « Nouvelle ligne ».

Première mise en service :
1. Arrêter le script PC : le tensiomètre ne parle qu'à un appareil à la fois.
2. Sur le PC, `cat omron_credential.hex`, puis dans le moniteur série : `key <les 32 caractères hex>`.
3. Faire une mesure. Les mesures arrivent en JSON, une ligne par mesure :
   `{"type":"mesure","user":1,"seq":50,"datetime":"2026-10-16 12:36:09","sys":102,"dia":70,"bpm":85,...}`
   Les lignes qui commencent par `#` sont le journal : le robot peut les ignorer.
4. Si le journal affiche « refus de l'appareil » ou « authentification mutuelle échouée », faire un nouvel appairage : envoyer `pair AAAA-MM-JJ HH:MM:SS` (date et heure actuelles), puis maintenir le bouton Bluetooth jusqu'au « P ». Le PC devra ensuite être réappairé.

Commandes série : `status`, `key <hex>`, `pair <date heure>`, `full` (renvoie tout l'historique), `forget`.

## État des vérifications

- PC : la logique de lecture et de déclenchement a été testée sur une fausse mémoire contenant vos vraies mesures. Sur l'appareil réel, seule la connexion est confirmée, par vos journaux.
- ESP32 : le sketch compile sans erreur (core esp32 3.3.10, NimBLE-Arduino 2.5.1). Il n'a jamais tourné sur l'appareil, et sa cryptographie n'a pas été testée contre la référence Python. C'est un portage ligne à ligne de hass-omron. Si une étape échoue, copiez la ligne `# echec : ...` du journal.
