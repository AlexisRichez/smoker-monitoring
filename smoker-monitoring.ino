#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecureBearSSL.h>
#include <DallasTemperature.h>
#include <DHT.h>
#include <EEPROM.h>
#include <math.h>
#include <OneWire.h>
#include <ArduinoJson.h>

// ============================================================
// 1. CONFIGURATION WIFI
// ============================================================

// Hotspot permanent de configuration
const char* AP_SSID = "HOTSPOT_SMOKER";
const char* AP_PASSWORD = "Smoker2026";

// Adresse mDNS
const char* MDNS_HOSTNAME = "smoker";
const char* FOOD_CATALOG_URL = "https://raw.githubusercontent.com/AlexisRichez/smoker-monitoring/main/foods.json";

// Temporisations Wi-Fi
const unsigned long WIFI_CONNECT_TIMEOUT_MS = 20000UL;
const unsigned long WIFI_RETRY_INTERVAL_MS = 15000UL;

// ============================================================
// 2. BROCHAGE NODEMCU ESP8266
// ============================================================

#define PIN_DS18B20       D0
#define PIN_LED_SYSTEM    D1
#define PIN_LED_CALIB     D2
#define PIN_LED_SMOKE     D5
#define PIN_LED_FAULT     D6
#define PIN_DHT22         D7
#define PIN_MQ2           A0

#define LED_ON  HIGH
#define LED_OFF LOW

// ============================================================
// 3. OBJETS
// ============================================================

ESP8266WebServer server(80);

OneWire oneWire(PIN_DS18B20);
DallasTemperature ds18b20(&oneWire);

DHT dht(PIN_DHT22, DHT22);

// ============================================================
// 4. PARAMETRES DU SYSTEME
// ============================================================

const uint64_t INITIAL_PREHEAT_MS =
    24ULL * 60ULL * 60ULL * 1000ULL;

const unsigned long CALIBRATION_STABILIZATION_MS = 300000UL;

const int CALIBRATION_SAMPLES = 100;
const unsigned long CALIBRATION_INTERVAL_MS = 200UL;
const unsigned long CALIBRATION_TIMEOUT_MS = 60000UL;

const float MIN_SMOKE_MARGIN_PERCENT = 15.0;

const int MQ2_ADC_MIN = 5;
const int MQ2_ADC_MAX = 1018;

const unsigned long EEPROM_SAVE_INTERVAL_MS = 300000UL;

const unsigned long DS18B20_INTERVAL_MS = 2000UL;
const unsigned long DS18B20_RETRY_MS = 500UL;
const unsigned long DS18B20_CONVERSION_MS = 500UL;
const uint8_t DS18B20_MAX_FAILURES = 8;
const unsigned long DS18B20_BUS_RESET_INTERVAL_MS = 30000UL;
const unsigned long MQ2_INTERVAL_MS = 500UL;
const unsigned long DHT_INTERVAL_MS = 2000UL;

const unsigned long SERIAL_INTERVAL_MS = 1000UL;
const unsigned long LED_BLINK_INTERVAL_MS = 500UL;
const unsigned long SMOKING_SAVE_INTERVAL_MS = 300000UL;
const uint32_t SMOKING_MAGIC = 0x534D4B31;

// ============================================================
// 5. EEPROM
// ============================================================

const uint32_t EEPROM_MAGIC = 0xF0A01235;
const uint32_t WIFI_MAGIC = 0x57494649;

const int EEPROM_SIZE = 512;
const int WIFI_CONFIG_OFFSET = 64;

struct PersistentData {
  uint32_t magic;
  uint64_t preheatElapsed;
  int32_t smokeThreshold;
  uint8_t conditioned;
  // Les trois octets réservés de l'ancienne structure sont réutilisés.
  uint8_t preheatStatus; // 0 pending, 1 running, 2 done, 3 skipped
  uint8_t foodGroup;
  uint8_t foodIndex;
  // Champs ajoutés après les octets historiques : compatibilité EEPROM.
  uint32_t smokingMagic;
  uint32_t smokingRemainingMs;
  uint32_t smokingTotalMs;
  uint8_t smokingActive;
  uint8_t reservedNew[3];
  float dsOffset; // correction de la sonde DS18B20 en degres C
  uint32_t smokingElapsedMs; // temps ecoule, pauses comprises
};
static_assert(sizeof(PersistentData) <= WIFI_CONFIG_OFFSET, "PersistentData overlaps WiFiConfig EEPROM area");

struct WiFiConfig {
  uint32_t magic;
  char ssid[33];
  char password[65];
};

PersistentData persistentData;
WiFiConfig wifiConfig;

void updateSelectedFoodLabel();
void updateFoodCatalogFromInternet();

// ============================================================
// 6. ETATS DU SYSTEME
// ============================================================

enum SystemState {
  INITIAL_PREHEAT = 0,
  WAIT_CALIBRATION = 1,
  STABILIZATION = 2,
  CALIBRATION = 3,
  MONITORING = 4,
  PREHEAT_OFFER = 5,
  FOOD_SELECTION = 6,
  WAIT_SMOKE = 7
};

enum PreheatStatus : uint8_t { PREHEAT_PENDING = 0, PREHEAT_RUNNING = 1, PREHEAT_DONE = 2, PREHEAT_SKIPPED = 3 };

SystemState systemState = PREHEAT_OFFER;
PreheatStatus preheatStatus = PREHEAT_PENDING;

// ============================================================
// 7. VARIABLES
// ============================================================

// Température
float temperature = NAN;
bool temperatureOK = false;

// DHT22
float airTemperature = NAN;
float airHumidity = NAN;
bool dhtOK = false;
unsigned long lastDHTRead = 0;

// MQ-2
int mq2Raw = 0;
int smokeThreshold = 0;
uint8_t smokeProximityPercent = 15; // marge configurable pour la zone « proche du seuil »
float smokeVariation = 0.0;
bool mq2SensorFault = false;

// Fumée
bool smokeAlert = false;

// Calibration
int calibrationCount = 0;
long calibrationSum = 0;
float calibrationAverage = 0.0;

unsigned long calibrationStartTime = 0;
unsigned long lastCalibrationSample = 0;

bool previousCalibrationValid = false;

// Conditionnement
uint64_t preheatElapsed = 0;
unsigned long lastPreheatUpdate = 0;
unsigned long lastEEPROMSave = 0;

// DS18B20
const float DS18B20_OFFSET_MAX = 10.0;
float dsOffset = 0.0;
bool dsConversionPending = false;
unsigned long lastTemperatureRequest = 0;
unsigned long temperatureRequestTime = 0;
DeviceAddress dsAddress;
bool dsAddressValid = false;
uint8_t dsConsecutiveFailures = 0;
uint32_t dsErrors = 0;
unsigned long lastDSBusReset = 0;
bool hasLastValidTemperature = false;
unsigned long lastValidTemperatureTime = 0;
const unsigned long DS18B20_STALE_TIMEOUT_MS = 60000UL;

// Fumage
uint8_t selectedFoodGroup = 0;
uint8_t selectedFoodIndex = 0;
uint16_t selectedSmokingDurationMinutes = 0; // durée choisie en minutes (0 = défaut)
char selectedFoodLabel[80] = "";
uint32_t smokingTotalMs = 0;
uint32_t smokingRemainingMs = 0;
unsigned long lastSmokingTick = 0;
unsigned long lastSmokingSave = 0;
bool smokingActive = false;
bool smokingPaused = true;
uint32_t smokingElapsedMs = 0;
const unsigned long SMOKE_HYSTERESIS_DELAY_MS = 2000UL;
bool smokingFirstCheck = true; // au demarrage, pas de temporisation
unsigned long zoneChangeSince = 0; // 0 = aucun changement en attente

// Temporisations
unsigned long lastMQ2Read = 0;
unsigned long lastSerialPrint = 0;

// Wi-Fi
bool wifiConnected = false;
bool fallbackAPActive = false;
bool mdnsStarted = false;

// Catalogue externe : vide = utilisation du catalogue integre au programme.
String externalFoodJson;
bool externalFoodCatalogUpdated = false;
bool externalFoodFetchAttempted = false;

bool wifiConnectionAttempted = false;
bool wifiConfigPending = false;

unsigned long wifiConnectStart = 0;
unsigned long lastWiFiRetry = 0;

// ============================================================
// 8. FONCTIONS GENERALES
// ============================================================

const char* getStateName() {

  switch (systemState) {

    case INITIAL_PREHEAT:
      return "Conditionnement initial";

    case WAIT_CALIBRATION:
      return "Calibration necessaire";

    case STABILIZATION:
      return "Calibration";

    case CALIBRATION:
      return "Calibration en cours";

    case MONITORING:
      return "Surveillance active";
    case PREHEAT_OFFER:
      return "Conditionnement initial proposé";
    case FOOD_SELECTION:
      return "Choix de l'aliment";
    case WAIT_SMOKE:
      return "En attente de fumée";
  }

  return "Etat inconnu";
}

int getStateCode() {
  return (int)systemState;
}

bool isCalibrationPossible() {

  return systemState == WAIT_CALIBRATION;
}

bool networkAvailable() {
  return wifiConnected || fallbackAPActive;
}

bool hasSensorFault() {
  return (!temperatureOK || mq2SensorFault);
}

uint64_t getPreheatRemaining() {

  if (preheatElapsed >= INITIAL_PREHEAT_MS) {
    return 0;
  }

  return INITIAL_PREHEAT_MS - preheatElapsed;
}

// ============================================================
// 9. EEPROM : DONNEES DU SYSTEME
// ============================================================

void saveEEPROM() {
  persistentData.smokingElapsedMs = smokingElapsedMs;
  persistentData.dsOffset = dsOffset;

  persistentData.magic = EEPROM_MAGIC;
  persistentData.preheatElapsed = preheatElapsed;
  persistentData.smokeThreshold = smokeThreshold;

  persistentData.conditioned = (preheatStatus == PREHEAT_DONE || preheatStatus == PREHEAT_SKIPPED) ? 1 : 0;
  persistentData.preheatStatus = (uint8_t)preheatStatus;
  persistentData.foodGroup = selectedFoodGroup;
  persistentData.foodIndex = selectedFoodIndex;
  persistentData.reservedNew[0] = (uint8_t)(selectedSmokingDurationMinutes & 0xFF);
  persistentData.reservedNew[2] = (uint8_t)(selectedSmokingDurationMinutes >> 8);
  persistentData.reservedNew[1] = smokeProximityPercent;
  persistentData.smokingMagic = SMOKING_MAGIC;
  persistentData.smokingRemainingMs = smokingRemainingMs;
  persistentData.smokingTotalMs = smokingTotalMs;
  persistentData.smokingActive = smokingActive ? 1 : 0;

  EEPROM.put(0, persistentData);
  EEPROM.commit();

  lastEEPROMSave = millis();

  Serial.println("[EEPROM] Donnees systeme sauvegardees");
}

void loadEEPROM() {
  EEPROM.begin(EEPROM_SIZE);
  memset(&persistentData, 0, sizeof(persistentData));
  EEPROM.get(0, persistentData);

  if (persistentData.magic != EEPROM_MAGIC) {
    memset(&persistentData, 0, sizeof(persistentData));
    preheatElapsed = 0;
    smokeThreshold = 0;
    preheatStatus = PREHEAT_PENDING;
    selectedFoodGroup = selectedFoodIndex = 0;
    smokingRemainingMs = smokingTotalMs = 0;
    smokingActive = false;
    smokingPaused = true;
    systemState = PREHEAT_OFFER;
    saveEEPROM();
    Serial.println("[EEPROM] Première initialisation : conditionnement proposé");
    return;
  }

  preheatElapsed = persistentData.preheatElapsed;
  smokeThreshold = persistentData.smokeThreshold;
  // EEPROM jamais ecrite (NaN) ou valeur hors limites : pas de correction.
  dsOffset = (isfinite(persistentData.dsOffset) && fabs(persistentData.dsOffset) <= DS18B20_OFFSET_MAX)
      ? persistentData.dsOffset : 0.0;
  smokeProximityPercent = (persistentData.reservedNew[1] >= 1 && persistentData.reservedNew[1] <= 50)
      ? persistentData.reservedNew[1] : 15;
  if (preheatElapsed > INITIAL_PREHEAT_MS) preheatElapsed = INITIAL_PREHEAT_MS;

  // Compatibilité avec l'ancienne structure : conditioned=1 signifie terminé.
  uint8_t storedStatus = persistentData.preheatStatus;
  if (persistentData.smokingMagic == SMOKING_MAGIC && storedStatus <= PREHEAT_SKIPPED) {
    // Nouveau format : le statut distingue bien terminé et passé.
    preheatStatus = (PreheatStatus)storedStatus;
  } else if (persistentData.conditioned == 1) {
    // Ancien format : conditioned=1 signifiait que les 24 h étaient terminées.
    preheatStatus = PREHEAT_DONE;
  } else if (storedStatus <= PREHEAT_RUNNING) {
    preheatStatus = (PreheatStatus)storedStatus;
  } else {
    preheatStatus = preheatElapsed > 0 ? PREHEAT_RUNNING : PREHEAT_PENDING;
  }

  // La présence d'un ancien seuil MQ-2 ne signifie pas que le
  // conditionnement de 24 h a été effectué : on conserve le statut EEPROM.
  selectedFoodGroup = persistentData.foodGroup;
  selectedFoodIndex = persistentData.foodIndex;
  selectedSmokingDurationMinutes = (uint16_t)persistentData.reservedNew[0] | ((uint16_t)persistentData.reservedNew[2] << 8);
  if (persistentData.smokingMagic == SMOKING_MAGIC) {
    smokingRemainingMs = persistentData.smokingRemainingMs;
    smokingTotalMs = persistentData.smokingTotalMs;
    smokingActive = persistentData.smokingActive != 0;
  } else {
    smokingRemainingMs = 0;
    smokingTotalMs = 0;
    smokingActive = false;
  }
  // Ancienne sauvegarde sans ce champ : on repart du temps de fumage effectue.
  uint32_t smoked = smokingTotalMs >= smokingRemainingMs ? smokingTotalMs - smokingRemainingMs : 0;
  smokingElapsedMs = persistentData.smokingElapsedMs;
  if (smokingElapsedMs == 0xFFFFFFFFUL || smokingElapsedMs < smoked) smokingElapsedMs = smoked;
  // Le temps passé hors tension ne s'écoule pas : le fumage redémarre en pause.
  smokingPaused = true;
  lastSmokingTick = millis();

  if (preheatStatus == PREHEAT_PENDING) systemState = PREHEAT_OFFER;
  else if (preheatStatus == PREHEAT_RUNNING) systemState = INITIAL_PREHEAT;
  else if (smokingActive && smokingRemainingMs > 0) systemState = MONITORING;
  else if (smokeThreshold > 0 && preheatStatus != PREHEAT_PENDING) systemState = FOOD_SELECTION;
  else systemState = FOOD_SELECTION;

  Serial.println("[EEPROM] Donnees restaurees");
  Serial.printf("[EEPROM] Conditionnement=%u, seuil=%d, fumage restant=%lu ms\n", (unsigned)preheatStatus, smokeThreshold, (unsigned long)smokingRemainingMs);
}

// ============================================================
// 10. EEPROM : CONFIGURATION WIFI
// ============================================================

bool loadWiFiConfig() {

  EEPROM.get(WIFI_CONFIG_OFFSET, wifiConfig);

  if (wifiConfig.magic != WIFI_MAGIC) {

    memset(&wifiConfig, 0, sizeof(wifiConfig));

    Serial.println("[WIFI] Aucun identifiant Wi-Fi en memoire");

    return false;
  }

  wifiConfig.ssid[32] = '\0';
  wifiConfig.password[64] = '\0';

  if (strlen(wifiConfig.ssid) == 0) {
    return false;
  }

  Serial.println("[WIFI] Configuration Wi-Fi restauree");


  return true;
}

bool saveWiFiConfig(const String& ssid, const String& password) {

  if (ssid.length() == 0 || ssid.length() > 32) {
    return false;
  }

  if (password.length() > 63) {
    return false;
  }

  memset(&wifiConfig, 0, sizeof(wifiConfig));

  wifiConfig.magic = WIFI_MAGIC;

  ssid.toCharArray(wifiConfig.ssid, sizeof(wifiConfig.ssid));
  password.toCharArray(wifiConfig.password, sizeof(wifiConfig.password));

  EEPROM.put(WIFI_CONFIG_OFFSET, wifiConfig);

  if (!EEPROM.commit()) {

    Serial.println("[EEPROM] Erreur sauvegarde Wi-Fi");

    return false;
  }

  Serial.println("[EEPROM] Identifiants Wi-Fi sauvegardes");

  return true;
}

// ============================================================
// 11. WIFI : MODES EXCLUSIFS (STA OU AP, JAMAIS LES DEUX)
// ============================================================

void stopMDNSIfRunning() {
  if (mdnsStarted) {
    MDNS.end();
    mdnsStarted = false;
  }
}

void startFallbackAP() {
  // Le hotspot est le seul mode radio actif en secours.
  if (wifiConnected || WiFi.status() == WL_CONNECTED) {
    WiFi.disconnect(false);
  }
  stopMDNSIfRunning();
  wifiConnected = false;
  wifiConnectionAttempted = false;

  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_AP);
  delay(100);

  Serial.println();
  Serial.println("[WIFI] Passage en mode HOTSPOT uniquement (WIFI_AP)");
  bool result = WiFi.softAP(AP_SSID, AP_PASSWORD);
  fallbackAPActive = result;

  if (result) {
    Serial.println("[WIFI] Hotspot actif");
    Serial.print("[WIFI] SSID : "); Serial.println(AP_SSID);
    Serial.print("[WIFI] IP : "); Serial.println(WiFi.softAPIP());
    Serial.println("[WIFI] Mode : AP uniquement ; Wi-Fi domestique deconnecte");
  } else {
    Serial.println("[WIFI] ECHEC activation hotspot");
  }
}

// ============================================================
// 12. WIFI : CONNEXION AU RESEAU DOMESTIQUE (STA UNIQUEMENT)
// ============================================================

void connectToHomeWiFi() {
  externalFoodFetchAttempted = false;
  if (strlen(wifiConfig.ssid) == 0) {
    Serial.println("[WIFI] Aucun reseau configure : activation du hotspot");
    startFallbackAP();
    return;
  }

  Serial.println();
  Serial.println("[WIFI] Arret explicite du hotspot avant connexion domestique");
  WiFi.softAPdisconnect(true);
  fallbackAPActive = false;
  stopMDNSIfRunning();
  WiFi.disconnect(false);
  WiFi.mode(WIFI_STA);
  WiFi.hostname(MDNS_HOSTNAME);
  WiFi.setAutoReconnect(false);
  delay(100);

  Serial.println("[WIFI] Tentative en mode STA uniquement (WIFI_STA)");
  WiFi.begin(wifiConfig.ssid, wifiConfig.password);
  wifiConnectionAttempted = true;
  wifiConnectStart = millis();
  lastWiFiRetry = wifiConnectStart;
}

void updateWiFi() {
  unsigned long now = millis();

  // Une nouvelle configuration est le seul evenement qui autorise
  // le passage du hotspot vers le Wi-Fi domestique.
  if (wifiConfigPending) {
    wifiConfigPending = false;
    connectToHomeWiFi();
    return;
  }

  bool connected = (WiFi.status() == WL_CONNECTED);

  if (connected) {
    // Une connexion STA valide implique que le point d'acces est coupe.
    if (fallbackAPActive) {
      WiFi.softAPdisconnect(true);
      fallbackAPActive = false;
    }

    if (!wifiConnected) {
      wifiConnected = true;
      wifiConnectionAttempted = false;
      Serial.println();
      Serial.println("[WIFI] Connexion domestique reussie");
      Serial.print("[WIFI] Adresse IP : "); Serial.println(WiFi.localIP());
      Serial.println("[WIFI] Verification : mode STA uniquement, hotspot INACTIF");

      if (!mdnsStarted) {
        mdnsStarted = MDNS.begin(MDNS_HOSTNAME);
        if (mdnsStarted) {
          MDNS.addService("http", "tcp", 80);
          Serial.print("[MDNS] Adresse : http://");
          Serial.print(MDNS_HOSTNAME);
          Serial.println(".local");
        } else {
          Serial.println("[MDNS] Echec initialisation");
        }
      }

      // Le catalogue externe est actualise une seule fois par connexion STA.
      if (!externalFoodFetchAttempted) {
        externalFoodFetchAttempted = true;
        updateFoodCatalogFromInternet();
      }
    }
    return;
  }

  // Perte du reseau domestique : bascule immediate vers le hotspot.
  if (wifiConnected) {
    Serial.println();
    Serial.println("[WIFI] Connexion domestique perdue : retour au hotspot");
    startFallbackAP();
    return;
  }

  // Aucun SSID configure : le mode AP est obligatoire.
  if (strlen(wifiConfig.ssid) == 0) {
    if (!fallbackAPActive) startFallbackAP();
    return;
  }

  // Echec apres 20 secondes : AP uniquement, sans nouvelle tentative
  // automatique tant que l'utilisateur n'a pas reconfigure le Wi-Fi.
  if (wifiConnectionAttempted &&
      now - wifiConnectStart >= WIFI_CONNECT_TIMEOUT_MS) {
    Serial.println("[WIFI] Delai de 20 s depasse : abandon STA et activation AP");
    startFallbackAP();
    return;
  }

  // Pas de reconnexion cyclique depuis le mode AP. Une nouvelle tentative
  // est declenchee uniquement par l'enregistrement d'une configuration.
}

// ============================================================
// 13. DS18B20
// ============================================================

void resetDS18B20Bus(unsigned long now) {
  if (now - lastDSBusReset < DS18B20_BUS_RESET_INTERVAL_MS) return;
  lastDSBusReset = now;
  Serial.println("[DS18B20] Reinitialisation du bus OneWire");
  ds18b20.begin();
  ds18b20.setWaitForConversion(false);
  ds18b20.setResolution(10);
  dsAddressValid = ds18b20.getAddress(dsAddress, 0);
  if (dsAddressValid) Serial.println("[DS18B20] Adresse detectee");
  else Serial.println("[DS18B20] Sonde non detectee au demarrage");
  ds18b20.setResolution(10);
  dsAddressValid = ds18b20.getAddress(dsAddress, 0);
  dsConsecutiveFailures = 0;
  dsConversionPending = false;
  lastTemperatureRequest = now - DS18B20_INTERVAL_MS;
}

void updateTemperature() {
  unsigned long now = millis();

  // Une valeur valide n'est considérée comme actuelle que pendant 60 secondes.
  if (hasLastValidTemperature && now - lastValidTemperatureTime >= DS18B20_STALE_TIMEOUT_MS) {
    temperatureOK = false;
  }

  if (dsConversionPending && now - temperatureRequestTime >= DS18B20_CONVERSION_MS) {
    float value = dsAddressValid ? ds18b20.getTempC(dsAddress) : DEVICE_DISCONNECTED_C;
    bool valid = isfinite(value) && value != DEVICE_DISCONNECTED_C && value != -127.0 && value != 85.0 && value > -55.0 && value < 125.0;
    dsConversionPending = false;
    if (valid) {
      temperature = value + dsOffset;
      temperatureOK = true;
      hasLastValidTemperature = true;
      lastValidTemperatureTime = now;
      dsConsecutiveFailures = 0;
      lastTemperatureRequest = now;
    } else {
      dsErrors++;
      if (dsConsecutiveFailures < 255) dsConsecutiveFailures++;
      Serial.printf("[DS18B20] Lecture invalide (%u/8), total=%lu\n", dsConsecutiveFailures, (unsigned long)dsErrors);
      if (dsConsecutiveFailures >= DS18B20_MAX_FAILURES) {
        temperatureOK = false;
        resetDS18B20Bus(now);
      }
      lastTemperatureRequest = now - DS18B20_INTERVAL_MS + DS18B20_RETRY_MS;
    }
  }

  if (!dsConversionPending && now - lastTemperatureRequest >= DS18B20_INTERVAL_MS) {
    if (!dsAddressValid) dsAddressValid = ds18b20.getAddress(dsAddress, 0);
    if (dsAddressValid) {
      ds18b20.requestTemperatures();
      temperatureRequestTime = now;
      dsConversionPending = true;
    } else {
      dsErrors++;
      if (dsConsecutiveFailures < 255) dsConsecutiveFailures++;
      if (dsConsecutiveFailures >= DS18B20_MAX_FAILURES) {
        temperatureOK = false;
        resetDS18B20Bus(now);
      }
      lastTemperatureRequest = now - DS18B20_INTERVAL_MS + DS18B20_RETRY_MS;
    }
  }
}

// ============================================================
// 13 bis. DHT22
// ============================================================

void updateDHT() {

  unsigned long now = millis();

  if (now - lastDHTRead < DHT_INTERVAL_MS) {
    return;
  }

  lastDHTRead = now;

  float h = dht.readHumidity();
  float t = dht.readTemperature();

  if (isnan(h) || isnan(t)) {

    dhtOK = false;

  } else {

    airHumidity = h;
    airTemperature = t;
    dhtOK = true;
  }
}

// ============================================================
// 14. MQ-2
// ============================================================

void updateMQ2() {

  unsigned long now = millis();

  if (now - lastMQ2Read < MQ2_INTERVAL_MS) {
    return;
  }

  lastMQ2Read = now;

  mq2Raw = analogRead(PIN_MQ2);

  mq2SensorFault =
    (mq2Raw <= MQ2_ADC_MIN ||
     mq2Raw >= MQ2_ADC_MAX);

  if (smokeThreshold > 0) {

    smokeVariation =
      ((float)(mq2Raw - smokeThreshold) /
       (float)smokeThreshold) * 100.0;

  } else {

    smokeVariation = 0.0;
  }

  smokeAlert =
    (systemState == MONITORING &&
     !mq2SensorFault &&
     smokeThreshold > 0 &&
     mq2Raw < smokeThreshold);
}

// ============================================================
// 15. CONDITIONNEMENT INITIAL
// ============================================================

void startPreheat() {
  if (preheatStatus != PREHEAT_PENDING) return;
  preheatStatus = PREHEAT_RUNNING;
  systemState = INITIAL_PREHEAT;
  lastPreheatUpdate = millis();
  saveEEPROM();
}

void interruptPreheat() {
  if (preheatStatus != PREHEAT_RUNNING || systemState != INITIAL_PREHEAT) return;
  // Met à jour le temps écoulé avant de mettre le conditionnement en pause.
  unsigned long now = millis();
  preheatElapsed += (unsigned long)(now - lastPreheatUpdate);
  if (preheatElapsed > INITIAL_PREHEAT_MS) preheatElapsed = INITIAL_PREHEAT_MS;
  preheatStatus = PREHEAT_PENDING;
  systemState = PREHEAT_OFFER;
  saveEEPROM();
  Serial.println("[SYSTEME] Conditionnement interrompu et sauvegarde");
}

void restartPreheat() {
  // Relance volontaire depuis zéro, sans effacer le seuil MQ-2 ni le Wi-Fi.
  preheatElapsed = 0;
  preheatStatus = PREHEAT_RUNNING;
  systemState = INITIAL_PREHEAT;
  lastPreheatUpdate = millis();
  // Une nouvelle période de conditionnement invalide la session de fumage en cours.
  smokingActive = false;
  smokingPaused = true;
  smokingRemainingMs = 0;
  smokingTotalMs = 0;
  saveEEPROM();
  Serial.println("[SYSTEME] Nouveau conditionnement de 24 h lancé depuis zéro");
}

void skipPreheat() {
  if (preheatStatus != PREHEAT_PENDING && preheatStatus != PREHEAT_RUNNING) return;
  preheatStatus = PREHEAT_SKIPPED;
  preheatElapsed = 0;
  systemState = FOOD_SELECTION;
  saveEEPROM();
}

void updatePreheat() {
  if (systemState != INITIAL_PREHEAT || preheatStatus != PREHEAT_RUNNING) return;
  unsigned long now = millis();
  preheatElapsed += (unsigned long)(now - lastPreheatUpdate);
  lastPreheatUpdate = now;
  if (preheatElapsed >= INITIAL_PREHEAT_MS) {
    preheatElapsed = INITIAL_PREHEAT_MS;
    preheatStatus = PREHEAT_DONE;
    systemState = FOOD_SELECTION;
    saveEEPROM();
    Serial.println("[SYSTEME] Conditionnement termine");
    return;
  }
  if (now - lastEEPROMSave >= EEPROM_SAVE_INTERVAL_MS) saveEEPROM();
}

void startSmokingTimer();

// ============================================================
// 16. CALIBRATION
// ============================================================

void startCalibration() {

  if (!isCalibrationPossible()) {

    Serial.println("[CALIBRATION] Impossible dans cet etat");

    return;
  }

  previousCalibrationValid =
    (systemState == MONITORING && smokeThreshold > 0);

  calibrationCount = 0;
  calibrationSum = 0;
  calibrationAverage = 0;

  calibrationStartTime = millis();
  lastCalibrationSample = 0;

  smokeAlert = false;

  systemState = STABILIZATION;

  Serial.println();
  Serial.println("================================");
  Serial.println("[CALIBRATION] Demarrage");
  Serial.println("[CALIBRATION] Stabilisation 5 minutes");
  Serial.println("[CALIBRATION] Fumee satisfaisante requise");
  Serial.println("================================");
}

void abortCalibration(const char* reason) {

  Serial.print("[CALIBRATION] Echec : ");
  Serial.println(reason);

  if (previousCalibrationValid && smokeThreshold > 0) {

    systemState = MONITORING;

    Serial.println("[CALIBRATION] Ancien seuil conserve");
    Serial.println("[CALIBRATION] Reprise de la surveillance");

  } else {

    systemState = WAIT_CALIBRATION;
  }
}

void updateCalibration() {

  unsigned long now = millis();

  if (systemState == STABILIZATION) {

    if (now - calibrationStartTime >=
        CALIBRATION_STABILIZATION_MS) {

      systemState = CALIBRATION;

      calibrationStartTime = now;
      lastCalibrationSample = 0;

      Serial.println("[CALIBRATION] Stabilisation terminee");
      Serial.println("[CALIBRATION] Acquisition des mesures");
    }

    return;
  }

  if (systemState != CALIBRATION) {
    return;
  }

  if (now - calibrationStartTime >
      CALIBRATION_TIMEOUT_MS) {

    abortCalibration("Timeout");

    return;
  }

  if (now - lastCalibrationSample <
      CALIBRATION_INTERVAL_MS) {
    return;
  }

  lastCalibrationSample = now;

  int sample = analogRead(PIN_MQ2);

  if (sample <= MQ2_ADC_MIN ||
      sample >= MQ2_ADC_MAX) {

    Serial.println("[CALIBRATION] Mesure invalide");

    return;
  }

  calibrationSum += sample;
  calibrationCount++;

  Serial.print("[CALIBRATION] Mesure ");
  Serial.print(calibrationCount);
  Serial.print("/");
  Serial.print(CALIBRATION_SAMPLES);
  Serial.print(" : ");
  Serial.println(sample);

  if (calibrationCount >= CALIBRATION_SAMPLES) {

    calibrationAverage =
      (float)calibrationSum /
      (float)CALIBRATION_SAMPLES;

    smokeThreshold =
      (int)round(
        calibrationAverage *
        (1.0 - MIN_SMOKE_MARGIN_PERCENT / 100.0)
      );

    if (smokeThreshold < 1) {
      smokeThreshold = 1;
    }

    systemState = MONITORING;
    startSmokingTimer();

    saveEEPROM();

    Serial.println();
    Serial.println("================================");
    Serial.println("[CALIBRATION] TERMINEE");

    Serial.print("[CALIBRATION] Moyenne : ");
    Serial.println(calibrationAverage);

    Serial.print("[CALIBRATION] Seuil minimum : ");
    Serial.println(smokeThreshold);

    Serial.println("[CALIBRATION] Surveillance active");
    Serial.println("================================");
  }
}

// ============================================================
// 16 bis. CATALOGUE ALIMENTAIRE ET MINUTEUR
// ============================================================

const char FOOD_JSON[] PROGMEM = R"foodjson(
{"cold_smoker":[{"name":"Poissons gras","icon":"🐟","description":"Chair riche en huile, qui prend très bien la fumée.","foods":[{"name":"Saumon","duration_hours":{"min":6,"max":12}},{"name":"Truite","duration_hours":{"min":6,"max":12}},{"name":"Hareng","duration_hours":{"min":6,"max":12}},{"name":"Maquereau","duration_hours":{"min":6,"max":12}},{"name":"Anguille","duration_hours":{"min":6,"max":12}}]},{"name":"Poissons blancs","icon":"🐟","description":"Chair maigre et délicate, à fumer plus doucement.","foods":[{"name":"Cabillaud","duration_hours":{"min":4,"max":8}},{"name":"Haddock","duration_hours":{"min":4,"max":8}},{"name":"Lieu noir","duration_hours":{"min":4,"max":8}},{"name":"Merlan","duration_hours":{"min":4,"max":8}}]},{"name":"Viandes","icon":"🥩","description":"Pièces salées au préalable, qui demandent un fumage long.","foods":[{"name":"Magret de canard","duration_hours":{"min":12,"max":48}},{"name":"Jambon","duration_hours":{"min":12,"max":48}},{"name":"Lard","duration_hours":{"min":12,"max":48}},{"name":"Saucisson","duration_hours":{"min":12,"max":48}}]},{"name":"Fromages","icon":"🧀","description":"Pâtes fermes qui absorbent la fumée en surface.","foods":[{"name":"Cheddar","duration_hours":{"min":1,"max":4}},{"name":"Gouda","duration_hours":{"min":1,"max":4}},{"name":"Emmental","duration_hours":{"min":1,"max":4}},{"name":"Mozzarella","duration_hours":{"min":1,"max":4}}]},{"name":"Produits laitiers gras","icon":"🧈","description":"Fragiles, à fumer très brièvement et très au froid.","foods":[{"name":"Beurre","duration_hours":{"min":1,"max":2}},{"name":"Crème épaisse","duration_hours":{"min":1,"max":2}}]},{"name":"Autres","icon":"🥚","description":"Petits produits qui prennent vite le goût de fumé.","foods":[{"name":"Œufs durs","duration_hours":{"min":1,"max":4}},{"name":"Tomates","duration_hours":{"min":1,"max":4}},{"name":"Ail","duration_hours":{"min":1,"max":4}},{"name":"Noix","duration_hours":{"min":1,"max":4}},{"name":"Sel","duration_hours":{"min":1,"max":4}}]},{"name":"Extra","icon":"✨","description":"Aliments spéciaux avec une durée de fumage personnalisée en minutes.","foods":[{"name":"Gloubiboulga","duration_minutes":{"min":1,"max":5}}]}]})foodjson";

// Filtre ArduinoJson : ne charge en RAM que les champs necessaires au controle
// et au choix de l'aliment. Les descriptions ne sont pas necessaires ici.
void configureFoodCatalogFilter(JsonDocument& filter) {
  filter["cold_smoker"][0]["name"] = true;
  filter["cold_smoker"][0]["icon"] = true;
  filter["cold_smoker"][0]["description"] = true;
  filter["cold_smoker"][0]["foods"][0]["name"] = true;
  filter["cold_smoker"][0]["foods"][0]["duration_hours"]["min"] = true;
  filter["cold_smoker"][0]["foods"][0]["duration_hours"]["max"] = true;
  filter["cold_smoker"][0]["foods"][0]["duration_minutes"]["min"] = true;
  filter["cold_smoker"][0]["foods"][0]["duration_minutes"]["max"] = true;
}

bool isFoodCatalogStructureValid(JsonDocument& doc) {
  JsonArray groups = doc["cold_smoker"].as<JsonArray>();
  if (groups.isNull() || groups.size() == 0) {
    Serial.println("[FOOD] Validation : tableau 'cold_smoker' absent ou vide");
    return false;
  }

  for (size_t groupIndex = 0; groupIndex < groups.size(); groupIndex++) {
    JsonObject group = groups[groupIndex].as<JsonObject>();
    if (group.isNull()) {
      Serial.printf("[FOOD] Validation : categorie %u n'est pas un objet\n", (unsigned)groupIndex);
      return false;
    }

    JsonArray foods = group["foods"].as<JsonArray>();
    if (!group["name"].is<const char*>() || foods.isNull() || foods.size() == 0) {
      Serial.printf("[FOOD] Validation : categorie %u sans nom ou sans aliments\n", (unsigned)groupIndex);
      return false;
    }

    for (size_t foodIndex = 0; foodIndex < foods.size(); foodIndex++) {
      JsonObject food = foods[foodIndex].as<JsonObject>();
      if (food.isNull() || !food["name"].is<const char*>()) {
        Serial.printf("[FOOD] Validation : aliment %u de la categorie %u sans nom ou invalide\n",
                      (unsigned)foodIndex, (unsigned)groupIndex);
        return false;
      }

      bool hasMinutes = food["duration_minutes"].is<JsonObject>();
      bool hasHours = food["duration_hours"].is<JsonObject>();
      if (hasMinutes == hasHours) {
        Serial.printf("[FOOD] Validation : duree absente ou ambigue pour '%s'\n", food["name"].as<const char*>());
        return false;
      }

      JsonObject duration = hasMinutes
          ? food["duration_minutes"].as<JsonObject>()
          : food["duration_hours"].as<JsonObject>();
      JsonVariant minValueJson = duration["min"];
      JsonVariant maxValueJson = duration["max"];

      // Les plages autorisees tiennent dans un entier 32 bits signe.
      // On accepte les representations entieres signees ou non signees.
      bool minIsInteger = minValueJson.is<int>() || minValueJson.is<unsigned int>() ||
                          minValueJson.is<long>() || minValueJson.is<unsigned long>();
      bool maxIsInteger = maxValueJson.is<int>() || maxValueJson.is<unsigned int>() ||
                          maxValueJson.is<long>() || maxValueJson.is<unsigned long>();
      if (!minIsInteger || !maxIsInteger) {
        Serial.printf("[FOOD] Validation : min/max non entiers pour '%s'\n", food["name"].as<const char*>());
        return false;
      }

      long minValue = minValueJson.as<long>();
      long maxValue = maxValueJson.as<long>();
      if (minValue <= 0 || maxValue < minValue) {
        Serial.printf("[FOOD] Validation : plage min/max incoherente pour '%s' (min=%ld, max=%ld)\n",
                      food["name"].as<const char*>(), minValue, maxValue);
        return false;
      }

      long limit = hasMinutes ? 65535L : 1092L;
      if (maxValue > limit) {
        Serial.printf("[FOOD] Validation : duree maximale trop grande pour '%s' (max=%ld, limite=%ld)\n",
                      food["name"].as<const char*>(), maxValue, limit);
        return false;
      }
    }
  }

  Serial.printf("[FOOD] Validation OK : %u categories\n", (unsigned)groups.size());
  return true;
}

void updateFoodCatalogFromInternet() {
  externalFoodCatalogUpdated = false;
  externalFoodJson = "";

  if (!wifiConnected || WiFi.status() != WL_CONNECTED) {
    Serial.println("[FOOD] Wi-Fi domestique indisponible : catalogue integre conserve");
    return;
  }

  Serial.println("[FOOD] Telechargement du catalogue alimentaire...");
  BearSSL::WiFiClientSecure secureClient;
  secureClient.setInsecure();

  HTTPClient http;
  http.setTimeout(15000);
  http.setReuse(false);
  http.useHTTP10(true);
  http.setUserAgent("ESP8266-Smoker-Monitor/1.0");
  if (!http.begin(secureClient, FOOD_CATALOG_URL)) {
    Serial.println("[FOOD] Impossible d'initialiser la connexion HTTPS : catalogue integre conserve");
    return;
  }

  int httpCode = http.GET();
  int announcedSize = http.getSize();
  Serial.printf("[FOOD] Reponse HTTP : %d, taille annoncee : %d octets\n", httpCode, announcedSize);

  if (httpCode == HTTP_CODE_OK) {
    // Ne pas utiliser http.getString() : sur ESP8266, une String de 4,6 Ko
    // peut echouer si le tas est fragmente ou si la RAM libre est insuffisante.
    // ArduinoJson lit directement le flux HTTPS et ne conserve que les champs utiles.
    bool catalogValid = false;
    {
      JsonDocument validationDoc;
      JsonDocument filter;
      configureFoodCatalogFilter(filter);
      Serial.printf("[FOOD] Memoire libre avant analyse : %u octets\n", ESP.getFreeHeap());

      WiFiClient* stream = http.getStreamPtr();
      if (stream == nullptr) {
        Serial.println("[FOOD] Flux HTTP indisponible : catalogue integre conserve");
      } else {
        DeserializationError err = deserializeJson(
          validationDoc, *stream, DeserializationOption::Filter(filter));

        if (err) {
          Serial.printf("[FOOD] Erreur de lecture JSON en flux : %s\n", err.c_str());
          Serial.printf("[FOOD] Memoire libre apres erreur : %u octets\n", ESP.getFreeHeap());
        } else {
          catalogValid = isFoodCatalogStructureValid(validationDoc);
          if (!catalogValid) {
            Serial.println("[FOOD] Structure du catalogue invalide : catalogue integre conserve");
          } else {
            // On memorise uniquement le JSON filtre (noms, descriptions,
            // icones et durees), beaucoup plus petit que la reponse brute.
            externalFoodJson.reserve(3072);
            serializeJson(validationDoc, externalFoodJson);
            if (externalFoodJson.length() == 0) {
              catalogValid = false;
              Serial.println("[FOOD] Echec de stockage du catalogue filtre : catalogue integre conserve");
            }
          }
        }
      }
    } // Les documents temporaires sont liberes ici.

    Serial.printf("[FOOD] Memoire libre apres analyse : %u octets\n", ESP.getFreeHeap());
    if (catalogValid) {
      externalFoodCatalogUpdated = true;
      Serial.printf("[FOOD] Catalogue externe charge : %u octets memorises\n", (unsigned)externalFoodJson.length());
    } else {
      externalFoodJson = "";
      Serial.println("[FOOD] Catalogue integre conserve");
    }
  } else {
    Serial.printf("[FOOD] Echec HTTP (%d) : catalogue integre conserve\n", httpCode);
  }

  http.end();
}

bool loadFoodCatalog(JsonDocument& doc) {
  JsonDocument filter;
  configureFoodCatalogFilter(filter);
  DeserializationError err;
  if (externalFoodJson.length() > 0) {
    err = deserializeJson(doc, externalFoodJson, DeserializationOption::Filter(filter));
  } else {
    err = deserializeJson(doc, FPSTR(FOOD_JSON), DeserializationOption::Filter(filter));
  }
  if (err) {
    Serial.printf("[FOOD] Erreur JSON catalogue (filtre) : %s, memoire libre : %u octets\n", err.c_str(), ESP.getFreeHeap());
    return false;
  }
  return true;
}

bool getSelectedFood(JsonDocument& doc, JsonObject& group, JsonObject& food, const char*& foodName) {
  if (!loadFoodCatalog(doc)) return false;
  JsonArray groups = doc["cold_smoker"].as<JsonArray>();
  if (selectedFoodGroup >= groups.size()) return false;
  group = groups[selectedFoodGroup].as<JsonObject>();
  JsonArray foods = group["foods"].as<JsonArray>();
  if (selectedFoodIndex >= foods.size()) return false;
  food = foods[selectedFoodIndex].as<JsonObject>();
  foodName = food["name"].as<const char*>();
  return foodName != nullptr;
}

bool getFoodDurationRange(JsonObject food, uint32_t& minMinutes, uint32_t& maxMinutes) {
  bool durationInMinutes = food["duration_minutes"].is<JsonObject>();
  JsonObject duration = durationInMinutes
      ? food["duration_minutes"].as<JsonObject>()
      : food["duration_hours"].as<JsonObject>();
  if (duration.isNull()) return false;
  minMinutes = duration["min"] | 0;
  maxMinutes = duration["max"] | 0;
  if (!durationInMinutes) { minMinutes *= 60UL; maxMinutes *= 60UL; }
  return maxMinutes > 0 && minMinutes <= maxMinutes && maxMinutes <= 65535UL;
}

void updateSelectedFoodLabel() {
  JsonDocument doc;
  JsonObject group, food;
  const char* foodName = nullptr;
  selectedFoodLabel[0] = '\0';
  if (!getSelectedFood(doc, group, food, foodName)) return;
  const char* icon = group["icon"] | "";
  snprintf(selectedFoodLabel, sizeof(selectedFoodLabel), "%s %s", icon, foodName);
}

void saveSmokingState() {
  persistentData.smokingElapsedMs = smokingElapsedMs;
  persistentData.magic = EEPROM_MAGIC;
  persistentData.preheatElapsed = preheatElapsed;
  persistentData.smokeThreshold = smokeThreshold;
  persistentData.conditioned = (preheatStatus == PREHEAT_DONE || preheatStatus == PREHEAT_SKIPPED) ? 1 : 0;
  persistentData.preheatStatus = (uint8_t)preheatStatus;
  persistentData.foodGroup = selectedFoodGroup;
  persistentData.foodIndex = selectedFoodIndex;
  persistentData.reservedNew[0] = (uint8_t)(selectedSmokingDurationMinutes & 0xFF);
  persistentData.reservedNew[2] = (uint8_t)(selectedSmokingDurationMinutes >> 8);
  persistentData.reservedNew[1] = smokeProximityPercent;
  persistentData.smokingMagic = SMOKING_MAGIC;
  persistentData.smokingRemainingMs = smokingRemainingMs;
  persistentData.smokingTotalMs = smokingTotalMs;
  persistentData.smokingActive = smokingActive ? 1 : 0;
  EEPROM.put(0, persistentData);
  EEPROM.commit();
  lastSmokingSave = millis();
}

void startSmokingTimer() {
  JsonDocument doc;
  JsonObject group, food;
  const char* foodName = nullptr;
  if (!getSelectedFood(doc, group, food, foodName)) return;
  uint32_t minDuration = 0, maxDuration = 0;
  if (!getFoodDurationRange(food, minDuration, maxDuration)) return;
  uint32_t chosenDuration = selectedSmokingDurationMinutes;
  if (chosenDuration < minDuration || chosenDuration > maxDuration) chosenDuration = maxDuration;
  selectedSmokingDurationMinutes = (uint16_t)chosenDuration;
  smokingTotalMs = chosenDuration * 60000UL;
  if (smokingRemainingMs == 0 || !smokingActive) {
    smokingRemainingMs = smokingTotalMs;
    smokingElapsedMs = 0;
  }
  smokingActive = true;
  smokingPaused = true;
  smokingFirstCheck = true;
  zoneChangeSince = 0;
  lastSmokingTick = millis();
  lastSmokingSave = millis();
  saveSmokingState();
}

// Zone rouge : meme regle que la jauge de la page web.
bool isSmokeInRedZone() {
  if (mq2SensorFault || smokeThreshold <= 0) return true;
  return mq2Raw < smokeThreshold * (1.0 - smokeProximityPercent / 100.0);
}

void updateSmokingTimer() {
  unsigned long now = millis();
  if (!smokingActive || smokingRemainingMs == 0 || systemState != MONITORING) return;

  // Le temps ecoule avance toujours, meme en pause.
  smokingElapsedMs += now - lastSmokingTick;

  // Pause en zone rouge, reprise hors zone rouge, apres 2 s stables.
  bool mustPause = isSmokeInRedZone();
  if (mustPause == smokingPaused) {
    zoneChangeSince = 0;
  } else {
    if (zoneChangeSince == 0) zoneChangeSince = now;
    if (smokingFirstCheck || now - zoneChangeSince >= SMOKE_HYSTERESIS_DELAY_MS) {
      smokingPaused = mustPause;
      zoneChangeSince = 0;
      if (!mustPause) lastSmokingTick = now;
    }
  }
  smokingFirstCheck = false;

  if (!smokingPaused) {
    uint32_t elapsed = now - lastSmokingTick;
    smokingRemainingMs = elapsed >= smokingRemainingMs ? 0 : smokingRemainingMs - elapsed;
    if (smokingRemainingMs == 0) {
      smokingActive = false;
      smokingPaused = true;
      saveSmokingState();
      Serial.println("[FUMAGE] Minuteur termine");
    }
  }
  lastSmokingTick = now;

  // Sauvegarde periodique uniquement : pas d'ecriture flash a chaque pause.
  if (smokingActive && now - lastSmokingSave >= SMOKING_SAVE_INTERVAL_MS) saveSmokingState();
}

// ============================================================
// 17. LEDS
// ============================================================

void updateLEDs() {

  unsigned long now = millis();

  bool blinkState =
    ((now / LED_BLINK_INTERVAL_MS) % 2) == 0;

  bool systemOperational =
    networkAvailable() &&
    systemState == MONITORING &&
    !hasSensorFault();

  digitalWrite(
    PIN_LED_SYSTEM,
    systemOperational ?
      LED_ON :
      (blinkState ? LED_ON : LED_OFF)
  );

  bool calibrationActive =
    (systemState == INITIAL_PREHEAT || systemState == STABILIZATION || systemState == CALIBRATION);

  digitalWrite(
    PIN_LED_CALIB,
    calibrationActive ? LED_ON : LED_OFF
  );

  digitalWrite(
    PIN_LED_SMOKE,
    smokeAlert ? LED_ON : LED_OFF
  );

  digitalWrite(
    PIN_LED_FAULT,
    hasSensorFault() ? LED_ON : LED_OFF
  );
}

// ============================================================
// 18. MONITEUR SERIE
// ============================================================

void printSerialStatus() {

  unsigned long now = millis();

  if (now - lastSerialPrint < SERIAL_INTERVAL_MS) {
    return;
  }

  lastSerialPrint = now;

  Serial.println();
  Serial.println("--------------------------------");

  Serial.print("Etat systeme : ");
  Serial.println(getStateName());

  Serial.print("Domestique : ");
  Serial.println(wifiConnected ? "CONNECTE" : "DECONNECTE");

  Serial.print("Hotspot configuration : ");
  Serial.println(fallbackAPActive ? "ACTIF" : "INACTIF");

  Serial.print("Temperature : ");

  if (temperatureOK) {
    Serial.print(temperature, 1);
    Serial.println(" C");
  } else {
    Serial.println("DEFAUT");
  }

  Serial.print("Erreurs DS18B20 : ");
  Serial.println(dsErrors);

  Serial.print("DHT22 : ");

  if (dhtOK) {
    Serial.print(airTemperature, 1);
    Serial.print(" C / ");
    Serial.print(airHumidity, 1);
    Serial.println(" %");
  } else {
    Serial.println("DEFAUT");
  }

  Serial.print("MQ-2 brut : ");
  Serial.println(mq2Raw);

  Serial.print("MQ-2 defaut : ");
  Serial.println(mq2SensorFault ? "OUI" : "NON");

  Serial.print("Seuil minimum fumee : ");
  Serial.println(smokeThreshold);

  Serial.print("Variation seuil : ");
  Serial.print(smokeVariation, 1);
  Serial.println(" %");

  Serial.print("Alerte fumee : ");
  Serial.println(smokeAlert ? "OUI - MANQUE DE FUMEE" : "NON");

  Serial.print("Defaut capteur : ");
  Serial.println(hasSensorFault() ? "OUI" : "NON");

  if (systemState == INITIAL_PREHEAT) {

    Serial.print("Conditionnement : ");

    Serial.print(
      (float)preheatElapsed / 3600000.0,
      2
    );

    Serial.println(" / 24 heures");
  }

  if (systemState == STABILIZATION) {

    unsigned long elapsed =
      now - calibrationStartTime;

    Serial.print("Stabilisation restante : ");

    Serial.print(
      (CALIBRATION_STABILIZATION_MS - elapsed) / 1000
    );

    Serial.println(" secondes");
  }

  if (systemState == CALIBRATION) {

    Serial.print("Calibration : ");
    Serial.print(calibrationCount);
    Serial.print("/");
    Serial.println(CALIBRATION_SAMPLES);
  }

  Serial.println("--------------------------------");
}

// ============================================================
// 19. PAGE PRINCIPALE
// ============================================================

const char MAIN_PAGE[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html lang="fr"><head><meta charset="UTF-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Fumage à froid</title>
<style>
:root{--ink:#202936;--muted:#718096;--bg:#f3f5f8;--green:#15965a;--orange:#d58b19;--red:#d94343;--blue:#2876c7}*{box-sizing:border-box}body{margin:0;padding:14px;background:var(--bg);color:var(--ink);font-family:Arial,sans-serif}.container{max-width:680px;margin:auto}.header{display:flex;justify-content:space-between;align-items:center;margin:8px 0 16px}.logo{font-size:23px;font-weight:800}.logo span{color:#e87932}.card{background:white;border-radius:16px;padding:18px;margin-bottom:13px;box-shadow:0 2px 8px #00000008}.muted{color:var(--muted);font-size:14px;line-height:1.5}.title{font-size:21px;font-weight:800;margin:0 0 8px}.step{text-align:center;color:var(--muted);font-weight:bold;font-size:13px;margin:6px 0 12px}.dots{display:flex;gap:8px;justify-content:center;margin:10px 0 18px}.dot{width:9px;height:9px;border-radius:50%;background:#d9e0e8}.dot.active{background:var(--blue)}.btn{display:block;width:100%;min-height:50px;border:0;border-radius:12px;padding:14px 16px;margin-top:10px;font-size:16px;font-weight:700;cursor:pointer;background:#253447;color:white}.btn:active{transform:scale(.99)}.btn.secondary{background:#e8edf3;color:#263648}.btn.danger{background:#b83232;color:white}.btn:disabled{opacity:.45}.grid{display:grid;grid-template-columns:1fr 1fr;gap:10px}.foodcard{border:2px solid #e3e9ef;border-radius:14px;padding:16px;text-align:left;background:#fff;cursor:pointer;min-height:116px;font-size:17px;color:#000}.foodcard.selected{border-color:var(--blue);background:#eff6ff}.foodicon{font-size:36px;flex:0 0 auto}.foodname{font-weight:800;font-size:17px;color:#000;margin:0}.food-duration{display:block;font-size:15px;font-weight:400;color:#000;margin-top:8px}.foodcard{color:#000}.tag{display:inline-block;padding:5px 9px;border-radius:20px;font-size:12px;font-weight:bold;background:#fff3d9;color:var(--orange)}.tag.green{background:#e5f6ed;color:var(--green)}.tag.red{background:#fdeaea;color:var(--red)}.tag.blue{background:#e8f2ff;color:var(--blue)}.hidden{display:none!important}.row{display:flex;justify-content:space-between;gap:12px;padding:10px 0;border-bottom:1px solid #e6eaf0;font-size:14px}.value{font-size:30px;font-weight:800}.progress{height:11px;background:#e9edf1;border-radius:20px;overflow:hidden;margin:12px 0}.bar{height:100%;background:var(--green);width:0}.bar.orange{background:var(--orange)}.bar.red{background:var(--red)}.bar.blue{background:var(--blue)}.status{border-left:0}.status.wait{border-left:0}.status.alert{border-left:0}.status.blue{border-left:0}.temp-pill{display:inline-block;padding:7px 13px;border-radius:999px;font-size:27px;font-weight:800;background:#e5f6ed;color:var(--green)}.temp-pill.orange{background:#fff3d9;color:var(--orange)}.temp-pill.red{background:#fdeaea;color:var(--red)}.explain{margin-top:9px;font-size:13px;line-height:1.4;color:var(--muted)}.status-heading{font-size:21px;font-weight:800;margin:0 0 8px}.status-pill{display:flex;width:100%;align-items:center;justify-content:flex-start;text-align:left;gap:10px;font-size:21px;padding:12px 14px;border-radius:8px}.status-pill .status-icon{font-size:25px;line-height:1}.status-pill{color:#000!important}.gear-button{border:0;background:transparent;color:var(--ink);font-size:25px;line-height:1;padding:7px;cursor:pointer;border-radius:9px}.gear-button:active{background:#e8edf3}.smoke-pill{font-size:clamp(13px,4vw,19px);padding:7px 12px}.smoke-scale{position:relative;margin:3px 0 7px;padding-top:13px}.smoke-scale-track{height:6px;border-radius:8px;background:linear-gradient(to right,var(--red) 0%,var(--red) 33.333%,var(--orange) 33.333%,var(--orange) 66.666%,var(--green) 66.666%,var(--green) 100%)}.smoke-scale-marker{position:absolute;top:3px;left:0%;width:3px;height:18px;background:var(--ink);border:1px solid white;border-radius:3px;transform:translateX(-50%);box-shadow:0 0 2px #0008}.smoke-scale-labels{display:grid;grid-template-columns:1fr 1fr 1fr;gap:5px;font-size:10px;color:var(--muted);margin-top:5px}.smoke-scale-labels span{text-align:center;line-height:1.25}.wifi-tag{display:inline-flex;align-items:center;gap:5px}a{color:#2467a6}.btn.secondary[href="/wifi"]{text-align:center}.technical-input{width:78px;padding:7px;border:1px solid #dce2e9;border-radius:8px;font-size:14px;text-align:center}.technical-setting{display:flex;align-items:center;justify-content:space-between;gap:10px;padding:10px 0;border-bottom:1px solid #e6eaf0;font-size:14px}.sensor-heading{margin-bottom:5px;font-size:21px;font-weight:800;line-height:1.2}.sensor-heading .sensor-icon{font-size:25px;vertical-align:-2px;margin-right:4px}details>summary{list-style:none}details>summary::-webkit-details-marker{display:none}.footer{text-align:center;color:var(--muted);font-size:11px;padding:10px}@media(max-width:390px){body{padding:9px}.card{padding:14px}.grid{gap:8px}.foodcard{padding:12px}}
.status-icon svg{display:block}.tag.status-pill{background:#e8710a;color:#fff!important}.tag.status-pill.green{background:#15965a}.tag.status-pill.blue{background:#2876c7}
.sensor-heading{white-space:nowrap;font-size:clamp(13px,4vw,19px)}.sensor-heading .sensor-icon{font-size:1.1em}</style></head><body><div class="container"><div class="header"><div class="logo"><span>🔥</span> FUMAGE A FROID</div><button id="technicalToggle" class="gear-button" type="button" aria-label="Afficher ou masquer les détails techniques" aria-expanded="false" onclick="toggleTechnicalDetails()">⚙️</button></div>
<div id="preheatOffer" class="card hidden"><div class="title">Conditionnement du capteur MQ-2</div><p class="muted" id="preheatOfferText">Conditionnement initial de 24 h. Il peut être interrompu puis repris ultérieurement.</p><button class="btn" id="preheatStartButton" onclick="post('/preheat/start')">Lancer le conditionnement</button><button class="btn secondary" id="preheatRestartButton" class="btn secondary hidden" onclick="if(confirm('Recommencer les 24 h depuis zéro ? Le temps déjà effectué sera effacé.'))post('/preheat/restart')">Recommencer depuis zéro</button><button class="btn secondary" onclick="if(confirm('Passer le conditionnement initial ?'))post('/preheat/skip')">Passer cette étape</button></div>
<div id="preheatRun" class="card hidden"><div class="title">Conditionnement initial</div><p class="muted">Le capteur MQ-2 effectue son conditionnement. Vous pouvez consulter cette page pendant l'opération.</p><div class="row"><b id="preheatPct">0 %</b><span id="preheatLeft">--</span></div><div class="progress"><div id="preheatBar" class="bar orange"></div></div><div class="row"><span>Valeur MQ-2</span><b id="preheatMq">---</b></div><button class="btn danger" onclick="if(confirm('Mettre le conditionnement en pause ? Le temps déjà effectué sera conservé.'))post('/preheat/abort')">Interrompre / mettre en pause</button></div>
<div id="stepPanel" class="hidden"><div class="step" id="stepLabel">Étape 1 sur 2</div><div class="dots"><i class="dot" id="dot1"></i><i class="dot" id="dot2"></i></div></div>
<div id="foodStep" class="hidden"><div class="card"><div class="title">Que souhaitez-vous fumer ?</div><p class="muted">Choisissez une catégorie, puis un aliment.</p><p id="foodCatalogStatus" class="hidden" style="margin:10px 0 12px"><span class="tag green">Liste des aliments mis à jour depuis Internet</span></p><div id="groups" class="grid"></div><div id="foodDetail" class="hidden"><hr style="border:0;border-top:1px solid #e6eaf0;margin:16px 0"><h3 id="groupTitle"></h3><p class="muted" id="groupDescription"></p><div id="foods" class="grid"></div><div id="durationControl" class="hidden" style="margin-top:16px"><div class="row"><b>Durée de fumage souhaitée</b><strong id="durationValue">-- h</strong></div><input id="durationSlider" type="range" min="1" max="48" step="1" value="1" style="width:100%;accent-color:var(--blue)" oninput="updateDurationLabel()"><p class="muted" id="durationText"></p></div><button id="foodContinue" class="btn" disabled onclick="chooseFood()">Continuer</button></div></div></div>
<div id="calStep" class="hidden"><div class="card status wait"><div class="title">Attendez une fumée satisfaisante</div><p class="muted">Vérifiez que la fumée est présente et stable, puis lancez la calibration. La calibration dure 5 minutes.</p><div class="row"><span>Niveau de fumée</span><b id="calMq">---</b></div><div class="row"><span>Seuil actuel</span><b id="calThreshold">Non défini</b></div><div id="calProgressBox" class="hidden"><div class="row"><b id="calProgress">Calibration</b><span id="calPercent">0 %</span></div><div class="progress"><div id="calBar" class="bar blue"></div></div></div><button id="calButton" class="btn" onclick="post('/calibrate')">Lancer la calibration</button><button id="calCancel" class="btn danger hidden" onclick="if(confirm('Annuler la calibration ?'))post('/calibrate/cancel')">Annuler la calibration</button><button class="btn secondary" onclick="if(confirm('Revenir au choix de l’aliment ? Le minuteur sera réinitialisé.'))post('/food/back')">Retour</button></div></div>
<div id="dashboard" class="hidden"><div class="grid"><div class="card"><div class="sensor-heading"><span class="sensor-icon">🌡</span>Température</div><div class="value"><span id="temperature" class="temp-pill">--.- °C</span></div><div id="temperatureExplanation" class="explain">En attente d'une mesure.</div><div><span id="temperatureStatus" class="tag red hidden">Dernière valeur connue</span></div></div><div class="card"><div class="sensor-heading"><span class="sensor-icon">☁</span>Niveau de fumée</div><div><span id="smokeText" class="tag smoke-pill">En attente</span></div></div></div>
<div class="card"><div class="title"><span id="timerStatus" class="tag status-pill"><span class="status-icon" aria-hidden="true"><svg width="25" height="25" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M6.7 18C4.1 18 2 16 2 13.5S4.1 9 6.7 9c.4-1.8 1.8-3.2 3.7-3.8 1.9-.5 3.9-.2 5.4 1s2.2 3 1.9 4.8h1a3.5 3.5 0 0 1 0 7z"/></svg></span><span id="timerStatusText">Surveillance active</span></span></div><div class="row"><span>Aliment</span><b id="foodName">---</b></div><div class="row"><span>Durée totale</span><b id="smokeTotal">---</b></div><div class="row"><span>Temps écoulé</span><b id="smokeElapsed">---</b></div><div class="row"><span>Temps restant</span><b id="smokeRemaining">---</b></div><div class="progress"><div id="smokeTimerBar" class="bar"></div></div></div>
<div class="card"><div class="title">Surveillance de la fumée</div><div class="row"><span>Niveau de fumée</span><b id="mq2">---</b></div><div class="row"><span>Seuil minimum</span><b id="threshold">---</b></div><div class="progress"><div id="smokeBar" class="bar"></div></div><div class="smoke-scale"><div class="smoke-scale-track"></div><div id="smokeScaleMarker" class="smoke-scale-marker" aria-label="Position du niveau de fumée"></div><div class="smoke-scale-labels"><span id="smokeLowLabel">Insuffisant<br>(&lt; seuil − 15 %)</span><span id="smokeNearLabel">Proche<br>(seuil − 15 % à seuil)</span><span id="smokeGoodLabel">Suffisant<br>(≥ seuil)</span></div></div><div class="muted"><span id="variation">--</span> % par rapport au seuil.</div><button class="btn secondary" type="button" onclick="resetThreshold()">Redéfinir le seuil</button></div>
<div class="card"><div class="title">État des équipements</div><div class="row"><span>Sonde de température</span><span id="dsStatus" class="tag">---</span></div><div class="row"><span>Capteur de fumée</span><span id="mqStatus" class="tag">---</span></div><div class="row"><span>Réseau</span><span id="wifiStatus" class="tag">---</span></div></div>
<div class="card"><button id="stopMonitoringButton" class="btn danger" type="button" onclick="stopMonitoring()">Stopper la surveillance</button></div></div>
<div id="technicalPanel" class="hidden"><div class="card"><details id="technicalDetails"><summary class="title">Détails techniques</summary><div class="row"><span>État du système</span><b id="technicalState">---</b></div><div class="row"><span>Valeur ADC MQ-2</span><b id="technicalMQ2">---</b></div><div class="row"><span>Seuil minimum</span><b id="technicalThreshold">---</b></div><div class="technical-setting"><label for="smokeMarginInput">Marge « proche du seuil » (%)</label><input id="smokeMarginInput" class="technical-input" type="number" min="1" max="50" step="1" value="15"></div><button class="btn secondary" onclick="saveSmokeMargin()">Enregistrer la marge</button><div class="muted">Valeur autorisée : 1 à 50 %. Elle est conservée en mémoire après redémarrage.</div><div class="row"><span>Moyenne calibration</span><b id="technicalAverage">---</b></div><div class="row"><span>Mesures calibration</span><b id="technicalSamples">---</b></div><div class="row"><span>Température air (DHT22)</span><b id="technicalAirTemp">---</b></div><div class="row"><span>Humidité (DHT22)</span><b id="technicalHumidity">---</b></div><div class="row"><span>Valeur DS18B20</span><b id="technicalTemperature">---</b></div><div class="technical-setting"><label for="dsOffsetInput">Offset DS18B20 (°C)</label><input id="dsOffsetInput" class="technical-input" type="number" min="-10" max="10" step="0.1" value="0" oninput="this.dataset.edit=1"></div><button class="btn secondary" onclick="saveDsOffset()">Enregistrer l’offset</button><div class="muted">De −10 à +10 °C, ajouté à la mesure. Conservé après redémarrage.</div><div class="row"><span>Erreurs DS18B20</span><b id="dsErrors">0</b></div><div class="row"><span>Uptime NodeMCU</span><b id="uptime">---</b></div><div class="row"><span>Réseau</span><b id="technicalNetwork">---</b></div><div class="row"><span>Adresse IP</span><b id="technicalIP">---</b></div><button class="btn secondary" onclick="if(confirm('Relancer le conditionnement MQ-2 de 24 h depuis zéro ? Le seuil actuel et les identifiants Wi-Fi seront conservés, mais la session de fumage en cours sera arrêtée.'))post('/preheat/restart')">Relancer le conditionnement 24 h</button><a class="btn secondary" style="text-decoration:none" href="/wifi">Configurer le Wi-Fi</a></details></div></div>
<div class="footer">FUMAGE A FROID · Mise à jour automatique <span id="lastUpdate"></span></div></div>
<script>
let catalog=null,groupSelected=-1,foodSelected=-1;
function toggleTechnicalDetails(){let p=el('technicalPanel'),b=el('technicalToggle'),visible=p.classList.toggle('hidden')===false;b.setAttribute('aria-expanded',visible?'true':'false')}
function stopMonitoring(){if(Number(el('smokeRemaining').dataset.remaining||0)===0){post('/food/back');return}if(confirm('Arrêter la surveillance et revenir au choix de l’aliment ? Le minuteur sera réinitialisé.'))post('/food/back')}
function el(id){return document.getElementById(id)}function show(id,on){el(id).classList.toggle('hidden',!on)}function txt(id,v){el(id).textContent=v}function tag(id,v,c){txt(id,v);el(id).className='tag '+(c||'')}
function fmt(ms){let s=Math.floor(ms/1000),h=Math.floor(s/3600),m=Math.floor((s%3600)/60);return h+' h '+m+' min'}
function fmtS(ms){return fmt(ms)+' '+Math.floor(ms/1000)%60+' s'}
function smokePosition(value,threshold,margin){if(threshold<=0)return 0;let lower=threshold*(1-margin/100),upper=threshold*(1+margin/100);if(value<lower)return Math.max(0,Math.min(33.333,value/lower*33.333));if(value<threshold)return 33.333+Math.min(33.333,(value-lower)/(threshold-lower)*33.333);return 66.666+Math.min(33.334,(value-threshold)/(upper-threshold)*33.334)}
async function saveSmokeMargin(){let v=parseInt(el('smokeMarginInput').value,10);if(!Number.isFinite(v)||v<1||v>50){alert('La marge doit être comprise entre 1 et 50 %.');return}await post('/smoke/margin','margin='+v)}
async function saveDsOffset(){let i=el('dsOffsetInput'),v=parseFloat(i.value);if(!Number.isFinite(v)||v<-10||v>10){alert('L’offset doit être compris entre -10 et +10 °C.');return}await post('/ds18b20/offset','offset='+v);delete i.dataset.edit;await refresh()}
async function resetThreshold(){if(confirm('Souhaitez-vous redéfinir le seuil de fumée en vous basant sur le niveau actuel ?'))await post('/smoke/threshold')}
async function post(url,body=''){try{await fetch(url,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});await refresh()}catch(e){alert('Communication impossible avec le fumoir.')}}
async function loadFoods(){try{let response=await fetch('/foods');catalog=await response.json();show('foodCatalogStatus',response.headers.get('X-Food-Catalog-Updated')==='1');renderGroups()}catch(e){show('foodCatalogStatus',false);txt('groups','Catalogue indisponible')}}
function renderGroups(){let root=el('groups');root.innerHTML='';catalog.cold_smoker.forEach((g,i)=>{let b=document.createElement('button');b.className='foodcard'+(i===groupSelected?' selected':'');b.innerHTML='<div style="display:flex;align-items:center;gap:10px"><div class="foodicon">'+g.icon+'</div><div class="foodname">'+g.name+'</div></div><small class="food-duration">'+g.foods.length+' aliment(s)</small>';b.onclick=()=>selectGroup(i);root.appendChild(b)})}
function formatDuration(minutes){let h=Math.floor(minutes/60),m=minutes%60;if(h&&m)return h+' h '+m+' min';if(h)return h+' h';return m+' min'}
function getFoodDuration(food){let d=food.duration_minutes||food.duration_hours;if(!d)return null;let factor=food.duration_minutes?1:60;return {min:Number(d.min)*factor,max:Number(d.max)*factor}}
function selectGroup(i){groupSelected=i;foodSelected=-1;let g=catalog.cold_smoker[i];txt('groupTitle',g.icon+' '+g.name);txt('groupDescription',g.description);let slider=el('durationSlider');let root=el('foods');root.innerHTML='';show('durationControl',false);g.foods.forEach((f,j)=>{let range=getFoodDuration(f);let b=document.createElement('button');b.className='foodcard';b.innerHTML='<div class="foodname">'+f.name+'</div>'+(range?'<small class="food-duration">'+formatDuration(range.min)+' à '+formatDuration(range.max)+'</small>':'<small class="food-duration">Durée non définie</small>');b.disabled=!range||!Number.isInteger(range.min)||!Number.isInteger(range.max)||range.min<1||range.max<range.min||range.max>65535;b.onclick=()=>{foodSelected=j;[...root.children].forEach((x,k)=>x.classList.toggle('selected',k===j));slider.min=range.min;slider.max=range.max;slider.step=1;slider.value=range.max;txt('durationText','Réglage possible : '+formatDuration(range.min)+' à '+formatDuration(range.max)+', à la minute près.');updateDurationLabel();show('durationControl',true);el('foodContinue').disabled=false};root.appendChild(b)});show('foodDetail',true);renderGroups();el('foodContinue').disabled=true}
function updateDurationLabel(){txt('durationValue',formatDuration(Number(el('durationSlider').value)))}
async function chooseFood(){if(groupSelected<0||foodSelected<0)return;await post('/food/select','group='+groupSelected+'&food='+foodSelected+'&duration='+el('durationSlider').value)}
function showStep(d){let pre=d.stateCode===5||d.stateCode===0;let run=d.stateCode===0&&d.preheatStatus===1;show('preheatOffer',d.stateCode===5);show('preheatRun',run);if(d.stateCode===5){let paused=d.preheatElapsed>0;txt('preheatOfferText',paused?'Conditionnement interrompu après '+fmt(d.preheatElapsed)+'. Vous pouvez reprendre là où vous en étiez ou recommencer les 24 h depuis zéro.':'Conditionnement initial de 24 h du capteur MQ-2. Il peut être interrompu puis repris ultérieurement.');txt('preheatStartButton',paused?'Reprendre le conditionnement':'Lancer le conditionnement');show('preheatRestartButton',paused)}let step=d.stateCode===6?1:(d.stateCode===1||d.stateCode===2||d.stateCode===3||d.stateCode===7?2:3);show('stepPanel',!pre&&step!==3);show('foodStep',d.stateCode===6);show('calStep',d.stateCode===1||d.stateCode===2||d.stateCode===3||d.stateCode===7);show('dashboard',d.stateCode===4);if(!pre){txt('stepLabel','Étape '+step+' sur 2');for(let i=1;i<=2;i++)el('dot'+i).classList.toggle('active',i<=step)}if(d.stateCode===1||d.stateCode===7){show('calButton',true);show('calCancel',false);show('calProgressBox',false)}else if(d.stateCode===2||d.stateCode===3){show('calButton',false);show('calCancel',true);show('calProgressBox',true)}else{show('calButton',false);show('calCancel',false)}}
function update(d){
showStep(d);
let networkName=d.clientNetwork==='hotspot'?'Hotspot':'Domestique';
tag('wifiStatus',networkName,d.clientNetwork==='hotspot'?'':'green');
if(d.stateCode===0&&d.preheatStatus===1){let p=Math.min(100,d.preheatElapsed/d.preheatTotal*100);txt('preheatPct',p.toFixed(1)+' %');txt('preheatLeft','Restant : '+fmt(d.preheatRemaining));el('preheatBar').style.width=p+'%';txt('preheatMq',d.mq2)}
txt('calMq',d.mq2);txt('calThreshold',d.threshold>0?d.threshold:'Non défini');
if(d.stateCode===2||d.stateCode===3){let p=d.stateCode===2?Math.min(100,d.calibrationElapsed/300000*100):Math.min(100,d.calibrationCount/100*100);txt('calProgress',d.stateCode===2?'Calibration':'Échantillonnage : '+d.calibrationCount+'/100');txt('calPercent',p.toFixed(0)+' %');el('calBar').style.width=p+'%'}
txt('technicalState',d.state||'---');txt('technicalMQ2',d.mq2);txt('technicalThreshold',d.threshold>0?d.threshold:'Non défini');if(document.activeElement!==el('smokeMarginInput'))el('smokeMarginInput').value=d.smokeMarginPercent||15;el('smokeLowLabel').innerHTML='Insuffisant<br>(&lt; seuil − '+(d.smokeMarginPercent||15)+' %)';el('smokeNearLabel').innerHTML='Proche<br>(seuil − '+(d.smokeMarginPercent||15)+' % à seuil)';el('smokeGoodLabel').innerHTML='Suffisant<br>(≥ seuil)';txt('technicalAverage',Number(d.calibrationAverage||0).toFixed(2));txt('technicalSamples',d.calibrationCount);txt('technicalAirTemp',d.dhtOK?d.airTemp.toFixed(1)+' °C':'Défaut / indisponible');txt('technicalHumidity',d.dhtOK?d.humidity.toFixed(1)+' %':'Défaut / indisponible');txt('dsErrors',d.dsErrors);if(!el('dsOffsetInput').dataset.edit&&document.activeElement!==el('dsOffsetInput'))el('dsOffsetInput').value=d.dsOffset;txt('technicalTemperature',d.temperatureAvailable?d.temperature.toFixed(1)+' °C'+(d.temperatureOK?'':' · Dernière valeur connue'):'Défaut / indisponible');txt('uptime',fmtUptime(d.uptime));txt('technicalNetwork',networkName);txt('technicalIP',d.ip||'---');
if(d.stateCode===4){
  txt('temperature',d.temperatureAvailable?d.temperature.toFixed(1)+' °C':'--.- °C');
  let tempClass='red',tempText='Température inférieure au minimum conseillé (10 °C).';
  if(d.temperatureAvailable){if(d.temperature>20){tempClass='red';tempText='Température trop élevée : ne pas dépasser 20 °C.';}else if(d.temperature>=15){tempClass='';tempText='Plage idéale : 15 à 20 °C.';}else if(d.temperature>=10){tempClass='orange';tempText='Minimum conseillé : autour de 10 à 15 °C.';}}
  el('temperature').className='temp-pill '+tempClass;
  txt('temperatureExplanation',d.temperatureAvailable?tempText:'Aucune mesure de température disponible.');
  if(d.temperatureOK){show('temperatureStatus',false);}else if(d.temperatureAvailable){tag('temperatureStatus','Dernière valeur connue','red');show('temperatureStatus',true);}else{show('temperatureStatus',false);}
  txt('mq2',d.mq2);txt('threshold',d.threshold>0?d.threshold:'---');
  let smokeMargin=d.smokeMarginPercent||15;let smokeLower=d.threshold*(1-smokeMargin/100);let smokeColor=d.mqFault?'red':(d.threshold<=0||d.mq2<smokeLower?'red':(d.mq2<d.threshold?'orange':'green'));
  let smokeLabel=d.mqFault?'Indisponible':(d.threshold<=0?'Seuil non défini':(d.mq2<smokeLower?'Insuffisant':(d.mq2<d.threshold?'Proche du seuil':'Suffisant')));
  tag('smokeText',smokeLabel,smokeColor);el('smokeText').classList.add('smoke-pill');
  tag('dsStatus',d.temperatureOK?'OK':(d.temperatureAvailable?'Dernière valeur connue':'Défaut'),d.temperatureOK?'green':'red');
  tag('mqStatus',d.mqFault?'Défaut':'OK',d.mqFault?'red':'green');
  let p=smokePosition(d.mq2,d.threshold,smokeMargin);el('smokeBar').style.width=p+'%';el('smokeBar').className='bar '+(smokeColor==='red'?'red':(smokeColor==='orange'?'orange':''));el('smokeScaleMarker').style.left=p+'%';
  txt('variation',d.variation.toFixed(1));txt('foodName',d.foodLabel||'---');txt('smokeTotal',fmtS(d.smokingTotal));txt('smokeElapsed',fmtS(d.smokingElapsed));txt('smokeRemaining',fmtS(d.smokingRemaining));el('smokeTimerBar').style.width=(d.smokingTotal?100*(d.smokingTotal-d.smokingRemaining)/d.smokingTotal:0)+'%';
  let timerLabel=d.smokingRemaining===0?'Temps de fumage atteint':(d.smokingPaused?'En pause, fumée insuffisante':'Fumage en cours...');
  let timerColor=d.smokingRemaining===0?'blue':(d.smokingPaused?'':'green');
  el('timerStatus').className='tag status-pill '+timerColor;txt('timerStatusText',timerLabel);let timerIcon=d.smokingRemaining===0?'<svg width="25" height="25" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><circle cx="12" cy="12" r="9"/><path d="M9 12l2 2 4-4"/></svg>':(d.smokingPaused?'<svg width="25" height="25" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><rect x="6" y="5" width="4" height="14" rx="1"/><rect x="14" y="5" width="4" height="14" rx="1"/></svg>':'<svg width="25" height="25" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M6.7 18C4.1 18 2 16 2 13.5S4.1 9 6.7 9c.4-1.8 1.8-3.2 3.7-3.8 1.9-.5 3.9-.2 5.4 1s2.2 3 1.9 4.8h1a3.5 3.5 0 0 1 0 7z"/></svg>');el('timerStatus').querySelector('.status-icon').innerHTML=timerIcon;el('smokeRemaining').dataset.remaining=d.smokingRemaining;let stopButton=el('stopMonitoringButton');if(d.smokingRemaining===0){txt('stopMonitoringButton','Retour');stopButton.className='btn secondary';}else{txt('stopMonitoringButton','Stopper la surveillance');stopButton.className='btn danger';}

}
txt('lastUpdate','· '+new Date().toLocaleTimeString())}
function fmtUptime(ms){let s=Math.floor((ms||0)/1000),d=Math.floor(s/86400),h=Math.floor((s%86400)/3600),m=Math.floor((s%3600)/60),sec=s%60;return (d?d+' j ':'')+h+' h '+m+' min '+sec+' s'}
async function refresh(){try{let d=await (await fetch('/data')).json();update(d)}catch(e){txt('lastUpdate','· Déconnecté')}}
loadFoods();refresh();setInterval(refresh,1000);
</script></body></html>
)rawliteral";

// ============================================================
// 20. PAGE DE CONFIGURATION WIFI
// ============================================================

const char WIFI_PAGE[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="fr">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Configuration Wi-Fi - Monitoring fumage à froid</title>
<style>
body {
  margin:0;
  padding:20px;
  background:#f3f5f8;
  color:#202936;
  font-family:Arial,sans-serif;
}
.container {max-width:450px;margin:35px auto;}
.card {
  background:white;
  border-radius:16px;
  padding:22px;
  box-shadow:0 2px 10px rgba(0,0,0,.05);
}
h2 {margin-top:0;}
p {font-size:13px;color:#788493;line-height:1.5;}
label {display:block;font-size:13px;font-weight:bold;margin-top:18px;}
input {
  width:100%;
  box-sizing:border-box;
  padding:13px;
  margin-top:7px;
  border:1px solid #dce2e9;
  border-radius:9px;
  font-size:15px;
}
button {
  width:100%;
  padding:14px;
  margin-top:22px;
  border:0;
  border-radius:10px;
  background:#253447;
  color:white;
  font-weight:bold;
  font-size:15px;
}
a {color:#2467a6;font-size:13px;}
.info {
  padding:12px;
  border-radius:9px;
  background:#e5f6ed;
  color:#15965a;
  font-size:12px;
  line-height:1.5;
}
</style>
</head>
<body>
<div class="container">
<div class="card">
  <h2>📶 Configuration Wi-Fi</h2>

  <p>
    Renseignez les identifiants de votre réseau domestique.
    Ils seront enregistrés dans le fumoir et conservés après
    une coupure de courant.
  </p>

  <div class="info">
    Le hotspot de configuration restera actif même après
    la connexion au réseau domestique.
  </div>

  <form method="POST" action="/savewifi">

    <label for="ssid">Nom du réseau Wi-Fi (SSID)</label>
    <input
      id="ssid"
      name="ssid"
      type="text"
      maxlength="32"
      required
      autocomplete="off"
      value="%SSID%"
    >

    <label for="password">Mot de passe Wi-Fi</label>
    <input
      id="password"
      name="password"
      type="password"
      maxlength="63"
      autocomplete="new-password"
      placeholder="Nouveau mot de passe"
    >

    <p>
      Si votre réseau est ouvert, laissez le mot de passe vide.
      Pour conserver le mot de passe actuel, laissez également
      ce champ vide.
    </p>

    <button type="submit">Enregistrer et connecter</button>

  </form>

  <p><a href="/">Retour au tableau de bord</a></p>
</div>
</div>
</body>
</html>
)rawliteral";

// ============================================================
// 21. SERVEUR WEB : TABLEAU DE BORD
// ============================================================

void handleRoot() {

  server.send_P(
    200,
    "text/html; charset=utf-8",
    MAIN_PAGE
  );
}

void handleData() {
  String json = "{";
  json += "\"state\":\"" + String(getStateName()) + "\",";
  json += "\"stateCode\":" + String(getStateCode()) + ",";
  json += "\"uptime\":" + String(millis()) + ",";
  json += "\"preheatStatus\":" + String((uint8_t)preheatStatus) + ",";
  json += "\"preheatElapsed\":" + String((unsigned long)preheatElapsed) + ",";
  json += "\"preheatRemaining\":" + String((unsigned long)getPreheatRemaining()) + ",";
  json += "\"preheatTotal\":" + String((unsigned long)INITIAL_PREHEAT_MS) + ",";
  json += "\"wifiConnected\":" + String(wifiConnected ? "true":"false") + ",";
  json += "\"fallbackAP\":" + String(fallbackAPActive ? "true":"false") + ",";
  // Le mode affiché dépend du réseau utilisé par le navigateur qui appelle /data.
  IPAddress clientIP = server.client().remoteIP();
  IPAddress apIP = WiFi.softAPIP();
  bool clientOnHotspot = fallbackAPActive &&
      clientIP[0] == apIP[0] && clientIP[1] == apIP[1] && clientIP[2] == apIP[2];
  json += "\"clientNetwork\":\"" + String(clientOnHotspot ? "hotspot" : "home") + "\",";
  json += "\"ip\":\"" + String(wifiConnected ? WiFi.localIP().toString() : WiFi.softAPIP().toString()) + "\",";
  json += "\"temperatureOK\":" + String(temperatureOK ? "true":"false") + ",";
  json += "\"temperatureAvailable\":" + String(hasLastValidTemperature ? "true":"false") + ",";
  json += "\"temperature\":" + String(hasLastValidTemperature ? temperature : 0.0, 2) + ",";
  json += "\"dsOffset\":" + String(dsOffset, 1) + ",";
  json += "\"dsErrors\":" + String(dsErrors) + ",";
  json += "\"mq2\":" + String(mq2Raw) + ",";
  json += "\"threshold\":" + String(smokeThreshold) + ",";
  json += "\"smokeMarginPercent\":" + String(smokeProximityPercent) + ",";
  json += "\"variation\":" + String(smokeVariation,2) + ",";
  json += "\"smokeAlert\":" + String(smokeAlert ? "true":"false") + ",";
  json += "\"mqFault\":" + String(mq2SensorFault ? "true":"false") + ",";
  json += "\"sensorFault\":" + String(hasSensorFault() ? "true":"false") + ",";
  json += "\"calibrationCount\":" + String(calibrationCount) + ",";
  json += "\"calibrationAverage\":" + String(calibrationAverage,2) + ",";
  json += "\"calibrationElapsed\":" + String((unsigned long)(systemState==STABILIZATION ? millis()-calibrationStartTime : 0)) + ",";
  json += "\"dhtOK\":" + String(dhtOK ? "true":"false") + ",";
  json += "\"airTemp\":" + String(dhtOK ? airTemperature : 0.0,1) + ",";
  json += "\"humidity\":" + String(dhtOK ? airHumidity : 0.0,1) + ",";
  json += "\"smokingActive\":" + String(smokingActive ? "true":"false") + ",";
  json += "\"smokingPaused\":" + String(smokingPaused ? "true":"false") + ",";
  json += "\"smokingRemaining\":" + String(smokingRemainingMs) + ",";
  json += "\"smokingElapsed\":" + String(smokingElapsedMs) + ",";
  json += "\"smokingTotal\":" + String(smokingTotalMs) + ",";
  json += "\"foodLabel\":\"" + String(selectedFoodLabel) + "\"}";
  server.send(200, "application/json", json);
}

// ============================================================
// 22. SERVEUR WEB : CALIBRATION
// ============================================================

void handleCalibration() {

  if (!isCalibrationPossible()) {

    server.send(
      409,
      "text/plain",
      "Calibration impossible dans cet etat."
    );

    return;
  }

  startCalibration();

  server.send(
    200,
    "text/plain",
    "Calibration demarree. Calibration de 5 minutes."
  );
}

// ============================================================
// 22 bis. ACTIONS DES ETAPES
// ============================================================

void handlePreheatStart() { if (preheatStatus == PREHEAT_PENDING) { startPreheat(); server.send(200,"text/plain","OK"); } else server.send(409,"text/plain","Déjà traité"); }
void handlePreheatSkip() { skipPreheat(); server.send(200,"text/plain","OK"); }
void handlePreheatAbort() { interruptPreheat(); server.send(200,"text/plain","OK"); }
void handlePreheatRestart() { restartPreheat(); server.send(200,"text/plain","OK"); }
void handleFoodSelect() {
  if (!server.hasArg("group") || !server.hasArg("food")) { server.send(400,"text/plain","Choix manquant"); return; }
  int g=server.arg("group").toInt(), f=server.arg("food").toInt();
  JsonDocument doc; if (!loadFoodCatalog(doc)) { server.send(500,"text/plain","Catalogue invalide"); return; }
  JsonArray groups=doc["cold_smoker"].as<JsonArray>();
  if (g<0 || g>=groups.size()) { server.send(400,"text/plain","Groupe invalide"); return; }
  JsonArray foods=groups[g]["foods"].as<JsonArray>();
  if (f<0 || f>=foods.size()) { server.send(400,"text/plain","Aliment invalide"); return; }
  JsonObject selectedFood=foods[f].as<JsonObject>();
  uint32_t minDuration=0, maxDuration=0;
  if (!getFoodDurationRange(selectedFood,minDuration,maxDuration)) { server.send(400,"text/plain","Durée non définie pour cet aliment"); return; }
  uint32_t chosenDuration=server.hasArg("duration") ? (uint32_t)server.arg("duration").toInt() : maxDuration;
  if (chosenDuration<minDuration || chosenDuration>maxDuration || chosenDuration>65535UL) { server.send(400,"text/plain","Durée invalide pour cet aliment"); return; }
  selectedFoodGroup=g; selectedFoodIndex=f; selectedSmokingDurationMinutes=(uint16_t)chosenDuration;
  updateSelectedFoodLabel(); smokingActive=false; smokingPaused=true; smokingRemainingMs=0; smokingTotalMs=0;
  systemState=WAIT_CALIBRATION; saveEEPROM(); server.send(200,"text/plain","OK");
}
void handleFoodBack() {
  smokingActive=false; smokingPaused=true; smokingRemainingMs=0; smokingTotalMs=0;
  systemState=FOOD_SELECTION; saveEEPROM(); server.send(200,"text/plain","OK");
}
void handleCalibrationCancel() { abortCalibration("Annulee par utilisateur"); server.send(200,"text/plain","OK"); }
void handleFoods() {
  server.sendHeader("X-Food-Catalog-Updated", externalFoodCatalogUpdated ? "1" : "0");
  // Le JSON complet est deja valide : le transmettre directement evite de
  // le reparser puis de le recopier en RAM sur l'ESP8266.
  if (externalFoodJson.length() > 0) {
    server.send(200, "application/json", externalFoodJson);
  } else {
    server.send_P(200, "application/json", FOOD_JSON);
  }
}

// ============================================================
// 23. SERVEUR WEB : CONFIGURATION WIFI
// ============================================================

void handleWiFiPage() {
  String page = FPSTR(WIFI_PAGE);
  page.replace("%SSID%", String(wifiConfig.ssid));
  if (strlen(wifiConfig.ssid) > 0) {
    page.replace("</form>", "</form><form method='POST' action='/forgetwifi' onsubmit=\"return confirm('Oublier les identifiants Wi-Fi ?')\"><button type='submit' class='danger'>Oublier le Wi-Fi</button></form>");
  }
  page.replace("</style>", ".danger{background:#b83232;color:white;border:0;border-radius:10px;padding:14px;width:100%;font-weight:bold;min-height:48px}</style>");
  server.send(200, "text/html; charset=utf-8", page);
}

void handleSaveWiFi() {

  if (!server.hasArg("ssid") || !server.hasArg("password")) {

    server.send(
      400,
      "text/plain",
      "Parametres manquants."
    );

    return;
  }

  String newSSID = server.arg("ssid");
  String newPassword = server.arg("password");

  newSSID.trim();

  if (newSSID.length() == 0 || newSSID.length() > 32) {

    server.send(
      400,
      "text/plain",
      "Le nom du reseau doit contenir entre 1 et 32 caracteres."
    );

    return;
  }

  // Mot de passe vide :
  // si un réseau était déjà enregistré, on conserve son mot de passe.
  if (newPassword.length() == 0 &&
      strlen(wifiConfig.ssid) > 0 &&
      newSSID.equals(wifiConfig.ssid)) {

    newPassword = String(wifiConfig.password);
  }

  if (newPassword.length() > 63) {

    server.send(
      400,
      "text/plain",
      "Le mot de passe est trop long."
    );

    return;
  }

  if (!saveWiFiConfig(newSSID, newPassword)) {

    server.send(
      500,
      "text/plain",
      "Erreur lors de la sauvegarde des identifiants."
    );

    return;
  }

  String response = R"rawliteral(
<!DOCTYPE html>
<html lang="fr">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Wi-Fi enregistré</title>
<style>
body{font-family:Arial;background:#f3f5f8;padding:20px;color:#202936}
.card{max-width:430px;margin:50px auto;background:white;padding:24px;border-radius:14px}
p{color:#788493;line-height:1.5;font-size:14px}
</style>
</head>
<body>
<div class="card">
<h2>Identifiants enregistrés</h2>
<p>Le fumoir va maintenant tenter de se connecter au réseau domestique.</p>
<p>Vous pouvez consulter le tableau de bord pendant cette opération.</p>
<p><a href="/">Retour au tableau de bord</a></p>
</div>
</body>
</html>
)rawliteral";

  server.send(
    200,
    "text/html; charset=utf-8",
    response
  );

  Serial.println();
  Serial.println("[WIFI] Nouvelle configuration recue");


  // Laisse le temps au navigateur de recevoir la réponse.
  // La connexion sera lancée dans loop().
  wifiConnectionAttempted = false;
  wifiConfigPending = true;
  lastWiFiRetry = millis();
}

void handleForgetWiFi() {
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false);
  if (mdnsStarted) { MDNS.end(); mdnsStarted=false; }
  memset(&wifiConfig,0,sizeof(wifiConfig));
  WiFiConfig emptyConfig; memset(&emptyConfig,0,sizeof(emptyConfig));
  EEPROM.put(WIFI_CONFIG_OFFSET,emptyConfig); EEPROM.commit();
  wifiConnected=false; wifiConnectionAttempted=false; wifiConnectStart=0; lastWiFiRetry=millis();
  startFallbackAP();
  server.send(200,"text/html; charset=utf-8", "<!doctype html><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'><title>Wi-Fi oublié</title><style>body{font-family:Arial;background:#f3f5f8;padding:20px}.card{max-width:460px;margin:40px auto;background:white;padding:24px;border-radius:14px}a,button{display:block;padding:14px;background:#253447;color:white;text-align:center;border-radius:10px;text-decoration:none}</style><div class='card'><h2>Wi-Fi oublié</h2><p>Reconnectez-vous au hotspot HOTSPOT_SMOKER, puis ouvrez 192.168.4.1.</p></div>");
}

void handleSmokeMargin() {
  if (!server.hasArg("margin")) { server.send(400, "text/plain", "Marge manquante"); return; }
  int value = server.arg("margin").toInt();
  if (value < 1 || value > 50) { server.send(400, "text/plain", "La marge doit être comprise entre 1 et 50 %."); return; }
  smokeProximityPercent = (uint8_t)value;
  saveEEPROM();
  server.send(200, "text/plain", "Marge enregistrée");
  Serial.printf("[MQ-2] Marge de proximité réglée à %u %%\n", smokeProximityPercent);
}

void handleThresholdReset() {
  if (systemState != MONITORING) { server.send(409, "text/plain", "Surveillance inactive"); return; }
  int level = analogRead(PIN_MQ2);
  if (level <= MQ2_ADC_MIN || level >= MQ2_ADC_MAX) { server.send(409, "text/plain", "Capteur de fumee en defaut"); return; }
  smokeThreshold = max(1, (int)round(level * 0.95)); // 5 % sous le niveau actuel
  mq2Raw = level;
  lastMQ2Read = millis() - MQ2_INTERVAL_MS; // recalcul immediat
  updateMQ2();
  saveEEPROM();
  server.send(200, "text/plain", "Seuil redefini");
  Serial.printf("[MQ-2] Seuil redefini a %d (niveau %d)\n", smokeThreshold, level);
}

void handleDsOffset() {
  if (!server.hasArg("offset")) { server.send(400, "text/plain", "Offset manquant"); return; }
  float value = server.arg("offset").toFloat();
  if (!isfinite(value) || fabs(value) > DS18B20_OFFSET_MAX) { server.send(400, "text/plain", "Offset hors limites"); return; }
  // Applique immediatement la correction a la derniere mesure.
  if (hasLastValidTemperature) temperature += value - dsOffset;
  dsOffset = value;
  saveEEPROM();
  server.send(200, "text/plain", "Offset enregistre");
  Serial.printf("[DS18B20] Offset regle a %.1f C\n", dsOffset);
}

// ============================================================
// 24. CONFIGURATION DU SERVEUR WEB
// ============================================================

void configureWebServer() {

  server.on("/", HTTP_GET, handleRoot);

  server.on("/data", HTTP_GET, handleData);
  server.on("/foods", HTTP_GET, handleFoods);
  server.on("/preheat/start", HTTP_POST, handlePreheatStart);
  server.on("/preheat/skip", HTTP_POST, handlePreheatSkip);
  server.on("/preheat/abort", HTTP_POST, handlePreheatAbort);
  server.on("/preheat/restart", HTTP_POST, handlePreheatRestart);
  server.on("/food/select", HTTP_POST, handleFoodSelect);
  server.on("/food/back", HTTP_POST, handleFoodBack);
  server.on("/calibrate/cancel", HTTP_POST, handleCalibrationCancel);
  server.on("/forgetwifi", HTTP_POST, handleForgetWiFi);
  server.on("/smoke/margin", HTTP_POST, handleSmokeMargin);
  server.on("/smoke/threshold", HTTP_POST, handleThresholdReset);
  server.on("/ds18b20/offset", HTTP_POST, handleDsOffset);

  server.on(
    "/calibrate",
    HTTP_POST,
    handleCalibration
  );

  server.on(
    "/wifi",
    HTTP_GET,
    handleWiFiPage
  );

  server.on(
    "/savewifi",
    HTTP_POST,
    handleSaveWiFi
  );

  server.onNotFound([]() {

    server.send(
      404,
      "text/plain",
      "Page introuvable"
    );
  });

  server.begin();

  Serial.println("[WEB] Serveur HTTP demarre");
}

// ============================================================
// 25. SETUP
// ============================================================

void setup() {

  Serial.begin(115200);
  delay(100);

  Serial.println();
  Serial.println("================================");
  Serial.println("       FUMOIR COLD");
  Serial.println("       NODEMCU ESP8266");
  Serial.println("================================");

  // LEDs
  pinMode(PIN_LED_SYSTEM, OUTPUT);
  pinMode(PIN_LED_CALIB, OUTPUT);
  pinMode(PIN_LED_SMOKE, OUTPUT);
  pinMode(PIN_LED_FAULT, OUTPUT);

  digitalWrite(PIN_LED_SYSTEM, LED_OFF);
  digitalWrite(PIN_LED_CALIB, LED_OFF);
  digitalWrite(PIN_LED_SMOKE, LED_OFF);
  digitalWrite(PIN_LED_FAULT, LED_OFF);

  // DS18B20
  ds18b20.begin();
  ds18b20.setWaitForConversion(false);
  ds18b20.setResolution(10);
  dsAddressValid = ds18b20.getAddress(dsAddress, 0);
  if (dsAddressValid) Serial.println("[DS18B20] Adresse detectee");
  else Serial.println("[DS18B20] Sonde non detectee au demarrage");

  // DHT22
  dht.begin();

  // EEPROM : données système et configuration Wi-Fi
  loadEEPROM();
  updateSelectedFoodLabel();
  loadWiFiConfig();

  // Temporisations
  unsigned long now = millis();

  lastPreheatUpdate = now;
  lastEEPROMSave = now;
  lastSmokingTick = now;
  lastSmokingSave = now;

  lastTemperatureRequest = now - DS18B20_INTERVAL_MS;
  lastMQ2Read = now - MQ2_INTERVAL_MS;
  lastDHTRead = now - DHT_INTERVAL_MS;

  // ----------------------------------------------------------
  // WIFI : UN SEUL MODE ACTIF A LA FOIS
  // ----------------------------------------------------------

  WiFi.persistent(false);
  WiFi.setAutoReconnect(false);

  if (strlen(wifiConfig.ssid) > 0) {
    // Demarrage directement en STA : aucun hotspot ne doit apparaitre.
    connectToHomeWiFi();
  } else {
    Serial.println("[WIFI] Aucun identifiant en EEPROM : hotspot uniquement");
    startFallbackAP();
  }

  // Serveur web
  configureWebServer();

  // Premiere conversion DS18B20
  if (dsAddressValid) {
    ds18b20.requestTemperatures();
    lastTemperatureRequest = millis();
    temperatureRequestTime = millis();
    dsConversionPending = true;
  }

  Serial.println();
  Serial.println("[SYSTEME] Initialisation terminee");

  Serial.print("[SYSTEME] Etat : ");
  Serial.println(getStateName());

  Serial.print("[WIFI] Mode au demarrage : ");
  Serial.println(fallbackAPActive ? "AP (hotspot uniquement)" : "STA (connexion domestique en cours)");
  if (fallbackAPActive) {
    Serial.print("[WIFI] Configuration : http://"); Serial.println(WiFi.softAPIP());
    Serial.print("[WIFI] Tableau de bord : http://"); Serial.println(WiFi.softAPIP());
  } else {
    Serial.println("[WIFI] Adresse domestique : http://smoker.local (apres connexion)");
  }

  Serial.println("================================");
}

// ============================================================
// 26. LOOP
// ============================================================

void loop() {

  // Serveur web
  server.handleClient();

  // Gestion Wi-Fi et mDNS
  updateWiFi();

  if (mdnsStarted) {
    MDNS.update();
  }

  // Capteurs
  updateTemperature();
  updateMQ2();
  updateDHT();

  // Conditionnement
  updatePreheat();

  // Calibration
  updateCalibration();

  // Minuteur de fumage (géré côté NodeMCU)
  updateSmokingTimer();

  // LEDs
  updateLEDs();

  // Moniteur serie
  printSerialStatus();

  // Sauvegarde periodique du conditionnement
  if (systemState == INITIAL_PREHEAT &&
      millis() - lastEEPROMSave >= EEPROM_SAVE_INTERVAL_MS) {

    saveEEPROM();
  }

  yield();
}
