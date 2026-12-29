#include <SPI.h>
#include <Wire.h>
#include <MFRC522.h>
#include <TFT_eSPI.h>
#include <Adafruit_MLX90614.h>
#include "MAX30105.h"
#include "heartRate.h"
#include <NimBLEDevice.h>
#include <Preferences.h>
#include <omron_crypto.h>
#include <omron_link.h>
#include <omron_record.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>

#define RFID_SS_PIN 5
#define RFID_RST_PIN 27
#define TFT_CS_PIN 15
#define BUZZER_PIN 32

// Notes MERA
#define NOTE_C4 262
#define NOTE_E4 330
#define NOTE_G4 392
#define NOTE_C5 523
#define NOTE_E5 659
#define NOTE_G5 784

// Bus I2C : MAX30102 + MLX90614
#define I2C_SDA_PIN 21
#define I2C_SCL_PIN 22

// Durees (ms)
#define AUTH_DISPLAY_TIME 2000
#define HR_TIMEOUT 30000    // Securite : passe a la temperature apres 30 s max
#define TEMP_TIMEOUT 20000  // Securite : passe a la balance apres 20 s max
#define RECAP_DURATION 10000

// --- Constantes reprises du code MERA ---
#define SEUIL_IR_DOIGT 15000
#define TEMPS_MIN_MESURE_BPM 3000  // prise rapide : validation des ~3 s
#define NOMBRE_MESURES_STABLES_REQUIS 2

// SpO2 (PulseOx pro MERA)
#define SPO2_BUFFER_SIZE 8
#define SPO2_COEFF_A 104.0
#define SPO2_COEFF_B -17.0
#define SPO2_DC_ALPHA 0.8

// Beat Finder Pro (MERA)
#define BPM_BUFFER_SIZE 6
#define KALMAN_PROCESS_NOISE 1.0
#define KALMAN_MEASUREMENT_NOISE 2.0
#define BEAT_PATTERN_MIN 200
#define BEAT_PATTERN_MAX 1800

// Temperature MERA : on ignore tout en dessous de 33 C
#define INTERVALLE_LECTURE_TEMP 300
#define SEUIL_TEMP_PRESENCE 33.0

// WiFi OLAX + reseau fixe (internet via la passerelle OLAX).
// ESP32 = 192.168.150.11, Raspberry = 192.168.150.10 (meme sous-reseau).
#define WIFI_SSID "OLAX-CPE-FF007"
#define WIFI_PASS "12345678"
#define WIFI_TIMEOUT_MS 10000
#define RASPBERRY_IP "192.168.150.10"  // API yeux + audio
#define AUDIO_TARGET RASPBERRY_IP      // audios joues par la Raspberry (changer si PC separe)
#define RPI_PORT 5000

// Backend MERA (application) : client HTTPS, token fixe
#define API_MERA_BASE "https://mera-app.onrender.com"
#define API_MERA_TOKEN "dev_XBKAZNXtx4fu6AD4zp5PPReHvrShzd8B"
#define SERVER_TIMEOUT_MS 8000   // large : cold start Render possible
#define HEARTBEAT_INTERVAL_MS 30000
#define MAX_QUEUE_SIZE 20
#define MAX_RETRY_SEND 3
const String API_MERA_HEARTBEAT = String(API_MERA_BASE) + "/api/robot/heartbeat";
const String API_MERA_LOOKUP = String(API_MERA_BASE) + "/api/robot/lookup";
const String API_MERA_MEASUREMENTS = String(API_MERA_BASE) + "/api/robot/measurements";

// Codes audio joues par la Raspberry (POST /play_audio {"audio_code":N})
// 001_3 Accueil 6.5s | 002_3 Badge 4.5s | 005_3 Tension 6.0s | 004_3 Rythme 4.0s
// 006_3 Temp 3.5s | 003_3 Yeux 5.0s | 007_3 Poids 5.0s
// 008_2 Analyse 1.5s (apres chaque prise) | 009_2 Conclusion 6.0s (recap)
enum AudioCode {
  AUDIO_ACCUEIL = 1,      // fin de barre de chargement
  AUDIO_BADGE = 2,        // ecran d'attente
  AUDIO_YEUX = 3,         // avant mesure yeux
  AUDIO_RYTHME = 4,       // avant mesure coeur
  AUDIO_TENSION = 5,      // avant mesure tension (brassard)
  AUDIO_TEMPERATURE = 6,  // avant mesure temperature
  AUDIO_POIDS = 7,        // avant mesure poids
  AUDIO_ANALYSE = 8,      // apres chaque prise
  AUDIO_FIN = 9           // recapitulatif
};

// Durees audio (ms) : on attend la fin de l'instruction AVANT la prise
#define DUREE_ACCUEIL_MS 6500
#define DUREE_YEUX_MS 5000
#define DUREE_RYTHME_MS 4000
#define DUREE_TENSION_MS 6000
#define DUREE_TEMPERATURE_MS 3500
#define DUREE_POIDS_MS 5000
#define DUREE_ANALYSE_MS 1500
#define DUREE_COURTE_MS 800          // pause quand l'audio a echoue / hors ligne
#define REPOS_ACCUEIL_BADGE_MS 2000  // silence entre 001 Accueil et 002 Badge

// Cibles pour finirPrise() : quelle annonce lancer apres le 008
#define APRES_ANALYSE_TEMP 0
#define APRES_ANALYSE_POIDS 1
#define APRES_ANALYSE_RECAP 2
#define APRES_ANALYSE_RYTHME 3
#define APRES_ANALYSE_YEUX 4

// Etapes yeux (non-bloquant) : 0 countdown, 1 envoi capture, 2 polling, 3 echec
#define EYE_COUNTDOWN_S 3
#define EYE_POLL_MS 2000
#define EYE_TIMEOUT_MS 40000
#define EYE_FAIL_DWELL_MS 2000

// Balance BLE (logique reprise de "balance sans fils/code_eps32")
// MAC 98:F6:7A:66:58:4E, poids dans manufacturer data, filtre 10-300 kg
#define BALANCE_MAC "98:f6:7a:66:58:4e"
#define BLE_WEIGHT_MIN 10.0             // Poids min valide (scanner Python)
#define BLE_WEIGHT_MAX 300.0            // Poids max valide
#define BLE_WEIGHT_STABLE_TOL 0.3       // +/-300 g pour considerer stable
#define BLE_WEIGHT_STABLE_COUNT 5       // 5 lectures stables consecutives
#define WEIGHT_MIN_PHYSIO 5.0           // Poids minimal physiologique (kg)
#define WEIGHT_MAX_PHYSIO 250.0         // Poids maximal physiologique (kg)
#define WEIGHT_TIMEOUT_DETECTION 30000  // 30 s pour monter sur la balance
#define WEIGHT_TIMEOUT_TOTAL 45000      // 45 s timeout absolu

TFT_eSPI tft = TFT_eSPI();
MFRC522 rfid(RFID_SS_PIN, RFID_RST_PIN);
Adafruit_MLX90614 mlx = Adafruit_MLX90614();
MAX30105 particleSensor;

// Machine a etats
enum State { WAIT_CARD,
             AUTH_OK,
             TENSION,
             EYE,
             MEASURE_HR,
             MEASURE_TEMP,
             MEASURE_WEIGHT,
             RECAP,
             AUDIO_DWELL,
             ANALYSE_DWELL };
State state = WAIT_CARD;
unsigned long stateStart = 0;

// Dwell audio non bloquant : on laisse l'instruction se jouer AVANT la prise
State dwellCible = MEASURE_HR;
unsigned long dwellFin = 0;
int apresAnalyse = APRES_ANALYSE_TEMP;

void demarrerDwell(State cible, AudioCode audio, unsigned long dureeMs) {
  bool ok = envoyerSignalAudio(audio);
  dwellCible = cible;
  dwellFin = millis() + (ok ? dureeMs : DUREE_COURTE_MS);
  state = AUDIO_DWELL;
}

// 008 Analyse apres chaque prise reussie/tentee, puis annonce suivante
void finirPrise(int prochaineAnnonce) {
  bool ok = envoyerSignalAudio(AUDIO_ANALYSE);
  apresAnalyse = prochaineAnnonce;
  dwellFin = millis() + (ok ? DUREE_ANALYSE_MS : DUREE_COURTE_MS);
  state = ANALYSE_DWELL;
}

// WiFi + Raspberry
bool wifiConnected = false;
unsigned long dernierCheckWiFi = 0;
unsigned long dernierHeartbeat = 0;

// Patient reconnu via lookup (sinon mode invite)
char patientPrenom[30] = "";
char patientNom[30] = "";
bool patientConnu = false;

// File d'attente offline (RAM, 20 mesures)
struct MesureEnAttente {
  char uid[24];  // 20 car. suffisent pour un UID 7 octets ("AA:BB:...:11\0")
  int bpm, spo2, sys, dia;
  float temp, poids;
  char eyeG[30], eyeD[30];
  float eyeGC, eyeDC;
  int alerte;
  int tentatives;
};
MesureEnAttente fileAttente[MAX_QUEUE_SIZE];
int fileN = 0;

// Resultats yeux (affiches slot 5 du recap)
char eyeGauche[30] = "";
char eyeDroit[30] = "";
float eyeGaucheConf = 0, eyeDroitConf = 0;
int eyeAlerte = 0;
bool yeuxDisponibles = false;
bool eyeCaptureBipe = false;  // bip capture_done une seule fois (pas a chaque poll)
char eyeSession[60] = "";
int eyeStep = 0;
unsigned long eyeT0 = 0, eyeLastPoll = 0, eyeLastSec = 999, eyeFailT0 = 0;

// Donnees patient
String cardUID = "";
String cardType = "";
int bpmInst = 0, spo2Inst = 0;
int bpmStable = 0, spo2Stable = 0;
float tempFiltree = 0, tempStable = 0;
float temperatureAmbiante = 0;

// --- Variables algo SpO2 (MERA) ---
float spo2Buffer[SPO2_BUFFER_SIZE];
int spo2BufferIndex = 0;
int spo2Echantillons = 0;  // echantillons reels dans le buffer (pas de valeur par defaut)
float irDC = 0, irAC = 0, redDC = 0, redAC = 0;
int spo2Counter = 0;

// --- Variables algo BPM Beat Finder Pro (MERA) ---
float bpmBuffer[BPM_BUFFER_SIZE] = { 0 };
int bpmBufferIndex = 0;
float kalmanState = 0;
float kalmanCovariance = 1.0;
long lastBeatTime = 0;
float bpmVariance = 0;
int beatPatternCount = 0;
float adaptativeTolerance = 10.0;
unsigned long debutMesureStable = 0;
int compteurMesuresStables = 0;
int dernierBPMValide = 0;
bool doigtPresent = false;
unsigned long dernierLogIR = 0;
unsigned long dernierRefreshHR = 0;
float signalQualiteFiltree = 0;  // EMA : barre de signal fluide, sans saccades
// Calibration ambiante IR (miroir de la compensation ambiante en temperature)
long irAmbiantBase = 0;
int seuilDoigtDynamique = SEUIL_IR_DOIGT;
bool calibrationIR = false;
unsigned long debutCalibrationIR = 0;
long sommeCalibIR = 0;
int nbCalibIR = 0;
int compteurBeatsValides = 0;  // beats valides depuis debut de phase
float forcePouls = 0;          // EMA |IR AC| : force du pouls, anti-artefacts mouvement
#define SPO2_MIN_ECHANTILLONS 2  // 2 mesures reelles -> SpO2 affiche en live (~2 s)
#define SPO2_MIN_BEATS_VALIDES 3  // couplage BPM/SpO2 pour la validation (etait 6)
#define FORCE_POULS_MIN 80.0

// --- Variables temperature (MERA) ---
float historiqueTemperature[5] = { 0, 0, 0, 0, 0 };
int indexHistoriqueTemperature = 0;
unsigned long debutStabilisationTemp = 0;
bool stabilisationTempEnCours = false;
unsigned long derniereLectureTemp = 0;

// --- BLE NimBLE partage : balance (poids) + brassard Omron (tension) ---
// UN SEUL stack (Bluedroid et NimBLE ne cohabitent pas ; OmronM4 exige NimBLE).
// La balance diffuse le poids dans les manufacturer data (octets 2-3 = poids,
// 0-1 = ID fabricant ; repli [0],[1] si la lib ne renvoie pas l'ID).
float poidsInst = 0, poidsStable = 0;
static NimBLEScan *pScanBLE = nullptr;
static NimBLEClient *pClientOmron = nullptr;
static NimBLEAddress addrCuff(std::string("c1:45:20:e6:5a:e6"), BLE_ADDR_RANDOM);
volatile float bleWeightValue = 0;
volatile bool bleWeightNew = false;
volatile bool cuffAdvSeen = false;
volatile unsigned long cuffAdvLast = 0;
bool balanceScanActive = false;
float bleStableRef = 0;
int bleStableCount = 0;
unsigned long debutMesurePoids = 0;
bool utilisateurDetecte = false;
static bool bleStackReady = false;

// ---- Tensiometre Omron HEM-7196T1 (issu de omron_simple.ino, valide) ----
static const char *CUFF_ADDRESS = "c1:45:20:e6:5a:e6";
static const uint8_t MY_LTK[16] = {0xe7, 0xeb, 0x76, 0xf2, 0x5a, 0x23, 0xc7, 0xda,
                                   0xd5, 0x68, 0xa7, 0x7b, 0x99, 0xb5, 0xb7, 0x97};
static const uint16_t USER_BASE[2] = { 0x01C4, 0x0584 };
static const uint8_t CURSOR_OFF[2] = { 0x00, 0x02 };
static Preferences prefsOmron;
static omron::Link cuffLink;
static int32_t lastSeqT[2] = { -1, -1 };
// Resultats tension (recap slot 5)
int tensionSys = 0, tensionDia = 0, tensionBpm = 0;
bool tensionValide = false;
bool tensionIhb = false, tensionMov = false, tensionCuffFlag = false;
// Etat phase tension : 0 attente pub, 1 lecture
int tensionStep = 0;
unsigned long tensionT0 = 0, tensionLastSec = 999;
#define TENSION_TIMEOUT_MS 120000  // 120 s : gonflage + mesure brassard
#define TENSION_RETRY 5            // essais par annonce (la 1re connexion rate souvent)

// Recrée un client propre : un client coincé après un échec refuse la suivante.
void resetClientOmron() {
  if (pClientOmron) {
    if (pClientOmron->isConnected()) pClientOmron->disconnect();
    NimBLEDevice::deleteClient(pClientOmron);
  }
  pClientOmron = NimBLEDevice::createClient();
}

class MeraScanCB : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice *d) override {
    // 1) Brassard Omron ?
    if (d->getAddress() == addrCuff) {
      cuffAdvSeen = true;
      cuffAdvLast = millis();
      return;
    }
    // 2) Balance ? (comparaison insensible a la casse)
    String a = String(d->getAddress().toString().c_str());
    a.toLowerCase();
    if (a != BALANCE_MAC) return;
    std::string mdata = d->getManufacturerData();
    float val = 0;
    bool ok = false;
    if (mdata.length() >= 4) {  // avec ID fabricant (cas nominal Arduino)
      uint16_t raw = ((uint16_t)(uint8_t)mdata[2] << 8) | (uint8_t)mdata[3];
      val = raw / 100.0f;
      if (val >= BLE_WEIGHT_MIN && val <= BLE_WEIGHT_MAX) ok = true;
    }
    if (!ok && mdata.length() >= 2) {  // repli : sans ID fabricant
      uint16_t raw = ((uint16_t)(uint8_t)mdata[0] << 8) | (uint8_t)mdata[1];
      val = raw / 100.0f;
      if (val >= BLE_WEIGHT_MIN && val <= BLE_WEIGHT_MAX) ok = true;
    }
    if (!ok) return;
    bleWeightValue = val;
    bleWeightNew = true;
  }
};

// Objet callback unique (pas de new/fuite a chaque cycle)
static MeraScanCB scanCB;

// Scan continu NON bloquant (partage poids + tension).
// Stack initialise UNE SEULE FOIS (jamais deinit) : remarche a chaque cycle.
void demarrerScanBLE() {
  if (pScanBLE == nullptr) pScanBLE = NimBLEDevice::getScan();
  if (pScanBLE == nullptr) {
    Serial.println("[BLE] ERROR: null scan object");
    return;
  }
  pScanBLE->setScanCallbacks(&scanCB, true);  // doublons gardes
  pScanBLE->setActiveScan(true);
  pScanBLE->setInterval(100);
  pScanBLE->setWindow(99);
  pScanBLE->clearResults();
  if (!pScanBLE->start(0, false, true)) {  // continu, non bloquant
    Serial.println("[BLE] ERROR: start() refused");
    return;
  }
  Serial.println("[BLE] Scan started");
}

void arreterScanBLE() {
  if (pScanBLE) {
    pScanBLE->stop();
    pScanBLE->clearResults();
  }
  // PAS de deinit() : le stack reste pret pour le prochain cycle.
}

void demarrerScanBalance() {
  if (balanceScanActive) return;
  Serial.println("[BLE] Starting scale scan...");
  bleWeightNew = false;
  bleWeightValue = 0;
  demarrerScanBLE();
  balanceScanActive = true;
}

void arreterScanBalance() {
  if (!balanceScanActive) return;
  arreterScanBLE();
  balanceScanActive = false;
  Serial.println("[BLE] Scale scan stopped");
}

void reinitialiserPoidsBLE() {
  bleWeightValue = 0;
  bleWeightNew = false;
  bleStableRef = 0;
  bleStableCount = 0;
  utilisateurDetecte = false;
  poidsInst = 0;
  poidsStable = 0;
  debutMesurePoids = millis();
  Serial.println("[WEIGHT] Reset (BLE)");
}

// ============================================================
// Affichage (base = ton code qui marche)
// ============================================================

// ============================================================
// Buzzer MERA (GPIO 32)
// ============================================================

void beep(int freq, int duration) {
  if (freq > 0) tone(BUZZER_PIN, freq, duration);
  delay(duration);
  noTone(BUZZER_PIN);
}

void beepOK() {
  beep(NOTE_C5, 100);
  delay(50);
  beep(NOTE_E5, 100);
}

void beepError() {
  beep(NOTE_E4, 150);
  delay(50);
  beep(NOTE_C4, 150);
}

void beepWarning() {
  beep(NOTE_G4, 100);
  delay(50);
  beep(NOTE_G4, 100);
}

void beepBadgeDetected() {
  beep(NOTE_G5, 80);
  delay(30);
  beep(NOTE_C5, 80);
}

// (beepBadgeDetected reste bloquant volontairement : le bip doit sonner
//  immediatement, meme pendant le lookup patient qui bloque la boucle)

void initBuzzer() {
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  Serial.println("[BUZZER] OK on GPIO 32");
}

// ============================================================
// Bips NON-BLOQUANTS (file d'attente, tout reste fluide)
// tone(pin, freq, dur) sur ESP32 s'arrete tout seul : aucun delay.
// beepPump() a appeler a chaque tour de loop().
// ============================================================
#define BEEP_QUEUE_SIZE 12
struct BeepNote {
  int freq;
  int dur;
  int gap;
};
BeepNote beepQueue[BEEP_QUEUE_SIZE];
int beepQHead = 0, beepQTail = 0, beepQCount = 0;
unsigned long beepLibreA = 0;

void qbeep(int freq, int dur, int gap = 40) {
  if (beepQCount >= BEEP_QUEUE_SIZE) return;  // file pleine -> on jette
  beepQueue[beepQTail].freq = freq;
  beepQueue[beepQTail].dur = dur;
  beepQueue[beepQTail].gap = gap;
  beepQTail = (beepQTail + 1) % BEEP_QUEUE_SIZE;
  beepQCount++;
}

void beepPump() {
  unsigned long now = millis();
  if (now < beepLibreA || beepQCount == 0) return;
  BeepNote n = beepQueue[beepQHead];
  beepQHead = (beepQHead + 1) % BEEP_QUEUE_SIZE;
  beepQCount--;
  if (n.freq > 0) tone(BUZZER_PIN, n.freq, n.dur);
  beepLibreA = now + (unsigned long)n.dur + (unsigned long)n.gap;
}

void beepOK_NB() {
  qbeep(NOTE_C5, 100);
  qbeep(NOTE_E5, 100);
}
void beepError_NB() {
  qbeep(NOTE_E4, 150);
  qbeep(NOTE_C4, 150);
}
void beepWarning_NB() {
  qbeep(NOTE_G4, 100);
  qbeep(NOTE_G4, 100);
}
void beepMesureComplete_NB() {
  qbeep(NOTE_C5, 100, 30);
  qbeep(NOTE_E5, 100, 30);
  qbeep(NOTE_G5, 150);
}

// ============================================================
// Demarrage MERA V2 (logique reprise du code MERA : bootScreen)
// ============================================================

void bootScreenMERA_V2() {
  Serial.println("[BOOT] MERA V2 - Boot screen");
  int w = tft.width();
  int h = tft.height();

  tft.fillScreen(TFT_BLACK);
  delay(100);

  tft.drawRect(8, 8, w - 16, h - 16, TFT_BLUE);

  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.drawString("MERA", w / 2, 28, 6);

  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("MEDICAL ROBOT", w / 2, 78, 4);
  tft.drawString("MERA V2 - ESP32", w / 2, 112, 4);
  tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
  tft.drawString("BP + BPM + TEMP + EYES + WGT", w / 2, 132, 2);

  int bW = w - 80;
  int bX = (w - bW) / 2;
  int bY = h - 60;
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("Initializing...", w / 2, bY - 26, 4);
  tft.drawRect(bX, bY, bW, 10, TFT_WHITE);

  for (int i = 0; i <= 100; i += 5) {
    int fw = (bW - 2) * i / 100;
    tft.fillRect(bX + 1, bY + 1, fw, 8, TFT_BLUE);
    if (i % 25 == 0 && i > 0) beep(NOTE_C4 + (i / 25) * 100, 60);
    delay(35);
  }

  tft.setTextColor(TFT_GREEN, TFT_BLACK);
  tft.drawString("SYSTEM READY", w / 2, bY + 18, 4);
  beep(NOTE_C5, 100);
  delay(50);
  beep(NOTE_E5, 100);
  delay(50);
  beep(NOTE_G5, 150);
  // 001 Accueil : joue quand la barre est finie, on attend sa duree (boot = bloquant OK)
  Serial.println("[BOOT] Boot screen done - playing welcome (001)...");
  delay(envoyerSignalAudio(AUDIO_ACCUEIL) ? DUREE_ACCUEIL_MS : 1000);
  delay(800);
}

void drawHeader() {
  tft.fillScreen(TFT_BLACK);
  tft.fillRect(0, 0, tft.width(), 40, TFT_BLUE);
  tft.setTextColor(TFT_WHITE, TFT_BLUE);
  tft.setTextDatum(MC_DATUM);
  tft.drawString("MERA", tft.width() / 2, 20, 4);
}

void showWaiting() {
  tft.fillRect(0, 50, tft.width(), tft.height() - 50, TFT_BLACK);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  tft.drawString("Present your card...", tft.width() / 2, tft.height() / 2, 4);
}

// Ecran badge : patient reconnu -> nom en avant + ID dessous ;
// sinon UID + type (avec "Searching patient..." pendant le lookup).
void showCard(const String &uid, const String &type, bool recherche = false) {
  tft.fillRect(0, 50, tft.width(), tft.height() - 50, TFT_BLACK);
  tft.setTextDatum(TL_DATUM);

  tft.setTextColor(TFT_GREEN, TFT_BLACK);
  tft.drawString("Card detected !", 20, 70, 4);

  if (patientConnu) {
    // Nom en avant
    String nom = String(patientPrenom) + " " + String(patientNom);
    nom.trim();
    if (nom.length() > 20) nom = nom.substring(0, 20);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString("Name:", 20, 125, 4);
    tft.setTextColor(TFT_CYAN, TFT_BLACK);
    tft.drawString(nom, 20, 160, 4);
    // ID de la carte juste en dessous (discret)
    tft.setTextColor(TFT_SILVER, TFT_BLACK);
    tft.drawString("ID: " + uid, 20, 210, 2);
    tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
    tft.drawString("Type: " + type, 20, 236, 2);
  } else {
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString("UID:", 20, 130, 4);
    tft.setTextColor(TFT_CYAN, TFT_BLACK);
    tft.drawString(uid, 20, 165, 4);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString("Type:", 20, 220, 4);
    tft.setTextColor(TFT_ORANGE, TFT_BLACK);
    tft.drawString(type, 20, 255, 4);
    if (recherche) {
      tft.setTextColor(TFT_YELLOW, TFT_BLACK);
      tft.drawString("Searching patient...", 20, 292, 2);
    }
  }
}

void showMeasureHR() {
  tft.fillRect(0, 50, tft.width(), tft.height() - 50, TFT_BLACK);
  int w = tft.width();
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(TFT_GREEN, TFT_BLACK);
  tft.drawString("Heart + SpO2", w / 2, 52, 4);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("Place your finger !", w / 2, 84, 4);
  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  tft.drawString("BPM", w / 4, 114, 4);
  tft.drawString("SpO2", 3 * w / 4, 114, 4);
}

void updateHRSpO2Display(int bpm, int spo2, long irValue) {
  int w = tft.width();
  // Valeurs BPM / SpO2 en grand (font 6)
  tft.fillRect(0, 140, tft.width(), 54, TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(bpm > 0 ? TFT_CYAN : TFT_DARKGREY, TFT_BLACK);
  tft.drawString(bpm > 0 ? String(bpm) : "--", w / 4, 142, 6);
  tft.setTextColor(spo2 > 0 ? TFT_MAGENTA : TFT_DARKGREY, TFT_BLACK);
  tft.drawString(spo2 > 0 ? String(spo2) + "%" : "--%", 3 * w / 4, 142, 6);

  // Intensite du doigt : qualite lissee (EMA) -> barre fluide, sans saccades
  // Le seuil est dynamique (calibre sur la lumiere ambiante).
  float qualiteBrute = 0;
  if (irValue > seuilDoigtDynamique) {
    qualiteBrute = (float)(irValue - seuilDoigtDynamique) / 30000.0 * 100.0;
    if (qualiteBrute > 100) qualiteBrute = 100;
  }
  const float SIG_ALPHA = 0.25;
  signalQualiteFiltree = SIG_ALPHA * qualiteBrute + (1 - SIG_ALPHA) * signalQualiteFiltree;
  float qualite = signalQualiteFiltree;
  uint16_t qc = TFT_RED;
  if (qualite > 75) qc = TFT_GREEN;
  else if (qualite > 50) qc = TFT_YELLOW;
  else if (qualite > 25) qc = TFT_ORANGE;

  // Barre courte cote droit (comme MERA : label a gauche, barre + % a droite)
  tft.fillRect(0, 196, tft.width(), 54, TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("Signal:", 16, 198, 4);
  int bx = 136, bw = 100, bh = 10, by = 202;
  tft.drawRect(bx, by, bw, bh, TFT_WHITE);
  int fw = (int)((bw - 2) * qualite / 100.0);
  if (fw > 0) tft.fillRect(bx + 1, by + 1, fw, bh - 2, qc);
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(qc, TFT_BLACK);
  tft.drawString(String((int)(qualite + 0.5)) + "%", w - 16, 198, 4);
  // Statut : descripteur lisible (plus d'affichage brut IR)
  tft.setTextDatum(TC_DATUM);
  String st;
  uint16_t sc;
  if (calibrationIR) {
    st = "Calibrating...";
    sc = TFT_YELLOW;
  } else if (!doigtPresent) {
    st = "Waiting...";
    sc = TFT_ORANGE;
  } else if (qualite > 75) {
    st = "Excellent";
    sc = TFT_GREEN;
  } else if (qualite > 50) {
    st = "Good - hold on";
    sc = TFT_GREEN;
  } else if (qualite > 25) {
    st = "Weak - press gently";
    sc = TFT_YELLOW;
  } else {
    st = "Press finger...";
    sc = TFT_ORANGE;
  }
  tft.setTextColor(sc, TFT_BLACK);
  tft.drawString(st, w / 2, 226, 4);
}

void showMeasureTemp() {
  tft.fillRect(0, 50, tft.width(), tft.height() - 50, TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(TFT_ORANGE, TFT_BLACK);
  tft.drawString("Temperature", tft.width() / 2, 55, 4);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("Forehead close !", tft.width() / 2, 90, 4);
  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  tft.drawString("Temp", tft.width() / 2, 122, 4);
}

void updateTempDisplay(float temp) {
  tft.fillRect(0, 150, tft.width(), 56, TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(temp > 0 ? TFT_MAGENTA : TFT_DARKGREY, TFT_BLACK);
  String txt = temp > 0 ? String(temp, 1) + " C" : "--.-";
  tft.drawString(txt, tft.width() / 2, 152, 6);
}

// Ligne statut : temperature piece + etat (toujours lisible, petit)
void updateTempStatus(float amb, const String &msg, uint16_t color) {
  tft.fillRect(0, 210, tft.width(), 22, TFT_BLACK);
  String left = (amb > 0 ? "Room " + String(amb, 1) + "C" : "Room --") + "  |  ";
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
  tft.drawString(left, tft.width() / 2, 212, 2);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(color, TFT_BLACK);
  tft.drawString(msg, tft.width() / 2, 212, 2);
}

void showEye() {
  tft.fillRect(0, 50, tft.width(), tft.height() - 50, TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.drawString("Eye Test", tft.width() / 2, 55, 4);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("Look at camera", tft.width() / 2, 90, 4);
}

// Grand compteur / statut yeux (font 6)
void updateEyeBig(const String &txt, uint16_t color) {
  tft.fillRect(0, 130, tft.width(), 60, TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(color, TFT_BLACK);
  tft.drawString(txt, tft.width() / 2, 135, 6);
}

// Petite ligne statut yeux
String dernierEyeStatus = "@@";
void resetEyeStatus() {
  dernierEyeStatus = "@@";
}
void updateEyeStatus(const String &msg, uint16_t color) {
  if (msg == dernierEyeStatus) return;
  dernierEyeStatus = msg;
  tft.fillRect(0, 205, tft.width(), 25, TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(color, TFT_BLACK);
  tft.drawString(msg, tft.width() / 2, 208, 2);
}

// Petit coeur rouge dessine (font 6/7 n'a pas le glyphe ♥)
void drawHeartIcon(int cx, int cy, int s, uint16_t color) {
  tft.fillCircle(cx - s / 2, cy, s / 2, color);
  tft.fillCircle(cx + s / 2, cy, s / 2, color);
  tft.fillTriangle(cx - s, cy + s / 4, cx + s, cy + s / 4, cx, cy + s, color);
}

void showTension() {
  tft.fillRect(0, 50, tft.width(), tft.height() - 50, TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.drawString("Blood Pressure", tft.width() / 2, 55, 4);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("Put cuff on !", tft.width() / 2, 90, 4);
}

// Resultat : "97 / 68" grand + "mmHg" + coeur + "67 bpm"
void showTensionResult() {
  tft.fillRect(0, 120, tft.width(), 85, TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString(String(tensionSys) + " / " + String(tensionDia), tft.width() / 2, 125, 7);
  tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
  tft.drawString("mmHg", tft.width() / 2, 178, 2);
  int w = tft.width();
  drawHeartIcon(w / 2 - 52, 196, 9, TFT_RED);
  tft.setTextColor(TFT_MAGENTA, TFT_BLACK);
  tft.drawString(String(tensionBpm) + " bpm", w / 2 + 12, 188, 4);
}

// Ligne statut tension (petit, mis a jour seulement sur changement)
String dernierTensionStatus = "@@";
void resetTensionStatus() {
  dernierTensionStatus = "@@";
}
void updateTensionStatus(const String &msg, uint16_t color) {
  if (msg == dernierTensionStatus) return;
  dernierTensionStatus = msg;
  tft.fillRect(0, 210, tft.width(), 22, TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(color, TFT_BLACK);
  tft.drawString(msg, tft.width() / 2, 212, 2);
}

void showMeasureWeight() {
  tft.fillRect(0, 50, tft.width(), tft.height() - 50, TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(TFT_CYAN, TFT_BLACK);
  tft.drawString("Weight", tft.width() / 2, 55, 4);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.drawString("Step on scale !", tft.width() / 2, 90, 4);
  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  tft.drawString("Weight", tft.width() / 2, 122, 4);
}

void updateWeightDisplay(float kg) {
  tft.fillRect(0, 150, tft.width(), 56, TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(kg > 0 ? TFT_GREEN : TFT_DARKGREY, TFT_BLACK);
  String txt = kg > 0 ? String(kg, 1) + " kg" : "--.-";
  tft.drawString(txt, tft.width() / 2, 152, 6);
}

// Ligne statut poids (petit, mis a jour seulement sur changement)
String dernierWeightStatus = "@@";
void resetWeightStatus() {
  dernierWeightStatus = "@@";
}
void updateWeightStatus(const String &msg, uint16_t color) {
  if (msg == dernierWeightStatus) return;
  dernierWeightStatus = msg;
  tft.fillRect(0, 210, tft.width(), 22, TFT_BLACK);
  tft.setTextDatum(TC_DATUM);
  tft.setTextColor(color, TFT_BLACK);
  tft.drawString(msg, tft.width() / 2, 212, 2);
}

// Recapitulatif classe et extensible :
// ordre fixe 0=Nom 1=Heart 2=SpO2 3=Temp 4=Weight 5=BP 6-7=Yeux (G/D).

// Recap adaptatif : occupe TOUT l'ecran (etendu + lisible).
// - Ecran haut (H>=300) : 8 lignes reparties sur toute la hauteur.
// - Ecran bas : 2 pages x 4 lignes, rotation auto toutes les 4 s.
#define RECAP_NROWS 8
#define RECAP_FLIP_MS 4000
bool recapPaged = false;
int recapPage = 0;
unsigned long recapFlipT0 = 0;
String recapVal[RECAP_NROWS];
uint16_t recapCol[RECAP_NROWS];

String recapLabel(int i) {
  switch (i) {
    case 0: return "";  // ligne 0 = nom seul (pas de label "Badge")
    case 1: return "Heart";
    case 2: return "SpO2";
    case 3: return "Temp";
    case 4: return "Weight";
    case 5: return "BP";
    case 6: return "Eye L";
    default: return "Eye R";
  }
}

// Ligne pastille : ● label discret + valeur en avant (alignee droite)
void recapLigneAt(int y, const String &label, const String &valeur, uint16_t couleur) {
  int w = tft.width();
  if (label.length() == 0) {
    // Ligne nom seul : valeur centree en avant, sans pastille
    tft.setTextDatum(TC_DATUM);
    tft.setTextColor(couleur, TFT_BLACK);
    tft.drawString(valeur, w / 2, y, 4);
    return;
  }
  tft.fillCircle(14, y + 13, 5, couleur);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(TFT_SILVER, TFT_BLACK);
  tft.drawString(label, 28, y, 4);
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(couleur, TFT_BLACK);
  tft.drawString(valeur, w - 16, y, 4);
  // Guide en pointilles entre label et valeur (reperage rapide)
  int x1 = 28 + tft.textWidth(label, 4) + 10;
  int x2 = w - 16 - tft.textWidth(valeur, 4) - 10;
  if (x2 > x1 + 6) {
    for (int x = x1; x <= x2; x += 7) tft.fillCircle(x, y + 14, 1, TFT_DARKGREY);
  }
}

void drawRecapPage() {
  int w = tft.width(), h = tft.height();
  tft.fillScreen(TFT_BLACK);
  tft.fillRect(0, 0, w, 40, TFT_BLUE);
  tft.setTextColor(TFT_WHITE, TFT_BLUE);
  tft.setTextDatum(MC_DATUM);
  tft.drawString("Summary", w / 2, 20, 4);
  int per = recapPaged ? 4 : RECAP_NROWS;
  int start = recapPaged ? recapPage * 4 : 0;
  // On reserve hauteur font + marges (+ indicateur si pagine) : rien ne depasse.
  int reserve = (recapPaged ? 22 : 8) + 8 + 26;
  int yTop = 56, yBottom = h - reserve;
  int step = (yBottom - yTop) / (per - 1);  // reparti sur toute la hauteur
  for (int k = 0; k < per; k++) {
    int i = start + k;
    recapLigneAt(yTop + k * step, recapLabel(i), recapVal[i], recapCol[i]);
  }
  if (recapPaged) {
    tft.setTextDatum(TR_DATUM);
    tft.setTextColor(TFT_DARKGREY, TFT_BLACK);
    tft.drawString(String(recapPage + 1) + "/2", w - 10, h - 18, 2);
  }
}

String eyeCourt(const char* classe, float conf) {
  String c = String(classe);
  if (c.length() > 10) c = c.substring(0, 10);
  return c + " " + String((int)(conf * 100 + 0.5)) + "%";
}

void showRecap(const String &uid, int bpm, int spo2, float temp, float poids) {
  // Ligne 0 : nom du patient si connu, sinon UID de la carte (centre, sans label)
  String identite;
  if (patientConnu) {
    identite = String(patientPrenom) + " " + String(patientNom);
    identite.trim();
    if (identite.length() > 20) identite = identite.substring(0, 20);
  } else {
    identite = uid;
  }
  recapVal[0] = identite; recapCol[0] = TFT_CYAN;

  recapVal[1] = bpm > 0 ? String(bpm) + " BPM" : "--";
  recapCol[1] = bpm > 0 ? ((bpm >= 60 && bpm <= 100) ? TFT_GREEN : TFT_YELLOW) : TFT_DARKGREY;
  recapVal[2] = spo2 > 0 ? String(spo2) + " %" : "--";
  recapCol[2] = spo2 > 0 ? (spo2 >= 95 ? TFT_GREEN : (spo2 >= 90 ? TFT_YELLOW : TFT_RED)) : TFT_DARKGREY;
  recapVal[3] = temp > 0 ? String(temp, 1) + " C" : "--";
  recapCol[3] = temp > 0 ? ((temp >= 36.0 && temp <= 37.5) ? TFT_GREEN : TFT_YELLOW) : TFT_DARKGREY;
  recapVal[4] = poids > 0 ? String(poids, 1) + " kg" : "--";
  recapCol[4] = poids > 0 ? TFT_GREEN : TFT_DARKGREY;
  recapVal[5] = tensionValide ? String(tensionSys) + "/" + String(tensionDia) + " mmHg" : "--";
  recapCol[5] = tensionValide ? (tensionHaute(tensionSys, tensionDia) ? TFT_RED : TFT_GREEN) : TFT_DARKGREY;
  uint16_t cEye = yeuxDisponibles ? (eyeAlerte ? TFT_RED : TFT_GREEN) : TFT_DARKGREY;
  recapVal[6] = yeuxDisponibles ? eyeCourt(eyeGauche, eyeGaucheConf) : "--";
  recapCol[6] = cEye;
  recapVal[7] = yeuxDisponibles ? eyeCourt(eyeDroit, eyeDroitConf) : "--";
  recapCol[7] = cEye;
  // (type carte : visible sur l'ecran badge + serie, pas de place ici)

  recapPaged = (tft.height() < 300);
  recapPage = 0;
  recapFlipT0 = millis();
  drawRecapPage();
}

// ============================================================
// Algo MERA : SpO2 PulseOx
// ============================================================

float filtrerDC(float nouvelleMesure, float valeurActuelle, float alpha) {
  return alpha * valeurActuelle + (1 - alpha) * nouvelleMesure;
}

float calculerAC(float mesure, float dc) {
  return mesure - dc;
}

void reinitialiserBufferSpO2() {
  for (int i = 0; i < SPO2_BUFFER_SIZE; i++) spo2Buffer[i] = 0;
  spo2BufferIndex = 0;
  spo2Echantillons = 0;
  irDC = 0;
  irAC = 0;
  redDC = 0;
  redAC = 0;
  spo2Counter = 0;
  compteurBeatsValides = 0;
  forcePouls = 0;
}

void calculerSpO2(long irValue, long redValue) {
  if (irValue < seuilDoigtDynamique) {
    spo2Inst = 0;
    return;
  }

  // Premier echantillon : on accroche le DC directement sur le signal.
  // (Sinon le filtre part de 0 -> transitoire de ~10 beats qui faussait
  //  le ratio et retardait l'affichage d'un SpO2 juste.)
  if (irDC == 0) {
    irDC = (float)irValue;
    redDC = (float)redValue;
    irAC = 0;
    redAC = 0;
    spo2Inst = 0;
    return;
  }

  irDC = filtrerDC((float)irValue, irDC, SPO2_DC_ALPHA);
  redDC = filtrerDC((float)redValue, redDC, SPO2_DC_ALPHA);
  irAC = calculerAC((float)irValue, irDC);
  redAC = calculerAC((float)redValue, redDC);

  // Force du pouls : EMA de l'amplitude AC -> rejette les faux beats
  // (doigt mal pose, mouvements) dans le comptage de stabilite.
  forcePouls = 0.2 * fabs(irAC) + 0.8 * forcePouls;

  if (irDC == 0 || redDC == 0 || irAC == 0) {
    spo2Inst = 0;
    return;
  }

  float ratioAC = (abs(redAC) / redDC) / (abs(irAC) / irDC);
  float spo2_value = SPO2_COEFF_A + SPO2_COEFF_B * (ratioAC * ratioAC);
  if (spo2_value < 70) spo2_value = 70;
  if (spo2_value > 100) spo2_value = 100;

  spo2Buffer[spo2BufferIndex] = spo2_value;
  spo2BufferIndex = (spo2BufferIndex + 1) % SPO2_BUFFER_SIZE;
  if (spo2Echantillons < SPO2_BUFFER_SIZE) spo2Echantillons++;

  // Moyenne sur les seuls echantillons reels (avant : buffer pre-rempli a 95,
  // qui biaisait le debut et imposait d'attendre 6 beats).
  int n = (spo2Echantillons < SPO2_BUFFER_SIZE) ? spo2Echantillons : SPO2_BUFFER_SIZE;
  float moyenne = 0;
  for (int i = 0; i < n; i++) moyenne += spo2Buffer[i];

  // SpO2 publie des SPO2_MIN_ECHANTILLONS mesures (~2-3 s), affichage live.
  // La valeur VALIDEE (spo2Stable) reste soumise au minimum de 5 s cote BPM.
  if (spo2Echantillons >= SPO2_MIN_ECHANTILLONS) {
    spo2Inst = (int)(moyenne / n + 0.5);
  } else {
    spo2Inst = 0;
  }

  if (spo2Counter++ % 10 == 0) {
    Serial.print("[SPO2] IR:");
    Serial.print(irValue);
    Serial.print(" RED:");
    Serial.print(redValue);
    Serial.print(" Ratio:");
    Serial.print(ratioAC, 3);
    Serial.print(" Raw:");
    Serial.print(spo2_value, 1);
    Serial.print(" Avg:");
    Serial.println(moyenne / n, 1);
  }
}

// ============================================================
// Algo MERA : Beat Finder Pro (BPM + Kalman)
// ============================================================

float filtreKalmanBPM(float bpmMesu) {
  // Accrochage immediat sur le premier beat : affichage live plus rapide
  if (kalmanState == 0) {
    kalmanState = bpmMesu;
    kalmanCovariance = 1.0;
    return kalmanState;
  }
  float prediction = kalmanState;
  float covariancePred = kalmanCovariance + KALMAN_PROCESS_NOISE;
  float kalmanGain = covariancePred / (covariancePred + KALMAN_MEASUREMENT_NOISE);
  kalmanState = prediction + kalmanGain * (bpmMesu - prediction);
  kalmanCovariance = (1.0 - kalmanGain) * covariancePred;
  return kalmanState;
}

bool estBeatValide(long timeSinceLast) {
  if (timeSinceLast < BEAT_PATTERN_MIN || timeSinceLast > BEAT_PATTERN_MAX) {
    beatPatternCount = 0;
    return false;
  }
  beatPatternCount++;
  return true;
}

float calculerToleranceAdaptative() {
  if (bpmVariance < 2.0) return 2.0;
  else if (bpmVariance < 4.0) return 3.0;
  else if (bpmVariance < 8.0) return 5.0;
  else if (bpmVariance < 15.0) return 8.0;
  else return 12.0;
}

void reinitialiserBPMAlgorithme() {
  for (int i = 0; i < BPM_BUFFER_SIZE; i++) bpmBuffer[i] = 0;
  bpmBufferIndex = 0;
  kalmanState = 0;
  kalmanCovariance = 1.0;
  lastBeatTime = 0;
  bpmVariance = 0;
  beatPatternCount = 0;
  adaptativeTolerance = 10.0;
  Serial.println("[BPM] Algorithm reset");
}

// ============================================================
// Algo MERA : Temperature compensee MLX90614
// ============================================================

float calculerFacteurK(float tempAmbiente) {
  if (tempAmbiente < 18.0) return 0.18;
  else if (tempAmbiente <= 25.0) return 0.18 - (tempAmbiente - 18.0) * (0.18 - 0.12) / 7.0;
  else return 0.06;
}

float compenserTemperatureCorps(float tObj, float tAmb) {
  // Securite piece : hors 10-40 C la mesure frontale n'est pas fiable
  if (isnan(tObj) || isnan(tAmb) || tAmb < 10.0 || tAmb > 40.0) return NAN;
  // La peau du front (~33-35 C) suit le gradient vers l'ambiante :
  // T_corps = T_obj + K(T_amb) * (T_obj - T_amb) + offset clinique.
  // (K fort en piece froide, faible en piece chaude ; offset absorbe
  // l'emissivite peau ~0.98 vs 1.0 par defaut du capteur.)
  float k = calculerFacteurK(tAmb);
  float tBody = tObj + k * (tObj - tAmb) + 0.8;
  // Garde-fou physiologique : on n'affiche jamais l'absurde
  if (tBody < 30.0 || tBody > 43.0) return NAN;
  Serial.print("[TEMP] Raw:");
  Serial.print(tObj);
  Serial.print(" Amb:");
  Serial.print(tAmb);
  Serial.print(" K:");
  Serial.print(k, 3);
  Serial.print(" Compensated:");
  Serial.println(tBody);
  return tBody;
}

bool verifierStabiliteTemperature(float temperatureActuelle) {
  historiqueTemperature[indexHistoriqueTemperature] = temperatureActuelle;
  indexHistoriqueTemperature = (indexHistoriqueTemperature + 1) % 5;

  float mn = historiqueTemperature[0], mx = historiqueTemperature[0];
  for (int i = 1; i < 5; i++) {
    if (historiqueTemperature[i] < mn) mn = historiqueTemperature[i];
    if (historiqueTemperature[i] > mx) mx = historiqueTemperature[i];
  }
  float variation = mx - mn;
  bool stable = (variation <= 0.15);

  if (stable) {
    if (!stabilisationTempEnCours) {
      stabilisationTempEnCours = true;
      debutStabilisationTemp = millis();
    }
    return (millis() - debutStabilisationTemp >= 1500);
  } else {
    stabilisationTempEnCours = false;
    debutStabilisationTemp = 0;
    return false;
  }
}

// ============================================================
// Transitions
// ============================================================

// ============================================================
// WiFi OLAX + Audio + API yeux (base : "avec poids.txt")
// ============================================================
bool initWiFi() {
  Serial.println("[WIFI] Connecting to: " + String(WIFI_SSID));
  WiFi.mode(WIFI_STA);
  IPAddress local_IP(192, 168, 150, 11);  // ESP32 fixe
  IPAddress gateway(192, 168, 150, 1);    // passerelle OLAX (internet)
  IPAddress subnet(255, 255, 255, 0);
  IPAddress primaryDNS(8, 8, 8, 8);
  IPAddress secondaryDNS(8, 8, 4, 4);
  if (!WiFi.config(local_IP, gateway, subnet, primaryDNS, secondaryDNS)) {
    Serial.println("[WIFI] Static IP config failed");
  }
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_TIMEOUT_MS) {
    delay(200);
    yield();
    Serial.print(".");
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    wifiConnected = true;
    Serial.println("[WIFI] Connected - IP: " + WiFi.localIP().toString() + " RSSI:" + String(WiFi.RSSI()));
    return true;
  }
  wifiConnected = false;
  Serial.println("[WIFI] Failed - offline mode");
  return false;
}

void checkWiFi() {
  if (millis() - dernierCheckWiFi < 30000) return;
  dernierCheckWiFi = millis();
  if (WiFi.status() == WL_CONNECTED) {
    wifiConnected = true;
  } else {
    wifiConnected = false;
    Serial.println("[WIFI] Lost - reconnecting...");
    WiFi.begin(WIFI_SSID, WIFI_PASS);  // async, non bloquant
  }
}

// Audio : POST http://<cible>:5000/play_audio {"audio_code":N}
bool envoyerSignalAudio(AudioCode code) {
  if (!wifiConnected) {
    Serial.println("[AUDIO] WiFi down - audio skipped");
    return false;
  }
  HTTPClient http;
  String url = String("http://") + AUDIO_TARGET + ":" + String(RPI_PORT) + "/play_audio";
  Serial.println("[AUDIO] Sending audio " + String((int)code));
  http.begin(url);
  http.setTimeout(2000);
  http.addHeader("Content-Type", "application/json");
  String jsonPayload = "{\"audio_code\":" + String((int)code) + "}";
  int httpCode = http.POST(jsonPayload);
  http.end();
  if (httpCode == 200) {
    Serial.println("[AUDIO] Played");
    return true;
  }
  Serial.println("[AUDIO] Failed (code: " + String(httpCode) + ")");
  return false;
}

// ============================================================
// Backend MERA (application) : heartbeat + lookup + mesures
// ============================================================
bool bleActif() {
  // Pas de HTTP backend pendant les scans BLE (radio partagee)
  return (state == TENSION || state == MEASURE_WEIGHT || balanceScanActive);
}

// Etats "repos" : aucun capteur actif, un POST bloquant (<= 3 s) est sans risque.
// Jamais de heartbeat pendant une prise (coeur/temp/yeux) : la boucle doit
// rester fluide pour l'echantillonnage capteur.
bool etatRepos() {
  return (state == WAIT_CARD || state == RECAP || state == AUDIO_DWELL || state == ANALYSE_DWELL);
}

bool sendHeartbeat() {
  if (!wifiConnected || !etatRepos()) return false;
  HTTPClient http;
  http.begin(API_MERA_HEARTBEAT);
  http.setTimeout(3000);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", String("Bearer ") + API_MERA_TOKEN);
  JsonDocument doc;
  doc["battery_pct"] = 87;  // TODO: vrai niveau batterie (ADC)
  doc["firmware"] = "5.4";
  doc["free_memory_kb"] = ESP.getFreeHeap() / 1024;
  String body;
  serializeJson(doc, body);
  int code = http.POST(body);
  http.end();
  if (code == 200) {
    Serial.println("[HEARTBEAT] OK");
    return true;
  }
  Serial.println("[HEARTBEAT] Failed (code: " + String(code) + ")");
  return false;
}

// Lookup patient apres badge (bloquant <= 8 s, une fois).
// Echec (offline / inconnu / cold start) -> mode invite, le cycle continue.
bool lookupPatient(const char* uid) {
  patientConnu = false;
  patientPrenom[0] = 0;
  patientNom[0] = 0;
  if (!wifiConnected) {
    Serial.println("[MERA] Lookup offline - guest mode");
    return false;
  }
  HTTPClient http;
  http.begin(API_MERA_LOOKUP);
  http.setTimeout(SERVER_TIMEOUT_MS);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", String("Bearer ") + API_MERA_TOKEN);
  JsonDocument doc;
  doc["card_id"] = uid;
  String body;
  serializeJson(doc, body);
  Serial.println("[MERA] Lookup: " + String(uid));
  int code = http.POST(body);
  String payload = http.getString();
  http.end();
  Serial.println("[MERA] Lookup HTTP: " + String(code));
  if (code != 200) return false;
  JsonDocument r;
  if (deserializeJson(r, payload)) return false;
  if (!(r["success"] == true)) {
    Serial.println("[MERA] Unknown card");
    return false;
  }
  String full = r["patient"]["full_name"].as<String>();
  int sp = full.indexOf(' ');
  if (sp > 0) {
    full.substring(0, sp).toCharArray(patientPrenom, sizeof(patientPrenom));
    full.substring(sp + 1).toCharArray(patientNom, sizeof(patientNom));
  } else {
    full.toCharArray(patientPrenom, sizeof(patientPrenom));
  }
  patientConnu = true;
  Serial.println("[MERA] Patient: " + String(patientPrenom) + " " + String(patientNom));
  return true;
}

// Envoi mesures (+ tension sys/dia). Champs > 0 uniquement.
bool posterMesures(const char* uid, int bpm, int spo2, float temp, float poids,
                   int sys, int dia,
                   const char* eyeG, float eyeGC, const char* eyeD, float eyeDC,
                   int alerte) {
  if (!wifiConnected) return false;
  HTTPClient http;
  http.begin(API_MERA_MEASUREMENTS);
  http.setTimeout(SERVER_TIMEOUT_MS);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", String("Bearer ") + API_MERA_TOKEN);
  JsonDocument doc;
  doc["card_id"] = uid;
  if (temp > 0) doc["temperature"] = temp;
  if (bpm > 0) doc["heart_rate"] = bpm;
  if (spo2 > 0) doc["spo2"] = spo2;
  if (poids > 0) doc["weight"] = poids;
  if (sys > 0) doc["sys"] = sys;
  if (dia > 0) doc["dia"] = dia;
  if (eyeG && strlen(eyeG) > 0) {
    JsonObject left = doc["eye_left"].to<JsonObject>();
    left["diagnosis"] = eyeG;
    left["confidence"] = eyeGC;
  }
  if (eyeD && strlen(eyeD) > 0) {
    JsonObject right = doc["eye_right"].to<JsonObject>();
    right["diagnosis"] = eyeD;
    right["confidence"] = eyeDC;
  }
  doc["alerte"] = alerte > 0;
  String body;
  serializeJson(doc, body);
  Serial.println("[MERA] POST measurements: " + body);
  int code = http.POST(body);
  String resp = http.getString();
  http.end();
  Serial.println("[MERA] Measurements HTTP: " + String(code));
  if (code == 201) {
    Serial.println("[MERA] Stored: " + resp);
    return true;
  }
  return false;
}

void ajouterQueue(const char* uid, int bpm, int spo2, float temp, float poids,
                  int sys, int dia,
                  const char* eyeG, float eyeGC, const char* eyeD, float eyeDC,
                  int alerte) {
  if (fileN >= MAX_QUEUE_SIZE) {  // FIFO : on jette la plus ancienne
    for (int i = 0; i < fileN - 1; i++) fileAttente[i] = fileAttente[i + 1];
    fileN--;
  }
  MesureEnAttente &m = fileAttente[fileN];
  strncpy(m.uid, uid, 23); m.uid[23] = 0;
  m.bpm = bpm; m.spo2 = spo2; m.temp = temp; m.poids = poids;
  m.sys = sys; m.dia = dia;
  strncpy(m.eyeG, eyeG ? eyeG : "", 29); m.eyeG[29] = 0;
  strncpy(m.eyeD, eyeD ? eyeD : "", 29); m.eyeD[29] = 0;
  m.eyeGC = eyeGC; m.eyeDC = eyeDC;
  m.alerte = alerte;
  m.tentatives = 0;
  fileN++;
  Serial.println("[QUEUE] Stored (" + String(fileN) + ")");
}

void traiterQueue() {
  if (!wifiConnected || fileN <= 0 || bleActif()) return;
  MesureEnAttente &m = fileAttente[0];
  bool ok = posterMesures(m.uid, m.bpm, m.spo2, m.temp, m.poids, m.sys, m.dia,
                          m.eyeG, m.eyeGC, m.eyeD, m.eyeDC, m.alerte);
  if (ok) {
    for (int i = 0; i < fileN - 1; i++) fileAttente[i] = fileAttente[i + 1];
    fileN--;
    Serial.println("[QUEUE] Sent, remaining: " + String(fileN));
  } else if (++m.tentatives >= MAX_RETRY_SEND) {
    for (int i = 0; i < fileN - 1; i++) fileAttente[i] = fileAttente[i + 1];
    fileN--;
    Serial.println("[QUEUE] Dropped after retries");
  }
}

// Yeux 1/2 : POST /api/capture {"patient_id":"<uid>"} -> session_id
// Contrat calque sur "avec poids.txt" (qui envoie un int serveur ;
// ici on envoie l'UID carte, adapter si l'API exige un int).
bool lancerCaptureYeux(const String &patientId) {
  if (!wifiConnected) {
    Serial.println("[RASPBERRY] WiFi down");
    return false;
  }
  HTTPClient http;
  String url = String("http://") + RASPBERRY_IP + ":" + String(RPI_PORT) + "/api/capture";
  http.begin(url);
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(5000);
  JsonDocument doc;
  doc["patient_id"] = patientId;
  String jsonData;
  serializeJson(doc, jsonData);
  Serial.println("[RASPBERRY] POST /api/capture : " + jsonData);
  int code = http.POST(jsonData);
  Serial.println("[RASPBERRY] HTTP: " + String(code));
  bool ok = false;
  if (code == 202 || code == 200) {
    String response = http.getString();
    response.trim();
    Serial.println("[RASPBERRY] Body: " + response);
    JsonDocument r;
    DeserializationError err = deserializeJson(r, response);
    if (err) {
      Serial.println("[RASPBERRY] JSON error: " + String(err.c_str()));
    } else {
      // session_id en string OU en nombre (tolerant)
      String sessionId = "";
      if (r["session_id"].is<String>()) sessionId = r["session_id"].as<String>();
      else if (r["session_id"].is<int>()) sessionId = String(r["session_id"].as<int>());
      else if (r["session_id"].is<long>()) sessionId = String(r["session_id"].as<long>());
      sessionId.trim();
      String status = r["status"].as<String>();
      Serial.println("[RASPBERRY] status=" + status + " session=" + sessionId);
      if (sessionId.length() > 0) {
        sessionId.toCharArray(eyeSession, sizeof(eyeSession));
        Serial.println("[RASPBERRY] Capture started - session: " + String(eyeSession));
        ok = true;
      } else {
        Serial.println("[RASPBERRY] Unexpected response (no session_id)");
      }
    }
  } else {
    Serial.println("[RASPBERRY] HTTP error: " + String(code));
  }
  http.end();
  return ok;
}

// Yeux 2/2 : GET /api/results/<session> -> 1 fini, 0 en cours, -1 erreur
int pollResultatsYeux() {
  if (!wifiConnected) {
    Serial.println("[RASPBERRY] WiFi down - keep waiting...");
    return 0;  // patient : checkWiFi reconnecte en fond, timeout global borne l'attente
  }
  HTTPClient http;
  String url = String("http://") + RASPBERRY_IP + ":" + String(RPI_PORT) + "/api/results/" + String(eyeSession);
  http.begin(url);
  http.setTimeout(5000);
  int code = http.GET();
  Serial.println("[RASPBERRY] GET poll -> HTTP: " + String(code));
  int res = 0;
  if (code == 200) {
    String response = http.getString();
    response.trim();
    Serial.println("[RASPBERRY] Results body: " + response);
    JsonDocument r;
    DeserializationError err = deserializeJson(r, response);
    if (err) {
      // Reponse illisible isolee : transitoire, on continue d'attendre.
      Serial.println("[RASPBERRY] JSON error (retry): " + String(err.c_str()));
      res = 0;
    } else {
      String status = r["status"].as<String>();
      if (r["capture_done"].as<bool>() == true && !eyeCaptureBipe) {
        eyeCaptureBipe = true;  // un seul bip (pas a chaque poll)
        Serial.println("[RASPBERRY] Capture done - user can move");
        beepOK_NB();
      }
      if (status == "completed") {
        // cles oeil_1/oeil_2 (ref) avec repli oeil_gauche/oeil_droit
        JsonVariant o1 = !r["oeil_1"].isNull() ? r["oeil_1"] : r["oeil_gauche"];
        JsonVariant o2 = !r["oeil_2"].isNull() ? r["oeil_2"] : r["oeil_droit"];
        if (!o1.isNull()) {
          o1["classe"].as<String>().toCharArray(eyeGauche, sizeof(eyeGauche));
          eyeGaucheConf = parseConfiance(o1["confiance"]);
        }
        if (!o2.isNull()) {
          o2["classe"].as<String>().toCharArray(eyeDroit, sizeof(eyeDroit));
          eyeDroitConf = parseConfiance(o2["confiance"]);
        }
        eyeAlerte = parseAlerte(r["alerte"]);
        yeuxDisponibles = true;
        Serial.println("[RASPBERRY] Results received !");
        Serial.println("[RASPBERRY] Left: " + String(eyeGauche) + " (" + String(eyeGaucheConf, 2) + ")");
        Serial.println("[RASPBERRY] Right: " + String(eyeDroit) + " (" + String(eyeDroitConf, 2) + ") Alert:" + String(eyeAlerte));
        res = 1;
      } else if (status == "error") {
        Serial.println("[RASPBERRY] Analysis error (server)");
        res = -1;
      } else {
        // processing OU statut inconnu OU reponse partielle : ON ATTEND.
        // Seul le timeout global (40 s) ou 404 arrete l'attente.
        Serial.println("[RASPBERRY] Waiting... (" + status + ")");
        res = 0;
      }
    }
  } else if (code == 404) {
    Serial.println("[RASPBERRY] Session not found");
    res = -1;
  } else {
    // Code HTTP inattendu / echec connexion : transitoire, on reessaie.
    // (Le serveur Flask peut etre occupe par l'inference.)
    Serial.println("[RASPBERRY] Poll retry later (code: " + String(code) + ")");
    res = 0;
  }
  http.end();
  return res;
}

// Confiance toleree : "94.83%" | "94.83" | 94.83 | 0.9483 -> 0-1
float parseConfiance(JsonVariant v) {
  float cf = 0;
  if (v.is<const char*>() || v.is<String>()) {
    String c = v.as<String>();
    c.replace("%", "");
    c.trim();
    cf = c.toFloat();
  } else if (v.is<float>() || v.is<int>() || v.is<long>()) {
    cf = v.as<float>();
  }
  if (cf > 1.0) cf /= 100.0;  // 94.83 -> 0.9483
  if (cf < 0) cf = 0;
  if (cf > 1) cf = 1;
  return cf;
}

// Alerte toleree : true | 1 | "OUI"/"yes"/"true"/"1" -> 1, sinon 0 ("NON", false, 0...)
int parseAlerte(JsonVariant v) {
  if (v.is<bool>()) return v.as<bool>() ? 1 : 0;
  if (v.is<int>() || v.is<long>() || v.is<float>()) return v.as<int>() ? 1 : 0;
  if (v.is<const char*>() || v.is<String>()) {
    String s = v.as<String>();
    s.toLowerCase();
    s.trim();
    if (s == "oui" || s == "yes" || s == "true" || s == "1" || s == "alerte" || s == "alert") return 1;
    return 0;
  }
  return 0;
}

void startEyeAnnonce() {
  eyeGauche[0] = 0;
  eyeDroit[0] = 0;
  eyeGaucheConf = 0;
  eyeDroitConf = 0;
  eyeAlerte = 0;
  yeuxDisponibles = false;
  eyeCaptureBipe = false;
  eyeSession[0] = 0;
  resetEyeStatus();
  showEye();
  updateEyeBig("...", TFT_YELLOW);
  updateEyeStatus("Get ready...", TFT_YELLOW);
  if (!wifiConnected) {
    startEyeMesure();
    return;
  }  // pas d'audio -> direct
  demarrerDwell(EYE, AUDIO_YEUX, DUREE_YEUX_MS);
  Serial.println("[STATE] -> EYE (annonce)...");
}

void startEyeMesure() {
  eyeStep = 0;
  eyeT0 = millis();
  eyeLastPoll = 0;
  eyeLastSec = 999;
  stateStart = millis();
  state = EYE;
  Serial.println("[STATE] -> EYE: look at camera...");
  if (!wifiConnected) {
    eyeStep = 3;
    eyeFailT0 = millis();
    updateEyeBig("--", TFT_RED);
    updateEyeStatus("Eye offline", TFT_RED);
    Serial.println("[EYE] WiFi down - eyes skipped");
  }
}

void handleEye() {
  unsigned long now = millis();
  if (eyeStep == 0) {  // countdown
    int secLeft = EYE_COUNTDOWN_S - (int)((now - eyeT0) / 1000);
    if (secLeft <= 0) {
      eyeStep = 1;
    } else if ((unsigned long)secLeft != eyeLastSec) {
      eyeLastSec = secLeft;
      updateEyeBig(String(secLeft), TFT_CYAN);
    }
  } else if (eyeStep == 1) {  // envoi unique (bloque <= 5 s, une fois)
    updateEyeStatus("Capturing...", TFT_YELLOW);
    if (lancerCaptureYeux(cardUID)) {
      eyeStep = 2;
      eyeT0 = now;
      eyeLastPoll = 0;
      eyeLastSec = 999;
      updateEyeBig("...", TFT_CYAN);
      updateEyeStatus("Analyzing...", TFT_CYAN);
      beepOK_NB();
    } else {
      eyeStep = 3;
      eyeFailT0 = now;
      updateEyeBig("--", TFT_RED);
      updateEyeStatus("Capture failed", TFT_RED);
      beepError_NB();
    }
  } else if (eyeStep == 2) {  // polling non bloquant
    int elapsed = (int)((now - eyeT0) / 1000);
    if (elapsed != (int)eyeLastSec) {
      eyeLastSec = elapsed;
      updateEyeStatus("Analyzing... " + String(elapsed) + "s", TFT_CYAN);
    }
    if (now - eyeLastPoll >= EYE_POLL_MS) {
      eyeLastPoll = now;
      int r = pollResultatsYeux();
      if (r == 1) {
        updateEyeBig("OK", TFT_GREEN);
        updateEyeStatus(eyeAlerte ? "Check eyes !" : "Done",
                        eyeAlerte ? TFT_RED : TFT_GREEN);
        beepMesureComplete_NB();
        // Pas de 008 ici : la Raspberry joue deja 008.mp3 elle-meme
        // a la fin de la capture (sinon "Analyse complete" x2).
        startWeightAnnonce();
        return;
      } else if (r == -1) {
        eyeStep = 3;
        eyeFailT0 = now;
        updateEyeBig("--", TFT_RED);
        updateEyeStatus("Analysis error", TFT_RED);
        beepError_NB();
      }
    }
    if (now - eyeT0 >= EYE_TIMEOUT_MS) {
      eyeStep = 3;
      eyeFailT0 = now;
      updateEyeBig("--", TFT_RED);
      updateEyeStatus("Timeout", TFT_RED);
      beepWarning_NB();
    }
  } else {  // step 3 : echec, courte pause puis annonce poids (pas de 008)
    if (now - eyeFailT0 >= EYE_FAIL_DWELL_MS) startWeightAnnonce();
  }
}

void startHRAnnonce() {
  reinitialiserBPMAlgorithme();
  reinitialiserBufferSpO2();
  Wire.setClock(400000);  // MERA : 400 kHz pour MAX30102
  showMeasureHR();
  demarrerDwell(MEASURE_HR, AUDIO_RYTHME, DUREE_RYTHME_MS);
  Serial.println("[STATE] -> HEART_RATE (annonce)...");
}

void startHRMeasure() {
  bpmInst = 0;
  spo2Inst = 0;
  bpmStable = 0;
  spo2Stable = 0;
  compteurMesuresStables = 0;
  dernierBPMValide = 0;
  doigtPresent = false;
  dernierLogIR = 0;
  dernierRefreshHR = 0;
  signalQualiteFiltree = 0;
  // Calibration ambiante IR : 1 s de baseline pour un seuil de doigt adaptatif
  calibrationIR = true;
  debutCalibrationIR = millis();
  sommeCalibIR = 0;
  nbCalibIR = 0;
  irAmbiantBase = 0;
  seuilDoigtDynamique = SEUIL_IR_DOIGT;
  compteurBeatsValides = 0;
  forcePouls = 0;
  stateStart = millis();
  debutMesureStable = millis();
  lastBeatTime = millis();
  state = MEASURE_HR;
  Serial.println("[STATE] -> HEART_RATE: Place finger on MAX30102...");
}

void startTempAnnonce() {
  Wire.setClock(100000);  // MERA : 100 kHz pour MLX90614
  showMeasureTemp();
  updateTempDisplay(0);
  updateTempStatus(0, "Approach...", TFT_ORANGE);
  demarrerDwell(MEASURE_TEMP, AUDIO_TEMPERATURE, DUREE_TEMPERATURE_MS);
  Serial.println("[STATE] -> TEMPERATURE (annonce)...");
}

void startTempMeasure() {
  tempFiltree = 0;
  tempStable = 0;
  for (int i = 0; i < 5; i++) historiqueTemperature[i] = 0;
  indexHistoriqueTemperature = 0;
  stabilisationTempEnCours = false;
  debutStabilisationTemp = 0;
  derniereLectureTemp = 0;
  stateStart = millis();
  state = MEASURE_TEMP;
  Serial.println("[STATE] -> TEMPERATURE: Forehead near MLX90614 (min 33 C)...");
}

void startWeightAnnonce() {
  showMeasureWeight();
  updateWeightDisplay(0);
  resetWeightStatus();
  demarrerDwell(MEASURE_WEIGHT, AUDIO_POIDS, DUREE_POIDS_MS);
  Serial.println("[STATE] -> BLE WEIGHT (annonce)...");
}

void startWeightMeasure() {
  reinitialiserPoidsBLE();
  resetWeightStatus();
  demarrerScanBalance();  // scan continu non bloquant (code de reference)
  updateWeightStatus(balanceScanActive ? "Searching scale..." : "Scale unavailable", balanceScanActive ? TFT_YELLOW : TFT_RED);
  stateStart = millis();
  debutMesurePoids = millis();
  state = MEASURE_WEIGHT;
  Serial.println("[STATE] -> BLE WEIGHT: Step on the scale...");
  qbeep(NOTE_E5, 120);
}

void showRecapNow() {
  beepMesureComplete_NB();
  envoyerSignalAudio(AUDIO_FIN);  // 009 Conclusion
  showRecap(cardUID, bpmStable, spo2Stable, tempStable, poidsStable);
  Serial.printf("[RECAP] BPM:%d SpO2:%d Temp:%.1f Weight:%.1f BP:%d/%d L:%s %.0f%% R:%s %.0f%% Alert:%d\n",
                bpmStable, spo2Stable, tempStable, poidsStable,
                tensionSys, tensionDia,
                eyeGauche, eyeGaucheConf * 100, eyeDroit, eyeDroitConf * 100, eyeAlerte);
  // Envoi backend (scan BLE deja arrete) ou file offline
  int sys = tensionValide ? tensionSys : 0;
  int dia = tensionValide ? tensionDia : 0;
  const char* eG = yeuxDisponibles ? eyeGauche : "";
  const char* eD = yeuxDisponibles ? eyeDroit : "";
  if (!posterMesures(cardUID.c_str(), bpmStable, spo2Stable, tempStable, poidsStable,
                     sys, dia, eG, eyeGaucheConf, eD, eyeDroitConf, eyeAlerte)) {
    ajouterQueue(cardUID.c_str(), bpmStable, spo2Stable, tempStable, poidsStable,
                 sys, dia, eG, eyeGaucheConf, eD, eyeDroitConf, eyeAlerte);
  }
  stateStart = millis();
  state = RECAP;
}

void handleAudioDwell() {
  if (millis() < dwellFin) return;
  switch (dwellCible) {
    case TENSION: startTensionMesure(); break;
    case EYE: startEyeMesure(); break;
    case MEASURE_HR: startHRMeasure(); break;
    case MEASURE_TEMP: startTempMeasure(); break;
    case MEASURE_WEIGHT: startWeightMeasure(); break;
    default: break;
  }
}

void handleAnalyseDwell() {
  if (millis() < dwellFin) return;
  if (apresAnalyse == APRES_ANALYSE_TEMP) startTempAnnonce();
  else if (apresAnalyse == APRES_ANALYSE_POIDS) startWeightAnnonce();
  else if (apresAnalyse == APRES_ANALYSE_RYTHME) startHRAnnonce();
  else if (apresAnalyse == APRES_ANALYSE_YEUX) startEyeAnnonce();
  else showRecapNow();
}

// Categorie ESC/ESH indicative (SYS ou DIA la plus haute)
const char *categorieTA(int sys, int dia) {
  if (sys >= 180 || dia >= 110) return "Stage 3";
  if (sys >= 160 || dia >= 100) return "Stage 2";
  if (sys >= 140 || dia >= 90) return "Stage 1";
  if (sys >= 130 || dia >= 85) return "High normal";
  if (sys >= 120 || dia >= 80) return "Normal";
  return "Optimal";
}
bool tensionHaute(int sys, int dia) {
  return (sys >= 140 || dia >= 90);
}

void startTensionAnnonce() {
  tensionSys = 0;
  tensionDia = 0;
  tensionBpm = 0;
  tensionValide = false;
  tensionIhb = false;
  tensionMov = false;
  tensionCuffFlag = false;
  tensionStep = 0;
  tensionT0 = millis();
  tensionLastSec = 999;
  cuffAdvSeen = false;
  resetTensionStatus();
  showTension();
  updateTensionStatus("Get ready...", TFT_YELLOW);
  demarrerDwell(TENSION, AUDIO_TENSION, DUREE_TENSION_MS + 1000);  // mesure 1 s après l'audio
  Serial.println("[STATE] -> TENSION (annonce)...");
}

void startTensionMesure() {
  tensionStep = 0;
  tensionT0 = millis();
  tensionLastSec = 999;
  cuffAdvSeen = false;
  demarrerScanBLE();
  updateTensionStatus("Waiting for cuff...", TFT_YELLOW);
  stateStart = millis();
  state = TENSION;
  Serial.println("[STATE] -> TENSION: put cuff on, press START...");
  qbeep(NOTE_E5, 120);
}

// Lit LA derniere mesure du brassard (bloquant ~5-15 s, one-shot annonce).
// true = nouvelle mesure lue -> tensionSys/Dia/Bpm remplis.
bool lireTensionDerniere() {
  omron::SecureSession crypto(MY_LTK);
  if (!cuffLink.connect(pClientOmron, addrCuff, 4000)) {
    Serial.println("[TENSION] connect failed");
    return false;
  }
  if (!cuffLink.establishSecureSession(crypto, false) || !cuffLink.openMemorySession()) {
    Serial.println("[TENSION] secure session failed");
    cuffLink.disconnect();
    return false;
  }
  uint8_t index[0x18];
  if (cuffLink.readBlock(0x0010, sizeof(index), index) != omron::ReadResult::Ok) {
    Serial.println("[TENSION] index unreadable");
    cuffLink.disconnect();
    return false;
  }
  bool got = false;
  const int u = 0;  // utilisateur 1 uniquement
  uint16_t cur = index[CURSOR_OFF[u]] | (index[CURSOR_OFF[u] + 1] << 8);
  if (cur != 0x8000) {
    int newest = ((cur & 0xFF) - 1 + 60) % 60;
    uint8_t raw[16];
    if (cuffLink.readBlock(USER_BASE[u] + newest * 16, 16, raw) == omron::ReadResult::Ok) {
      omron::Record rec;
      if (omron::parseRecord(raw, u + 1, rec) != omron::ParseResult::Empty) {
        if (lastSeqT[u] < 0 || rec.seq > (uint16_t)lastSeqT[u]) {
          tensionSys = rec.sys;
          tensionDia = rec.dia;
          tensionBpm = rec.bpm;
          tensionIhb = rec.ihb;
          tensionMov = rec.mov;
          tensionCuffFlag = rec.cuff;
          tensionValide = true;
          lastSeqT[u] = rec.seq;
          prefsOmron.putInt("seq1", lastSeqT[u]);
          got = true;
          Serial.println(omron::recordToJson(rec));
          Serial.println("+--------------------------------+");
          Serial.printf("|  TENSION  %02u/%02u %02u:%02u          |\n",
                        rec.day, rec.month, rec.hour, rec.minute);
          Serial.printf("|  %3u / %-3u mmHg   %3u bpm      |\n", rec.sys, rec.dia, rec.bpm);
          Serial.printf("|  -> %-26s|\n", categorieTA(tensionSys, tensionDia));
          if (tensionIhb) Serial.println("|  ! Pouls irregulier              |");
          if (tensionMov) Serial.println("|  ! Mouvement                      |");
          if (tensionCuffFlag) Serial.println("|  ! Brassard mal ajuste            |");
          Serial.println("+--------------------------------+");
        } else {
          // Rien de neuf : silence, on attend la prochaine annonce.
        }
      }
    }
  } else {
    // Utilisateur vide : silence, on attend la prochaine annonce.
  }
  cuffLink.closeMemorySession();
  cuffLink.disconnect();
  return got;
}

void handleTension() {
  unsigned long now = millis();
  if (tensionStep == 0) {
    int elapsed = (int)((now - tensionT0) / 1000);
    if (elapsed != (int)tensionLastSec) {
      tensionLastSec = elapsed;
      updateTensionStatus("Waiting... " + String(elapsed) + "s", TFT_YELLOW);
    }
    if (cuffAdvSeen && now - cuffAdvLast < 3000) {
      tensionStep = 1;
      arreterScanBLE();
      updateTensionStatus("Reading...", TFT_CYAN);
      tft.fillRect(0, 120, tft.width(), 85, TFT_BLACK);
      tft.setTextDatum(TC_DATUM);
      tft.setTextColor(TFT_CYAN, TFT_BLACK);
      tft.drawString("...", tft.width() / 2, 140, 6);
      // Lecture avec essais (la radio du brassard est breve : la 1re rate souvent).
      bool ok = false;
      for (int a = 1; a <= TENSION_RETRY && !ok; a++) {
        if (a > 1) {
          Serial.println("[TENSION] Retry " + String(a) + "/" + String(TENSION_RETRY) + "...");
          resetClientOmron();
          delay(1000);
        }
        ok = lireTensionDerniere();
      }
      if (ok) {
        showTensionResult();
        updateTensionStatus(tensionHaute(tensionSys, tensionDia) ? categorieTA(tensionSys, tensionDia) : "Done",
                            tensionHaute(tensionSys, tensionDia) ? TFT_RED : TFT_GREEN);
        if (tensionIhb) Serial.println("[TENSION] Irregular pulse flag");
        beepOK_NB();
        finirPrise(APRES_ANALYSE_RYTHME);  // 008 Analyse puis annonce rythme
        return;
      }
      // Pub sans nouvelle mesure : on reprend le scan, on attend la suite
      updateTensionStatus("No new data - waiting...", TFT_ORANGE);
      cuffAdvSeen = false;
      tensionStep = 0;
      demarrerScanBLE();
    }
    if (now - tensionT0 >= TENSION_TIMEOUT_MS) {
      updateTensionStatus("Timeout", TFT_RED);
      beepWarning_NB();
      startHRAnnonce();  // pas de 008 : rien mesure
      return;
    }
  }
}

// ============================================================
// Handlers
// ============================================================

void handleWaitCard() {
  if (!rfid.PICC_IsNewCardPresent()) return;
  if (!rfid.PICC_ReadCardSerial()) return;

  // UID SANS deux-points : format attendu par l'application MERA
  // (cartes enregistrees "B3015328", pas "B3:01:53:28" -> lookup OK)
  String uid = "";
  for (byte i = 0; i < rfid.uid.size; i++) {
    if (rfid.uid.uidByte[i] < 0x10) uid += "0";
    uid += String(rfid.uid.uidByte[i], HEX);
  }
  uid.toUpperCase();

  cardUID = uid;
  cardType = rfid.PICC_GetTypeName(rfid.PICC_GetType(rfid.uid.sak));
  Serial.println("UID: " + cardUID + " | Type: " + cardType);

  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();

  // Reset fiche patient AVANT affichage (pas le nom du precedent)
  patientConnu = false;
  patientPrenom[0] = 0;
  patientNom[0] = 0;

  showCard(cardUID, cardType, true);   // UID affiche + "Searching patient..."
  beepBadgeDetected();                 // bloquant ~190 ms : bip immediat, meme si le lookup rame
  lookupPatient(cardUID.c_str());      // bloquant <= 8 s, une seule fois
  showCard(cardUID, cardType, false);  // nom + ID si reconnu, sinon UID
  stateStart = millis();
  state = AUTH_OK;
}

void handleAuthOk() {
  if (millis() - stateStart >= AUTH_DISPLAY_TIME) startTensionAnnonce();
}

void handleMeasureHR() {
  long irValue = particleSensor.getIR();
  long redValue = particleSensor.getRed();

  if (millis() - dernierLogIR > 1000) {
    Serial.println("[HR] IR: " + String(irValue) + ", RED: " + String(redValue));
    dernierLogIR = millis();
  }

  // Calibration ambiante IR (1 s) : seuil de doigt adaptatif selon la piece,
  // miroir de la compensation ambiante en temperature.
  if (calibrationIR) {
    if (irValue > SEUIL_IR_DOIGT + 5000) {
      // Doigt deja pose : on garde le seuil par defaut
      calibrationIR = false;
      Serial.println("[HR] Calibration skipped (finger present), threshold=15000");
    } else {
      sommeCalibIR += irValue;
      nbCalibIR++;
      if (millis() - debutCalibrationIR >= 1000) {
        irAmbiantBase = nbCalibIR > 0 ? (long)(sommeCalibIR / nbCalibIR) : 0;
        seuilDoigtDynamique = (int)max((long)SEUIL_IR_DOIGT, irAmbiantBase + 10000);
        calibrationIR = false;
        Serial.printf("[HR] Ambient calibration: base=%ld -> threshold=%d\n",
                      irAmbiantBase, seuilDoigtDynamique);
      }
    }
  }

  if (irValue > seuilDoigtDynamique) {
    if (!doigtPresent) {
      doigtPresent = true;
      lastBeatTime = millis();
      debutMesureStable = millis();
      reinitialiserBPMAlgorithme();
      reinitialiserBufferSpO2();
      Serial.println("[BPM] Finger detected - starting analysis");
    }

    if (checkForBeat(irValue)) {
      long dt = millis() - lastBeatTime;
      lastBeatTime = millis();
      int rawBPM = (dt > 0) ? (60000 / dt) : 0;

      if (estBeatValide(dt)) {
        compteurBeatsValides++;
        float filt = filtreKalmanBPM((float)rawBPM);
        bpmBuffer[bpmBufferIndex] = filt;
        bpmBufferIndex = (bpmBufferIndex + 1) % BPM_BUFFER_SIZE;

        float sum = 0, sumSq = 0;
        int n = 0;
        for (int i = 0; i < BPM_BUFFER_SIZE; i++) {
          if (bpmBuffer[i] > 0) {
            sum += bpmBuffer[i];
            sumSq += bpmBuffer[i] * bpmBuffer[i];
            n++;
          }
        }
        if (n > 0) {
          float mean = sum / n;
          bpmVariance = (sumSq / n) - (mean * mean);
          bpmInst = (int)mean;
          adaptativeTolerance = calculerToleranceAdaptative();
        }

        calculerSpO2(irValue, redValue);

        if (dernierBPMValide == 0) {
          dernierBPMValide = bpmInst;
          compteurMesuresStables = 1;
        } else {
          // Garde-fou pouls : sans amplitude pulsatile suffisante (mouvement,
          // doigt mal pose), le beat ne compte pas pour la stabilite.
          bool poulsFort = (forcePouls >= FORCE_POULS_MIN);
          if (abs(bpmInst - dernierBPMValide) <= adaptativeTolerance && bpmVariance <= 25.0 && poulsFort) {
            compteurMesuresStables++;
            Serial.println("[BPM] Stable #" + String(compteurMesuresStables));
          } else {
            if (!poulsFort) Serial.println("[BPM] Weak pulse - stability on hold");
            compteurMesuresStables = max(0, compteurMesuresStables - 1);
          }
          dernierBPMValide = bpmInst;
        }

        Serial.println("[BPM] Raw:" + String(rawBPM) + " Filt:" + String((int)filt) + " Avg:" + String(bpmInst) + " Tol:" + String((int)adaptativeTolerance) + " Var:" + String((int)bpmVariance));

        unsigned long tMes = millis() - debutMesureStable;
        // Prise rapide : validation des ~3 s, BPM toujours couple au SpO2 publie.
        // (spo2Inst vaut 0 tant que < 2 mesures, 70-100 une fois calcule.)
        bool spo2Pret = (compteurBeatsValides >= SPO2_MIN_BEATS_VALIDES) && (spo2Inst >= 70);
        bool fastValid = (tMes >= 3000 && beatPatternCount >= 4 && bpmVariance < 25.0) && (compteurMesuresStables >= 3) && spo2Pret;
        bool stdValid = (tMes >= TEMPS_MIN_MESURE_BPM && compteurMesuresStables >= NOMBRE_MESURES_STABLES_REQUIS && bpmVariance < 9.0 && spo2Pret);

        if (fastValid || stdValid) {
          bpmStable = bpmInst;
          spo2Stable = spo2Inst;
          Serial.println("[BPM] STABLE -> BPM:" + String(bpmStable) + " SpO2:" + String(spo2Stable));
          updateHRSpO2Display(bpmStable, spo2Stable, irValue);
          beepOK_NB();
          finirPrise(APRES_ANALYSE_TEMP);  // 008 Analyse puis annonce temperature
          return;
        }
      } else {
        Serial.println("[BPM] Beat rejected, dt=" + String(dt) + "ms");
      }
    }

    if (millis() - dernierRefreshHR > 500) {
      updateHRSpO2Display(bpmInst, spo2Inst, irValue);
      dernierRefreshHR = millis();
    }
  } else {
    if (doigtPresent) {
      doigtPresent = false;
      bpmInst = 0;
      spo2Inst = 0;
      signalQualiteFiltree = 0;
      compteurMesuresStables = 0;
      beatPatternCount = 0;
      updateHRSpO2Display(0, 0, irValue);
      Serial.println("[BPM] Finger removed");
    } else if (millis() - dernierRefreshHR > 1000) {
      updateHRSpO2Display(0, 0, irValue);
      dernierRefreshHR = millis();
    }
  }

  // Timeout securite : on ne prend que du solide (beats + plage + variance),
  // sinon "no reading" plutot qu'une valeur douteuse.
  if (millis() - stateStart >= HR_TIMEOUT) {
    bool bpmOk = (compteurBeatsValides >= 4) && (bpmInst >= 40) && (bpmInst <= 200) && (bpmVariance < 50.0);
    bpmStable = bpmOk ? bpmInst : 0;
    spo2Stable = (spo2Inst >= 70 && spo2Inst <= 100 && compteurBeatsValides >= SPO2_MIN_BEATS_VALIDES)
                   ? spo2Inst
                   : 0;
    Serial.println("[BPM] TIMEOUT -> BPM:" + String(bpmStable) + " SpO2:" + String(spo2Stable));
    beepWarning_NB();
    finirPrise(APRES_ANALYSE_TEMP);
  }
}

void handleMeasureTemp() {
  if (millis() - derniereLectureTemp >= INTERVALLE_LECTURE_TEMP) {
    derniereLectureTemp = millis();
    float tObj = mlx.readObjectTempC();
    float tAmb = mlx.readAmbientTempC();

    if (!isnan(tObj) && !isnan(tAmb)) {
      temperatureAmbiante = tAmb;
      float tComp = compenserTemperatureCorps(tObj, tAmb);

      if (!isnan(tComp)) {
        // Filtre doux : affichage live des les premieres lectures (< 33 inclus)
        const float alpha = 0.35;
        if (tempFiltree == 0) tempFiltree = tComp;
        else tempFiltree = alpha * tComp + (1 - alpha) * tempFiltree;

        // Affichage live en continu (anti-scintillement : maj si >= 0.05 C)
        static float dernierTempAffiche = -99;
        if (fabs(tempFiltree - dernierTempAffiche) >= 0.05) {
          dernierTempAffiche = tempFiltree;
          updateTempDisplay(tempFiltree);
        }

        // Stabilite suivie en continu, mais VALIDATION seulement a partir de 33 C
        bool stable = verifierStabiliteTemperature(tempFiltree);
        if (tempFiltree >= SEUIL_TEMP_PRESENCE && stable) {
          tempStable = tempFiltree;
          Serial.println("[TEMP] STABLE -> " + String(tempStable, 1) + " C");
          updateTempDisplay(tempStable);
          updateTempStatus(tAmb, "Valid", TFT_GREEN);
          beepOK_NB();
          finirPrise(APRES_ANALYSE_YEUX);  // 008 Analyse puis annonce yeux
          return;
        }

        if (tempFiltree < SEUIL_TEMP_PRESENCE) {
          updateTempStatus(tAmb, "Approach...", TFT_ORANGE);
        } else {
          updateTempStatus(tAmb, "Hold on...", TFT_YELLOW);
        }
      } else {
        updateTempStatus(tAmb, "Out of range", TFT_RED);
      }
    } else {
      updateTempStatus(temperatureAmbiante, "Sensor...", TFT_DARKGREY);
    }
  }

  if (millis() - stateStart >= TEMP_TIMEOUT) {
    tempStable = (tempFiltree >= SEUIL_TEMP_PRESENCE) ? tempFiltree : 0;
    Serial.println("[TEMP] TIMEOUT -> " + String(tempStable, 1) + " C");
    beepWarning_NB();
    finirPrise(APRES_ANALYSE_YEUX);
  }
}

void handleMeasureWeight() {
  // Scan BLE inactif -> on saute vers le recap (comme loopPoids du code de reference)
  if (!balanceScanActive) {
    poidsStable = 0;
    beepWarning_NB();
    finirPrise(APRES_ANALYSE_RECAP);
    return;
  }

  // Nouveau poids recu par BLE (callback, non bloquant -> fluide) ?
  if (bleWeightNew) {
    bleWeightNew = false;
    float poids = bleWeightValue;

    if (!utilisateurDetecte) {
      utilisateurDetecte = true;
      Serial.println("[WEIGHT] Scale active: " + String(poids, 2) + " kg");
    }

    // Affichage temps reel (maj si variation >= 0.1 kg, comme Python)
    if (poidsInst == 0 || fabs(poids - poidsInst) >= 0.1) {
      poidsInst = poids;
      updateWeightDisplay(poids);
      updateWeightStatus("Hold still...", TFT_YELLOW);
    }

    // Stabilite : N lectures consecutives a +/-0.3 kg
    if (bleStableCount == 0 || fabs(poids - bleStableRef) > BLE_WEIGHT_STABLE_TOL) {
      bleStableRef = poids;
      bleStableCount = 1;
    } else {
      bleStableCount++;
    }

    // Validation : stable + plage physio -> recap
    if (bleStableCount >= BLE_WEIGHT_STABLE_COUNT && poids >= WEIGHT_MIN_PHYSIO && poids <= WEIGHT_MAX_PHYSIO) {
      poidsStable = poids;
      Serial.println("[WEIGHT] STABLE: " + String(poids, 2) + " kg");
      updateWeightDisplay(poidsStable);
      updateWeightStatus("Stable", TFT_GREEN);
      beepOK_NB();
      arreterScanBalance();
      finirPrise(APRES_ANALYSE_RECAP);  // 008 Analyse puis recap
      return;
    }
  }

  // Timeout detection : aucune donnee balance recue
  if (!utilisateurDetecte && millis() - debutMesurePoids > WEIGHT_TIMEOUT_DETECTION) {
    Serial.println("[WEIGHT] Timeout: no scale data received");
    poidsStable = 0;
    beepWarning_NB();
    arreterScanBalance();
    finirPrise(APRES_ANALYSE_RECAP);
    return;
  }

  // Timeout absolu : derniere valeur si plausible
  if (millis() - debutMesurePoids > WEIGHT_TIMEOUT_TOTAL) {
    if (poidsInst >= WEIGHT_MIN_PHYSIO && poidsInst <= WEIGHT_MAX_PHYSIO) {
      poidsStable = poidsInst;
      Serial.println("[WEIGHT] Timeout - partial value: " + String(poidsStable, 2) + " kg");
      beepWarning_NB();
    } else {
      poidsStable = 0;
      beepError_NB();
    }
    arreterScanBalance();
    finirPrise(APRES_ANALYSE_RECAP);
    return;
  }
}

void handleRecap() {
  if (recapPaged && millis() - recapFlipT0 >= RECAP_FLIP_MS) {
    recapFlipT0 = millis();
    recapPage ^= 1;
    drawRecapPage();
  }
  if (millis() - stateStart >= RECAP_DURATION) {
    cardUID = "";
    cardType = "";
    showWaiting();
    envoyerSignalAudio(AUDIO_BADGE);  // 002 invitation badge
    state = WAIT_CARD;
  }
}

void setup() {
  Serial.begin(115200);
  delay(1000);

  Serial.println("\n\n========================================");
  Serial.println("   MERA V2 - MEDICAL ROBOT");
  Serial.println("   BPM + SpO2 + TEMP + BLE WEIGHT + RFID");
  Serial.println("========================================\n");

  pinMode(RFID_SS_PIN, OUTPUT);
  digitalWrite(RFID_SS_PIN, HIGH);
  pinMode(TFT_CS_PIN, OUTPUT);
  digitalWrite(TFT_CS_PIN, HIGH);

  // Buzzer MERA sur GPIO 32
  initBuzzer();
  beep(NOTE_C5, 200);

  // Etape 1/6 - Ecran TFT
  Serial.println("[INIT] Step 1/6 - TFT screen...");
  tft.init();
  tft.setRotation(1);
  delay(300);

  // Etape 2/6 - WiFi OLAX AVANT la barre (pour que le 001 passe a la fin)
  Serial.println("[INIT] Step 2/6 - WiFi OLAX...");
  drawHeader();
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  tft.drawString("WiFi OLAX...", tft.width() / 2, 120, 4);
  bool wok = initWiFi();
  tft.fillRect(0, 50, tft.width(), tft.height() - 50, TFT_BLACK);
  tft.setTextColor(wok ? TFT_GREEN : TFT_ORANGE, TFT_BLACK);
  tft.drawString(wok ? "WiFi OK" : "Offline mode", tft.width() / 2, 120, 4);
  if (wok) {
    tft.setTextColor(TFT_CYAN, TFT_BLACK);
    tft.drawString(WiFi.localIP().toString(), tft.width() / 2, 165, 2);
    beepOK();
  } else {
    beepWarning();
  }
  delay(1500);

  // Etape 3/6 - Barre de chargement MERA V2 (001 Accueil joue a la fin)
  Serial.println("[INIT] Step 3/6 - Boot screen...");
  bootScreenMERA_V2();

  // Etape 4/6 - SPI + RFID (sequence exacte qui marche)
  Serial.println("[INIT] Step 4/6 - RFID...");
  // Rattache les 3 broches du bus partage (MISO inclus) avant le RFID
  SPI.begin(18, 19, 23);
  delay(50);

  rfid.PCD_Init();
  delay(100);

  byte v = rfid.PCD_ReadRegister(MFRC522::VersionReg);
  Serial.printf("Version MFRC522 = 0x%02X\n", v);

  if (v == 0x00 || v == 0xFF) {
    drawHeader();
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(TFT_RED, TFT_BLACK);
    tft.drawString("RFID not found !", tft.width() / 2, 160, 4);
    beepError();
    while (true) delay(1000);
  } else {
    beepOK();
  }

  // Etape 5/6 - Bus I2C + capteurs (config MERA)
  Serial.println("[INIT] Step 5/6 - I2C bus + sensors...");
  // I2C partage MAX30102 + MLX90614
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  Wire.setClock(400000);

  // Config MERA pour MAX30102 : setup(0x5F, 4, 2, 400, 411, 4096)
  if (!particleSensor.begin(Wire, I2C_SPEED_FAST)) {
    Serial.println("MAX30102 not found !");
  } else {
    particleSensor.setup(0x5F, 4, 2, 400, 411, 4096);
    particleSensor.setPulseAmplitudeRed(0x1F);
    particleSensor.setPulseAmplitudeIR(0x1F);
    Serial.println("MAX30102 OK (MERA config)");
  }
  reinitialiserBufferSpO2();
  reinitialiserBPMAlgorithme();

  Wire.setClock(100000);
  if (!mlx.begin()) {
    Serial.println("MLX90614 not found !");
  } else {
    Serial.printf("MLX90614 OK, ambient: %.1f C\n", mlx.readAmbientTempC());
  }

  // Etape 5b/6 - BLE NimBLE partage (balance + brassard Omron) :
  // stack initialise UNE FOIS ici, jamais deinit.
  Serial.println("[INIT] Step 5b/6 - BLE NimBLE...");
  NimBLEDevice::init("MERA-V2");
  NimBLEDevice::setSecurityAuth(true, false, true);
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
  NimBLEDevice::setMTU(247);
  pClientOmron = NimBLEDevice::createClient();
  addrCuff = NimBLEAddress(std::string(CUFF_ADDRESS), BLE_ADDR_RANDOM);
  prefsOmron.begin("omron", false);
  lastSeqT[0] = prefsOmron.getInt("seq1", -1);
  lastSeqT[1] = prefsOmron.getInt("seq2", -1);
  bleStackReady = true;
  Serial.println("[BLE] Stack ready (NimBLE)");

  // (WiFi deja connecte a l'etape 2/6, avant la barre)

  // Etape 6/6 - Finalisation
  Serial.println("[INIT] Step 6/6 - Finalizing...");
  Serial.println("[INIT] MERA V2 READY - Waiting for badge...");
  beepOK();
  drawHeader();
  showWaiting();
  // Repos entre le 001 Accueil et le 002 Badge (pas d'enchainement direct)
  Serial.println("[INIT] Rest before badge invitation...");
  delay(REPOS_ACCUEIL_BADGE_MS);
  envoyerSignalAudio(AUDIO_BADGE);  // 002 invitation badge
  Serial.println("Ready.");
}

void loop() {
  beepPump();   // bips non-bloquants : la boucle ne se fige jamais
  checkWiFi();  // reconnexion async toutes les 30 s si perdu
  if (millis() - dernierHeartbeat >= HEARTBEAT_INTERVAL_MS) {
    dernierHeartbeat = millis();
    sendHeartbeat();  // no-op si offline ou scan BLE en cours
  }
  if (state == WAIT_CARD) traiterQueue();  // renvoi offline au repos uniquement
  switch (state) {
    case WAIT_CARD: handleWaitCard(); break;
    case AUTH_OK: handleAuthOk(); break;
    case TENSION: handleTension(); break;
    case EYE: handleEye(); break;
    case MEASURE_HR: handleMeasureHR(); break;
    case MEASURE_TEMP: handleMeasureTemp(); break;
    case MEASURE_WEIGHT: handleMeasureWeight(); break;
    case RECAP: handleRecap(); break;
    case AUDIO_DWELL: handleAudioDwell(); break;
    case ANALYSE_DWELL: handleAnalyseDwell(); break;
  }
}
