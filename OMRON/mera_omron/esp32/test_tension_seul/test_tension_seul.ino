/* TEST seul (sans ecran) : lit la tension Omron HEM-7196T1 et l'affiche sur le moniteur serie.
 *
 * Rejoue exactement le chemin du code Mera : client unique, scan continu avec
 * doublons, lecture sur annonce, session securisee (cle ci-dessous), index + slot.
 * Resultat : ligne JSON (robot) + carte lisible. 115200 bauds.
 *
 * Libs : NimBLE-Arduino 2.x + OmronM4. Carte ESP32.
 */
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <omron_crypto.h>
#include <omron_link.h>
#include <omron_record.h>

// Cle issue de VOTRE appairage (gardez ce fichier prive).
static const uint8_t MY_LTK[16] = {0x47,0x73,0xf7,0xcc,0x1b,0xf9,0x65,0xb1,
                                   0x02,0x73,0xa0,0xf0,0xea,0xb4,0x26,0x02};
static const uint16_t USER_BASE = 0x01C4;   // utilisateur 1
static const uint8_t CURSOR_OFF = 0x00;

static NimBLEAddress addrCuff(std::string("c1:45:20:e6:5a:e6"), BLE_ADDR_RANDOM);
static NimBLEClient* client = nullptr;
static NimBLEScan* scan = nullptr;
static omron::Link cuffLink;
static Preferences prefs;
static int32_t lastSeq = -1;
static volatile bool advSeen = false;
static volatile unsigned long advLast = 0;

class CB : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice* d) override {
    if (d->getAddress() == addrCuff) { advSeen = true; advLast = millis(); }
  }
};
static CB cb;

static const char* categorieTA(int sys, int dia) {
  if (sys >= 180 || dia >= 110) return "HTA grade 3";
  if (sys >= 160 || dia >= 100) return "HTA grade 2";
  if (sys >= 140 || dia >= 90) return "HTA grade 1";
  if (sys >= 130 || dia >= 85) return "Haute-normale";
  if (sys >= 120 || dia >= 80) return "Normale";
  return "Optimale";
}

// Lit LA derniere mesure user 1. Retour : 1 = nouvelle affichee,
// 0 = lecture OK mais rien de neuf (silencieux), -1 = erreur de liaison.
static int lireTension() {
  omron::SecureSession crypto(MY_LTK);
  if (!cuffLink.connect(client, addrCuff, 4000)) { Serial.println("# echec : connexion"); return -1; }
  if (!cuffLink.establishSecureSession(crypto, false) || !cuffLink.openMemorySession()) {
    Serial.println("# echec : session"); cuffLink.disconnect(); return -1;
  }
  uint8_t index[0x18];
  if (cuffLink.readBlock(0x0010, sizeof index, index) != omron::ReadResult::Ok) {
    Serial.println("# echec : index"); cuffLink.disconnect(); return -1;
  }
  bool ok = false;
  uint16_t cur = index[CURSOR_OFF] | (index[CURSOR_OFF + 1] << 8);
  if (cur != 0x8000) {
    int newest = ((cur & 0xFF) - 1 + 60) % 60;
    uint8_t raw[16];
    if (cuffLink.readBlock(USER_BASE + newest * 16, 16, raw) == omron::ReadResult::Ok) {
      omron::Record r;
      if (omron::parseRecord(raw, 1, r) != omron::ParseResult::Empty &&
          (lastSeq < 0 || r.seq > (uint16_t)lastSeq)) {
        Serial.println(omron::recordToJson(r));
        Serial.println("+--------------------------------+");
        Serial.printf("|  TENSION  %02u/%02u %02u:%02u          |\n", r.day, r.month, r.hour, r.minute);
        Serial.printf("|  %3u / %-3u mmHg   %3u bpm      |\n", r.sys, r.dia, r.bpm);
        Serial.printf("|  -> %-26s|\n", categorieTA(r.sys, r.dia));
        if (r.ihb) Serial.println("|  ! Pouls irregulier              |");
        if (r.mov) Serial.println("|  ! Mouvement                      |");
        if (r.cuff) Serial.println("|  ! Brassard mal ajuste            |");
        Serial.println("+--------------------------------+");
        lastSeq = r.seq;
        prefs.putInt("seq1", lastSeq);
        ok = true;
      }
    }
  }
  cuffLink.closeMemorySession();
  cuffLink.disconnect();
  return ok ? 1 : 0;
}

void setup() {
  Serial.begin(115200);
  delay(300);
  prefs.begin("omron", false);
  lastSeq = prefs.getInt("seq1", -1);
  NimBLEDevice::init("test-tension");
  NimBLEDevice::setSecurityAuth(true, false, true);
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
  NimBLEDevice::setMTU(247);
  client = NimBLEDevice::createClient();
  scan = NimBLEDevice::getScan();
  scan->setScanCallbacks(&cb, true);
  scan->setActiveScan(true);
  scan->setInterval(100);
  scan->setWindow(99);
  scan->start(0, false, true);
  Serial.println("# pret. Faites une mesure sur le tensiometre.");
}

void loop() {
  static uint32_t pauseJusqua = 0;   // apres une lecture complete : silence radio 30 s
  if (advSeen && millis() - advLast < 3000 && millis() >= pauseJusqua) {
    advSeen = false;
    scan->stop();
    int rc = lireTension();
    if (rc >= 0) pauseJusqua = millis() + 30000;   // relu a fond : on ne reharcele pas
    scan->clearResults();
    scan->start(0, false, true);
  }
  delay(50);
}
