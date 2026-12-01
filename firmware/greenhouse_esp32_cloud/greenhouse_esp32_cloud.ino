/*
  Smart Greenhouse · ESP32-Firmware für den Digital Twin (Cloud-Version)
  ----------------------------------------------------------------------
  Misst Klima, Bodenfeuchte, Tank, Einstrahlung und die Leistung der Verbraucher,
  regelt Lüfter, Pumpe und LEDs lokal und ist ohne Laptop erreichbar:
    - Live-Werte und Befehle über den Cloud-Broker EMQX (MQTT über TLS, Port 8883)
    - Verlauf in der Online-Datenbank Supabase (HTTPS)
    - Ohne Internet puffert der ESP32 die Messwerte (ca. 4 Stunden) und schickt sie nach
    - WLAN wird übers Handy eingerichtet: findet der ESP32 kein bekanntes WLAN,
      öffnet er das WLAN "Greenhouse-Setup". Direkt nach dem Start BOOT drücken = Setup erzwingen.

  Bibliotheken (Arduino IDE › Werkzeuge › Bibliotheken verwalten):
    - PubSubClient   (Nick O'Leary)
    - ArduinoJson    (Benoit Blanchon, Version 7)
    - INA226         (Rob Tillaart)
    - Adafruit Si7021 Library (Adafruit)
    - WiFiManager    (tzapu)
  Board: "ESP32 Dev Module" (Boardverwalter: "esp32" von Espressif, Version 3.x)
*/
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WiFiManager.h>
#include <Wire.h>
#include <time.h>
#include <sys/time.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <INA226.h>
#include <Adafruit_Si7021.h>
#include <esp_task_wdt.h>

// ================== HIER ANPASSEN ==================
// Cloud-Broker EMQX (Benutzer unter Access Control → Authentication anlegen)
const char* MQTT_HOST   = "s0616e37.ala.eu-central-1.emqxsl.com";
const uint16_t MQTT_PORT = 8883;                 // MQTT über TLS
const char* MQTT_USER   = "esp32";
const char* MQTT_PASS   = "HIER_PASSWORT_EINTRAGEN";
const char* PREFIX      = "gh/01";
const char* WIFI_SSID = "HIER_WLAN_NAME";
const char* WIFI_PASS = "HIER_WLAN_PASSWORT";

// Online-Datenbank Supabase (Project URL + publishable key, beide dürfen im Code stehen)
const char* SB_URL = "https://vpatfgmohsyfpiqhbwkr.supabase.co";
const char* SB_KEY = "sb_publishable_KvYELv_IXhAe2747fsWbGw_Ij9ER2A_";
const uint32_t DB_SAMPLE_MS = 30000;  // alle 30 s ein Messpunkt in die Datenbank
const uint32_t DB_FLUSH_MS  = 60000;  // jede Minute gesammelt hochladen

// WLAN: nichts eintragen. Einrichtung übers Handy (WLAN "Greenhouse-Setup").
const char* SETUP_AP_NAME = "Greenhouse-Setup";

const bool HAS_INA5 = false;         // kein eigener INA für die Steuerung (0x46 ist der Lüfter)
const float SHUNT_OHM = 0.1;         // Shunt der INA226-Module
const float INA_MAX_A = 0.8;         // Messbereich je Modul

// Bodenfeuchte kalibrieren: Rohwert an der Luft (trocken) und im Wasserglas (nass)
const int SOIL_RAW_DRY = 0;      // kalibriert 01.12.: Sensor an der Luft
const int SOIL_RAW_WET = 2230;   // kalibriert 01.12.: Sensor im Wasser
// Füllstand: CQRobot Mehrpunkt-Sensor (CQRSENYW003), Ausgang = Frequenz (Open Collector)
//   20 Hz = kein Wasser, 50 / 100 / 200 / 400 Hz = Messpunkt 1 / 2 / 3 / 4 erreicht
const int TANK_MIN_LEVEL = 1;        // ab dieser Stufe gilt der Tank als "Wasser vorhanden"

// LED-Regelung nach Sonnenstrom des PV-Panels
const float LED_FULL_MA = 0.5;       // bis 0,5 mA: LEDs 100 % (sehr dunkel)
const float LED_HALF_MA = 1.0;       // bei 1 mA: LEDs 50 %  (ab 1,5 mA aus – schon wenig Licht reicht)

const uint32_t MEASURE_MS = 2000;    // Regeltakt
const uint32_t PUBLISH_MS = 5000;    // Telemetrie ans Dashboard
// ===================================================

const int PIN_PV = 35; const float PV_R_OHM = 4300.0;   // PV über 1-kΩ-Widerstand

// Pins laut Schaltplan
const int PIN_SDA = 21, PIN_SCL = 22;
const int PIN_SOIL = 34, PIN_LEVEL = 27;   // Füllstand: grünes Kabel an IO27
const int PIN_FAN = 25, PIN_PUMP = 26, PIN_LED = 32;
const uint32_t FAN_PWM_HZ = 25000, LED_PWM_HZ = 1000;
const uint8_t PWM_BITS = 8;

// Sensoren
Adafruit_Si7021 sht(&Wire1);   // Si7021 allein an Bus 2 (IO18/IO19)
// ---------- Zweiter I2C-Bus für den INA mit fester Adresse 0x40 ----------
// Version "Si7021 an Bus 2": Der Si7021 (fest 0x40) hängt allein an Bus 2:
//   Si7021 SDA -> IO18, SCL -> IO19, VCC -> 3V3, GND -> GND
// Alle INAs hängen an Bus 1 (IO21/IO22), der LED-INA dort mit Adresse 0x40.
// Hier eintragen, für welchen Verbraucher der 0x40-INA ist: PV, PUMPE, LUEFTER oder LEDS
#define BUS2_PV 1
#define BUS2_PUMPE 2
#define BUS2_LUEFTER 3
#define BUS2_LEDS 4
#define INA_AUF_BUS2 BUS2_LEDS
const int BUS2_SDA = 18, BUS2_SCL = 19;
#define Bus2 Wire1   // eingebauter zweiter I2C-Bus des ESP32
#define INA_ADR(wer, normal) (INA_AUF_BUS2 == (wer) ? 0x40 : (normal))
#define INA_BUS(wer)         (&Wire)   // alle INAs an Bus 1 (IO21/IO22)
INA226 inaPv  (INA_ADR(BUS2_PV, 0x41),      INA_BUS(BUS2_PV));
INA226 inaPump(INA_ADR(BUS2_PUMPE, 0x42),   INA_BUS(BUS2_PUMPE));
INA226 inaFan (INA_ADR(BUS2_LUEFTER, 0x43), INA_BUS(BUS2_LUEFTER));
INA226 inaLed (INA_ADR(BUS2_LEDS, 0x45),    INA_BUS(BUS2_LEDS));
INA226 inaCtrl(0x4F);   // ungenutzt
bool okSht = false, okPv = false, okFan = false, okPump = false, okLed = false, okCtrl = false;

WiFiClientSecure net;   // TLS zum Cloud-Broker
PubSubClient mqtt(net);

// Schwellwerte (werden vom Dashboard per gh/01/config überschrieben)
struct Config {
  float temp_on = 28, temp_off = 25, soil_min = 35;
  int pump_s = 5, pump_pause_min = 10, manual_timeout_min = 15;
  int led_start = 6 * 60, led_end = 20 * 60;   // Minuten seit Mitternacht
  float irr_full_ma = 100;            // Mini-Panel 5 V / 0,5 W: 100 mA bei voller Sonne
} cfg;

struct Act {
  bool on = false; int pwm = 100; bool manual = false;
  uint64_t until = 0; String reason = "Start";
};
Act fan, pump, led;
uint64_t pumpOffAt = 0, lastPump = 0;

// Messwerte
float tempC = NAN, humPct = NAN, soilPct = NAN, irrMa = NAN;
float fanW = NAN, pumpW = NAN, ledW = NAN, ctrlW = NAN;
bool tankOk = true;
int tankLevel = -1;                    // -1 = kein Signal, 0 = leer, 1..4 = Messpunkte
float tankHz = 0;
volatile uint32_t levelPulses = 0;
void IRAM_ATTR onLevelPulse() { levelPulses++; }
uint32_t seqC = 0, seqE = 0, tMeasure = 0, tPublish = 0, tReconnect = 0;
bool shtAlarmSent = false, soilAlarmSent = false;

// ---------- Puffer für die Datenbank (bleibt bei Internet-Ausfall erhalten) ----------
template <typename T, int N> struct Ring {
  T d[N]; int head = 0, count = 0;
  void push(const T& v) { d[(head + count) % N] = v; if (count < N) count++; else head = (head + 1) % N; }
  T& at(int i) { return d[(head + i) % N]; }
  void drop(int n) { if (n > count) n = count; head = (head + n) % N; count -= n; }
};
struct ClimRow { uint64_t ts; float temp, hum, soil; int16_t raw; int8_t tank; };
struct EnRow   { uint64_t ts; float irr, fan, pump, led, ctrl; };
struct EvRow   { uint64_t ts; char act[6]; bool on; char reason[64]; };
struct AlRow   { uint64_t ts; char level[10]; char code[20]; char msg[96]; };
Ring<ClimRow, 480> qClim;     // 480 x 30 s = 4 Stunden
Ring<EnRow, 480>   qEn;
Ring<EvRow, 60>    qEv;
Ring<AlRow, 30>    qAl;
int soilRaw = 0;
uint32_t tDbSample = 0, tDbFlush = 0;
bool lastFanOn = false, lastPumpOn = false, lastLedOn = false;

// ---------- Zeit ----------
uint64_t nowMs() {
  struct timeval tv; gettimeofday(&tv, nullptr);
  if (tv.tv_sec < 1700000000) return 0;   // noch keine NTP-Zeit -> Dashboard nimmt eigene Zeit
  return (uint64_t)tv.tv_sec * 1000ULL + tv.tv_usec / 1000;
}
// Zeitstempel auch ohne Internet: ohne NTP-Zeit wird millis() gemerkt und beim Hochladen umgerechnet
uint64_t stamp() { uint64_t t = nowMs(); return t ? t : (uint64_t)millis(); }
uint64_t realTs(uint64_t s) {
  if (s > 1000000000000ULL) return s;                  // war schon echte Uhrzeit
  return nowMs() - (uint64_t)(uint32_t)(millis() - (uint32_t)s);
}
int minutesOfDay() {
  struct tm t; if (!getLocalTime(&t, 10)) return -1;
  return t.tm_hour * 60 + t.tm_min;
}
String topic(const char* sub) { return String(PREFIX) + "/" + sub; }

// ---------- Ausgänge ----------
void applyOutputs() {
  ledcWrite(PIN_FAN, fan.on ? map(fan.pwm, 0, 100, 0, 255) : 0);
  ledcWrite(PIN_LED, led.on ? map(led.pwm, 0, 100, 0, 255) : 0);
  digitalWrite(PIN_PUMP, pump.on ? HIGH : LOW);
}

// ---------- MQTT senden ----------
void publishJson(const char* sub, JsonDocument& doc, bool retain = false) {
  char buf[768]; size_t n = serializeJson(doc, buf, sizeof(buf));
  if (mqtt.connected()) mqtt.publish(topic(sub).c_str(), (const uint8_t*)buf, n, retain);
}
void putVal(JsonDocument& d, const char* k, float v, int dec) {
  if (isnan(v)) d[k] = nullptr; else d[k] = roundf(v * powf(10, dec)) / powf(10, dec);
}
void addAct(JsonObject o, const Act& a, bool withPwm) {
  o["on"] = a.on; if (withPwm) o["pwm"] = a.pwm;
  o["mode"] = a.manual ? "manual" : "auto";
  if (a.manual && a.until) o["until"] = a.until; else o["until"] = nullptr;
  o["reason"] = a.reason;
}
void publishState(const char* ack = nullptr) {
  JsonDocument d; d["ts"] = nowMs(); if (ack) d["ack"] = ack;
  addAct(d["fan"].to<JsonObject>(), fan, true);
  addAct(d["pump"].to<JsonObject>(), pump, false);
  addAct(d["led"].to<JsonObject>(), led, true);
  publishJson("state/actuators", d);
}
void alarm(const char* level, const char* code, const String& msg) {
  JsonDocument d; d["ts"] = nowMs(); d["level"] = level; d["code"] = code; d["msg"] = msg;
  publishJson("alarm", d);
  {
    AlRow r{}; r.ts = stamp();
    strlcpy(r.level, level, sizeof(r.level)); strlcpy(r.code, code, sizeof(r.code)); strlcpy(r.msg, msg.c_str(), sizeof(r.msg));
    qAl.push(r);
  }
  Serial.printf("[ALARM] %s: %s\n", code, msg.c_str());
}
void publishTelemetry() {
  JsonDocument c; c["ts"] = nowMs(); c["seq"] = ++seqC;
  putVal(c, "temp", tempC, 2); putVal(c, "hum", humPct, 1); putVal(c, "soil", soilPct, 1); c["tank"] = tankOk; c["tank_level"] = tankLevel; c["tank_pct"] = tankLevel < 0 ? -1 : tankLevel * 25;
  publishJson("telemetry/climate", c);
  JsonDocument e; e["ts"] = nowMs(); e["seq"] = ++seqE;
  putVal(e, "irr_ma", irrMa, 2); putVal(e, "fan_w", fanW, 3); putVal(e, "pump_w", pumpW, 3); putVal(e, "led_w", ledW, 3);
  if (HAS_INA5) putVal(e, "ctrl_w", ctrlW, 3);
  publishJson("telemetry/energy", e);
}

// ---------- Messen ----------
float readPowerW(INA226& ina, bool ok) { return ok ? ina.getPower_mW() / 1000.0f : NAN; }

void measure() {
  // Si7021 nicht erkannt? alle 10 s neu versuchen (z. B. nach Wackelkontakt)
  static uint32_t tShtRetry = 0;
  if (!okSht && millis() - tShtRetry > 10000) {
    tShtRetry = millis(); okSht = sht.begin();
    Serial.printf("Si7021 neu gesucht: %s\n", okSht ? "gefunden" : "nicht gefunden");
  }
  if (okSht) {
    float t = sht.readTemperature(), h = sht.readHumidity();
    if (isnan(t) || t < -10 || t > 60) { tempC = NAN; humPct = NAN; }
    else { tempC = t; humPct = h; }
  }
  if (isnan(tempC) && !shtAlarmSent) { alarm("warning", "SHT_FAIL", "Si7021 liefert keine gültigen Werte, Lüfter in sicherem Zustand (aus)"); shtAlarmSent = true; }
  if (!isnan(tempC)) shtAlarmSent = false;

  long raw = 0; for (int i = 0; i < 8; i++) raw += analogRead(PIN_SOIL); raw /= 8; soilRaw = raw;
  if (raw > 4090) {           // Sensor fehlt oder Kabelbruch
    soilPct = NAN;
    if (!soilAlarmSent) { alarm("warning", "SOIL_FAIL", "Bodenfeuchtesensor unplausibel, automatisches Gießen gesperrt"); soilAlarmSent = true; }
  } else {
    soilPct = constrain(100.0f * (SOIL_RAW_DRY - raw) / (SOIL_RAW_DRY - SOIL_RAW_WET), 0.0f, 100.0f);
    soilAlarmSent = false;
  }

  // Füllstand aus der Frequenz des Sensors (Impulse seit der letzten Messung zählen)
  static uint32_t tLevel = 0; static bool levelAlarmSent = false;
  uint32_t now = millis(), dt = now - tLevel;
  if (dt >= 1000) {
    noInterrupts(); uint32_t n = levelPulses; levelPulses = 0; interrupts();
    tLevel = now; tankHz = n * 1000.0f / dt;
    tankLevel = tankHz < 10 ? -1 : tankHz < 35 ? 0 : tankHz < 75 ? 1 : tankHz < 150 ? 2 : tankHz < 300 ? 3 : 4;
    if (tankLevel < 0 && !levelAlarmSent) { alarm("warning", "LEVEL_FAIL", "Füllstandssensor sendet kein Signal, Pumpe gesperrt"); levelAlarmSent = true; }
    if (tankLevel >= 0) levelAlarmSent = false;
    bool prevTank = tankOk;
    tankOk = tankLevel >= TANK_MIN_LEVEL;
    if (prevTank && !tankOk && tankLevel == 0) alarm("critical", "TANK_EMPTY", "Wassertank leer, Pumpe gesperrt");
  }

  // Einstrahlung: PV-Strom über INA1 (0x41), falls angeschlossen, sonst Spannung am Widerstand über IO35
  if (okPv) irrMa = fabsf(inaPv.getCurrent_mA());
  else irrMa = (analogRead(PIN_PV) * 3300.0f / 4095.0f) / PV_R_OHM;   // Rohwert -> mV -> mA
  fanW = readPowerW(inaFan, okFan); pumpW = readPowerW(inaPump, okPump);
  ledW = readPowerW(inaLed, okLed); ctrlW = HAS_INA5 ? readPowerW(inaCtrl, okCtrl) : NAN;
}

// ---------- Regeln (läuft auch ohne WLAN) ----------
bool control() {
  bool changed = false; uint64_t now = nowMs(); uint32_t ms = millis();
  for (Act* a : {&fan, &pump, &led})
    if (a->manual && a->until && now && now > a->until) { a->manual = false; a->until = 0; a->reason = "Handbetrieb abgelaufen"; changed = true; }

  // UC2 Lüfter mit Hysterese
  if (!fan.manual) {
    bool was = fan.on;
    if (isnan(tempC)) { fan.on = false; fan.reason = "Temperatur ungültig, sicher aus"; }
    else if (tempC > cfg.temp_on) { fan.on = true; fan.pwm = 100; fan.reason = String(tempC, 1) + " °C über " + String(cfg.temp_on, 1) + " °C"; }
    else if (tempC < cfg.temp_off) { fan.on = false; fan.reason = String(tempC, 1) + " °C unter " + String(cfg.temp_off, 1) + " °C"; }
    changed |= was != fan.on;
  }

  // UC3 Pumpstoß mit Sickerpause und Trockenlaufschutz
  if (pump.on && (uint64_t)ms >= pumpOffAt) { pump.on = false; pump.reason = "Pause nach dem Gießen"; changed = true; }
  if (pump.on && !tankOk) { pump.on = false; pump.reason = "Tank leer"; changed = true; }
  if (!pump.manual && !pump.on && tankOk && !isnan(soilPct) && soilPct < cfg.soil_min &&
      (lastPump == 0 || ms - lastPump > (uint32_t)cfg.pump_pause_min * 60000UL)) {
    pump.on = true; pumpOffAt = ms + cfg.pump_s * 1000UL; lastPump = ms;
    pump.reason = "Bodenfeuchte " + String(soilPct, 0) + " % unter " + String(cfg.soil_min, 0) + " %"; changed = true;
  }

  // UC4 LEDs ergänzen fehlendes Sonnenlicht im Tagesfenster
  if (!led.manual) {
    bool was = led.on; int wasPwm = led.pwm;
    int m = minutesOfDay();
    if (m < 0) { led.on = false; led.pwm = 0; led.reason = "keine Uhrzeit (NTP), LEDs aus"; }
    else if (m < cfg.led_start || m >= cfg.led_end) { led.on = false; led.pwm = 0; led.reason = "außerhalb der LED-Zeit"; }
    else if (isnan(irrMa)) { led.on = true; led.pwm = 100; led.reason = "keine Lichtmessung, LEDs voll"; }
    else {
      // bis LED_FULL_MA: volle Leistung, bei LED_HALF_MA: 50 %, dazwischen und darüber linear (aus ab 15 mA)
      // gegen Flackern: Licht über ca. 30 s glätten und LEDs höchstens alle 20 s verstellen
      // (das PV-Panel sieht auch das Licht der LEDs selbst -> sonst Regelschwingung)
      static float irrSmooth = NAN; static uint32_t tLedSet = 0;
      irrSmooth = isnan(irrSmooth) ? irrMa : irrSmooth + 0.07f * (irrMa - irrSmooth);
      float k = 50.0f / (LED_HALF_MA - LED_FULL_MA);
      int need = constrain((int)roundf(100.0f - (irrSmooth - LED_FULL_MA) * k), 0, 100);
      need = (need / 10) * 10;                      // 10-%-Schritte
      bool first = !led.on && led.pwm == 0 && tLedSet == 0;
      bool bigStep = abs(need - led.pwm) >= 20 || ((need == 0) != (led.pwm == 0));
      if (first || (bigStep && millis() - tLedSet > 20000)) {
        tLedSet = millis();
        led.pwm = need; led.on = need >= 10; led.reason = "zu dunkel – " + String(need) + " %";
      }
    }
    changed |= (was != led.on) || (wasPwm != led.pwm);
  }
  applyOutputs();
  return changed;
}

// ---------- MQTT empfangen ----------
int parseHHMM(const char* s, int fallback) {
  int h, m; return (s && sscanf(s, "%d:%d", &h, &m) == 2) ? h * 60 + m : fallback;
}
void onMessage(char* t, byte* payload, unsigned int len) {
  String tp(t);
  JsonDocument d; if (deserializeJson(d, payload, len)) return;

  if (tp == topic("config")) {
    cfg.temp_on = d["temp_on"] | cfg.temp_on;   cfg.temp_off = d["temp_off"] | cfg.temp_off;
    cfg.soil_min = d["soil_min"] | cfg.soil_min; cfg.pump_s = d["pump_s"] | cfg.pump_s;
    cfg.pump_pause_min = d["pump_pause_min"] | cfg.pump_pause_min;
    cfg.manual_timeout_min = d["manual_timeout_min"] | cfg.manual_timeout_min;
    cfg.irr_full_ma = d["irr_full_ma"] | cfg.irr_full_ma;
    cfg.led_start = parseHHMM(d["led_start"], cfg.led_start); cfg.led_end = parseHHMM(d["led_end"], cfg.led_end);
    Serial.println("Neue Schwellwerte übernommen");
    control(); publishState();
    return;
  }

  String act = tp.substring(tp.lastIndexOf('/') + 1);
  Act* a = act == "fan" ? &fan : act == "pump" ? &pump : act == "led" ? &led : nullptr;
  if (!a || !tp.startsWith(topic("cmd/"))) return;
  const char* id = d["id"] | "";
  String mode = d["mode"] | "manual";

  if (mode == "auto") { a->manual = false; a->until = 0; a->reason = "zurück in Automatik"; }
  else {
    a->manual = true;
    uint64_t now = nowMs(); a->until = now ? now + (uint64_t)cfg.manual_timeout_min * 60000ULL : 0;
    bool on = d["on"] | false;
    if (a == &pump) {
      if (on && !tankOk) { pump.on = false; pump.reason = "Tank leer, Befehl abgelehnt"; alarm("critical", "TANK_EMPTY", "Pumpbefehl abgelehnt: Tank leer"); }
      else if (on) { int s = d["duration_s"] | cfg.pump_s; pump.on = true; pumpOffAt = millis() + s * 1000UL; lastPump = millis(); pump.reason = "Pumpstoß von Hand (" + String(s) + " s)"; }
      else { pump.on = false; pump.reason = "von Hand aus"; }
    } else {
      a->on = on; if (!d["pwm"].isNull()) a->pwm = constrain((int)d["pwm"], 0, 100);
      a->reason = on ? "von Hand an (" + String(a->pwm) + " %)" : "von Hand aus";
    }
  }
  applyOutputs();
  publishState(id);
}

// ---------- Datenbank (Supabase) ----------
void dbSample() {
  uint64_t ts = stamp();                                // ohne Internet: Zeit wird später umgerechnet
  qClim.push({ts, tempC, humPct, soilPct, (int16_t)soilRaw, (int8_t)tankLevel});
  qEn.push({ts, irrMa, fanW, pumpW, ledW, HAS_INA5 ? ctrlW : NAN});
}
void trackEvents() {
  uint64_t ts = stamp();
  struct { Act* a; bool* last; const char* name; } list[] = {{&fan, &lastFanOn, "fan"}, {&pump, &lastPumpOn, "pump"}, {&led, &lastLedOn, "led"}};
  for (auto& e : list) {
    if (e.a->on == *e.last) continue;
    *e.last = e.a->on;
    EvRow r{}; r.ts = ts; strlcpy(r.act, e.name, sizeof(r.act)); r.on = e.a->on; strlcpy(r.reason, e.a->reason.c_str(), sizeof(r.reason));
    qEv.push(r);
  }
}
void putNum(JsonObject o, const char* k, float v) { if (isnan(v)) o[k] = nullptr; else o[k] = v; }

bool sbPost(const char* table, const String& body) {
  WiFiClientSecure c; c.setInsecure();                   // verschlüsselt, Zertifikat wird nicht geprüft
  HTTPClient http; http.setTimeout(8000);
  if (!http.begin(c, String(SB_URL) + "/rest/v1/" + table)) return false;
  http.addHeader("apikey", SB_KEY);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Prefer", "return=minimal");
  int code = http.POST(body);
  if (code < 200 || code >= 300) Serial.printf("Supabase %s: HTTP %d %s\n", table, code, http.getString().c_str());
  http.end();
  return code >= 200 && code < 300;
}
// schickt höchstens 60 Zeilen je Tabelle; Rest folgt beim nächsten Mal
template <typename Q, typename F> void flushQueue(Q& q, const char* table, F fill) {
  if (!q.count) return;
  int n = min(q.count, 60);
  JsonDocument doc; JsonArray arr = doc.to<JsonArray>();
  for (int i = 0; i < n; i++) fill(arr.add<JsonObject>(), q.at(i));
  String body; serializeJson(doc, body);
  esp_task_wdt_reset();
  if (sbPost(table, body)) q.drop(n);
}
void dbFlush() {
  if (WiFi.status() != WL_CONNECTED || !nowMs()) return;   // erst hochladen, wenn die Uhrzeit bekannt ist
  flushQueue(qClim, "climate", [](JsonObject o, ClimRow& r) {
    o["ts"] = realTs(r.ts); putNum(o, "temp", r.temp); putNum(o, "hum", r.hum); putNum(o, "soil", r.soil); o["soil_raw"] = r.raw; if (r.tank < 0) o["tank"] = nullptr; else o["tank"] = r.tank; });
  flushQueue(qEn, "energy", [](JsonObject o, EnRow& r) {
    o["ts"] = realTs(r.ts); putNum(o, "irr_ma", r.irr); putNum(o, "fan_w", r.fan); putNum(o, "pump_w", r.pump); putNum(o, "led_w", r.led); putNum(o, "ctrl_w", r.ctrl); });
  flushQueue(qEv, "events", [](JsonObject o, EvRow& r) { o["ts"] = realTs(r.ts); o["act"] = r.act; o["on"] = r.on; o["reason"] = r.reason; });
  flushQueue(qAl, "alarms", [](JsonObject o, AlRow& r) { o["ts"] = realTs(r.ts); o["level"] = r.level; o["code"] = r.code; o["msg"] = r.msg; });
}

// ---------- Verbindungen ----------
void ensureMqtt() {
  if (WiFi.status() != WL_CONNECTED || mqtt.connected()) return;
  if (millis() - tReconnect < 3000) return;
  tReconnect = millis();
  String id = "greenhouse-esp32-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  if (mqtt.connect(id.c_str(), MQTT_USER, MQTT_PASS, topic("status").c_str(), 1, true, "offline")) {
    Serial.println("MQTT verbunden");
    mqtt.publish(topic("status").c_str(), "online", true);
    mqtt.subscribe(topic("cmd/#").c_str(), 1);
    mqtt.subscribe(topic("config").c_str(), 1);
    publishState();
  } else {
    // rc=-2: Broker nicht erreichbar, rc=4/5: Benutzer oder Passwort falsch
    Serial.printf("MQTT-Verbindung fehlgeschlagen (rc=%d), neuer Versuch ...\n", mqtt.state());
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_PUMP, OUTPUT); digitalWrite(PIN_PUMP, LOW);
  pinMode(PIN_LEVEL, INPUT_PULLUP);                // Open-Collector-Ausgang braucht Pull-up
  attachInterrupt(digitalPinToInterrupt(PIN_LEVEL), onLevelPulse, FALLING);
  // eigene PWM-Kanäle auf getrennten Timern (Kanal 0 und 2), damit sich Lüfter und LEDs nicht beeinflussen
  ledcAttachChannel(PIN_FAN, FAN_PWM_HZ, PWM_BITS, 0);
  ledcAttachChannel(PIN_LED, LED_PWM_HZ, PWM_BITS, 2);
  applyOutputs();                                  // alle Aktoren aus
  analogSetPinAttenuation(PIN_SOIL, ADC_11db);
  analogSetPinAttenuation(PIN_PV, ADC_11db);
  Wire.begin(PIN_SDA, PIN_SCL);
  Bus2.begin(BUS2_SDA, BUS2_SCL);   // zweiter I2C-Bus für den 0x40-INA
  okSht = sht.begin();
  auto initIna = [](INA226& ina) { if (!ina.begin()) return false; ina.setMaxCurrentShunt(INA_MAX_A, SHUNT_OHM); return true; };
  okPv = initIna(inaPv); okFan = initIna(inaFan); okPump = initIna(inaPump); okLed = initIna(inaLed);
  okCtrl = HAS_INA5 && initIna(inaCtrl);
  Serial.printf("Sensoren: Si7021=%d  INA PV=%d  Lüfter=%d  Pumpe=%d  LEDs=%d  (Si7021 an IO18/IO19, alle INAs an IO21/IO22)\n", okSht, okPv, okFan, okPump, okLed);

  // WLAN: gespeichertes WLAN nutzen, sonst Einrichtungs-WLAN "Greenhouse-Setup" öffnen (3 min)
  pinMode(0, INPUT_PULLUP);                       // BOOT-Taste
  WiFi.mode(WIFI_STA);
  WiFiManager wm;
  wm.setConnectTimeout(20);
  wm.setConfigPortalTimeout(180);
  wm.setTitle("Smart Greenhouse");
  
    // BOOT erst NACH dem Start drücken (beim Reset gedrückt = Flash-Modus): 3 s Zeitfenster
    Serial.println("WLAN neu einrichten? Jetzt 3 Sekunden lang BOOT drücken ...");
    bool forceSetup = false;
    for (uint32_t t0 = millis(); millis() - t0 < 3000 && !forceSetup; delay(20)) forceSetup = digitalRead(0) == LOW;
    if (forceSetup) Serial.println("BOOT gedrückt: WLAN-Einrichtung geöffnet (WLAN \"Greenhouse-Setup\")");
    bool wifiOk = false;
    if (!forceSetup) {                                   // zuerst das fest eingetragene WLAN
      Serial.printf("Verbinde mit %s ...\n", WIFI_SSID);
      WiFi.begin(WIFI_SSID, WIFI_PASS);
      for (int i = 0; i < 60 && WiFi.status() != WL_CONNECTED; i++) delay(500);   // max. 30 s
      wifiOk = WiFi.status() == WL_CONNECTED;
      if (!wifiOk) Serial.printf("WLAN-Status %d: %s nicht erreicht\n", WiFi.status(), WIFI_SSID);
    }
    // Setup-WLAN nur, wenn BOOT gedrückt wurde; sonst einfach weiter versuchen (siehe ensureWifi in loop)
    if (forceSetup) { WiFi.disconnect(); delay(200); wifiOk = wm.startConfigPortal(SETUP_AP_NAME); }
    if (wifiOk) Serial.printf("WLAN verbunden: %s, IP %s\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
    else Serial.println("Kein WLAN: Regelung läuft trotzdem, Messwerte werden gepuffert");
    WiFi.setAutoReconnect(true);

  net.setInsecure();                              // TLS ohne Zertifikatsprüfung
  configTzTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.google.com");
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(1024);
  mqtt.setKeepAlive(30);
  mqtt.setSocketTimeout(10);
  mqtt.setCallback(onMessage);

  esp_task_wdt_config_t wdt = {.timeout_ms = 30000, .idle_core_mask = 0, .trigger_panic = true};
  esp_task_wdt_reconfigure(&wdt);
  esp_task_wdt_add(NULL);
}

// WLAN-Verbindung halten: alle 30 s neu versuchen, solange nicht verbunden
void ensureWifi() {
  static uint32_t tTry = 0; static int last = -1;
  int st = WiFi.status();
  if (st != last) { last = st; Serial.printf("WLAN-Status %d%s\n", st, st == WL_CONNECTED ? " (verbunden)" : ""); }
  if (st == WL_CONNECTED || millis() - tTry < 30000) return;
  tTry = millis();
  WiFi.disconnect(); delay(100);
  int n = WiFi.scanNetworks();                      // zeigt, ob und wie stark das WLAN empfangen wird
  bool found = false;
  for (int i = 0; i < n; i++) if (WiFi.SSID(i) == WIFI_SSID) {
    found = true; Serial.printf("%s gefunden: Signal %d dBm, Kanal %d\n", WIFI_SSID, WiFi.RSSI(i), WiFi.channel(i)); }
  if (!found) Serial.printf("%s NICHT gefunden (%d andere WLANs sichtbar). Hotspot an? 2,4 GHz? Antenne dran?\n", WIFI_SSID, n);
  WiFi.scanDelete();
  Serial.printf("Neuer WLAN-Versuch mit %s ...\n", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
}

void loop() {
  esp_task_wdt_reset();
  ensureWifi();
  ensureMqtt();
  mqtt.loop();

  uint32_t ms = millis();
  if (ms - tMeasure >= MEASURE_MS) {
    tMeasure = ms;
    measure();
    if (control()) publishState();
  }
  trackEvents();
  if (ms - tDbSample >= DB_SAMPLE_MS) { tDbSample = ms; dbSample(); }
  if (ms - tDbFlush >= DB_FLUSH_MS) { tDbFlush = ms; dbFlush(); }
  if (ms - tPublish >= PUBLISH_MS) {
    tPublish = ms;
    publishTelemetry();
    publishState();
    if (okPump) Serial.printf("INA Pumpe (0x42): %.2f V  %.1f mA  %.3f W  | Pumpe %s\n",
                  inaPump.getBusVoltage(), inaPump.getCurrent_mA(), inaPump.getPower_mW() / 1000.0f, pump.on ? "AN" : "aus");
    else Serial.println("INA Pumpe (0x42): nicht erkannt (INA3=0)");
    Serial.printf("T=%.1f C  H=%.0f %%  Boden=%.0f %% (roh %d)  Licht=%.2f mA  Tank=Stufe %d (%.0f Hz) | WLAN=%d MQTT=%d | Puffer %d/%d\n",
                  tempC, humPct, soilPct, soilRaw, irrMa, tankLevel, tankHz, WiFi.status() == WL_CONNECTED, mqtt.connected(), qClim.count, qEn.count);
  }
}