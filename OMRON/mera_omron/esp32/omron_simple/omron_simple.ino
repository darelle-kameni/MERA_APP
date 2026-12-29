/* Mera - version simple : lit les mesures Omron HEM-7196T1, sans commandes.
 *
 * L'identifiant (LTK) est integre ci-dessous : aucun appairage, aucune saisie.
 * Demarrage -> attend les annonces du tensiomètre -> se connecte -> lit les
 * nouvelles mesures -> les affiche en JSON (une ligne par mesure) -> recommence.
 * Les lignes "#" sont le journal. Redemarrez l'ESP32 pour tout relire.
 *
 * Libs : NimBLE-Arduino 2.x + OmronM4 (dossier libraries). Carte ESP32, 115200 bauds.
 */
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <omron_crypto.h>
#include <omron_link.h>
#include <omron_record.h>

#define LOG(...) do { Serial.print("# "); Serial.printf(__VA_ARGS__); Serial.println(); } while (0)

// ---- reglages (identifiant issu de VOTRE appairage, garde prive) ----
static const char* CUFF_ADDRESS = "c1:45:20:e6:5a:e6";
static const uint8_t MY_LTK[16] = {0x47,0x73,0xf7,0xcc,0x1b,0xf9,0x65,0xb1,
                                   0x02,0x73,0xa0,0xf0,0xea,0xb4,0x26,0x02};
static const uint16_t USER_BASE[2] = {0x01C4, 0x0584};
static const uint8_t CURSOR_OFF[2] = {0x00, 0x02};

// ---- etat ----
static Preferences prefs;
static NimBLEClient* client = nullptr;
static omron::Link cuff;
static NimBLEAddress cuffAddr;
static volatile bool advSeen = false;
static volatile uint32_t advLast = 0;
static int32_t lastSeq[2] = {-1, -1};

class ScanCB : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice* d) override {
    if (d->getAddress() == cuffAddr) { advSeen = true; advLast = millis(); }
  }
};
static ScanCB scanCB;

// Categorie ESC/ESH indicative (SYS ou DIA la plus haute).
static const char* categorieTA(int sys, int dia) {
  int c = 0;  // 0 optimale 1 normale 2 haute-normale 3 grade1 4 grade2 5 grade3
  if (sys >= 180 || dia >= 110) c = 5;
  else if (sys >= 160 || dia >= 100) c = 4;
  else if (sys >= 140 || dia >= 90) c = 3;
  else if (sys >= 130 || dia >= 85) c = 2;
  else if (sys >= 120 || dia >= 80) c = 1;
  static const char* noms[] = {"Optimale", "Normale", "Haute-normale",
                               "HTA grade 1", "HTA grade 2", "HTA grade 3"};
  return noms[c];
}
static void printCarte(const omron::Record& r) {
  Serial.println("+--------------------------------+");
  Serial.printf("|  TENSION  U%u  %02u/%02u %02u:%02u      |\n",
                r.user, r.day, r.month, r.hour, r.minute);
  Serial.printf("|  %3u / %-3u mmHg   ♥ %3u bpm  |\n", r.sys, r.dia, r.bpm);
  Serial.printf("|  -> %-26s|\n", categorieTA(r.sys, r.dia));
  if (r.ihb) Serial.println("|  ! Pouls irregulier detecte      |");
  if (r.mov) Serial.println("|  ! Mesure avec mouvement         |");
  if (r.cuff) Serial.println("|  ! Brassard mal ajuste           |");
  Serial.println("+--------------------------------+");
}
static bool readOnce() {
  omron::SecureSession crypto(MY_LTK);
  if (!cuff.connect(client, cuffAddr, 4000)) { LOG("connexion impossible : %s", cuff.error.text); return false; }
  if (!cuff.establishSecureSession(crypto, false) || !cuff.openMemorySession()) {
    LOG("session impossible : %s", cuff.error.text);
    cuff.disconnect();
    return false;
  }
  uint8_t index[0x18];
  if (cuff.readBlock(0x0010, sizeof index, index) != omron::ReadResult::Ok) {
    LOG("index illisible");
    cuff.disconnect();
    return false;
  }
  bool sent = false;
  { // utilisateur 1 uniquement
    const int u = 0;
    uint16_t cur = index[CURSOR_OFF[u]] | (index[CURSOR_OFF[u] + 1] << 8);
    if (cur == 0x8000) {
      LOG("utilisateur 1 vide");
    } else {
      int newest = ((cur & 0xFF) - 1 + 60) % 60;
      omron::Record found[60];
      int n = 0, refus = 0;
      for (int k = 0; k < 60; k++) {
        int slot = (newest - k + 60) % 60;
        uint8_t raw[16];
        omron::ReadResult r = cuff.readBlock(USER_BASE[u] + slot * 16, 16, raw);
        if (r == omron::ReadResult::Error) break;
        if (r == omron::ReadResult::Refused) { if (++refus >= 3) break; else continue; }
        refus = 0;
        omron::Record rec;
        if (omron::parseRecord(raw, u + 1, rec) == omron::ParseResult::Empty) break;
        if (lastSeq[u] >= 0 && rec.seq <= (uint16_t)lastSeq[u]) break;  // deja envoyee
        found[n++] = rec;
      }
      for (int i = n - 1; i >= 0; i--) {
        Serial.println(omron::recordToJson(found[i]));  // robot : ligne JSON
        printCarte(found[i]);                            // humain : jolie carte
        sent = true;
      }
      if (n > 0) {
        lastSeq[u] = found[0].seq;
        prefs.putInt("seq1", lastSeq[u]);
      }
    }
  }
  cuff.closeMemorySession();
  cuff.disconnect();
  if (!sent) LOG("aucune nouvelle mesure");
  return true;
}

void setup() {
  Serial.begin(115200);
  delay(300);
  prefs.begin("omron", false);
  lastSeq[0] = prefs.getInt("seq1", -1);
  lastSeq[1] = prefs.getInt("seq2", -1);
  cuffAddr = NimBLEAddress(std::string(CUFF_ADDRESS), BLE_ADDR_RANDOM);
  NimBLEDevice::init("omron-esp32");
  NimBLEDevice::setSecurityAuth(true, false, true);
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
  NimBLEDevice::setMTU(247);
  client = NimBLEDevice::createClient();
  NimBLEScan* sc = NimBLEDevice::getScan();
  sc->setScanCallbacks(&scanCB, true);
  sc->setActiveScan(false);
  sc->setInterval(100);
  sc->setWindow(100);
  sc->start(0, false, true);
  LOG("pret. En attente du tensiometre...");
}

void loop() {
  static uint32_t lastTry = 0;
  if (!advSeen || millis() - advLast > 3000 || millis() - lastTry < 2000) { delay(50); return; }
  lastTry = millis();
  NimBLEDevice::getScan()->stop();
  readOnce();
  NimBLEDevice::getScan()->start(0, false, true);
}
