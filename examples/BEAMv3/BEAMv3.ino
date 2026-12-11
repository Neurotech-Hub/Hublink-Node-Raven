// BEAMv3 — Raven hardware BEAM-style motion logger (ULP on PIN_AUX_GPIO1 + SD CSV).
//
// meta.json schema matches legacy Hublink-BEAM README (beam.*, device.*, hublink.*).
//
// Power-on: init → meta → battery LED indicator → preflight (sync 120 s, editor 10 s if
// hublink.disable+USB, or skip if disabled without USB; same LED cycle on active paths) →
// BOOT wait (light-sleep chirp, 5 min timeout → shelf mode) → logging → periodic sync → sleep.
// 'e' meta editor: USB only, during preflight off-slots (sync path) or editor window (disabled).
// BOOT: ISR press+release during preflight/sync; chirp wait uses GPIO wake + poll for release.
// Logging path: 3 quick LED blinks before deep sleep (not after shelf-mode timeout).
//
// Requires Neurotech-Hub Hublink library (NimBLE). Board: Tools → Bluetooth → NimBLE.

#include <ArduinoJson.h>
#include <Hublink.h>
#include <HublinkNodeRaven.h>
#include <algorithm>
#include <driver/gpio.h>
#include <esp_mac.h>
#include <esp_sleep.h>

// --- meta.json defaults (overridden when keys present) ---
static constexpr uint32_t kDefaultLogEveryMinutes = 1;
static constexpr bool kDefaultNewFileOnBoot = false;
static constexpr uint32_t kDefaultInactivityPeriodSeconds = 40;
static constexpr char kDefaultDeviceId[] = "001";
static constexpr char kLibraryVersion[] = "3.0.6";

static constexpr uint32_t kUsbSerialSettleMs = 2000;
static constexpr uint32_t kErrorBlinkMs = 200;
static constexpr uint32_t kBootIndicatorHoldMs = 2000;
static constexpr uint32_t kBootIndicatorOffMs = 2000;
static constexpr uint32_t kBootBatteryBlinkOnMs = 50;
static constexpr uint32_t kBootBatteryBlinkGapMs = 500;
static constexpr uint32_t kBootHublinkSyncSeconds = 3;
static constexpr uint32_t kBootHublinkOffDelayMs = 3000;
static constexpr uint32_t kBootHublinkMaxSeconds = 120;
static constexpr uint32_t kBootEditorWindowSeconds = 10;
static constexpr uint32_t kBootWaitTimeoutMs = 5U * 60U * 1000U;
static constexpr uint32_t kBootChirpLightSleepMs = 950;
static constexpr uint32_t kBootChirpBlinkMs = 50;
static constexpr uint32_t kBootReleasePollMs = 10;
static constexpr uint32_t kBootReleaseDebounceMs = 50;
static constexpr uint32_t kPreSleepBlinkHalfMs = 50;
static constexpr float kMinBatteryVolts = 3.6f;

raven::HublinkNode node;
raven::MetaConfigEditor metaEditor;
Hublink hublink(raven::PIN_SD_CS);

RTC_DATA_ATTR uint32_t gSleepStartUnix = 0;

static uint32_t gLogEveryMinutes = kDefaultLogEveryMinutes;
static bool gNewFileOnBoot = kDefaultNewFileOnBoot;
static uint32_t gInactivityPeriodSeconds = kDefaultInactivityPeriodSeconds;
static String gDeviceId = kDefaultDeviceId;
// Read from meta; used when logging-loop Hublink sync is enabled (runHublinkSyncWindow).
static uint32_t gSyncEveryMinutes = 3;
static uint32_t gSyncForSeconds = 30;
static uint32_t gRandomizeAlarmMinutes = 0;
static bool gHublinkDisable = false;

static String gActiveLogPath;

/// RTC-backed sync cadence (Hublink-BEAM alarm() semantics).
static RTC_DATA_ATTR uint32_t gSyncAlarmStartUnix = 0;
static RTC_DATA_ATTR uint16_t gSyncAlarmIntervalMinutes = 0;

/// Set in BOOT GPIO ISR on press then release (active LOW). Never read during hublink.sync().
static volatile bool gBootSeenPress = false;
static volatile bool gBootProceed = false;

enum class BootPreflightMode : uint8_t
{
  Skip,
  EditorWindow,
  SyncLoop,
};

struct BootPreflightConfig
{
  BootPreflightMode mode;
  uint32_t budgetMs;
  bool pollEditor;
};

static void IRAM_ATTR onBootButtonIsr()
{
  if (digitalRead(raven::PIN_BOOT_BUTTON) == LOW)
  {
    gBootSeenPress = true;
  }
  else if (gBootSeenPress)
  {
    gBootProceed = true;
  }
}

static void attachBootButtonIsr()
{
  pinMode(raven::PIN_BOOT_BUTTON, INPUT_PULLUP);
  gBootSeenPress = false;
  gBootProceed = false;
  attachInterrupt(digitalPinToInterrupt(raven::PIN_BOOT_BUTTON), onBootButtonIsr, CHANGE);
}

static void detachBootButtonIsr()
{
  detachInterrupt(digitalPinToInterrupt(raven::PIN_BOOT_BUTTON));
  gBootSeenPress = false;
  gBootProceed = false;
}

/// Block until BOOT is not held (active LOW). Safe to call with ISR detached.
static void ensureBootButtonReleased()
{
  pinMode(raven::PIN_BOOT_BUTTON, INPUT_PULLUP);
  while (digitalRead(raven::PIN_BOOT_BUTTON) == LOW)
  {
    delay(kBootReleasePollMs);
  }
  delay(kBootReleaseDebounceMs);
}

static void applyMetaFromDoc(const JsonDocument &doc)
{
  long v = 0;
  if (raven::metaGetLong(doc, String("beam.log_every_minutes"), v) && v > 0)
  {
    gLogEveryMinutes = static_cast<uint32_t>(v);
  }
  bool b = false;
  if (raven::metaGetBool(doc, String("beam.new_file_on_boot"), b))
  {
    gNewFileOnBoot = b;
  }
  if (raven::metaGetLong(doc, String("beam.inactivity_period_seconds"), v) && v > 0)
  {
    gInactivityPeriodSeconds = static_cast<uint32_t>(v);
  }
  if (raven::metaGetLong(doc, String("beam.sync_every_minutes"), v) && v > 0)
  {
    gSyncEveryMinutes = static_cast<uint32_t>(v);
  }
  if (raven::metaGetLong(doc, String("beam.sync_for_seconds"), v) && v > 0)
  {
    gSyncForSeconds = static_cast<uint32_t>(v);
  }
  if (raven::metaGetLong(doc, String("beam.randomize_alarm_minutes"), v) && v >= 0)
  {
    gRandomizeAlarmMinutes = static_cast<uint32_t>(v);
  }
  String id;
  if (raven::metaGetString(doc, String("device.id"), id) && id.length() > 0)
  {
    gDeviceId = id;
  }
  if (raven::metaGetBool(doc, String("hublink.disable"), b))
  {
    gHublinkDisable = b;
  }
}

static bool reloadMetaFromSd()
{
  StaticJsonDocument<2048> metaDoc;
  if (!raven::loadMetaJson(node.sd(), metaDoc, "/meta.json", &Serial))
  {
    Serial.println(F("BEAMv3: /meta.json missing or invalid"));
    return false;
  }
  applyMetaFromDoc(metaDoc);
  return true;
}

static void errorBlinkForever()
{
  pinMode(raven::PIN_LED_GREEN, OUTPUT);
  pinMode(raven::PIN_LED_BLUE, OUTPUT);
  bool greenOn = true;
  while (true)
  {
    digitalWrite(raven::PIN_LED_GREEN, greenOn ? HIGH : LOW);
    digitalWrite(raven::PIN_LED_BLUE, greenOn ? LOW : HIGH);
    greenOn = !greenOn;
    delay(kErrorBlinkMs);
  }
}

static bool checkMinBatteryVoltage()
{
  if (node.readUsbSense())
  {
    return true;
  }

  const raven::BatteryReading batt = node.powerGauge().readSample();
  if (batt.status != raven::ServiceStatus::Ok || !batt.hasCellReading)
  {
    Serial.println(F("BEAMv3: battery voltage unavailable (skip min-voltage gate)"));
    return true;
  }
  if (batt.voltageV < kMinBatteryVolts)
  {
    Serial.print(F("BEAMv3: battery below minimum: "));
    Serial.print(batt.voltageV, 3);
    Serial.print(F(" V (need >= "));
    Serial.print(kMinBatteryVolts, 1);
    Serial.println(F(" V)"));
    return false;
  }
  return true;
}

static bool initBeamPreEditor()
{
  node.beginHardware();
  node.setI2CPowerEnabled(true);
  if (!node.beginI2C())
  {
    Serial.println(F("BEAMv3: beginI2C failed"));
    return false;
  }
  node.rtc().begin();
  node.powerGauge().begin();
  if (!checkMinBatteryVoltage())
  {
    return false;
  }
  node.light().begin();
  node.environment().begin();
  if (!node.sd().begin() || node.sd().cardType() == CARD_NONE)
  {
    Serial.println(F("BEAMv3: SD mount failed"));
    return false;
  }
  return true;
}

static bool finalizeBeamCoreAfterMeta()
{
  if (!reloadMetaFromSd())
  {
    return false;
  }

  const raven::RtcReading rtc = node.rtc().readSample();
  if (rtc.status != raven::ServiceStatus::Ok || !rtc.now.isValid())
  {
    Serial.println(F("BEAMv3: RTC not valid"));
    return false;
  }

  Serial.println(F("BEAMv3: init OK"));
  Serial.printf("  device_id=%s log_every_minutes=%lu inactivity_period_s=%lu new_file_on_boot=%s\n",
                gDeviceId.c_str(), static_cast<unsigned long>(gLogEveryMinutes),
                static_cast<unsigned long>(gInactivityPeriodSeconds),
                gNewFileOnBoot ? "true" : "false");
  Serial.printf("  sync_every_minutes=%lu sync_for_seconds=%lu hublink.disable=%s\n",
                static_cast<unsigned long>(gSyncEveryMinutes),
                static_cast<unsigned long>(gSyncForSeconds),
                gHublinkDisable ? "true" : "false");
  return true;
}

static bool initBeamLogging()
{
  // Sensors and SD were already initialized in initBeamPreEditor (MetaConfigEditorHold path).
  Serial.println(F("BEAMv3: logging init"));
  Serial.flush();
  raven::maybeAutomaticVoltageSafeguard(node, true);
  return true;
}

static void setStatusLeds(bool on)
{
  digitalWrite(raven::PIN_LED_GREEN, on ? HIGH : LOW);
  digitalWrite(raven::PIN_LED_BLUE, on ? HIGH : LOW);
}

static void blinkStatusLedsNTimes(uint8_t count, uint32_t halfPeriodMs)
{
  pinMode(raven::PIN_LED_GREEN, OUTPUT);
  pinMode(raven::PIN_LED_BLUE, OUTPUT);
  setStatusLeds(false);
  for (uint8_t i = 0; i < count; ++i)
  {
    delay(halfPeriodMs);
    setStatusLeds(true);
    delay(halfPeriodMs);
    setStatusLeds(false);
  }
}

static void onTimestampReceived(uint32_t timestamp)
{
  node.rtc().adjust(DateTime(timestamp));
}

static bool beginHublinkForBeam()
{
  const String advName = String(F("BEAM")) + gDeviceId;
  if (!hublink.begin(advName))
  {
    Serial.println(F("BEAMv3: hublink.begin failed"));
    return false;
  }
  hublink.setTimestampCallback(onTimestampReceived);
  return true;
}

/// Push fresh battery level into Hublink before every sync (node characteristic JSON).
static void updateHublinkBatteryLevel()
{
  const bool usbPresent = node.readUsbSense();
  const raven::BatteryReading battery = node.powerGauge().readSample();

  if (battery.status == raven::ServiceStatus::Ok && battery.hasCellReading &&
      battery.stateOfChargePct > 0.0f)
  {
    const int batteryPct = static_cast<int>(battery.stateOfChargePct + 0.5f);
    hublink.setBatteryLevel(static_cast<uint8_t>(constrain(batteryPct, 0, 100)));
    Serial.print(F("BEAMv3: setBatteryLevel from gauge="));
    Serial.println(batteryPct);
  }
  else if (usbPresent)
  {
    hublink.setBatteryLevel(100);
    Serial.println(F("BEAMv3: setBatteryLevel fallback=100 (USB present)"));
  }
  else
  {
    hublink.setBatteryLevel(0);
    Serial.println(F("BEAMv3: setBatteryLevel fallback=0 (no USB / no valid gauge)"));
  }
}

/// Battery refresh + sync — boot gate and logging-loop sync windows.
static bool runHublinkSyncWindow(uint32_t syncForSeconds)
{
  updateHublinkBatteryLevel();
  return hublink.sync(syncForSeconds);
}

static uint32_t currentUnixTime()
{
  const raven::RtcReading rtc = node.rtc().readSample();
  if (rtc.status == raven::ServiceStatus::Ok && rtc.now.isValid())
  {
    return rtc.now.unixtime();
  }
  return 0;
}

/// Spread wake times across devices (Hublink-BEAM randomize_alarm_minutes).
static void applyRandomWakeDelay()
{
  if (gRandomizeAlarmMinutes == 0)
  {
    return;
  }

  uint8_t mac[6] = {};
  esp_read_mac(mac, ESP_MAC_BT);
  uint32_t hash = 0;
  for (int i = 0; i < 6; ++i)
  {
    hash = hash * 31U + mac[i];
  }

  const uint32_t maxDelaySeconds =
      static_cast<uint32_t>(gRandomizeAlarmMinutes) * 2U * 60U + 1U;
  const uint32_t delaySeconds = hash % maxDelaySeconds;
  Serial.printf("BEAMv3: random wake delay %lu s (%.1f min)\n",
                static_cast<unsigned long>(delaySeconds), delaySeconds / 60.0);
  delay(delaySeconds * 1000UL);
}

/// Returns true when beam.sync_every_minutes interval has elapsed (legacy Hublink-BEAM alarm()).
static bool syncAlarmDue(uint16_t minutes)
{
  const uint32_t currentTime = currentUnixTime();
  if (currentTime == 0)
  {
    Serial.println(F("BEAMv3: sync alarm skipped — RTC invalid"));
    return false;
  }

  if (minutes > 0)
  {
    if (gSyncAlarmStartUnix == 0)
    {
      gSyncAlarmIntervalMinutes = minutes;
      gSyncAlarmStartUnix = currentTime;
      Serial.printf("BEAMv3: sync alarm armed — every %u min from unix %lu\n",
                    static_cast<unsigned>(minutes),
                    static_cast<unsigned long>(gSyncAlarmStartUnix));
      return false;
    }
    if (gSyncAlarmIntervalMinutes != minutes)
    {
      gSyncAlarmIntervalMinutes = minutes;
      Serial.printf("BEAMv3: sync alarm interval updated to %u min\n",
                    static_cast<unsigned>(minutes));
    }
  }

  if (gSyncAlarmIntervalMinutes == 0)
  {
    return false;
  }

  const uint32_t intervalSeconds =
      static_cast<uint32_t>(gSyncAlarmIntervalMinutes) * 60U;
  uint32_t nextAlarm = gSyncAlarmStartUnix + intervalSeconds;

  if (currentTime >= nextAlarm)
  {
    // Normal due: advance one interval. Re-base only when still behind after that
    // (missed multiple intervals or RTC jumped forward).
    if (currentTime >= nextAlarm + intervalSeconds)
    {
      Serial.println(F("BEAMv3: RTC jump detected — resetting sync alarm"));
      gSyncAlarmStartUnix = currentTime;
    }
    else
    {
      gSyncAlarmStartUnix = nextAlarm;
    }
    nextAlarm = gSyncAlarmStartUnix + intervalSeconds;
    Serial.printf("BEAMv3: sync alarm due (next at unix %lu)\n",
                  static_cast<unsigned long>(nextAlarm));
    return true;
  }

  Serial.printf("BEAMv3: sync alarm not due (%lu s remaining)\n",
                static_cast<unsigned long>(nextAlarm - currentTime));
  return false;
}

/// Timer wakes: begin Hublink, sync when alarm due. Power-on: arm alarm only (boot gate synced).
static void runPeriodicHublinkSyncIfDue(bool isPowerOnReset)
{
  const uint16_t syncEveryMinutes = static_cast<uint16_t>(gSyncEveryMinutes);

  if (isPowerOnReset)
  {
    (void)syncAlarmDue(syncEveryMinutes);
    return;
  }

  const bool hublinkReady = beginHublinkForBeam();
  if (!syncAlarmDue(syncEveryMinutes))
  {
    return;
  }

  if (gHublinkDisable)
  {
    Serial.println(F("BEAMv3: periodic sync skipped (hublink.disable=true)"));
    return;
  }
  if (!hublinkReady)
  {
    Serial.println(F("BEAMv3: periodic sync skipped (hublink.begin failed)"));
    return;
  }

  const bool synced = runHublinkSyncWindow(gSyncForSeconds);
  Serial.println(synced ? F("BEAMv3: periodic sync OK")
                        : F("BEAMv3: periodic sync failed/timeout"));
}

static uint8_t batteryBootBlinkCount()
{
  if (node.readUsbSense())
  {
    return 10;
  }

  const raven::BatteryReading batt = node.powerGauge().readSample();
  if (batt.status != raven::ServiceStatus::Ok || !batt.hasCellReading ||
      batt.stateOfChargePct <= 0.0f)
  {
    return 10;
  }

  const int pct = static_cast<int>(batt.stateOfChargePct + 0.5f);
  return static_cast<uint8_t>(constrain((pct + 9) / 10, 1, 10));
}

static void showBatteryBootIndicator()
{
  pinMode(raven::PIN_LED_GREEN, OUTPUT);
  pinMode(raven::PIN_LED_BLUE, OUTPUT);

  setStatusLeds(true);
  delay(kBootIndicatorHoldMs);
  setStatusLeds(false);
  delay(kBootBatteryBlinkGapMs);

  const uint8_t blinks = batteryBootBlinkCount();
  Serial.printf("BEAMv3: battery indicator %u blinks\n", static_cast<unsigned>(blinks));
  for (uint8_t i = 0; i < blinks; ++i)
  {
    setStatusLeds(true);
    delay(kBootBatteryBlinkOnMs);
    setStatusLeds(false);
    delay(kBootBatteryBlinkGapMs);
  }

  delay(kBootIndicatorOffMs);
}

/// Path chosen once at boot from hublink.disable + USB (editor reload does not switch path).
static BootPreflightConfig resolveBootPreflightMode()
{
  const bool usbPresent = node.readUsbSense();
  if (gHublinkDisable)
  {
    if (!usbPresent)
    {
      return {BootPreflightMode::Skip, 0, false};
    }
    return {BootPreflightMode::EditorWindow, kBootEditorWindowSeconds * 1000UL, true};
  }
  return {BootPreflightMode::SyncLoop, kBootHublinkMaxSeconds * 1000UL, usbPresent};
}

static bool pollSerialMetaEditor(bool &hublinkReady, bool rebeginHublink)
{
  if (!node.readUsbSense() || !Serial.available())
  {
    return false;
  }

  const char c = static_cast<char>(Serial.read());
  if (c != 'e' && c != 'E')
  {
    return false;
  }

  while (Serial.available())
  {
    const char trailing = static_cast<char>(Serial.read());
    if (trailing != '\r' && trailing != '\n')
    {
      break;
    }
  }

  metaEditor.enterNow(node.sd(), Serial, &node);
  (void)reloadMetaFromSd();
  if (rebeginHublink)
  {
    hublinkReady = beginHublinkForBeam();
  }
  return true;
}

static void waitInterSyncDelayWithMetaPoll(bool &hublinkReady, uint32_t delayMs, bool pollEditor,
                                           bool rebeginHublink)
{
  const uint32_t startMs = millis();
  while (!gBootProceed && (millis() - startMs) < delayMs)
  {
    if (pollEditor)
    {
      pollSerialMetaEditor(hublinkReady, rebeginHublink);
    }
    delay(10);
  }
}

/// LED-on slot: BLE sync on SyncLoop path, timed hold on EditorWindow (same duration).
static bool runBootPreflightActiveSlot(BootPreflightMode mode, bool hublinkReady)
{
  setStatusLeds(true);
  if (mode == BootPreflightMode::SyncLoop && hublinkReady)
  {
    return runHublinkSyncWindow(kBootHublinkSyncSeconds);
  }
  delay(static_cast<uint32_t>(kBootHublinkSyncSeconds) * 1000UL);
  return false;
}

static void runBootPreflightCycle(BootPreflightMode mode, bool pollEditor, bool rebeginHublink,
                                  bool &hublinkReady, bool &syncSucceeded)
{
  const bool syncOk = runBootPreflightActiveSlot(mode, hublinkReady);
  setStatusLeds(false);

  if (mode == BootPreflightMode::SyncLoop && syncOk)
  {
    syncSucceeded = true;
    Serial.println(F("BEAMv3: Hublink sync succeeded"));
  }
  else if (!gBootProceed)
  {
    waitInterSyncDelayWithMetaPoll(hublinkReady, kBootHublinkOffDelayMs, pollEditor, rebeginHublink);
  }
}

static void powerDownPeripherals()
{
  setStatusLeds(false);
  node.sd().end();
  node.setExternalRailsEnabled(false);
}

static void enterShelfMode()
{
  Serial.println(F("BEAMv3: shelf mode — deep sleep until reset"));
  Serial.flush();
  detachBootButtonIsr();
  powerDownPeripherals();
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT0);
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT1);
  esp_deep_sleep_start();
}

static void configureBootLightSleepWake()
{
  esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(kBootChirpLightSleepMs) * 1000ULL);
  gpio_wakeup_enable(static_cast<gpio_num_t>(raven::PIN_BOOT_BUTTON), GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();
}

static void disableLightSleepWakeSources()
{
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
}

/// Chirp wait: light sleep between blinks; GPIO wake or LOW read = press, then poll for release.
/// Does not use the CHANGE ISR (edges are unreliable across light sleep).
static void waitBootReleaseForLogging()
{
  Serial.println(F("BEAMv3: press and release BOOT to start logging."));
  pinMode(raven::PIN_BOOT_BUTTON, INPUT_PULLUP);

  const uint32_t startMs = millis();
  for (;;)
  {
    if ((millis() - startMs) >= kBootWaitTimeoutMs)
    {
      enterShelfMode();
    }

    setStatusLeds(true);
    delay(kBootChirpBlinkMs);
    setStatusLeds(false);

    if (digitalRead(raven::PIN_BOOT_BUTTON) == LOW)
    {
      ensureBootButtonReleased();
      return;
    }

    configureBootLightSleepWake();
    esp_light_sleep_start();
    disableLightSleepWakeSources();

    // GPIO wake counts as press even if the release already happened during wake latency.
    if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO ||
        digitalRead(raven::PIN_BOOT_BUTTON) == LOW)
    {
      ensureBootButtonReleased();
      return;
    }
  }
}

/// Preflight (sync / editor / skip) with BOOT ISR; chirp wait polls BOOT after GPIO wake.
static void waitBootReleaseWithHublinkSync()
{
  pinMode(raven::PIN_LED_GREEN, OUTPUT);
  pinMode(raven::PIN_LED_BLUE, OUTPUT);
  attachBootButtonIsr();
  setStatusLeds(false);

  const BootPreflightConfig preflight = resolveBootPreflightMode();
  bool hublinkReady = false;
  bool syncSucceeded = false;

  if (preflight.mode == BootPreflightMode::Skip)
  {
    Serial.println(F("BEAMv3: preflight skipped (hublink disabled, no USB)"));
  }
  else if (preflight.mode == BootPreflightMode::EditorWindow)
  {
    Serial.println(F("BEAMv3: editor window (10s) — press BOOT to skip to logging."));
  }
  else
  {
    Serial.println(F("BEAMv3: Hublink sync — press and release BOOT to skip to logging."));
    hublinkReady = beginHublinkForBeam();
  }

  const bool rebeginHublink = preflight.mode == BootPreflightMode::SyncLoop;
  const uint32_t phaseStartMs = millis();

  while (!gBootProceed && !syncSucceeded &&
         preflight.budgetMs > 0 && (millis() - phaseStartMs) < preflight.budgetMs)
  {
    runBootPreflightCycle(preflight.mode, preflight.pollEditor, rebeginHublink, hublinkReady,
                          syncSucceeded);
    if (gBootProceed || syncSucceeded)
    {
      break;
    }
    if ((millis() - phaseStartMs) >= preflight.budgetMs)
    {
      break;
    }
  }

  if (!gBootProceed && !syncSucceeded && preflight.mode == BootPreflightMode::SyncLoop &&
      (millis() - phaseStartMs) >= preflight.budgetMs)
  {
    Serial.println(F("BEAMv3: Hublink sync timed out (120s)"));
  }

  if (!gBootProceed)
  {
    // Chirp wait polls BOOT; detach ISR so CHANGE edges across light sleep cannot race.
    detachBootButtonIsr();
    waitBootReleaseForLogging();
  }

  ensureBootButtonReleased();
  detachBootButtonIsr();
  setStatusLeds(false);
}

static bool resolveActiveLogPath(bool isWakeFromSleep, String &outPath)
{
  const raven::RtcReading rtc = node.rtc().readSample();
  if (rtc.status != raven::ServiceStatus::Ok || !rtc.now.isValid())
  {
    Serial.println(F("BEAMv3: RTC invalid — cannot resolve log path"));
    return false;
  }

  raven::BeamFileNamingParams naming;
  naming.deviceId = gDeviceId.c_str();
  naming.newFileOnBoot = gNewFileOnBoot;
  naming.isWakeFromSleep = isWakeFromSleep;

  outPath = raven::resolveBeamLogFilePath(node.sd(), naming, rtc.now);
  if (outPath.length() == 0)
  {
    Serial.println(F("BEAMv3: no available log filename"));
    return false;
  }
  return true;
}

static bool ensureBeamLogFile(bool isWakeFromSleep)
{
  if (!resolveActiveLogPath(isWakeFromSleep, gActiveLogPath))
  {
    return false;
  }

  if (!raven::BeamCsvLogger::ensureLogFile(node.sd(), gActiveLogPath.c_str()))
  {
    Serial.println(F("BEAMv3: failed to create log file"));
    return false;
  }

  Serial.printf("BEAMv3: log file ready %s\n", gActiveLogPath.c_str());
  return true;
}

static void reportLogResult(bool ok, const String &row)
{
  if (!node.readUsbSense())
  {
    return;
  }

  Serial.println(ok ? F("BEAMv3: log write OK") : F("BEAMv3: log write FAILED"));
  Serial.print(F("  path: "));
  Serial.println(gActiveLogPath);
  if (ok && row.length() > 0)
  {
    Serial.print(F("  row: "));
    Serial.println(row);
  }
  Serial.flush();
}

static void fillBeamLogSample(raven::BeamLogSample &out, bool isWakeFromSleep)
{
  const uint16_t activityCount = node.motionCounter().motionCount();
  const uint16_t inactivityCount = node.motionCounter().inactivityCount();

  out.millisStamp = millis();
  out.deviceId = gDeviceId.c_str();
  out.libraryVersion = kLibraryVersion;
  out.activityCount = activityCount;
  out.inactivityPeriodS = static_cast<uint16_t>(gInactivityPeriodSeconds);
  out.inactivityCount = inactivityCount;
  out.activityPercent = 0.0;
  out.inactivityPercent = 0.0;

  const raven::RtcReading rtc = node.rtc().readSample();
  if (rtc.status == raven::ServiceStatus::Ok && rtc.now.isValid())
  {
    out.year = rtc.now.year();
    out.month = rtc.now.month();
    out.day = rtc.now.day();
    out.hour = rtc.now.hour();
    out.minute = rtc.now.minute();
    out.second = rtc.now.second();

    if (isWakeFromSleep && gSleepStartUnix > 0)
    {
      const uint32_t nowUnix = rtc.now.unixtime();
      const double elapsedSeconds =
          (nowUnix > gSleepStartUnix) ? static_cast<double>(nowUnix - gSleepStartUnix) : 0.0;
      const double activeSeconds = static_cast<double>(activityCount);
      if (elapsedSeconds > 0.0)
      {
        out.activityPercent = std::min(1.0, activeSeconds / elapsedSeconds);
      }
      if (gInactivityPeriodSeconds > 0)
      {
        const double inactiveSeconds =
            static_cast<double>(inactivityCount) *
            static_cast<double>(gInactivityPeriodSeconds);
        const double denom = inactiveSeconds + activeSeconds;
        if (denom > 0.0)
        {
          out.inactivityPercent = std::min(1.0, inactiveSeconds / denom);
        }
      }
    }
  }

  const raven::BatteryReading batt = node.powerGauge().readSample();
  if (batt.status == raven::ServiceStatus::Ok)
  {
    out.batteryVoltage = batt.voltageV;
  }

  const raven::EnvReading env = node.environment().readSample();
  if (env.status == raven::ServiceStatus::Ok)
  {
    out.temperatureC = env.temperatureC;
    out.pressureHpa = env.pressureHpa;
    out.humidityPct = env.humidityPct;
  }

  const raven::LightReading light = node.light().readSample();
  if (light.status == raven::ServiceStatus::Ok)
  {
    out.lux = light.lux;
  }
}

static void logUlpCountersIfUsb()
{
  if (!node.readUsbSense())
  {
    return;
  }
  Serial.print(F("BEAMv3: ULP activity_count="));
  Serial.print(node.motionCounter().motionCount());
  Serial.print(F(" inactivity_count="));
  Serial.print(node.motionCounter().inactivityCount());
  Serial.print(F(" inactivity_tracker="));
  Serial.print(node.motionCounter().inactivityTracker());
  Serial.print(F(" inactivity_period_s="));
  Serial.println(gInactivityPeriodSeconds);
  Serial.flush();
}

static bool appendBeamLogRow(bool isWakeFromSleep, String &rowOut)
{
  rowOut = "";
  raven::BeamLogSample sample;
  fillBeamLogSample(sample, isWakeFromSleep);

  const raven::RtcReading rtc = node.rtc().readSample();
  if (rtc.status != raven::ServiceStatus::Ok || !rtc.now.isValid())
  {
    Serial.println(F("BEAMv3: skip log — RTC invalid"));
    return false;
  }

  String logPath = gActiveLogPath;
  if (logPath.length() == 0)
  {
    if (!resolveActiveLogPath(isWakeFromSleep, logPath))
    {
      return false;
    }
    gActiveLogPath = logPath;
  }

  if (!raven::BeamCsvLogger::ensureLogFile(node.sd(), logPath.c_str()))
  {
    Serial.println(F("BEAMv3: failed to ensure log file before append"));
    return false;
  }

  rowOut = raven::BeamCsvLogger::formatRow(sample);

  if (node.sd().appendLine(logPath.c_str(), rowOut) != raven::ServiceStatus::Ok)
  {
    Serial.println(F("BEAMv3: failed to append CSV row"));
    return false;
  }

  if (sample.activityCount > 0)
  {
    digitalWrite(raven::PIN_LED_GREEN, HIGH);
    delay(100);
    digitalWrite(raven::PIN_LED_GREEN, LOW);
  }

  Serial.printf("BEAMv3: logged activity_count=%u path=%s\n",
                static_cast<unsigned>(sample.activityCount), logPath.c_str());
  return true;
}

static void enterDeepSleep()
{
  node.motionCounter().setInactivityPeriod(static_cast<uint16_t>(gInactivityPeriodSeconds));
  node.motionCounter().begin(static_cast<gpio_num_t>(raven::PIN_AUX_GPIO1));

  powerDownPeripherals();

  const uint64_t sleepUs = static_cast<uint64_t>(gLogEveryMinutes) * 60ULL * 1000000ULL;
  esp_sleep_enable_timer_wakeup(sleepUs);
  Serial.printf("BEAMv3: deep sleep %lu min (%llu us)\n",
                static_cast<unsigned long>(gLogEveryMinutes),
                static_cast<unsigned long long>(sleepUs));
  Serial.flush();

  const raven::RtcReading rtc = node.rtc().readSample();
  if (rtc.status == raven::ServiceStatus::Ok && rtc.now.isValid())
  {
    gSleepStartUnix = rtc.now.unixtime();
  }

  node.motionCounter().clearCount();
  if (!node.motionCounter().start())
  {
    Serial.println(F("BEAMv3: ULP start failed; halting."));
    errorBlinkForever();
  }

  esp_deep_sleep_start();
}

void setup()
{
  Serial.begin(115200);
  Serial.print(F("BEAMv3 firmware "));
  Serial.println(kLibraryVersion);
  if (node.readUsbSense())
  {
    delay(kUsbSerialSettleMs);
  }

  const esp_sleep_wakeup_cause_t wakeCause = node.wakeupCause();
  const bool isPowerOnReset = (wakeCause == ESP_SLEEP_WAKEUP_UNDEFINED);
  const bool isTimerWake = node.isTimerWake();

  if (!initBeamPreEditor())
  {
    errorBlinkForever();
  }

  if (isPowerOnReset)
  {
    if (!reloadMetaFromSd())
    {
      errorBlinkForever();
    }
    showBatteryBootIndicator();
    waitBootReleaseWithHublinkSync();
    Serial.println(F("BEAMv3: boot gate complete"));
  }

  if (!finalizeBeamCoreAfterMeta())
  {
    errorBlinkForever();
  }

  if (!initBeamLogging())
  {
    errorBlinkForever();
  }

  applyRandomWakeDelay();

  if (isTimerWake)
  {
    Serial.println(F("BEAMv3: preparing log file"));
    Serial.flush();

    if (!ensureBeamLogFile(true))
    {
      if (node.readUsbSense())
      {
        reportLogResult(false, String());
      }
      errorBlinkForever();
    }

    String loggedRow;
    Serial.println(F("BEAMv3: appending log row"));
    Serial.flush();
    logUlpCountersIfUsb();
    const bool logged = appendBeamLogRow(true, loggedRow);
    reportLogResult(logged, loggedRow);
  }

  runPeriodicHublinkSyncIfDue(isPowerOnReset);

  Serial.println(F("BEAMv3: entering deep sleep"));
  Serial.flush();
  ensureBootButtonReleased();
  blinkStatusLedsNTimes(3, kPreSleepBlinkHalfMs);
  enterDeepSleep();
}

void loop()
{
  // setup() never returns (esp_deep_sleep_start). loop() is intentionally empty.
}
