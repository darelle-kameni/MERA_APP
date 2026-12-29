// omron_link.h - Connexion BLE au HEM-7196T1 : poignee de main securisee + lecture memoire.
//
// Portage de secure_flow.py et memory_protocol.py (hass-omron, licence MIT), verifie sur les
// journaux du vrai appareil :
//   b305b680 (controle)  : jeton 11/91, poignee de main 70/f0, authentification systeme c0
//   db5b55e0 (TX)        : commandes memoire chiffrees (ecriture sans reponse)
//   49123040 (RX)        : reponses memoire chiffrees (notifications)
//   8858eb40 (annonces)  : notifications spontanees de l'appareil (ignorees)
#pragma once

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include "omron_crypto.h"

namespace omron {

static const char* SERVICE_UUID = "0000fe4a-0000-1000-8000-00805f9b34fb";
static const char* CTRL_UUID = "b305b680-aee7-11e1-a730-0002a5d5c51b";
static const char* TX_UUID = "db5b55e0-aee7-11e1-965e-0002a5d5c51b";
static const char* RX_UUID = "49123040-aee8-11e1-a74d-0002a5d5c51b";
static const char* ASYNC_UUID = "8858eb40-aee8-11e1-bb67-0002a5d5c51b";
static const char* DIS_UUID = "180a";

static const uint32_t HANDSHAKE_TIMEOUT_MS = 5000;  // secure_flow.py
static const uint32_t REPLY_TIMEOUT_MS = 5000;      // memory_protocol.py
static const int TX_MAX_RETRIES = 4;
static const uint32_t RETRY_BACKOFF_MS = 250;
static const uint16_t MIN_MTU = 72;                 // reponse memoire la plus longue + en-tete

enum class ReadResult { Ok, Refused, Error };

// Message d'erreur lisible de la derniere operation (pour le journal serie).
struct LinkError {
  char text[96] = "";
  void set(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
  }
};

class Link {
 public:
  LinkError error;

  Link() { queue_ = xQueueCreate(8, sizeof(Frame)); }

  // ------------------------------------------------------------------ connexion
  bool connect(NimBLEClient* client, const NimBLEAddress& address, uint32_t timeoutMs) {
    client_ = client;
    disconnect();                 // une connexion precedente mal fermee donne l'erreur 14
    xQueueReset(queue_);
    client_->setConnectTimeout(timeoutMs);
    if (!client_->connect(address, true, false, true)) {
      error.set("connexion impossible (code %d)", client_->getLastError());
      return false;
    }
    // Si l'appareil demande le chiffrement BLE (Security Request), NimBLE y repond seul, et
    // il le redemande de lui-meme si une ecriture est refusee faute de chiffrement.
    uint32_t t0 = millis();
    while (!client_->getConnInfo().isEncrypted() && millis() - t0 < 1500 && client_->isConnected())
      delay(20);
    encrypted_ = client_->getConnInfo().isEncrypted();
    if (client_->getMTU() < MIN_MTU) {
      error.set("MTU trop petit (%u)", client_->getMTU());
      return false;
    }
    return client_->isConnected();
  }

  // Attend la fin reelle de la deconnexion : sinon la connexion suivante echoue tout de suite.
  void disconnect() {
    session_ = nullptr;
    if (!client_ || !client_->isConnected()) return;
    client_->disconnect();
    uint32_t t0 = millis();
    while (client_->isConnected() && millis() - t0 < 2000) delay(20);
  }

  bool connected() const { return client_ && client_->isConnected(); }
  bool encrypted() const { return encrypted_; }
  uint16_t mtu() const { return client_ ? client_->getMTU() : 0; }

  // ------------------------------------------------------------------ poignee de main
  // `crypto` porte la LTK (reconnexion) ou rien (appairage). En cas de succes, toutes les
  // commandes memoire suivantes sont chiffrees avec cette session.
  bool establishSecureSession(SecureSession& crypto, bool pairing) {
    if (!prepareChannels() || !exchangeToken()) return false;

    Frame resp;
    if (pairing) {
      uint8_t req[89];
      if (!crypto.buildPairRequest(req)) return fail("generation de cle ECDH impossible");
      if (!exchangeCtrl(req, sizeof req, 0xf0, 0x81, resp)) return false;
      if (!crypto.processPairResponse(resp.data, resp.len)) return fail("reponse d'appairage invalide");
    }
    uint8_t enc[46];
    if (!crypto.buildStartEncRequest(enc)) return fail("pas de LTK");
    if (!exchangeCtrl(enc, sizeof enc, 0xf0, 0x85, resp)) return false;

    uint8_t challenge[46];
    if (!crypto.buildChallengeRequest(resp.data, resp.len, challenge)) return fail("reponse f085 invalide");
    if (!exchangeCtrl(challenge, sizeof challenge, 0xf0, 0x86, resp)) return false;
    if (!crypto.processChallengeResponse(resp.data, resp.len))
      return fail("authentification mutuelle echouee (LTK incorrecte ?)");

    // Authentification systeme, deja chiffree : 20 01 00 + 17 zeros -> a0 ?? 00 ??
    uint8_t auth[20] = {0x20, 0x01, 0x00};
    uint8_t pkt[64], plain[64];
    size_t pktLen = 0, plainLen = 0;
    session_ = &crypto;
    if (!crypto.encrypt(auth, sizeof auth, pkt, &pktLen)) return fail("chiffrement impossible");
    if (!exchangeCtrl(pkt, pktLen, 0xc0, -1, resp)) return false;
    if (!crypto.decrypt(resp.data, resp.len, plain, &plainLen) || plainLen != 4 || plain[0] != 0xA0 ||
        plain[2] != 0)
      return fail("authentification systeme refusee");
    return true;
  }

  // ------------------------------------------------------------------ memoire
  bool openMemorySession() {
    static const uint8_t cmd[] = {0x08, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x18};
    Frame f;
    if (!command(cmd, sizeof cmd, f)) return false;
    if (f.data[1] != 0x80 || f.data[2] != 0x00 || f.data[6] != 0) return fail("ouverture memoire refusee");
    return true;
  }

  bool closeMemorySession() {
    static const uint8_t cmd[] = {0x08, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x07};
    Frame f;
    if (!command(cmd, sizeof cmd, f)) return false;
    return f.data[1] == 0x8f && f.data[6] == 0;
  }

  ReadResult readBlock(uint16_t address, uint8_t size, uint8_t* out) {
    uint8_t cmd[8] = {0x08, 0x01, 0x00, (uint8_t)(address >> 8), (uint8_t)address, size, 0x00, 0x00};
    cmd[7] = xorOf(cmd, 7);
    Frame f;
    if (!command(cmd, sizeof cmd, f)) return ReadResult::Error;
    if (f.len == 8 && f.data[6] != 0) {        // refus (ex. 0xE3) : en-tete seul + code
      lastResultCode_ = f.data[6];
      return ReadResult::Refused;
    }
    if (f.data[5] != size || f.len < (size_t)size + 8) {
      error.set("lecture %04x tronquee", address);
      return ReadResult::Error;
    }
    memcpy(out, f.data + 6, size);
    return ReadResult::Ok;
  }

  bool writeBlock(uint16_t address, const uint8_t* data, uint8_t size) {
    uint8_t cmd[64];
    if (size + 8 > (int)sizeof cmd) return fail("bloc trop grand");
    cmd[0] = size + 8; cmd[1] = 0x01; cmd[2] = 0xc0;
    cmd[3] = address >> 8; cmd[4] = address; cmd[5] = size;
    memcpy(cmd + 6, data, size);
    cmd[6 + size] = 0x00;
    cmd[7 + size] = xorOf(cmd, 7 + size);
    Frame f;
    return command(cmd, size + 8, f);
  }

  uint8_t lastResultCode() const { return lastResultCode_; }

 private:
  struct Frame {
    uint8_t source;   // 0 = controle, 1 = RX memoire, 2 = annonces
    uint16_t len;
    uint8_t data[250];
  };

  bool fail(const char* msg) {
    error.set("%s", msg);
    return false;
  }

  static uint8_t xorOf(const uint8_t* p, size_t n) {
    uint8_t x = 0;
    for (size_t i = 0; i < n; i++) x ^= p[i];
    return x;
  }

  // Les notifications arrivent dans la tache BLE : on les recopie dans une file.
  void push(uint8_t source, const uint8_t* data, size_t len) {
    Frame f;
    f.source = source;
    f.len = min(len, sizeof f.data);
    memcpy(f.data, data, f.len);
    xQueueSend(queue_, &f, 0);
  }

  bool waitFrame(uint8_t source, uint32_t timeoutMs, Frame& f) {
    uint32_t t0 = millis();
    while (millis() - t0 < timeoutMs) {
      if (xQueueReceive(queue_, &f, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (f.source == source) return true;
      } else if (!connected()) {
        return fail("deconnecte par l'appareil");
      }
    }
    return fail("pas de reponse");
  }

  NimBLERemoteCharacteristic* characteristic(NimBLERemoteService* svc, const char* uuid) {
    NimBLERemoteCharacteristic* c = svc ? svc->getCharacteristic(uuid) : nullptr;
    if (!c) error.set("caracteristique %.8s absente", uuid);
    return c;
  }

  bool prepareChannels() {
    // Lectures "Device Information" faites par l'app officielle avant l'echange ECDH.
    NimBLERemoteService* dis = client_->getService(DIS_UUID);
    if (dis) {
      for (const char* u : {"2a26", "2a28"}) {
        NimBLERemoteCharacteristic* c = dis->getCharacteristic(u);
        if (c) c->readValue();
      }
    }
    NimBLERemoteService* svc = client_->getService(SERVICE_UUID);
    if (!svc) return fail("service FE4A absent");
    if (!(ctrl_ = characteristic(svc, CTRL_UUID)) || !(tx_ = characteristic(svc, TX_UUID)) ||
        !(rx_ = characteristic(svc, RX_UUID)))
      return false;
    NimBLERemoteCharacteristic* async = svc->getCharacteristic(ASYNC_UUID);

    auto subscribe = [this](NimBLERemoteCharacteristic* c, uint8_t source) {
      return c->subscribe(true, [this, source](NimBLERemoteCharacteristic*, uint8_t* d, size_t n, bool) {
        push(source, d, n);
      });
    };
    if (!subscribe(ctrl_, 0) || !subscribe(rx_, 1)) return fail("abonnement aux notifications refuse");
    if (async) subscribe(async, 2);
    delay(750);   // meme pause que la reference avant le jeton
    return true;
  }

  bool exchangeToken() {
    uint8_t token[4], req[20] = {0x11};
    esp_fill_random(token, sizeof token);
    memcpy(req + 1, token, 4);
    if (!ctrl_->writeValue(req, sizeof req, true)) return fail("ecriture du jeton refusee");
    uint32_t t0 = millis();
    Frame f;
    while (millis() - t0 < HANDSHAKE_TIMEOUT_MS) {
      if (!waitFrame(0, HANDSHAKE_TIMEOUT_MS - (millis() - t0), f)) break;
      if (f.len >= 6 && f.data[0] == 0x91 && f.data[1] == 0x00 && memcmp(f.data + 2, token, 4) == 0)
        return true;
    }
    return fail("jeton non accepte");
  }

  // Ecrit sur le canal de controle et attend la reponse ; p1 < 0 = un seul octet a verifier.
  bool exchangeCtrl(const uint8_t* pkt, size_t len, uint8_t p0, int p1, Frame& resp) {
    if (!ctrl_->writeValue(pkt, len, true)) return fail("ecriture sur le canal de controle refusee");
    if (!waitFrame(0, HANDSHAKE_TIMEOUT_MS, resp)) return false;
    if (resp.len >= 2 && resp.data[0] == p0 && (p1 < 0 || resp.data[1] == p1)) return true;
    if (resp.len >= 2 && resp.data[0] == 0xff) {
      error.set("refus de l'appareil (code 0x%02x) a l'etape %02x%02x : appairage necessaire ?",
                resp.data[1], p0, p1 < 0 ? 0 : p1);
      return false;
    }
    error.set("reponse inattendue %02x%02x a l'etape %02x", resp.data[0], resp.data[1], p0);
    return false;
  }

  // Commande memoire : chiffre, envoie sur TX, attend la reponse dechiffree sur RX.
  // `reply` recoit la trame en clair : len | type(2) | adresse(2) | taille | donnees... | crc
  bool command(const uint8_t* plain, size_t len, Frame& reply) {
    if (!session_) return fail("session securisee absente");
    uint8_t wantType0 = plain[1] | 0x80, wantType1 = plain[2];
    for (int attempt = 0; attempt < TX_MAX_RETRIES; attempt++) {
      // Chiffrement a chaque essai : l'appareil refuse un compteur deja vu.
      uint8_t pkt[96];
      size_t pktLen = 0;
      if (!session_->encrypt(plain, len, pkt, &pktLen)) return fail("chiffrement impossible");
      if (!tx_->writeValue(pkt, pktLen, false)) return fail("ecriture TX refusee");

      uint32_t t0 = millis();
      Frame f;
      while (millis() - t0 < REPLY_TIMEOUT_MS) {
        if (!waitFrame(1, REPLY_TIMEOUT_MS - (millis() - t0), f)) break;
        size_t n = 0;
        if (!session_->decrypt(f.data, f.len, reply.data, &n)) continue;   // trame perimee
        reply.len = n;
        const uint8_t* r = reply.data;
        if (n < 8 || r[0] != n || xorOf(r, n) != 0) continue;              // trame abimee
        bool endFrame = r[1] == 0x8f && r[2] == 0x00;
        if (!endFrame && (r[1] != wantType0 || r[2] != wantType1 || r[3] != plain[3] || r[4] != plain[4]))
          continue;                                                        // reponse a une autre commande
        if (endFrame && !(wantType0 == 0x8f && wantType1 == 0x00)) {
          error.set("commande %02x%02x refusee (code 0x%02x)", plain[1], plain[2], r[6]);
          return false;
        }
        return true;
      }
      if (!connected()) return fail("deconnecte par l'appareil");
      delay(RETRY_BACKOFF_MS);
    }
    error.set("pas de reponse a la commande %02x%02x", plain[1], plain[2]);
    return false;
  }

  NimBLEClient* client_ = nullptr;
  NimBLERemoteCharacteristic* ctrl_ = nullptr;
  NimBLERemoteCharacteristic* tx_ = nullptr;
  NimBLERemoteCharacteristic* rx_ = nullptr;
  SecureSession* session_ = nullptr;
  QueueHandle_t queue_;
  uint8_t lastResultCode_ = 0;
  bool encrypted_ = false;
};

}  // namespace omron
