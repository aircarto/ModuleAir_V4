#include <Arduino.h>
#include <Preferences.h>
#include <Wire.h>
#include <ModbusMaster.h>
#include <MHZ19.h>
#include <Adafruit_BME280.h>
#include <Adafruit_CCS811.h>
#include "config.h"
#include "sensors.h"
#include "settings.h"
#include "logger.h"

static HardwareSerial nextpmSerial(1);
static ModbusMaster nextpm;

static HardwareSerial mhzSerial(2);
static MHZ19 mhz19;

// Previous toggle state, used to detect disabled->enabled transitions in
// sensorsSample()/sensorsFinalize() so we can drain the stale RX buffer and re-bind the library
// to the (already opened) UART. We follow the ESPHome / Tasmota convention:
// keep the UART permanently begun at boot regardless of the toggle, and gate
// the actual read at poll time. This avoids HardwareSerial::end()/begin()
// re-init bugs that arduino-esp32 has accumulated over the years.
static bool prevNpmEnabled = false;
static bool prevMhzEnabled = false;

static Adafruit_BME280 bme;
static bool bmeFound = false;

static Adafruit_CCS811 ccs;
static bool ccsFound = false;

// SFA40 formaldehyde sensor (I2C, raw driver)
#define SFA40_ADDR 0x5D
static bool sfa40Found = false;
static bool sfa40Started = false;

// `data` = struct de TRAVAIL : chaque readXxx() y écrit sa dernière lecture
// instantanée. Ce n'est PAS ce qui est publié au reste du firmware.
static SensorData data = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, false, false, false, false, false, 0, SENSOR_ABSENT};

// `published` = snapshot PUBLIÉ (renvoyé par sensorsGetData(), lu par le
// display, le data_sender et le dashboard web). Rempli uniquement par
// sensorsFinalize() avec les moyennes de la fenêtre + l'état PM courant.
static SensorData published = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, false, false, false, false, false, 0, SENSOR_ABSENT};

// Accumulateurs de la fenêtre d'envoi : somme + nombre d'échantillons VALIDES
// par capteur "spot". À l'envoi, moyenne = somme / nombre (cf. sensorsFinalize).
// Sommes en double pour éviter tout overflow et garder la précision.
struct SensorAccum {
  double co2;    uint16_t co2_n;
  double temp;
  double hum;
  double press;  uint16_t bme_n;
  double tvoc;
  double eco2;   uint16_t ccs_n;
  double hcho;   uint16_t sfa_n;
  double pm25;
  double pm10;   uint16_t sds_n;   // SDS011 uniquement (le NextPM moyenne lui-meme sur 1 min)
};
static SensorAccum accum;  // statique → initialisé à zéro au boot

static void accumReset() { accum = SensorAccum{}; }

// Moyenne entière arrondie d'une somme positive (CO2/COV/eCO2 sont tous >= 0).
static int avgRoundI(double sum, uint16_t n) { return (int)(sum / n + 0.5); }

// Registres NextPM
#define REG_STATUS     0x13
#define REG_PM1_1MIN   0x44
#define REG_PM25_1MIN  0x46
#define REG_PM10_1MIN  0x48
#define REG_TEMP_INT   0x6B
#define REG_HUM_INT    0x6A

// Bits du registre status NextPM — convention serveur AirCarto
// (cf. aircarto-protocols/formats/json-payload.md § npm_status)
#define NPM_STATUS_SLEEP        0x01
#define NPM_STATUS_DEGRADED     0x02
#define NPM_STATUS_NOT_READY    0x04
#define NPM_STATUS_HEAT_ERROR   0x08
#define NPM_STATUS_TRH_ERROR    0x10
#define NPM_STATUS_FAN_ERROR    0x20
#define NPM_STATUS_MEMORY_ERROR 0x40
#define NPM_STATUS_LASER_ERROR  0x80

// Bits qui invalident une mesure PM (laser HS, ventilo HS, heater, pas pret)
#define NPM_STATUS_CRITICAL (NPM_STATUS_NOT_READY | NPM_STATUS_HEAT_ERROR | \
                             NPM_STATUS_FAN_ERROR | NPM_STATUS_LASER_ERROR)

// Plage de mesure NextPM (datasheet Tera Sensor : 0-1000 µg/m³)
#define NPM_PM_MAX 1000.0f

// ── Plage de mesure CO2 (MH-Z19 et SenseAir S8/S88 partagent ce filtre) ─────
// Datasheets : MH-Z19B/MH-Z16 (Winsen) existent en 2000 / 5000 / 10000 ppm ;
// SenseAir S88 (Senseair) = 400-10 000 ppm, exactitude +-40 ppm +-3% de lecture.
// On borne donc au plus large des deux modeles, et on ne rejette QUE ce qui est
// impossible : 0 ppm (aucune mesure : les deux capteurs sortent 0 pendant la
// chauffe — S88 < 10 s, MH-Z19B ~1 a 3 min), valeur negative (registre Modbus
// lu en signe), ou > 10 000 ppm.
//
// NE PAS remonter ce plancher a 400 ppm (c'etait le cas jusqu'en 0.6.0, et ca
// faisait disparaitre toute la voie CO2 des courbes les nuits calmes). Le fond
// atmospherique est ~420 ppm, mais LES DEUX capteurs sortent legitimement moins :
//   - MH-Z19 : la lib WifWaf appelle getCO2(isunLimited = true), c.-a-d. la
//     commande 0x85 "unlimited" = la mesure AVANT l'ecretage a 400 ppm applique
//     par le firmware Winsen. Une valeur sous 400 est donc normale et attendue.
//   - SenseAir S8/S88 : l'ABC recale la baseline sur la mesure la PLUS BASSE vue
//     pendant sa periode (8 jours en defaut usine). Tant qu'elle n'a pas
//     converge — sonde neuve, deplacee, ou jamais exposee a de l'air exterieur —
//     la sonde lit bas, souvent 300-400 ppm.
// Une mesure basse est une information de DERIVE DE CALIBRATION, pas une panne :
// on la transmet, et on la signale dans les logs (cf. CO2_DRIFT_WARN).
#define CO2_MIN 1
#define CO2_MAX 10000

// Seuil de suspicion de derive : sous cette valeur on est en dessous du fond
// atmospherique (~420 ppm en 2026), donc la baseline du capteur a derive vers le
// bas. La mesure part quand meme au serveur — on ne masque pas la realite — mais
// le log dit quoi faire (recalibration / exposition a l'air exterieur).
#define CO2_DRIFT_WARN 350

// Ping I2C : renvoie true si un device repond a cette adresse.
// Utilise pour detecter les capteurs branches/debranches en cours d'utilisation
// (au lieu de figer leur etat au boot).
static bool i2cProbe(uint8_t addr) {
  Wire.beginTransmission(addr);
  return Wire.endTransmission() == 0;
}

// Stocke l'adresse I2C effective du BME280 (0x76 ou 0x77) une fois trouvee
static uint8_t bmeAddr = 0;

static uint32_t readU32(uint16_t regLow) {
  uint8_t result = nextpm.readHoldingRegisters(regLow, 2);
  if (result == nextpm.ku8MBSuccess) {
    uint16_t lowWord  = nextpm.getResponseBuffer(0);
    uint16_t highWord = nextpm.getResponseBuffer(1);
    return ((uint32_t)highWord << 16) | lowWord;
  }
  Logger.printf("  Modbus error reg 0x%02X: 0x%02X\n", regLow, result);
  return 0xFFFFFFFF;
}

static uint16_t readU16(uint16_t reg) {
  uint8_t result = nextpm.readHoldingRegisters(reg, 1);
  if (result == nextpm.ku8MBSuccess) {
    return nextpm.getResponseBuffer(0);
  }
  Logger.printf("  Modbus error reg 0x%02X: 0x%02X\n", reg, result);
  return 0xFFFF;
}

static void readNextPM() {
  Logger.println("[NextPM] Reading...");

  // 1) Lire le registre status — distinguer echec Modbus (0xFF) d'un status nominal (0x00)
  uint8_t statusResult = nextpm.readHoldingRegisters(REG_STATUS, 1);
  if (statusResult != nextpm.ku8MBSuccess) {
    data.npmStatus = 0xFF;  // sentinelle "indisponible" du protocole serveur
    data.pm_ok = false;
    Logger.printf("  Modbus error sur status: 0x%02X — capteur muet\n", statusResult);
    Logger.println();
    return;
  }
  data.npmStatus = (uint8_t)(nextpm.getResponseBuffer(0) & 0xFF);
  Logger.printf("  Status: 0x%02X\n", data.npmStatus);

  // 2) Si un bit critique est leve, la mesure n'est pas fiable
  if (data.npmStatus & NPM_STATUS_CRITICAL) {
    if (data.npmStatus & NPM_STATUS_LASER_ERROR) Logger.println("    -> LASER_ERROR (>240s sans particule)");
    if (data.npmStatus & NPM_STATUS_FAN_ERROR)   Logger.println("    -> FAN_ERROR (ventilateur hors plage)");
    if (data.npmStatus & NPM_STATUS_HEAT_ERROR)  Logger.println("    -> HEAT_ERROR (humidite >60%% >10min)");
    if (data.npmStatus & NPM_STATUS_NOT_READY)   Logger.println("    -> NOT_READY (capteur pas pret)");
    data.pm_ok = false;
    Logger.println();
    return;
  }

  // 3) Lire les PM
  uint32_t pm1_raw  = readU32(REG_PM1_1MIN);
  uint32_t pm25_raw = readU32(REG_PM25_1MIN);
  uint32_t pm10_raw = readU32(REG_PM10_1MIN);

  if (pm1_raw == 0xFFFFFFFF || pm25_raw == 0xFFFFFFFF || pm10_raw == 0xFFFFFFFF) {
    data.pm_ok = false;
    Logger.println("  Erreur Modbus sur lecture PM");
    Logger.println();
    return;
  }

  float pm1  = pm1_raw  / 1000.0f;
  float pm25 = pm25_raw / 1000.0f;
  float pm10 = pm10_raw / 1000.0f;

  // 4) Filtrer les valeurs hors plage capteur (0-1000 µg/m³)
  if (pm1 > NPM_PM_MAX || pm25 > NPM_PM_MAX || pm10 > NPM_PM_MAX) {
    data.pm_ok = false;
    Logger.printf("  Valeurs aberrantes: PM1=%.1f PM2.5=%.1f PM10=%.1f (max %.0f ug/m3)\n",
                  pm1, pm25, pm10, NPM_PM_MAX);
    Logger.println();
    return;
  }

  data.pm1  = pm1;
  data.pm25 = pm25;
  data.pm10 = pm10;
  data.pm_ok = true;
  Logger.printf("  PM1.0:  %.3f ug/m3\n", data.pm1);
  Logger.printf("  PM2.5:  %.3f ug/m3\n", data.pm25);
  Logger.printf("  PM10:   %.3f ug/m3\n", data.pm10);

  // Temp/hum internes du capteur — purement informatif (la temp/hum metier vient du BME280)
  uint16_t temp_raw = readU16(REG_TEMP_INT);
  uint16_t hum_raw  = readU16(REG_HUM_INT);
  if (temp_raw != 0xFFFF)
    Logger.printf("  Temp (interne): %.1f C\n", temp_raw / 100.0);
  if (hum_raw != 0xFFFF)
    Logger.printf("  Hum (interne):  %.1f %%\n", hum_raw / 100.0);

  Logger.println();
}

// ── PM : NextPM ↔ SDS011 ────────────────────────────────────────────────────
// Les deux capteurs se branchent sur le MÊME connecteur PM (UART1, broches
// NEXTPM_RX/TX) mais ne parlent pas du tout pareil :
//   - NextPM (Tera Sensor) : Modbus RTU, 115200 8E1, on l'interroge ; il fournit
//     lui-même une moyenne glissante 1 min (lue une fois par envoi) + PM1.
//   - SDS011 (Nova Fitness) : 9600 8N1, trames de 10 octets émises SEUL toutes
//     les secondes en mode « actif » ; PM2.5 et PM10 uniquement, PAS de PM1.
//
// Détection automatique, sur le modèle du CO2, sans aucun réglage :
//   PM_UNKNOWN  --(Modbus NextPM répond)------------> PM_NEXTPM
//   PM_UNKNOWN  --(NextPM muet : UART -> 9600 8N1)---> PM_PROBE_SDS
//   PM_PROBE_SDS --(trame SDS011 valide)-------------> PM_SDS011
//   PM_PROBE_SDS --(fenêtre entière sans trame)------> UART -> 115200 8E1,
//                                                     nouvel essai NextPM
//   PM_NEXTPM / PM_SDS011 --(PM_REDETECT_AFTER fenêtres muettes)--> PM_UNKNOWN
//
// Un NextPM se comporte EXACTEMENT comme avant (même lecture, au même moment) :
// on n'essaie le SDS011 qu'après un échec Modbus, et si aucune trame SDS011 ne
// vient, on revient au NextPM dans le même sensorsFinalize().
//
// Changer de vitesse/parité = re-begin() sur l'UART déjà ouvert (supporté par
// arduino-esp32 2.x, qui reconfigure le driver en place). Toujours PAS de end().
enum PmSensor { PM_UNKNOWN, PM_NEXTPM, PM_PROBE_SDS, PM_SDS011 };
static PmSensor pmSensor = PM_UNKNOWN;
static uint8_t pmFailStreak = 0;
static const uint8_t PM_REDETECT_AFTER = 3;  // fenêtres d'envoi muettes avant re-détection
static bool pmUartSds = false;               // config UART courante : false = NextPM, true = SDS011

// Dernier capteur PM détecté, mémorisé en NVS (namespace "pmsensor", clé
// "type") pour qu'un SDS011 soit lu DÈS LE 1ER CYCLE après un redémarrage, au
// lieu de perdre ~1 min à essayer le NextPM (écran « PM ERR » au boot). Seul un
// SDS011 réellement détecté est mémorisé : une carte NextPM n'écrit rien tant
// qu'elle n'a jamais vu de SDS011, et démarre donc exactement comme avant.
// La NVS survit à l'OTA ; on n'écrit qu'au CHANGEMENT de modèle (usure flash).
#define PM_NVS_NONE   0
#define PM_NVS_SDS011 2
static uint8_t pmNvsType = PM_NVS_NONE;

static void pmNvsStore(uint8_t type) {
  if (type == pmNvsType) return;
  Preferences prefs;
  prefs.begin("pmsensor", false);
  prefs.putUChar("type", type);
  prefs.end();
  pmNvsType = type;
}

#define SDS011_BAUD   9600
#define SDS011_PM_MAX 999.9f   // plage datasheet SDS011 : 0-999.9 µg/m³

static const char* pmSensorName(PmSensor s) {
  switch (s) {
    case PM_NEXTPM: return "NextPM";
    case PM_SDS011: return "SDS011";
    default:        return "?";
  }
}

static void pmUartSetSds(bool sds) {
  if (sds == pmUartSds) return;
  if (sds) {
    nextpmSerial.begin(SDS011_BAUD, SERIAL_8N1, NEXTPM_RX, NEXTPM_TX);
  } else {
    nextpmSerial.begin(NEXTPM_BAUD, SERIAL_8E1, NEXTPM_RX, NEXTPM_TX);
    nextpm.begin(NEXTPM_ADDR, nextpmSerial);
  }
  delay(20);
  while (nextpmSerial.available()) nextpmSerial.read();
  pmUartSds = sds;
}

// Commande SDS011 (19 octets) : AA B4 <13 octets data> FF FF <checksum> AB.
// Checksum = somme des octets data + device id (octets 2 à 16), modulo 256.
static void sdsSendCmd(uint8_t d1, uint8_t d2, uint8_t d3) {
  uint8_t cmd[19] = { 0xAA, 0xB4, d1, d2, d3, 0,0,0,0,0,0,0,0,0,0, 0xFF, 0xFF, 0, 0xAB };
  uint8_t cs = 0;
  for (int i = 2; i <= 16; i++) cs += cmd[i];
  cmd[17] = cs;
  nextpmSerial.write(cmd, sizeof(cmd));
  nextpmSerial.flush();
  delay(30);
}

// Met le SDS011 dans l'état attendu, quel que soit le firmware qui l'a piloté
// avant (sensor.community le laisse en mode « query » + cycles de sommeil) :
// réveil, mode de rapport ACTIF, période de travail CONTINUE. Les deux derniers
// réglages sont mémorisés par le capteur. Les réponses (trames AA C5) sont
// ignorées par le parseur, qui n'accepte que les trames de mesure AA C0.
static void sdsConfigure() {
  sdsSendCmd(0x06, 0x01, 0x01);  // set sleep/work : work
  sdsSendCmd(0x02, 0x01, 0x00);  // set reporting mode : active
  sdsSendCmd(0x08, 0x01, 0x00);  // set working period : continuous
}

// Dépile tout ce que l'UART a reçu et garde la DERNIÈRE trame de mesure valide.
// Non bloquant : à 1 trame/s (10 octets) et un appel toutes les 10 s, le
// buffer RX (256 octets) ne déborde pas ; s'il déborde, on se resynchronise
// sur l'en-tête AA C0. La trame partielle est conservée d'un appel à l'autre.
//   trame : AA C0 PM25L PM25H PM10L PM10H ID1 ID2 CS AB  (valeurs en 0.1 µg/m³)
static uint8_t sdsFrame[10];
static uint8_t sdsLen = 0;

static bool sdsPoll(float* pm25, float* pm10) {
  bool got = false;
  while (nextpmSerial.available()) {
    uint8_t b = (uint8_t)nextpmSerial.read();
    if (sdsLen == 0 && b != 0xAA) continue;
    if (sdsLen == 1 && b != 0xC0) { sdsLen = (b == 0xAA) ? 1 : 0; continue; }
    sdsFrame[sdsLen++] = b;
    if (sdsLen < sizeof(sdsFrame)) continue;
    sdsLen = 0;
    if (sdsFrame[9] != 0xAB) continue;
    uint8_t cs = 0;
    for (int i = 2; i <= 7; i++) cs += sdsFrame[i];
    if (cs != sdsFrame[8]) continue;
    *pm25 = (uint16_t)(sdsFrame[2] | (sdsFrame[3] << 8)) / 10.0f;
    *pm10 = (uint16_t)(sdsFrame[4] | (sdsFrame[5] << 8)) / 10.0f;
    got = true;
  }
  return got;
}

// Échantillon SDS011 (appelé à chaque sensorsSample, et une dernière fois au
// finalize) : accumule la dernière trame valide. Une trame bien formée suffit à
// identifier le capteur, même si sa valeur est hors plage.
static void sdsSample() {
  float pm25, pm10;
  if (!sdsPoll(&pm25, &pm10)) return;
  if (pmSensor == PM_PROBE_SDS) {
    pmSensor = PM_SDS011;
    pmFailStreak = 0;
    Logger.println("[PM] Capteur PM detecte: SDS011 (PM2.5/PM10, pas de PM1)");
    pmNvsStore(PM_NVS_SDS011);
  }
  if (pm25 > SDS011_PM_MAX || pm10 > SDS011_PM_MAX) {
    Logger.printf("[SDS011] Valeurs aberrantes: PM2.5=%.1f PM10=%.1f — rejetees\n", pm25, pm10);
    return;
  }
  accum.pm25 += pm25;
  accum.pm10 += pm10;
  accum.sds_n++;
  Logger.printf("[SDS011] PM2.5: %.1f ug/m3  PM10: %.1f ug/m3\n", pm25, pm10);
}

// Lecture PM de fin de fenêtre. Écrit data.pm* / pm_ok / pm1_ok / npmStatus.
static void readPM() {
  // 1) Fenêtre écoulée en mode SDS011 (ou en sonde SDS011)
  if (pmSensor == PM_SDS011 || pmSensor == PM_PROBE_SDS) {
    sdsSample();   // trames arrivées depuis le dernier échantillon
    if (accum.sds_n > 0) {
      data.pm25 = accum.pm25 / accum.sds_n;
      data.pm10 = accum.pm10 / accum.sds_n;
      data.pm1 = 0;
      data.pm_ok = true;
      data.pm1_ok = false;          // le SDS011 ne mesure pas le PM1
      data.npmStatus = 0x00;        // nominal (registre NextPM sans objet)
      pmFailStreak = 0;
      Logger.printf("[SDS011] Moyenne fenetre (%u ech.): PM2.5=%.1f PM10=%.1f ug/m3\n\n",
                    (unsigned)accum.sds_n, data.pm25, data.pm10);
      return;
    }
    data.pm_ok = false;
    data.pm1_ok = false;
    data.npmStatus = 0xFF;
    if (pmSensor == PM_SDS011 && ++pmFailStreak < PM_REDETECT_AFTER) {
      Logger.printf("[SDS011] Aucune trame sur la fenetre (x%u)\n\n", pmFailStreak);
      return;
    }
    if (pmSensor == PM_SDS011)
      Logger.printf("[SDS011] muet x%u — re-detection\n", pmFailStreak);
    // Sonde SDS011 sans réponse (ou SDS011 perdu) : retour au NextPM, essai immédiat.
    pmSensor = PM_UNKNOWN;
    pmFailStreak = 0;
    pmUartSetSds(false);
  }

  // 2) NextPM (connu ou à détecter)
  readNextPM();
  data.pm1_ok = data.pm_ok;
  bool npmResponded = (data.npmStatus != 0xFF);
  if (npmResponded) {
    if (pmSensor != PM_NEXTPM) Logger.println("[PM] Capteur PM detecte: NextPM\n");
    pmNvsStore(PM_NVS_NONE);   // SDS011 remplacé par un NextPM : on oublie le SDS011
    pmSensor = PM_NEXTPM;
    pmFailStreak = 0;
    return;
  }
  if (pmSensor == PM_NEXTPM && ++pmFailStreak < PM_REDETECT_AFTER) return;

  // 3) Rien sur le Modbus : on écoute un éventuel SDS011 pendant la fenêtre suivante.
  if (pmSensor == PM_NEXTPM) Logger.printf("[NextPM] muet x%u — re-detection\n", pmFailStreak);
  Logger.println("[PM] NextPM muet — essai SDS011 (9600 8N1) sur la fenetre suivante\n");
  pmUartSetSds(true);
  sdsLen = 0;
  sdsConfigure();
  pmSensor = PM_PROBE_SDS;
  pmFailStreak = 0;
}

// ── CO2 : MH-Z19 ↔ SenseAir S8/S88 ─────────────────────────────────────────
// Les deux capteurs partagent le MÊME UART (mhzSerial, 9600 8N1) : un seul
// connecteur CO2 sur la carte. Les en-têtes diffèrent (MH-Z19 commence ses
// trames par 0xFF, la SenseAir répond en Modbus avec l'adresse 0xFE) et on
// draine le RX avant chaque commande : aucune diaphonie.
//
// La détection est ENTIÈREMENT automatique (aucun réglage, aucun flag de
// compilation, cf. config.h) : on sonde les deux protocoles, on mémorise le
// gagnant dans `co2Sensor`, et après CO2_REDETECT_AFTER échecs consécutifs on
// repart en re-détection — ce qui couvre aussi le hot-swap d'un capteur.
enum Co2Sensor { CO2_UNKNOWN, CO2_MHZ19, CO2_S88 };
static Co2Sensor co2Sensor = CO2_UNKNOWN;
static uint8_t co2FailStreak = 0;
static const uint8_t CO2_REDETECT_AFTER = 3;  // échecs consécutifs avant re-détection (hot-swap)

// Compteurs d'anomalies consécutives, uniquement pour espacer les logs : le
// buffer ne garde que 200 lignes, une sonde en défaut permanent la remplirait
// en quelques minutes et effacerait tout le reste du diagnostic. Ils
// n'influencent NI la validité d'une mesure NI la re-détection.
static uint16_t co2DriftStreak = 0;   // lectures consécutives sous CO2_DRIFT_WARN
static uint16_t co2OorStreak   = 0;   // lectures consécutives hors plage
static const uint16_t CO2_LOG_EVERY = 30;  // ~5 min a 1 echantillon / 10 s

// Résultat d'une tentative de lecture. On sépare ce que le capteur DIT (une
// trame bien formée = capteur présent et vivant) de ce que VAUT la mesure
// qu'elle transporte. Jusqu'en 0.6.0 les deux étaient confondus dans un bool :
// une valeur jugée aberrante remontait comme « capteur muet », ce qui armait le
// compteur d'échecs, déclenchait la re-détection hot-swap et faisait disparaître
// le modèle détecté de l'UI — alors que la sonde répondait parfaitement.
enum Co2Read {
  CO2_READ_SILENT,        // pas de trame, ou trame invalide (CRC/en-tête) -> capteur muet
  CO2_READ_WARMUP,        // trame valide, 0 ppm -> capteur présent, pas encore de mesure
  CO2_READ_OUT_OF_RANGE,  // trame valide, valeur hors plage capteur -> mesure rejetée
  CO2_READ_OK,            // trame valide, mesure exploitable
};

static const char* co2SensorName(Co2Sensor s) {
  switch (s) {
    case CO2_MHZ19: return "MH-Z19";
    case CO2_S88:   return "SenseAir S8/S88";
    default:        return "?";
  }
}

// CRC-16 Modbus RTU (poly 0xA001), octets de poids faible en premier.
static uint16_t modbusCrc16(const uint8_t* buf, uint8_t len) {
  uint16_t crc = 0xFFFF;
  for (uint8_t i = 0; i < len; i++) {
    crc ^= buf[i];
    for (uint8_t b = 0; b < 8; b++)
      crc = (crc & 1) ? ((crc >> 1) ^ 0xA001) : (crc >> 1);
  }
  return crc;
}

// Classe une valeur déjà extraite d'une trame valide. *out est TOUJOURS
// renseigné, y compris hors plage, pour que l'appelant puisse la logger : une
// valeur rejetée en silence est un diagnostic perdu.
static Co2Read classifyCo2(int co2, int* out) {
  *out = co2;
  if (co2 == 0)                       return CO2_READ_WARMUP;
  if (co2 < CO2_MIN || co2 > CO2_MAX) return CO2_READ_OUT_OF_RANGE;
  return CO2_READ_OK;
}

// Tente une lecture MH-Z19 (lib WifWaf). getCO2() lit par défaut la valeur
// « unlimited » (commande 0x85 = mesure AVANT l'écrêtage à 400 ppm du firmware
// Winsen), d'où un plancher à CO2_MIN et non à 400 — cf. le bloc CO2_MIN.
// errorCode couvre TIMEOUT / CRC / MATCH / FILTER : tout ce qui n'est pas
// RESULT_OK signifie qu'aucune trame exploitable n'est arrivée.
static Co2Read mhz19TryRead(int* out) {
  int co2 = mhz19.getCO2();
  if (mhz19.errorCode != RESULT_OK) return CO2_READ_SILENT;
  return classifyCo2(co2, out);
}

// ── SenseAir S8/S88 : Modbus RTU (doc Senseair TDE2067 « Modbus on S8 ») ────
// Adresse 0xFE = « any sensor » : la sonde répond quelle que soit son adresse
// individuelle, on n'a donc pas besoin de la connaître.
#define S88_ADDR      0xFE
#define S88_IR_STATUS 0x0000  // IR1 « meter status » : 0x0000 = capteur sain
#define S88_IR_CO2    0x0003  // IR4 CO2 filtré et compensé, en ppm

// Bits du meter status (IR1). Seul OUT_OF_RANGE se ré-arme tout seul au retour
// en plage ; tous les autres restent levés jusqu'à un power-cycle. C'est CE
// registre qui dit si la sonde est réellement en panne — à ne pas confondre
// avec une simple dérive de baseline, qui elle ne lève aucun bit.
#define S88_ERR_FATAL        0x0001
#define S88_ERR_OFFSET_REG   0x0002
#define S88_ERR_ALGORITHM    0x0004
#define S88_ERR_OUTPUT       0x0008
#define S88_ERR_SELF_DIAG    0x0010
#define S88_ERR_OUT_OF_RANGE 0x0020
#define S88_ERR_MEMORY       0x0040

// Lit UN registre d'entrée (fonction 0x04) sur la SenseAir.
//   émis    : [0xFE 0x04 regHi regLo 0x00 0x01 crcLo crcHi]  (8 octets)
//   attendu : [0xFE 0x04 0x02 valHi valLo crcLo crcHi]       (7 octets)
// Le CRC est calculé ici au lieu d'être codé en dur : une seule fonction sert
// désormais le CO2 et le status.
static bool s88ReadInputReg(uint16_t reg, uint16_t* out) {
  uint8_t cmd[8] = { S88_ADDR, 0x04, (uint8_t)(reg >> 8), (uint8_t)(reg & 0xFF), 0x00, 0x01, 0, 0 };
  uint16_t ccrc = modbusCrc16(cmd, 6);
  cmd[6] = (uint8_t)(ccrc & 0xFF);
  cmd[7] = (uint8_t)(ccrc >> 8);

  while (mhzSerial.available()) mhzSerial.read();   // draine le RX (vieilles trames)
  mhzSerial.write(cmd, sizeof(cmd));
  mhzSerial.flush();

  uint8_t resp[7];
  int n = 0;
  unsigned long t0 = millis();
  while (n < (int)sizeof(resp) && millis() - t0 < 250) {
    if (mhzSerial.available()) resp[n++] = mhzSerial.read();
  }
  if (n < (int)sizeof(resp)) return false;                 // pas de réponse complète
  // En-tête : filtre aussi les trames d'exception Modbus (fonction | 0x80),
  // notamment celles que la SenseAir renvoie aux commandes MH-Z19 de détection.
  if (resp[0] != S88_ADDR || resp[1] != 0x04 || resp[2] != 0x02) return false;

  uint16_t crc = modbusCrc16(resp, 5);                     // CRC sur addr+func+len+data
  if ((uint8_t)(crc & 0xFF) != resp[5] || (uint8_t)(crc >> 8) != resp[6]) return false;

  *out = (uint16_t)((resp[3] << 8) | resp[4]);
  return true;
}

// Tente une lecture CO2 SenseAir. Le registre est signé : une valeur négative
// (sonde en défaut) doit sortir comme telle et non comme ~65000 ppm.
static Co2Read s88TryRead(int* out) {
  uint16_t raw;
  if (!s88ReadInputReg(S88_IR_CO2, &raw)) return CO2_READ_SILENT;
  return classifyCo2((int)(int16_t)raw, out);
}

// Trace le meter status de la SenseAir. Appelé quand quelque chose cloche, pour
// que les logs distinguent « sonde HS » de « sonde qui a juste dérivé ».
static void s88LogStatus() {
  uint16_t st;
  if (!s88ReadInputReg(S88_IR_STATUS, &st)) {
    Logger.println("  Status SenseAir illisible (pas de reponse)");
    return;
  }
  if (st == 0) {
    Logger.println("  Status SenseAir: 0x0000 — capteur sain (donc calibration, pas panne)");
    return;
  }
  Logger.printf("  Status SenseAir: 0x%04X\n", st);
  if (st & S88_ERR_FATAL)        Logger.println("    -> FATAL_ERROR");
  if (st & S88_ERR_OFFSET_REG)   Logger.println("    -> OFFSET_REGULATION_ERROR");
  if (st & S88_ERR_ALGORITHM)    Logger.println("    -> ALGORITHM_ERROR");
  if (st & S88_ERR_OUTPUT)       Logger.println("    -> OUTPUT_ERROR");
  if (st & S88_ERR_SELF_DIAG)    Logger.println("    -> SELF_DIAGNOSTICS_ERROR");
  if (st & S88_ERR_OUT_OF_RANGE) Logger.println("    -> OUT_OF_RANGE (se re-arme au retour en plage)");
  if (st & S88_ERR_MEMORY)       Logger.println("    -> MEMORY_ERROR");
}

// Lit le CO2 du capteur détecté (ou sonde les deux si type inconnu) et écrit
// data.co2 / data.co2_ok. Mémorise le type pour ne pas re-sonder à chaque fois ;
// après CO2_REDETECT_AFTER échecs d'affilée, repasse en re-détection (hot-swap).
static void readCO2() {
  Logger.println("[CO2] Reading...");

  int co2 = 0;
  Co2Read r;

  if (co2Sensor == CO2_MHZ19) {
    r = mhz19TryRead(&co2);
  } else if (co2Sensor == CO2_S88) {
    r = s88TryRead(&co2);
  } else {
    // Type encore inconnu : on sonde le MH-Z19 d'abord (le plus courant), puis
    // la SenseAir. Une trame BIEN FORMÉE suffit à identifier le modèle, même si
    // la mesure qu'elle porte est inexploitable (chauffe, dérive) : sinon une
    // sonde branchée mais encore en warm-up resterait « non détectée ».
    r = mhz19TryRead(&co2);
    if (r != CO2_READ_SILENT) {
      co2Sensor = CO2_MHZ19;
    } else {
      r = s88TryRead(&co2);
      if (r != CO2_READ_SILENT) co2Sensor = CO2_S88;
    }
    if (co2Sensor != CO2_UNKNOWN) {
      Logger.printf("  Capteur CO2 detecte: %s\n", co2SensorName(co2Sensor));
      if (co2Sensor == CO2_S88) s88LogStatus();   // état de santé à la détection
    }
  }

  data.co2_ok = false;

  switch (r) {
    case CO2_READ_OK: {
      data.co2 = co2;
      data.co2_ok = true;
      co2FailStreak = 0;
      Logger.printf("  CO2 (%s): %d ppm\n", co2SensorName(co2Sensor), co2);
      co2OorStreak = 0;

      // Dérive de baseline : la mesure part quand même au serveur (c'est une
      // donnée, pas une panne), mais on la signale — au 1er échantillon
      // concerné, puis toutes les CO2_LOG_EVERY lectures.
      if (co2 < CO2_DRIFT_WARN) {
        if (co2DriftStreak % CO2_LOG_EVERY == 0) {
          Logger.printf("  ATTENTION: %d ppm sous le fond atmospherique (~420 ppm) — "
                        "baseline derivee. Mesure transmise telle quelle ; exposer la "
                        "sonde a l'air exterieur ou recalibrer.\n", co2);
          if (co2Sensor == CO2_S88) s88LogStatus();
        }
        co2DriftStreak++;
      } else {
        co2DriftStreak = 0;
      }
      break;
    }

    case CO2_READ_WARMUP:
      // Le capteur a répondu : il est présent. Pas de compteur d'échecs, pas de
      // re-détection — simplement pas encore de mesure à publier.
      co2FailStreak = 0;
      co2OorStreak = 0;
      Logger.printf("  %s en chauffe (0 ppm) — pas encore de mesure\n",
                    co2SensorName(co2Sensor));
      break;

    case CO2_READ_OUT_OF_RANGE:
      // Trame valide : le capteur est là, donc pas de re-détection non plus.
      co2FailStreak = 0;
      Logger.printf("  CO2 hors plage: %d ppm (attendu %d-%d) — mesure rejetee\n",
                    co2, CO2_MIN, CO2_MAX);
      if (co2Sensor == CO2_S88 && co2OorStreak % CO2_LOG_EVERY == 0) s88LogStatus();
      co2OorStreak++;
      break;

    case CO2_READ_SILENT:
    default:
      if (co2Sensor != CO2_UNKNOWN && ++co2FailStreak >= CO2_REDETECT_AFTER) {
        Logger.printf("  %s muet x%u — re-detection au prochain cycle\n",
                      co2SensorName(co2Sensor), co2FailStreak);
        co2Sensor = CO2_UNKNOWN;
        co2FailStreak = 0;
      } else {
        Logger.printf("  Pas de mesure CO2 (%s absent ou en warm-up)\n",
                      co2Sensor == CO2_UNKNOWN ? "capteur" : co2SensorName(co2Sensor));
      }
      break;
  }
  Logger.println();
}

static void readBME280() {
  Logger.println("[BME280] Reading...");

  // 1) Ping I2C aux 2 adresses possibles
  uint8_t presentAddr = 0;
  if      (i2cProbe(0x76)) presentAddr = 0x76;
  else if (i2cProbe(0x77)) presentAddr = 0x77;

  if (presentAddr == 0) {
    if (bmeFound) Logger.println("  Capteur perdu (etait present, debranche ?)");
    else          Logger.println("  Capteur absent");
    bmeFound = false;
    bmeAddr = 0;
    data.bme_ok = false;
    Logger.println();
    return;
  }

  // 2) Apparu ou re-apparu : initialiser
  if (!bmeFound || presentAddr != bmeAddr) {
    Logger.printf("  Capteur (re)detecte a 0x%02X, initialisation...\n", presentAddr);
    if (bme.begin(presentAddr)) {
      bmeFound = true;
      bmeAddr = presentAddr;
      bme.setSampling(Adafruit_BME280::MODE_FORCED,
                      Adafruit_BME280::SAMPLING_X1,
                      Adafruit_BME280::SAMPLING_X1,
                      Adafruit_BME280::SAMPLING_X1,
                      Adafruit_BME280::FILTER_OFF);
      Logger.println("  Init OK");
    } else {
      Logger.println("  Init echoue malgre I2C present");
      data.bme_ok = false;
      Logger.println();
      return;
    }
  }

  // 3) Lecture normale
  float temperature = bme.readTemperature();
  float humidity    = bme.readHumidity();
  float pressure    = bme.readPressure() / 100.0;

  if (isnan(temperature) || isnan(pressure)) {
    data.bme_ok = false;
    Logger.println("  Erreur de lecture (NaN)");
    Logger.println();
    return;
  }

  data.temperature = temperature;
  data.humidity    = humidity;
  data.pressure    = pressure;
  data.bme_ok = true;

  Logger.printf("  Temp:     %.1f C\n", temperature);
  Logger.printf("  Humidity: %.1f %%\n", humidity);
  Logger.printf("  Pressure: %.1f hPa\n", pressure);
  Logger.println();
}

static void readCCS811() {
  Logger.println("[CCS811] Reading...");

  // 1) Ping I2C (CCS811 = adresse 0x5A par defaut, 0x5B en option). C'est le
  // "il est là ?" : si ça ACK, le capteur est PRÉSENT et l'UI ne dira jamais
  // "non détecté" — au pire "préchauffage".
  bool present = i2cProbe(0x5A) || i2cProbe(0x5B);

  if (!present) {
    if (ccsFound) Logger.println("  Capteur perdu (etait present, debranche ?)");
    else          Logger.println("  Capteur absent (aucun ACK I2C 0x5A/0x5B)");
    ccsFound = false;
    data.ccs_ok = false;
    data.ccs_state = SENSOR_ABSENT;
    Logger.println();
    return;
  }

  // 2) Apparu : initialiser
  if (!ccsFound) {
    Logger.println("  Capteur (re)detecte, initialisation...");
    if (ccs.begin()) {
      ccsFound = true;
      ccs.setDriveMode(CCS811_DRIVE_MODE_10SEC);
      Logger.println("  Init OK");
    } else {
      // Présent en I2C mais l'appli interne n'est pas prête (APP_VALID) :
      // transitoire au boot, on traite en chauffe plutôt qu'en absence.
      Logger.println("  Init echoue malgre I2C present (APP pas prete ?)");
      data.ccs_ok = false;
      data.ccs_state = SENSOR_WARMING;
      Logger.println();
      return;
    }
  }

  // 3) Présent mais pas encore de mesure (DATA_READY non levé) → on attend
  // le 1er échantillon. Présent en I2C, donc surtout PAS "non détecté".
  if (!ccs.available()) {
    data.ccs_ok = false;
    data.ccs_state = SENSOR_WARMING;
    Logger.println("  Present, donnees pas encore pretes (en attente)");
    Logger.println();
    return;
  }

  // Compensation température/humidité depuis le BME280
  if (data.bme_ok) {
    ccs.setEnvironmentalData(data.humidity, data.temperature);
  }

  if (ccs.readData() == 0) {
    data.tvoc = ccs.getTVOC();
    data.eco2 = ccs.geteCO2();
    data.ccs_ok = true;
    data.ccs_state = SENSOR_OK;   // détecté + mesure fraîche = OK direct
    Logger.printf("  TVOC:  %d ppb\n", data.tvoc);
    Logger.printf("  eCO2:  %d ppm\n", data.eco2);
  } else {
    // Présent mais lecture KO transitoire : on reste en chauffe, pas en absence.
    data.ccs_ok = false;
    data.ccs_state = SENSOR_WARMING;
    Logger.println("  Erreur de lecture (transitoire)");
  }

  Logger.println();
}

// ── SFA40 helpers ──

static uint8_t sfa40Crc(uint8_t d0, uint8_t d1) {
  uint8_t crc = 0xFF;
  uint8_t bytes[] = {d0, d1};
  for (int i = 0; i < 2; i++) {
    crc ^= bytes[i];
    for (int b = 0; b < 8; b++) {
      crc = (crc & 0x80) ? ((crc << 1) ^ 0x31) : (crc << 1);
    }
  }
  return crc;
}

static bool sfa40SendCmd(uint16_t cmd) {
  Wire.beginTransmission(SFA40_ADDR);
  Wire.write((uint8_t)(cmd >> 8));
  Wire.write((uint8_t)(cmd & 0xFF));
  return Wire.endTransmission() == 0;
}

static void readSFA40() {
  Logger.println("[SFA40] Reading...");

  // 1) Ping I2C
  bool present = i2cProbe(SFA40_ADDR);

  if (!present) {
    if (sfa40Found) Logger.println("  Capteur perdu (etait present, debranche ?)");
    else            Logger.println("  Capteur absent");
    sfa40Found = false;
    sfa40Started = false;
    data.sfa40_ok = false;
    Logger.println();
    return;
  }

  // 2) Apparu : initialiser et lancer la mesure
  if (!sfa40Found) {
    Logger.println("  Capteur (re)detecte, initialisation...");
    sfa40SendCmd(0x50D2);  // Stop (reset to known state)
    delay(50);
    sfa40SendCmd(0x00AC);  // Start Measurement
    sfa40Started = true;
    sfa40Found = true;
    Logger.println("  Init OK, mesure demarree (donnees au prochain cycle)");
    Logger.println();
    return;
  }

  // Start measurement if not yet started
  if (!sfa40Started) {
    sfa40SendCmd(0x00AC);  // Start Measurement
    sfa40Started = true;
    Logger.println("  Measurement started, waiting for next cycle");
    Logger.println();
    return;
  }

  // Read measurement data (command 0xE06D, returns 12 bytes)
  if (!sfa40SendCmd(0xE06D)) {
    data.sfa40_ok = false;
    Logger.println("  I2C command failed");
    Logger.println();
    return;
  }

  delay(5);  // sensor needs a short delay before data is ready

  uint8_t buf[12];
  Wire.requestFrom((uint8_t)SFA40_ADDR, (uint8_t)12);
  if (Wire.available() < 12) {
    data.sfa40_ok = false;
    Logger.println("  Not enough data received");
    Logger.println();
    return;
  }
  for (int i = 0; i < 12; i++) buf[i] = Wire.read();

  // Check status byte (byte 10): 0 = data ready
  uint8_t status = buf[10];
  if (status != 0) {
    data.sfa40_ok = false;
    if (status & 0x01) Logger.println("  Sensor warming up...");
    else Logger.printf("  Sensor status: 0x%02X\n", status);
    Logger.println();
    return;
  }

  // Verify CRC for each 2-byte group
  if (sfa40Crc(buf[0], buf[1]) != buf[2] ||
      sfa40Crc(buf[3], buf[4]) != buf[5] ||
      sfa40Crc(buf[6], buf[7]) != buf[8]) {
    data.sfa40_ok = false;
    Logger.println("  CRC error");
    Logger.println();
    return;
  }

  // Parse values
  uint16_t hchoRaw = ((uint16_t)buf[0] << 8) | buf[1];
  data.hcho = hchoRaw / 10.0;
  data.sfa40_ok = true;

  // Humidity and temperature from SFA40 (for logging, not stored — BME280 is primary)
  uint16_t humRaw  = ((uint16_t)buf[3] << 8) | buf[4];
  uint16_t tempRaw = ((uint16_t)buf[6] << 8) | buf[7];
  float sfa40Hum  = 125.0 * (humRaw / 65535.0) - 6.0;
  float sfa40Temp = 175.0 * (tempRaw / 65535.0) - 45.0;

  Logger.printf("  HCHO:     %.1f ppb\n", data.hcho);
  Logger.printf("  Temp (SFA40): %.1f C\n", sfa40Temp);
  Logger.printf("  Hum  (SFA40): %.1f %%\n", sfa40Hum);
  Logger.println();
}

void sensorsInit() {
  const SensorSettings& cfg = settingsGetSensors();

  // UART sensors: always open the port at boot regardless of the toggle's
  // default state. The toggle gates the *read*, not the hardware lifecycle.
  // This is what lets a user re-enable a sensor that started disabled (via
  // its SENSOR_*_DEFAULT or a previous UI toggle-off) and get it working on
  // the next cycle without a reboot — the lazy re-arm in sensorsSample()/
  // sensorsFinalize() just drains the RX buffer and re-binds the library. We never call
  // HardwareSerial::end() (long bug history on ESP32).
  nextpmSerial.begin(NEXTPM_BAUD, SERIAL_8E1, NEXTPM_RX, NEXTPM_TX);
  nextpm.begin(NEXTPM_ADDR, nextpmSerial);
  Logger.println(cfg.npm_enabled ? "NextPM init OK (Modbus RTU)"
                                 : "NextPM init OK (Modbus RTU, disabled — toggle in UI to enable)");
  prevNpmEnabled = cfg.npm_enabled;

  // Capteur PM mémorisé : un SDS011 vu au boot précédent est écouté d'emblée.
  // On part en PM_PROBE_SDS (et non PM_SDS011) : si aucune trame n'arrive sur
  // la 1re fenêtre, readPM() revient au NextPM dans le même cycle, comme pour
  // une détection normale.
  {
    Preferences prefs;
    prefs.begin("pmsensor", true);
    pmNvsType = prefs.getUChar("type", PM_NVS_NONE);
    prefs.end();
  }
  if (cfg.npm_enabled && pmNvsType == PM_NVS_SDS011) {
    pmUartSetSds(true);
    sdsLen = 0;
    sdsConfigure();
    pmSensor = PM_PROBE_SDS;
    Logger.println("PM: SDS011 memorise — ecoute directe (NextPM en repli)");
  }

  // UART CO2 partagé MH-Z19 / SenseAir S8-S88. autoCalibration(false) ne
  // concerne QUE le MH-Z19 (commande propriétaire 0x79) : la SenseAir garde son
  // ABC d'usine (180 h), réglable seulement en Modbus sur HR32 @0x001F.
  mhzSerial.begin(MHZ19_BAUD, SERIAL_8N1, MHZ19_RX, MHZ19_TX);
  mhz19.begin(mhzSerial);
  mhz19.autoCalibration(false);
  Logger.println(cfg.mhz19_enabled
                   ? "CO2 init OK — modele detecte au 1er cycle (MH-Z19 / SenseAir S8-S88)"
                   : "CO2 init OK (disabled — toggle in UI to enable)");
  prevMhzEnabled = cfg.mhz19_enabled;

  Wire.begin(I2C_SDA, I2C_SCL);
  Wire.setClock(100000);

  if (cfg.bme280_enabled) {
    // Tentative de detection au boot — sera reverifiee a chaque cycle de read
    if (bme.begin(0x76)) {
      bmeFound = true;
      bmeAddr = 0x76;
      bme.setSampling(Adafruit_BME280::MODE_FORCED,
                      Adafruit_BME280::SAMPLING_X1,
                      Adafruit_BME280::SAMPLING_X1,
                      Adafruit_BME280::SAMPLING_X1,
                      Adafruit_BME280::FILTER_OFF);
      Logger.println("BME280 init OK (0x76)");
    } else if (bme.begin(0x77)) {
      bmeFound = true;
      bmeAddr = 0x77;
      bme.setSampling(Adafruit_BME280::MODE_FORCED,
                      Adafruit_BME280::SAMPLING_X1,
                      Adafruit_BME280::SAMPLING_X1,
                      Adafruit_BME280::SAMPLING_X1,
                      Adafruit_BME280::FILTER_OFF);
      Logger.println("BME280 init OK (0x77)");
    } else {
      Logger.println("BME280 not found au boot — sera reverifie chaque cycle");
    }
  } else {
    Logger.println("BME280 disabled");
  }

  if (cfg.ccs811_enabled) {
    if (ccs.begin()) {
      ccsFound = true;
      ccs.setDriveMode(CCS811_DRIVE_MODE_10SEC);
      Logger.println("CCS811 init OK (0x5A)");
    } else {
      Logger.println("CCS811 not found au boot — sera reverifie chaque cycle");
    }
  } else {
    Logger.println("CCS811 disabled");
  }

  if (cfg.sfa40_enabled) {
    if (i2cProbe(SFA40_ADDR)) {
      sfa40Found = true;
      sfa40SendCmd(0x50D2);  // Stop (reset to known state)
      delay(50);
      sfa40SendCmd(0x00AC);  // Start Measurement
      sfa40Started = true;
      Logger.println("SFA40 init OK (0x5D)");
    } else {
      Logger.println("SFA40 not found au boot — sera reverifie chaque cycle");
    }
  } else {
    Logger.println("SFA40 disabled");
  }
}

// On a disabled->enabled UART transition, the sensor has been streaming or
// idling on a line whose RX FIFO we haven't drained for an arbitrary amount
// of time. Read it dry, give it a brief settle window, and re-attach the
// library to the stream (calling begin() again is free — both libs just
// store a Stream* — but it resets any internal state machine).
static void rearmNpmUart() {
  pmUartSetSds(false);
  while (nextpmSerial.available()) nextpmSerial.read();
  delay(80);
  nextpm.begin(NEXTPM_ADDR, nextpmSerial);
  pmSensor = PM_UNKNOWN;     // repart d'une détection vierge (NextPM puis SDS011)
  pmFailStreak = 0;
  accum.pm25 = 0; accum.pm10 = 0; accum.sds_n = 0;
  Logger.println("[PM] Re-enabled at runtime");
}

static void rearmMhzUart() {
  while (mhzSerial.available()) mhzSerial.read();
  delay(80);
  mhz19.begin(mhzSerial);
  mhz19.autoCalibration(false);
  co2Sensor = CO2_UNKNOWN;   // repart d'une détection vierge
  co2FailStreak = 0;
  co2DriftStreak = 0;        // ré-armer aussi les compteurs de log
  co2OorStreak = 0;
  Logger.println("[CO2] UART re-arme");
}

// Lit les capteurs "spot" (CO2, T/H/P, COV/eCO2, HCHO) et accumule chaque
// lecture valide dans `accum`. Appelé toutes les SENSOR_SAMPLE_INTERVAL.
// Les PM (NextPM) ne sont PAS lus ici : leur moyenne 1 min vient du capteur et
// est lue une fois par envoi dans sensorsFinalize().
//
// L'ordre BME280 -> CCS811 est conservé : readCCS811() utilise la temp/hum du
// BME280 (data.bme_ok) pour la compensation environnementale.
void sensorsSample() {
  const SensorSettings& cfg = settingsGetSensors();

  // SDS011 : échantillonné comme un capteur "spot" (le NextPM, lui, est lu au
  // finalize). Rien à faire tant que le port est en mode NextPM.
  if (cfg.npm_enabled && prevNpmEnabled &&
      (pmSensor == PM_SDS011 || pmSensor == PM_PROBE_SDS)) {
    sdsSample();
  }

  if (cfg.mhz19_enabled) {
    if (!prevMhzEnabled) rearmMhzUart();
    readCO2();
    if (data.co2_ok) { accum.co2 += data.co2; accum.co2_n++; }
  }
  prevMhzEnabled = cfg.mhz19_enabled;

  if (cfg.bme280_enabled) {
    readBME280();
    if (data.bme_ok) {
      accum.temp  += data.temperature;
      accum.hum   += data.humidity;
      accum.press += data.pressure;
      accum.bme_n++;
    }
  }

  if (cfg.ccs811_enabled) {
    readCCS811();
    if (data.ccs_ok) {
      accum.tvoc += data.tvoc;
      accum.eco2 += data.eco2;
      accum.ccs_n++;
    }
  }

  if (cfg.sfa40_enabled) {
    readSFA40();
    if (data.sfa40_ok) { accum.hcho += data.hcho; accum.sfa_n++; }
  }
}

// Lit les PM (registre 1 min du NextPM, ou moyenne des trames SDS011), calcule la moyenne des échantillons
// "spot" accumulés depuis le dernier envoi, publie le snapshot dans `published`
// puis remet les accumulateurs à zéro. Appelé à chaque DATA_SEND_INTERVAL.
//
// Politique d'erreur (plus robuste que ModuleAir-Next-Gen, qui exigeait un
// nombre EXACT d'échantillons) : on publie la moyenne dès qu'AU MOINS UN
// échantillon valide a été collecté ; si zéro (capteur absent, désactivé, ou
// en warm-up toute la fenêtre), le flag _ok passe à false.
void sensorsFinalize() {
  const SensorSettings& cfg = settingsGetSensors();

  // ── PM : lecture unique du NextPM (registre _1MIN = moyenne capteur) ──
  if (cfg.npm_enabled) {
    if (!prevNpmEnabled) rearmNpmUart();
    readPM();
  } else {
    data.pm_ok = false;
    data.pm1_ok = false;
  }
  prevNpmEnabled = cfg.npm_enabled;

  // Recopie l'état PM tel quel (aucune moyenne firmware sur les PM).
  published.pm1       = data.pm1;
  published.pm25      = data.pm25;
  published.pm10      = data.pm10;
  published.npmStatus = data.npmStatus;
  published.pm_ok     = data.pm_ok;
  published.pm1_ok    = data.pm1_ok;

  // ── CO2 (MH-Z19) ──
  if (accum.co2_n > 0) {
    published.co2 = avgRoundI(accum.co2, accum.co2_n);
    published.co2_ok = true;
  } else {
    published.co2_ok = false;
  }

  // ── BME280 (température / humidité / pression) ──
  if (accum.bme_n > 0) {
    published.temperature = accum.temp  / accum.bme_n;
    published.humidity    = accum.hum   / accum.bme_n;
    published.pressure    = accum.press / accum.bme_n;
    published.bme_ok = true;
  } else {
    published.bme_ok = false;
  }

  // ── COV / eCO2 (CCS811) ──
  if (accum.ccs_n > 0) {
    published.tvoc = avgRoundI(accum.tvoc, accum.ccs_n);
    published.eco2 = avgRoundI(accum.eco2, accum.ccs_n);
    published.ccs_ok = true;
  } else {
    published.ccs_ok = false;
  }
  // L'état présence/chauffe est INSTANTANÉ (dernière lecture), pas moyenné :
  // l'UI veut savoir si le capteur répond MAINTENANT en I2C, pour ne pas crier
  // "non détecté" pendant la chauffe ni après un débranchement en fin de fenêtre.
  published.ccs_state = data.ccs_state;

  // ── Formaldéhyde (SFA40) ──
  if (accum.sfa_n > 0) {
    published.hcho = accum.hcho / accum.sfa_n;
    published.sfa40_ok = true;
  } else {
    published.sfa40_ok = false;
  }

  published.lastReadTime = millis();

  Logger.printf("[Sensors] Snapshot publie (echantillons/fenetre): "
                "CO2=%u BME=%u CCS=%u SFA=%u\n",
                (unsigned)accum.co2_n, (unsigned)accum.bme_n,
                (unsigned)accum.ccs_n, (unsigned)accum.sfa_n);

  accumReset();
}

// Quel capteur CO2 répond RÉELLEMENT en ce moment (résultat de détection, pas
// le réglage). Renvoie NULL tant que rien n'a répondu — l'UI web s'en sert pour
// afficher ce que le mode "Auto" a effectivement trouvé.
const char* sensorsGetPmSensorName() {
  return (pmSensor == PM_NEXTPM || pmSensor == PM_SDS011) ? pmSensorName(pmSensor) : NULL;
}

const char* sensorsGetCo2SensorName() {
  return co2Sensor == CO2_UNKNOWN ? NULL : co2SensorName(co2Sensor);
}

bool sensorsCo2DetectedIsS88() { return co2Sensor == CO2_S88; }

const SensorData& sensorsGetData() {
  return published;
}
