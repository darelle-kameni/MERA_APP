/*
  omron_esp32.ino - Recuperation automatique des mesures du tensiometre OMRON M4 Connect AFib
  (HEM-7196T1) par un ESP32, en BLE chiffre. Lecture seule en fonctionnement normal.

  Fonctionnement
    - L'ESP32 ecoute en permanence les annonces BLE du tensiometre.
    - Apres une mesure, le tensiometre rallume sa radio : l'ESP32 se connecte, ouvre la session
      securisee (ECDH P-256 + AES-CCM), lit l'index puis les nouvelles mesures en memoire.
    - Chaque nouvelle mesure est envoyee sur le port serie en JSON, une ligne par mesure :
        {"type":"mesure","user":1,"seq":25,"datetime":"2026-10-14 22:39:26","sys":101,...}
      Les lignes de journal commencent par "#" : le robot peut les ignorer.
    - Le dernier numero de sequence envoye est garde en memoire flash : rien n'est envoye deux
      fois, meme apres un redemarrage.

  Bibliotheque : NimBLE-Arduino 2.x (gestionnaire de bibliotheques). Carte : ESP32 (core 3.x).

  Premiere mise en service (une seule fois, au choix) :
    A) Reprendre la cle du PC : copier le contenu de omron_credential.hex et envoyer
         key 0123456789abcdef0123456789abcdef
       puis mettre le tensiometre en mode appairage (bouton Bluetooth maintenu -> "P").
    B) Nouvel appairage (le PC devra alors etre re-appaire) : envoyer
         pair 2026-10-16 14:30:00        (date et heure actuelles, ecrites dans l'appareil)
       puis mettre le tensiometre en mode appairage (bouton Bluetooth maintenu -> "P").

  Commandes serie (115200 bauds, fin de ligne "Nouvelle ligne") :
    status | key <32 hex> | pair AAAA-MM-JJ HH:MM:SS | full | forget
*/

#include <NimBLEDevice.h>
#include <Preferences.h>
#include <omron_crypto.h>
#include <omron_link.h>
#include <omron_record.h>

// ---------------------------------------------------------------- reglages
static const char* CUFF_ADDRESS = "c1:45:20:e6:5a:e6";   // adresse de VOTRE tensiometre
static const uint16_t OMRON_COMPANY_ID = 0x020E;

static const uint32_t NEW_BURST_GAP_MS = 15000;   // silence radio -> la prochaine salve = nouvelle mesure
static const uint32_t RECENT_ADV_MS = 3000;       // on ne se connecte que si l'appareil vient d'emettre
static const uint32_t RETRY_DELAY_MS = 2000;      // entre deux tentatives ratees
static const uint32_t RESYNC_AFTER_MS = 600000;   // relecture de securite si visible longtemps
static const uint32_t CONNECT_TIMEOUT_MS = 4000;

// Memoire du HEM-7196T1 (catalogue hass-omron, verifie sur l'appareil)
static const uint16_t INDEX_ADDR = 0x0010;
static const uint8_t INDEX_SIZE = 0x18;
static const uint16_t USER_BASE[2] = {0x01C4, 0x0584};
static const uint8_t CURSOR_OFFSET[2] = {0x00, 0x02};
static const uint8_t UNREAD_OFFSET[2] = {0x04, 0x06};
static const uint16_t EMPTY_CURSOR = 0x8000;
static const int SLOTS_PER_USER = 60;
static const int MAX_REFUSALS = 3;

// Appairage : copie des reglages (settings mirror) comme le fait l'app officielle
static const uint16_t SETTINGS_READ = 0x0010, SETTINGS_WRITE = 0x0054;
static const uint8_t CLOCK_OFFSET = 0x2C, CLOCK_SIZE = 0x10;

// ---------------------------------------------------------------- etat
struct AdvertState {
  portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
  bool seen = false;
  bool newBurst = false;
  uint32_t lastSeen = 0;
  NimBLEAddress address;
  uint8_t payload[31];
  uint8_t payloadLen = 0;
};

static AdvertState adv;
static NimBLEAddress cuffAddress;
static NimBLEClient* client = nullptr;
static omron::Link cuff;
static Preferences prefs;

static uint8_t ltk[16];
static bool haveLtk = false;
static int32_t lastSeq[2] = {-1, -1};      // -1 = jamais synchronise : tout l'historique sera envoye

enum class Mode { Normal, Pairing };
static Mode mode = Mode::Normal;
static uint8_t pairTime[6];               // annee-2000, mois, jour, heure, minute, seconde

#define LOG(...) do { Serial.print("# "); Serial.printf(__VA_ARGS__); Serial.println(); } while (0)

// ---------------------------------------------------------------- stockage flash
static void loadState() {
  prefs.begin("omron", false);
  haveLtk = prefs.getBytes("ltk", ltk, sizeof ltk) == sizeof ltk;
  lastSeq[0] = prefs.getInt("seq1", -1);
  lastSeq[1] = prefs.getInt("seq2", -1);
}

static void saveLastSeq(int user, int32_t seq) {
  if (lastSeq[user] == seq) return;
  lastSeq[user] = seq;
  prefs.putInt(user == 0 ? "seq1" : "seq2", seq);
}

static void saveLtk(const uint8_t* key) {
  memcpy(ltk, key, sizeof ltk);
  haveLtk = true;
  prefs.putBytes("ltk", ltk, sizeof ltk);
}

// ---------------------------------------------------------------- annonces BLE
class ScanCallbacks : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice* d) override {
    if (d->getAddress() != cuffAddress) return;
    uint32_t now = millis();
    portENTER_CRITICAL(&adv.lock);
    if (!adv.seen || now - adv.lastSeen > NEW_BURST_GAP_MS) adv.newBurst = true;
    adv.seen = true;
    adv.lastSeen = now;
    adv.address = d->getAddress();
    for (uint8_t i = 0; i < d->getManufacturerDataCount(); i++) {
      std::string m = d->getManufacturerData(i);
      if (m.size() >= 2 && (uint8_t)m[0] == (OMRON_COMPANY_ID & 0xFF) && (uint8_t)m[1] == (OMRON_COMPANY_ID >> 8)) {
        adv.payloadLen = min(m.size(), sizeof adv.payload);
        memcpy(adv.payload, m.data(), adv.payloadLen);
      }
    }
    portEXIT_CRITICAL(&adv.lock);
  }

  void onScanEnd(const NimBLEScanResults&, int reason) override {
    LOG("scan arrete (raison %d)", reason);
  }
};

static ScanCallbacks scanCallbacks;

static void startScan() {
  NimBLEScan* scan = NimBLEDevice::getScan();
  if (!scan->isScanning()) scan->start(0, false, true);   // 0 = sans fin
}

static void stopScan() {
  NimBLEScan* scan = NimBLEDevice::getScan();
  if (scan->isScanning()) scan->stop();
}

// ---------------------------------------------------------------- lecture des mesures
static uint16_t le16(const uint8_t* p) { return p[0] | (p[1] << 8); }

// Lit les mesures d'un utilisateur plus recentes que lastSeq, du plus recent au plus ancien,
// puis les envoie dans l'ordre chronologique. Retourne false en cas d'erreur de liaison.
static bool syncUser(int u, const uint8_t* index, bool& anySent) {
  uint16_t cursor = le16(index + CURSOR_OFFSET[u]);
  uint16_t unread = le16(index + UNREAD_OFFSET[u]) & 0x7FFF;   // bit 15 = indicateur
  if (cursor == EMPTY_CURSOR) {
    LOG("utilisateur %d : vide", u + 1);
    return true;
  }
  int newest = ((int)(cursor & 0xFF) - 1) % SLOTS_PER_USER;
  if (newest < 0) newest += SLOTS_PER_USER;

  static omron::Record found[SLOTS_PER_USER];
  int count = 0, refusals = 0;
  int32_t since = lastSeq[u];
  int32_t prevSeq = -1;
  uint8_t raw[omron::RECORD_SIZE];

  for (int n = 0; n < SLOTS_PER_USER; n++) {
    int slot = (newest - n + SLOTS_PER_USER) % SLOTS_PER_USER;
    // Un slot a la fois (16 octets) : les gros blocs sont refuses (0xE3) par cet appareil.
    omron::ReadResult res = cuff.readBlock(USER_BASE[u] + slot * omron::RECORD_SIZE, omron::RECORD_SIZE, raw);
    if (res == omron::ReadResult::Error) return false;
    if (res == omron::ReadResult::Refused) {
      if (++refusals >= MAX_REFUSALS) break;
      continue;
    }
    refusals = 0;

    omron::Record r;
    omron::ParseResult p = omron::parseRecord(raw, u + 1, r);
    if (p == omron::ParseResult::Empty) break;                // jamais ecrit : rien de plus ancien
    if (prevSeq >= 0 && r.seq >= prevSeq) break;              // la sequence ne decroit plus
    prevSeq = r.seq;
    if (n == 0 && since >= 0 && r.seq < since) {
      LOG("utilisateur %d : memoire effacee (seq %u < %ld), relecture complete", u + 1, r.seq, (long)since);
      since = -1;
    }
    if (since >= 0 && r.seq <= since) break;                  // deja envoye
    if (p == omron::ParseResult::Invalid) {
      LOG("utilisateur %d slot %d ignore (valeurs incoherentes)", u + 1, slot);
      continue;
    }
    found[count++] = r;
  }

  LOG("utilisateur %d : slot recent %d, non lues %u, %d nouvelle(s)", u + 1, newest, unread, count);
  for (int i = count - 1; i >= 0; i--) {                      // ordre chronologique
    Serial.println(omron::recordToJson(found[i]));
    anySent = true;
  }
  if (count > 0) saveLastSeq(u, found[0].seq);
  return true;
}

// Ecrit dans l'appareil ce que l'app officielle ecrit a la fin d'un appairage : copie de
// l'index et horloge. Sans cela, l'appareil n'accepte pas la cle aux connexions suivantes.
static bool writePairingSettings() {
  uint8_t head[CLOCK_OFFSET], tail[INDEX_SIZE];
  if (cuff.readBlock(SETTINGS_READ, sizeof head, head) != omron::ReadResult::Ok) return false;
  if (cuff.readBlock(SETTINGS_READ + CLOCK_OFFSET, sizeof tail, tail) != omron::ReadResult::Ok) return false;

  uint8_t clock[CLOCK_SIZE];
  memcpy(clock, tail, CLOCK_SIZE);
  clock[4] |= 1;
  memcpy(clock + 8, pairTime, 6);
  uint8_t sum = 0;
  for (int i = 0; i < CLOCK_SIZE - 2; i++) sum += clock[i];
  clock[CLOCK_SIZE - 2] = sum;

  return cuff.writeBlock(SETTINGS_WRITE, head, INDEX_SIZE) &&
         cuff.writeBlock(SETTINGS_WRITE + CLOCK_OFFSET, clock, CLOCK_SIZE);
}

// Une connexion complete. Retourne true si tout s'est bien passe.
static bool syncOnce(const NimBLEAddress& address) {
  bool pairing = mode == Mode::Pairing;
  if (!pairing && !haveLtk) {
    LOG("pas de cle : utilisez 'key' ou 'pair' (voir l'en-tete du programme)");
    return false;
  }
  if (pairing) NimBLEDevice::deleteBond(address);   // nouvel appairage BLE propre

  LOG("connexion...");
  if (!cuff.connect(client, address, CONNECT_TIMEOUT_MS)) {
    LOG("echec : %s", cuff.error.text);
    cuff.disconnect();
    return false;
  }
  LOG("connecte (MTU %u, chiffrement BLE %s)", cuff.mtu(), cuff.encrypted() ? "oui" : "non");

  omron::SecureSession crypto(pairing ? nullptr : ltk);
  bool ok = cuff.establishSecureSession(crypto, pairing) && cuff.openMemorySession();
  bool anySent = false;
  if (ok && pairing) {
    ok = writePairingSettings();
  } else if (ok) {
    uint8_t index[INDEX_SIZE];
    ok = cuff.readBlock(INDEX_ADDR, INDEX_SIZE, index) == omron::ReadResult::Ok;
    for (int u = 0; ok && u < 2; u++) ok = syncUser(u, index, anySent);
  }
  if (ok) ok = cuff.closeMemorySession();
  if (!ok) LOG("echec : %s", cuff.error.text);
  cuff.disconnect();

  if (ok && pairing) {
    saveLtk(crypto.ltk());
    mode = Mode::Normal;
    LOG("appairage reussi, cle enregistree. Faites une mesure : elle arrivera seule.");
  } else if (ok && !anySent) {
    LOG("aucune nouvelle mesure");
  }
  return ok;
}

// ---------------------------------------------------------------- commandes serie
static bool parseHex(const String& s, uint8_t* out, size_t n) {
  if (s.length() < n * 2) return false;
  for (size_t i = 0; i < n; i++) {
    char b[3] = {s[2 * i], s[2 * i + 1], 0};
    char* end;
    out[i] = strtoul(b, &end, 16);
    if (*end) return false;
  }
  return true;
}

static void handleCommand(String line) {
  line.trim();
  if (line == "status") {
    LOG("cle : %s | mode : %s | seq envoyees : U1=%ld U2=%ld | bonds BLE : %d",
        haveLtk ? "oui" : "non", mode == Mode::Pairing ? "appairage" : "normal",
        (long)lastSeq[0], (long)lastSeq[1], NimBLEDevice::getNumBonds());
  } else if (line.startsWith("key ")) {
    uint8_t key[16];
    if (parseHex(line.substring(4), key, sizeof key)) {
      saveLtk(key);
      LOG("cle enregistree. Mettez le tensiometre en mode appairage (\"P\") pour le lien BLE.");
    } else {
      LOG("format : key <32 caracteres hexadecimaux>");
    }
  } else if (line.startsWith("pair ")) {
    unsigned y, mo, d, h, mi, s;
    if (sscanf(line.c_str() + 5, "%u-%u-%u %u:%u:%u", &y, &mo, &d, &h, &mi, &s) == 6 && y >= 2020 &&
        y < 2100 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31 && h < 24 && mi < 60 && s < 60) {
      uint8_t t[6] = {(uint8_t)(y - 2000), (uint8_t)mo, (uint8_t)d, (uint8_t)h, (uint8_t)mi, (uint8_t)s};
      memcpy(pairTime, t, sizeof t);
      mode = Mode::Pairing;
      LOG("mode appairage : maintenez le bouton Bluetooth du tensiometre jusqu'au \"P\"");
    } else {
      LOG("format : pair AAAA-MM-JJ HH:MM:SS (date et heure actuelles)");
    }
  } else if (line == "full") {
    saveLastSeq(0, -1);
    saveLastSeq(1, -1);
    LOG("tout l'historique sera renvoye a la prochaine connexion");
  } else if (line == "forget") {
    prefs.remove("ltk");
    haveLtk = false;
    NimBLEDevice::deleteAllBonds();
    LOG("cle et liens BLE effaces");
  } else if (line.length()) {
    LOG("commandes : status | key <hex> | pair AAAA-MM-JJ HH:MM:SS | full | forget");
  }
}

// ---------------------------------------------------------------- programme principal
void setup() {
  Serial.begin(115200);
  delay(300);
  loadState();
  cuffAddress = NimBLEAddress(std::string(CUFF_ADDRESS), BLE_ADDR_RANDOM);

  NimBLEDevice::init("omron-esp32");
  NimBLEDevice::setSecurityAuth(true, false, true);          // lien BLE chiffre et memorise
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);  // "Just Works", sans code
  NimBLEDevice::setMTU(247);
  client = NimBLEDevice::createClient();

  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setScanCallbacks(&scanCallbacks, true);   // true = chaque annonce, pas seulement la premiere
  scan->setActiveScan(false);
  scan->setInterval(100);
  scan->setWindow(100);                           // ecoute continue : la fenetre radio est courte
  startScan();

  LOG("pret. Tensiometre %s | cle : %s | tapez 'status' pour l'etat", CUFF_ADDRESS, haveLtk ? "oui" : "NON");
}

void loop() {
  static String input;
  static bool pending = true;
  static uint32_t lastTry = 0, lastOk = 0;
  static uint8_t syncedPayload[31];
  static uint8_t syncedLen = 0;
  static bool everOk = false;

  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      handleCommand(input);
      input = "";
      pending = true;
    } else if (input.length() < 80) {
      input += c;
    }
  }

  // Copie de l'etat des annonces (mis a jour par la tache BLE).
  portENTER_CRITICAL(&adv.lock);
  bool seen = adv.seen, newBurst = adv.newBurst;
  uint32_t lastSeen = adv.lastSeen;
  NimBLEAddress address = adv.address;
  uint8_t payload[31], payloadLen = adv.payloadLen;
  memcpy(payload, adv.payload, payloadLen);
  adv.newBurst = false;
  portEXIT_CRITICAL(&adv.lock);

  uint32_t now = millis();
  if (!seen || now - lastSeen > RECENT_ADV_MS) {
    startScan();
    delay(20);
    return;
  }

  // Nouvelle salve, annonce differente, ou longtemps sans relecture : il peut y avoir du nouveau.
  if (newBurst) pending = true;
  if (payloadLen && (payloadLen != syncedLen || memcmp(payload, syncedPayload, payloadLen) != 0)) pending = true;
  if (!everOk || now - lastOk > RESYNC_AFTER_MS) pending = true;
  if (!pending || now - lastTry < RETRY_DELAY_MS) {
    delay(20);
    return;
  }

  lastTry = now;
  stopScan();                     // la radio ne peut pas scanner et se connecter en meme temps
  bool ok = syncOnce(address);
  startScan();
  if (ok) {
    pending = false;
    everOk = true;
    lastOk = millis();
    memcpy(syncedPayload, payload, payloadLen);
    syncedLen = payloadLen;
  }
}
