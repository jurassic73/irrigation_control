#include <Arduino.h>
#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <time.h>
#include <Adafruit_NeoPixel.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <ArduinoOTA.h>
#include "secrets.h"
#include "location.h"
#include "rules.h"

// Over-the-air updates are on when src/secrets.h defines OTA_PASSWORD.
#ifdef OTA_PASSWORD
  #define OTA_ENABLED 1
#else
  #define OTA_ENABLED 0
#endif
#ifndef OTA_HOSTNAME
  #define OTA_HOSTNAME "irrigation"   // mDNS name: irrigation.local
#endif

#define FW_VERSION        "1.3.0"

#define LED_PIN      48
#define LED_COUNT     1
#define NUM_ZONES     5
#define NUM_PROGRAMS  2
#define QUEUE_MAX    (NUM_ZONES * NUM_PROGRAMS)

#define MAX_RELAY_SECS   28800UL   // 8 hours — hard cap on any single zone run
#define WEATHER_SLEEP_MS (30UL * 60UL * 1000UL)  // 30-minute retry interval

Adafruit_NeoPixel led(LED_COUNT, LED_PIN, NEO_GRB + NEO_KHZ800);

const bool  RELAY_ACTIVE_LOW = true;
static const char* TZ_PACIFIC = "PST8PDT,M3.2.0,M11.1.0";

uint8_t relayPins[NUM_ZONES]      = {4, 5, 6, 7, 15};
char    relayNames[NUM_ZONES][32] = {"Zone 1","Zone 2","Zone 3","Zone 4","Zone 5"};

const char* PROG_NAMES[NUM_PROGRAMS] = {"Morning", "Afternoon"};
WateringProgram programs[NUM_PROGRAMS] = {
  {true,  5, 30, 0x7F},
  {true, 15, 30, 0x7F},
};
time_t progLastFired[NUM_PROGRAMS] = {};

uint16_t zoneDuration[NUM_ZONES][NUM_PROGRAMS] = {};
// bit i = zone i participates in scheduled runs. Switching a zone off preserves its
// durations and day masks — the point is parking a zone for the season without
// having to remember and re-enter last year's settings.
uint8_t  zoneEnabledBits = 0xFF;
uint8_t  zoneDays[NUM_ZONES][NUM_PROGRAMS]     = {};

struct QEntry { uint8_t zone; uint32_t secs; uint8_t trigger; }; // trigger: 0=manual, 1+=program id+1
QEntry  qBuf[QUEUE_MAX];
int     qHead = 0, qSize = 0;
int8_t  activeZone      = -1;
time_t  activeEndTime   = 0;
time_t  activeStartTime = 0;
uint8_t activeTrigger   = 0;

// ESPAsyncWebServer callbacks run on Core 0; loop() runs on Core 1.
// stateMux guards all shared queue and active-zone state between the two tasks.
// flowMux guards flowPulseCount between the FALLING-edge ISR and task context.
static portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE flowMux  = portMUX_INITIALIZER_UNLOCKED;

#define HISTORY_MAX 200
// trigger byte: low 7 bits = trigger id (0=manual, 1+=program), bit 7 = low-flow detected this run
#define HIST_LOWFLOW 0x80
// gallonsX100 = hundredths of a gallon. Tenths truncated almost every drip-zone run
// to zero, which also fed checkFlowRate a zero rate and produced false low-flow alarms.
struct HistoryEntry { time_t start; uint16_t duration; uint8_t zone; uint8_t trigger; uint16_t gallonsX100; };
HistoryEntry history[HISTORY_MAX];
int histHead = 0, histCount = 0;
uint8_t historyDays = 7;

#define TEMP_HIST_MAX 1008
struct TempSample { time_t t; float c; };
TempSample tempHist[TEMP_HIST_MAX];
int tempHistHead = 0, tempHistCount = 0;
unsigned long lastTempSample = 0;

uint8_t coolDayPct    = 50;   // % to water on cool/overcast days (persisted)
uint8_t hotDayPct     = 150;  // % to water on hot/windy days (persisted)
uint8_t weatherScale  = 100;  // active scale factor; 0 = scheduled runs skipped (persisted with its fetch time)
uint8_t hotTempF      = 90;   // hot-day min temp threshold °F (persisted)
uint8_t hotWindKph    = 24;   // hot-day min wind threshold kph (persisted)
uint8_t hotOverrideF  = 85;   // at/above this temp, cloud/low-temp can't force a cool day (persisted)
uint8_t coolTempF     = 65;   // cool-day max temp threshold °F (persisted)
uint8_t coolCloudPct  = 80;   // cool-day min cloud cover % (persisted)
uint8_t coolPrecipX10 = 25;   // cool-day min precip ×10 mm (25 = 2.5 mm) (persisted)
uint8_t rainSkipMm    = 10;   // skip scheduled runs when forecast rain >= this, mm; 0 = off (persisted)
uint8_t freezeSkipF   = 35;   // skip scheduled runs when forecast low <= this, °F; 0 = off (persisted)
uint8_t weatherSkip   = WSKIP_NONE;  // why today's runs are skipped (persisted with weatherScale)
time_t  bootEpoch     = 0;    // wall-clock time of this boot, set once NTP is valid
time_t  lastWeatherFetch = 0;
time_t  lastWeatherAttempt = 0;
volatile bool weatherFetchActive = false;
static TaskHandle_t weatherTaskHandle = NULL;

uint8_t  flowPin             = 16;
uint32_t flowPulsesPerGallon = 0;       // 0 = not calibrated
volatile uint32_t flowPulseCount = 0;
uint32_t activeStartPulses   = 0;

// Atomic snapshot of the ISR-updated pulse counter from task context.
static inline uint32_t readFlowPulses() {
  portENTER_CRITICAL(&flowMux);
  uint32_t v = flowPulseCount;
  portEXIT_CRITICAL(&flowMux);
  return v;
}

#define FLOW_BASELINE_RUNS 3            // runs needed to establish per-zone baseline
uint16_t zoneFlowBaseline[NUM_ZONES]    = {};  // gal/min * 100; 0 = still learning
uint8_t  zoneBaselineCount[NUM_ZONES]   = {};  // valid runs accumulated so far
uint32_t zoneBaselineSum[NUM_ZONES]     = {};  // sum of rateX100 during learning
uint8_t  zoneFlowAlarmBits              = 0;   // bitmask: bit i = zone i has low-flow alarm
uint8_t  zoneFlowAlarmDismissed         = 0;   // bitmask: bit i = alarm dismissed for this instance
uint8_t  flowAlarmThreshPct             = 75;  // alarm when flow < this % of baseline

#define WEATHER_LOG_MAX 7
// Layout before 1.3.0, kept only to convert an old /wlog.bin instead of dropping it.
struct WeatherLogEntryV1 { time_t t; float maxF, precip, cloud, wind; uint8_t scale; bool ok; int16_t errCode; bool manual; };
// minF is NAN when unknown (entries converted from 1.2.x); skip is a WSKIP_* reason.
struct WeatherLogEntry { time_t t; float maxF, precip, cloud, wind; uint8_t scale; bool ok; int16_t errCode; bool manual; float minF; uint8_t skip; };
WeatherLogEntry wLog[WEATHER_LOG_MAX];
int wLogCount = 0, wLogHead = 0;

String clJson = "[]";
SemaphoreHandle_t clMux = nullptr;  // guards clJson between HTTP callbacks and the deferred write
Preferences       prefs;
SemaphoreHandle_t prefsMux = nullptr;  // guards all Preferences access across cores
bool timeValid = false;  // set true only after a successful NTP sync

// ── Deferred persistence ──────────────────────────────────────────────────────
// ESPAsyncWebServer callbacks run on the AsyncTCP task, which must not block: a
// saveConfig() there is ~60 NVS keys and a saveHistoryLog() is a 2.4 KB LittleFS
// write, both stalling every other connection. Handlers set a dirty bit instead and
// loop() does the actual write on its next pass (flushDirty).

#define DIRTY_CONFIG   0x01
#define DIRTY_PURGE    0x02   // trim history to the retention window (runs before the write)
#define DIRTY_HISTORY  0x04
#define DIRTY_TEMP     0x08
#define DIRTY_WLOG     0x10
#define DIRTY_CLOG     0x20

static uint8_t dirtyFlags = 0;
static portMUX_TYPE dirtyMux = portMUX_INITIALIZER_UNLOCKED;

static void markDirty(uint8_t bits) {
  portENTER_CRITICAL(&dirtyMux);
  dirtyFlags |= bits;
  portEXIT_CRITICAL(&dirtyMux);
}

// ── Log persistence (LittleFS) ────────────────────────────────────────────────

void saveHistoryLog() {
  File f = LittleFS.open("/hist.bin", "w");
  if (!f) { Serial.println("saveHistoryLog: open failed"); return; }
  f.write((uint8_t*)&histHead,  sizeof(histHead));
  f.write((uint8_t*)&histCount, sizeof(histCount));
  f.write((uint8_t*)history,    sizeof(history));
  f.close();
  Serial.printf("saveHistoryLog: %d entries written\n", histCount);
}

void saveTempHistory() {
  File f = LittleFS.open("/temp.bin", "w");
  if (!f) { Serial.println("saveTempHistory: open failed"); return; }
  f.write((uint8_t*)&tempHistHead,  sizeof(tempHistHead));
  f.write((uint8_t*)&tempHistCount, sizeof(tempHistCount));
  f.write((uint8_t*)tempHist,       sizeof(tempHist));
  f.close();
  Serial.printf("saveTempHistory: %d entries written\n", tempHistCount);
}

void saveWeatherLog() {
  File f = LittleFS.open("/wlog.bin", "w");
  if (!f) { Serial.println("saveWeatherLog: open failed"); return; }
  f.write((uint8_t*)&wLogHead,  sizeof(wLogHead));
  f.write((uint8_t*)&wLogCount, sizeof(wLogCount));
  f.write((uint8_t*)wLog,       sizeof(wLog));
  f.close();
  Serial.printf("saveWeatherLog: %d entries written\n", wLogCount);
}

void saveChangeLog() {
  // clJson is mutated by /pushcl on the AsyncTCP task while this runs on loop()'s.
  if (clMux) xSemaphoreTake(clMux, portMAX_DELAY);
  File f = LittleFS.open("/clog.json", "w");
  if (f) { f.print(clJson); f.close(); }
  else Serial.println("saveChangeLog: open failed");
  if (clMux) xSemaphoreGive(clMux);
}

void loadLogs() {
  // Directory listing for diagnostics
  File root = LittleFS.open("/");
  if (root) {
    File entry = root.openNextFile();
    if (!entry) Serial.println("LittleFS: filesystem empty");
    while (entry) {
      Serial.printf("LittleFS: %s  %u bytes\n", entry.name(), entry.size());
      entry = root.openNextFile();
    }
    root.close();
  }

  auto loadBin = [](const char* path, void* a, size_t sa, void* b, size_t sb, void* c, size_t sc) {
    File f = LittleFS.open(path, "r");
    if (!f) { Serial.printf("loadLogs: %s not found\n", path); return; }
    size_t got = f.size(), expect = sa + sb + sc;
    if (got != expect) {
      Serial.printf("loadLogs: %s size mismatch (got %u expect %u)\n", path, got, expect);
      f.close(); return;
    }
    f.read((uint8_t*)a, sa);
    f.read((uint8_t*)b, sb);
    f.read((uint8_t*)c, sc);
    f.close();
  };

  loadBin("/hist.bin", &histHead, sizeof(histHead), &histCount, sizeof(histCount), history, sizeof(history));
  loadBin("/temp.bin", &tempHistHead, sizeof(tempHistHead), &tempHistCount, sizeof(tempHistCount), tempHist, sizeof(tempHist));
  { // A 1.2.x /wlog.bin has no forecast low or skip reason: convert it, keep the week.
    const size_t v1Size = sizeof(wLogHead) + sizeof(wLogCount) + sizeof(WeatherLogEntryV1) * WEATHER_LOG_MAX;
    File f = LittleFS.open("/wlog.bin", "r");
    if (f && f.size() == v1Size) {
      static WeatherLogEntryV1 old[WEATHER_LOG_MAX];
      f.read((uint8_t*)&wLogHead,  sizeof(wLogHead));
      f.read((uint8_t*)&wLogCount, sizeof(wLogCount));
      f.read((uint8_t*)old,        sizeof(old));
      f.close();
      for (int i = 0; i < WEATHER_LOG_MAX; i++)
        wLog[i] = {old[i].t, old[i].maxF, old[i].precip, old[i].cloud, old[i].wind, old[i].scale,
                   old[i].ok, old[i].errCode, old[i].manual, NAN, WSKIP_NONE};
      Serial.println("loadLogs: converted the 1.2.x weather log");
      markDirty(DIRTY_WLOG);
    } else {
      if (f) f.close();
      loadBin("/wlog.bin", &wLogHead, sizeof(wLogHead), &wLogCount, sizeof(wLogCount), wLog, sizeof(wLog));
    }
  }

  // loadBin only validates file size, so head/count still come straight off flash.
  // A corrupt-but-right-sized file would otherwise index out of bounds: purgeHistory
  // and addHistory use histHead unwrapped, and a negative count makes
  // (head + count) % MAX negative. Drop the ring rather than trust garbage.
  auto clampRing = [](const char* what, int& head, int& count, int cap) {
    if (count < 0 || count > cap || head < 0 || head >= cap) {
      Serial.printf("loadLogs: %s ring invalid (head=%d count=%d cap=%d) — discarding\n",
                    what, head, count, cap);
      head = 0; count = 0;
    }
  };
  clampRing("hist", histHead,     histCount,     HISTORY_MAX);
  clampRing("temp", tempHistHead, tempHistCount, TEMP_HIST_MAX);
  clampRing("wlog", wLogHead,     wLogCount,     WEATHER_LOG_MAX);

  // Rescale tenths-of-a-gallon entries written before the precision fix, and drop the
  // flow baselines learned from them — those were derived from truncated volumes, so
  // checking accurate rates against them would misfire. They re-learn over 3 runs.
  {
    if (prefsMux) xSemaphoreTake(prefsMux, portMAX_DELAY);
    Preferences mp; mp.begin("irr", false);
    bool migrate = mp.getUChar("logVer", 0) < 1;
    if (migrate) mp.putUChar("logVer", 1);
    mp.end();
    if (prefsMux) xSemaphoreGive(prefsMux);
    if (migrate) {
      for (int i = 0; i < histCount; i++) {
        HistoryEntry& e = history[(histHead + i) % HISTORY_MAX];
        uint32_t v = (uint32_t)e.gallonsX100 * 10U;
        e.gallonsX100 = (uint16_t)(v > 65535U ? 65535U : v);
      }
      for (int z = 0; z < NUM_ZONES; z++) {
        zoneFlowBaseline[z] = 0; zoneBaselineCount[z] = 0; zoneBaselineSum[z] = 0;
      }
      zoneFlowAlarmBits = 0; zoneFlowAlarmDismissed = 0;
      Serial.printf("Log migration: rescaled %d entries to hundredths, reset flow baselines\n", histCount);
      markDirty(DIRTY_HISTORY | DIRTY_CONFIG);
    }
  }

  Serial.printf("Logs loaded: hist=%d temp=%d wlog=%d\n", histCount, tempHistCount, wLogCount);
  { File f = LittleFS.open("/clog.json", "r"); if (f) { clJson = f.readString(); f.close(); } }
}

// w and d are the forecast and decision of a successful fetch; null/unused on failure.
void pushWeatherLog(time_t t, bool ok, int16_t errCode, bool manual,
                    const WeatherInputs* w = nullptr, WeatherDecision d = {0, WSKIP_NONE}) {
  int idx = (wLogHead + wLogCount) % WEATHER_LOG_MAX;
  wLog[idx] = {t, w ? w->maxF : 0, w ? w->precipMm : 0, w ? w->cloudPct : 0, w ? w->windKph : 0,
               d.scale, ok, errCode, manual, w ? w->minF : NAN, d.skip};
  if (wLogCount < WEATHER_LOG_MAX) wLogCount++;
  else wLogHead = (wLogHead + 1) % WEATHER_LOG_MAX;
  markDirty(DIRTY_WLOG);
}

AsyncWebServer    server(80);

inline float toF(float c) { return c * 9.0f / 5.0f + 32.0f; }

void addTempSample(time_t t, float c) {
  int idx = (tempHistHead + tempHistCount) % TEMP_HIST_MAX;
  tempHist[idx] = {t, c};
  if (tempHistCount < TEMP_HIST_MAX) tempHistCount++;
  else tempHistHead = (tempHistHead + 1) % TEMP_HIST_MAX;
  markDirty(DIRTY_TEMP);
}

// ── Queue ─────────────────────────────────────────────────────────────────────

void enqueue(uint8_t z, uint32_t secs, uint8_t trigger = 0) {
  portENTER_CRITICAL(&stateMux);
  if (qSize < QUEUE_MAX)
    qBuf[(qHead + qSize++) % QUEUE_MAX] = {z, secs, trigger};
  portEXIT_CRITICAL(&stateMux);
}

QEntry dequeue() {  // must be called while holding stateMux
  QEntry e = qBuf[qHead];
  qHead = (qHead + 1) % QUEUE_MAX;
  qSize--;
  return e;
}

void clearQueue() {
  portENTER_CRITICAL(&stateMux);
  qSize = 0;
  portEXIT_CRITICAL(&stateMux);
}

void removeFromQueue(int z) {
  portENTER_CRITICAL(&stateMux);
  QEntry tmp[QUEUE_MAX]; int n = 0;
  for (int i = 0; i < qSize; i++) {
    QEntry e = qBuf[(qHead + i) % QUEUE_MAX];
    if (e.zone != (uint8_t)z) tmp[n++] = e;
  }
  qHead = 0; qSize = n;
  memcpy(qBuf, tmp, n * sizeof(QEntry));
  portEXIT_CRITICAL(&stateMux);
}

// ── LED ───────────────────────────────────────────────────────────────────────

void updateLED() {
  if (activeZone >= 0) {
    led.setBrightness(70);
    led.setPixelColor(0, led.Color(0, 0, 255));
  } else {
    led.setBrightness(30);
    led.setPixelColor(0, led.Color(0, 255, 0));
  }
  led.show();
}

// ── Flow sensor ───────────────────────────────────────────────────────────────

void saveConfig();  // forward declaration — defined after loadConfig

// Evaluate a completed zone run against its flow baseline.
// rateX100 = gal/min * 100.  Skips short/zero-flow runs during learning phase.
// Returns true if this run came in below the low-flow threshold.
bool checkFlowRate(uint8_t zone, uint32_t pulsesUsed, uint16_t durSecs) {
  if (zone >= NUM_ZONES || flowPulsesPerGallon == 0) return false;
  if (durSecs < 30) return false;                   // too short to be meaningful
  // gal/min * 100, straight from pulses: pulses * 60 / ppg / durSecs, scaled by 100.
  // Deriving this from the rounded volume made every sub-0.1 gal run read as zero flow.
  uint32_t rateX100 = (uint32_t)((uint64_t)pulsesUsed * 6000ULL /
                                 ((uint64_t)flowPulsesPerGallon * durSecs));

  if (zoneFlowBaseline[zone] == 0) {
    // still in learning phase — only accumulate positive readings
    if (rateX100 == 0) return false;
    zoneBaselineSum[zone] += rateX100;
    zoneBaselineCount[zone]++;
    if (zoneBaselineCount[zone] >= FLOW_BASELINE_RUNS) {
      zoneFlowBaseline[zone] = (uint16_t)(zoneBaselineSum[zone] / FLOW_BASELINE_RUNS);
      Serial.printf("Zone %d flow baseline: %.2f gal/min (%d runs)\n",
        zone, zoneFlowBaseline[zone] / 100.0f, FLOW_BASELINE_RUNS);
      markDirty(DIRTY_CONFIG);   // persist completed baseline
    }
    return false;
  }

  // baseline established — check against threshold
  uint32_t threshold = (uint32_t)zoneFlowBaseline[zone] * flowAlarmThreshPct / 100;
  bool wasAlarm = (zoneFlowAlarmBits >> zone) & 1;
  bool isLow    = rateX100 < threshold;
  if (isLow) {
    if (!wasAlarm) {
      zoneFlowAlarmBits      |= (1 << zone);
      zoneFlowAlarmDismissed &= ~(1 << zone);   // fresh instance — show banner again
      markDirty(DIRTY_CONFIG);
      Serial.printf("Zone %d LOW FLOW: %.2f gal/min (baseline %.2f, threshold %d%%)\n",
        zone, rateX100 / 100.0f, zoneFlowBaseline[zone] / 100.0f, flowAlarmThreshPct);
    }
  } else {
    if (wasAlarm) {
      zoneFlowAlarmBits      &= ~(1 << zone);
      zoneFlowAlarmDismissed &= ~(1 << zone);
      markDirty(DIRTY_CONFIG);
      Serial.printf("Zone %d flow alarm cleared: %.2f gal/min\n", zone, rateX100 / 100.0f);
    }
  }
  return isLow;
}

void IRAM_ATTR flowPulseISR() {
  portENTER_CRITICAL_ISR(&flowMux);
  flowPulseCount++;
  portEXIT_CRITICAL_ISR(&flowMux);
}

void setupFlowSensor(uint8_t newPin) {
  static bool attached = false;
  if (attached) detachInterrupt(digitalPinToInterrupt(flowPin));  // skip on first boot — nothing to detach yet
  flowPin = newPin;
  pinMode(flowPin, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(flowPin), flowPulseISR, FALLING);
  attached = true;
}

// ── Relay ─────────────────────────────────────────────────────────────────────

void setRelay(int idx, bool on) {
  bool pinOn = RELAY_ACTIVE_LOW ? !on : on;
  digitalWrite(relayPins[idx], pinOn ? HIGH : LOW);
  updateLED();
}

void purgeHistory() {
  time_t now; time(&now);
  time_t cutoff = now - (time_t)historyDays * 86400;
  if (histCount == 0 || history[histHead].start >= cutoff) return;
  HistoryEntry tmp[HISTORY_MAX]; int n = 0;
  for (int i = 0; i < histCount; i++) {
    HistoryEntry& e = history[(histHead + i) % HISTORY_MAX];
    if (e.start >= cutoff) tmp[n++] = e;
  }
  histHead = 0; histCount = n;
  memcpy(history, tmp, n * sizeof(HistoryEntry));
}

void addHistory(HistoryEntry e) {
  if (histCount >= HISTORY_MAX) {
    history[histHead] = e;
    histHead = (histHead + 1) % HISTORY_MAX;
  } else {
    history[(histHead + histCount) % HISTORY_MAX] = e;
    histCount++;
  }
  markDirty(DIRTY_PURGE | DIRTY_HISTORY);
}

// requireZone >= 0 stops only if that zone is currently active; -1 stops whatever is active.
void stopActive(int requireZone = -1) {
  portENTER_CRITICAL(&stateMux);
  if (activeZone < 0 || (requireZone >= 0 && activeZone != requireZone)) {
    portEXIT_CRITICAL(&stateMux);
    return;
  }
  time_t now; time(&now);
  long     elapsed    = (long)(now - activeStartTime);
  if (elapsed < 0) elapsed = 0;          // clock stepped backwards mid-run
  uint16_t dur        = (uint16_t)(elapsed > 65535L ? 65535L : elapsed);
  int8_t   zone       = activeZone;
  uint8_t  trig       = activeTrigger;
  time_t   start      = activeStartTime;
  uint32_t startPulses= activeStartPulses;
  activeZone = -1; activeEndTime = 0; activeStartTime = 0;
  portEXIT_CRITICAL(&stateMux);
  uint32_t pulsesUsed = readFlowPulses() - startPulses;
  uint16_t gallonsX100 = 0;
  if (flowPulsesPerGallon > 0) {
    uint64_t v = (uint64_t)pulsesUsed * 100ULL / flowPulsesPerGallon;
    gallonsX100 = (uint16_t)(v > 65535ULL ? 65535ULL : v);
  }
  bool lowFlow = checkFlowRate((uint8_t)zone, pulsesUsed, dur);
  if (lowFlow) trig |= HIST_LOWFLOW;
  addHistory({start, dur, (uint8_t)zone, trig, gallonsX100});
  setRelay(zone, false);
  Serial.printf("Zone %d (%s) done after %us\n", zone, relayNames[zone], dur);
}

void allOffFn() {
  clearQueue(); stopActive();
  for (int i = 0; i < NUM_ZONES; i++) setRelay(i, false);
}

// ── Persistence ───────────────────────────────────────────────────────────────

void loadConfig() {
  if (prefsMux) xSemaphoreTake(prefsMux, portMAX_DELAY);
  prefs.begin("irr", true);
  for (int i = 0; i < NUM_ZONES; i++) {
    char k[10];
    snprintf(k, sizeof(k), "n%d", i);
    String nm = prefs.getString(k, relayNames[i]); nm.toCharArray(relayNames[i], 32);
    snprintf(k, sizeof(k), "p%d", i); relayPins[i] = prefs.getUChar(k, relayPins[i]);
    for (int pr = 0; pr < NUM_PROGRAMS; pr++) {
      snprintf(k, sizeof(k), "d%d_%d", i, pr);
      zoneDuration[i][pr] = prefs.getUShort(k, 0);
      snprintf(k, sizeof(k), "zd%d_%d", i, pr);
      zoneDays[i][pr] = prefs.getUChar(k, 0x7F);
    }
  }
  for (int pr = 0; pr < NUM_PROGRAMS; pr++) {
    char k[10];
    snprintf(k, sizeof(k), "pe%d", pr); programs[pr].enabled = prefs.getBool(k,   programs[pr].enabled);
    snprintf(k, sizeof(k), "ph%d", pr); programs[pr].hour    = prefs.getUChar(k,  programs[pr].hour);
    snprintf(k, sizeof(k), "pm%d", pr); programs[pr].minute  = prefs.getUChar(k,  programs[pr].minute);
    snprintf(k, sizeof(k), "pw%d", pr); programs[pr].days    = prefs.getUChar(k,  programs[pr].days);
  }
  zoneEnabledBits = prefs.getUChar("zEn", 0xFF);
  historyDays     = prefs.getUChar("hdays", 7);
  coolDayPct      = prefs.getUChar("wPct",  50);
  hotDayPct       = prefs.getUChar("wHPct", 150);
  hotTempF        = prefs.getUChar("wHTF",  90);
  hotWindKph      = prefs.getUChar("wHWK",  24);
  hotOverrideF    = prefs.getUChar("wHOF",  85);
  coolTempF       = prefs.getUChar("wCTF",  65);
  coolCloudPct    = prefs.getUChar("wCCP",  80);
  coolPrecipX10   = prefs.getUChar("wCPX",  25);
  rainSkipMm      = prefs.getUChar("wRSk",  10);
  freezeSkipF     = prefs.getUChar("wFSk",  35);
  lastWeatherFetch    = (time_t)prefs.getULong("wFetch",   0);
  weatherScale        = prefs.getUChar("wScale", 100);  // validated against the fetch time once time is known
  weatherSkip         = prefs.getUChar("wSkip",  WSKIP_NONE);
  flowPin             = prefs.getUChar("flowPin", 16);
  flowPulsesPerGallon = prefs.getULong("flowPPG",  0);
  zoneFlowAlarmBits   = prefs.getUChar("zfAlarm",  0);
  zoneFlowAlarmDismissed = prefs.getUChar("zfDism", 0);
  flowAlarmThreshPct  = prefs.getUChar("zfPct",   75);
  for (int i = 0; i < NUM_ZONES; i++) {
    char k[10];
    snprintf(k, sizeof(k), "zfb%d",  i); zoneFlowBaseline[i]  = prefs.getUShort(k, 0);
    snprintf(k, sizeof(k), "zfbc%d", i); zoneBaselineCount[i] = prefs.getUChar(k,  0);
    snprintf(k, sizeof(k), "zfbs%d", i); zoneBaselineSum[i]   = prefs.getULong(k,  0);
  }
  uint8_t cfgVer = prefs.getUChar("cfgVer", 0);
  prefs.end();
  if (prefsMux) xSemaphoreGive(prefsMux);
  if (cfgVer < 2) {
    for (int i = 0; i < NUM_ZONES; i++)
      for (int pr = 0; pr < NUM_PROGRAMS; pr++)
        if (zoneDuration[i][pr] > 0)
          zoneDuration[i][pr] = (uint16_t)min((uint32_t)zoneDuration[i][pr] * 60, (uint32_t)65535);
    saveConfig();
  }
}

void saveConfig() {
  if (prefsMux) xSemaphoreTake(prefsMux, portMAX_DELAY);
  prefs.begin("irr", false);
  for (int i = 0; i < NUM_ZONES; i++) {
    char k[10];
    snprintf(k, sizeof(k), "n%d", i);  prefs.putString(k, relayNames[i]);
    snprintf(k, sizeof(k), "p%d", i);  prefs.putUChar(k,  relayPins[i]);
    for (int pr = 0; pr < NUM_PROGRAMS; pr++) {
      snprintf(k, sizeof(k), "d%d_%d", i, pr);  prefs.putUShort(k, zoneDuration[i][pr]);
      snprintf(k, sizeof(k), "zd%d_%d", i, pr); prefs.putUChar(k,  zoneDays[i][pr]);
    }
  }
  for (int pr = 0; pr < NUM_PROGRAMS; pr++) {
    char k[10];
    snprintf(k, sizeof(k), "pe%d", pr); prefs.putBool(k,   programs[pr].enabled);
    snprintf(k, sizeof(k), "ph%d", pr); prefs.putUChar(k,  programs[pr].hour);
    snprintf(k, sizeof(k), "pm%d", pr); prefs.putUChar(k,  programs[pr].minute);
    snprintf(k, sizeof(k), "pw%d", pr); prefs.putUChar(k,  programs[pr].days);
  }
  prefs.putUChar("zEn",    zoneEnabledBits);
  prefs.putUChar("hdays",  historyDays);
  prefs.putUChar("wPct",   coolDayPct);
  prefs.putUChar("wHPct",  hotDayPct);
  prefs.putUChar("wHTF",   hotTempF);
  prefs.putUChar("wHWK",   hotWindKph);
  prefs.putUChar("wHOF",   hotOverrideF);
  prefs.putUChar("wCTF",   coolTempF);
  prefs.putUChar("wCCP",   coolCloudPct);
  prefs.putUChar("wCPX",   coolPrecipX10);
  prefs.putUChar("wRSk",   rainSkipMm);
  prefs.putUChar("wFSk",   freezeSkipF);
  prefs.putULong("wFetch",   (unsigned long)lastWeatherFetch);
  prefs.putUChar("wScale",   weatherScale);
  prefs.putUChar("wSkip",    weatherSkip);
  prefs.putUChar("flowPin",  flowPin);
  prefs.putULong("flowPPG",  flowPulsesPerGallon);
  prefs.putUChar("zfAlarm",  zoneFlowAlarmBits);
  prefs.putUChar("zfDism",   zoneFlowAlarmDismissed);
  prefs.putUChar("zfPct",    flowAlarmThreshPct);
  for (int i = 0; i < NUM_ZONES; i++) {
    char k[10];
    snprintf(k, sizeof(k), "zfb%d",  i); prefs.putUShort(k, zoneFlowBaseline[i]);
    snprintf(k, sizeof(k), "zfbc%d", i); prefs.putUChar(k,  zoneBaselineCount[i]);
    snprintf(k, sizeof(k), "zfbs%d", i); prefs.putULong(k,  zoneBaselineSum[i]);
  }
  prefs.putUChar("cfgVer", 2);
  prefs.end();
  if (prefsMux) xSemaphoreGive(prefsMux);
}

// Perform the writes that HTTP handlers deferred. Runs on loop()'s task only.
// Flags are claimed under the spinlock so a handler firing mid-flush re-arms its bit
// rather than having the write silently dropped.
static void flushDirty() {
  portENTER_CRITICAL(&dirtyMux);
  uint8_t f = dirtyFlags; dirtyFlags = 0;
  portEXIT_CRITICAL(&dirtyMux);
  if (!f) return;
  if (f & DIRTY_CONFIG)  saveConfig();
  if (f & DIRTY_PURGE)   purgeHistory();   // must precede the history write
  if (f & DIRTY_HISTORY) saveHistoryLog();
  if (f & DIRTY_TEMP)    saveTempHistory();
  if (f & DIRTY_WLOG)    saveWeatherLog();
  if (f & DIRTY_CLOG)    saveChangeLog();
}

// ── Weather ───────────────────────────────────────────────────────────────────

// Targeted write of just the weather-state keys — avoids a full saveConfig()
// (~60 NVS keys) from the weather task on every successful fetch.
static void persistWeatherState() {
  if (prefsMux) xSemaphoreTake(prefsMux, portMAX_DELAY);
  Preferences p; p.begin("irr", false);
  p.putULong("wFetch", (unsigned long)lastWeatherFetch);
  p.putUChar("wScale", weatherScale);
  p.putUChar("wSkip",  weatherSkip);
  p.end();
  if (prefsMux) xSemaphoreGive(prefsMux);
}

// weatherScale and weatherSkip are persisted so a reboot part-way through a day keeps
// that day's adjustment: the daily fetch window may already have passed, so there
// would be no chance to recompute it. They must not outlive their forecast, though,
// or a failed fetch would silently apply yesterday's scale (or skip) to today:
// checkSchedules() calls this before every run, see WEATHER_VALID_SECS.
// Requires valid time. Returns true if it discarded a stale adjustment.
bool expireStaleWeatherScale() {
  if (weatherScale == 100 && weatherSkip == WSKIP_NONE) return false;
  time_t now; time(&now);
  if (!weatherIsStale(now, lastWeatherFetch)) return false;
  Serial.printf("Weather: discarding stale %d%% scale (skip: %s)\n", weatherScale, skipName(weatherSkip));
  weatherScale = 100; weatherSkip = WSKIP_NONE; persistWeatherState();
  return true;
}

void fetchWeather(bool manual = false) {
  weatherFetchActive = true;
  time_t now; time(&now);
  lastWeatherAttempt = now;
  String url = String("https://api.open-meteo.com/v1/forecast?latitude=") +
               String(WEATHER_LAT, 4) + "&longitude=" + String(WEATHER_LON, 4) +
               "&daily=temperature_2m_max,temperature_2m_min,precipitation_sum,cloud_cover_mean,wind_speed_10m_max"
               "&forecast_days=1&timezone=America%2FLos_Angeles";
  int code = 0;
  String body;
  Serial.printf("Weather fetch started (manual=%d, scale currently %d%%)\n", manual, weatherScale);
  for (int attempt = 0; attempt < 4; attempt++) {
    if (attempt > 0) {
      Serial.printf("Weather fetch: waiting 30min before retry %d/4\n", attempt + 1);
      vTaskDelay(pdMS_TO_TICKS(WEATHER_SLEEP_MS));
    }
    if (WiFi.status() != WL_CONNECTED) {
      Serial.printf("Weather fetch attempt %d/4: WiFi down, reconnecting\n", attempt + 1);
      WiFi.reconnect();
      for (int w = 0; w < 30 && WiFi.status() != WL_CONNECTED; w++)
        vTaskDelay(pdMS_TO_TICKS(500));
      if (WiFi.status() != WL_CONNECTED) {
        Serial.printf("Weather fetch attempt %d/4: WiFi still down, will retry\n", attempt + 1);
        code = -1; continue;
      }
      Serial.printf("Weather fetch: WiFi reconnected, IP: %s\n", WiFi.localIP().toString().c_str());
    }
    WiFiClientSecure client; client.setInsecure();
    client.setHandshakeTimeout(10);     // TLS handshake timeout (seconds)
    HTTPClient http;
    http.setConnectTimeout(5000);       // TCP connect timeout (ms)
    http.setTimeout(10000);             // read timeout (ms)
    if (!http.begin(client, url)) {
      http.end(); code = -1;
      Serial.printf("Weather fetch attempt %d/4: http.begin failed\n", attempt + 1);
      continue;
    }
    code = http.GET();
    if (code == 200) { body = http.getString(); http.end(); break; }
    http.end();
    Serial.printf("Weather fetch attempt %d/4 failed: code=%d\n", attempt + 1, code);
    bool transient = (code == -1) || (code == -11) || (code >= 500 && code <= 599);
    if (!transient) break;
  }
  if (code != 200) {
    Serial.printf("Weather fetch failed after all attempts: code=%d\n", code);
    pushWeatherLog(now, false, (int16_t)code, manual);
    weatherFetchActive = false; return;
  }
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, body);
  if (err) { Serial.printf("Weather JSON error: %s\n", err.c_str()); pushWeatherLog(now, false, -2, manual); weatherFetchActive = false; return; }
  JsonObject daily = doc["daily"];
  if (daily.isNull() || !daily["temperature_2m_max"].is<JsonArray>() ||
      daily["temperature_2m_max"].as<JsonArray>().size() == 0) {
    Serial.println("Weather JSON: unexpected structure");
    pushWeatherLog(now, false, -2, manual);
    weatherFetchActive = false; return;
  }
  WeatherInputs w;
  w.maxF     = daily["temperature_2m_max"][0].as<float>() * 9.0f / 5.0f + 32.0f;
  float minC = daily["temperature_2m_min"][0] | NAN;
  w.minF     = isnan(minC) ? NAN : minC * 9.0f / 5.0f + 32.0f;
  w.precipMm = daily["precipitation_sum"][0]  | 0.0f;
  w.cloudPct = daily["cloud_cover_mean"][0]   | 0.0f;
  w.windKph  = daily["wind_speed_10m_max"][0] | 0.0f;
  WeatherRules rules = {coolDayPct, hotDayPct, hotTempF, hotWindKph, hotOverrideF,
                        coolTempF, coolCloudPct, coolPrecipX10, rainSkipMm, freezeSkipF};
  WeatherDecision dec = decideWatering(w, rules);
  // Fetch time first: checkSchedules() discards an adjustment whose fetch looks stale
  // and must never see the new scale paired with yesterday's fetch time.
  lastWeatherFetch = now;
  weatherScale = dec.scale;
  weatherSkip  = dec.skip;
  persistWeatherState();
  pushWeatherLog(now, true, 0, manual, &w, dec);
  Serial.printf("Weather: high %.1f°F low %.1f°F %.1fmm %.0f%% cloud %.1fkph wind → scale %d%% (skip: %s)\n",
                w.maxF, w.minF, w.precipMm, w.cloudPct, w.windKph, dec.scale, skipName(dec.skip));
  weatherFetchActive = false;
}

// ── Scheduler ─────────────────────────────────────────────────────────────────

// Apply the active weather scale to a configured zone duration. Clamped to
// MAX_RELAY_SECS at the top: hotDayPct can reach 200%, which would otherwise push
// a long zone past the hard per-run cap that the HTTP inputs enforce.
// A scale of 0 is a weather skip. checkSchedules() queues nothing then, so only a
// manual program run gets here, and a person asking for water gets 100%.
static uint32_t scaledDuration(uint16_t baseSecs) {
  uint32_t scale = weatherScale ? weatherScale : 100;
  uint32_t d = (uint32_t)baseSecs * scale / 100;
  if (d < 1) d = 1;
  if (d > MAX_RELAY_SECS) d = MAX_RELAY_SECS;
  return d;
}

void checkSchedules() {
  if (!timeValid) return;
  expireStaleWeatherScale();
  static const char* DOW[] = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
  time_t now; struct tm ti;
  time(&now); localtime_r(&now, &ti);
  for (int pr = 0; pr < NUM_PROGRAMS; pr++) {
    WateringProgram& p = programs[pr];
    // Only evaluate at the scheduled minute, and dedupe so we log/fire once per occurrence
    // (checkSchedules runs every 15s, so the target minute is seen ~4 times).
    if (ti.tm_hour != p.hour || ti.tm_min != p.minute) continue;
    if (now - progLastFired[pr] < 120) continue;
    progLastFired[pr] = now;
    if (!p.enabled) {
      Serial.printf("Program %d (%s): due now but skipped — program disabled\n", pr, PROG_NAMES[pr]);
      continue;
    }
    if (!(p.days & (1 << ti.tm_wday))) {
      Serial.printf("Program %d (%s): due now but skipped — %s not in program days (mask 0x%02X)\n",
                    pr, PROG_NAMES[pr], DOW[ti.tm_wday], p.days);
      continue;
    }
    if (weatherSkip != WSKIP_NONE) {
      Serial.printf("Program %d (%s): due now but skipped — %s in today's forecast\n",
                    pr, PROG_NAMES[pr], weatherSkip == WSKIP_FREEZE ? "frost" : "rain");
      continue;
    }
    int n = 0, configured = 0, switchedOff = 0;
    for (int z = 0; z < NUM_ZONES; z++) {
      if (zoneDuration[z][pr] == 0) continue;
      configured++;
      if (!((zoneEnabledBits >> z) & 1)) { switchedOff++; continue; }
      if (!(zoneDays[z][pr] & (1 << ti.tm_wday))) continue;
      enqueue(z, scaledDuration(zoneDuration[z][pr]), pr + 1); n++;
    }
    if (switchedOff)
      Serial.printf("Program %d (%s): %d of %d configured zones are switched off\n",
                    pr, PROG_NAMES[pr], switchedOff, configured);
    if (n == 0 && configured > switchedOff)
      Serial.printf("Program %d (%s): queued 0 zones — all %d remaining zones have %s disabled at zone level\n",
                    pr, PROG_NAMES[pr], configured - switchedOff, DOW[ti.tm_wday]);
    else
      Serial.printf("Program %d (%s): queued %d zones\n", pr, PROG_NAMES[pr], n);
  }
}

void runQueue() {
  time_t now; time(&now);

  portENTER_CRITICAL(&stateMux);
  bool needStop = (activeZone >= 0 && now >= activeEndTime);
  portEXIT_CRITICAL(&stateMux);
  if (needStop) stopActive();

  portENTER_CRITICAL(&stateMux);
  if (activeZone < 0 && qSize > 0) {
    QEntry e = dequeue();
    activeZone = e.zone; activeEndTime = now + e.secs;
    activeStartTime = now; activeTrigger = e.trigger;
    portEXIT_CRITICAL(&stateMux);
    activeStartPulses = readFlowPulses();
    setRelay(e.zone, true);
    Serial.printf("Queue: Zone %d (%s) ON for %lus\n", e.zone, relayNames[e.zone], (unsigned long)e.secs);
  } else {
    portEXIT_CRITICAL(&stateMux);
  }
}

static String jsonEsc(const char* s) {
  String r; r.reserve(strlen(s) + 4);
  for (; *s; s++) {
    switch (*s) {
      case '"':  r += "\\\""; break;
      case '\\': r += "\\\\"; break;
      case '\n': r += "\\n";  break;
      case '\r': r += "\\r";  break;
      case '\t': r += "\\t";  break;
      case '\b': r += "\\b";  break;
      case '\f': r += "\\f";  break;
      default:   r += *s;     break;
    }
  }
  return r;
}

// ── Web page ──────────────────────────────────────────────────────────────────

static const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Irrigation Control</title>
<link rel="icon" href="data:image/svg+xml,<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 32 32'><path d='M16 3C16 3 5 15 5 21.5C5 27.851 9.925 32 16 32s11-4.149 11-10.5C27 15 16 3 16 3z' fill='%230ea5e9'/><path d='M12 25c-1.5-1-2.5-3-2-5' stroke='white' stroke-width='1.5' fill='none' stroke-linecap='round'/></svg>">
<style>
*{box-sizing:border-box;margin:0;padding:0}
html{font-size:17px}
body{font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',sans-serif;background:#0f172a;color:#e2e8f0;min-height:100vh;display:flex;flex-direction:column;align-items:center;padding:1.5rem 1rem 3rem}
h1{font-size:1.4rem;font-weight:600;color:#7dd3fc;letter-spacing:.05em;text-transform:uppercase;margin-bottom:.25rem}
#clock{font-size:1.1rem;font-weight:600;color:#fff;margin-bottom:.3rem;letter-spacing:.04em}
.sec{font-size:.95rem;font-weight:700;letter-spacing:.1em;text-transform:uppercase;color:#94a3b8;margin:.2rem 0 .4rem;width:100%;max-width:500px}
.prog-grid{display:flex;flex-direction:column;gap:.75rem;width:100%;max-width:500px}
.pcard{background:#1e293b;border-radius:.875rem;padding:.9rem;border:1px solid #475569;transition:border-color .2s}
.pcard.on{border-color:#0284c7}
.phead{display:flex;align-items:center;justify-content:space-between;margin-bottom:.65rem}
.pname{font-size:.9rem;font-weight:700;color:#7dd3fc;letter-spacing:.08em;text-transform:uppercase}
.ptog{width:36px;height:20px;background:#334155;border-radius:20px;border:none;cursor:pointer;position:relative;transition:background .2s;flex-shrink:0}
.ptog::after{content:'';position:absolute;top:2px;left:2px;width:16px;height:16px;background:#fff;border-radius:50%;transition:transform .2s}
.ptog.on{background:#0284c7}.ptog.on::after{transform:translateX(16px)}
.ptime{width:100%;background:#0f172a;border:1px solid #475569;border-radius:.3rem;color:#e2e8f0;padding:.3rem .45rem;font-size:.85rem;margin-bottom:.5rem;color-scheme:dark}
.ptime:focus{outline:none;border-color:#7dd3fc}
.days{display:flex;gap:.2rem;justify-content:center;margin-bottom:.6rem}
.day{width:26px;height:26px;border-radius:.25rem;border:1px solid #475569;background:#0f172a;color:#94a3b8;font-size:.72rem;font-weight:700;cursor:pointer;transition:background .15s,color .15s}
.day.on{background:#0369a1;color:#e0f2fe;border-color:#0369a1}
.days.dis .day{opacity:.3;pointer-events:none}
.sbtn{width:100%;background:#0369a1;color:#e0f2fe;border:none;border-radius:.3rem;padding:.35rem;font-size:.85rem;font-weight:600;cursor:pointer;letter-spacing:.04em;transition:background .15s}
.sbtn:hover{background:#0284c7}
.zone-grid{display:flex;flex-direction:column;gap:.75rem;width:100%;max-width:500px}
.zcard{background:#1e293b;border-radius:.875rem;padding:.9rem 1rem .5rem;border:1px solid #475569;transition:border-color .2s}
.zcard.active{border-color:#22c55e}
.zcard.queued{border-color:#f59e0b}
.ztop{display:flex;align-items:center;gap:.5rem;margin-bottom:.7rem}
.zname{font-size:1rem;font-weight:600;color:#e2e8f0;flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.zbadge{font-size:.58rem;font-weight:700;letter-spacing:.07em;padding:.15rem .4rem;border-radius:.25rem;text-transform:uppercase;white-space:nowrap}
.zbadge.active{background:#166534;color:#86efac}
.zbadge.queued{background:#78350f;color:#fcd34d}
.ztog{width:44px;height:24px;background:#334155;border-radius:24px;border:none;cursor:pointer;position:relative;transition:background .2s;flex-shrink:0}
.ztog::after{content:'';position:absolute;top:2px;left:2px;width:20px;height:20px;background:#fff;border-radius:50%;transition:transform .2s}
.ztog.on{background:#22c55e}.ztog.on::after{transform:translateX(20px)}
.ebtn{background:none;border:none;color:#64748b;cursor:pointer;font-size:.95rem;padding:.15rem;border-radius:.25rem;transition:color .15s;line-height:1;flex-shrink:0}
.ebtn:hover{color:#94a3b8}
.zdurs{display:grid;grid-template-columns:1fr 1fr;gap:.5rem;margin-bottom:.4rem}
.dfield{display:flex;flex-direction:column;gap:.2rem}
.zdurs .dfield:first-child{border-right:1px solid #334155;padding-right:.5rem}
.dlabel{font-size:.68rem;font-weight:600;letter-spacing:.07em;color:#e2e8f0;text-transform:uppercase}
.dur-row{display:flex;align-items:center;gap:.3rem}
.dur-row input{width:calc(4ch + 20px);min-width:0;background:#0f172a;border:1px solid #475569;border-radius:.3rem;color:#f8fafc;padding:.28rem .4rem;font-size:.82rem;text-align:center}
.dur-row input:focus{outline:none;border-color:#7dd3fc}
.dur-row span{font-size:.75rem;font-weight:600;color:#e2e8f0;white-space:nowrap}
.ep{display:none;flex-direction:column;gap:.45rem;border-top:1px solid #475569;padding-top:.65rem;margin-top:.4rem}
.ep.open{display:flex}
.ep label{font-size:.68rem;font-weight:600;color:#e2e8f0;letter-spacing:.07em;text-transform:uppercase;display:block;margin-bottom:.15rem}
.ep input[type=text],.ep input[type=number]{background:#0f172a;border:1px solid #475569;border-radius:.3rem;color:#f8fafc;padding:.3rem .45rem;font-size:.78rem;width:100%}
.ep input:focus{outline:none;border-color:#7dd3fc}
.footer{margin-top:1.25rem}
.alloff{padding:.65rem 1.75rem;background:transparent;color:#f87171;border:1px solid #7f1d1d;border-radius:.5rem;font-size:.82rem;font-weight:600;letter-spacing:.05em;cursor:pointer;transition:background .15s,border-color .15s,color .15s}
.alloff:hover{background:#3f1010;border-color:#b91c1c;color:#fca5a5}
.topbar{display:flex;align-items:center;width:100%;max-width:500px;position:relative;margin-bottom:.25rem}
.topbar h1{text-align:left}
#uptime{color:#94a3b8;font-size:.9rem;font-weight:600;letter-spacing:.03em;text-align:center;white-space:nowrap}
#chip-temp{color:#94a3b8;font-size:.9rem;font-weight:600;letter-spacing:.03em;text-align:right;white-space:nowrap}
body.light{background:#f1f5f9;color:#1e293b}
body.light h1{color:#0369a1}
body.light #clock{color:#1e293b}
body.light .sec{color:#475569}
body.light .pcard,body.light .zcard,body.light .modal{background:#fff;border-color:#94a3b8}
body.light .pcard.on{border-color:#0284c7}
body.light .zcard.active{border-color:#22c55e}
body.light .zcard.queued{border-color:#f59e0b}
body.light .pname{color:#0369a1}
body.light .zname{color:#1e293b}
body.light .ebtn{color:#94a3b8}
body.light .dlabel,body.light .ep label,body.light .dur-row span,body.light .ztog-label{color:#1e293b;font-weight:600}
body.light .zdurs .dfield:first-child{border-color:#cbd5e1}
body.light .ptog{background:#94a3b8}
body.light .ztog{background:#94a3b8}
body.light .zpow{background:#94a3b8}
body.color .zpow{background:#404040}
body.light .ptime,body.light .dur-row input,body.light .ep input,body.light .modal input{background:#f8fafc;border-color:#94a3b8;color:#1e293b;color-scheme:light}
body.light .rnbtn{background:#f8fafc;color:#0369a1;border-color:#93c5fd}
body.light .rnbtn:hover:not(:disabled){background:#eff6ff}
body.light .zexpand{border-color:#94a3b8}
body.light .ep{border-color:#94a3b8}
body.light .zsched-lbl{color:#0369a1;border-color:rgba(3,105,161,.3);background:rgba(3,105,161,.07)}
body.light .zsched-c{color:#6d28d9;border-color:rgba(109,40,217,.3);background:rgba(109,40,217,.07)}
body.light .zday{background:#f1f5f9;border-color:#cbd5e1;color:#94a3b8}
body.light .zday-m.on{background:#0369a1;color:#e0f2fe;border-color:#0369a1}
body.light .zday-a.on{background:#6d28d9;color:#ede9fe;border-color:#7c3aed}
body.light .mbtn-cancel{background:#e2e8f0;color:#475569}
body.light .modal-ov{background:rgba(0,0,0,.4)}
body.light .modal-title{color:#0369a1}
body.light #uptime{color:#475569}
body.light #chip-temp{color:#475569}
body.light .day{background:#f8fafc;border-color:#94a3b8;color:#475569}
body.light .day.on{background:#0369a1;color:#e0f2fe;border-color:#0369a1}
.info-row{display:flex;align-items:center;justify-content:space-between;margin-top:1.25rem;width:100%;max-width:500px;gap:.5rem;flex-wrap:nowrap}
.info-side{font-size:.9rem;font-weight:600;color:#94a3b8;text-decoration:none;flex:0 0 auto;display:flex;align-items:center;letter-spacing:.03em;white-space:nowrap;transition:color .15s}
.info-side:hover{color:#e2e8f0}
.info-center{font-size:.9rem;font-weight:600;color:#64748b;text-align:center;flex:1;letter-spacing:.03em;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.theme-tgl{display:flex;gap:.15rem;margin-left:auto}
.th-icon{background:none;border:none;font-size:1rem;cursor:pointer;padding:.15rem .2rem;border-radius:.25rem;opacity:.22;transition:opacity .2s;line-height:1}
.th-icon:hover{opacity:.5}
.log-row{display:flex;justify-content:center;flex-wrap:wrap;gap:.5rem;margin:.75rem 0 .25rem;width:100%;max-width:500px}
.log-trigger{background:none;border:1px solid #334155;border-radius:.5rem;color:#7dd3fc;font-size:1rem;font-weight:600;padding:.4rem 1.2rem;cursor:pointer;transition:background .15s,color .15s,border-color .15s;letter-spacing:.03em;white-space:nowrap}
.log-trigger:hover{background:#1e293b;color:#93dffe;border-color:#475569}
body.light .info-side{color:#475569}
body.light .info-side:hover{color:#0f172a}
body.light .info-center{color:#94a3b8}
body.light .log-trigger{border-color:#cbd5e1;color:#0369a1}
body.light .log-trigger:hover{background:#f1f5f9;color:#0284c7;border-color:#94a3b8}
.weather-row{display:flex;align-items:center;justify-content:center;gap:.5rem;margin-top:.5rem;width:100%;max-width:500px}
.weather-badge{display:flex;align-items:center;gap:.5rem;font-size:1rem;font-weight:600;color:#7dd3fc;background:none;border:1px solid #334155;border-radius:.5rem;padding:.4rem 1.2rem;letter-spacing:.03em}
.weather-rows{display:grid;grid-template-columns:1fr auto auto;gap:.1rem .4rem;align-items:center}
.weather-badge.active{border-color:rgba(125,211,252,.4);background:rgba(125,211,252,.08)}
.weather-badge.hot{border-color:rgba(251,146,60,.4);background:rgba(251,146,60,.08)}
.weather-pct{width:2.8rem;background:transparent;border:none;border-bottom:1px solid rgba(125,211,252,.4);color:inherit;font-size:1rem;font-weight:700;text-align:center;padding:.05rem .1rem;-moz-appearance:textfield}
.weather-pct::-webkit-inner-spin-button,.weather-pct::-webkit-outer-spin-button{-webkit-appearance:none}
.weather-pct:focus{outline:none;border-bottom-color:#7dd3fc}
body.light .weather-badge{color:#0369a1;border-color:#cbd5e1}
body.light .weather-badge.active{border-color:rgba(3,105,161,.3);background:rgba(3,105,161,.07)}
body.light .weather-badge.hot{border-color:rgba(234,88,12,.3);background:rgba(234,88,12,.07)}
body.light .weather-pct{border-bottom-color:rgba(3,105,161,.4)}
body.color .weather-badge{color:#38bdf8;border-color:#404040}
body.color .weather-badge.active{border-color:rgba(56,189,248,.4);background:rgba(56,189,248,.08)}
body.color .weather-badge.hot{border-color:rgba(251,146,60,.4);background:rgba(251,146,60,.08)}
.log-ov{position:fixed;inset:0;background:rgba(0,0,0,.7);display:flex;align-items:center;justify-content:center;z-index:200}
.log-modal{background:#0f172a;border-radius:1rem;width:100%;max-width:500px;max-height:90vh;display:flex;flex-direction:column}
.log-head{display:flex;align-items:center;justify-content:space-between;padding:.85rem 1rem;border-bottom:1px solid #475569;flex-shrink:0;cursor:grab}
.log-head,.tg-head,.modal-title,#wcond-drag{touch-action:none}
.log-head span{font-size:.88rem;font-weight:600;color:#e2e8f0}
.log-close{background:none;border:none;color:#94a3b8;cursor:pointer;font-size:1.1rem;line-height:1;padding:.2rem}
.log-close:hover{color:#94a3b8}
.log-body{overflow-y:auto;padding:.75rem 1rem 2rem;flex:1}
.log-empty{color:#64748b;font-size:.8rem;text-align:center;padding:2rem 0}
.log-day{margin-bottom:.35rem}
.log-day-btn{width:100%;text-align:left;background:none;border:none;color:#7dd3fc;font-size:.8rem;font-weight:700;cursor:pointer;padding:.45rem 0;letter-spacing:.04em}
.log-day-content{padding-left:.25rem}
.log-prog{margin-bottom:.5rem}
.log-prog-btn{width:100%;text-align:left;background:none;border:none;color:#94a3b8;font-size:.65rem;font-weight:700;letter-spacing:.1em;text-transform:uppercase;cursor:pointer;padding:.3rem 0}
.log-prog-content{padding-left:.35rem}
.log-entry{display:flex;align-items:center;gap:.4rem;padding:.22rem 0;border-bottom:1px solid #334155}
.log-zone{flex:1;font-size:.78rem;color:#e2e8f0}
.log-dur{font-size:.72rem;font-weight:600;color:#22c55e;min-width:38px;text-align:right}
.log-time{font-size:.68rem;color:#64748b;min-width:52px;text-align:right}
body.light .log-modal{background:#f8fafc}
body.light .log-head{border-color:#94a3b8}
body.light .log-head span{color:#1e293b}
body.light .log-day-btn{color:#0369a1}
body.light .log-prog-btn{color:#64748b}
body.light .log-entry{border-color:#cbd5e1}
body.light .log-zone{color:#1e293b}
body.light .alloff{color:#dc2626;border-color:#fca5a5;background:transparent}
body.light .alloff:hover{background:#fff0f0;border-color:#f87171;color:#b91c1c}
.rnbtn{background:#0f172a;color:#7dd3fc;border:1px solid #3b82f6;border-radius:.3rem;padding:.25rem .55rem;font-size:.85rem;font-weight:600;cursor:pointer;white-space:nowrap;transition:background .15s;flex-shrink:0}
.rnbtn:hover:not(:disabled){background:#1e3a5f}
.rnbtn:disabled{color:#334155;border-color:#1e293b;cursor:default}

.prn-btn{background:#0f172a;color:#7dd3fc;border:1px solid #3b82f6;border-radius:.3rem;padding:.18rem .4rem;font-size:.78rem;font-weight:600;cursor:pointer;white-space:nowrap;transition:background .15s;flex-shrink:0}
.prn-btn:hover:not(:disabled){background:#1e3a5f}
.prn-btn:disabled{color:#334155;border-color:#1e293b;cursor:default}
body.light .prn-btn{background:#f8fafc;color:#0369a1;border-color:#93c5fd}
body.light .prn-btn:disabled{color:#94a3b8;border-color:#cbd5e1;cursor:default}
body.color .prn-btn{background:#171717;color:#38bdf8;border-color:#3b82f6}
body.color .prn-btn:disabled{color:#525252;border-color:#333}
.xbtn{background:none;border:none;color:#64748b;cursor:pointer;font-size:2.25rem;padding:.05rem .25rem;line-height:1;flex-shrink:0;transition:color .15s}
.xbtn:hover{color:#94a3b8}
.zsched{display:flex;align-items:center;margin-bottom:.35rem;position:relative;min-height:1.3rem}
.zsched-lbl{font-size:.82rem;font-weight:700;color:#7dd3fc;letter-spacing:.04em;white-space:nowrap;border:1px solid rgba(125,211,252,.4);background:rgba(125,211,252,.1);border-radius:.3rem;padding:.1rem .35rem}
.zsched-c{position:absolute;left:calc(7 * 19px + 6 * 0.2rem + 20px);color:#a78bfa;border-color:rgba(167,139,250,.4);background:rgba(167,139,250,.1)}
.zsched-dis{opacity:.75;filter:grayscale(1)}
.zfoot{display:flex;align-items:center;gap:.5rem;margin-bottom:.35rem}
.zdays-wrap{position:relative;height:19px;flex:1;min-width:0}
.zpow{position:relative;z-index:2;width:38px;height:21px;background:#334155;border-radius:21px;border:none;cursor:pointer;transition:background .2s;flex-shrink:0;padding:0}
.zpow::after{content:'';position:absolute;top:2px;left:2px;width:17px;height:17px;background:#fff;border-radius:50%;transition:transform .2s}
.zpow.on{background:#22c55e}
.zpow.on::after{transform:translateX(17px)}
.zcard.zoff .zsched-lbl,.zcard.zoff .zday{opacity:.55;filter:grayscale(1)}
.zcard.zoff .zname{opacity:.5}
.zday-row{display:flex;gap:.2rem;align-items:center;width:max-content}
.zday-row-a{position:absolute;top:0;left:calc(7 * 19px + 6 * 0.2rem + 20px)}
.zday{background:#1e293b;border:1px solid #334155;border-radius:.2rem;color:#64748b;font-size:.65rem;font-weight:700;width:19px;height:19px;display:flex;align-items:center;justify-content:center;cursor:pointer;transition:background .15s,border-color .15s,color .15s;padding:0;line-height:1;flex-shrink:0}
.zdays-ro{pointer-events:none}
.zday-m.on{background:#075985;color:#7dd3fc;border-color:#0284c7}
.zday-a.on{background:#3b0764;color:#c4b5fd;border-color:#7c3aed}
.zexpand{display:none;flex-direction:column;gap:.55rem;border-top:1px solid #475569;padding-top:.65rem;margin-top:.5rem}
.zexpand.open{display:flex}
.ztog-row{display:flex;align-items:center;gap:.6rem}
.ztog-label{font-size:.79rem;font-weight:600;color:#e2e8f0;flex:1}
.modal-ov{position:fixed;inset:0;background:rgba(0,0,0,.65);display:flex;align-items:center;justify-content:center;z-index:100}
.modal{background:#1e293b;border-radius:.875rem;padding:1.25rem;border:1px solid #475569;width:260px;max-width:90vw}
.modal-title{font-size:.88rem;font-weight:600;color:#7dd3fc;margin-bottom:.9rem;cursor:grab}
.modal label{font-size:.62rem;color:#94a3b8;letter-spacing:.08em;text-transform:uppercase;display:block;margin-bottom:.35rem}
.modal input{width:100%;background:#0f172a;border:1px solid #475569;border-radius:.3rem;color:#e2e8f0;padding:.4rem .5rem;font-size:1.1rem;text-align:center;margin-bottom:.9rem}
.modal input:focus{outline:none;border-color:#7dd3fc}
.modal-btns{display:flex;gap:.5rem}
.mbtn{flex:1;padding:.42rem;border-radius:.3rem;font-size:.78rem;font-weight:600;cursor:pointer;border:none}
.mbtn-cancel{background:#334155;color:#94a3b8}.mbtn-cancel:hover{background:#475569}
.dur-presets{display:flex;gap:.5rem;margin-bottom:.75rem}
.dur-preset{flex:1;padding:.55rem .25rem;background:#0f172a;border:1px solid #475569;border-radius:.4rem;color:#7dd3fc;font-size:.82rem;font-weight:600;cursor:pointer;transition:background .15s,border-color .15s}
.dur-preset:hover{background:#1e3a5f;border-color:#0284c7}
.dur-preset-m{border-color:rgba(125,211,252,.5);color:#7dd3fc;background:rgba(125,211,252,.07)}
.dur-preset-m:hover{background:rgba(125,211,252,.2);border-color:#7dd3fc}
.dur-preset-a{border-color:rgba(167,139,250,.5);color:#c4b5fd;background:rgba(167,139,250,.07)}
.dur-preset-a:hover{background:rgba(167,139,250,.2);border-color:#c4b5fd}
body.light .dur-preset{background:#f8fafc;border-color:#cbd5e1;color:#0369a1}
body.light .dur-preset:hover{background:#eff6ff;border-color:#0284c7}
body.light .dur-preset-m{color:#0369a1;border-color:rgba(3,105,161,.5);background:rgba(3,105,161,.07)}
body.light .dur-preset-a{color:#7c3aed;border-color:rgba(124,58,237,.5);background:rgba(124,58,237,.07)}
@media(max-width:400px){.zdurs{grid-template-columns:1fr 1fr}}
.tg-ov{position:fixed;inset:0;background:rgba(0,0,0,.7);display:flex;align-items:center;justify-content:center;z-index:200}
.tg-modal{background:#0f172a;border-radius:1rem;width:100%;max-width:500px;padding:1rem;box-sizing:border-box}
.tg-head{display:flex;align-items:center;justify-content:space-between;margin-bottom:.75rem;cursor:grab}
.tg-title{font-size:.82rem;font-weight:700;color:#7dd3fc;letter-spacing:.06em;text-transform:uppercase}
.tg-close{background:none;border:none;color:#94a3b8;font-size:1.3rem;cursor:pointer;line-height:1}
.tg-note{font-size:.6rem;color:#94a3b8;text-align:center;margin-top:.4rem;letter-spacing:.03em}
canvas#tg-canvas{width:100%;border-radius:.5rem;display:block}
body.light .tg-modal{background:#f8fafc}
body.light .tg-title{color:#0369a1}
body.light .tg-note{color:#94a3b8}
.tg-toggle{display:flex;gap:.3rem;margin-bottom:.5rem}
.tg-btn{flex:1;padding:.25rem 0;font-size:.7rem;font-weight:600;border-radius:.375rem;border:1px solid #475569;background:none;color:#cbd5e1;cursor:pointer;letter-spacing:.04em}
.tg-btn.active{background:#0ea5e9;border-color:#0ea5e9;color:#fff}
body.light .tg-btn{border-color:#94a3b8;color:#475569}
body.light .tg-btn.active{background:#0284c7;border-color:#0284c7;color:#fff}
body.color{background:#171717;color:#e5e5e5}
body.color h1{color:#38bdf8}
body.color #clock{color:#fff}
body.color .sec{color:#34d399}
body.color .pcard,body.color .zcard,body.color .modal{background:#262626;border-color:#606060}
body.color .pcard.on{border-color:#0284c7}
body.color .zcard.active{border-color:#22c55e}
body.color .zcard.queued{border-color:#f59e0b}
body.color .pname{color:#fb923c}
body.color .zname{color:#f5f5f5}
body.color .ebtn{color:#6b6b6b}
body.color .dlabel,body.color .ep label,body.color .dur-row span,body.color .ztog-label{color:#f5f5f5;font-weight:600}
body.color .zdurs .dfield:first-child{border-color:#404040}
body.color .ebtn:hover{color:#a3a3a3}
body.color .ptime,body.color .dur-row input,body.color .ep input,body.color .modal input{background:#171717;border-color:#606060;color:#e5e5e5;color-scheme:dark}
body.color .ep,body.color .zexpand{border-color:#606060}
body.color .rnbtn{background:#171717;color:#38bdf8;border-color:#3b82f6}
body.color .rnbtn:hover:not(:disabled){background:#1e3a5f}
body.color .rnbtn:disabled{color:#525252;border-color:#333}
body.color .info-side{color:#737373}
body.color .info-side:hover{color:#a3a3a3}
body.color .info-center{color:#737373}
body.color .log-trigger{border-color:#404040;color:#38bdf8}
body.color .log-trigger:hover{background:#262626;color:#7dd3fc;border-color:#606060}
body.color .modal-title{color:#38bdf8}
body.color .mbtn-cancel{background:#484848;color:#d4d4d4}
body.color .mbtn-cancel:hover{background:#5a5a5a}
body.color .dur-preset{background:#262626;border-color:#606060;color:#38bdf8}
body.color .dur-preset:hover{background:#1e3a5f;border-color:#0284c7}
body.color .alloff{color:#f87171;border-color:#7f1d1d}
body.color .alloff:hover{background:#3f1010;border-color:#b91c1c;color:#fca5a5}
body.color #uptime,body.color #chip-temp{color:#737373}
body.color .log-modal{background:#171717}
body.color .log-head{border-color:#606060}
body.color .log-head span{color:#e5e5e5}
body.color .log-close{color:#737373}
body.color .log-close:hover{color:#a3a3a3}
body.color .log-day-btn{color:#38bdf8}
body.color .log-prog-btn{color:#a3a3a3}
body.color .log-entry{border-color:#333}
body.color .log-zone{color:#e5e5e5}
body.color .tg-modal{background:#171717}
body.color .tg-title{color:#38bdf8}
body.color .tg-note{color:#a3a3a3}
body.color .day{background:#1c1c1c;border-color:#606060;color:#737373}
body.color .day.on{background:#0369a1;color:#e0f2fe;border-color:#0369a1}
body.color .tg-btn{border-color:#606060;color:#a3a3a3}
body.color .tg-btn.active{background:#0ea5e9;border-color:#0ea5e9;color:#fff}
body.color .zsched-lbl{color:#38bdf8;border-color:rgba(56,189,248,.4);background:rgba(56,189,248,.1)}
body.color .zsched-c{color:#a78bfa;border-color:rgba(167,139,250,.4);background:rgba(167,139,250,.1)}
body.color .zday{background:#262626;border-color:#404040;color:#737373}
body.color .zday-m.on{background:#075985;color:#38bdf8;border-color:#0284c7}
body.color .zday-a.on{background:#3b0764;color:#c4b5fd;border-color:#7c3aed}
.flow-row{display:flex;align-items:center;justify-content:center;gap:.5rem;margin-top:.5rem;width:100%;max-width:500px}
.flow-alarm{display:flex;align-items:flex-start;gap:.6rem;width:100%;max-width:500px;background:rgba(127,29,29,.55);border:1px solid #b91c1c;border-radius:.6rem;padding:.65rem .9rem;margin-bottom:.35rem}
.flow-alarm-txt{flex:1;font-size:.8rem;color:#fca5a5;line-height:1.4}
.flow-alarm-x{background:none;border:none;color:#f87171;cursor:pointer;font-size:1rem;padding:.05rem .3rem;line-height:1;flex-shrink:0;margin-top:-.1rem}
body.light .flow-alarm{background:rgba(254,226,226,.9);border-color:#f87171}
body.light .flow-alarm-txt{color:#991b1b}
body.light .flow-alarm-x{color:#dc2626}
.fcal-zone-sel{width:100%;background:#0f172a;border:1px solid #475569;border-radius:.3rem;color:#e2e8f0;padding:.4rem .5rem;font-size:.95rem;margin-bottom:.9rem;color-scheme:dark}
.fcal-zone-sel:focus{outline:none;border-color:#7dd3fc}
.fcal-status{font-size:.72rem;color:#94a3b8;text-align:center;min-height:1rem;margin-bottom:.4rem}
body.light .fcal-zone-sel{background:#f8fafc;border-color:#94a3b8;color:#1e293b;color-scheme:light}
body.light .flow-row .weather-badge{color:#0369a1;border-color:#cbd5e1}
body.color .fcal-zone-sel{background:#171717;border-color:#606060;color:#e5e5e5;color-scheme:dark}
.wcond-section{margin-bottom:.85rem}
.wcond-head{font-size:.72rem;font-weight:700;letter-spacing:.06em;text-transform:uppercase;margin-bottom:.5rem}
.wcond-head.cool{color:#7dd3fc}
.wcond-head.hot{color:#fb923c}
.wcond-note{font-size:.62rem;color:#64748b;margin-bottom:.45rem}
.wcond-row{display:flex;align-items:center;gap:.4rem;margin-bottom:.4rem}
.wcond-row label{font-size:.65rem;color:#94a3b8;letter-spacing:.06em;text-transform:uppercase;flex:1;min-width:0}
.wcond-row input{width:4.2rem;background:#0f172a;border:1px solid #475569;border-radius:.3rem;color:#e2e8f0;padding:.3rem .4rem;font-size:.9rem;text-align:center;-moz-appearance:textfield}
.wcond-row input::-webkit-inner-spin-button,.wcond-row input::-webkit-outer-spin-button{-webkit-appearance:none}
.wcond-row input:focus{outline:none;border-color:#7dd3fc}
.wcond-row span{font-size:.68rem;color:#64748b;white-space:nowrap}
.wcond-sep{border:none;border-top:1px solid #334155;margin:.7rem 0}
body.light .wcond-head.cool{color:#0369a1}
body.light .wcond-row label{color:#64748b}
body.light .wcond-row input{background:#f8fafc;border-color:#94a3b8;color:#1e293b}
body.light .wcond-row span{color:#94a3b8}
body.light .wcond-note{color:#94a3b8}
body.color .wcond-row input{background:#171717;border-color:#606060;color:#e5e5e5}
</style>
</head>
<body>
<div class="topbar">
  <h1>Irrigation Control</h1>
  <div class="theme-tgl">
    <button class="th-icon" onclick="cycleTheme()" title="Cycle theme">&#127912;</button>
  </div>
</div>
<div id="clock">--:--</div>
<div class="flow-alarm" id="flow-alarm-banner" style="display:none">
  <span style="font-size:1.1rem;flex-shrink:0">&#9888;&#65039;</span>
  <span class="flow-alarm-txt" id="flow-alarm-txt"></span>
  <button class="flow-alarm-x" onclick="dismissFlowAlarm()" title="Dismiss for this session">&#10005;</button>
</div>
<div class="sec">Zones</div>
<div class="zone-grid" id="zone-grid"></div>
<div class="footer"><button class="alloff" onclick="allOff()">All Off</button></div>
<div class="sec">Programs</div>
<div class="prog-grid" id="prog-grid"></div>
<div class="log-row">
  <button class="log-trigger" onclick="openLog()">&#128203; Run Log</button>
  <button class="log-trigger" onclick="openChangeLog()">&#9998; Change Log</button>
  <button class="log-trigger" id="dl-btn" onclick="downloadLogs()">&#128229; Logs</button>
</div>
<div class="weather-row">
  <span class="weather-badge" id="weather-badge">
    <span onclick="openWeatherLog()" style="cursor:pointer;padding:10px;margin:-10px;flex-shrink:0;display:inline-flex;align-items:center;justify-content:center"><span id="weather-dot" style="width:7px;height:7px;border-radius:50%;background:#334155;display:inline-block"></span></span>
    <div class="weather-rows">
      <span style="cursor:pointer" onclick="openWeatherConds()" title="Edit conditions">&#9729; Cool day:</span>
      <input type="number" class="weather-pct" id="cool-pct-input" min="10" max="90" value="50" onchange="saveCoolPct()">
      <span>%</span>
      <span style="cursor:pointer" onclick="openWeatherConds()" title="Edit conditions">&#127774; Hot day:</span>
      <input type="number" class="weather-pct" id="hot-pct-input" min="100" max="200" value="150" onchange="saveHotPct()">
      <span>%</span>
    </div>
    <span id="weather-skip" onclick="openWeatherLog()" style="display:none;cursor:pointer;font-size:.75rem;color:#a78bfa;white-space:nowrap"></span>
    <span onclick="openWeatherConds()" title="Edit conditions" style="cursor:pointer;color:#64748b;font-size:.9rem;flex-shrink:0;padding:6px;margin:-6px;display:inline-flex;align-items:center;line-height:1">&#9881;</span>
  </span>
  <button class="log-trigger" onclick="openFlowCal()">&#128167; Flow Cal</button>
</div>
<div class="flow-row" id="flow-row" style="display:none">
  <span class="weather-badge" id="flow-badge">
    <span style="flex-shrink:0">&#128167;</span>
    <div style="display:flex;flex-direction:column;gap:.15rem;font-size:.88rem">
      <span>Today: <b id="fl-today">0.0</b> gal &nbsp; Week: <b id="fl-week">0.0</b> gal</span>
    </div>
  </span>
</div>
<div class="info-row">
  <a class="info-side" href="https://github.com/jurassic73/irrigation_control" target="_blank"><svg height="14" viewBox="0 0 16 16" width="14" style="vertical-align:middle;margin-right:.3em" fill="currentColor" aria-hidden="true"><path d="M8 0C3.58 0 0 3.58 0 8c0 3.54 2.29 6.53 5.47 7.59.4.07.55-.17.55-.38 0-.19-.01-.82-.01-1.49-2.01.37-2.53-.49-2.69-.94-.09-.23-.48-.94-.82-1.13-.28-.15-.68-.52-.01-.53.63-.01 1.08.58 1.23.82.72 1.21 1.87.87 2.33.66.07-.52.28-.87.51-1.07-1.78-.2-3.64-.89-3.64-3.95 0-.87.31-1.59.82-2.15-.08-.2-.36-1.02.08-2.12 0 0 .67-.21 2.2.82.64-.18 1.32-.27 2-.27.68 0 1.36.09 2 .27 1.53-1.04 2.2-.82 2.2-.82.44 1.1.16 1.92.08 2.12.51.56.82 1.27.82 2.15 0 3.07-1.87 3.75-3.65 3.95.29.25.54.73.54 1.48 0 1.07-.01 1.93-.01 2.2 0 .21.15.46.55.38A8.013 8.013 0 0016 8c0-4.42-3.58-8-8-8z"/></svg>GitHub</a>
  <span class="info-center" id="uptime">Uptime: --</span>
  <span class="info-side" id="chip-temp" onclick="openTempGraph()" style="cursor:pointer;justify-content:flex-end">&#127777; ESP32: --&#176;F</span>
</div>
<div class="log-ov" id="log-ov" style="display:none" onclick="if(event.target===this)closeLog()">
  <div class="log-modal">
    <div class="log-head"><span>&#128203; Run History</span><div style="display:flex;align-items:center;gap:.6rem">
      <label style="font-size:.68rem;color:#94a3b8;display:flex;align-items:center;gap:.3rem;white-space:nowrap">Keep
        <input type="number" id="hist-days" min="1" max="90" onchange="saveHistoryDays()"
               style="width:3.4rem;background:#0f172a;border:1px solid #475569;border-radius:.3rem;color:#e2e8f0;padding:.15rem .3rem;font-size:.72rem;text-align:center">days</label>
      <button class="log-close" onclick="closeLog()">&#10005;</button></div></div>
    <div class="log-body" id="log-body"><div class="log-empty">Loading…</div></div>
  </div>
</div>
<div class="log-ov" id="clog-ov" style="display:none" onclick="if(event.target===this)closeChangeLog()">
  <div class="log-modal">
    <div class="log-head"><span>&#9998; Change History</span><div style="display:flex;align-items:center;gap:.5rem"><button class="log-close" onclick="clearChangeLog()" style="font-size:.75rem;padding:.2rem .55rem;border:1px solid #475569;border-radius:.35rem">Clear</button><button class="log-close" onclick="closeChangeLog()">&#10005;</button></div></div>
    <div class="log-body" id="clog-body"><div class="log-empty">No changes recorded yet.</div></div>
  </div>
</div>
<div class="log-ov" id="wlog-ov" style="display:none" onclick="if(event.target===this)closeWeatherLog()">
  <div class="log-modal">
    <div class="log-head"><span>&#9729; Weather Log</span><div style="display:flex;align-items:center;gap:.5rem"><button id="wfetch-btn" class="log-close" onclick="manualFetch()" style="font-size:.75rem;padding:.2rem .55rem;border:1px solid #475569;border-radius:.35rem">&#8635; Fetch</button><button class="log-close" onclick="closeWeatherLog()">&#10005;</button></div></div>
    <div class="log-body" id="wlog-body"><div class="log-empty">Loading…</div></div>
  </div>
</div>
<div class="tg-ov" id="tg-ov" style="display:none" onclick="if(event.target===this)closeTempGraph()">
  <div class="tg-modal">
    <div class="tg-head">
      <span class="tg-title">&#127777; ESP32 Temp History</span>
      <button class="tg-close" onclick="closeTempGraph()">&#10005;</button>
    </div>
    <div class="tg-toggle">
      <button class="tg-btn active" id="tg-day" onclick="setTgView('day')">1 Day</button>
      <button class="tg-btn" id="tg-week" onclick="setTgView('week')">1 Week</button>
    </div>
    <canvas id="tg-canvas" height="200"></canvas>
    <div class="tg-note" id="tg-note">Chip die temp &bull; 10-min samples &bull; last 24h</div>
  </div>
</div>
<div class="modal-ov" id="fcal-ov" style="display:none" onclick="if(event.target===this)closeFlowCal()">
  <div class="modal" style="width:300px;max-width:92vw">
    <div class="modal-title" id="fcal-title">&#128167; Flow Calibration</div>
    <label>Zone to run during calibration</label>
    <select class="fcal-zone-sel" id="fcal-zone" onchange="updateBaselineInfo()"></select>
    <label>Flow Sensor GPIO Pin</label>
    <input type="number" id="fcal-pin" min="0" max="48" value="16" style="margin-bottom:.75rem">
    <div class="modal-btns" style="margin-bottom:.5rem">
      <button class="mbtn sbtn" id="fcal-start-btn" onclick="startFlowCal()">&#9654; Start Cal</button>
      <button class="mbtn mbtn-cancel" id="fcal-stop-btn" onclick="stopFlowCal()" disabled>&#9632; Stop Cal</button>
    </div>
    <div class="fcal-status" id="fcal-status">Fill a 1-gallon jug, then Start Cal to begin counting.</div>
    <label>Pulses per Gallon</label>
    <input type="number" id="fcal-ppg-inp" min="1" max="999999" placeholder="Run calibration or enter manually" style="margin-bottom:.75rem">
    <div style="border-top:1px solid #475569;margin:.2rem 0 .75rem"></div>
    <label>Low-flow alarm threshold</label>
    <div style="display:flex;align-items:center;gap:.5rem;margin-bottom:.75rem">
      <input type="number" id="fcal-thresh" min="10" max="99" value="75" style="max-width:4.5rem;margin-bottom:0">
      <span style="font-size:.75rem;color:#94a3b8">% of baseline triggers alarm</span>
    </div>
    <div id="fcal-baseline-info" style="font-size:.72rem;color:#94a3b8;margin-bottom:.5rem"></div>
    <button class="sbtn" style="width:100%;margin-bottom:.75rem;background:#1e3a5f;color:#7dd3fc;border:1px solid #3b82f6" onclick="resetFlowBaseline()">Reset Baseline for Selected Zone</button>
    <div class="modal-btns">
      <button class="mbtn sbtn" onclick="saveFlowCal()">Save</button>
      <button class="mbtn mbtn-cancel" onclick="closeFlowCal()">Cancel</button>
    </div>
  </div>
</div>
<div class="modal-ov" id="wcond-ov" style="display:none" onclick="if(event.target===this)closeWeatherConds()">
  <div class="modal" style="width:320px;max-width:92vw">
    <div class="modal-title" id="wcond-drag">&#9881; Weather Conditions</div>
    <div class="wcond-section">
      <div class="wcond-head cool">&#9729; Cool day — waters at <span id="wcond-cool-pct">50</span>%</div>
      <div class="wcond-note">Any one of these triggers a cool day (unless it's a hot day):</div>
      <div class="wcond-row"><label>Temp below</label><input type="number" id="wcond-ctf" min="30" max="90" value="65"><span>&#176;F</span></div>
      <div class="wcond-row"><label>Cloud cover above</label><input type="number" id="wcond-ccp" min="10" max="100" value="80"><span>%</span></div>
      <div class="wcond-row"><label>Precipitation above</label><input type="number" id="wcond-cpx" min="0" max="9.9" step="0.1" value="2.5"><span>mm</span></div>
      <div class="wcond-row"><label>Override above</label><input type="number" id="wcond-hof" min="50" max="120" value="85"><span>&#176;F</span></div>
      <div class="wcond-note">At/above the override temp, cloud &amp; low-temp are ignored — real rain still counts as cool (unless it's also a hot, windy day).</div>
    </div>
    <hr class="wcond-sep">
    <div class="wcond-section">
      <div class="wcond-head hot">&#127774; Hot day — waters at <span id="wcond-hot-pct">150</span>%</div>
      <div class="wcond-note">Both must be true — wins over everything, even rain:</div>
      <div class="wcond-row"><label>Temp above</label><input type="number" id="wcond-htf" min="50" max="120" value="90"><span>&#176;F</span></div>
      <div class="wcond-row"><label>Wind above</label><input type="number" id="wcond-hwk" min="0" max="80" value="24"><span>kph</span></div>
    </div>
    <hr class="wcond-sep">
    <div class="wcond-section">
      <div class="wcond-head cool">&#9940; Skip scheduled runs</div>
      <div class="wcond-note">Wins over everything above. Run Now still waters. 0 turns a check off.</div>
      <div class="wcond-row"><label>Rain forecast at least</label><input type="number" id="wcond-rsk" min="0" max="50" value="10"><span>mm</span></div>
      <div class="wcond-row"><label>Low forecast at most</label><input type="number" id="wcond-fsk" min="0" max="50" value="35"><span>&#176;F</span></div>
    </div>
    <div class="modal-btns">
      <button class="mbtn sbtn" onclick="saveWeatherConds()">Save</button>
      <button class="mbtn mbtn-cancel" onclick="closeWeatherConds()">Cancel</button>
    </div>
  </div>
</div>
<div class="modal-ov" id="rn-modal" style="display:none">
  <div class="modal">
    <div class="modal-title" id="rn-title">Run Zone</div>
    <div id="rn-sched-btns" style="display:none;gap:.5rem;margin-bottom:.6rem"></div>
    <div class="dur-presets">
      <button class="dur-preset" onclick="rnPreset(60)">1 min</button>
      <button class="dur-preset" onclick="rnPreset(300)">5 min</button>
      <button class="dur-preset" onclick="rnShowCustom()">Custom</button>
    </div>
    <div id="rn-custom" style="display:none">
      <label>Duration</label>
      <div class="dur-row" style="margin-bottom:.9rem;justify-content:center;gap:.45rem">
        <input type="number" id="rn-mins" min="0" max="480" value="0" style="max-width:3.5rem;font-size:1.1rem;padding:.4rem .5rem;text-align:center">
        <span style="font-size:.75rem;color:#64748b">min</span>
        <input type="number" id="rn-secs" min="0" max="59" value="10" style="max-width:3.5rem;font-size:1.1rem;padding:.4rem .5rem;text-align:center">
        <span style="font-size:.75rem;color:#64748b">sec</span>
      </div>
      <div class="modal-btns" style="margin-bottom:.5rem">
        <button class="mbtn sbtn" onclick="rnConfirm()">Run</button>
      </div>
    </div>
    <button class="mbtn mbtn-cancel" onclick="rnCancel()" style="width:100%">Cancel</button>
  </div>
</div>
<script>
let programs=[],zones=[],activeZone=-1,activeEnd=0,queued=[],tzSec=0,editing=new Set(),expanded=new Set();
let flowConfig={pin:16,ppg:0,alarm:0,threshPct:75,zfBase:[],zfCnt:[]};
let weatherConds={hotTempF:90,hotWindKph:24,hotOverrideF:85,coolTempF:65,coolCloudPct:80,coolPrecipX10:25,rainSkipMm:10,freezeSkipF:35};
let fcalRunning=false;
const DAYS=['S','M','T','W','T','F','S'];

function fmtUptime(s){
  const d=Math.floor(s/86400),h=Math.floor((s%86400)/3600),m=Math.floor((s%3600)/60);
  if(d>0) return d+'d '+h+'h';
  if(h>0) return h+'h '+m+'m';
  return m+'m';
}
let _lastCfgHash='';
async function fetchConfig(){
  try{
    let d;
    if(window.__IC){d=window.__IC;delete window.__IC;}
    else d=await(await fetch('/config')).json();
    tzSec=d.tzSec; programs=d.programs; zones=d.zones;
    activeZone=d.activeZone; activeEnd=d.activeEnd||0; queued=d.queued||[];
    initClock(d.epoch);
    if(d.uptime!=null) document.getElementById('uptime').textContent='Uptime: '+fmtUptime(d.uptime);
    if(d.chipF!=null) document.getElementById('chip-temp').textContent='🌡 ESP32: '+d.chipF.toFixed(1)+'°F';
    renderWeather(d.weatherScale??100, d.coolDayPct??50, d.hotDayPct??150, d.lastWeatherFetch??0,
      {hotTempF:d.hotTempF??90,hotWindKph:d.hotWindKph??24,hotOverrideF:d.hotOverrideF??85,coolTempF:d.coolTempF??65,coolCloudPct:d.coolCloudPct??80,coolPrecipX10:d.coolPrecipX10??25,
       rainSkipMm:d.rainSkipMm??10,freezeSkipF:d.freezeSkipF??35}, d.weatherSkip||'none');
    flowConfig={pin:d.flowPin??16, ppg:d.flowPPG??0, alarm:d.flowAlarm??0,
                dismissed:d.flowAlarmDismissed??0,
                threshPct:d.flowThreshPct??75, zfBase:d.zfBase||[], zfCnt:d.zfCnt||[]};
    updateFlowRow(d.flowGalToday??0, d.flowGalWeek??0);
    updateAlarmBanner();
    const h=JSON.stringify({z:zones,p:programs,a:activeZone,q:queued});
    if(h!==_lastCfgHash){_lastCfgHash=h;render();}
  }catch(e){console.error('fetchConfig:',e);}
}

function renderWeather(scale, coolPct, hotPct, lastFetch, conds, skip){
  const badge=document.getElementById('weather-badge');
  const sk=document.getElementById('weather-skip');
  if(sk){
    const txt=skip==='rain'?'&#9748; Rain skip':skip==='freeze'?'&#10052; Frost skip':'';
    sk.innerHTML=txt; sk.style.display=txt?'':'none';
    sk.title=txt?"Today's scheduled runs are skipped ("+(skip==='rain'?'rain':'frost')+' in the forecast). Tap for the weather log.':'';
  }
  const dot=document.getElementById('weather-dot');
  const ci=document.getElementById('cool-pct-input');
  const hi=document.getElementById('hot-pct-input');
  if(ci){ci.value=coolPct;ci.dataset.saved=coolPct;}
  if(hi){hi.value=hotPct;hi.dataset.saved=hotPct;}
  if(badge){badge.classList.toggle('active',scale<100);badge.classList.toggle('hot',scale>100);}
  if(dot){
    const age=lastFetch?Math.floor(Date.now()/1000)-lastFetch:Infinity;
    dot.style.background=age<86400?'#22c55e':lastFetch?'#f87171':'#334155';
  }
  if(conds){
    weatherConds=conds;
    const cp=document.getElementById('wcond-cool-pct');
    const hp=document.getElementById('wcond-hot-pct');
    if(cp)cp.textContent=coolPct;
    if(hp)hp.textContent=hotPct;
  }
}

async function saveCoolPct(){
  const inp=document.getElementById('cool-pct-input');
  const v=parseInt(inp.value,10);
  if(isNaN(v)||v<10||v>90) return;
  const old=parseInt(inp.dataset.saved||v,10);
  if(v!==old) pushCL({type:'coolPct',old,val:v});
  inp.dataset.saved=v;
  await post('/setcoolpct?pct='+v);
}
async function saveHotPct(){
  const inp=document.getElementById('hot-pct-input');
  const v=parseInt(inp.value,10);
  if(isNaN(v)||v<100||v>200) return;
  const old=parseInt(inp.dataset.saved||v,10);
  if(v!==old) pushCL({type:'hotPct',old,val:v});
  inp.dataset.saved=v;
  await post('/sethotpct?pct='+v);
}

function openWeatherConds(){
  const cp=document.getElementById('wcond-cool-pct');
  const hp=document.getElementById('wcond-hot-pct');
  if(cp)cp.textContent=document.getElementById('cool-pct-input')?.value??50;
  if(hp)hp.textContent=document.getElementById('hot-pct-input')?.value??150;
  document.getElementById('wcond-ctf').value=weatherConds.coolTempF;
  document.getElementById('wcond-ccp').value=weatherConds.coolCloudPct;
  document.getElementById('wcond-cpx').value=(weatherConds.coolPrecipX10/10).toFixed(1);
  document.getElementById('wcond-hof').value=weatherConds.hotOverrideF;
  document.getElementById('wcond-htf').value=weatherConds.hotTempF;
  document.getElementById('wcond-hwk').value=weatherConds.hotWindKph;
  document.getElementById('wcond-rsk').value=weatherConds.rainSkipMm;
  document.getElementById('wcond-fsk').value=weatherConds.freezeSkipF;
  document.getElementById('wcond-ov').style.display='flex';
}
function closeWeatherConds(){document.getElementById('wcond-ov').style.display='none';}
async function saveWeatherConds(){
  const ctf=parseInt(document.getElementById('wcond-ctf').value);
  const ccp=parseInt(document.getElementById('wcond-ccp').value);
  const cpxF=parseFloat(document.getElementById('wcond-cpx').value);
  const hof=parseInt(document.getElementById('wcond-hof').value);
  const htf=parseInt(document.getElementById('wcond-htf').value);
  const hwk=parseInt(document.getElementById('wcond-hwk').value);
  const rsk=parseInt(document.getElementById('wcond-rsk').value);
  const fsk=parseInt(document.getElementById('wcond-fsk').value);
  if([ctf,ccp,hof,htf,hwk,rsk,fsk].some(isNaN)||isNaN(cpxF))return;
  if(ctf<30||ctf>90||ccp<10||ccp>100||cpxF<0||cpxF>9.9||hof<50||hof>120||htf<50||htf>120||hwk<0||hwk>80||rsk<0||rsk>50||fsk<0||fsk>50)return;
  const cpx=Math.round(cpxF*10);
  const old={...weatherConds};
  const changed=ctf!==old.coolTempF||ccp!==old.coolCloudPct||cpx!==old.coolPrecipX10||hof!==old.hotOverrideF||htf!==old.hotTempF||hwk!==old.hotWindKph||rsk!==old.rainSkipMm||fsk!==old.freezeSkipF;
  const val={coolTempF:ctf,coolCloudPct:ccp,coolPrecipX10:cpx,hotOverrideF:hof,hotTempF:htf,hotWindKph:hwk,rainSkipMm:rsk,freezeSkipF:fsk};
  if(changed) pushCL({type:'weatherCond',old,val});
  weatherConds=val;
  await post('/setweatherconds?htf='+htf+'&hwk='+hwk+'&hof='+hof+'&ctf='+ctf+'&ccp='+ccp+'&cpx='+cpx+'&rsk='+rsk+'&fsk='+fsk);
  closeWeatherConds();
}

let clockBase=0,clockSync=0;
function initClock(e){clockBase=e;clockSync=Date.now();}
function nowEpoch(){return clockBase?clockBase+Math.floor((Date.now()-clockSync)/1000):0;}
function tickClock(){
  if(!clockBase)return;
  document.getElementById('clock').textContent='Local: '+fmtTime(nowEpoch());
  tickRemaining();
}
// Counts down between the 15s config polls using the already-synced clock offset.
function tickRemaining(){
  const el=document.getElementById('z-remain');
  if(!el)return;
  if(!activeEnd||!clockBase){el.textContent='';return;}
  const r=Math.max(0,activeEnd-nowEpoch());
  el.textContent=' '+Math.floor(r/60)+':'+pad(r%60);
}
setInterval(tickClock,1000);

// Mutating endpoints are POST-only, so a cross-site <img>/prefetch/crawler GET
// cannot actuate a valve or rewrite config. Query params still ride in the URL.
// The X-Irrigation header is required by the server: another site's page cannot
// add it without a CORS preflight, which the server never approves.
function post(u){return fetch(u,{method:'POST',headers:{'X-Irrigation':'1'}});}
function esc(s){return String(s).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;');}
const CL_PROG=['Morning','Afternoon'];
const CL_DOW=['Sun','Mon','Tue','Wed','Thu','Fri','Sat'];
function clFmtTime(hm){
  const v=String(hm??'');const[h,m]=v.split(':').map(Number);
  if(isNaN(h)||isNaN(m))return v;
  const ap=h>=12?'PM':'AM';return (h%12||12)+':'+(m<10?'0':'')+m+' '+ap;
}
// Single source of truth for how a change-log entry reads. Values come from /pushcl
// so every field is treated as untrusted text; callers escape before insertion.
function clDescribe(e){
  const t=e.type||'duration';
  const pr=e.pr!=null?(CL_PROG[e.pr]||('Prog '+e.pr)):'';
  const dow=CL_DOW[e.day]??e.day;
  const G='#22c55e',R='#f87171';
  switch(t){
    case 'duration':    return {what:e.name||'',mid:pr,detail:fmtDur(e.old)+' → '+fmtDur(e.val),color:e.val<e.old?R:G};
    case 'zoneDay':     return {what:e.name||'',mid:pr+' · '+dow,detail:e.val?'on':'off',color:e.val?G:R};
    case 'progDay':     return {what:e.prog||'',mid:String(dow),detail:e.val?'on':'off',color:e.val?G:R};
    case 'progEn':      return {what:e.prog||'',mid:'',detail:e.val?'enabled':'disabled',color:e.val?G:R};
    case 'zoneEn':      return {what:e.name||'',mid:'zone',detail:e.val?'switched on':'switched off',color:e.val?G:R};
    case 'progTime':    return {what:e.prog||'',mid:'',detail:clFmtTime(e.old)+' → '+clFmtTime(e.val),color:G};
    case 'zoneName':    return {what:e.old+' → '+e.val,mid:'renamed',detail:'',color:G};
    case 'zonePin':     return {what:e.name||'',mid:'GPIO',detail:'pin '+e.old+' → '+e.val,color:G};
    case 'coolPct':     return {what:'Cool day %',mid:'',detail:e.old+'% → '+e.val+'%',color:G};
    case 'hotPct':      return {what:'Hot day %',mid:'',detail:e.old+'% → '+e.val+'%',color:'#fb923c'};
    case 'weatherCond': return {what:'Weather conditions',mid:'',detail:'updated',color:'#7dd3fc'};
    default:            return {what:e.name||e.prog||t,mid:'',detail:'',color:'#94a3b8'};
  }
}
function escA(s){return String(s).replace(/&/g,'&amp;').replace(/"/g,'&quot;');}
function pad(n){return String(n).padStart(2,'0');}
function fmtGal(x100){const g=(x100||0)/100;return g<1?g.toFixed(2):g.toFixed(1);}
function fmtSchedDur(sec){const m=Math.floor(sec/60),s=sec%60;return m&&s?m+'m'+s+'s':m?m+'m':s+'sec';}
function zst(id){return id===activeZone?'active':queued.includes(id)?'queued':'off';}

function render(){renderPrograms();renderZones();}

function renderPrograms(){
  const el=document.getElementById('prog-grid');
  el.innerHTML='';
  const busy=activeZone>=0||queued.length>0;
  programs.forEach((p,i)=>{
    const dh=DAYS.map((l,d)=>'<button class="day'+(((p.days>>d)&1)?' on':'')+'" onclick="togglePDay('+i+','+d+')">'+l+'</button>').join('');
    const c=document.createElement('div');
    c.className='pcard'+(p.enabled?' on':'');
    c.innerHTML='<div class="phead"><span class="pname">'+esc(p.name)+'</span>'+
      '<div style="display:flex;align-items:center;gap:.4rem">'+
      '<button class="prn-btn" '+(busy?'disabled':'')+' onclick="runProgram('+i+')">&#9654; Run Now</button>'+
      '<button class="ptog'+(p.enabled?' on':'')+'" onclick="toggleProg('+i+')"></button></div></div>'+
      '<input class="ptime" type="time" id="pt'+i+'" value="'+pad(p.h)+':'+pad(p.m)+'" onchange="saveProg('+i+')">'+
      '<div class="days'+(p.enabled?'':' dis')+'">'+dh+'</div>';
    el.appendChild(c);
  });
}

function renderZones(){
  const el=document.getElementById('zone-grid');
  el.innerHTML='';
  zones.forEach((z,i)=>{
    const st=zst(i),isOn=st!=='off';
    const bl=st==='active'?'Watering':'Queued';
    const busy=activeZone>=0||queued.length>0;
    const isExp=expanded.has(i),epOpen=editing.has(i);
    const durs=programs.map((p,pr)=>
      '<div class="dfield"><div class="dlabel">'+esc(p.name)+'</div>'+
      '<div class="dur-row">'+
      '<input type="number" id="durM'+i+'_'+pr+'" value="'+Math.floor(z.durations[pr]/60)+'" min="0" max="480" onchange="saveDur('+i+','+pr+')"><span>min</span>'+
      '<input type="number" id="durS'+i+'_'+pr+'" value="'+(z.durations[pr]%60)+'" min="0" max="59" onchange="saveDur('+i+','+pr+')"><span>sec</span>'+
      '</div></div>'
    ).join('');
    const c=document.createElement('div');
    c.className='zcard '+st+(z.enabled===false?' zoff':'');
    const d0=z.durations[0]||0,d1=programs.length>1?z.durations[1]||0:0;
    const zd=z.zdays||[];
    const schedRow=(!isExp&&(d0>0||d1>0))?
      '<div class="zsched">'+
      (d0>0?'<span class="zsched-lbl'+(programs[0].enabled?'':' zsched-dis')+'">'+esc(programs[0].name)+' '+fmtSchedDur(d0)+'</span>':'')+
      (d1>0?'<span class="zsched-lbl zsched-c'+(programs[1].enabled?'':' zsched-dis')+'">'+esc(programs[1].name)+' '+fmtSchedDur(d1)+'</span>':'')+
      '</div>':'';
    let zdayHtml='';
    programs.forEach((p,pr)=>{
      const dur=z.durations[pr]||0;
      if(!dur)return;
      const mask=zd[pr]!==undefined?zd[pr]:0x7F;
      const cls=pr===0?'zday-m':'zday-a';
      const rowCls=pr===0?'zday-row':'zday-row zday-row-a';
      zdayHtml+='<div class="'+rowCls+'">'+
        DAYS.map((l,d)=>'<button class="zday '+cls+((mask>>d)&1?' on':'')+'"'+(isExp?' onclick="toggleZDay('+i+','+pr+','+d+')"':'')+'>'+l+'</button>').join('')+
        '</div>';
    });
    zdayHtml='<div class="zdays-wrap'+(isExp?'':' zdays-ro')+'">'+zdayHtml+'</div>';
    const zEn=z.enabled!==false;
    const zfoot='<div class="zfoot">'+zdayHtml+
      '<button class="zpow'+(zEn?' on':'')+'" onclick="toggleZoneEn('+i+')" title="'+
      (zEn?'Zone on - scheduled runs enabled':'Zone off - schedules skipped, durations kept')+
      '"></button></div>';
    c.innerHTML=
      '<div class="ztop">'+
        '<span class="zname">'+esc(z.name)+'</span>'+
        (st!=='off'?'<span class="zbadge '+st+'">'+bl+(st==='active'?'<span id="z-remain"></span>':'')+'</span>':'')+
        '<button class="rnbtn" '+(busy?'disabled':'')+' onclick="runNow('+i+')">&#9654; Run Now</button>'+
        '<button class="xbtn" onclick="toggleExpand('+i+')">'+(isExp?'▴':'▾')+'</button>'+
      '</div>'+
      schedRow+
      zfoot+
      '<div class="zexpand'+(isExp?' open':'')+'" id="zx'+i+'">'+
        '<div class="ztog-row">'+
          '<button class="ztog'+(isOn?' on':'')+'" onclick="toggleZone('+i+')"></button>'+
          '<span class="ztog-label">'+(isOn?'Turn off':'Turn on')+'</span>'+
          '<button class="ebtn" onclick="toggleEdit('+i+')" title="Configure">&#9881;</button>'+
        '</div>'+
        '<div class="zdurs">'+durs+'</div>'+
        '<div class="ep'+(epOpen?' open':'')+'" id="ep'+i+'">'+
          '<div><label>Name</label><input type="text" id="zn'+i+'" value="'+(epOpen?(document.getElementById('zn'+i)?.value??escA(z.name)):escA(z.name))+'" maxlength="24"></div>'+
          '<div><label>GPIO Pin</label><input type="number" id="zp'+i+'" value="'+(epOpen?(document.getElementById('zp'+i)?.value??z.pin):z.pin)+'" min="0" max="48"></div>'+
          '<button class="sbtn" onclick="saveZone('+i+')">Save</button>'+
          (flowConfig.ppg>0 ? fmtZoneFlowStatus(i) : '')+
        '</div>'+
      '</div>';
    el.appendChild(c);
  });
  tickRemaining();
}

async function togglePDay(pi,di){
  const oldBit=(programs[pi].days>>di)&1;
  programs[pi].days^=(1<<di);
  pushCL({type:'progDay',pi,prog:programs[pi].name,day:di,val:oldBit^1});
  renderPrograms();
  await post('/setprogram?id='+pi+'&en='+(programs[pi].enabled?1:0)+'&h='+programs[pi].h+'&m='+programs[pi].m+'&days='+programs[pi].days);
}

async function toggleProg(i){
  programs[i].enabled=!programs[i].enabled;
  pushCL({type:'progEn',pi:i,prog:programs[i].name,val:programs[i].enabled});
  await post('/setprogram?id='+i+'&en='+(programs[i].enabled?1:0)+'&h='+programs[i].h+'&m='+programs[i].m+'&days='+programs[i].days);
  render();
}

async function saveProg(i){
  const t=document.getElementById('pt'+i).value;
  const[h,m]=t?t.split(':').map(Number):[programs[i].h,programs[i].m];
  if(h!==programs[i].h||m!==programs[i].m)
    pushCL({type:'progTime',pi:i,prog:programs[i].name,old:pad(programs[i].h)+':'+pad(programs[i].m),val:pad(h)+':'+pad(m)});
  await post('/setprogram?id='+i+'&en='+(programs[i].enabled?1:0)+'&h='+h+'&m='+m+'&days='+programs[i].days);
  programs[i].h=h;programs[i].m=m;
  render();
}

async function toggleZone(i){
  const st=zst(i);
  if(st==='off'){
    await post('/relay?id='+i+'&state=1');
    queued=[...queued,i];
  } else {
    await post('/relay?id='+i+'&state=0');
    queued=queued.filter(z=>z!==i);
    if(activeZone===i)activeZone=-1;
  }
  render();
  schedFetch();
}

async function pushCL(e){
  e.ts=Math.floor(Date.now()/1000);
  await post('/pushcl?e='+encodeURIComponent(JSON.stringify(e)));
}
async function saveDur(zi,pr){
  const m=parseInt(document.getElementById('durM'+zi+'_'+pr).value)||0;
  const s=parseInt(document.getElementById('durS'+zi+'_'+pr).value)||0;
  const val=m*60+s;
  const old=zones[zi].durations[pr];
  if(val!==old) pushCL({type:'duration',zi,name:zones[zi].name,pr,old,val});
  zones[zi].durations[pr]=val;
  renderZones();
  await post('/setzone?id='+zi+'&d'+pr+'='+val);
}

function toggleSet(s,i){s.has(i)?s.delete(i):s.add(i);renderZones();}
function toggleExpand(i){toggleSet(expanded,i);}
async function toggleZDay(zi,pr,day){
  const z=zones[zi];
  if(!z.zdays)z.zdays=[0x7F,0x7F];
  const oldMask=z.zdays[pr]!==undefined?z.zdays[pr]:0x7F;
  z.zdays[pr]=oldMask^(1<<day);
  pushCL({type:'zoneDay',zi,name:z.name,pr,day,val:(z.zdays[pr]>>day)&1});
  renderZones();
  await post('/setzone?id='+zi+'&zd'+pr+'='+z.zdays[pr]);
}
function toggleEdit(i){toggleSet(editing,i);}

// Parks a zone for the season: schedules skip it, but its durations and day masks
// stay put. A single-zone Run Now still works as an explicit manual override.
async function toggleZoneEn(i){
  const z=zones[i];
  const next=!(z.enabled!==false);
  z.enabled=next;
  pushCL({type:'zoneEn',zi:i,name:z.name,val:next});
  renderZones();
  await post('/setzone?id='+i+'&en='+(next?1:0));
}

async function saveZone(i){
  const name=(document.getElementById('zn'+i).value.trim())||zones[i].name;
  const pin=parseInt(document.getElementById('zp'+i).value);
  if(isNaN(pin)||pin<0||pin>48)return;
  if(name!==zones[i].name) pushCL({type:'zoneName',zi:i,old:zones[i].name,val:name});
  if(pin!==zones[i].pin) pushCL({type:'zonePin',zi:i,name:zones[i].name,old:zones[i].pin,val:pin});
  await post('/setzone?id='+i+'&name='+encodeURIComponent(name)+'&pin='+pin);
  zones[i].name=name;zones[i].pin=pin;
  editing.delete(i);renderZones();
}

let rnZone=-1, fetchTimer=null;
function schedFetch(){clearTimeout(fetchTimer);fetchTimer=setTimeout(fetchConfig,600);}
function runNow(i){
  rnZone=i;
  document.getElementById('rn-title').textContent='Run '+zones[i].name;
  document.getElementById('rn-custom').style.display='none';
  const sb=document.getElementById('rn-sched-btns');
  const d0=zones[i].durations[0]||0;
  const d1=programs.length>1?zones[i].durations[1]||0:0;
  let sh='';
  if(d0>0) sh+='<button class="dur-preset dur-preset-m" onclick="rnRun('+d0+')">&#9654; '+fmtSchedDur(d0)+'</button>';
  if(d1>0) sh+='<button class="dur-preset dur-preset-a" onclick="rnRun('+d1+')">&#9654; '+fmtSchedDur(d1)+'</button>';
  sb.innerHTML=sh;
  sb.style.display=sh?'flex':'none';
  document.getElementById('rn-modal').style.display='flex';
}
function rnShowCustom(){
  document.getElementById('rn-custom').style.display='block';
  document.getElementById('rn-mins').value=0;
  document.getElementById('rn-secs').value=10;
  const el=document.getElementById('rn-secs');
  setTimeout(()=>{el.focus();el.select();},50);
}
async function rnRun(secs){
  document.getElementById('rn-modal').style.display='none';
  await post('/relay?id='+rnZone+'&state=1&secs='+secs);
  queued=[...queued,rnZone];
  rnZone=-1;
  render();
  schedFetch();
}
async function rnPreset(secs){rnRun(secs);}
function rnCancel(){document.getElementById('rn-modal').style.display='none';rnZone=-1;}
async function rnConfirm(){
  const m=parseInt(document.getElementById('rn-mins').value)||0;
  const s=parseInt(document.getElementById('rn-secs').value)||0;
  rnRun(Math.max(1,m*60+s));
}
async function runZoneDur(i,secs){
  await post('/relay?id='+i+'&state=1&secs='+secs);
  if(!queued.includes(i))queued=[...queued,i];
  render();
  schedFetch();
}
async function runProgram(i){
  await post('/runprogram?id='+i);
  zones.forEach((z,zi)=>{if((z.durations[i]||0)>0&&!queued.includes(zi))queued=[...queued,zi];});
  render();
  schedFetch();
}

async function allOff(){
  await post('/alloff');
  activeZone=-1;queued=[];render();
}

function fmtTime(epoch){
  const d=new Date((epoch+tzSec)*1000);
  let h=d.getUTCHours(),m=d.getUTCMinutes();
  const ap=h>=12?'PM':'AM';h=h%12||12;
  return h+':'+String(m).padStart(2,'0')+' '+ap;
}
function fmtDur(secs){
  const m=Math.floor(secs/60),s=secs%60;
  return m>0?m+'m'+(s?` ${s}s`:''):`${s}s`;
}
function fmtDayLabel(epoch){
  const d=new Date((epoch+tzSec)*1000);
  const DN=['Sunday','Monday','Tuesday','Wednesday','Thursday','Friday','Saturday'];
  const MN=['Jan','Feb','Mar','Apr','May','Jun','Jul','Aug','Sep','Oct','Nov','Dec'];
  return DN[d.getUTCDay()]+', '+MN[d.getUTCMonth()]+' '+d.getUTCDate();
}
function dayKey(epoch){
  const d=new Date((epoch+tzSec)*1000);
  return d.getUTCFullYear()*10000+(d.getUTCMonth()+1)*100+d.getUTCDate();
}
function toggleLogSection(btn){
  const body=btn.nextElementSibling;
  const open=body.style.display!=='none';
  body.style.display=open?'none':'block';
  btn.textContent=btn.textContent.replace(open?'▾':'▸',open?'▸':'▾');
}
async function saveHistoryDays(){
  const inp=document.getElementById('hist-days');
  const v=parseInt(inp.value,10);
  if(isNaN(v)||v<1||v>90){inp.value=inp.dataset.saved||7;return;}
  inp.dataset.saved=v;
  await post('/sethistory?days='+v);
  await openLog();          // entries outside the new window are purged server-side
}
async function openLog(){
  document.getElementById('log-ov').style.display='flex';
  const data=await(await fetch('/history')).json();
  const el=document.getElementById('log-body');
  const hd=document.getElementById('hist-days');
  if(hd&&data.retainDays!=null){hd.value=data.retainDays;hd.dataset.saved=data.retainDays;}
  if(!data.count){el.innerHTML='<div class="log-empty">No history yet.</div>';return;}
  const days={};
  data.history.forEach(e=>{
    const dk=dayKey(e.start);
    if(!days[dk])days[dk]={label:fmtDayLabel(e.start),entries:[]};
    days[dk].entries.push(e);
  });
  const sortedDays=Object.keys(days).sort((a,b)=>b-a);
  let html='';
  sortedDays.forEach((dk,di)=>{
    const day=days[dk];
    const dayOpen=di===0;
    html+='<div class="log-day">'+
      '<button class="log-day-btn" onclick="toggleLogSection(this)">'+(dayOpen?'▾':'▸')+' '+day.label+'</button>'+
      '<div class="log-day-content" style="display:'+(dayOpen?'block':'none')+';">';
    day.entries.forEach(e=>{
      const trig=e.trigger;
      const badge=trig==='Manual'
        ?'<span style="font-size:.65rem;background:#1e40af;color:#93c5fd;border-radius:.25rem;padding:.05rem .3rem;margin-left:.3rem">Manual</span>'
        :'<span style="font-size:.65rem;background:#1e293b;color:#94a3b8;border-radius:.25rem;padding:.05rem .3rem;margin-left:.3rem">'+esc(trig)+'</span>';
      const galSpan=(e.gallonsX100>0)?'<span style="font-size:.68rem;color:#38bdf8;min-width:38px;text-align:right">'+fmtGal(e.gallonsX100)+'g</span>':'';
      const lowPill=e.lowFlow?'<span style="font-size:.6rem;background:#7f1d1d;color:#fca5a5;border-radius:.25rem;padding:.05rem .3rem;margin-left:.3rem" title="Low flow detected on this run">&#9888; Low flow</span>':'';
      html+='<div class="log-entry">'+
        '<span class="log-zone">'+esc(e.name)+badge+lowPill+'</span>'+
        galSpan+
        '<span class="log-dur">'+fmtDur(e.durationSecs)+'</span>'+
        '<span class="log-time">'+fmtTime(e.start)+'</span>'+
      '</div>';
    });
    html+='</div></div>';
  });
  el.innerHTML=html;
}
function closeLog(){document.getElementById('log-ov').style.display='none';}

async function openChangeLog(){
  document.getElementById('clog-ov').style.display='flex';
  await renderChangeLog();
}
function closeChangeLog(){document.getElementById('clog-ov').style.display='none';}
async function clearChangeLog(){
  if(!confirm('Clear all change history?'))return;
  await post('/clearcl?confirm=1');
  renderChangeLog();
}
async function renderChangeLog(){
  const el=document.getElementById('clog-body');
  el.innerHTML='<div class="log-empty">Loading…</div>';
  const cl=await fetch('/changelog').then(r=>r.json()).catch(()=>[]);
  if(!cl.length){el.innerHTML='<div class="log-empty">No changes recorded yet.</div>';return;}
  const days={};
  cl.forEach(e=>{
    const d=new Date(e.ts*1000);
    const dk=d.getFullYear()*10000+(d.getMonth()+1)*100+d.getDate();
    const dl=d.toLocaleDateString('en-US',{weekday:'long',month:'short',day:'numeric'});
    if(!days[dk])days[dk]={label:dl,entries:[]};
    days[dk].entries.push(e);
  });
  const sortedDays=Object.keys(days).sort((a,b)=>b-a);
  function clRow(left,mid,right,ts){
    // left is pre-escaped by the callers; mid/right carry /pushcl-supplied values.
    return '<div class="log-entry">'+left+(mid?'<span style="font-size:.68rem;color:#94a3b8;white-space:nowrap">'+esc(mid)+'</span>':'')+
      '<span class="log-dur" style="color:'+right[0]+'">'+esc(right[1])+'</span>'+
      '<span class="log-time">'+esc(ts)+'</span></div>';
  }
  let html='';
  sortedDays.forEach((dk,di)=>{
    const day=days[dk];
    const entries=[...day.entries].reverse();
    const open=di===0;
    html+='<div class="log-day">'+
      '<button class="log-day-btn" onclick="toggleLogSection(this)">'+(open?'▾':'▸')+' '+day.label+'</button>'+
      '<div class="log-day-content" style="display:'+(open?'block':'none')+';">';
    entries.forEach(e=>{
      const ts=new Date(e.ts*1000).toLocaleTimeString('en-US',{hour:'numeric',minute:'2-digit'});
      const d=clDescribe(e);
      html+=clRow('<span class="log-zone">'+esc(d.what)+'</span>',d.mid,[d.color,d.detail],ts);
    });
    html+='</div></div>';
  });
  el.innerHTML=html;
}

async function downloadLogs(){
  const btn=document.getElementById('dl-btn');
  btn.disabled=true;
  try{
    const [hist,wlog,tlog,clog]=await Promise.all([
      fetch('/history').then(r=>r.json()),
      fetch('/weatherlog').then(r=>r.json()),
      fetch('/temphistory').then(r=>r.json()),
      fetch('/changelog').then(r=>r.json())
    ]);
    function csvDate(ep,loc){
      const d=loc?new Date(ep*1000):new Date((ep+tzSec)*1000);
      const y=loc?d.getFullYear():d.getUTCFullYear();
      const mo=String(loc?d.getMonth()+1:d.getUTCMonth()+1).padStart(2,'0');
      const dy=String(loc?d.getDate():d.getUTCDate()).padStart(2,'0');
      return y+'-'+mo+'-'+dy;
    }
    function csvTime(ep,loc){
      const d=loc?new Date(ep*1000):new Date((ep+tzSec)*1000);
      let h=loc?d.getHours():d.getUTCHours();
      const m=String(loc?d.getMinutes():d.getUTCMinutes()).padStart(2,'0');
      const ap=h>=12?'PM':'AM';h=h%12||12;
      return h+':'+m+' '+ap;
    }
    function q(s){return'"'+String(s).replace(/\r?\n/g,' ').replace(/"/g,'""')+'"';}
    let csv='';
    csv+='=== WEATHER LOG ===\r\nDate,Time,Type,Max Temp (F),Min Temp (F),Precip (mm),Cloud %,Wind (kph),Scale %,Skip,Status\r\n';
    wlog.forEach(e=>{
      const typ=e.manual?'Manual':'Auto';
      if(e.ok)csv+=csvDate(e.t,false)+','+csvTime(e.t,false)+','+typ+','+e.maxF.toFixed(1)+','+(e.minF!=null?e.minF.toFixed(1):'')+','+e.precip.toFixed(1)+','+e.cloud+','+(e.wind!=null?e.wind.toFixed(1):'')+','+e.scale+','+(e.skip&&e.skip!=='none'?e.skip:'')+',OK\r\n';
      else{const r=e.err===-1?'connect failed':e.err===-2?'JSON error':'HTTP '+e.err;
        csv+=csvDate(e.t,false)+','+csvTime(e.t,false)+','+typ+',,,,,,,,'+q('Failed: '+r)+'\r\n';}
    });
    csv+='\r\n=== RUN HISTORY ===\r\nDate,Time,Zone,Duration,Water (gal),Trigger\r\n';
    if(hist.count)[...hist.history].reverse().forEach(e=>{
      const gal=e.gallonsX100>0?(e.gallonsX100/100).toFixed(2):'';
      csv+=csvDate(e.start,false)+','+csvTime(e.start,false)+','+q(e.name)+','+fmtDur(e.durationSecs)+','+gal+','+q(e.trigger)+'\r\n';
    });
    csv+='\r\n=== CHANGE LOG ===\r\nDate,Time,Type,What,Detail\r\n';
    [...clog].reverse().forEach(e=>{
      const d=clDescribe(e);
      const what=d.what+(d.mid?' · '+d.mid:'');
      csv+=csvDate(e.ts,true)+','+csvTime(e.ts,true)+','+(e.type||'duration')+','+q(what)+','+q(d.detail)+'\r\n';
    });
    csv+='\r\n=== TEMPERATURE HISTORY ===\r\nDate,Time,Temp (F)\r\n';
    tlog.forEach(e=>{csv+=csvDate(e.t,false)+','+csvTime(e.t,false)+','+e.f+'\r\n';});
    const now=new Date();
    const fname='irrigation_logs_'+now.getFullYear()+String(now.getMonth()+1).padStart(2,'0')+String(now.getDate()).padStart(2,'0')+'.csv';
    const url=URL.createObjectURL(new Blob([csv],{type:'text/csv'}));
    const a=document.createElement('a');a.href=url;a.download=fname;a.click();
    URL.revokeObjectURL(url);
  }finally{btn.disabled=false;}
}

async function openWeatherLog(){
  document.getElementById('wlog-ov').style.display='flex';
  await loadWeatherLog();
}
async function loadWeatherLog(){
  const el=document.getElementById('wlog-body');
  el.innerHTML='<div class="log-empty">Loading…</div>';
  const data=await(await fetch('/weatherlog')).json();
  if(!data.length){el.innerHTML='<div class="log-empty">No weather history yet.</div>';return;}
  let html='';
  data.forEach(e=>{
    const d=new Date(e.t*1000);
    const ds=d.toLocaleDateString('en-US',{weekday:'short',month:'short',day:'numeric'});
    const ts=d.toLocaleTimeString('en-US',{hour:'numeric',minute:'2-digit'});
    const manBadge=e.manual?'<span style="font-size:.65rem;background:#1e40af;color:#93c5fd;border-radius:.25rem;padding:.05rem .3rem;margin-left:.3rem">Manual</span>':'';
    if(!e.ok){
      const reason=e.err===-1?'connect failed':e.err===-2?'JSON error':'HTTP '+e.err;
      html+='<div class="log-entry"><div class="log-zone" style="color:#f87171">&#9888; Fetch failed'+manBadge+'</div><div class="log-time" style="display:flex;flex-direction:column;align-items:flex-end;gap:.1rem"><span style="font-size:.7rem;color:#f87171">'+reason+'</span><span>'+ds+' '+ts+'</span></div></div>';
    } else {
      html+='<div class="log-entry">'+
        '<div class="log-zone">'+ds+' '+ts+manBadge+'</div>'+
        '<div style="font-size:.72rem;color:#94a3b8">'+e.maxF.toFixed(1)+(e.minF!=null?'/'+e.minF.toFixed(0):'')+'&#176;F &middot; '+e.precip.toFixed(1)+'mm &middot; '+e.cloud+'% cloud'+(e.wind!=null?' &middot; '+e.wind.toFixed(1)+'kph wind':'')+' </div>'+
        '<div class="log-dur" style="color:'+(e.scale<100?'#a78bfa':e.scale>100?'#fb923c':'#22c55e')+'">'+
          (e.skip==='rain'?'Skip: rain':e.skip==='freeze'?'Skip: frost':e.scale+'% water')+'</div>'+
        '</div>';
    }
  });
  el.innerHTML=html;
}
async function manualFetch(){
  const btn=document.getElementById('wfetch-btn');
  btn.disabled=true; btn.textContent='…';
  try{
    await post('/fetchweather');
    await new Promise(r=>setTimeout(r,15000));
    await loadWeatherLog();
  }finally{btn.disabled=false;btn.innerHTML='&#8635; Fetch';}
}
function closeWeatherLog(){document.getElementById('wlog-ov').style.display='none';}

function fmtZoneFlowStatus(i){
  const base=flowConfig.zfBase?.[i]||0;
  const cnt=flowConfig.zfCnt?.[i]||0;
  const alarm=(flowConfig.alarm>>i)&1;
  const totalRuns=3;
  let statusHtml;
  if(base===0){
    statusHtml='<span style="color:#94a3b8">Learning baseline: '+cnt+'/'+totalRuns+' runs</span>';
  } else {
    const rate=(base/100).toFixed(2);
    statusHtml=alarm
      ?'<span style="color:#f87171">&#9888; Low flow alarm &mdash; '+rate+' gal/min baseline</span>'
      :'<span style="color:#22c55e">&#10003; Baseline: '+rate+' gal/min</span>';
  }
  return '<div style="display:flex;align-items:center;justify-content:space-between;margin-top:.4rem;gap:.5rem">'+
    '<span style="font-size:.68rem;letter-spacing:.04em">'+statusHtml+'</span>'+
    '<button class="mbtn mbtn-cancel" style="font-size:.68rem;padding:.2rem .55rem;flex-shrink:0" onclick="resetZoneBaseline('+i+')">Reset Baseline</button>'+
  '</div>';
}
async function resetZoneBaseline(zi){
  if(!confirm('Reset flow baseline for '+(zones[zi]?.name||('Zone '+(zi+1)))+'?\nIt will re-learn from the next 3 runs.'))return;
  await post('/resetflowbaseline?zone='+zi);
  await fetchConfig();
}
function updateFlowRow(galToday, galWeek){
  const row=document.getElementById('flow-row');
  if(!row)return;
  if(flowConfig.ppg>0){
    row.style.display='flex';
    document.getElementById('fl-today').textContent=fmtGal(Math.round(galToday*100));
    document.getElementById('fl-week').textContent=fmtGal(Math.round(galWeek*100));
  } else {
    row.style.display='none';
  }
}
function openFlowCal(){
  const sel=document.getElementById('fcal-zone');
  sel.innerHTML='';
  zones.forEach((z,i)=>{
    const o=document.createElement('option');
    o.value=i; o.textContent=z.name||('Zone '+(i+1));
    if(i===zones.length-1)o.selected=true;
    sel.appendChild(o);
  });
  document.getElementById('fcal-pin').value=flowConfig.pin;
  document.getElementById('fcal-ppg-inp').value=flowConfig.ppg||'';
  document.getElementById('fcal-thresh').value=flowConfig.threshPct??75;
  document.getElementById('fcal-status').textContent='Fill a 1-gallon jug, then Start Cal to begin counting.';
  document.getElementById('fcal-title').textContent='\u{1F4A7} Flow Calibration';
  document.getElementById('fcal-start-btn').disabled=false;
  document.getElementById('fcal-stop-btn').disabled=true;
  updateBaselineInfo();
  document.getElementById('fcal-ov').style.display='flex';
}
function updateBaselineInfo(){
  const zi=parseInt(document.getElementById('fcal-zone')?.value??0);
  const info=document.getElementById('fcal-baseline-info');
  if(!info)return;
  const base=flowConfig.zfBase?.[zi]||0;
  const cnt=flowConfig.zfCnt?.[zi]||0;
  const alarm=(flowConfig.alarm>>zi)&1;
  if(base===0){
    info.textContent='Baseline: learning ('+cnt+'/'+((typeof FLOW_BASELINE_RUNS!=='undefined')?FLOW_BASELINE_RUNS:3)+' runs)';
  } else {
    const rate=(base/100).toFixed(2);
    info.innerHTML='Baseline: '+rate+' gal/min'+(alarm?' <span style="color:#f87171">⚠ ALARM</span>':'<span style="color:#22c55e"> ✓ OK</span>');
  }
}
function closeFlowCal(){
  if(fcalRunning) stopFlowCal(true);
  document.getElementById('fcal-ov').style.display='none';
}
async function startFlowCal(){
  const zoneIdx=parseInt(document.getElementById('fcal-zone').value);
  await post('/flowcal/start');
  // turn on selected zone with a long timeout (30 min max for cal)
  await post('/relay?id='+zoneIdx+'&state=1&secs=1800');
  queued=[...queued,zoneIdx];
  render();
  fcalRunning=true;
  document.getElementById('fcal-start-btn').disabled=true;
  document.getElementById('fcal-stop-btn').disabled=false;
  document.getElementById('fcal-ppg-inp').value='';
  document.getElementById('fcal-status').textContent='Zone running — fill your 1-gal jug, then click Stop Cal.';
  document.getElementById('fcal-title').textContent='\u{1F4A7} Calibrating…';
}
async function stopFlowCal(silent){
  fcalRunning=false;
  const zoneIdx=parseInt(document.getElementById('fcal-zone').value);
  // stop the zone
  await post('/relay?id='+zoneIdx+'&state=0');
  queued=queued.filter(z=>z!==zoneIdx);
  if(activeZone===zoneIdx)activeZone=-1;
  render();
  const d=await post('/flowcal/stop').then(r=>r.json()).catch(()=>({pulses:0}));
  document.getElementById('fcal-start-btn').disabled=false;
  document.getElementById('fcal-stop-btn').disabled=true;
  if(!silent){
    document.getElementById('fcal-ppg-inp').value=d.pulses||'';
    document.getElementById('fcal-status').textContent='Counted '+d.pulses+' pulses. Adjust if needed, then Save.';
    document.getElementById('fcal-title').textContent='\u{1F4A7} Flow Calibration';
  }
  schedFetch();
}
async function saveFlowCal(){
  const pin=parseInt(document.getElementById('fcal-pin').value);
  const ppg=parseInt(document.getElementById('fcal-ppg-inp').value);
  const thresh=parseInt(document.getElementById('fcal-thresh').value);
  if(isNaN(pin)||pin<0||pin>48){document.getElementById('fcal-status').textContent='Invalid GPIO pin.';return;}
  if(isNaN(ppg)||ppg<1){document.getElementById('fcal-status').textContent='Enter a valid pulses/gal value.';return;}
  await Promise.all([
    post('/setflow?pin='+pin+'&ppg='+ppg),
    (!isNaN(thresh)&&thresh>=10&&thresh<=99)?post('/setflowthresh?pct='+thresh):Promise.resolve()
  ]);
  closeFlowCal();
  await fetchConfig();
}
async function resetFlowBaseline(){
  const zi=parseInt(document.getElementById('fcal-zone').value);
  if(!confirm('Reset flow baseline for '+(zones[zi]?.name||('Zone '+(zi+1)))+'? It will re-learn from the next '+3+' runs.'))return;
  await post('/resetflowbaseline?zone='+zi);
  await fetchConfig();
  updateBaselineInfo();
  document.getElementById('fcal-status').textContent='Baseline reset. Will re-learn from next 3 runs.';
}
function updateAlarmBanner(){
  // Show only zones that are alarming AND not dismissed server-side for this instance.
  const active=(flowConfig.alarm||0)&~(flowConfig.dismissed||0);
  if(active===0){
    document.getElementById('flow-alarm-banner').style.display='none';
    return;
  }
  const names=[];
  zones.forEach((z,i)=>{ if((active>>i)&1) names.push(z.name||('Zone '+(i+1))); });
  document.getElementById('flow-alarm-txt').innerHTML=
    '<b>Low flow detected: '+names.map(n=>'<span style="color:#fcd34d">'+esc(n)+'</span>').join(', ')+'</b>'+
    '<br>Possible upstream pressure issue (regulator?) or clogged emitters. Check run logs.';
  document.getElementById('flow-alarm-banner').style.display='flex';
}
async function dismissFlowAlarm(){
  document.getElementById('flow-alarm-banner').style.display='none';
  flowConfig.dismissed=(flowConfig.dismissed||0)|(flowConfig.alarm||0);
  try{await post('/dismissflowalarm');}catch(e){console.error('dismissFlowAlarm:',e);}
}

function setTheme(t){
  document.body.classList.remove('light','color');
  if(t==='light')document.body.classList.add('light');
  else if(t==='color')document.body.classList.add('color');
  localStorage.setItem('theme',t||'dark');
}
function cycleTheme(){
  const cur=localStorage.getItem('theme')||'dark';
  setTheme({dark:'light',light:'color',color:'dark'}[cur]||'light');
}
function makeDraggable(el,handle){
  if(!el||!handle)return;
  var ox=0,oy=0;
  handle.addEventListener('pointerdown',function(e){
    if(e.pointerType==='mouse'&&e.button!==0)return;
    e.preventDefault();
    var id=e.pointerId,sx=e.clientX-ox,sy=e.clientY-oy;
    handle.style.cursor='grabbing';
    try{handle.setPointerCapture(id);}catch(_){}
    function mv(ev){
      if(ev.pointerId!==id)return;
      ox=ev.clientX-sx;oy=ev.clientY-sy;
      el.style.transform='translate('+ox+'px,'+oy+'px)';
    }
    function up(ev){
      if(ev.pointerId!==id)return;
      handle.style.cursor='grab';
      try{handle.releasePointerCapture(id);}catch(_){}
      handle.removeEventListener('pointermove',mv);
      handle.removeEventListener('pointerup',up);
      handle.removeEventListener('pointercancel',up);
    }
    handle.addEventListener('pointermove',mv);
    handle.addEventListener('pointerup',up);
    handle.addEventListener('pointercancel',up);
  });
}
(function(){
  const t=localStorage.getItem('theme')||'dark';setTheme(t);
  makeDraggable(document.querySelector('#log-ov .log-modal'),document.querySelector('#log-ov .log-head'));
  makeDraggable(document.querySelector('#clog-ov .log-modal'),document.querySelector('#clog-ov .log-head'));
  makeDraggable(document.querySelector('#wlog-ov .log-modal'),document.querySelector('#wlog-ov .log-head'));
  makeDraggable(document.querySelector('#tg-ov .tg-modal'),document.querySelector('#tg-ov .tg-head'));
  makeDraggable(document.querySelector('#fcal-ov .modal'),document.querySelector('#fcal-ov .modal-title'));
  makeDraggable(document.querySelector('#wcond-ov .modal'),document.querySelector('#wcond-drag'));
  makeDraggable(document.querySelector('#rn-modal .modal'),document.querySelector('#rn-modal .modal-title'));
  document.addEventListener('keydown',function(e){
    if(e.key!=='Escape')return;
    if(document.getElementById('log-ov').style.display!=='none')closeLog();
    else if(document.getElementById('clog-ov').style.display!=='none')closeChangeLog();
    else if(document.getElementById('wlog-ov').style.display!=='none')closeWeatherLog();
    else if(document.getElementById('tg-ov').style.display!=='none')closeTempGraph();
    else if(document.getElementById('fcal-ov').style.display!=='none')closeFlowCal();
    else if(document.getElementById('wcond-ov').style.display!=='none')closeWeatherConds();
    else if(document.getElementById('rn-modal').style.display!=='none')rnCancel();
  });
})();


let tgTimer=null, tgView='day', tgData=[];
const tgDays=['Sun','Mon','Tue','Wed','Thu','Fri','Sat'];
async function refreshTempGraph(){
  try{
    const secs=tgView==='day'?86400:604800;
    tgData=await(await fetch('/temphistory?secs='+secs)).json();
    drawTempGraph(tgData);
  }catch(e){console.error('refreshTempGraph:',e);}
}
async function setTgView(v){
  tgView=v;
  document.getElementById('tg-day').className='tg-btn'+(v==='day'?' active':'');
  document.getElementById('tg-week').className='tg-btn'+(v==='week'?' active':'');
  document.getElementById('tg-note').textContent='Chip die temp • 10-min samples • '+(v==='day'?'last 24h':'last 7 days');
  await refreshTempGraph();
}
async function openTempGraph(){
  document.getElementById('tg-ov').style.display='flex';
  await setTgView('day');
  tgTimer=setInterval(refreshTempGraph,60000);
}
function closeTempGraph(){
  document.getElementById('tg-ov').style.display='none';
  clearInterval(tgTimer);tgTimer=null;
}

function drawTempGraph(pts){
  const canvas=document.getElementById('tg-canvas');
  const light=document.body.classList.contains('light');
  const color=document.body.classList.contains('color');
  const W=canvas.offsetWidth||460; canvas.width=W; canvas.height=200;
  const ctx=canvas.getContext('2d');
  const bg=light?'#f1f5f9':color?'#262626':'#1e293b';
  const gridC=light?'#e2e8f0':color?'#404040':'#334155';
  const lineC='#0ea5e9';
  const textC=light?'#64748b':'#a3a3a3';
  ctx.fillStyle=bg; ctx.fillRect(0,0,W,200);
  if(!pts||!pts.length){
    ctx.fillStyle=textC; ctx.font='12px sans-serif'; ctx.textAlign='center';
    ctx.fillText('No data yet — check back in 10 min',W/2,100); return;
  }
  if(pts.length===1){
    const cy=100,cx=W/2;
    ctx.fillStyle=textC; ctx.font='12px sans-serif'; ctx.textAlign='center';
    ctx.fillText(pts[0].f.toFixed(1)+'°F',cx,cy-14);
    ctx.beginPath(); ctx.arc(cx,cy,5,0,2*Math.PI);
    ctx.fillStyle='#0ea5e9'; ctx.fill(); return;
  }
  const m={t:12,r:12,b:32,l:44};
  const gW=W-m.l-m.r, gH=200-m.t-m.b;
  const fs=pts.map(p=>p.f);
  let minF=Infinity,maxF=-Infinity; fs.forEach(v=>{if(v<minF)minF=v;if(v>maxF)maxF=v;});
  if(!isFinite(minF)){minF=32;maxF=100;}
  const mn=Math.floor(minF-2), mx=Math.ceil(maxF+2)+(minF===maxF?1:0);
  const ts=pts.map(p=>p.t);
  const t0=ts[0], t1=ts[ts.length-1], tSpan=t1-t0||1;
  const xp=t=>(m.l+(t-t0)/tSpan*gW);
  const yp=f=>(m.t+gH-(f-mn)/(mx-mn)*gH);
  const steps=4;
  ctx.strokeStyle=gridC; ctx.lineWidth=1;
  for(let i=0;i<=steps;i++){
    const f=mn+i*(mx-mn)/steps;
    const y=yp(f);
    ctx.beginPath(); ctx.moveTo(m.l,y); ctx.lineTo(m.l+gW,y); ctx.stroke();
    ctx.fillStyle=textC; ctx.font='10px sans-serif'; ctx.textAlign='right';
    ctx.fillText(f.toFixed(0)+'°',m.l-4,y+3);
  }
  ctx.fillStyle=textC; ctx.textAlign='center'; ctx.font='10px sans-serif';
  [0,0.25,0.5,0.75,1].forEach(r=>{
    const t=t0+r*tSpan;
    const d=new Date(t*1000);
    const lbl=tgView==='week'
      ?tgDays[d.getDay()]+' '+pad(d.getHours())+'h'
      :pad(d.getHours())+':'+pad(d.getMinutes());
    ctx.fillText(lbl,m.l+r*gW,200-m.b+12);
  });
  ctx.strokeStyle=lineC; ctx.lineWidth=2; ctx.lineJoin='round'; ctx.beginPath();
  pts.forEach((p,i)=>{
    i===0?ctx.moveTo(xp(p.t),yp(p.f)):ctx.lineTo(xp(p.t),yp(p.f));
  });
  ctx.stroke();
  ctx.lineTo(xp(ts[ts.length-1]),m.t+gH); ctx.lineTo(xp(ts[0]),m.t+gH); ctx.closePath();
  const grad=ctx.createLinearGradient(0,m.t,0,m.t+gH);
  grad.addColorStop(0,'rgba(14,165,233,0.25)'); grad.addColorStop(1,'rgba(14,165,233,0)');
  ctx.fillStyle=grad; ctx.fill();
}

fetchConfig();
setInterval(fetchConfig,15000);
</script>
</body>
</html>
)rawliteral";

// ── Weather task ──────────────────────────────────────────────────────────────

static void weatherTaskFn(void*) {
  for (;;) {
    uint32_t notifVal = 0;
    xTaskNotifyWait(0, 0xFFFFFFFFUL, &notifVal, portMAX_DELAY);
    fetchWeather(notifVal != 0);
  }
}

// ── Config JSON builder ───────────────────────────────────────────────────────

static String buildConfigJson() {
  time_t now; struct tm ti{};
  time(&now); localtime_r(&now, &ti);
  long tzs = ti.tm_isdst > 0 ? (-7L*3600L) : (-8L*3600L);
  String j; j.reserve(1900);
  // Snapshot the shared queue/active state under stateMux, then build the JSON
  // outside it — String concatenation allocates, which must not happen inside a
  // spinlock. Reading these unguarded could otherwise report a torn queue.
  uint8_t qz[QUEUE_MAX]; int qn = 0;
  int8_t  az; time_t endT;
  portENTER_CRITICAL(&stateMux);
  az = activeZone; endT = activeEndTime;
  for (int i = 0; i < qSize; i++) qz[qn++] = qBuf[(qHead + i) % QUEUE_MAX].zone;
  portEXIT_CRITICAL(&stateMux);

  j += "{\"epoch\":" + String((long)now) + ",\"tzSec\":" + String(tzs) + ",\"uptime\":" + String((unsigned long)(millis()/1000)) + ",\"fw\":\"" FW_VERSION "\"";
  j += ",\"chipF\":" + String(toF(temperatureRead()), 1);
  j += ",\"activeZone\":" + String(az) + ",\"activeEnd\":" + String((long)(az >= 0 ? endT : 0)) + ",\"queued\":[";
  for (int i = 0; i < qn; i++) {
    if (i) j += ",";
    j += String(qz[i]);
  }
  j += "],\"programs\":[";
  for (int pr = 0; pr < NUM_PROGRAMS; pr++) {
    if (pr) j += ",";
    WateringProgram& p = programs[pr];
    j += "{\"name\":\"" + String(PROG_NAMES[pr]) + "\",\"enabled\":" + (p.enabled?"true":"false") +
         ",\"h\":" + String(p.hour) + ",\"m\":" + String(p.minute) + ",\"days\":" + String(p.days) + "}";
  }
  j += "],\"zones\":[";
  for (int i = 0; i < NUM_ZONES; i++) {
    if (i) j += ",";
    j += "{\"id\":" + String(i) + ",\"name\":\"" + jsonEsc(relayNames[i]) + "\",\"pin\":" + String(relayPins[i]) +
         ",\"enabled\":" + (((zoneEnabledBits >> i) & 1) ? "true" : "false") + ",\"durations\":[";
    for (int pr = 0; pr < NUM_PROGRAMS; pr++) {
      if (pr) j += ",";
      j += String(zoneDuration[i][pr]);
    }
    j += "],\"zdays\":[";
    for (int pr = 0; pr < NUM_PROGRAMS; pr++) {
      if (pr) j += ",";
      j += String(zoneDays[i][pr]);
    }
    j += "]}";
  }
  j += "],\"weatherScale\":" + String(weatherScale) + ",\"coolDayPct\":" + String(coolDayPct) + ",\"hotDayPct\":" + String(hotDayPct) + ",\"lastWeatherFetch\":" + String((long)lastWeatherFetch) + ",\"hotTempF\":" + String(hotTempF) + ",\"hotWindKph\":" + String(hotWindKph) + ",\"hotOverrideF\":" + String(hotOverrideF) + ",\"coolTempF\":" + String(coolTempF) + ",\"coolCloudPct\":" + String(coolCloudPct) + ",\"coolPrecipX10\":" + String(coolPrecipX10);
  j += ",\"rainSkipMm\":" + String(rainSkipMm) + ",\"freezeSkipF\":" + String(freezeSkipF) +
       ",\"weatherSkip\":\"" + skipName(weatherSkip) + "\"";
  { // the forecast behind today's adjustment: the newest successful fetch
    const WeatherLogEntry* fc = nullptr;
    for (int i = wLogCount - 1; i >= 0 && !fc; i--) {
      const WeatherLogEntry& e = wLog[(wLogHead + i) % WEATHER_LOG_MAX];
      if (e.ok) fc = &e;
    }
    if (fc) {
      j += ",\"fcMaxF\":" + String(fc->maxF, 1) + ",\"fcPrecipMm\":" + String(fc->precip, 1);
      if (!isnan(fc->minF)) j += ",\"fcMinF\":" + String(fc->minF, 1);
    }
  }
  time_t nextRun = timeValid ? nextScheduledRun(now, programs, zoneDuration, zoneDays, zoneEnabledBits) : 0;
  j += ",\"nextRun\":" + String((long)nextRun) + ",\"bootEpoch\":" + String((long)bootEpoch) +
       ",\"ota\":" + (OTA_ENABLED ? "true" : "false");
  // flow stats
  float galToday = 0, galWeek = 0;
  if (flowPulsesPerGallon > 0) {
    struct tm ti2{}; time_t n2; time(&n2); localtime_r(&n2, &ti2);
    time_t todayStart = n2 - ti2.tm_hour*3600 - ti2.tm_min*60 - ti2.tm_sec;
    time_t weekStart  = todayStart - (time_t)ti2.tm_wday * 86400;
    for (int i = 0; i < histCount; i++) {
      HistoryEntry& e = history[(histHead + i) % HISTORY_MAX];
      if (e.start >= weekStart)  galWeek  += e.gallonsX100 / 100.0f;
      if (e.start >= todayStart) galToday += e.gallonsX100 / 100.0f;
    }
  }
  char fbuf[200];
  snprintf(fbuf, sizeof(fbuf),
    ",\"flowPin\":%u,\"flowPPG\":%lu,\"flowAlarm\":%u,\"flowAlarmDismissed\":%u,\"flowThreshPct\":%u,\"flowGalToday\":%.2f,\"flowGalWeek\":%.2f",
    flowPin, (unsigned long)flowPulsesPerGallon, zoneFlowAlarmBits, zoneFlowAlarmDismissed, flowAlarmThreshPct, galToday, galWeek);
  j += fbuf;
  j += ",\"zfBase\":[";
  for (int i = 0; i < NUM_ZONES; i++) { if (i) j += ","; j += String(zoneFlowBaseline[i]); }
  j += "],\"zfCnt\":[";
  for (int i = 0; i < NUM_ZONES; i++) { if (i) j += ","; j += String(zoneBaselineCount[i]); }
  j += "]}";
  return j;
}

// ── Over-the-air updates ──────────────────────────────────────────────────────

#if OTA_ENABLED
static bool otaPausedWdt = false;

// espota.py uploads here (README: Over-the-air updates). Started from loop() once
// WiFi is up, because begin() binds the UDP port and mDNS name then.
static void startOta() {
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.onStart([]() {
    // The upload runs inside ArduinoOTA.handle() and blocks loop() for tens of
    // seconds, so runQueue() could not stop a valve meanwhile: all off first. The
    // loop watchdog is paused or it would reboot us halfway through the write.
    allOffFn();
    disableLoopWDT(); otaPausedWdt = true;
    Serial.println("OTA: update started, all valves off");
  });
  ArduinoOTA.onEnd([]() { Serial.println("OTA: update written, rebooting"); });
  ArduinoOTA.onError([](ota_error_t e) {
    Serial.printf("OTA: failed (error %u)\n", (unsigned)e);
    if (otaPausedWdt) { enableLoopWDT(); otaPausedWdt = false; }
  });
  ArduinoOTA.begin();
  Serial.printf("OTA: ready as %s.local\n", OTA_HOSTNAME);
}
#endif

// ── HTTP handlers + setup ─────────────────────────────────────────────────────

void setup() {
  Serial.begin(115200);
  prefsMux = xSemaphoreCreateMutex();
  clMux   = xSemaphoreCreateMutex();

  led.begin();
  led.setBrightness(128);
  led.setPixelColor(0, led.Color(0, 255, 0));
  led.show();


  if (!LittleFS.begin(true)) Serial.println("LittleFS mount failed — logs will not persist");
  loadConfig();
  loadLogs();

  for (int i = 0; i < NUM_ZONES; i++) {
    pinMode(relayPins[i], OUTPUT);
    setRelay(i, false);
  }
  setupFlowSensor(flowPin);

  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("Connecting to WiFi");
  for (int t = 0; t < 120 && WiFi.status() != WL_CONNECTED; t++) { delay(500); Serial.print("."); }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nConnected! IP: " + WiFi.localIP().toString());
  } else {
    Serial.println("\nWiFi not up after 60s — continuing to boot; loop() retries every 30s");
  }

  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  setenv("TZ", TZ_PACIFIC, 1); tzset();
  Serial.print("Syncing NTP");
  { struct tm ti{};
    for (int t = 0; t < 20 && !getLocalTime(&ti); t++) { delay(500); Serial.print("."); }
    Serial.println();
    if (ti.tm_year > 100) { timeValid = true; Serial.println("NTP sync OK"); }
    else Serial.println("NTP sync failed — schedules paused, loop() will retry");
  }
  if (timeValid) {
    time_t t; time(&t); bootEpoch = t - (time_t)(millis() / 1000);
    if (!expireStaleWeatherScale() && (weatherScale != 100 || weatherSkip != WSKIP_NONE))
      Serial.printf("Weather: restored %d%% scale (skip: %s) from the last fetch\n", weatherScale, skipName(weatherSkip));
  }
  { time_t t; time(&t); addTempSample(t, temperatureRead()); lastTempSample = millis(); }

  server.on("/", HTTP_GET, [](AsyncWebServerRequest* req){
    String prefix;
    prefix.reserve(1600);
    prefix += "<script>window.__IC=";
    prefix += buildConfigJson();
    prefix += ";</script>";
    const size_t pLen  = prefix.length();
    const size_t total = pLen + sizeof(INDEX_HTML) - 1;
    // Stream prefix then INDEX_HTML without buffering the full 52 KB
    AsyncWebServerResponse* r = req->beginResponse("text/html", total,
      [prefix, pLen](uint8_t* buf, size_t maxLen, size_t index) -> size_t {
        constexpr size_t hLen = sizeof(INDEX_HTML) - 1;
        size_t written = 0;
        if (index < pLen) {
          size_t n = min(maxLen, pLen - index);
          memcpy(buf, prefix.c_str() + index, n);
          written += n;
        }
        const size_t absPos = index + written;
        if (absPos >= pLen) {
          const size_t htmlIdx = absPos - pLen;
          if (htmlIdx < hLen) {
            size_t n = min(maxLen - written, hLen - htmlIdx);
            memcpy(buf + written, INDEX_HTML + htmlIdx, n);
            written += n;
          }
        }
        return written;
      });
    r->addHeader("Cache-Control", "no-cache");
    req->send(r);
  });

  server.on("/config", HTTP_GET, [](AsyncWebServerRequest* req){
    req->send(200, "application/json", buildConfigJson());
  });

  server.on("/setcoolpct", HTTP_POST, [](AsyncWebServerRequest* req){
    if (req->hasParam("pct")) {
      coolDayPct = (uint8_t)constrain(req->getParam("pct")->value().toInt(), 10, 90);
      markDirty(DIRTY_CONFIG);
    }
    req->send(200, "text/plain", "ok");
  });

  server.on("/sethotpct", HTTP_POST, [](AsyncWebServerRequest* req){
    if (req->hasParam("pct")) {
      hotDayPct = (uint8_t)constrain(req->getParam("pct")->value().toInt(), 100, 200);
      markDirty(DIRTY_CONFIG);
    }
    req->send(200, "text/plain", "ok");
  });

  server.on("/setweatherconds", HTTP_POST, [](AsyncWebServerRequest* req){
    if (req->hasParam("htf"))  hotTempF      = (uint8_t)constrain(req->getParam("htf")->value().toInt(),  50, 120);
    if (req->hasParam("hwk"))  hotWindKph    = (uint8_t)constrain(req->getParam("hwk")->value().toInt(),   0,  80);
    if (req->hasParam("hof"))  hotOverrideF  = (uint8_t)constrain(req->getParam("hof")->value().toInt(),  50, 120);
    if (req->hasParam("ctf"))  coolTempF     = (uint8_t)constrain(req->getParam("ctf")->value().toInt(),  30,  90);
    if (req->hasParam("ccp"))  coolCloudPct  = (uint8_t)constrain(req->getParam("ccp")->value().toInt(),  10, 100);
    if (req->hasParam("cpx"))  coolPrecipX10 = (uint8_t)constrain(req->getParam("cpx")->value().toInt(),   0,  99);
    if (req->hasParam("rsk"))  rainSkipMm    = (uint8_t)constrain(req->getParam("rsk")->value().toInt(),   0,  50);
    if (req->hasParam("fsk"))  freezeSkipF   = (uint8_t)constrain(req->getParam("fsk")->value().toInt(),   0,  50);
    markDirty(DIRTY_CONFIG);
    req->send(200, "text/plain", "ok");
  });

  server.on("/fetchweather", HTTP_POST, [](AsyncWebServerRequest* req){
    if (weatherTaskHandle) xTaskNotify(weatherTaskHandle, 1UL, eSetValueWithOverwrite);
    req->send(200, "text/plain", "ok");
  });

  server.on("/weatherlog", HTTP_GET, [](AsyncWebServerRequest* req){
    String j = "[";
    for (int i = wLogCount - 1; i >= 0; i--) {
      int idx = (wLogHead + i) % WEATHER_LOG_MAX;
      if (i < wLogCount - 1) j += ",";
      WeatherLogEntry& e = wLog[idx];
      j += "{\"t\":" + String((long)e.t) + ",\"ok\":" + (e.ok ? "true" : "false") + ",\"manual\":" + (e.manual ? "true" : "false");
      if (e.ok) j += ",\"maxF\":" + String(e.maxF, 1) + ",\"precip\":" + String(e.precip, 1) + ",\"cloud\":" + String(e.cloud, 0) + ",\"scale\":" + String(e.scale);
      if (e.ok && !isnan(e.minF)) j += ",\"minF\":" + String(e.minF, 1);
      if (e.ok) j += ",\"skip\":\"" + String(skipName(e.skip)) + "\"";
      if (!e.ok) j += ",\"err\":" + String(e.errCode);
      j += "}";
    }
    j += "]";
    req->send(200, "application/json", j);
  });

  server.on("/runprogram", HTTP_POST, [](AsyncWebServerRequest* req){
    if (!req->hasParam("id")) { req->send(400,"text/plain","missing id"); return; }
    int id = req->getParam("id")->value().toInt();
    if (id < 0 || id >= NUM_PROGRAMS) { req->send(400,"text/plain","bad id"); return; }
    int n = 0;
    for (int z = 0; z < NUM_ZONES; z++)
      if (zoneDuration[z][id] > 0 && ((zoneEnabledBits >> z) & 1)) {
        enqueue(z, scaledDuration(zoneDuration[z][id]), id + 1); n++;
      }
    Serial.printf("Manual run Program %d (%s): queued %d zones\n", id, PROG_NAMES[id], n);
    req->send(200,"text/plain","ok");
  });

  server.on("/setprogram", HTTP_POST, [](AsyncWebServerRequest* req){
    if (!req->hasParam("id")) { req->send(400,"text/plain","missing id"); return; }
    int id = req->getParam("id")->value().toInt();
    if (id < 0 || id >= NUM_PROGRAMS) { req->send(400,"text/plain","bad id"); return; }
    if (req->hasParam("en"))   programs[id].enabled = req->getParam("en")->value() == "1";
    if (req->hasParam("h")) {
      int h = req->getParam("h")->value().toInt();
      if (h < 0 || h > 23) { req->send(400,"text/plain","bad hour"); return; }
      programs[id].hour = (uint8_t)h;
    }
    if (req->hasParam("m")) {
      int m = req->getParam("m")->value().toInt();
      if (m < 0 || m > 59) { req->send(400,"text/plain","bad minute"); return; }
      programs[id].minute = (uint8_t)m;
    }
    if (req->hasParam("days")) programs[id].days = (uint8_t)(req->getParam("days")->value().toInt() & 0x7F);
    markDirty(DIRTY_CONFIG);
    Serial.printf("Program %d saved\n", id);
    req->send(200,"text/plain","ok");
  });

  server.on("/setzone", HTTP_POST, [](AsyncWebServerRequest* req){
    if (!req->hasParam("id")) { req->send(400,"text/plain","missing id"); return; }
    int idx = req->getParam("id")->value().toInt();
    if (idx < 0 || idx >= NUM_ZONES) { req->send(400,"text/plain","bad id"); return; }
    if (req->hasParam("name")) {
      String nm = req->getParam("name")->value();
      nm.trim();
      if (nm.length() == 0 || nm.length() > 31) { req->send(400,"text/plain","bad name"); return; }
      nm.toCharArray(relayNames[idx], 32);
    }
    if (req->hasParam("en")) {
      if (req->getParam("en")->value() == "1") zoneEnabledBits |=  (1 << idx);
      else                                     zoneEnabledBits &= ~(1 << idx);
      Serial.printf("Zone %d (%s) switched %s\n", idx, relayNames[idx],
                    ((zoneEnabledBits >> idx) & 1) ? "on" : "off");
    }
    if (req->hasParam("pin")) {
      int pin = req->getParam("pin")->value().toInt();
      if (pin >= 0 && pin <= 48 && pin != relayPins[idx]) {
        portENTER_CRITICAL(&stateMux);
        bool zoneActive = (activeZone == idx);
        portEXIT_CRITICAL(&stateMux);
        if (zoneActive) { req->send(409,"text/plain","zone active"); return; }
        setRelay(idx, false);
        pinMode(relayPins[idx], INPUT);
        relayPins[idx] = (uint8_t)pin;
        pinMode(relayPins[idx], OUTPUT);
        setRelay(idx, false);
      }
    }
    for (int pr = 0; pr < NUM_PROGRAMS; pr++) {
      char pname[5];
      snprintf(pname, sizeof(pname), "d%d", pr);
      if (req->hasParam(pname)) zoneDuration[idx][pr] = (uint16_t)constrain(req->getParam(pname)->value().toInt(), 0, MAX_RELAY_SECS);
      snprintf(pname, sizeof(pname), "zd%d", pr);
      if (req->hasParam(pname)) zoneDays[idx][pr] = (uint8_t)constrain(req->getParam(pname)->value().toInt(), 0, 127);
    }
    markDirty(DIRTY_CONFIG);
    req->send(200,"text/plain","ok");
  });

  server.on("/relay", HTTP_POST, [](AsyncWebServerRequest* req){
    if (req->hasParam("id") && req->hasParam("state")) {
      int  idx = req->getParam("id")->value().toInt();
      bool on  = req->getParam("state")->value() == "1";
      if (idx >= 0 && idx < NUM_ZONES) {
        if (on) {
          uint32_t secs;
          if (req->hasParam("secs"))
            secs = (uint32_t)constrain(req->getParam("secs")->value().toInt(), 1, (int)MAX_RELAY_SECS);
          else
            secs = zoneDuration[idx][0] > 0 ? (uint32_t)zoneDuration[idx][0] : 300;
          enqueue(idx, secs);
          Serial.printf("Manual: Zone %d queued for %lus\n", idx, (unsigned long)secs);
        } else {
          stopActive(idx);
          removeFromQueue(idx);
          Serial.printf("Manual: Zone %d stopped/removed\n", idx);
        }
      }
    }
    req->send(200,"text/plain","ok");
  });

  server.on("/alloff", HTTP_POST, [](AsyncWebServerRequest* req){
    allOffFn();
    req->send(200,"text/plain","ok");
  });

  server.on("/history", HTTP_GET, [](AsyncWebServerRequest* req){
    String j; j.reserve(histCount * 100 + 64);
    j = "{\"retainDays\":" + String(historyDays) +
               ",\"count\":" + String(histCount) + ",\"history\":[";
    for (int i = histCount - 1; i >= 0; i--) {
      if (i < histCount - 1) j += ",";
      HistoryEntry& e = history[(histHead + i) % HISTORY_MAX];
      uint8_t trigId = e.trigger & ~HIST_LOWFLOW;
      const char* trig = trigId == 0 ? "Manual"
                       : (trigId <= NUM_PROGRAMS ? PROG_NAMES[trigId - 1] : "Unknown");
      // e.zone comes off flash; a corrupt entry must not index relayNames out of range.
      const char* zname = e.zone < NUM_ZONES ? relayNames[e.zone] : "Unknown";
      j += "{\"zone\":" + String(e.zone) +
           ",\"name\":\"" + jsonEsc(zname) + "\"" +
           ",\"trigger\":\"" + String(trig) + "\"" +
           ",\"lowFlow\":" + String((e.trigger & HIST_LOWFLOW) ? 1 : 0) +
           ",\"start\":" + String((long)e.start) +
           ",\"durationSecs\":" + String(e.duration) +
           ",\"gallonsX100\":" + String(e.gallonsX100) + "}";
    }
    j += "]}";
    req->send(200, "application/json", j);
  });

  server.on("/sethistory", HTTP_POST, [](AsyncWebServerRequest* req){
    if (req->hasParam("days")) {
      historyDays = (uint8_t)constrain(req->getParam("days")->value().toInt(), 1, 90);
      markDirty(DIRTY_CONFIG | DIRTY_PURGE | DIRTY_HISTORY);
      Serial.printf("History retain set to %d days\n", historyDays);
    }
    req->send(200, "text/plain", "ok");
  });

  server.on("/changelog", HTTP_GET, [](AsyncWebServerRequest* req){
    if (clMux) xSemaphoreTake(clMux, portMAX_DELAY);
    String out = clJson;                 // copy under the lock, send outside it
    if (clMux) xSemaphoreGive(clMux);
    req->send(200, "application/json", out);
  });

  server.on("/pushcl", HTTP_POST, [](AsyncWebServerRequest* req){
    if (!req->hasParam("e")) { req->send(400); return; }
    String entry = req->getParam("e")->value();
    if (clMux) xSemaphoreTake(clMux, portMAX_DELAY);
    JsonDocument doc;
    if (deserializeJson(doc, clJson) != DeserializationError::Ok || !doc.is<JsonArray>())
      doc.to<JsonArray>();
    JsonArray arr = doc.as<JsonArray>();
    JsonDocument ed;
    if (deserializeJson(ed, entry) == DeserializationError::Ok)
      arr.add(ed.as<JsonVariant>());
    while ((int)arr.size() > 50) arr.remove(0);
    clJson = "";
    serializeJson(doc, clJson);
    if (clMux) xSemaphoreGive(clMux);
    markDirty(DIRTY_CLOG);
    req->send(200, "text/plain", "ok");
  });

  server.on("/clearcl", HTTP_POST, [](AsyncWebServerRequest* req){
    if (!req->hasParam("confirm") || req->getParam("confirm")->value() != "1") {
      req->send(400, "text/plain", "missing confirm=1");
      return;
    }
    if (clMux) xSemaphoreTake(clMux, portMAX_DELAY);
    clJson = "[]";
    if (clMux) xSemaphoreGive(clMux);
    markDirty(DIRTY_CLOG);
    req->send(200, "text/plain", "ok");
  });

  server.on("/temp", HTTP_GET, [](AsyncWebServerRequest* req){
    float c = temperatureRead();
    char buf[32]; snprintf(buf, sizeof(buf), "{\"c\":%.1f,\"f\":%.1f}", c, toF(c));
    req->send(200, "application/json", buf);
  });

  server.on("/temphistory", HTTP_GET, [](AsyncWebServerRequest* req){
    uint32_t secs = req->hasParam("secs") ? (uint32_t)req->getParam("secs")->value().toInt() : 604800UL;
    time_t cutoff = 0;
    if (tempHistCount > 0 && secs < 604800UL) {
      cutoff = tempHist[(tempHistHead + tempHistCount - 1) % TEMP_HIST_MAX].t - (time_t)secs;
    }
    String j; j.reserve(tempHistCount * 28 + 4);
    j = "[";
    char buf[32];
    bool first = true;
    for (int i = 0; i < tempHistCount; i++) {
      TempSample& s = tempHist[(tempHistHead + i) % TEMP_HIST_MAX];
      if (s.t < cutoff) continue;
      if (!first) j += ",";
      snprintf(buf, sizeof(buf), "{\"t\":%ld,\"f\":%.1f}", (long)s.t, toF(s.c));
      j += buf;
      first = false;
    }
    j += "]";
    req->send(200, "application/json", j);
  });

  server.on("/flowcal/start", HTTP_POST, [](AsyncWebServerRequest* req){
    portENTER_CRITICAL(&flowMux); flowPulseCount = 0; portEXIT_CRITICAL(&flowMux);
    req->send(200, "text/plain", "ok");
  });

  // POST since 1.3.0: it ends a calibration, so a crawler or link preview must not trigger it.
  server.on("/flowcal/stop", HTTP_POST, [](AsyncWebServerRequest* req){
    char buf[40];
    snprintf(buf, sizeof(buf), "{\"pulses\":%lu}", (unsigned long)readFlowPulses());
    req->send(200, "application/json", buf);
  });

  server.on("/setflow", HTTP_POST, [](AsyncWebServerRequest* req){
    bool changed = false;
    if (req->hasParam("pin")) {
      uint8_t p = (uint8_t)constrain(req->getParam("pin")->value().toInt(), 0, 48);
      if (p != flowPin) { setupFlowSensor(p); changed = true; }
    }
    if (req->hasParam("ppg")) {
      flowPulsesPerGallon = (uint32_t)constrain((long)req->getParam("ppg")->value().toInt(), 1L, 999999L);
      changed = true;
    }
    if (changed) markDirty(DIRTY_CONFIG);
    req->send(200, "text/plain", "ok");
  });

  server.on("/setflowthresh", HTTP_POST, [](AsyncWebServerRequest* req){
    if (req->hasParam("pct")) {
      flowAlarmThreshPct = (uint8_t)constrain(req->getParam("pct")->value().toInt(), 10, 99);
      markDirty(DIRTY_CONFIG);
    }
    req->send(200, "text/plain", "ok");
  });

  server.on("/dismissflowalarm", HTTP_POST, [](AsyncWebServerRequest* req){
    // Dismiss the currently-active low-flow alarm(s) so the banner stays hidden
    // across refreshes. A fresh low-flow instance re-clears these bits in checkFlowRate.
    zoneFlowAlarmDismissed |= zoneFlowAlarmBits;
    markDirty(DIRTY_CONFIG);
    req->send(200, "text/plain", "ok");
  });

  server.on("/resetflowbaseline", HTTP_POST, [](AsyncWebServerRequest* req){
    if (!req->hasParam("zone")) { req->send(400, "text/plain", "missing zone"); return; }
    int z = req->getParam("zone")->value().toInt();
    if (z < 0 || z >= NUM_ZONES) { req->send(400, "text/plain", "bad zone"); return; }
    zoneFlowBaseline[z] = 0;
    zoneBaselineCount[z] = 0;
    zoneBaselineSum[z]   = 0;
    zoneFlowAlarmBits      &= ~(1 << z);   // clear alarm for this zone too
    zoneFlowAlarmDismissed &= ~(1 << z);
    markDirty(DIRTY_CONFIG);
    Serial.printf("Zone %d flow baseline reset\n", z);
    req->send(200, "text/plain", "ok");
  });

  // Cross-site request forgery guard. Every write is a POST, and it must carry an
  // X-Irrigation header (any value). A page on another site can send a plain POST
  // here without asking (the browser only hides the reply from it), but adding a
  // custom header makes the browser ask first with a CORS preflight, which this
  // server never approves. The web page, Home Assistant and curl all send it.
  server.addMiddleware([](AsyncWebServerRequest* req, ArMiddlewareNext next) {
    if (req->method() == HTTP_POST && !req->hasHeader("X-Irrigation")) {
      req->send(403, "text/plain", "missing X-Irrigation header");
      return;
    }
    next();
  });

  // Reads stay open to any origin: the start-page widget fetches /config and /temp.
  DefaultHeaders::Instance().addHeader("Access-Control-Allow-Origin", "*");
  server.begin();
  xTaskCreatePinnedToCore(weatherTaskFn, "weather", 16384, NULL, 1, &weatherTaskHandle, 1);

  // Last: if loop() ever wedges, the watchdog reboots us and every relay comes back
  // off. Without it a stuck loop leaves a valve open indefinitely. loop() returns
  // roughly every 50 ms, so the default timeout has an enormous margin.
  enableLoopWDT();
  Serial.println("Setup complete — loop watchdog armed");
}

void loop() {
  static unsigned long lastSched = 0;
  static unsigned long lastWifiRetry = 0;
  static bool wifiWasDown = false;
  unsigned long now_ms = millis();
  runQueue();
  bool wifiUp = (WiFi.status() == WL_CONNECTED);
#if OTA_ENABLED
  static bool otaStarted = false;
  if (wifiUp && !otaStarted) { startOta(); otaStarted = true; }
  if (otaStarted) ArduinoOTA.handle();
#endif

  // SNTP keeps running in the background and often lands well after setup() gave up
  // (slow router, WiFi only up later). Without this retry, one failed boot-time sync
  // would leave checkSchedules() disabled until someone power-cycled the controller.
  if (!timeValid && wifiUp) {
    time_t t; time(&t);
    if (t > 1700000000) {            // 2023-11-14 — safely past the un-synced default
      timeValid = true;
      Serial.println("NTP synced late — schedules resumed");
      bootEpoch = t - (time_t)(millis() / 1000);
      expireStaleWeatherScale();
    }
  }

  if (!wifiUp) {
    if (now_ms - lastWifiRetry > 30000) {
      lastWifiRetry = now_ms;
      if (!wifiWasDown) Serial.println("WiFi disconnected — first reconnect attempt");
      else              Serial.println("WiFi still down — retrying reconnect");
      wifiWasDown = true;
      WiFi.reconnect();
    }
  } else if (wifiWasDown) {
    wifiWasDown = false;
    Serial.printf("WiFi reconnected, IP: %s\n", WiFi.localIP().toString().c_str());
    time_t t; time(&t);
    if (t - lastWeatherFetch > 43200 && t - lastWeatherAttempt > 60) {
      Serial.println("Weather: triggering fetch after WiFi recovery");
      if (weatherTaskHandle) xTaskNotify(weatherTaskHandle, 0UL, eSetValueWithOverwrite);
    }
  }
  if (now_ms - lastSched >= 15000) {
    lastSched = now_ms;
    checkSchedules();
    time_t now; struct tm ti{}; time(&now); localtime_r(&now, &ti);
    { int mMin = earliestProgramMinute(programs, NUM_PROGRAMS);   // fetch 2 h before the first program
      int fMin = ((mMin - 120) + 1440) % 1440;
      bool inWindow = (ti.tm_hour == fMin/60 && ti.tm_min >= fMin%60);
      bool cooldown = !weatherFetchActive && (now - lastWeatherAttempt > 900);
      if (cooldown) {
        struct tm lastFetchTm{};
        if (lastWeatherFetch > 0) localtime_r(&lastWeatherFetch, &lastFetchTm);
        bool notFetchedToday = (lastWeatherFetch == 0 ||
                                lastFetchTm.tm_year != ti.tm_year ||
                                lastFetchTm.tm_yday != ti.tm_yday);
        if (notFetchedToday) {
          int nowMin = ti.tm_hour * 60 + ti.tm_min;
          int retryEnd = (fMin + 120) % 1440;
          bool inRetryZone = (fMin < retryEnd)
              ? (nowMin >= fMin && nowMin < retryEnd)
              : (nowMin >= fMin || nowMin < retryEnd);
          if (inRetryZone) {
            if (inWindow)
              Serial.println("Weather: triggering scheduled pre-program fetch");
            else
              Serial.printf("Weather: retry fetch (%dm after window open)\n", (nowMin - fMin + 1440) % 1440);
            if (weatherTaskHandle) xTaskNotify(weatherTaskHandle, 0UL, eSetValueWithOverwrite);
          }
        }
      }
    }
  }
  if (now_ms - lastTempSample >= 600000UL) {
    lastTempSample = now_ms;
    time_t now; time(&now);
    addTempSample(now, temperatureRead());
  }

  flushDirty();   // NVS/LittleFS writes deferred by the HTTP handlers

  // Everything above is gated on millis() deltas, so spinning flat out only burned
  // power and starved the WiFi/lwIP tasks sharing this core.
  delay(50);
}
