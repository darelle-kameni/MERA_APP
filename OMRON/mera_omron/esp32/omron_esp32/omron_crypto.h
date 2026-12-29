// omron_crypto.h - Session securisee OMRON (service FE4A) : ECDH P-256 + AES-CMAC + AES-CCM.
//
// Portage C++ de secure_session.py (hass-omron, licence MIT). Les noms et l'ordre des octets
// suivent le code Python a la lettre : toute difference casse la poignee de main.
//
//   Appairage (une seule fois) : 70 01 | sel(7) | defi(16) | cle publique(64, X et Y inverses)
//                                -> f0 81 | sel(7) | defi(16) | cle publique(64)
//                                LTK = CMAC(CMAC(SEL_PROTOCOLE, secret ECDH), message KDF)
//   Chaque connexion          : 70 05 | defi(16) | sel(28)   -> f0 85 | defi(16) | sel(28)
//                                cle de session = CMAC(LTK, sel_pair[0..8] | sel_hote[0..8])
//                                70 06 | CCM(defi_pair...)    -> f0 86 | CCM(notre defi...)
//   Donnees chiffrees          : c0 | compteur(4, LE) | CCM(clair) | tag(8)
#pragma once

#include <Arduino.h>
#include <string.h>
#include <esp_random.h>
#include <mbedtls/aes.h>
#include <mbedtls/ccm.h>
#include <mbedtls/cmac.h>
#include <mbedtls/ecdh.h>
#include <mbedtls/ecp.h>

namespace omron {

static const uint8_t PROTOCOL_SALT[16] = {0x6c, 0x88, 0x83, 0x91, 0xaa, 0xf5, 0xa5, 0x38,
                                          0x60, 0x37, 0x0b, 0xdb, 0x5a, 0x60, 0x83, 0xbe};
static const size_t LTK_SIZE = 16;
static const size_t TAG_SIZE = 8;
static const size_t MAX_PLAINTEXT = 231;

inline int fillRandom(void*, unsigned char* out, size_t len) {
  esp_fill_random(out, len);
  return 0;
}

// AES-CMAC (RFC 4493) manuel via AES-ECB : le core 2.0.17 ne lie pas
// mbedtls_cipher_cmac. Logique verifiee contre la CMAC de reference (65 cas).
inline void aesEcb(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
  mbedtls_aes_context ctx;
  mbedtls_aes_init(&ctx);
  if (mbedtls_aes_setkey_enc(&ctx, key, 128) == 0)
    mbedtls_aes_crypt_ecb(&ctx, MBEDTLS_AES_ENCRYPT, in, out);
  mbedtls_aes_free(&ctx);
}
inline void xor128(uint8_t d[16], const uint8_t s[16]) {
  for (int i = 0; i < 16; i++) d[i] ^= s[i];
}
inline void shl128(uint8_t d[16], const uint8_t s[16]) {
  uint8_t c = 0;
  for (int i = 15; i >= 0; i--) {
    uint8_t n = (s[i] & 0x80) ? 1 : 0;
    d[i] = (s[i] << 1) | c;
    c = n;
  }
}
inline bool aesCmac(const uint8_t key[16], const uint8_t* msg, size_t len, uint8_t out[16]) {
  uint8_t L[16], K1[16], K2[16], Z[16] = {0};
  aesEcb(key, Z, L);
  shl128(K1, L);
  if (L[0] & 0x80) K1[15] ^= 0x87;
  shl128(K2, K1);
  if (K1[0] & 0x80) K2[15] ^= 0x87;
  size_t n = (len + 15) / 16;
  if (n == 0) n = 1;
  uint8_t last[16];
  if (len > 0 && len % 16 == 0) {
    memcpy(last, msg + (n - 1) * 16, 16);
    xor128(last, K1);
  } else {
    size_t l = len % 16;
    memset(last, 0, 16);
    if (l) memcpy(last, msg + (n - 1) * 16, l);
    last[l] = 0x80;
    xor128(last, K2);
  }
  uint8_t X[16] = {0}, blk[16];
  for (size_t i = 0; i < n - 1; i++) {
    memcpy(blk, msg + i * 16, 16);
    xor128(blk, X);
    aesEcb(key, blk, X);
  }
  xor128(last, X);
  aesEcb(key, last, out);
  return true;
}

// AES-CCM, nonce de 13 octets, tag de 8 octets ajoute a la fin du chiffre.
inline bool ccmEncrypt(const uint8_t key[16], const uint8_t nonce[13], const uint8_t* aad,
                       size_t aadLen, const uint8_t* in, size_t len, uint8_t* out) {
  mbedtls_ccm_context ctx;
  mbedtls_ccm_init(&ctx);
  bool ok = mbedtls_ccm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key, 128) == 0 &&
            mbedtls_ccm_encrypt_and_tag(&ctx, len, nonce, 13, aad, aadLen, in, out,
                                        out + len, TAG_SIZE) == 0;
  mbedtls_ccm_free(&ctx);
  return ok;
}

// `in` = chiffre + tag (len + 8 octets). Retourne false si le tag ne correspond pas.
inline bool ccmDecrypt(const uint8_t key[16], const uint8_t nonce[13], const uint8_t* aad,
                       size_t aadLen, const uint8_t* in, size_t len, uint8_t* out) {
  mbedtls_ccm_context ctx;
  mbedtls_ccm_init(&ctx);
  bool ok = mbedtls_ccm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key, 128) == 0 &&
            mbedtls_ccm_auth_decrypt(&ctx, len, nonce, 13, aad, aadLen, in, out,
                                     in + len, TAG_SIZE) == 0;
  mbedtls_ccm_free(&ctx);
  return ok;
}

inline void reverseCopy(uint8_t* dst, const uint8_t* src, size_t n) {
  for (size_t i = 0; i < n; i++) dst[i] = src[n - 1 - i];
}

inline void putLe32(uint8_t* p, uint32_t v) {
  p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24;
}

inline uint32_t getLe32(const uint8_t* p) {
  return p[0] | (p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

class SecureSession {
 public:
  // Appairage : ltk == nullptr. Reconnexion : LTK de 16 octets enregistree a l'appairage.
  explicit SecureSession(const uint8_t* ltk) {
    mbedtls_mpi_init(&priv_);
    hasLtk_ = ltk != nullptr;
    if (hasLtk_) memcpy(ltk_, ltk, LTK_SIZE);
  }
  ~SecureSession() { mbedtls_mpi_free(&priv_); }
  SecureSession(const SecureSession&) = delete;
  SecureSession& operator=(const SecureSession&) = delete;

  const uint8_t* ltk() const { return hasLtk_ ? ltk_ : nullptr; }
  bool ready() const { return ready_; }

  // ---- Etape 1 (appairage seulement) : 89 octets 70 01 | sel(7) | defi(16) | cle(64)
  bool buildPairRequest(uint8_t out[89]) {
    if (hasLtk_) return false;
    uint8_t pub[65];  // 04 | X(32, gros-boutiste) | Y(32)
    if (!generateKeyPair(pub)) return false;
    esp_fill_random(ownSalt_, sizeof ownSalt_);
    esp_fill_random(ownChallenge_, sizeof ownChallenge_);
    out[0] = 0x70; out[1] = 0x01;
    memcpy(out + 2, ownSalt_, 7);
    memcpy(out + 9, ownChallenge_, 16);
    reverseCopy(out + 25, pub + 1, 32);   // le transport BLE attend X et Y en petit-boutiste
    reverseCopy(out + 57, pub + 33, 32);
    return true;
  }

  // ---- Etape 2 (appairage seulement) : reponse f0 81 de 89 octets -> calcul de la LTK
  bool processPairResponse(const uint8_t* resp, size_t len) {
    if (len != 89 || resp[0] != 0xf0 || resp[1] != 0x81) return false;
    const uint8_t* peerSalt = resp + 2;
    const uint8_t* peerChallenge = resp + 9;
    uint8_t peerPub[65];
    peerPub[0] = 0x04;
    reverseCopy(peerPub + 1, resp + 25, 32);
    reverseCopy(peerPub + 33, resp + 57, 32);

    uint8_t shared[32];
    if (!computeShared(peerPub, shared)) return false;

    uint8_t macKey[16];
    if (!aesCmac(PROTOCOL_SALT, shared, sizeof shared, macKey)) return false;

    // 0x01 | "btle" | defi hote | defi appareil | sel hote | sel appareil | 01 00
    uint8_t kdf[1 + 4 + 16 + 16 + 7 + 7 + 2];
    size_t n = 0;
    kdf[n++] = 0x01;
    memcpy(kdf + n, "btle", 4); n += 4;
    memcpy(kdf + n, ownChallenge_, 16); n += 16;
    memcpy(kdf + n, peerChallenge, 16); n += 16;
    memcpy(kdf + n, ownSalt_, 7); n += 7;
    memcpy(kdf + n, peerSalt, 7); n += 7;
    kdf[n++] = 0x01;
    kdf[n++] = 0x00;
    if (!aesCmac(macKey, kdf, n, ltk_)) return false;
    hasLtk_ = true;
    return true;
  }

  // ---- Etape 3 : 46 octets 70 05 | defi(16) | sel(8) | sel(4) | zeros(16)
  bool buildStartEncRequest(uint8_t out[46]) {
    if (!hasLtk_) return false;
    esp_fill_random(encChallenge_, sizeof encChallenge_);
    memset(encSalt_, 0, sizeof encSalt_);
    esp_fill_random(encSalt_, 12);
    out[0] = 0x70; out[1] = 0x05;
    memcpy(out + 2, encChallenge_, 16);
    memcpy(out + 18, encSalt_, 28);
    return true;
  }

  // ---- Etape 4 : reponse f0 85 (46 octets) -> cle de session, puis requete 70 06 (46 octets)
  bool buildChallengeRequest(const uint8_t* resp, size_t len, uint8_t out[46]) {
    if (len != 46 || resp[0] != 0xf0 || resp[1] != 0x85) return false;
    const uint8_t* peerChallenge = resp + 2;
    const uint8_t* peerSalt = resp + 18;
    memcpy(nonceTail_, peerSalt + 8, 4);     // contribution de l'appareil...
    memcpy(nonceTail_ + 4, encSalt_ + 8, 4); // ...puis celle de l'hote

    uint8_t kdf[16];
    memcpy(kdf, peerSalt, 8);
    memcpy(kdf + 8, encSalt_, 8);
    if (!aesCmac(ltk_, kdf, sizeof kdf, sessionKey_)) return false;
    ownCounter_ = 0;
    peerCounter_ = 0;

    uint8_t payload[36] = {0};               // defi appareil(16) | zeros(16) | aleatoire(4)
    memcpy(payload, peerChallenge, 16);
    esp_fill_random(payload + 32, 4);
    uint8_t nonce[13], aad[4] = {0};
    makeNonce(nonce, 0, 0x80);
    out[0] = 0x70; out[1] = 0x06;
    return ccmEncrypt(sessionKey_, nonce, aad, 4, payload, sizeof payload, out + 2);
  }

  // ---- Etape 5 : reponse f0 86 (46 octets) -> l'appareil doit renvoyer notre defi
  bool processChallengeResponse(const uint8_t* resp, size_t len) {
    if (len != 46 || resp[0] != 0xf0 || resp[1] != 0x86) return false;
    uint8_t plain[36], nonce[13], aad[4] = {0};
    makeNonce(nonce, 0, 0x00);
    if (!ccmDecrypt(sessionKey_, nonce, aad, 4, resp + 2, 36, plain)) return false;
    ready_ = memcmp(plain, encChallenge_, 16) == 0;
    return ready_;
  }

  // ---- Donnees : c0 | compteur(4) | chiffre | tag(8). `out` doit faire len + 13 octets.
  bool encrypt(const uint8_t* plain, size_t len, uint8_t* out, size_t* outLen) {
    if (!ready_ || len > MAX_PLAINTEXT) return false;
    ownCounter_++;
    uint8_t nonce[13];
    makeNonce(nonce, ownCounter_, 0x80);
    out[0] = 0xc0;
    putLe32(out + 1, ownCounter_);
    if (!ccmEncrypt(sessionKey_, nonce, out + 1, 4, plain, len, out + 5)) return false;
    *outLen = len + 5 + TAG_SIZE;
    return true;
  }

  // `out` doit faire au moins len - 13 octets.
  bool decrypt(const uint8_t* pkt, size_t len, uint8_t* out, size_t* outLen) {
    if (!ready_ || len < 5 + TAG_SIZE || pkt[0] != 0xc0) return false;
    uint32_t counter = getLe32(pkt + 1);
    if (counter <= peerCounter_) return false;   // rejeu
    uint8_t nonce[13];
    makeNonce(nonce, counter, 0x00);
    size_t n = len - 5 - TAG_SIZE;
    if (!ccmDecrypt(sessionKey_, nonce, pkt + 1, 4, pkt + 5, n, out)) return false;
    peerCounter_ = counter;
    *outLen = n;
    return true;
  }

 private:
  // Nonce CCM : compteur(4, LE) | sens (0x80 = hote -> appareil, 0x00 = retour) | queue(8)
  void makeNonce(uint8_t nonce[13], uint32_t counter, uint8_t direction) const {
    putLe32(nonce, counter);
    nonce[4] = direction;
    memcpy(nonce + 5, nonceTail_, 8);
  }

  bool generateKeyPair(uint8_t pub[65]) {
    mbedtls_ecp_group grp;
    mbedtls_ecp_point q;
    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&q);
    size_t olen = 0;
    bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
              mbedtls_ecdh_gen_public(&grp, &priv_, &q, fillRandom, nullptr) == 0 &&
              mbedtls_ecp_point_write_binary(&grp, &q, MBEDTLS_ECP_PF_UNCOMPRESSED, &olen,
                                             pub, 65) == 0 &&
              olen == 65;
    mbedtls_ecp_point_free(&q);
    mbedtls_ecp_group_free(&grp);
    havePriv_ = ok;
    return ok;
  }

  bool computeShared(const uint8_t peerPub[65], uint8_t shared[32]) {
    if (!havePriv_) return false;
    mbedtls_ecp_group grp;
    mbedtls_ecp_point q;
    mbedtls_mpi z;
    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&q);
    mbedtls_mpi_init(&z);
    bool ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
              mbedtls_ecp_point_read_binary(&grp, &q, peerPub, 65) == 0 &&
              mbedtls_ecp_check_pubkey(&grp, &q) == 0 &&
              mbedtls_ecdh_compute_shared(&grp, &z, &q, &priv_, fillRandom, nullptr) == 0 &&
              mbedtls_mpi_write_binary(&z, shared, 32) == 0;
    mbedtls_mpi_free(&z);
    mbedtls_ecp_point_free(&q);
    mbedtls_ecp_group_free(&grp);
    havePriv_ = false;
    return ok;
  }

  bool hasLtk_ = false;
  bool ready_ = false;
  bool havePriv_ = false;
  uint8_t ltk_[16] = {0};
  mbedtls_mpi priv_;
  uint8_t ownSalt_[7] = {0};
  uint8_t ownChallenge_[16] = {0};
  uint8_t encChallenge_[16] = {0};
  uint8_t encSalt_[28] = {0};
  uint8_t nonceTail_[8] = {0};
  uint8_t sessionKey_[16] = {0};
  uint32_t ownCounter_ = 0;
  uint32_t peerCounter_ = 0;
};

}  // namespace omron
