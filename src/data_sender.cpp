#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Preferences.h>
#include "config.h"
#include "sensors.h"
#include "data_sender.h"
#include "logger.h"
#include "settings.h"
#include "network_monitor.h"

// Vérifie l'accès internet en résolvant un DNS fiable
static bool checkInternetAccess() {
  IPAddress ip;
  if (WiFi.hostByName("clients3.google.com", ip)) {
    Logger.printf("[Net] Internet OK (DNS resolved: %s)\n", ip.toString().c_str());
    return true;
  }
  Logger.println("[Net] WiFi connecte mais pas d'acces internet (DNS failed)");
  return false;
}

// ── Activation AtmoSud : propriete intrinseque du capteur (write-once) ──────
// Le stamp NVS (namespace "atmosud", cle "stamped") est ecrit UNIQUEMENT par :
//   - le binaire de provisioning usine (-DFACTORY_ATMOSUD=1, env atmosud_provision)
//   - la migration de l'ancien flag togglable "server/atmosud" == 1 (capteurs
//     AtmoSud deployes avant l'architecture write-once)
// Les binaires standards (y compris pousses en OTA) ne font que le LIRE :
// impossible qu'une OTA transforme un capteur AirCarto-seul en capteur
// AtmoSud (pas d'allowlist), et aucun toggle UI n'existe pour le modifier.
// Basculer un capteur deja deploye = reflash USB avec atmosud_provision.

static bool readAtmosudStamp() {
  Preferences prefs;
  prefs.begin("atmosud", true);
  bool stamped = prefs.getBool("stamped", false);
  prefs.end();
  return stamped;
}

static void writeAtmosudStamp() {
  Preferences prefs;
  prefs.begin("atmosud", false);
  prefs.putBool("stamped", true);
  prefs.end();
}

void dataSenderInit() {
#ifdef FACTORY_ATMOSUD
  // Binaire de provisioning : stamp au 1er boot, idempotent ensuite.
  if (!readAtmosudStamp()) {
    writeAtmosudStamp();
    Logger.println("[Data] provisioning AtmoSud -> NVS stamp ecrit");
  } else {
    Logger.println("[Data] provisioning AtmoSud -> NVS stamp deja present");
  }
#endif

  // Migration de l'ancienne architecture (flag NVS togglable, defaut de build
  // grave au 1er boot) : un capteur dont l'ancien flag dit "j'envoie a AtmoSud"
  // recoit le stamp definitif. L'ancienne cle est laissee intacte (inoffensive,
  // et garde le comportement correct en cas de rollback vers un vieux firmware).
  if (!readAtmosudStamp()) {
    Preferences prefs;
    prefs.begin("server", true);
    uint8_t legacy = prefs.getUChar("atmosud", 0xFF);  // 0xFF = cle absente
    prefs.end();
    if (legacy == 1) {
      writeAtmosudStamp();
      Logger.println("[Data] migration ancien flag AtmoSud -> NVS stamp ecrit");
    }
  }
}

#ifdef ATMOSUD_SERVER_URL

bool dataSenderIsAtmosudDevice() {
  // Cache : le stamp ne change pas en cours de vie.
  static int cached = -1;
  if (cached < 0) {
    cached = readAtmosudStamp() ? 1 : 0;
    Logger.printf("[Data] envoi AtmoSud : %s (stamp NVS)\n",
                  cached ? "ACTIF" : "inactif");
  }
  return cached == 1;
}

// ── Envoi AtmoSud (MicroSpot) ───────────────────────────────────────────────
// Reproduit trait pour trait le comportement de ModuleAir-Next-Gen :
//   - identifiant "moduleairid" = chip id court (16 bits hauts de l'eFuse MAC,
//     en hexa) — exactement comme esp_chipid dans Next-Gen
//   - payload au format "sensordatavalues" (paires value_type / value)
//   - mêmes value_type que ceux attendus par l'API AtmoSud
//   - headers Content-Type + X-Sensor + User-Agent identiques
// Compile uniquement si secrets.ini fournit ATMOSUD_SERVER_URL ; gate par
// capteur via dataSenderIsAtmosudDevice() (cf. dataSenderSend plus bas).
static void atmosudSend(const SensorData& d) {
  // Identifiant COMPLET, majuscules (ex. "B47E84455F34") : c'est l'esp_chipid
  // de l'ancien firmware V2.1, donc l'UID sous lequel MicroSpot connaît le
  // capteur. Ne PAS le tronquer : jusqu'en 0.7.1 seuls les 16 bits de poids
  // fort partaient ("b47e"), et MicroSpot créait un second appareil.
  const String& chipid = deviceId;

  String payload = "{\"moduleairid\": \"";
  payload += chipid;
  payload += "\", \"software_version\": \"" ATMOSUD_SOFTWARE_VERSION "\", \"sensordatavalues\":[";

  bool first = true;
  auto add = [&](const char* type, const String& val) {
    if (!first) payload += ",";
    payload += "{\"value_type\":\"";
    payload += type;
    payload += "\",\"value\":\"";
    payload += val;
    payload += "\"}";
    first = false;
  };

  // Particules fines (NextPM) — mêmes clés que Next-Gen
  if (d.pm_ok) {
    if (d.pm1_ok) add("NPM_P0", String(d.pm1, 2));   // PM1 (absent avec un SDS011)
    add("NPM_P1", String(d.pm10, 2));  // PM10
    add("NPM_P2", String(d.pm25, 2));  // PM2.5
  }
  // BME280 — pression en Pa (×100) comme l'envoyait Next-Gen
  if (d.bme_ok) {
    add("BME280_temperature", String(d.temperature, 2));
    add("BME280_pressure",    String(d.pressure * 100.0, 2));
    add("BME280_humidity",    String(d.humidity, 2));
  }
  // CO2 (MH-Z19) — la clé reste "MHZ16_CO2", comme dans Next-Gen
  if (d.co2_ok) {
    add("MHZ16_CO2", String(d.co2));
  }
  // COV (CCS811)
  if (d.ccs_ok) {
    add("CCS811_VOC", String(d.tvoc));
  }
  // Qualité du signal WiFi (footer Next-Gen)
  add("signal", String(WiFi.RSSI()));

  payload += "]}";

  // Jamais le token dans les logs : ils sont lisibles sans authentification
  // sur la page /logs de l'interface web. On n'affiche que l'URL sans sa query.
  {
    String shownUrl = ATMOSUD_SERVER_URL;
    int q = shownUrl.indexOf('?');
    if (q >= 0) shownUrl = shownUrl.substring(0, q);
    Logger.println("[AtmoSud] POST " + shownUrl);
  }
  Logger.println("[AtmoSud] " + payload);

  WiFiClientSecure secClient;
  secClient.setInsecure();
  HTTPClient https;
  https.setTimeout(20000);
  https.setUserAgent(String(ATMOSUD_SOFTWARE_VERSION) + "/" + chipid);
  https.setReuse(false);
  https.begin(secClient, ATMOSUD_SERVER_URL);
  https.addHeader("Content-Type", "application/json");
  https.addHeader("X-Sensor", String("esp32-") + chipid);

  unsigned long t0 = millis();
  int httpCode = https.POST(payload);
  float duration = (millis() - t0) / 1000.0;

  if (httpCode > 0) {
    Logger.printf("[AtmoSud] HTTP %d (%.1fs) - %s\n", httpCode, duration, https.getString().c_str());
    if (httpCode >= 200 && httpCode < 300) {
      Logger.println("[AtmoSud] Envoi reussi");
    } else {
      Logger.println("[AtmoSud] Reponse serveur non-OK");
    }
  } else {
    Logger.printf("[AtmoSud] Echec (%.1fs): %s\n", duration, https.errorToString(httpCode).c_str());
  }

  https.end();
}

#endif  // ATMOSUD_SERVER_URL

SendResult dataSenderSend() {
  const SensorData& d = sensorsGetData();

  // Ne pas envoyer si aucune mesure n'a été faite
  if (d.lastReadTime == 0) {
    Logger.println("[AirCarto] Pas encore de donnees a envoyer");
    return SEND_OK;
  }

  // Vérifier la connectivité internet avant d'envoyer
  if (!checkInternetAccess()) {
    return SEND_NO_INTERNET;
  }

  // Parser la version firmware
  int vMajor = 0, vMinor = 0, vPatch = 0;
  sscanf(FIRMWARE_VERSION, "%d.%d.%d", &vMajor, &vMinor, &vPatch);

  // Construire le JSON
  String json = "{";
  json += "\"device_id\":\"" + deviceId + "\"";
  json += ",\"signal_quality\":" + String(WiFi.RSSI());
  json += ",\"signal_quality_unit\":\"" + String(WiFi.RSSI()) + " dB\"";
  json += ",\"version\":1";
  json += ",\"version_major\":" + String(vMajor);
  json += ",\"version_minor\":" + String(vMinor);
  json += ",\"version_patch\":" + String(vPatch);

  // Particules fines (NextPM, ou SDS011 : PM2.5/PM10 seulement, pas de PM1)
  if (d.pm_ok) {
    if (d.pm1_ok) {
      json += ",\"ISO_68\":" + String(d.pm1, 1);
      json += ",\"ISO_68_unit\":\"" + String(d.pm1, 1) + " ugm3\"";
    }
    json += ",\"ISO_39\":" + String(d.pm25, 1);
    json += ",\"ISO_39_unit\":\"" + String(d.pm25, 1) + " ugm3\"";
    json += ",\"ISO_24\":" + String(d.pm10, 1);
    json += ",\"ISO_24_unit\":\"" + String(d.pm10, 1) + " ugm3\"";
  }

  // Température, humidité, pression (BME280)
  if (d.bme_ok) {
    json += ",\"ISO_54\":" + String(d.temperature, 1);
    json += ",\"ISO_54_unit\":\"" + String(d.temperature, 1) + " °C\"";
    json += ",\"ISO_55\":" + String(d.humidity, 1);
    json += ",\"ISO_55_unit\":\"" + String(d.humidity, 1) + " %\"";
    json += ",\"ISO_53\":" + String(d.pressure, 1);
    json += ",\"ISO_53_unit\":\"" + String(d.pressure, 1) + " hPa\"";
  }

  // CO2 (MH-Z19)
  if (d.co2_ok) {
    json += ",\"ISO_17\":" + String(d.co2);
    json += ",\"ISO_17_unit\":\"" + String(d.co2) + " ppm\"";
  }

  // COV (CCS811)
  if (d.ccs_ok) {
    json += ",\"ISO_100\":" + String(d.tvoc);
    json += ",\"ISO_100_unit\":\"" + String(d.tvoc) + " ppb\"";
    json += ",\"ISO_101\":" + String(d.eco2);
    json += ",\"ISO_101_unit\":\"" + String(d.eco2) + " ppm\"";
  }

  // Formaldéhyde (SFA40)
  if (d.sfa40_ok) {
    json += ",\"ISO_VB\":" + String(d.hcho, 1);
    json += ",\"ISO_VB_unit\":\"" + String(d.hcho, 1) + " ppb\"";
  }

  // error_flags (bitmask, cf. aircarto-protocols/formats/json-payload.md)
  // Le ModuleAir n'a que 3 bits applicables : BME280, NextPM, CO2.
  // Les bits 0/1 (RTC), 4 (ENVEA), 5 (NOISE), 6 (MPPT) restent a 0 car le
  // ModuleAir n'embarque pas ces capteurs — on ne doit PAS les detourner.
  // CCS811 (TVOC) et SFA40 (HCHO) n'ont pas de bit dedie dans le protocole :
  // leur absence est implicite (pas de champ ISO correspondant dans le JSON).
  //
  // Un capteur volontairement desactive par l'utilisateur (toggle web) ne
  // doit PAS lever son bit d'erreur : ce n'est pas une panne, c'est un choix.
  // On gate donc chaque bit sur (enabled && !ok).
  const SensorSettings& cfg = settingsGetSensors();
  uint8_t errorFlags = 0;
  if (cfg.bme280_enabled && !d.bme_ok) errorFlags |= 0x04;  // Bit 2 = BME280_ERROR
  if (cfg.npm_enabled    && !d.pm_ok)  errorFlags |= 0x08;  // Bit 3 = NPM_ERROR
  if (cfg.mhz19_enabled  && !d.co2_ok) errorFlags |= 0x80;  // Bit 7 = CO2_ERROR (MH-Z19 sur ModuleAir)
  json += ",\"error_flags\":" + String(errorFlags);

  // npm_status (registre statut NextPM)
  json += ",\"npm_status\":" + String(d.npmStatus);

  // device_status (bitmask)
  uint8_t deviceStatus = 0;
  deviceStatus |= 0x02;  // Bit 1 = WIFI_CONNECTED (toujours vrai ici, on envoie que si connecté)
  if (millis() < 300000) deviceStatus |= 0x80;  // Bit 7 = BOOT_RECENT (uptime < 5 min)
  json += ",\"device_status\":" + String(deviceStatus);

  json += "}";

  Logger.println("[AirCarto] POST " + String(DATA_SERVER_URL));
  Logger.println("[AirCarto] " + json);

  SendResult result = SEND_SERVER_DOWN;

  // Le client TLS AirCarto vit dans son propre bloc, avec setReuse(false) :
  // il doit etre ENTIEREMENT libere avant l'envoi AtmoSud. Deux pieges sinon
  // (perdus au portage depuis Next-Gen, qui faisait setReuse(false)) :
  // HTTPClient a _reuse=true par defaut, donc end() garde la session TLS
  // OUVERTE en keep-alive (~45 Ko de buffers mbedtls retenus par secClient) ;
  // et secClient au scope de la fonction n'etait detruit qu'APRES
  // atmosudSend(). Cumules, le handshake AtmoSud reclamait un 2e contexte TLS
  // contigu pendant que le 1er vivait encore -> "SSL - Memory allocation
  // failed", puis fuite mbedtls a chaque handshake rate (arduino-esp32 #5781)
  // jusqu'a etrangler le DNS et le WiFi (beacon timeout).
  {
    WiFiClientSecure secClient;
    secClient.setInsecure();
    HTTPClient http;
    http.setReuse(false);
    http.begin(secClient, DATA_SERVER_URL);
    http.addHeader("Content-Type", "application/json");
    const char* headerKeys[] = {"Date"};
    http.collectHeaders(headerKeys, 1);
    http.setTimeout(10000);

    unsigned long t0 = millis();
    int httpCode = http.POST(json);
    float duration = (millis() - t0) / 1000.0;

    if (httpCode > 0) {
      Logger.printf("[AirCarto] HTTP %d (%.1fs) - %s\n", httpCode, duration, http.getString().c_str());
      String serverDate = http.header("Date");
      if (serverDate.length() > 0) {
        Logger.printf("[AirCarto] Server time: %s\n", serverDate.c_str());
      }
      if (httpCode >= 200 && httpCode < 300) {
        result = SEND_OK;
      }
    } else {
      // Etat du tas dans le log d'echec : un code negatif (connexion jamais
      // etablie) avec un plus gros bloc < ~40 Ko trahit un handshake TLS mort
      // par manque de memoire, PAS un probleme reseau (cf. handleCheckUpdate).
      Logger.printf("[AirCarto] Internet OK mais serveur indisponible (%.1fs): %s | heap=%u o, maxBloc=%u o\n",
                    duration, http.errorToString(httpCode).c_str(),
                    ESP.getFreeHeap(), ESP.getMaxAllocHeap());
    }

    http.end();
  }

  if (result == SEND_OK) {
    Logger.println("[AirCarto] Envoi reussi");
  } else {
    Logger.println("[AirCarto] Echec envoi - serveur data.moduleair.fr injoignable");
  }

  // Badge de connectivite : la sonde TCP du network monitor ne voit pas un
  // envoi qui echoue pour une cause interne au module — on lui remonte donc
  // le resultat reel (2 echecs consecutifs -> fleche montante rouge).
  networkMonitorReportSendResult(result == SEND_OK);

  // Envoi secondaire AtmoSud : compile uniquement si secrets.ini fournit
  // l'URL (sinon zero trace du serveur dans le binaire), et gate PAR CAPTEUR
  // via le stamp NVS pose a l'usine (jamais togglable). Independant du resultat
  // AirCarto ; l'acces internet a deja ete verifie plus haut.
#ifdef ATMOSUD_SERVER_URL
  if (dataSenderIsAtmosudDevice()) {
    atmosudSend(d);
  }
#endif

  Logger.println();
  Logger.println("════════════════════════════════════════");
  Logger.printf("  Prochain envoi dans %ds\n", DATA_SEND_INTERVAL / 1000);
  Logger.println("════════════════════════════════════════");
  Logger.println();

  return result;
}
