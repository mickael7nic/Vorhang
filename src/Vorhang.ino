// ===== Bluetooth Low Energy (Nordic UART Service): 1 = an, 0 = aus =====
#define USE_BLE 0

#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <Update.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#if USE_BLE
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLE2902.h>
#endif
#include <PinButton.h>
#include <fauxmoESP.h>
#include "tr064_local.h"  // lokale Kopie mit lastError (Fehlergrund im Log)
#include <time.h>
#include <stdarg.h>

// https://werner.rothschopf.net/microcontroller/202208_esp32_relay_x8_en.htm

#define Pin_Links_On 32    // Relais #1
#define Pin_Links_Dir 33   // Relais #2
#define Pin_Rechts_On 25   // Relais #3
#define Pin_Rechts_Dir 26  // Relais #4
#define Pin_LED 23         // Status LED

#define RELAIS_PAUSE_MS      50UL       // Pause zwischen Dir- und On-Relais
#define REVERSE_PAUSE_MS     500UL      // Motor auslaufen lassen vor Richtungswechsel
#define MOTOR_MAX_MS         60000UL    // Nach 60 s ==> Motor AUS
#define ALEXA_DEBOUNCE_MS    2000UL     // pro Gerät
#define POLL_INTERVAL_MS     30000UL    // alle 30 s ein Gerät abfragen (Round Robin)
#define RESTART_HOUR         4          // täglicher Neustart um 4:00 Uhr (NTP), -1 = aus
#define WDT_TIMEOUT_MS       60000      // loop() hängt länger -> Watchdog-Neustart
#define HEAP_MIN             20000      // freier Heap darunter -> kontrollierter Neustart
#define WIFI_LOST_MAX_MS     120000UL   // so lange ohne WLAN -> Neustart
#define FRITZ_ERR_REINIT     3          // so viele Fehler in Folge -> TR-064 neu initialisieren
#define LOG_LINES 60
#define LOG_LEN   150

PinButton Links_Up(22);
PinButton Links_Down(21);
PinButton Rechts_Up(19);
PinButton Rechts_Down(18);

const char* SSID = "FRITZ!Box 7490";
const char* PASSWORD = "196019592004";
const char* USER = "omicron";
const char* USER_PASSWORD = "GuMiXa-01";
const char* FRITZBOX_IP = "192.168.55.254";
const int FRITZBOX_PORT = 49000;
const char* HA_SERVICE = "urn:dslforum-org:service:X_AVM-DE_Homeauto:1";

AsyncWebServer server(80);  // Weboberfläche + fauxmo (Alexa) teilen sich Port 80
TR064 connection(FRITZBOX_PORT, FRITZBOX_IP, USER, USER_PASSWORD);
fauxmoESP fauxmo;

typedef struct {
  String AIN;
  const char* name;
} UNIT;

UNIT unit[] = {
  { "00000 0000000", "Vorhang" },
  { "08761 0104108", "Computer" },
  { "08761 0027226", "Sound" },
  { "08761 0083547", "Projektor" },
  { "08761 0083552", "Poollicht" },
  { "11657 0029976", "Pool" },
  { "08761 0027227", "Garten" },
  { "11657 0100550", "Robby" },
  { "08761 0104109", "Test" },
};
constexpr int ELEMENTS = sizeof(unit) / sizeof(unit[0]);

// ---------------------------------------------------------------- Status
struct DevStatus {
  bool valid, present, on;
  float power, temp;
  unsigned long lastOk, lastMs;
  uint16_t errCnt;
  volatile int8_t pend;          // -1 = nichts, 0/1 = Schaltbefehl unterwegs
  unsigned long switchedAt;      // letzter erfolgreicher SetSwitch
  unsigned long recheckAt;       // verzögerte Kontrollabfrage
};
DevStatus dev[ELEMENTS] = {};

struct {
  bool known, online;
  uint32_t okCnt, errCnt;
  uint8_t errSeq;  // Fehler in Folge
  unsigned long lastOk, lastErr, lastMs;
} fritz = {};

unsigned long lastAlexa[ELEMENTS] = {};
volatile bool otaRunning = false;
volatile unsigned long otaLast = 0, restartAt = 0;
volatile bool otaPrepReq = false;

RTC_NOINIT_ATTR uint32_t otaMagic;  // überlebt ESP.restart() -> Meldung nach OTA
#define OTA_MAGIC 0x0DA7A0D5

// ---------------------------------------------------------------- Job-Queue
// Alexa-Callback läuft im AsyncTCP-Task -> dort keine blockierenden TR064-Aufrufe,
// sondern Auftrag in Queue legen und in loop() abarbeiten.
enum JobType : uint8_t { JOB_CURTAIN, JOB_SWITCH, JOB_INFO, JOB_CMD };
struct Job {
  JobType type;
  uint8_t id;
  bool state;
  char src;  // 'A' Alexa, 'W' Web, 'S' Start, 'P' Poll
  char cmd[16];  // JOB_CMD
};
QueueHandle_t jobQueue;
void bleNotify(const char* msg);

bool addJob(JobType t, uint8_t id, bool state, char src, const char* cmd = "") {
  Job j = { t, id, state, src, "" };
  strlcpy(j.cmd, cmd, sizeof(j.cmd));
  return xQueueSend(jobQueue, &j, 0) == pdTRUE;
}

// ---------------------------------------------------------------- Log
char logBuf[LOG_LINES][LOG_LEN];
int logHead = 0, logCount = 0;
SemaphoreHandle_t logMutex;  // logMsg wird aus loop() und AsyncTCP-Task aufgerufen

void timestamp(char* buf, size_t n) {
  time_t now = time(nullptr);
  if (now > 1700000000) {
    struct tm t;
    localtime_r(&now, &t);
    strftime(buf, n, "%d.%m. %H:%M:%S", &t);
  } else {
    snprintf(buf, n, "+%lus", millis() / 1000);
  }
}

void logMsg(const char* fmt, ...) {
  char msg[120], ts[24];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof(msg), fmt, ap);
  va_end(ap);
  timestamp(ts, sizeof(ts));
  xSemaphoreTake(logMutex, portMAX_DELAY);
  snprintf(logBuf[logHead], LOG_LEN, "%s  %s", ts, msg);
  Serial.println(logBuf[logHead]);

  logHead = (logHead + 1) % LOG_LINES;
  if (logCount < LOG_LINES) logCount++;
  xSemaphoreGive(logMutex);
}

int logIndex(int i) {  // i = 0 -> älteste Zeile
  return (logHead - logCount + i + LOG_LINES) % LOG_LINES;
}

// ---------------------------------------------------------------- Motoren
struct Motor {
  uint8_t pinOn, pinDir;
  const char* name;
  unsigned long since;
};
Motor motor[2] = { { Pin_Links_On, Pin_Links_Dir, "Links", 0 },
                   { Pin_Rechts_On, Pin_Rechts_Dir, "Rechts", 0 } };
enum { LINKS = 0, RECHTS = 1 };

bool motorLaeuft(int m) { return digitalRead(motor[m].pinOn); }
bool motorAuf(int m) { return digitalRead(motor[m].pinDir); }

void motorStop(int m) {
  if (motorLaeuft(m)) {
    digitalWrite(motor[m].pinOn, LOW);
    delay(RELAIS_PAUSE_MS);
  }
  digitalWrite(motor[m].pinDir, LOW);  // Richtungsrelais nur unter Strom umschalten -> nie
}

void motorStart(int m, bool auf) {
  if (motorLaeuft(m)) {
    if (motorAuf(m) == auf) return;  // läuft schon in diese Richtung
    motorStop(m);
    delay(REVERSE_PAUSE_MS);
  }
  digitalWrite(motor[m].pinDir, auf ? HIGH : LOW);
  delay(RELAIS_PAUSE_MS);
  digitalWrite(motor[m].pinOn, HIGH);
  motor[m].since = millis();
}

void motorToggle(int m, bool auf) {  // Verhalten wie bisher: läuft -> Stopp, steht -> Start
  if (motorLaeuft(m)) motorStop(m);
  else motorStart(m, auf);
}

// ---------------------------------------------------------------- Kommandos
bool Aktion(const char* str, const char* src = "BT") {
  if (!strcmp(str, "Links_Auf")) motorToggle(LINKS, true);
  else if (!strcmp(str, "Links_Ab")) motorToggle(LINKS, false);
  else if (!strcmp(str, "Rechts_Auf")) motorToggle(RECHTS, true);
  else if (!strcmp(str, "Rechts_Ab")) motorToggle(RECHTS, false);
  else if (!strcmp(str, "Links_Stop")) motorStop(LINKS);
  else if (!strcmp(str, "Rechts_Stop")) motorStop(RECHTS);
  else if (!strcmp(str, "Alle_Auf")) { motorStart(LINKS, true); motorStart(RECHTS, true); }
  else if (!strcmp(str, "Alle_Ab")) { motorStart(LINKS, false); motorStart(RECHTS, false); }
  else if (!strcmp(str, "Reset") || !strcmp(str, "Stop")) {
    motorStop(LINKS);
    motorStop(RECHTS);
  } else if (!strcmp(str, "Restart")) {
    logMsg("%s: Restart", src);
    delay(200);
    ESP.restart();
  } else if (!strcmp(str, "Test")) {
    for (int i = 1; i < ELEMENTS; i++) addJob(JOB_INFO, i, false, 'W');
  } else if (!strcmp(str, "Reconnect")) {
    return true;  // App-Kommando, nichts zu tun
  } else {
    logMsg("%s: Falsches Kommando '%s'", src, str);
    return false;
  }
  logMsg("%s: %s", src, str);
  return true;
}

// ---------------------------------------------------------------- FritzBox
void fritzResult(bool ok, unsigned long ms) {
  bool changed = !fritz.known || fritz.online != ok;
  fritz.known = true;
  fritz.online = ok;
  fritz.lastMs = ms;
  if (ok) { fritz.okCnt++; fritz.lastOk = millis(); fritz.errSeq = 0; }
  else    { fritz.errCnt++; fritz.lastErr = millis(); fritz.errSeq++; }
  if (changed) logMsg(ok ? "FritzBox: Verbindung OK (%lu ms)" : "FritzBox: KEINE Antwort (%lu ms)", ms);
}

bool fritzInfo(int id, bool verbose) {
  String params[][2] = { { "NewAIN", unit[id].AIN } };
  String req[][2] = { { "NewPresent", "" }, { "NewSwitchState", "" },
                      { "NewMultimeterPower", "" }, { "NewTemperatureCelsius", "" } };
  unsigned long t0 = millis();
  bool ok = connection.action(HA_SERVICE, "GetSpecificDeviceInfos", params, 1, req, 4);
  unsigned long ms = millis() - t0;
  String grund = connection.lastError;
  if (ok && req[0][1].length() == 0) { ok = false; grund = "leere Antwort"; }
  if (!ok && WiFi.status() != WL_CONNECTED) grund = "WLAN getrennt";
  if (!ok && grund.length() == 0) grund = "unbekannt";
  fritzResult(ok, ms);

  DevStatus& d = dev[id];
  d.lastMs = ms;
  if (!ok) {
    d.errCnt++;
    logMsg("%s: Abfrage FEHLER (%lu ms): %s", unit[id].name, ms, grund.c_str());  // immer loggen
    return false;
  }
  bool present = req[0][1] == "CONNECTED";
  bool on = req[1][1] == "ON";
  // Fritz!Box meldet direkt nach SetSwitch oft noch den alten Zustand -> 3 s lang dem Befehl glauben
  if (d.switchedAt && millis() - d.switchedAt < 3000) on = d.on;
  bool changed = !d.valid || d.present != present || d.on != on;
  d.valid = true;
  d.present = present;
  d.on = on;
  d.power = req[2][1].toInt() / 100.0f;
  d.temp = req[3][1].toInt() / 10.0f;
  d.lastOk = millis();
  if (verbose || changed)
    logMsg("%s: %s, %s, %.2f W, %.1f °C (%lu ms)", unit[id].name,
           present ? "erreichbar" : "DECT NICHT erreichbar", on ? "EIN" : "AUS", d.power, d.temp, ms);
  if (changed) fauxmo.setState((unsigned char)id, on, on ? 255 : 0);
  return true;
}

void fritzSwitch(int id, bool on) {
  String params[][2] = { { "NewAIN", unit[id].AIN }, { "NewSwitchState", on ? "ON" : "OFF" } };
  unsigned long t0 = millis();
  bool ok = connection.action(HA_SERVICE, "SetSwitch", params, 2);
  unsigned long ms = millis() - t0;
  fritzResult(ok, ms);
  if (ok) logMsg("%s -> %s: OK (%lu ms)", unit[id].name, on ? "EIN" : "AUS", ms);
  else logMsg("%s -> %s: FEHLER (%lu ms): %s", unit[id].name, on ? "EIN" : "AUS", ms,
              WiFi.status() != WL_CONNECTED ? "WLAN getrennt" : (connection.lastError.length() ? connection.lastError.c_str() : "unbekannt"));
  DevStatus& d = dev[id];
  if (ok) {
    d.on = on;
    d.valid = true;
    d.switchedAt = millis();
    d.recheckAt = millis() + 3500;  // Kontrollabfrage, wenn die Fritz!Box nachgezogen hat
    fauxmo.setState((unsigned char)id, on, on ? 255 : 0);
  } else {
    d.errCnt++;
  }
  d.pend = -1;
}

void processJob() {
  Job j;
  if (xQueueReceive(jobQueue, &j, 0) != pdTRUE) return;
  switch (j.type) {
    case JOB_CURTAIN:
      // Läuft der Vorhang, stoppt jeder Alexa-Befehl ihn nur (Halt auf halber Höhe).
      // Erst der nächste Befehl bei stehendem Vorhang fährt wieder.
      if (motorLaeuft(LINKS) || motorLaeuft(RECHTS)) Aktion("Stop", "Alexa");
      else Aktion(j.state ? "Alle_Ab" : "Alle_Auf", "Alexa");
      break;
    case JOB_SWITCH:
      logMsg("%s: %s %s", j.src == 'A' ? "Alexa" : "Web", unit[j.id].name, j.state ? "EIN" : "AUS");
      fritzSwitch(j.id, j.state);
      break;
    case JOB_INFO:
      fritzInfo(j.id, j.src != 'P');
      break;
    case JOB_CMD: {
      bool ok = Aktion(j.cmd, j.src == 'B' ? "BLE" : "Web");
      if (j.src == 'B') {  // Antwort an die App
        if (!ok) bleNotify("Falsches Kommando");
        else if (!strcmp(j.cmd, "Reset")) bleNotify(WiFi.localIP().toString().c_str());
        else bleNotify(j.cmd);
      }
      break;
    }
  }
}

// ---------------------------------------------------------------- BLE (Nordic UART Service)
// App schreibt Text-Kommandos ("Links_Auf\n" ...) auf RX, ESP antwortet per Notify auf TX.
#if USE_BLE
#define NUS_SERVICE "6E400001-B5A3-F393-E0A9-E50E24DCCA9E"
#define NUS_RX      "6E400002-B5A3-F393-E0A9-E50E24DCCA9E"
#define NUS_TX      "6E400003-B5A3-F393-E0A9-E50E24DCCA9E"

BLEServer* bleServer = nullptr;
BLECharacteristic* bleTx = nullptr;
volatile bool bleConnected = false;
bool bleActive = false;

void bleNotify(const char* msg) {  // max. 20 Byte (Default-MTU)
  if (!bleActive || !bleConnected) return;
  char b[21];
  strlcpy(b, msg, sizeof(b));
  bleTx->setValue((uint8_t*)b, strlen(b));
  bleTx->notify();
}

class BleServerCB : public BLEServerCallbacks {
  void onConnect(BLEServer* s) override { bleConnected = true; Serial.println("BLE: verbunden"); }
  void onDisconnect(BLEServer* s) override {
    bleConnected = false;
    Serial.println("BLE: getrennt");
    s->startAdvertising();  // wieder sichtbar für nächste Verbindung
  }
};

class BleRxCB : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override {  // läuft im BT-Task -> nur Queue
    String v = c->getValue();
    int start = 0;
    for (int i = 0; i <= (int)v.length(); i++) {
      if (i == (int)v.length() || v[i] == '\n' || v[i] == '\r' || v[i] == '\0') {
        String cmd = v.substring(start, i);
        cmd.trim();
        if (cmd.length() && cmd.length() < sizeof(Job::cmd)) addJob(JOB_CMD, 0, false, 'B', cmd.c_str());
        start = i + 1;
      }
    }
  }
};

void setup_BLE() {
  BLEDevice::init("Vorhang");
  bleServer = BLEDevice::createServer();
  bleServer->setCallbacks(new BleServerCB());
  BLEService* svc = bleServer->createService(NUS_SERVICE);
  bleTx = svc->createCharacteristic(NUS_TX, BLECharacteristic::PROPERTY_NOTIFY);
  bleTx->addDescriptor(new BLE2902());
  BLECharacteristic* rx = svc->createCharacteristic(NUS_RX, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  rx->setCallbacks(new BleRxCB());
  svc->start();
  BLEAdvertising* adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(NUS_SERVICE);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();
  bleActive = true;
  logMsg("BLE aktiv – Adresse %s", BLEDevice::getAddress().toString().c_str());
}

void stop_BLE() {  // für OTA: Funk komplett für WLAN freigeben
  if (!bleActive) return;
  bleActive = false;
  BLEDevice::deinit(false);
}
#else
void bleNotify(const char*) {}
void stop_BLE() {}
#endif

// ---------------------------------------------------------------- Alexa
void Callback(unsigned char device_id, const char* device_name, bool state, unsigned char value, byte* rgb) {
  if (device_id >= ELEMENTS) return;
  unsigned long now = millis();
  bool block = (now - lastAlexa[device_id]) < ALEXA_DEBOUNCE_MS;
  lastAlexa[device_id] = now;
  if (block) return;
  Serial.printf("Alexa id:%d (%s) %s value:%d\n", device_id, device_name, state ? "ON" : "OFF", value);
  if (device_id > 0) dev[device_id].pend = state;
  if (!addJob(device_id == 0 ? JOB_CURTAIN : JOB_SWITCH, device_id, state, 'A'))
    Serial.println("Job-Queue voll");
}

// ---------------------------------------------------------------- Web
#include "index_html.h"
#include "icon_png.h"

long agoSec(unsigned long t) {
  if (!t) return -1;
  long d = (long)(millis() - t);  // signed: t kann aus anderem Task minimal "neuer" sein
  return d > 0 ? d / 1000 : 0;
}

// Alle Handler laufen im AsyncTCP-Task -> nichts Blockierendes (Relais-Delays, TR064)
// direkt ausführen, sondern per Queue an loop() übergeben.

void handleStatus(AsyncWebServerRequest* r) {
  char ts[24];
  timestamp(ts, sizeof(ts));
  String j;
  j.reserve(1800);
  j += "{\"ip\":\""; j += WiFi.localIP().toString();
  j += "\",\"rssi\":"; j += WiFi.RSSI();
  j += ",\"heap\":"; j += ESP.getFreeHeap() / 1024;
  j += ",\"up\":"; j += millis() / 1000;
  j += ",\"time\":\""; j += ts;
  j += "\",\"fw\":\""; j += __DATE__ " " __TIME__;
  j += "\",\"fritz\":{\"known\":"; j += fritz.known ? 1 : 0;
  j += ",\"online\":"; j += fritz.online ? 1 : 0;
  j += ",\"okCnt\":"; j += fritz.okCnt;
  j += ",\"errCnt\":"; j += fritz.errCnt;
  j += ",\"lastOk\":"; j += agoSec(fritz.lastOk);
  j += ",\"ms\":"; j += fritz.lastMs;
  j += "},\"motor\":[";
  for (int m = 0; m < 2; m++) {
    if (m) j += ',';
    j += "{\"name\":\""; j += motor[m].name;
    j += "\",\"on\":"; j += motorLaeuft(m) ? 1 : 0;
    j += ",\"auf\":"; j += motorAuf(m) ? 1 : 0;
    j += ",\"sec\":"; j += motorLaeuft(m) ? agoSec(motor[m].since) : 0;
    j += '}';
  }
  j += "],\"dev\":[";
  for (int i = 1; i < ELEMENTS; i++) {
    const DevStatus& d = dev[i];
    if (i > 1) j += ',';
    j += "{\"id\":"; j += i;
    j += ",\"name\":\""; j += unit[i].name;
    j += "\",\"valid\":"; j += d.valid ? 1 : 0;
    j += ",\"present\":"; j += d.present ? 1 : 0;
    j += ",\"on\":"; j += d.on ? 1 : 0;
    j += ",\"p\":"; j += String(d.power, 2);
    j += ",\"t\":"; j += String(d.temp, 1);
    j += ",\"ago\":"; j += agoSec(d.lastOk);
    j += ",\"ms\":"; j += d.lastMs;
    j += ",\"err\":"; j += d.errCnt;
    j += ",\"pend\":"; j += (int)d.pend;
    j += '}';
  }
  j += "]}";
  r->send(200, "application/json", j);
}

void handleLog(AsyncWebServerRequest* r) {
  String s;
  xSemaphoreTake(logMutex, portMAX_DELAY);
  s.reserve(logCount * 80);
  for (int i = 0; i < logCount; i++) { s += logBuf[logIndex(i)]; s += '\n'; }
  xSemaphoreGive(logMutex);
  r->send(200, "text/plain; charset=utf-8", s);
}

void handleUpdateUpload(AsyncWebServerRequest* r, const String& filename, size_t index, uint8_t* data, size_t len, bool final) {
  if (index == 0) {
    otaRunning = true;  // loop() stoppt Motoren
    otaLast = millis();
    logMsg("OTA: Start '%s'", filename.c_str());
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) logMsg("OTA: begin FEHLER: %s", Update.errorString());
  }
  otaLast = millis();
  if (len && !Update.hasError() && Update.write(data, len) != len)
    logMsg("OTA: Schreib-FEHLER: %s", Update.errorString());
  if (final) {
    if (Update.end(true)) logMsg("OTA: %u Bytes geschrieben, OK", (unsigned)(index + len));
    else logMsg("OTA: Abschluss FEHLER: %s", Update.errorString());
  }
}

void handleUpdateDone(AsyncWebServerRequest* r) {
  bool ok = !Update.hasError() && Update.isFinished();
  AsyncWebServerResponse* resp = r->beginResponse(ok ? 200 : 500, "text/plain",
                                                  ok ? String("OK") : String("Fehler: ") + Update.errorString());
  resp->addHeader("Connection", "close");
  r->send(resp);
  logMsg(ok ? "OTA: Neustart" : "OTA: fehlgeschlagen – Neustart");
  if (ok) otaMagic = OTA_MAGIC;
  restartAt = millis() + 1000;  // Neustart in loop(), nachdem die Antwort raus ist (stellt BT/Alexa wieder her)
}

void setup_Web() {
  server.on("/", HTTP_GET, [](AsyncWebServerRequest* r) {
    r->send(200, "text/html; charset=utf-8", INDEX_HTML);
  });
  server.on("/cmd", HTTP_GET, [](AsyncWebServerRequest* r) {
    String c = r->arg("c");
    bool ok = c.length() > 0 && c.length() < sizeof(Job::cmd) && addJob(JOB_CMD, 0, false, 'W', c.c_str());
    r->send(ok ? 200 : 400, "text/plain", ok ? "OK" : "Fehler");
  });
  server.on("/dev", HTTP_GET, [](AsyncWebServerRequest* r) {
    int id = r->arg("id").toInt();
    bool s = r->arg("s") == "1";
    if (id < 1 || id >= ELEMENTS) { r->send(400, "text/plain", "Falsche id"); return; }
    dev[id].pend = s;
    bool ok = addJob(JOB_SWITCH, id, s, 'W');
    if (!ok) dev[id].pend = -1;
    r->send(ok ? 200 : 503, "text/plain", ok ? "OK" : "Queue voll");
  });
  server.on("/refresh", HTTP_GET, [](AsyncWebServerRequest* r) {
    logMsg("Web: Verbindungstest");
    for (int i = 1; i < ELEMENTS; i++) addJob(JOB_INFO, i, false, 'W');
    r->send(200, "text/plain", "OK");
  });
  // Icon + Manifest für "Zum Startbildschirm hinzufügen" (Android)
  server.on("/icon192.png", HTTP_GET, [](AsyncWebServerRequest* r) {
    AsyncWebServerResponse* resp = r->beginResponse(200, "image/png", ICON_192, sizeof(ICON_192));
    resp->addHeader("Cache-Control", "max-age=86400");
    r->send(resp);
  });
  server.on("/icon512.png", HTTP_GET, [](AsyncWebServerRequest* r) {
    AsyncWebServerResponse* resp = r->beginResponse(200, "image/png", ICON_512, sizeof(ICON_512));
    resp->addHeader("Cache-Control", "max-age=86400");
    r->send(resp);
  });
  server.on("/manifest.json", HTTP_GET, [](AsyncWebServerRequest* r) {
    r->send(200, "application/manifest+json",
            "{\"name\":\"Vorhang\",\"short_name\":\"Vorhang\",\"start_url\":\"/\",\"display\":\"standalone\","
            "\"background_color\":\"#111111\",\"theme_color\":\"#111111\",\"icons\":["
            "{\"src\":\"/icon192.png\",\"sizes\":\"192x192\",\"type\":\"image/png\"},"
            "{\"src\":\"/icon512.png\",\"sizes\":\"512x512\",\"type\":\"image/png\"}]}");
  });
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/log", HTTP_GET, handleLog);
  server.on("/logclear", HTTP_GET, [](AsyncWebServerRequest* r) {
    xSemaphoreTake(logMutex, portMAX_DELAY);
    logHead = logCount = 0;
    xSemaphoreGive(logMutex);
    logMsg("Log geleert");
    r->send(200, "text/plain", "OK");
  });
  server.on("/otaprep", HTTP_GET, [](AsyncWebServerRequest* r) {
    otaPrepReq = true;  // Ausführung in loop()
    r->send(200, "text/plain", "OK");
  });
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);

  // Alles andere (description.xml, /api/...) geht an fauxmo -> Alexa auf Port 80
  server.onRequestBody([](AsyncWebServerRequest* r, uint8_t* data, size_t len, size_t index, size_t total) {
    if (fauxmo.process(r->client(), r->method() == HTTP_GET, r->url(), String((char*)data, len))) return;
  });
  server.onNotFound([](AsyncWebServerRequest* r) {
    String body = r->hasParam("body", true) ? r->getParam("body", true)->value() : String();
    if (fauxmo.process(r->client(), r->method() == HTTP_GET, r->url(), body)) return;
    r->send(404, "text/plain", "Not found");
  });
  server.begin();
}

// ---------------------------------------------------------------- WiFi
// Kein sofortiger Neustart mehr: Auto-Reconnect des WiFi-Stacks arbeiten lassen,
// nach Wiederverbindung fauxmo + TR-064 neu anmelden, erst nach WIFI_LOST_MAX_MS neu starten.
volatile unsigned long wifiLostAt = 0;
volatile uint8_t wifiLostReason = 0;
volatile bool wifiBack = false;

void WiFiStationDisconnected(WiFiEvent_t event, WiFiEventInfo_t info) {
  if (!wifiLostAt) {
    wifiLostAt = millis() | 1;  // nie 0
    wifiLostReason = info.wifi_sta_disconnected.reason;
  }
}

void WiFiGotIP(WiFiEvent_t event, WiFiEventInfo_t info) {
  if (wifiLostAt) wifiBack = true;
}

boolean setup_WIFI() {
  Serial.print("Connecting to ");
  Serial.println(SSID);
  WiFi.begin(SSID, PASSWORD);
  for (int i = 0; WiFi.status() != WL_CONNECTED; i++) {
    if (i > 20) return false;
    delay(500);
    Serial.print(".");
  }
  Serial.println();
  return true;
}

void setup_IO() {
  pinMode(Pin_LED, OUTPUT);
  pinMode(Pin_Links_On, OUTPUT);
  pinMode(Pin_Links_Dir, OUTPUT);
  pinMode(Pin_Rechts_On, OUTPUT);
  pinMode(Pin_Rechts_Dir, OUTPUT);
  digitalWrite(Pin_Links_On, LOW);
  digitalWrite(Pin_Links_Dir, LOW);
  digitalWrite(Pin_Rechts_On, LOW);
  digitalWrite(Pin_Rechts_Dir, LOW);
}

// ---------------------------------------------------------------- Setup / Loop
void setup() {
  setup_IO();  // zuerst: Relais-Eingänge nicht floaten lassen, während WLAN verbindet
  Serial.begin(115200);
  logMutex = xSemaphoreCreateMutex();
  jobQueue = xQueueCreate(16, sizeof(Job));

  if (!setup_WIFI()) {
    Serial.println("Cannot connect to WiFi. Please check data and reset the ESP.");
    delay(2500);
    ESP.restart();
  }
#if !USE_BLE
  WiFi.setSleep(false);  // ohne Bluetooth kein Modem-Sleep nötig
#endif
  configTzTime("CET-1CEST,M3.5.0,M10.5.0/3", FRITZBOX_IP, "pool.ntp.org");
  logMsg("Start – Firmware %s %s, IP %s, RSSI %d dBm", __DATE__, __TIME__,
         WiFi.localIP().toString().c_str(), WiFi.RSSI());
  if (otaMagic == OTA_MAGIC) logMsg("OTA: Neustart nach Update erfolgreich");
  else logMsg("Reset-Grund: %d", (int)esp_reset_reason());
  otaMagic = 0;
  WiFi.setAutoReconnect(true);
  WiFi.onEvent(WiFiStationDisconnected, WiFiEvent_t::ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  WiFi.onEvent(WiFiGotIP, WiFiEvent_t::ARDUINO_EVENT_WIFI_STA_GOT_IP);

  connection.init();
  //connection.debug_level = connection.DEBUG_INFO;

  fauxmo.createServer(false);  // fauxmo nutzt unseren AsyncWebServer
  fauxmo.setPort(80);  // This is required for gen3 devices
  fauxmo.enable(true);
  fauxmo.onSetState(Callback);
  for (int i = 0; i < ELEMENTS; i++) {
    fauxmo.addDevice(unit[i].name);
    Serial.printf("I=%d %s\n", i, unit[i].name);
  }

  for (int i = 0; i < ELEMENTS; i++) dev[i].pend = -1;
  setup_Web();

  // Task-Watchdog für loop(): hängt loop() länger als WDT_TIMEOUT_MS -> Neustart
  esp_task_wdt_config_t wdt = { .timeout_ms = WDT_TIMEOUT_MS, .idle_core_mask = (1 << 0), .trigger_panic = true };
  esp_task_wdt_reconfigure(&wdt);
  esp_task_wdt_add(NULL);
#if USE_BLE
  setup_BLE();
#endif
  for (int i = 1; i < ELEMENTS; i++) addJob(JOB_INFO, i, false, 'S');  // Erstabfrage -> Log
}

void loop() {
  static unsigned long lastLed = 0, lastPoll = 0;
  static int pollId = 1;
  unsigned long now = millis();

  esp_task_wdt_reset();
  checkHealth();

  // OTA vorbereiten: BT-Classic und WLAN teilen sich das Funkmodul (Coexistence + Modem-Sleep)
  // -> Upload-Durchsatz bricht ein und TCP hängt. Für das Update BLE und fauxmo abschalten.
  if (otaPrepReq) {
    otaPrepReq = false;
    if (!otaRunning) {
      logMsg("OTA: Vorbereitung – Bluetooth und Alexa aus");
      motorStop(LINKS);
      motorStop(RECHTS);
      fauxmo.enable(false);
      stop_BLE();
      WiFi.setSleep(false);
      otaLast = millis();
      otaRunning = true;
    }
  }

  Links_Up.update();
  Links_Down.update();
  Rechts_Up.update();
  Rechts_Down.update();

  fauxmo.handle();


  if (Links_Up.isClick()) Aktion("Links_Auf", "Taster");
  else if (Links_Down.isClick()) Aktion("Links_Ab", "Taster");
  else if (Rechts_Up.isClick()) Aktion("Rechts_Auf", "Taster");
  else if (Rechts_Down.isClick()) Aktion("Rechts_Ab", "Taster");

  if (otaRunning) {  // während OTA: Motoren aus, keine TR064-Aufrufe
    motorStop(LINKS);
    motorStop(RECHTS);
    if (restartAt && (long)(millis() - restartAt) > 0) ESP.restart();
    if (!restartAt && (long)(millis() - otaLast) > 20000) {
      Update.abort();
      logMsg("OTA: Timeout (20 s keine Daten) – Neustart");
      restartAt = millis() + 500;
    }
    delay(2);  // CPU für AsyncTCP-Task freigeben
    return;
  }

  processJob();

  // Motor-Timeout pro Seite
  for (int m = 0; m < 2; m++) {
    if (motorLaeuft(m) && millis() - motor[m].since > MOTOR_MAX_MS) {  // frisches millis()!
      motorStop(m);
      logMsg("%s: Auto-Stopp nach %lu s", motor[m].name, MOTOR_MAX_MS / 1000);
    }
  }

  // Zyklische FritzBox-Abfrage (loggt nur Änderungen)
  // Kontrollabfrage nach dem Schalten
  for (int i = 1; i < ELEMENTS; i++) {
    if (dev[i].recheckAt && (long)(millis() - dev[i].recheckAt) >= 0) {
      dev[i].recheckAt = 0;
      addJob(JOB_INFO, i, false, 'P');  // loggt nur, wenn der Zustand abweicht
    }
  }

  if (ELEMENTS > 1 && now - lastPoll > POLL_INTERVAL_MS && uxQueueMessagesWaiting(jobQueue) == 0) {
    lastPoll = now;
    addJob(JOB_INFO, pollId, false, 'P');
    if (++pollId >= ELEMENTS) pollId = 1;
  }

  // Status-LED
  if (now - lastLed >= 1000) {
    lastLed = now;
    digitalWrite(Pin_LED, !digitalRead(Pin_LED));
  }

}

// ---------------------------------------------------------------- Selbstüberwachung
void safeRestart(const char* grund) {
  motorStop(LINKS);
  motorStop(RECHTS);
  logMsg("Neustart: %s", grund);
  delay(200);
  ESP.restart();
}

void checkHealth() {
  static unsigned long lastCheck = 0;

  // WLAN wieder da -> fauxmo (Multicast) und TR-064 neu anmelden
  if (wifiBack) {
    wifiBack = false;
    logMsg("WLAN wieder verbunden nach %lu s (Grund %d) – Alexa und TR-064 neu anmelden",
           (millis() - wifiLostAt) / 1000, wifiLostReason);
    wifiLostAt = 0;
    fauxmo.enable(false);
    fauxmo.enable(true);
    esp_task_wdt_reset();
    connection.init();
    fritz.errSeq = 0;
  }
  if (wifiLostAt && WiFi.status() != WL_CONNECTED && (long)(millis() - wifiLostAt) > (long)WIFI_LOST_MAX_MS)
    safeRestart("WLAN dauerhaft weg");

  // Fritz!Box antwortet wiederholt nicht (z. B. nach deren Neustart) -> TR-064 neu initialisieren
  if (fritz.errSeq >= FRITZ_ERR_REINIT && WiFi.status() == WL_CONNECTED) {
    logMsg("FritzBox: %d Fehler in Folge – TR-064 neu initialisieren", fritz.errSeq);
    fritz.errSeq = 0;
    esp_task_wdt_reset();
    connection.init();
  }

  if (millis() - lastCheck < 10000) return;
  lastCheck = millis();
  bool steht = !motorLaeuft(LINKS) && !motorLaeuft(RECHTS);

  // Speicher
  if (ESP.getFreeHeap() < HEAP_MIN && steht) {
    char b[48];
    snprintf(b, sizeof(b), "Heap niedrig (%u Byte)", ESP.getFreeHeap());
    safeRestart(b);
  }

  // Täglicher Neustart als letzte Reserve (nur mit gültiger Uhrzeit, nur bei stehendem Vorhang)
  if (RESTART_HOUR >= 0 && steht && millis() > 3600000UL) {
    time_t t = time(nullptr);
    if (t > 1700000000) {
      struct tm lt;
      localtime_r(&t, &lt);
      if (lt.tm_hour == RESTART_HOUR && lt.tm_min == 0) safeRestart("täglich");
    }
  }
}
