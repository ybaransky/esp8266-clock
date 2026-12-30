#include "rtc_ds3231.h"

#include <Wire.h>

#include "hardware.h"
#include "log.h"

namespace {

constexpr uint8_t kRtcI2cAddress = Hardware::I2CAddress::DS3231;  // Probed to detect the chip on the bus.

// DS3231 registers 0x0E-0x12: control, status, aging offset, temperature.
constexpr uint8_t kControlRegister = 0x0E;       // First register of the health read.
constexpr uint8_t kHealthRegisterCount = 5;      // Control through temperature LSB.
constexpr uint8_t kControlBackupDisabled = 0x80; // EOSC: oscillator stops on battery when set.
constexpr uint8_t kControlSqwMask = 0x1C;        // INTCN and RS2:RS1; all clear selects 1 Hz.
constexpr uint8_t kStatusOscillatorStopped = 0x80;  // OSF.

// SQW edges advance the cache. RTC servicing owns the 30-second resync;
// diagnostic logging never changes time and never reads the chip.
constexpr uint8_t kSqwResyncSeconds = 30;
constexpr uint32_t kSqwStartupWarnMs = 3500;         // Grace period before a silent SQW is logged.
constexpr uint32_t kSqwHealthLogIntervalMs = 10000;  // Minimum spacing of SQW health warnings.
constexpr uint32_t kSqwPulseStaleMs = 3000;          // Pulse age at which SQW counts as missing.

// The only state shared with the ISR, and the only file-static state left in
// this module. It is genuinely singleton - there is one SQW pin - and keeping
// it out of the object means the IRAM_ATTR handler writes three fixed
// addresses instead of dereferencing an instance pointer.
struct SqwIsrCounters {
  volatile uint32_t pendingPulseCount = 0;  // Incremented by the ISR, consumed in loop.
  volatile uint32_t lifetimePulseCount = 0;  // Lifetime ISR pulses (diagnostics).
  volatile uint32_t edgeAtMs = 0;  // millis() stamped in the ISR at the last rising edge.
};
SqwIsrCounters isrCounters;  // Written by the SQW ISR, drained by consumeSqwPulse().

// The instance the log timestamp provider reads from. There is exactly one
// RtcService, owned by ClockApplication; this is how a plain function pointer
// reaches it.
RtcService* loggingInstance = nullptr;

void IRAM_ATTR onRtcSqwPulse() {
  // The edge marks the instant the RTC second increments; capturing millis()
  // here (rather than when loop() consumes the pulse) keeps the phase
  // reference free of loop-servicing latency. millis() is ISR-safe.
  isrCounters.edgeAtMs = millis();
  isrCounters.pendingPulseCount++;
  isrCounters.lifetimePulseCount++;
}

uint32_t lifetimePulseCount() {
  noInterrupts();
  const uint32_t count = isrCounters.lifetimePulseCount;
  interrupts();
  return count;
}

bool isLikelyInvalidTime(const DateTime& now) {
  return (now.year() < 2020) || (now.year() > 2099);
}

void logRtcTime(const char* label, const DateTime& timeValue) {
  LOG_PRINTF("%s %04d-%02d-%02d %02d:%02d:%02d",
             label,
             timeValue.year(), timeValue.month(), timeValue.day(),
             timeValue.hour(), timeValue.minute(), timeValue.second());
}

void warnIfSqwSharesInternalLed() {
  if (Hardware::Pins::RTC_SQW != Hardware::Pins::INTERNAL_LED) return;
  LOG_PRINTF("WARNING: SQW shares GPIO%u with INTERNAL_LED; DS3231 SQW may blink the onboard LED",
             Hardware::Pins::RTC_SQW);
}

}  // namespace

// -----------------------------------------------------------------------------
// RtcService - hardware
// -----------------------------------------------------------------------------

void RtcService::setError(const char* text) {
  strlcpy(m_status.error, text, sizeof(m_status.error));
}

bool RtcService::probeAddress() {
  Wire.beginTransmission(kRtcI2cAddress);
  return Wire.endTransmission() == 0;
}

bool RtcService::begin() {
  m_status = RtcStatus{};
  logSetTimeProvider(nullptr);
  loggingInstance = this;

  if (!probeAddress()) {
    setError("DS3231 not found on I2C address 0x68");
    LOG_PRINTLN("ERROR: DS3231 not detected");
    return false;
  }

  if (!m_rtc.begin()) {
    setError("rtc.begin() failed");
    LOG_PRINTLN("ERROR: rtc.begin() failed");
    return false;
  }

  m_status.present = true;

  // Seed the cache from this read before installing the log provider, so boot
  // lines carry a real timestamp even though the provider itself never reads
  // the chip. beginSqwProcessing() re-seeds once the pulse train starts.
  const DateTime now = m_rtc.now();
  setCachedUtc(now);
  // Provisionally trusted: a chip answered and we have its time. The two checks
  // below are the ones that can withdraw that, so this must be set before them.
  m_status.timeTrusted = true;
  logSetTimeProvider(&RtcService::logTimeProvider);
  logRtcTime("Current RTC time (UTC):", now);

  recoverIfPowerWasLost();
  flagInvalidTimeIfNeeded();
  configureSquareWaveOutput();

  LOG_PRINTLN("DS3231 initialized, SQW output set to 1Hz");
  return true;
}

void RtcService::adjustWithLog(const DateTime& newTime, const char* reason) {
  const DateTime oldTime = m_rtc.now();
  LOG_PRINTF("Adjusting time (%s)", reason);
  logRtcTime("Old (UTC):", oldTime);

  m_rtc.adjust(newTime);

  const DateTime updatedTime = m_rtc.now();
  logRtcTime("New (UTC):", updatedTime);
  // Keep the cache coherent with the chip we just moved, so the next log line
  // does not report the pre-adjustment second.
  setCachedUtc(updatedTime);
}

void RtcService::recoverIfPowerWasLost() {
  if (!m_rtc.lostPower()) return;

  m_status.powerLost = true;
  m_status.lowBattery = true;
  LOG_PRINTLN("WARNING: RTC lost power (possible low/dead backup battery)");

  // Set a known-valid time once to clear the DS3231 OSF/lostPower condition.
  adjustWithLog(DateTime(F(__DATE__), F(__TIME__)), "lost power recovery");
  // lowBattery stays set so LO BAT shows until setUtc() (browser or NTP sync)
  // clears it; otherwise the wrong time would display silently. powerLost stays
  // set until restart, so /rtc can still report the failure after a sync.
  // The chip now holds the firmware build date (a local time, read as UTC),
  // which is in range and therefore passes flagInvalidTimeIfNeeded(), but it is
  // a placeholder rather than a reading. Nothing may persist it as a timestamp
  // until a real sync arrives.
  m_status.timeTrusted = false;
  LOG_PRINTLN("INFO: RTC reset to build time to clear lost-power flag");
}

void RtcService::flagInvalidTimeIfNeeded() {
  const DateTime now = m_rtc.now();
  if (!isLikelyInvalidTime(now)) return;

  m_status.lowBattery = true;
  m_status.timeTrusted = false;
  LOG_PRINTF("WARNING: RTC time looks invalid: %04d-%02d-%02d %02d:%02d:%02d",
             now.year(), now.month(), now.day(),
             now.hour(), now.minute(), now.second());
}

void RtcService::configureSquareWaveOutput() {
  m_rtc.disable32K();
  m_rtc.writeSqwPinMode(DS3231_SquareWave1Hz);
  m_status.sqwConfigured = true;
}

RtcHealth RtcService::readHealth() {
  RtcHealth health;
  noInterrupts();
  health.pulseCount = isrCounters.lifetimePulseCount;
  health.uptimeMs = millis();
  interrupts();

  Wire.beginTransmission(kRtcI2cAddress);
  Wire.write(kControlRegister);
  if (Wire.endTransmission() != 0) return health;
  if (Wire.requestFrom(kRtcI2cAddress, kHealthRegisterCount) != kHealthRegisterCount) return health;
  const uint8_t control = Wire.read();
  const uint8_t status = Wire.read();
  Wire.read();  // Aging offset: not reported.
  const int8_t temperatureWhole = static_cast<int8_t>(Wire.read());
  const uint8_t temperatureQuarters = Wire.read() >> 6;

  health.responding = true;
  health.oscillatorStopped = (status & kStatusOscillatorStopped) != 0;
  health.backupEnabled = (control & kControlBackupDisabled) == 0;
  health.sqwEnabled = (control & kControlSqwMask) == 0;
  health.temperatureC = temperatureWhole + (temperatureQuarters * 0.25f);
  health.utc = getUtcNow();
  return health;
}

DateTime RtcService::liveUtc() {
  return m_status.present ? m_rtc.now() : DateTime(2000, 1, 1, 0, 0, 0);
}

DateTime RtcService::getNow() {
  return DateTime(localFromUtc(m_zone, liveUtc().unixtime()));
}

uint32_t RtcService::getUtcNow() {
  return liveUtc().unixtime();
}

void RtcService::setCachedUtc(const DateTime& utc) {
  m_cachedUtc = utc;
  m_cachedLocal = DateTime(localFromUtc(m_zone, utc.unixtime()));
  m_cachedNowSynced = true;
}

void RtcService::setTimeZone(const TimeZoneRule& zone) {
  m_zone = zone;
  if (m_cachedNowSynced) setCachedUtc(m_cachedUtc);
}

void RtcService::setUtc(uint32_t utc, const char* reason) {
  const DateTime timeValue(utc);
  if (!m_status.present) {
    LOG_PRINTLN("RTC time sync skipped: DS3231 not initialized");
    return;
  }

  adjustWithLog(timeValue, reason);
  m_status.lowBattery = false;
  // An explicit sync is the authoritative source; it is what clears a build-date
  // placeholder installed by lost-power recovery.
  m_status.timeTrusted = true;

  noInterrupts();
  isrCounters.pendingPulseCount = 0;
  interrupts();
  setCachedUtc(timeValue);
  m_resyncOnNextPulse = true;
  m_sawPulse = false;
  m_processingStartedAtMs = millis();
}

// -----------------------------------------------------------------------------
// RtcService - logging
// -----------------------------------------------------------------------------

// Reads only the software cache. Before begin() seeds it (or if no instance is
// registered) this returns false and the logger prints its "--:--:--"
// placeholder, which is strictly better than a bus transaction per log line.
bool RtcService::logTimeProvider(char* buffer, size_t bufferSize) {
  if ((buffer == nullptr) || (bufferSize == 0)) return false;
  const RtcService* self = loggingInstance;
  if ((self == nullptr) || !self->m_status.present || !self->m_cachedNowSynced) {
    return false;
  }

  const DateTime now = self->m_cachedLocal;
  snprintf(buffer, bufferSize, "%02d:%02d:%02d",
           now.hour(), now.minute(), now.second());
  return true;
}

// -----------------------------------------------------------------------------
// RtcService - SQW processing
// -----------------------------------------------------------------------------

bool RtcService::sqwPulseIsFresh() const {
  if (!m_processingStarted) return false;
  const uint32_t lastEventMs = m_sawPulse ? m_lastPulseAtMs : m_processingStartedAtMs;
  return (millis() - lastEventMs) < kSqwPulseStaleMs;
}

void RtcService::logSqwHealthIfNeeded(uint32_t nowMs) {
  if (!m_processingStarted) return;

  const uint32_t referenceMs = m_sawPulse ? m_lastPulseAtMs : m_processingStartedAtMs;
  if ((nowMs - referenceMs) < kSqwStartupWarnMs) return;
  if ((nowMs - m_lastHealthLogMs) < kSqwHealthLogIntervalMs) return;

  m_lastHealthLogMs = nowMs;
  LOG_PRINTF("SQW health: no pulse on GPIO%u for %lu ms, pin=%s, isrCount=%lu",
             Hardware::Pins::RTC_SQW,
             static_cast<unsigned long>(nowMs - referenceMs),
             digitalRead(Hardware::Pins::RTC_SQW) == HIGH ? "HIGH" : "LOW",
             static_cast<unsigned long>(lifetimePulseCount()));
}

void RtcService::beginSqwProcessing() {
  warnIfSqwSharesInternalLed();
  pinMode(Hardware::Pins::RTC_SQW, INPUT_PULLUP);
  const int initialLevel = digitalRead(Hardware::Pins::RTC_SQW);
  m_processingStartedAtMs = millis();
  m_lastPulseAtMs = m_processingStartedAtMs;
  m_lastAcceptedPulseAtMs = 0;
  m_lastHealthLogMs = 0;
  m_sawPulse = false;
  m_processingStarted = true;
  m_resyncOnNextPulse = true;
  noInterrupts();
  isrCounters.pendingPulseCount = 0;
  isrCounters.lifetimePulseCount = 0;
  interrupts();

  setCachedUtc(m_rtc.now());

  const int interruptNumber = digitalPinToInterrupt(Hardware::Pins::RTC_SQW);
  if (interruptNumber == NOT_AN_INTERRUPT) {
    LOG_PRINTF("WARNING: GPIO%u does not support attachInterrupt; SQW pulse tracking disabled",
               Hardware::Pins::RTC_SQW);
    return;
  }

  attachInterrupt(interruptNumber, onRtcSqwPulse, RISING);
  LOG_PRINTF("SQW interrupt attached on GPIO%u interrupt=%d (RISING, INPUT_PULLUP, initial=%s)",
             Hardware::Pins::RTC_SQW,
             interruptNumber,
             initialLevel == HIGH ? "HIGH" : "LOW");
}

bool RtcService::consumeSqwPulse(RtcTick& tick) {
  noInterrupts();
  const uint32_t count = isrCounters.pendingPulseCount;
  const uint32_t edgeMs = isrCounters.edgeAtMs;
  isrCounters.pendingPulseCount = 0;
  interrupts();
  const uint32_t nowMs = millis();
  if (count == 0) {
    logSqwHealthIfNeeded(nowMs);
    return false;
  }
  if ((nowMs - edgeMs) >= kSqwPulseStaleMs) {
    // A queued but stale edge cannot supply the phase of the current second.
    m_resyncOnNextPulse = true;
    logSqwHealthIfNeeded(nowMs);
    return false;
  }
  // Reject impossible edges without treating them as elapsed RTC seconds.
  if (m_sawPulse && ((edgeMs - m_lastAcceptedPulseAtMs) < 500UL)) return false;

  bool discontinuity = m_resyncOnNextPulse || !m_sawPulse || (count > 1) ||
      (m_sawPulse && ((edgeMs - m_lastAcceptedPulseAtMs) > 1500UL));
  const DateTime expected(m_cachedUtc.unixtime() + 1);
  DateTime current = expected;
  if (discontinuity || ((expected.second() % kSqwResyncSeconds) == 0)) {
    current = m_rtc.now();
    // If an edge arrived during I2C, the read may straddle two seconds. Leave
    // that new pulse queued and resync on the next loop instead of guessing.
    noInterrupts();
    const bool edgeChanged = isrCounters.edgeAtMs != edgeMs;
    interrupts();
    if (edgeChanged) {
      m_resyncOnNextPulse = true;
      return false;
    }
    discontinuity = discontinuity || (current.unixtime() != expected.unixtime());
  }
  setCachedUtc(current);
  m_resyncOnNextPulse = false;
  m_sawPulse = true;
  m_lastPulseAtMs = edgeMs;
  m_lastAcceptedPulseAtMs = edgeMs;
  tick = {m_cachedLocal, current.unixtime(), edgeMs, discontinuity};
  if (discontinuity) {
    LOG_PRINTF("RTC resynced: pulses=%lu; past announcements suppressed",
               static_cast<unsigned long>(count));
  }
  return true;
}

bool RtcService::isHealthy() const {
  if (!m_status.present) return false;
  if (!m_processingStarted) return true;
  return sqwPulseIsFresh();
}

// Second-resolution time backed by the SQW-advanced cache, avoiding an I2C
// transaction on the hot display-render path. Falls back to a live read
// whenever the cache can't be trusted: before beginSqwProcessing() has run, or
// if the SQW pulse has gone stale.
DateTime RtcService::getNowCached() {
  // getNow() also handles failed initialization, when RTClib has no I2C device.
  if (!m_status.present || !m_cachedNowSynced || !sqwPulseIsFresh()) return getNow();
  return m_cachedLocal;
}

uint32_t RtcService::getUtcCached() {
  if (!m_status.present || !m_cachedNowSynced || !sqwPulseIsFresh()) return getUtcNow();
  return m_cachedUtc.unixtime();
}

// Phase-locked "how far into the current RTC second are we": elapsed millis
// since the last accepted SQW edge. Clamped to 999 because consecutive edges
// won't land exactly 1000 millis() ticks apart (timer jitter, crystal drift) -
// just before the next edge the raw value can read 1000+, and clamping parks
// the tenths digit at 9 instead of wrapping to 0 early. Falls back to the
// millis() phase when the SQW pulse can't be trusted, matching
// getNowCached()'s degradation.
uint32_t RtcService::msIntoSecond(uint32_t nowMs) const {
  if (!m_sawPulse || !sqwPulseIsFresh()) return nowMs % 1000UL;
  const uint32_t elapsed = nowMs - m_lastAcceptedPulseAtMs;
  return elapsed > 999UL ? 999UL : elapsed;
}
