#pragma once
// Pure decision logic, kept free of Arduino headers so it can be unit-tested on a
// desktop compiler (see tests/host/). main.cpp owns the state and calls these.

#include <stdint.h>
#include <math.h>
#include <time.h>

// ── Weather adjustment ────────────────────────────────────────────────────────

enum : uint8_t { WSKIP_NONE = 0, WSKIP_RAIN = 1, WSKIP_FREEZE = 2 };

inline const char* skipName(uint8_t skip) {
  switch (skip) {
    case WSKIP_RAIN:   return "rain";
    case WSKIP_FREEZE: return "freeze";
    default:          return "none";
  }
}

// One day's forecast. minF may be NAN when the forecast did not include a low.
struct WeatherInputs { float maxF, minF, precipMm, cloudPct, windKph; };

struct WeatherRules {
  uint8_t coolDayPct, hotDayPct;
  uint8_t hotTempF, hotWindKph, hotOverrideF;
  uint8_t coolTempF, coolCloudPct, coolPrecipX10;
  uint8_t rainSkipMm;    // 0 = never skip for rain
  uint8_t freezeSkipF;   // 0 = never skip for frost
};

// scale is the percentage scheduled runs water at; 0 means skip them (see skip).
struct WeatherDecision { uint8_t scale; uint8_t skip; };

inline WeatherDecision decideWatering(const WeatherInputs& w, const WeatherRules& r) {
  // Skips come first. Frost before rain: watering into a freezing drip line can
  // split it, so that is the one to report when both apply.
  if (r.freezeSkipF && !isnan(w.minF) && w.minF <= (float)r.freezeSkipF)
    return {0, WSKIP_FREEZE};
  if (r.rainSkipMm && w.precipMm >= (float)r.rainSkipMm)
    return {0, WSKIP_RAIN};
  // A hot + windy day wins above all else. Otherwise actual rain always counts as
  // cool; cloud cover / low temp only count when not hot enough to override.
  bool hot      = (w.maxF > (float)r.hotTempF) && (w.windKph > (float)r.hotWindKph);
  bool rained   = (w.precipMm > r.coolPrecipX10 / 10.0f);
  bool override_= (w.maxF >= (float)r.hotOverrideF);
  bool cool     = !hot && (rained || (!override_ && ((w.maxF < (float)r.coolTempF) ||
                                                     (w.cloudPct > (float)r.coolCloudPct))));
  return {(uint8_t)(hot ? r.hotDayPct : (cool ? r.coolDayPct : 100)), WSKIP_NONE};
}

// A forecast stays in force for 24 hours. The daily fetch runs before the earliest
// program, so a fresh one always replaces it in time; if that fetch fails, the old
// one has aged past 24 h by the time the program fires and watering falls back to
// 100% rather than reusing yesterday's skip or scale.
#define WEATHER_VALID_SECS 86400L

inline bool weatherIsStale(time_t now, time_t lastFetch) {
  return lastFetch == 0 || (long)(now - lastFetch) >= WEATHER_VALID_SECS || now < lastFetch;
}

// ── Schedule ─────────────────────────────────────────────────────────────────

struct WateringProgram { bool enabled; uint8_t hour, minute, days; };

// Minute of the day (0..1439) of the earliest enabled program; the daily weather
// fetch is anchored two hours before it. Falls back to program 0 when none is on.
inline int earliestProgramMinute(const WateringProgram* progs, int nProgs) {
  int best = -1;
  for (int p = 0; p < nProgs; p++) {
    if (!progs[p].enabled) continue;
    int m = progs[p].hour * 60 + progs[p].minute;
    if (best < 0 || m < best) best = m;
  }
  return best >= 0 ? best : progs[0].hour * 60 + progs[0].minute;
}

// Start time of the next scheduled program run that would water at least one zone,
// or 0 if nothing is scheduled in the coming week. Uses the local time zone (TZ).
// Weather skips are not predicted: they are only known on the morning itself.
template <int NZ, int NP>
time_t nextScheduledRun(time_t now, const WateringProgram (&progs)[NP],
                        const uint16_t (&dur)[NZ][NP], const uint8_t (&zdays)[NZ][NP],
                        uint8_t zoneEnabledBits) {
  struct tm base{};
  localtime_r(&now, &base);
  for (int d = 0; d <= 7; d++) {
    time_t best = 0;
    for (int p = 0; p < NP; p++) {
      if (!progs[p].enabled) continue;
      struct tm t = base;
      t.tm_mday += d; t.tm_hour = progs[p].hour; t.tm_min = progs[p].minute; t.tm_sec = 0;
      t.tm_isdst = -1;
      time_t at = mktime(&t);   // normalises the month roll-over and sets tm_wday
      if (at <= now) continue;
      uint8_t dayBit = (uint8_t)(1 << t.tm_wday);
      if (!(progs[p].days & dayBit)) continue;
      bool waters = false;
      for (int z = 0; z < NZ && !waters; z++)
        waters = dur[z][p] > 0 && ((zoneEnabledBits >> z) & 1) && (zdays[z][p] & dayBit);
      if (waters && (best == 0 || at < best)) best = at;
    }
    if (best) return best;
  }
  return 0;
}
