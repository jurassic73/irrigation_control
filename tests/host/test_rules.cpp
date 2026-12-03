// Desktop unit tests for src/rules.h (no Arduino, no board needed).
// Run: tests/host/run.sh
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include "rules.h"

static int failures = 0, checks = 0;
#define CHECK_EQ(a, b) do { checks++; long long _a = (long long)(a), _b = (long long)(b); \
  if (_a != _b) { failures++; std::printf("FAIL %s:%d  %s == %lld, expected %lld\n", \
                  __FILE__, __LINE__, #a, _a, _b); } } while (0)

// The settings on the device on 2026-12-02 (hot wind 5 kph as found), skips at defaults.
static WeatherRules deviceRules() {
  WeatherRules r{};
  r.coolDayPct = 50; r.hotDayPct = 150;
  r.hotTempF = 85; r.hotWindKph = 5; r.hotOverrideF = 85;
  r.coolTempF = 65; r.coolCloudPct = 80; r.coolPrecipX10 = 25;
  r.rainSkipMm = 10; r.freezeSkipF = 35;
  return r;
}

static void testDecide() {
  WeatherRules r = deviceRules();
  // 2026-11-29 from the device's weather log: 51.6 °F, 25.2 mm, 100% cloud. It watered
  // at 50% then; with a 10 mm rain skip it must not water at all.
  WeatherDecision d = decideWatering({51.6f, 44.0f, 25.2f, 100, 12}, r);
  CHECK_EQ(d.scale, 0); CHECK_EQ(d.skip, WSKIP_RAIN);
  // Same day with the rain skip off: back to the old behaviour, a 50% cool day.
  WeatherRules noSkip = r; noSkip.rainSkipMm = 0;
  d = decideWatering({51.6f, 44.0f, 25.2f, 100, 12}, noSkip);
  CHECK_EQ(d.scale, 50); CHECK_EQ(d.skip, WSKIP_NONE);
  // 2026-12-02: 46.6 °F, dry, 60% cloud: cool by temperature, no skip.
  d = decideWatering({46.6f, 38.0f, 0.0f, 60, 8}, r);
  CHECK_EQ(d.scale, 50); CHECK_EQ(d.skip, WSKIP_NONE);
  // A frosty morning: low 31 °F.
  d = decideWatering({44.0f, 31.0f, 0.0f, 10, 5}, r);
  CHECK_EQ(d.scale, 0); CHECK_EQ(d.skip, WSKIP_FREEZE);
  // Exactly at the frost limit counts; one degree above does not.
  CHECK_EQ(decideWatering({44.0f, 35.0f, 0.0f, 10, 5}, r).skip, WSKIP_FREEZE);
  CHECK_EQ(decideWatering({44.0f, 36.0f, 0.0f, 10, 5}, r).skip, WSKIP_NONE);
  // Frost and heavy rain together report frost.
  CHECK_EQ(decideWatering({40.0f, 30.0f, 20.0f, 100, 5}, r).skip, WSKIP_FREEZE);
  // Unknown low (old forecast without one) never causes a frost skip.
  CHECK_EQ(decideWatering({44.0f, NAN, 0.0f, 10, 5}, r).skip, WSKIP_NONE);
  // Frost check off.
  WeatherRules noFrost = r; noFrost.freezeSkipF = 0;
  CHECK_EQ(decideWatering({44.0f, 20.0f, 0.0f, 10, 5}, noFrost).skip, WSKIP_NONE);
  // Rain at exactly the limit skips; just under it is a cool day.
  CHECK_EQ(decideWatering({70.0f, 55.0f, 10.0f, 50, 5}, r).skip, WSKIP_RAIN);
  d = decideWatering({70.0f, 55.0f, 9.9f, 50, 5}, r);
  CHECK_EQ(d.skip, WSKIP_NONE); CHECK_EQ(d.scale, 50);
  // Hot and windy: 150%.
  d = decideWatering({92.0f, 60.0f, 0.0f, 0, 20}, r);
  CHECK_EQ(d.scale, 150);
  // Plain mild day: 100%.
  CHECK_EQ(decideWatering({72.0f, 50.0f, 0.0f, 30, 3}, r).scale, 100);
  // Rain skip beats a hot, windy day.
  CHECK_EQ(decideWatering({92.0f, 60.0f, 12.0f, 90, 30}, r).skip, WSKIP_RAIN);
  CHECK_EQ(std::string_view(skipName(WSKIP_RAIN)) == "rain", true);
  CHECK_EQ(std::string_view(skipName(WSKIP_FREEZE)) == "freeze", true);
  CHECK_EQ(std::string_view(skipName(WSKIP_NONE)) == "none", true);
}

static void testStale() {
  const time_t now = 1796275697;  // 2026-12-02 21:28 PST
  CHECK_EQ(weatherIsStale(now, 0), true);
  CHECK_EQ(weatherIsStale(now, now - 3600), false);
  CHECK_EQ(weatherIsStale(now, now - 86399), false);
  CHECK_EQ(weatherIsStale(now, now - 86400), true);
  CHECK_EQ(weatherIsStale(now, now + 60), true);   // fetch "in the future": clock jumped
}

static void testEarliest() {
  WateringProgram both[2] = {{true, 4, 30, 0x7F}, {true, 15, 30, 0x7F}};
  CHECK_EQ(earliestProgramMinute(both, 2), 4 * 60 + 30);
  WateringProgram pmOnly[2] = {{false, 4, 30, 0x7F}, {true, 15, 30, 0x7F}};
  CHECK_EQ(earliestProgramMinute(pmOnly, 2), 15 * 60 + 30);
  WateringProgram none[2] = {{false, 6, 0, 0x7F}, {false, 15, 30, 0x7F}};
  CHECK_EQ(earliestProgramMinute(none, 2), 6 * 60);
}

static void testNextRun() {
  setenv("TZ", "PST8PDT,M3.2.0,M11.1.0", 1); tzset();
  // The device's configuration on 2026-12-02 21:28 PST: Morning 04:30 every day,
  // Afternoon off; only zone 4 (index 3) on, 30 s, Mon/Wed/Fri (mask 42).
  WateringProgram progs[2] = {{true, 4, 30, 127}, {false, 15, 30, 127}};
  uint16_t dur[5][2]   = {{90, 75}, {45, 0}, {60, 0}, {30, 0}, {0, 0}};
  uint8_t  zdays[5][2] = {{127, 127}, {85, 127}, {42, 127}, {42, 127}, {127, 127}};
  const time_t now = 1796275697;
  // Thursday has no enabled zone, so the next run is Friday 2026-12-04 04:30 PST.
  CHECK_EQ(nextScheduledRun(now, progs, dur, zdays, 0x08), 1796387400);
  // With zone 1 on as well (every day), it is Thursday 04:30.
  CHECK_EQ(nextScheduledRun(now, progs, dur, zdays, 0x09), 1796301000);
  // Every zone off: nothing scheduled.
  CHECK_EQ(nextScheduledRun(now, progs, dur, zdays, 0x00), 0);
  // Program days exclude every day: nothing scheduled.
  WateringProgram noDays[2] = {{true, 4, 30, 0}, {false, 15, 30, 127}};
  CHECK_EQ(nextScheduledRun(now, noDays, dur, zdays, 0x1F), 0);
  // Across the spring DST change: Sat 2026-03-07 21:00 PST -> Sun 04:30 PDT.
  CHECK_EQ(nextScheduledRun(1772946000, progs, dur, zdays, 0x01), 1772969400);
  // The afternoon program comes first when it is on and sooner (zone 1 runs both).
  WateringProgram twice[2] = {{true, 4, 30, 127}, {true, 15, 30, 127}};
  const time_t morning = 1796301000 + 3600;   // Thu 05:30
  CHECK_EQ(nextScheduledRun(morning, twice, dur, zdays, 0x01), 1796301000 + 11 * 3600);
}

int main() {
  testDecide();
  testStale();
  testEarliest();
  testNextRun();
  std::printf("%d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
