// omron_record.h - Decodage d'un slot de mesure du HEM-7196T1 (16 octets).
//
// Portage de parse_classic_vital_14 (hass-omron) :
//   [0] sys - 25     [1] dia     [2] pouls     [3] annee - 2000 (6 bits)
//   [4..5] heure, jour, mois, IHB (bit 14), mouvement (bit 15)
//   [6..7] seconde, minute, brassard (bit 12), position (bits 14-15)
//   [10..11] numero de sequence de la mesure (petit-boutiste)
// Verifie sur une vraie mesure : 4c44581ad669da190002190000015000 = 101/68, pouls 88,
// 2026-10-14 22:39:26, sequence 25.
#pragma once

#include <Arduino.h>

namespace omron {

static const size_t RECORD_SIZE = 16;

struct Record {
  uint8_t user;       // 1 ou 2
  uint16_t seq;       // numero de sequence (croissant a chaque mesure)
  uint16_t year;
  uint8_t month, day, hour, minute, second;
  uint8_t sys, dia, bpm;
  bool ihb, mov, cuff;
  uint8_t pos;
  uint8_t raw[RECORD_SIZE];
};

enum class ParseResult { Ok, Empty, Invalid };

inline ParseResult parseRecord(const uint8_t* d, uint8_t user, Record& r) {
  if (d[0] > 0xE1) return ParseResult::Empty;          // slot jamais ecrit (0xFF...)
  uint16_t f1 = d[4] | (d[5] << 8);
  uint16_t f2 = d[6] | (d[7] << 8);
  if (d[1] == 0 && d[2] == 0 && (d[3] & 0x3F) == 0 && f1 == 0 && f2 == 0) return ParseResult::Empty;

  r.user = user;
  r.sys = d[0] + 25;
  r.dia = d[1];
  r.bpm = d[2];
  r.year = 2000 + (d[3] & 0x3F);
  r.hour = f1 & 0x1F;
  r.day = (f1 >> 5) & 0x1F;
  r.month = (f1 >> 10) & 0x0F;
  r.ihb = (f1 >> 14) & 1;
  r.mov = (f1 >> 15) & 1;
  r.second = min(f2 & 0x3F, 59);
  r.minute = min((f2 >> 6) & 0x3F, 59);
  r.cuff = (f2 >> 12) & 1;
  r.pos = (f2 >> 14) & 3;
  r.seq = d[10] | (d[11] << 8);
  memcpy(r.raw, d, RECORD_SIZE);

  // Memes bornes que le pilote hass-omron : un slot corrompu est ecarte.
  bool plausible = r.month >= 1 && r.month <= 12 && r.day >= 1 && r.day <= 31 && r.hour <= 23 &&
                   r.year >= 2010 && r.sys >= 60 && r.sys <= 280 && r.dia >= 30 &&
                   r.dia <= 180 && r.bpm >= 30 && r.bpm <= 240 && r.dia < r.sys;
  return plausible ? ParseResult::Ok : ParseResult::Invalid;
}

// Une ligne JSON par mesure : facile a lire pour le robot (Serial, UART, MQTT...).
inline String recordToJson(const Record& r) {
  char buf[256];
  char hex[RECORD_SIZE * 2 + 1];
  for (size_t i = 0; i < RECORD_SIZE; i++) sprintf(hex + 2 * i, "%02x", r.raw[i]);
  snprintf(buf, sizeof buf,
           "{\"type\":\"mesure\",\"user\":%u,\"seq\":%u,"
           "\"datetime\":\"%04u-%02u-%02u %02u:%02u:%02u\","
           "\"sys\":%u,\"dia\":%u,\"bpm\":%u,\"ihb\":%d,\"mov\":%d,\"cuff\":%d,\"pos\":%u,"
           "\"raw\":\"%s\"}",
           r.user, r.seq, r.year, r.month, r.day, r.hour, r.minute, r.second, r.sys, r.dia,
           r.bpm, r.ihb, r.mov, r.cuff, r.pos, hex);
  return String(buf);
}

}  // namespace omron
