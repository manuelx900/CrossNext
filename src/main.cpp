#include <Arduino.h>
#include <BlePageTurner.h>
#include <BoardConfig.h>
#include <Epub.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalFrontlight.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <HalTiltSensor.h>
#include <I18n.h>
#include <Logging.h>
#include <SPI.h>
#include <TrustedTime.h>
#include <VectorFontSupport.h>
#include <WiFi.h>
#include <XteinkDetect.h>
#include <builtinFonts/notosans_8_regular.h>
#include <builtinFonts/ubuntu_10_bold.h>
#include <builtinFonts/ubuntu_10_regular.h>
#include <builtinFonts/ubuntu_12_bold.h>
#include <builtinFonts/ubuntu_12_regular.h>
#include <driver/gpio.h>
#include <esp_sntp.h>
#ifndef SIMULATOR
#include <esp_timer.h>
#endif
#include <soc/soc_caps.h>

#include <algorithm>
#include <atomic>
#include <cstring>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "DevMode.h"
#include "DevSerialBridge.h"
#include "HomeButtonSettings.h"
#include "KOReaderCredentialStore.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "SideButtonSettings.h"
#include "WifiCredentialStore.h"
#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#include "activities/boot_sleep/SleepActivity.h"
#include "activities/settings/SdFirmwareUpdateActivity.h"
#include "apps_local/Shelf.h"
#include "apps_local/bookorbit/BookOrbit.h"
#include "apps_local/console/ConsoleLocks.h"
#include "apps_local/power/FrontlightSchedule.h"
#include "apps_local/power/PowerButtonPolicy.h"
#include "apps_local/power/PowerMenuActivity.h"
#include "apps_local/powerprobe/PowerProbe.h"
#include "apps_local/ui/RemoteBindingActions.h"
#include "apps_local/ui/RemoteShortcutChoices.h"
#include "apps_local/words/DictionaryDefaults.h"

// How long the device sleeps before waking itself, in microseconds. 0 means
// only the power button ends a sleep, which is how every build has behaved
// until now.
//
// Optional timer wakes are retained for power-probe builds.
#ifndef CROSSPLAY_TIMER_WAKE_SECONDS
#define CROSSPLAY_TIMER_WAKE_SECONDS 0
#endif
static constexpr uint64_t kTimerWakeMicros = static_cast<uint64_t>(CROSSPLAY_TIMER_WAKE_SECONDS) * 1000000ULL;

// The simulator links the simulator package's OWN HalGPIO and HalPowerManager,
// which shadow lib/hal (see platformio.sim.ini): they have neither the Timer
// wake reason nor startDeepSleep's timer argument. A simulator has no deep
// sleep to end, so the arming is compiled out there rather than stubbed -- a
// stub would be a second implementation of the one thing this feature is, and
// it would report success for a timer nothing armed.
//
#if defined(SIMULATOR)
#define CROSSPLAY_CAN_ARM_TIMER 0
#else
#define CROSSPLAY_CAN_ARM_TIMER 1
#endif

// The simulator's deep sleep RETURNS when the window is closed
// (its HalGPIO::startDeepSleep polls SDL and returns on quit), so the
// attribute would be a lie there and -Winvalid-noreturn refuses the build.
#if defined(SIMULATOR)
#define CROSSPLAY_SLEEP_NORETURN
#else
#define CROSSPLAY_SLEEP_NORETURN [[noreturn]]
#endif

#include "components/UITheme.h"
#include "fontIds.h"
#include "network/DeviceReport.h"
#include "nvs.h"
#include "platform/UsbSerialJtagHandoff.h"
#include "util/ButtonNavigator.h"
#include "util/LoopDeadline.h"
#include "util/PluginEvents.h"
#include "util/ScreenshotUtil.h"
#include "util/Timezones.h"
#include "util/WakePolicy.h"

#if CROSSPOINT_VECTOR_FONTS
// Rendering (incl. FreeType TTF rasterization) runs on the Arduino loop task.
// The default 8 KB stack overflows inside FreeType's FT_Open_Face / variable-font
// parsing. This runtime override applies even with the prebuilt (dio_opi) core,
// where CONFIG_ARDUINO_LOOP_STACK_SIZE from sdkconfig is baked in and ignored.
// Vector-font boards only: without TTF the stock loop stack has always sufficed,
// and non-PSRAM boards need the 16KB back in DRAM.
SET_LOOP_TASK_STACK_SIZE(24 * 1024)
#endif

GfxRenderer renderer(display);
MappedInputManager mappedInputManager(gpio, renderer);
ActivityManager activityManager(renderer, mappedInputManager);
FontDecompressor fontDecompressor;
SdCardFontSystem sdFontSystem;
FontCacheManager fontCacheManager(renderer.getFontMap(), renderer.getSdCardFonts(), renderer.getTtfFonts());
static unsigned long allowSleepAt = 0;
static unsigned long lastActivityTime = 0;
static unsigned long lastX4ProPowerClickAt = 0;

namespace {
constexpr unsigned long X4PRO_POWER_DOUBLE_CLICK_MS = 500;
constexpr unsigned long X4PRO_POWER_CLICK_MAX_HOLD_MS = 300;
}  // namespace

// A wake hold must never become an in-app power-button action.  Boot may continue
// while the button is held; swallow the one release that ends that wake gesture.
static bool wakePowerReleasePending = false;

// Fonts
EpdFont smallFont(&notosans_8_regular);
EpdFontFamily smallFontFamily(&smallFont);

EpdFont ui10RegularFont(&ubuntu_10_regular);
EpdFont ui10BoldFont(&ubuntu_10_bold);
EpdFontFamily ui10FontFamily(&ui10RegularFont, &ui10BoldFont);

EpdFont ui12RegularFont(&ubuntu_12_regular);
EpdFont ui12BoldFont(&ubuntu_12_bold);
EpdFontFamily ui12FontFamily(&ui12RegularFont, &ui12BoldFont);

// Preserve an unattended timer wake across an aborted sleep entry.
RTC_NOINIT_ATTR uint32_t unattendedWakeMagic;
constexpr uint32_t UNATTENDED_WAKE_MAGIC = 0x0FF1A3E7;

// Definitions for SilentRestart.h. RTC_NOINIT survives ESP.restart() but not power loss.
RTC_NOINIT_ATTR uint32_t silentRebootMagic;
RTC_NOINIT_ATTR uint32_t silentRebootTarget;
RTC_NOINIT_ATTR uint32_t silentRebootPayload;
constexpr uint32_t SILENT_REBOOT_MAGIC = 0xC1EAB007;
constexpr uint32_t SILENT_REBOOT_TARGET_HOME = 0;
constexpr uint32_t SILENT_REBOOT_TARGET_READER = 1;
constexpr uint32_t SILENT_REBOOT_TARGET_SETTINGS = 2;
constexpr uint32_t SILENT_REBOOT_TARGET_JOIN_NETWORK = 3;
// The shelf app that was open. Numbered AFTER upstream's targets, never among
// them: upstream took 2 for Settings in 1.6.5 and 3 for Join Network in
// 2026-09, and a fork value sitting on an upstream number would resume the
// wrong screen the next time they add one. It moved from 3 to 4 when they did.
constexpr uint32_t SILENT_REBOOT_TARGET_APP = 4;
constexpr uint32_t SILENT_REBOOT_TARGET_MAX = SILENT_REBOOT_TARGET_APP;
constexpr uint32_t SILENT_REBOOT_LIGHT_ON = 1U << 0;

// How the device is coming back to life, resolved once at boot. Both resume
// flows suppress the splash and leave the panel holding its pre-boot frame; a
// plain boot shows the splash. See setup() for the resolution.
enum class BootResume : uint8_t {
  Splash,          // cold boot, flash, panic, or plain reboot
  Silent,          // heap-defrag ESP.restart() (RTC flag; lost on power loss)
  SplashlessWake,  // wake from deep sleep with the splash suppressed by the SD flag
};

// Latched true once enterDeepSleep() commits to sleeping, before it tears down
// the current activity. WiFi activities call silentRestart() in onExit() to
// clear heap fragmentation on the way out, but deep sleep is a full chip reset
// on wake and already clears the heap, so rebooting here would just power the
// device back up against the user's sleep gesture. Never cleared:
// startDeepSleep() does not return, so a set latch only ends at the wakeup reset.
static bool deepSleepInProgress = false;

#if FREEINK_CAP_TOUCH
static bool finishWifiSessionWithoutRestart() {
  if (!BoardConfig::hasTouch()) return false;

  // A software reset does not cycle externally powered touch/frontlight rails.
  // Shut down the network stack in place so those peripherals retain state.
  if (esp_sntp_enabled()) {
    esp_sntp_stop();
  }
  WiFi.mode(WIFI_OFF);
  delay(100);
  LOG_DBG("MAIN", "WiFi stopped without restart on touch device");
  return true;
}
#endif

// A silent restart is internal maintenance, so the light must come back exactly
// as the user left it. SETTINGS.frontlightOn is the saved preference and
// legitimately diverges from the live state (a wake with Restore Light on Wake
// off leaves the light off while the saved "was on" preference is kept), so
// carry the manual live state across the reboot instead of re-deriving it
// from settings. The frontlight schedule applies again after setup.
static void armSilentReboot(const uint32_t target) {
  silentRebootTarget = target;
  silentRebootPayload = frontlightschedule::powerForRestart() ? SILENT_REBOOT_LIGHT_ON : 0;
  silentRebootMagic = SILENT_REBOOT_MAGIC;
}

// Returns instead of rebooting when sleep supersedes the reboot; callers keep
// running in that case.
static void silentRestartTo(const uint32_t target, const char* targetName) {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
#if FREEINK_CAP_TOUCH
  // FORK: a touch device tears WiFi down in place rather than rebooting, so the
  // externally powered touch and frontlight rails keep their state. Upstream
  // folded the three callers into this helper in 1.6.5, so the guard has to sit
  // here now: left on the callers it would reach none of them.
  if (finishWifiSessionWithoutRestart()) return;
#endif
  armSilentReboot(target);
  LOG_DBG("MAIN", "Silent restart (target=%s)", targetName);
  // E-ink retains the previous frame until the target's first paint lands
  // (~2-3s). Without an overlay, users don't see the reboot and fire input
  // through to the new activity. On Home, Select on the default
  // selectorIndex=0 opens the most-recent book, looking like a trampoline back
  // to the reader they just exited.
  GUI.drawLoadingScreen(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestart() { silentRestartTo(SILENT_REBOOT_TARGET_HOME, "home"); }

void silentRestartToReader() { silentRestartTo(SILENT_REBOOT_TARGET_READER, "reader"); }

void silentRestartToSettings() { silentRestartTo(SILENT_REBOOT_TARGET_SETTINGS, "settings"); }

void restartToSettingsAfterLanguageChange() {
  if (deepSleepInProgress) return;
  armSilentReboot(SILENT_REBOOT_TARGET_SETTINGS);
  GUI.drawLoadingScreen(renderer, tr(STR_LOADING_POPUP));
  delay(50);
#ifdef __EMSCRIPTEN__
  extern void requestBrowserRestart();
  requestBrowserRestart();
#else
  ESP.restart();
#endif
}

void silentRestartToJoinNetwork() {
  if (deepSleepInProgress) return;
#if FREEINK_CAP_TOUCH
  // A software reset would cycle touch/frontlight rails; those boards proceed
  // into Join Network without the fresh-heap reboot (return, don't stop WiFi —
  // this runs on the way *in*, unlike the exit-time silentRestart()).
  if (BoardConfig::hasTouch()) return;
#endif
  armSilentReboot(SILENT_REBOOT_TARGET_JOIN_NETWORK);
  LOG_DBG("MAIN", "Silent restart (target=join-network)");
  GUI.drawLoadingScreen(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void restartToHomeAfterStorageHandoff() {
  if (deepSleepInProgress) return;  // sleeping supersedes the storage handoff reboot
  armSilentReboot(SILENT_REBOOT_TARGET_HOME);
  LOG_DBG("MAIN", "Restart after storage handoff (target=home)");
  GUI.drawLoadingScreen(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  handoffUsbOtgToSerialJtag();
  ESP.restart();
}

void restartToAppAfterStorageHandoff() {
  if (deepSleepInProgress) return;  // sleeping supersedes the storage handoff reboot
  armSilentReboot(SILENT_REBOOT_TARGET_APP);
  LOG_DBG("MAIN", "Restart after storage handoff (target=app)");
  GUI.drawLoadingScreen(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  handoffUsbOtgToSerialJtag();
  ESP.restart();
}

void toggleFrontlight() {
  if (!Frontlight.present()) return;
  const bool lightOn = !Frontlight.isOn();
  Frontlight.setOn(lightOn);
  frontlightschedule::noteManual(frontlightschedule::Power);
  SETTINGS.frontlightOn = lightOn ? 1 : 0;
  SETTINGS.saveToFile();
  LOG_INF("LIGHT", "Frontlight toggled %s", lightOn ? "on" : "off");
}

void toggleWarmFrontlight() {
  if (!Frontlight.hasColorTemperature()) return;
  const auto current = Frontlight.warmth();
  if (current) SETTINGS.frontlightWarmthMemory = frontlightschedule::manualWarmthMemory(current);
  const auto next = sideToggledWarmth(Frontlight.isOn(), current, SETTINGS.frontlightWarmthMemory);
  Frontlight.setWarmth(next);
  frontlightschedule::noteManual(frontlightschedule::Warmth);
  if (next && !Frontlight.isOn()) {
    if (!Frontlight.brightness()) {
      Frontlight.setBrightness(5);
      frontlightschedule::noteManual(frontlightschedule::Brightness);
    }
    Frontlight.setOn(true);
    frontlightschedule::noteManual(frontlightschedule::Power);
  }
  const auto manual = frontlightschedule::manualLevels();
  SETTINGS.frontlightWarmth = manual.warmth;
  SETTINGS.frontlightBrightness = manual.brightness;
  SETTINGS.frontlightOn = manual.on ? 1 : 0;
  SETTINGS.saveToFile();
}

namespace {
bool edgeLightDirty = false;
uint32_t edgeLightChangedAt = 0;
void saveEdgeLight(bool force = false) {
  if (edgeLightDirty && (force || millis() - edgeLightChangedAt >= 1500)) {
    edgeLightDirty = !SETTINGS.saveToFile();
    edgeLightChangedAt = millis();
  }
}
void applyEdgeLight(edgelight::Event event) {
  if (event.action == edgelight::Action::None || !Frontlight.present()) return;
  const bool brightness = event.action == edgelight::Action::Brightness;
  if (!brightness && !Frontlight.hasColorTemperature()) return;
  const int previous = brightness ? (Frontlight.isOn() ? Frontlight.brightness() : 0) : Frontlight.warmth();
  const int next = std::clamp(previous + event.step, 0, 100);
  if (previous == next) return;
  if (brightness) {
    if (next) {
      Frontlight.setBrightness(next);
      frontlightschedule::noteManual(frontlightschedule::Brightness);
    }
    if (Frontlight.isOn() != (next > 0)) {
      Frontlight.setOn(next > 0);
      frontlightschedule::noteManual(frontlightschedule::Power);
    }
  } else {
    Frontlight.setWarmth(next);
    frontlightschedule::noteManual(frontlightschedule::Warmth);
    if (next) {
      SETTINGS.frontlightWarmthMemory = next;
      if (!Frontlight.brightness()) {
        Frontlight.setBrightness(5);
        frontlightschedule::noteManual(frontlightschedule::Brightness);
      }
      if (!Frontlight.isOn()) {
        Frontlight.setOn(true);
        frontlightschedule::noteManual(frontlightschedule::Power);
      }
    }
  }
  const auto manual = frontlightschedule::manualLevels();
  SETTINGS.frontlightBrightness = manual.brightness;
  SETTINGS.frontlightWarmth = manual.warmth;
  SETTINGS.frontlightOn = manual.on;
  edgeLightDirty = true;
  edgeLightChangedAt = millis();
}
}  // namespace

bool handleX4ProFrontlightDoubleClick() {
  if (!BoardConfig::isX4Pro() || !SETTINGS.doubleClickPwrLight || !gpio.wasReleased(HalGPIO::BTN_POWER)) {
    return false;
  }

  const unsigned long now = millis();
  if (gpio.getPowerButtonHeldTime() > X4PRO_POWER_CLICK_MAX_HOLD_MS) {
    lastX4ProPowerClickAt = 0;
    return false;
  }

  if (lastX4ProPowerClickAt == 0 || now - lastX4ProPowerClickAt > X4PRO_POWER_DOUBLE_CLICK_MS) {
    lastX4ProPowerClickAt = now;
    return false;
  }

  lastX4ProPowerClickAt = 0;
  toggleFrontlight();
  return true;
}

static bool openShelfShortcut(const char* title) {
  if (!title || !*title) return false;
  for (int folder = 0; folder < shelf::folderCount(); ++folder) {
    const auto& choices = shelf::folders()[folder];
    for (int item = 0; item < choices.count; ++item) {
      if (std::strcmp(choices.items[item].title, title) == 0)
        return shelf::openItem(folder, item, renderer, mappedInputManager, shelf::LaunchOrigin::Home);
    }
  }
  return false;
}

namespace pageturner {
std::atomic<bool> holdsCpu{false};

bleturner::Heap heap() {
  const auto h = HalMemory::getInternalHeap();
  return {h.freeBytes, h.largestBlockBytes};
}

// Runs on the radio's start task. Only TRIES the render lock: the render task can hold it through a
// chapter build that is waiting for this very radio.
bool releaseCaches() {
  RenderLock lock(RenderLock::Mode::Try);
  if (!lock.ownsLock()) return false;
  fontCacheManager.releaseSdFontCaches();
  return true;
}

bool dispatchShortcut(const uint8_t action, const char* title = "") {
  if (!activityManager.isRemoteControlShown()) return false;
  if (!remoteshortcuts::choice(action)) return false;
  if (action == uint8_t(SideButtonAction::Navigation))
    return activityManager.isReaderActivity() ? activityManager.remoteTurn(true, false)
                                              : activityManager.remoteClick(RemoteButton::Next);
  if (action == uint8_t(remoteshortcuts::Extra::Previous))
    return activityManager.isReaderActivity() ? activityManager.remoteTurn(false, false)
                                              : activityManager.remoteClick(RemoteButton::Previous);
  if (RenderLock::peek()) return false;
  activityManager.cancelPendingRemoteTurns();
  if (action == uint8_t(SideButtonAction::ReaderMenu)) return activityManager.remoteShortcut(true);
  if (action >= uint8_t(remoteshortcuts::Extra::Previous)) {
    using Extra = remoteshortcuts::Extra;
    switch (static_cast<Extra>(action)) {
      case Extra::Previous:
        return activityManager.isReaderActivity() ? activityManager.remoteTurn(false, false)
                                                  : activityManager.remoteClick(RemoteButton::Previous);
      case Extra::Back:
        return activityManager.remoteClick(RemoteButton::Back);
      case Extra::Library:
        if (!mappedInputManager.claimRemoteCommand()) return false;
        activityManager.goToLibrary();
        return true;
      case Extra::Files:
        if (!mappedInputManager.claimRemoteCommand()) return false;
        activityManager.goToFileBrowser("/");
        return true;
      case Extra::Settings:
        if (!mappedInputManager.claimRemoteCommand()) return false;
        activityManager.goToSettings();
        return true;
      case Extra::BrightnessUp:
      case Extra::BrightnessDown:
        if (!Frontlight.present()) return false;
        if (!mappedInputManager.claimRemoteCommand()) return false;
        applyEdgeLight({edgelight::Action::Brightness,
                        static_cast<int8_t>(static_cast<Extra>(action) == Extra::BrightnessUp ? 5 : -5)});
        return true;
    }
    return false;
  }
  const auto target = static_cast<SideButtonAction>(action);
  if (!mappedInputManager.injectRemoteAction(target)) return false;
  if (target == SideButtonAction::OpenShortcut) {
    mappedInputManager.resetHomeButtonInput();
    return openShelfShortcut(title);
  }
  return true;
}

bool dispatch(const bleturner::Action action) {
  switch (action) {
    case bleturner::Action::NextPage:
      return activityManager.remoteTurn(true, false);
    case bleturner::Action::PrevPage:
      return activityManager.remoteTurn(false, false);
    case bleturner::Action::NextChapter:
      return activityManager.remoteTurn(true, true);
    case bleturner::Action::PrevChapter:
      return activityManager.remoteTurn(false, true);
    case bleturner::Action::Confirm:
      return activityManager.remoteClick(RemoteButton::Confirm);
    case bleturner::Action::Back:
      return activityManager.remoteClick(RemoteButton::Back);
    case bleturner::Action::SideLeft:
      return activityManager.remoteClick(RemoteButton::SideLeft);
    case bleturner::Action::SideRight:
      return activityManager.remoteClick(RemoteButton::SideRight);
    case bleturner::Action::Power:
      return activityManager.remoteClick(RemoteButton::Power);
    case bleturner::Action::Shortcut1:
    case bleturner::Action::Shortcut2: {
      if (!activityManager.isRemoteControlShown() || RenderLock::peek()) return false;
      const auto peer = bleturner::linked();
      const auto* table = bleturner::tableFor(SETTINGS.ble.remotes, SETTINGS.ble.remoteCount, peer.addr, peer.name);
      if (!table) return false;
      const auto& shortcut = table->shortcuts[action == bleturner::Action::Shortcut1 ? 0 : 1];
      return dispatchShortcut(shortcut.action, shortcut.title);
    }
    case bleturner::Action::ReaderMenu:
      return activityManager.remoteShortcut(true);
    case bleturner::Action::SaveQuote:
      return activityManager.remoteShortcut(false);
    case bleturner::Action::Advance:
    case bleturner::Action::Previous:
    case bleturner::Action::Bookmark:
    case bleturner::Action::Sync:
    case bleturner::Action::ToggleFrontlight:
    case bleturner::Action::ToggleWarmth:
    case bleturner::Action::Refresh:
    case bleturner::Action::Home:
    case bleturner::Action::Library:
    case bleturner::Action::Files:
    case bleturner::Action::Settings:
    case bleturner::Action::BrightnessUp:
    case bleturner::Action::BrightnessDown:
    case bleturner::Action::Sleep:
    case bleturner::Action::Touch:
    case bleturner::Action::Disabled:
      return dispatchShortcut(remotebindings::hostAction(action));
    case bleturner::Action::None:
      return false;
  }
  return false;
}

bool deliver(const bleturner::Action action) {
  if (mappedInputManager.hasRemoteClick()) return false;
  const bool acted = dispatch(action);
  if (acted) mappedInputManager.claimRemoteFrame();
  return acted;
}

bool yieldForRadio() {
  return activityManager.remoteRadioReady();
}  // defer the radio while a chapter parser owns the heap
bool radioReserved() { return WiFi.getMode() != WIFI_MODE_NULL || devmode::inhibitsSleep(); }
void restartIntoBook() { silentRestartToReader(); }

// The radio needs a steady clock while it is up or changing state.
void holdFullSpeed(const bool hold) {
  holdsCpu.store(hold);
  if (hold) powerManager.setPowerSaving(false);
}

void log(const bool error, const char* format, va_list args) {
#ifdef ENABLE_SERIAL_LOG
  if (!error && LOG_LEVEL < 1) return;
  char line[160];
  vsnprintf(line, sizeof(line), format, args);
  logPrintf(error ? "ERR" : "INF", "BLE", "%s", line);
#else
  (void)error;
  (void)format;
  (void)args;
#endif
}

const bleturner::Host host{heap,          releaseCaches, deliver, yieldForRadio, radioReserved, restartIntoBook,
                           holdFullSpeed, log,           nullptr};
}  // namespace pageturner

constexpr char SLEEP_FRAME_FILE[] = "/.crosspoint/sleep_frame.bin";

static void saveSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForWrite("SLP", SLEEP_FRAME_FILE, file)) return;
  file.write(renderer.getFrameBuffer(), renderer.getBufferSize());
  file.close();
}

static bool loadSleepFrameBuffer(bool restorePixels) {
  HalFile file;
  if (!Storage.openFileForRead("SLP", SLEEP_FRAME_FILE, file)) return false;
  const size_t bufferSize = display.getBufferSize();
  const bool valid =
      file.size() == bufferSize && (!restorePixels || file.read(display.getFrameBuffer(), bufferSize) == bufferSize);
  file.close();
  if (!valid) {
    Storage.remove(SLEEP_FRAME_FILE);
    return false;
  }
  Storage.remove(SLEEP_FRAME_FILE);
  return true;
}

// [[noreturn]] so the compiler enforces what the boot path relies on: every
// branch that decides to sleep again leaves setup() here, which is why a boot
// that shows nobody a UI cannot reach the frontlight or the sleep-screen
// repaint below it. Without the attribute that guarantee was a comment, and
// the `break;` sitting after each of these calls is exactly the shape that
// would quietly fall through and light the panel if it ever stopped holding.
CROSSPLAY_SLEEP_NORETURN static void startDeepSleepArmed(const uint64_t timerMicros) {
#if CROSSPLAY_CAN_ARM_TIMER
  powerManager.startDeepSleep(gpio, timerMicros);
#else
  (void)timerMicros;
  powerManager.startDeepSleep(gpio);
#endif
}

[[maybe_unused]] static uint64_t resleepTimerMicros() { return kTimerWakeMicros; }

// Plugin-event delivery on the way into deep sleep. sleep.enter is delivered
// now — over the live connection, or by bringing WiFi up when a plugin
// subscribes (e.g. fetching a fresh /sleep.bmp so THIS sleep shows it — the
// drain runs before goToSleep() renders the sleep screen). The connect path
// is bounded (join deadline + drain event budget), skipped on low battery,
// and sleep is never blocked on the network: a failed join or delivery just
// sleeps with the previous image and the queued events retry on the next
// drain (at-least-once). The caller's WiFi shutdown tears the radio down
// either way. Deferrable events already queued (reader.exit) ride along in
// the same drain.
static void deliverSleepPluginEvents() {
  // Sleeping straight out of a book is the common flow, but the reader's own
  // reader.exit only fires later, inside goToSleep() — after this drain. Carry
  // the book and progress on sleep.enter itself so a sync handler bound to it
  // pushes current progress on THIS connection, not the next one.
  pluginevents::Var vars[2];
  size_t varCount = 0;
  char percent[8];
  const ScreenshotInfo info = activityManager.getScreenshotInfo();
  if (info.readerType != ScreenshotInfo::ReaderType::None && !APP_STATE.openEpubPath.empty()) {
    snprintf(percent, sizeof(percent), "%d", info.progressPercent);
    vars[varCount++] = {"book", APP_STATE.openEpubPath.c_str()};
    vars[varCount++] = {"percent", percent};
  }
  pluginevents::emit(pluginevents::Event::SleepEnter, vars, varCount);
  if (WiFi.status() == WL_CONNECTED) {
    pluginevents::drain(&renderer);
    return;
  }
  // Any connect-flagged queued event justifies the join, not only
  // sleep.enter: reader.session is queued while reading and delivered on this
  // same sleep, and a progress-sync plugin usually subscribes to it alone.
  if (!pluginevents::wantsConnectAny()) return;
  if (powerManager.getBatteryPercentage() < 20) return;
  const auto cred = WIFI_STORE.findCredential(WIFI_STORE.getLastConnectedSsid());
  if (!cred) return;

  // Quick Resume and transparent sleep retain the outgoing framebuffer.
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  WiFi.mode(WIFI_STA);
  WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
  const unsigned long joinDeadline = millis() + 10000;
  while (WiFi.status() != WL_CONNECTED && millis() < joinDeadline) {
    delay(100);
  }
  if (WiFi.status() == WL_CONNECTED) {
    trustedtime::startSync();  // snap the clock floor while the network is up
    pluginevents::drain(&renderer);
  } else {
    LOG_DBG("MAIN", "Sleep-event WiFi join timed out; deferring delivery");
  }
}

// An in-flight BookOrbit request shares the power-button poll with the join.
static constexpr uint32_t BOOK_ORBIT_SLEEP_TIMEOUT_MS = 21000;
static bool bookOrbitWakeRequested = false;
static bool bookOrbitPowerReleased = false;
static unsigned long bookOrbitSleepStarted = 0;

#ifndef SIMULATOR
// Keep sampling while the networking library is blocked in DNS or TCP.
static std::atomic_bool bookOrbitPowerLatched{false};
static bool bookOrbitTimerReleased = false;
static uint8_t bookOrbitPowerSamples = 0;

static void sampleBookOrbitPower(void*) {
  if (!gpio.isPowerButtonPhysicallyPressed()) {
    bookOrbitPowerSamples = 0;
    bookOrbitTimerReleased = true;
  } else if (bookOrbitTimerReleased && ++bookOrbitPowerSamples >= 2) {
    bookOrbitPowerLatched.store(true, std::memory_order_relaxed);
    bookOrbitTimerReleased = false;
  }
}

static esp_timer_handle_t startBookOrbitPowerSampler() {
  bookOrbitPowerLatched.store(false, std::memory_order_relaxed);
  bookOrbitTimerReleased = !gpio.isPowerButtonPhysicallyPressed();
  bookOrbitPowerSamples = 0;
  esp_timer_create_args_t args{};
  args.callback = sampleBookOrbitPower;
  args.dispatch_method = ESP_TIMER_TASK;
  args.name = "bookorbit-wake";
  esp_timer_handle_t timer = nullptr;
  if (esp_timer_create(&args, &timer) != ESP_OK) {
    LOG_ERR("ORBIT", "Could not create power sampler");
    return nullptr;
  }
  if (esp_timer_start_periodic(timer, 10000) == ESP_OK) return timer;
  LOG_ERR("ORBIT", "Could not start power sampler");
  esp_timer_delete(timer);
  return nullptr;
}
#endif

static bool cancelBookOrbitSleepSync() {
#ifndef SIMULATOR
  if (bookOrbitPowerLatched.load(std::memory_order_relaxed)) bookOrbitWakeRequested = true;
#endif
  gpio.update();
  const bool pressed = gpio.isPressed(HalGPIO::BTN_POWER);
  if (!pressed) bookOrbitPowerReleased = true;
  if (pressed && bookOrbitPowerReleased) bookOrbitWakeRequested = true;
  return bookOrbitWakeRequested || millis() - bookOrbitSleepStarted >= BOOK_ORBIT_SLEEP_TIMEOUT_MS;
}

struct BookOrbitSleepPreview {
  bool fromTimeout;
  std::unique_ptr<SleepActivity> screen;
};

static void showBookOrbitSleepProgress(void* context, const Epub& book) {
  auto& preview = *static_cast<BookOrbitSleepPreview*>(context);
  auto screen = makeUniqueNoThrow<SleepActivity>(renderer, mappedInputManager, preview.fromTimeout);
  if (screen && activityManager.showBookOrbitSleepPreview(*screen, book)) preview.screen = std::move(screen);
  bookOrbitSleepStarted = millis();
}

// Enter deep sleep mode
// `unattended` says the device woke itself and nobody ever saw a UI: it
// repaints the sleep screen and re-arms, and touches no state that belongs
// to the user's own sleep. See the block at the top.
void enterDeepSleep(bool fromTimeout = false, bool unattended = false, bool poweringOff = false) {
  saveEdgeLight(true);
  HalPowerManager::Lock powerLock;  // Ensure we are at normal CPU frequency for sleep preparation

  // Sleep may end in a power-off (battery death, latch); persist the clock
  // floor now so a later cold boot resumes from it.
  trustedtime::note();

  const bool maySyncBook = !unattended && !poweringOff && activityManager.isReaderActivity() &&
                           bookorbit::Store::get().syncOnSleep && bookorbit::Store::get().configured() &&
                           powerManager.getBatteryPercentage() >= 10;
  BookOrbitSleepPreview preview{fromTimeout, nullptr};
  const auto bluetoothBeforeSleep = maySyncBook ? bleturner::status() : bleturner::Status{};
  const bool reconnectBluetooth =
      bluetoothBeforeSleep.running || bluetoothBeforeSleep.starting || bluetoothBeforeSleep.connecting;
  if (maySyncBook) {
    bookOrbitWakeRequested = false;
    bookOrbitPowerReleased = !gpio.isPressed(HalGPIO::BTN_POWER);
    bookOrbitSleepStarted = millis();
  }
#ifndef SIMULATOR
  const auto timer = maySyncBook ? startBookOrbitPowerSampler() : nullptr;
#endif
  if (maySyncBook) Frontlight.setSleepPreview(true);
  if (!unattended && bleturner::status().connected) {
    RenderLock lock;
    bleturner::rememberLinkedRemote();
  }
  const bool bluetoothStopped = bleturner::beforeSleep(2000);
  if (!bluetoothStopped) LOG_ERR("BLE", "Radio stop timed out before sleep");
  if (!unattended && bleturner::hasPendingRemoteSelectionSave() && SETTINGS.saveToFile(true))
    bleturner::remoteSelectionSaved();

  if (maySyncBook) {
    if (bluetoothStopped && !cancelBookOrbitSleepSync())
      activityManager.syncBookOrbitBeforeSleep({cancelBookOrbitSleepSync, showBookOrbitSleepProgress, &preview});
    cancelBookOrbitSleepSync();
    if (!bookOrbitWakeRequested && preview.screen) activityManager.hideBookOrbitSleepPopup(*preview.screen);
#ifndef SIMULATOR
    if (timer) {
      esp_timer_stop(timer);
      esp_timer_delete(timer);
    }
#endif
    cancelBookOrbitSleepSync();
    if (bookOrbitWakeRequested) {
      if (preview.screen) activityManager.cancelBookOrbitSleepPreview(*preview.screen);
      Frontlight.setSleepPreview(false);
      lastActivityTime = millis();
      allowSleepAt = lastActivityTime + 1500;
      wakePowerReleasePending = true;
      if (reconnectBluetooth) bleturner::requestConnect();
      activityManager.requestUpdate(true);
      return;
    }
  }

  // Plugin events belong to a person's sleep. An unattended one has no
  // activity to prepare and nobody reading, and no network work is required.
  if (!unattended) {
    activityManager.prepareForSleep();
    if (bluetoothStopped) deliverSleepPluginEvents();
  }

  // An unattended sleep captures NOTHING. It is the tail of a boot nobody
  // asked for, running with no activity ever created, so every question below
  // would get the empty answer and write it over the real one: which book was
  // open, which app the shelf must reopen on the next press, whether the
  // splash is owed, the Quick Resume frame. None of that changed while the
  // device was asleep, and answering it from here would hand the user's next
  // power press somebody else's answer -- they would wake onto Home instead of
  // the game or the book they left. Everything from here to the teardown is
  // the attended sleep's business.
  const bool isQuickResumeSleep =
      !unattended && (SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME ||
                      (fromTimeout && SETTINGS.quickResumeSleepScreen ==
                                          CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT));
  if (!unattended) {
    APP_STATE.lastSleepFromReader = activityManager.isReaderActivity();
    // Every sleep mode leaves a complete retained frame on the e-ink panel. Keep
    // it visible until the first useful reader or home paint replaces it.
    APP_STATE.showBootScreen = false;
    APP_STATE.saveToFile();

    // Before goToSleep() replaces the activity: after it, the thing on screen is
    // the sleep screen and the shelf can no longer tell what the user was doing.
    const char* shelfActivity =
        activityManager.hasParentActivityNamed("Focus") ? "Focus" : activityManager.currentActivityName();
    shelf::rememberForWake(shelfActivity);
  }

  // Commit to sleeping before goToSleep() runs the outgoing activity's onExit():
  // a WiFi activity would otherwise silentRestart() here and reboot instead.
  deepSleepInProgress = true;
  activityManager.goToSleep(fromTimeout, std::move(preview.screen));

  if (isQuickResumeSleep) {
    saveSleepFrameBuffer();
  } else if (!unattended && Storage.exists(SLEEP_FRAME_FILE)) {
    // A stale Quick Resume frame must not replace the selected sleep screen during wake.
    // Not from an unattended sleep: the frame there belongs to the user's own
    // sleep and is what their next press restores.
    Storage.remove(SLEEP_FRAME_FILE);
  }

  // Tear down WiFi so the modem power domain isn't held alive across deep sleep.
  // Wake from deep sleep is effectively a chip reset, so no state needs to survive.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }

  halTiltSensor.deepSleep();
  display.deepSleep();
  powerprobe::beforeSleep();
  Storage.prepareForDeepSleep();
  LOG_DBG("MAIN", "Entering deep sleep");

  startDeepSleepArmed(kTimerWakeMicros);
}

void setupDisplayAndFonts(bool seamless = false) {
#if !FREEINK_MCU_C3
  // C3 resolves its controller in HalGPIO::begin() before SPI claims the
  // display pins. X4 Pro skips that C3-only path, so probe here before
  // display.begin() selects and initializes its panel driver.
  static bool controllerResolved = false;
  if (!controllerResolved) {
    controllerResolved = true;
    if (freeink::applyXteinkDisplayController()) {
      LOG_DBG("MAIN", "Panel controller: UltraChip UC81xx variant detected");
    }
  }
#endif

  display.begin(seamless);
  renderer.begin();
  activityManager.begin();
  LOG_DBG("MAIN", "Display initialized");

  // Initialize font decompressor for compressed reader fonts
  if (!fontDecompressor.init()) {
    LOG_ERR("MAIN", "Font decompressor init failed");
  }
  fontCacheManager.setFontDecompressor(&fontDecompressor);
  renderer.setFontCacheManager(&fontCacheManager);
  renderer.insertFont(UI_10_FONT_ID, ui10FontFamily);
  renderer.insertFont(UI_12_FONT_ID, ui12FontFamily);
  renderer.insertFont(SMALL_FONT_ID, smallFontFamily);

  // Discover and load SD card fonts
  sdFontSystem.begin(renderer);

  LOG_DBG("MAIN", "Fonts setup");
}

void setup() {
  BoardConfig::holdPowerRails();

  // Before anything can log through ESP-IDF, while internal memory is
  // plentiful: creates the locks the stdio console would otherwise allocate on
  // its first byte, much later. See apps_local/console/ConsoleLocks.cpp.
  consolelocks::init();

#ifdef ENABLE_SERIAL_LOG
#ifdef CROSSPOINT_WAIT_FOR_USB_SERIAL
  // Development builds preserve reliable early CDC logs; release builds let
  // enumeration proceed asynchronously so users do not pay this startup cost.
  delay(250);
#endif
  Serial.begin(115200);
#if LOG_SERIAL_HAS_TX_TIMEOUT
  logSerial.setTxTimeoutMs(1);  // This is a load-bearing 1. Do not modify.
#endif
#endif

#if CROSSPOINT_DEV_SERIAL_BRIDGE
  // Before any path that can end setup() early (SD failure ends it at the
  // error screen), so the bridge can drive and photograph even those states.
  devbridge::begin();
#endif

  HalSystem::begin();
  // checkPanic() clears the watchdog capture marker after a successful SD
  // dump, so retain the boot classification for the later activity route.
  const bool rebootedFromPanic = HalSystem::isRebootFromPanic();
  // And whether that panic wrote its reason down: the same marker, read
  // before checkPanic() clears it, so the device report can tell this crash's
  // reason from the last abort's.
  const bool panicReasonRecorded = HalSystem::panicReasonRecorded();

  // Read-and-clear so a panic later in setup() doesn't loop into silent reboot.
  // Bound the target range too — RTC_NOINIT memory is uninitialized on cold boot.
  const bool isSilentReboot = (silentRebootMagic == SILENT_REBOOT_MAGIC);
  const uint32_t snapshotTarget =
      (isSilentReboot && silentRebootTarget <= SILENT_REBOOT_TARGET_MAX) ? silentRebootTarget : 0;
  const bool silentRebootLightOn = isSilentReboot && (silentRebootPayload & SILENT_REBOOT_LIGHT_ON) != 0;
  silentRebootMagic = 0;
  silentRebootTarget = 0;
  silentRebootPayload = 0;

  // Read-and-clear for the same reason: whatever this boot turns out to be,
  // the NEXT one is attended unless it stamps the flag again for itself.
  const bool startedUnattended = (unattendedWakeMagic == UNATTENDED_WAKE_MAGIC);
  unattendedWakeMagic = 0;

  gpio.begin();

#if !SOC_PM_SUPPORT_EXT1_WAKEUP
  // X4 battery latch: GPIO13 drives the battery MOSFET gate. Deep sleep holds
  // it low to power off (see HalPowerManager::startDeepSleep); on known units
  // the latch pulls itself on again at the next power-button press, but at
  // least one hardware revision in the field does not self-latch and stays
  // powered only while the button is physically held — the device dies a
  // second or two after release, at whatever boot stage it happened to reach.
  // Release any leftover sleep hold and actively drive the latch on. On
  // self-latching units this drives the pin to the state it is already in.
  if (gpio.isXteinkDevice() && !gpio.deviceIsX3()) {
    constexpr gpio_num_t X4_BATTERY_LATCH = GPIO_NUM_13;
    gpio_hold_dis(X4_BATTERY_LATCH);
    gpio_set_direction(X4_BATTERY_LATCH, GPIO_MODE_OUTPUT);
    gpio_set_level(X4_BATTERY_LATCH, 1);
  }
#endif

  powerManager.begin();

  const auto wakeupReason = gpio.getWakeupReason();
  // Sample the wake hold now — a click wake is released within milliseconds of
  // boot — but defer the sleep-or-boot decision until SETTINGS is loaded below:
  // click-to-wake is a setting, and an X4 battery power-off cuts all power, so
  // only SD state survives to the next boot.
  const bool wakeHoldVerified = wakeupReason != HalGPIO::WakeupReason::PowerButton || gpio.verifyPowerButtonWakeup();

  // X4 Pro and X4 Classic both map BTN_UP to GPIO0 — an ESP32-S3 boot strap — so
  // gate recovery on the non-strap Down key (GPIO7) to avoid a stuck-in-recovery loop.
  const auto recoveryButton = (BoardConfig::isX4Pro() || BoardConfig::isX4Classic()) ? MappedInputManager::Button::Down
                                                                                     : MappedInputManager::Button::Up;
  const bool recoveryFirmwareMode = wakeupReason == HalGPIO::WakeupReason::PowerButton && !BoardConfig::isPaperMono() &&
                                    mappedInputManager.isPressed(recoveryButton);

  halTiltSensor.begin();
  halClock.begin();

#if FREEINK_DEVICE_X4 || FREEINK_DEVICE_X3
  LOG_INF("MAIN", "Hardware detect: %s", gpio.deviceIsX3() ? "X3" : "X4");
#else
  LOG_INF("MAIN", "Device: %s", BoardConfig::ACTIVE.name);
#endif

  // SD Card Initialization
  // We need 6 open files concurrently when parsing a new chapter
  if (!Storage.begin()) {
    LOG_ERR("MAIN", "SD card initialization failed");
    setupDisplayAndFonts(isSilentReboot);
    activityManager.goToFullScreenMessage("SD card error", EpdFontFamily::BOLD);
    return;
  }
  // A virgin card has no /.crosspoint until the first PersistableStore save
  // happens to run (that path mkdirs for itself), and every plain HalFile
  // writer -- the game saves, the player identity -- just opens into it and
  // fails. On the first card the Sticky ever saw, that meant every game save
  // silently vanished until a store write happened to run first. Create it at
  // mount, idempotently, so no writer depends on which save ran first.
  Storage.mkdir("/.crosspoint");
  if (!Storage.ensureDirectoryExists("/FLASHCARDS")) LOG_ERR("MAIN", "Cannot create /FLASHCARDS");

  // Prices the sleep we just came out of, if there was one. Reads the gauge,
  // appends a line, clears the mark; silent when there is nothing to price.
  powerprobe::afterBoot();

  HalSystem::checkPanic();

  APP_STATE.loadFromFile();
  const bool isSleepWake = wakeupReason == HalGPIO::WakeupReason::PowerButton;
  const bool isPersistedSleepWake = isSleepWake && !APP_STATE.showBootScreen;

  if (recoveryFirmwareMode) {
    LOG_INF("MAIN", "Recovery firmware mode (%s + POWER held at boot)",
            (BoardConfig::isX4Pro() || BoardConfig::isX4Classic()) ? "DOWN" : "UP");
  }

  // Touch boards default the reader menu to the toolbar overlay instead of the
  // full-screen list. Seeded before the load: fromJson() falls back to the
  // in-memory value only when the file carries no readerMenuStyle key, so a
  // user's saved choice (either style) still wins.
  if (gpio.hasTouch()) {
    SETTINGS.readerMenuStyle = CrossPointSettings::READER_MENU_TOOLBAR;
  }
  SETTINGS.loadFromFile();
  bleturner::begin(pageturner::host, SETTINGS.ble);
  // After checkPanic() so the panic record is still there to read, and after
  // the settings so the toggle is known; reads one card file, never the radio.
  // Upstream moved SETTINGS.loadFromFile()
  // below the touch readerMenuStyle seeding, so this moved with it rather than
  // reading settings that were not loaded yet.
  devreport::begin(rebootedFromPanic, panicReasonRecorded);
  // Push the saved timezone's POSIX rule into the clock (migrating the legacy
  // UTC-offset setting on first boot after the update).
  timezones::applyToClock();
  I18N.setLanguage(static_cast<Language>(SETTINGS.language));
  if (SETTINGS.languagePack[0]) I18N.loadLanguagePack(SETTINGS.languagePack);
  if (dictionarydefaults::apply(SETTINGS)) SETTINGS.saveToFile();
  UITheme::getInstance().reload();
  ButtonNavigator::setMappedInputManager(mappedInputManager);
  pluginevents::refreshSubscriptions();
  // Restore the monotonic clock floor before anything reads time() (event
  // timestamps, loan-expiry checks).
  trustedtime::init();

  // Frontlight PWM up (no-op on boards without one). Brightness and warmth are
  // always restored from persisted settings, but the light itself comes up DARK
  // here and is turned on, if at all, only after the wake switch below.
  //
  // begin() still runs on every boot regardless: it releases any pad hold the
  // last sleep latched, re-attaches the LEDC channels and drives them to zero,
  // which is what makes "off" a driven level rather than whatever the reset
  // left behind. Skipping it on the sleeping paths would be trusting a pad we
  // never wrote. See FrontlightManager::begin and its releaseOnWake comment.
  // Designated, not positional: inserting or reordering a field in Saved would
  // otherwise rebind all three values here while the comments still read right.
  const wakepolicy::Saved savedLight = {
      .lightOn = SETTINGS.frontlightOn != 0,
      .restoreOnWake = SETTINGS.frontlightRestoreOnWake != 0,
      .silentRebootLightOn = silentRebootLightOn,
  };
  wakepolicy::Boot bootKind = isSilentReboot ? wakepolicy::Boot::Silent : wakepolicy::Boot::User;
#if CROSSPLAY_CAN_ARM_TIMER
  // An unattended timer wake overrides other boot classifications:
  // see the note on Boot::Unattended. Guarded because the simulator links its
  // own HalGPIO, which has no Timer reason at all.
  if (wakeupReason == HalGPIO::WakeupReason::Timer) bootKind = wakepolicy::Boot::Unattended;
  // The same boot, arriving without its wake reason. See unattendedWakeMagic:
  // an aborted sleep entry or a reset during a timer wake reboots into
  // Other, which is otherwise a person's reboot. Narrowed to Other on purpose
  // -- AfterUSBPower is somebody plugging a cable in, AfterFlash is somebody
  // flashing, and PowerButton is somebody pressing.
  //
  // A panic is deliberately NOT unattended. It is rare, it is not the 4am
  // refresh this rule exists for, and swallowing it would leave a device to
  // crash-loop with nothing on the glass ever saying so. The crash report is
  // worth a lit panel.
  if (startedUnattended && wakeupReason == HalGPIO::WakeupReason::Other && !rebootedFromPanic) {
    bootKind = wakepolicy::Boot::Unattended;
  }
#else
  (void)startedUnattended;
#endif
  Frontlight.begin(SETTINGS.frontlightBrightness, SETTINGS.frontlightWarmth, /*on=*/false);

  switch (wakeupReason) {
    case HalGPIO::WakeupReason::PowerButton:
#if CROSSPOINT_DEV_SERIAL_BRIDGE
      // A bridge-driven desk device has no finger to hold the button through
      // the wake check, and boards without USB detect (Sticky) classify every
      // cold boot as PowerButton -- so a dev build would deep-sleep on every
      // reset before the bridge could speak. Dev builds boot straight
      // through; release builds keep the real gate.
      LOG_DBG("MAIN", "Dev bridge build: skipping power button verification");
      break;
#else
      if (!powermenu::acceptsWake(static_cast<powermenu::WakeMode>(SETTINGS.powerWakeMode), wakeHoldVerified)) {
        LOG_DBG("MAIN", "Power-button wake not held through verification, sleeping");
        powerprobe::beforeSleep();
        Storage.prepareForDeepSleep();
        startDeepSleepArmed(resleepTimerMicros());
      }
      wakePowerReleasePending = true;
      break;
#endif
#if CROSSPLAY_CAN_ARM_TIMER
    case HalGPIO::WakeupReason::Timer: {
      unattendedWakeMagic = UNATTENDED_WAKE_MAGIC;
      LOG_DBG("MAIN", "Timer wake: returning to sleep");
      powerprobe::beforeSleep();
      Storage.prepareForDeepSleep();
      startDeepSleepArmed(kTimerWakeMicros);
      break;
    }
#endif

    case HalGPIO::WakeupReason::AfterUSBPower:
      // Most devices return to sleep after a USB-powered cold boot.
      LOG_DBG("MAIN", "Wakeup reason: After USB Power");
#if FREEINK_DEVICE_X4PRO || FREEINK_DEVICE_X4CLASSIC || FREEINK_DEVICE_PAPERMONO || FREEINK_DEVICE_EEGO_A4 || \
    FREEINK_DEVICE_METALIO_EINK4
      // X4 Pro must stay awake so USB Serial/JTAG remains available after leaving
      // USB Drive and reconnecting the cable. Paper Mono has no armable GPIO wake
      // (its button is behind the PMIC). Metalio also needs native USB available
      // after a USB-powered boot. EEGO A4's post-flash reset reads as
      // POWERON (native-USB), so a flash would otherwise be misclassified as a
      // USB-power cold boot and sleep. Sleeping any of these here would strand
      // the device in a USB-replug boot loop (or sleep right after a flash).
      break;
#else
      powerprobe::beforeSleep();
      Storage.prepareForDeepSleep();
      startDeepSleepArmed(resleepTimerMicros());
      break;
#endif
    case HalGPIO::WakeupReason::AfterFlash:
      // After flashing, just proceed to boot
    case HalGPIO::WakeupReason::Other:
    default:
      break;
  }

  // The light, and only now. Every branch above that decided to go back to
  // sleep did so through startDeepSleepArmed(), which does not return, so a
  // boot that never shows anybody a UI never reaches this line -- the ghost
  // power-button wake that failed its hold check and the USB-power cold boot
  // as well as timer wakes. The wake policy also suppresses unattended light restoration.
  if (wakepolicy::restoreFrontlight(bootKind, savedLight)) {
    Frontlight.setOn(true);
  }
  // Logged because this is the most consequential branch in the boot path and
  // it has no visible effect anybody can report except in a dark room, in a
  // subsystem whose whole history is silent failure. /api/dev/log answers the
  // next report without asking anyone what they did.
  LOG_DBG("LIGHT", "Wake policy: boot=%d ui=%d light=%d (saved on=%d restore=%d)", static_cast<int>(bootKind),
          wakepolicy::presentsUi(bootKind) ? 1 : 0, wakepolicy::restoreFrontlight(bootKind, savedLight) ? 1 : 0,
          savedLight.lightOn ? 1 : 0, savedLight.restoreOnWake ? 1 : 0);

  // And here the unattended boot ends, without ever having shown anybody
  // anything. It has the display and the fonts it needs to repaint the sleep
  // screen and nothing beyond that: no splash, no home screen, no book.
  //
  if (!wakepolicy::presentsUi(bootKind)) {
    LOG_INF("MAIN", "Unattended wake: repainting the sleep screen and going straight back down");
    setupDisplayAndFonts(/*seamless=*/true);
    enterDeepSleep(/*fromTimeout=*/false, /*unattended=*/true);
    return;  // startDeepSleepArmed() does not return; this is for the reader
  }
  frontlightschedule::poll();

  // First serial output only here to avoid timing inconsistencies for power button press duration verification
  LOG_DBG("MAIN", "Starting CrossNext version " CROSSPOINT_VERSION);

  // Resolve the single boot-presentation decision. Skipping the splash also
  // skips the panel-clearing pass and the X3 initial-full-sync arming (see
  // HalDisplay::begin), so the first paint is FAST_REFRESH (~500ms) over the
  // retained frame and input dispatches against a visible UI.
  // Only a verified deep-sleep wake may use the one-shot persisted flag.
  // Otherwise a stale flag could suppress the splash on a cold boot.
  const BootResume resume = isSilentReboot         ? BootResume::Silent
                            : isPersistedSleepWake ? BootResume::SplashlessWake
                                                   : BootResume::Splash;
  bool allowFastInitialReaderRefresh = false;
  bool needsWakeRefresh = false;

  setupDisplayAndFonts(resume != BootResume::Splash);

  switch (resume) {
    case BootResume::Silent:
      // Splash skipped: the routing block below picks the target activity; the
      // panel keeps showing the pre-reboot popup until that first paint lands.
      break;
    case BootResume::SplashlessWake:
      // One-shot flag: re-arm the splash for the next ordinary boot. Save
      // before any painting so a hang in the blocking paint path can't strand
      // us in a splashless-with-no-frame loop on the next boot.
      APP_STATE.showBootScreen = true;
      APP_STATE.saveToFile();
      if (loadSleepFrameBuffer(gpio.deviceIsX3())) {
        if (gpio.deviceIsX3()) {
          // begin() clears the X3 controller RAM, so restore the saved frame as
          // the baseline for the first reader paint without refreshing the panel.
          renderer.cleanupGrayscaleWithFrameBuffer();
          allowFastInitialReaderRefresh = true;
        }
      } else {
        // Clean the retained sleep image as part of the first Home paint.
        needsWakeRefresh = true;
      }
      break;
    case BootResume::Splash:
      activityManager.goToBoot();
      break;
  }

  // Output polarity is resolved per render by ActivityManager (night mode
  // inverts only the reading surfaces), so nothing to restore here.

  if (recoveryFirmwareMode) {
    // Skip normal home/reader routing: jump straight into the SD firmware picker.
    activityManager.replaceActivity(
        std::make_unique<SdFirmwareUpdateActivity>(renderer, mappedInputManager, /*recoveryMode=*/true));
  } else if (rebootedFromPanic) {
    // If we rebooted from a panic, go to crash report screen to show the panic info
    activityManager.goToCrashReport();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_READER &&
             !APP_STATE.openEpubPath.empty()) {
    activityManager.goToReader(APP_STATE.openEpubPath);
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_APP &&
             shelf::resumeFromWake(renderer, mappedInputManager)) {
    // Back into the shelf app that handed its card to a USB host (Wikipedia's
    // install screen), now that the host has let go.
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_JOIN_NETWORK) {
    // Rebooted on the way *into* File Transfer > Join Network for a fresh heap;
    // resume that flow directly instead of landing on home.
    activityManager.goToJoinNetwork();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_SETTINGS) {
    // Back out of the WiFi rows and the user is where they left off, not on Home.
    activityManager.goToSettings();
  } else if (resume == BootResume::Silent) {
    // target == home (or reader with no open book): land on home — don't fall
    // through to the sleep-wake "resume reader" logic, which fires on stale
    // openEpubPath + lastSleepFromReader from a prior session.
    activityManager.goHome();
  } else if (resume == BootResume::SplashlessWake && !mappedInputManager.isPressed(MappedInputManager::Button::Back) &&
             shelf::resumeFromWake(renderer, mappedInputManager)) {
    // Woke from a sleep taken inside a game or app: back into it. Only on a
    // verified sleep wake, so a cold boot cannot resume off a stale card; and
    // not while Back is held, which is the same escape hatch the reader has for
    // an activity that will not load. Sleeping in a game is the common way to
    // put this device down, and Home is not where the user left off.
  } else if (APP_STATE.openEpubPath.empty() || !APP_STATE.lastSleepFromReader ||
             mappedInputManager.isPressed(MappedInputManager::Button::Back) || APP_STATE.readerActivityLoadCount > 0) {
    // Boot to home screen if no book is open, last sleep was not from reader, back button is held, or reader activity
    // crashed (indicated by readerActivityLoadCount > 0)
    activityManager.goHome(HomeMenuItem::NONE, needsWakeRefresh);
  } else {
    // Clear app state to avoid getting into a boot loop if the epub doesn't load
    const auto path = APP_STATE.openEpubPath;
    APP_STATE.openEpubPath = "";
    APP_STATE.readerActivityLoadCount++;
    APP_STATE.saveToFile();
    bool bookOrbitWakeSync = false;
    if (resume == BootResume::SplashlessWake && FsHelpers::hasEpubExtension(std::string_view{path})) {
      const auto& account = bookorbit::Store::get();
      bookOrbitWakeSync = account.syncOnWake && account.configured() && powerManager.getBatteryPercentage() >= 10;
    }
    activityManager.goToReader(path, allowFastInitialReaderRefresh, bookOrbitWakeSync);
  }

  if (resume == BootResume::Silent) {
    // Block until the first paint physically completes. refreshDisplay()
    // waits on the panel BUSY pin so when this returns the user can see the
    // new activity. Without the wait, an edge captured by gpio.update()
    // during boot dispatches against an invisible Home and the default
    // selectorIndex=0 opens the most-recent book.
    activityManager.requestUpdateAndWait();
    // Absorb any button held at this point into currentState as a non-edge:
    // two gpio.update() calls separated by > InputManager's 5ms debounce
    // transition the held bit through lastDebounceTime into currentState
    // without setting pressedEvents, so the first loop()'s own gpio.update()
    // sees state == currentState and emits nothing.
    gpio.update();
    delay(10);
    gpio.update();
  }

  // Last, and non-blocking: storage is mounted by now (the setting and the
  // credentials are both files on the card) and boot must not wait on an AP.
  devmode::begin();

  lastActivityTime = millis();
  allowSleepAt = lastActivityTime + 2000;
}

#if defined(SIMULATOR)
// The simulator's HWCDC shim writes to stderr: no ring, nothing to fill, and no
// availableForWrite() to ask.
static bool pacedWrite(const uint8_t* data, const size_t len, unsigned long) {
  logSerial.write(data, len);
  return true;
}
static bool pacedLine(const char* text, unsigned long) {
  logSerial.print(text);
  return true;
}
#else
// The release path's own writeAll. The dev bridge has one in DevSerialBridge.cpp
// and this file cannot reach it, because the bridge is compiled out of exactly
// the builds that ship -- which is how the release path kept the unguarded
// version long after the bridge was fixed. EVERY write on this path goes
// through here: a paced payload followed by a raw printf() terminator is still
// a raw printf() into the fullest ring of the whole transfer.
static bool pacedWrite(const uint8_t* data, const size_t len, const unsigned long timeoutMs) {
  size_t sent = 0;
  const unsigned long deadline = millis() + timeoutMs;
  while (sent < len && static_cast<long>(millis() - deadline) < 0) {
    const int space = logSerial.availableForWrite();
    if (space <= 0) {
      delay(2);
      continue;
    }
    const size_t want = static_cast<size_t>(space) < len - sent ? static_cast<size_t>(space) : len - sent;
    const size_t n = logSerial.write(data + sent, want);
    if (n == 0) {
      delay(2);
      continue;
    }
    sent += n;
  }
  return sent == len;
}
static bool pacedLine(const char* text, const unsigned long timeoutMs) {
  return pacedWrite(reinterpret_cast<const uint8_t*>(text), strlen(text), timeoutMs);
}
#endif

void loop() {
  static unsigned long maxLoopDuration = 0;
  const unsigned long loopStartTime = millis();
  static unsigned long lastMemPrint = 0;
#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 2
  static unsigned long loopPasses = 0;
  ++loopPasses;
#endif

  gpio.setSharedConfirmPowerShortPressEmitsPower(SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP);
  mappedInputManager.setReaderTextContext(activityManager.readerTextInputActive());
  mappedInputManager.update();

  // Bluetooth page turner, before the USB drive's early return: a card handed to USB stops the radio
  // before anything else.
  bleturner::Scene scene{};
  // Home counts only for builds whose radio may start there (the S3 profile, RadioPolicy.h).
  const bool homeShown = activityManager.isForegroundHomeShown();
  const bool remoteContext = activityManager.isRemoteReaderContext();
  scene.where = remoteContext                              ? bleturner::Where::Reader
                : homeShown                                ? bleturner::Where::Home
                : activityManager.isRemoteControlContext() ? bleturner::Where::Interface
                                                           : bleturner::Where::Elsewhere;
  scene.visit = activityManager.visit();
  scene.pageShown = activityManager.isRemoteControlShown();
  scene.passiveRemoteLink = scene.where == bleturner::Where::Elsewhere && activityManager.isPassiveRemoteContext();
  scene.storageBusy = activityManager.requiresExclusiveStorageLoop();
  scene.localKey = gpio.wasAnyPressed() || gpio.wasAnyReleased() || gpio.wasTouchActivity();
  scene.wifiOn = WiFi.getMode() != WIFI_MODE_NULL;
  if (scene.localKey) activityManager.cancelPendingRemoteTurns();
  const bool remoteActed = bleturner::tick(scene);
  if (remoteActed && SETTINGS.ble.peerAddr[0] == '\0') {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) bleturner::rememberLinkedRemote();
  }

  if (activityManager.requiresExclusiveStorageLoop()) {
    // USB Drive handed the raw SD card to the host. Do not run screenshots,
    // sleep, shortcuts, or normal navigation while its filesystem is detached.
    activityManager.loop();
    if (activityManager.preventAutoSleep()) {
      powerManager.setPowerSaving(false);
      delay(10);
    } else {
      // No host is active, so a slower loop is safe. The activity itself times
      // out the raw-storage handoff rather than entering deep sleep detached.
      powerManager.setPowerSaving(true);
      delay(50);
    }
    return;
  }

  halTiltSensor.update(SETTINGS.tiltPageTurn, SETTINGS.orientation, activityManager.isReaderActivity());

  // Under the render lock, so a step never overlaps the themes' gauge reads.
  static bool gaugeCapacityPending = true;
  if (gaugeCapacityPending) {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) gaugeCapacityPending = BatteryMonitor::loadDesignCapacity();
  }

  renderer.setFadingFix(SETTINGS.fadingFix);

  // Every 60s, not 10, and at DBG. The RTC log ring is SIXTEEN lines, so a
  // ten-second heartbeat flushed the whole thing every 160 seconds -- which is
  // what made /api/dev/log and /api/dev/crash useless for diagnosing anything
  // that had already happened. This one was worse than the web server's twin:
  // LOG_INF ships in gh_release_* at LOG_LEVEL=1, so it was erasing crash tails
  // on users' devices, not just on desks. Heap trend at 60s is just as useful.
  // The ROM console does not depend on Arduino USB CDC's connection state.
  if ((Serial || FREEINK_LOG_TRANSPORT == FREEINK_LOG_TRANSPORT_ROM_PRINTF) && millis() - lastMemPrint >= 60000) {
    const auto heap = HalMemory::getInternalHeap();
    LOG_DBG("MEM", "Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes", heap.freeBytes,
            heap.totalBytes, heap.minFreeBytes, heap.largestBlockBytes);
#ifdef BOARD_HAS_PSRAM
    const auto psram = HalMemory::getPsramHeap();
    LOG_DBG("MEM", "PSRAM: Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes",
            psram.freeBytes, psram.totalBytes, psram.minFreeBytes, psram.largestBlockBytes);
#endif
#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 2
    LOG_DBG("LOOP", "Passes: elapsed=%lums count=%lu", millis() - lastMemPrint, loopPasses);
    loopPasses = 0;
#endif
    lastMemPrint = millis();
  }

  // A background Wi-Fi join waits until BLE has returned its controller memory.
  if (!devmode::inhibitsSleep() || bleturner::stopNow(0)) devmode::update();

#if CROSSPOINT_DEV_SERIAL_BRIDGE
  // Dev builds route all serial commands (screenshot included) through the
  // bridge on the board's own transport, so exactly one reader owns the
  // stream.
  devbridge::update();
#else
  // Handle incoming serial commands,
  // nb: we use logSerial from logging to avoid deprecation warnings
  if (logSerial.available() > 0) {
    String line = logSerial.readStringUntil('\n');
    if (line.startsWith("CMD:")) {
      String cmd = line.substring(4);
      cmd.trim();
      if (cmd == "SCREENSHOT") {
        const uint32_t bufferSize = display.getBufferSize();
        const uint8_t* buf = display.getFrameBuffer();
        if (buf == nullptr) {
          // Say so. Silence here is indistinguishable at the host from a wedged
          // cable, and it costs the caller the full screenshot timeout to learn
          // nothing.
          pacedLine("ERR SCREENSHOT no framebuffer\n", 1000);
        } else {
          char head[48];
          snprintf(head, sizeof(head), "SCREENSHOT_START:%u\n", bufferSize);
          // Checked, not fired and forgotten: a header that went out short
          // hands the host a truncated digit string to parse as the frame
          // length, and 48KB of payload it cannot frame follows it.
          if (!pacedLine(head, 1000)) {
            LOG_ERR("MAIN", "screenshot: header did not go out");
          } else if (pacedWrite(buf, bufferSize, 5000)) {
            pacedLine("SCREENSHOT_END\n", 1000);
          } else {
            // The terminator ONLY when every byte went. Printing it anyway
            // tells the host a short frame is a whole one, which it then saves
            // with this very text over the image tail.
            pacedLine("\nERR SCREENSHOT truncated\n", 1000);
          }
        }
      }
    }
  }
#endif

  // Check for any user activity (button press or release) or active background work
  applyEdgeLight(mappedInputManager.edgeLightEvent());
  saveEdgeLight();
  frontlightschedule::poll();
  // devmode::holdsRadio() counts as activity. Deep sleep on this chip is a full
  // reset, so a sleeping device does not merely idle -- it leaves the network
  // and cannot be woken from it. A development device that disappears after the
  // sleep timeout is not one, and the cost is confined to devices whose owner
  // deliberately switched Developer Mode on.
  if (gpio.wasAnyPressed() || gpio.wasAnyReleased() || gpio.wasTouchActivity() ||
      mappedInputManager.homeButtonAction() != HomeButtonAction::Ignore || halTiltSensor.hadActivity() || remoteActed ||
      activityManager.preventAutoSleep()) {
    lastActivityTime = millis();         // Reset inactivity timer
    powerManager.setPowerSaving(false);  // Restore normal CPU frequency on user activity
  }

  // Consume the release of the power gesture that woke the reader.
  if (wakePowerReleasePending) {
    if (!gpio.isPressed(HalGPIO::BTN_POWER)) {
      wakePowerReleasePending = false;
      if (bookOrbitWakeRequested) {
        bookOrbitWakeRequested = false;
        lastActivityTime = millis();
        allowSleepAt = lastActivityTime + 250;
      }
      return;
    }
    if (bookOrbitWakeRequested) return;
  }

  static bool screenshotButtonsReleased = true;
  static bool screenshotComboActive = false;
  if ((!BoardConfig::hasTouch() || sideNavigates(SETTINGS.sideRightAction)) && gpio.isPressed(HalGPIO::BTN_POWER) &&
      gpio.isPressed(HalGPIO::BTN_DOWN)) {
    screenshotComboActive = true;
    if (screenshotButtonsReleased) {
      screenshotButtonsReleased = false;
      {
        RenderLock lock;
        ScreenshotUtil::takeScreenshot(renderer);
      }
    }
    return;
  }
  if (screenshotComboActive) {
    if (gpio.isPressed(HalGPIO::BTN_POWER)) return;
    if (gpio.wasReleased(HalGPIO::BTN_POWER)) {
      screenshotButtonsReleased = true;
      screenshotComboActive = false;
      return;
    }
    screenshotButtonsReleased = true;
    screenshotComboActive = false;
  }

  if (BoardConfig::hasTouch()) {
    const auto powerAction = powermenu::take();
    if (powerAction != powermenu::Action::None) {
      if (powerAction == powermenu::Action::Restart) {
        saveEdgeLight(true);
        activityManager.prepareForSleep();
        trustedtime::note();
        activityManager.prepareForRestart();
        Storage.prepareForDeepSleep();
        LOG_INF("POWER", "Restart requested");
        ESP.restart();
      } else {
        if (powerAction == powermenu::Action::Off) powerManager.requestPowerOff();
        enterDeepSleep(false, false, powerAction == powermenu::Action::Off);
      }
      return;
    }
    static powermenu::ButtonPolicy powerButton;
    const auto physicalPress =
        powerButton.update(gpio.isPressed(HalGPIO::BTN_POWER), gpio.wasReleased(HalGPIO::BTN_POWER),
                           gpio.getPowerButtonHeldTime(), millis() >= allowSleepAt);
    const auto press = mappedInputManager.remotePowerClick() && millis() >= allowSleepAt
                           ? powermenu::ButtonAction::ShortPress
                           : physicalPress;
    switch (powermenu::configuredAction(press, SETTINGS.touchPowerShortAction, SETTINGS.touchPowerLongAction)) {
      case powermenu::PressAction::Sleep:
        enterDeepSleep();
        return;
      case powermenu::PressAction::Menu:
        if (std::strcmp(activityManager.currentActivityName(), "PowerMenu") == 0) break;
        if (auto menu = makeUniqueNoThrow<PowerMenuActivity>(renderer, mappedInputManager))
          activityManager.pushActivity(std::move(menu));
        else
          LOG_ERR("POWER", "OOM: power menu");
        break;
      case powermenu::PressAction::ToggleLight:
        toggleFrontlight();
        break;
      case powermenu::PressAction::Warmth:
        toggleWarmFrontlight();
        break;
      case powermenu::PressAction::Refresh:
        mappedInputManager.setGlobalHomeAction(HomeButtonAction::Refresh);
        break;
      case powermenu::PressAction::Home:
        mappedInputManager.setGlobalHomeAction(HomeButtonAction::Home);
        break;
      case powermenu::PressAction::Ignore:
      case powermenu::PressAction::Count:
        break;
    }
  }

  // Consume the second X4 Pro power-button release so it does not also run a
  // configured short-power action after toggling the frontlight.
  if (!BoardConfig::hasTouch() && handleX4ProFrontlightDoubleClick()) {
    return;
  }

  const bool x4ProDoubleClickPwrLight =
      !BoardConfig::hasTouch() && BoardConfig::isX4Pro() && SETTINGS.doubleClickPwrLight;

#if FREEINK_CAP_TOUCH
  // A single X4 Pro power click becomes Confirm only after the frontlight
  // double-click window expires without a second click.
  mappedInputManager.setPowerConfirmClickFrame(false);
  if (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::PWR_CONFIRM && x4ProDoubleClickPwrLight) {
    if (lastX4ProPowerClickAt != 0 && millis() - lastX4ProPowerClickAt > X4PRO_POWER_DOUBLE_CLICK_MS) {
      lastX4ProPowerClickAt = 0;
      mappedInputManager.setPowerConfirmClickFrame(true);
    }
    // A release held too long to be a double-click candidate (but still within
    // the normal Confirm press duration) never reaches handleX4ProFrontlightDoubleClick's
    // click tracking above, so it needs its own Confirm check here.
    if (mappedInputManager.wasReleased(MappedInputManager::Button::Power) &&
        gpio.getPowerButtonHeldTime() > X4PRO_POWER_CLICK_MAX_HOLD_MS &&
        gpio.getPowerButtonHeldTime() <= SETTINGS.getPowerButtonDuration()) {
      mappedInputManager.setPowerConfirmClickFrame(true);
    }
  }
#endif

  // Same deferral for SLEEP: getPowerButtonDuration() drops to 10ms so a quick
  // tap sleeps the device, which otherwise fires on button-down and never lets
  // a second click land. Sleep only once the double-click window has passed.
  if (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP && x4ProDoubleClickPwrLight &&
      lastX4ProPowerClickAt != 0 && millis() - lastX4ProPowerClickAt > X4PRO_POWER_DOUBLE_CLICK_MS) {
    lastX4ProPowerClickAt = 0;
    enterDeepSleep();
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  // Developer Mode blocks DEEP SLEEP only, and deliberately does not touch
  // lastActivityTime. Pinning that also suppressed the idle CPU downclock and
  // held the loop at delay(10) instead of delay(50) -- so the device ran fast
  // AND never slept, which is a worse battery story than the panel promises and
  // a faster clock for anything grinding the pairing endpoint. Idle power
  // saving still engages; the device simply stays reachable.
  const unsigned long sleepTimeoutMs = SETTINGS.getSleepTimeoutMs();
  if (sleepTimeoutMs > 0 && !devmode::inhibitsSleep() && millis() - lastActivityTime >= sleepTimeoutMs) {
    LOG_DBG("SLP", "Auto-sleep triggered after %lu ms of inactivity", sleepTimeoutMs);
    enterDeepSleep(true);
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  // A hold that woke the device must be released before it can count as a new
  // in-app long press. Otherwise a user who keeps holding after wake would put
  // the device straight back to sleep once allowSleepAt expires.
  static bool powerReleasedSinceWake = false;
  if (!gpio.isPressed(HalGPIO::BTN_POWER)) powerReleasedSinceWake = true;

  // On X4 Pro with SLEEP, a press still within the click window is a
  // double-click candidate — let it be released and evaluated above instead
  // of sleeping on button-down.
  const bool x4ProAwaitingClickWindow = x4ProDoubleClickPwrLight &&
                                        SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP &&
                                        gpio.getPowerButtonHeldTime() <= X4PRO_POWER_CLICK_MAX_HOLD_MS;

  if (!BoardConfig::hasTouch() && !x4ProAwaitingClickWindow && powerReleasedSinceWake && millis() >= allowSleepAt &&
      gpio.isPressed(HalGPIO::BTN_POWER) && gpio.getPowerButtonHeldTime() > SETTINGS.getPowerButtonDuration()) {
    // If the screenshot combination is potentially being pressed, don't sleep
    if (gpio.isPressed(HalGPIO::BTN_DOWN)) {
      return;
    }
    LOG_DBG("MAIN", "Power button held %lums, sleeping", gpio.getPowerButtonHeldTime());
    enterDeepSleep();
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

#if FREEINK_DEVICE_PAPERMONO
  // Paper Mono reports the PMIC power button as a one-tick click, so the held
  // path above cannot fire. With the default Ignore action, retain the normal
  // power-button meaning and shut down; explicit alternate bindings still win.
  if ((SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP ||
       SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::IGNORE) &&
      millis() >= allowSleepAt && mappedInputManager.wasReleased(MappedInputManager::Button::Power)) {
    enterDeepSleep();
    return;
  }
#endif

  if (mappedInputManager.sideButtonAction() == SideButtonAction::Sleep && millis() >= allowSleepAt) {
    enterDeepSleep();
    return;
  }

  // Refresh screen when power button is short-pressed with FORCE_REFRESH setting.
  const char* shortcutTitle = home_button::opensShortcut(mappedInputManager.homeButtonAction())
                                  ? home_button::shortcutTarget(mappedInputManager.homeButtonAction())
                              : mappedInputManager.sideButtonAction() == SideButtonAction::OpenShortcut
                                  ? side_button::shortcutTarget(mappedInputManager.sideButtonKey())
                                  : nullptr;
  if (shortcutTitle) {
    openShelfShortcut(shortcutTitle);
  }
  if (mappedInputManager.homeButtonAction() == HomeButtonAction::ToggleTouchscreen && gpio.hasHomeKey()) {
    SETTINGS.touchScreenLocked = SETTINGS.touchScreenLocked ? 0 : 1;
    mappedInputManager.swallowCurrentTouch();
    mappedInputManager.resetHomeButtonInput();
    SETTINGS.saveToFile();
    activityManager.requestUpdate();
  }
  const bool lightPanelOpen = std::strcmp(activityManager.currentActivityName(), "FrontlightPanel") == 0;
  if (!lightPanelOpen && mappedInputManager.sideButtonAction() == SideButtonAction::ToggleWarmth)
    toggleWarmFrontlight();
  if (!lightPanelOpen && mappedInputManager.homeButtonAction() == HomeButtonAction::ToggleFrontlight) {
    toggleFrontlight();
  }
  if (mappedInputManager.homeButtonAction() == HomeButtonAction::Refresh ||
      (!BoardConfig::hasTouch() && SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FORCE_REFRESH &&
       mappedInputManager.wasReleased(MappedInputManager::Button::Power))) {
    LOG_DBG("MAIN", "Manual screen refresh triggered");
    if (!activityManager.handleForcedRefresh()) {
      RenderLock lock;
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
  }

  // Refresh the battery icon when USB is plugged or unplugged.
  // Placed after sleep guards so we never queue a render that won't be processed.
  // Not while reading: there a repaint is a full page re-render (visible
  // flash, the AA pass re-running, and a frontlight dip under the refresh
  // load); the reader's status bar picks the charging state up on the next
  // page turn instead. A visible quick sheet refreshes independently of the
  // reader suspended beneath it.
  if (gpio.wasUsbStateChanged() && (!activityManager.isReaderActivity() ||
                                    std::strcmp(activityManager.currentActivityName(), "FrontlightPanel") == 0)) {
    activityManager.requestUpdate();
  }

  // While on external power the percent climbs with no user interaction to
  // repaint it (gauge boards like the X4 Pro report SoC continuously), so poll
  // for a change once a minute. Off-charger the percent moves too slowly to
  // justify unsolicited e-ink refreshes.
  if (gpio.isUsbConnected()) {
    static unsigned long lastBatteryPollTime = 0UL;
    static uint16_t lastBatteryPercent = 0xFFFF;
    if (millis() - lastBatteryPollTime >= 60000UL) {
      lastBatteryPollTime = millis();
      const uint16_t percent = powerManager.getBatteryPercentage();
      if (lastBatteryPercent != 0xFFFF && percent != lastBatteryPercent) {
        activityManager.requestUpdate();
      }
      lastBatteryPercent = percent;
    }
  }

  const unsigned long activityStartTime = millis();
  activityManager.loop();
  const unsigned long activityDuration = millis() - activityStartTime;

  const unsigned long loopDuration = millis() - loopStartTime;
  if (loopDuration > maxLoopDuration) {
    maxLoopDuration = loopDuration;
    if (maxLoopDuration > 50) {
      LOG_DBG("LOOP", "New max loop duration: %lu ms (activity: %lu ms)", maxLoopDuration, activityDuration);
    }
  }

  bool skipLoopDelay = false;
  bool preventAutoSleep = false;
  std::optional<uint32_t> activityDelay;
  const uint32_t now = millis();
  loopdeadline::Deadline next(now);
  if (edgeLightDirty) next.after(edgeLightChangedAt, 1500);
  {
    RenderLock lock(RenderLock::Mode::Try);
    if (!lock.ownsLock()) {
      // Rendering owns mutable activity state; retry without delaying input.
#ifdef SIMULATOR
      delay(loopdeadline::LEGACY_POLL_MS);
#else
      gpio.waitForActivity(loopdeadline::LEGACY_POLL_MS);
#endif
      return;
    }
    skipLoopDelay = activityManager.skipLoopDelay();
    preventAutoSleep = activityManager.preventAutoSleep();
    activityDelay = activityManager.nextLoopWakeDelayMs(now);
  }

  if (skipLoopDelay) {
    powerManager.setPowerSaving(false);
    yield();
    return;
  }

  const uint32_t idleElapsed = now - uint32_t(lastActivityTime);
  const uint32_t powerSavingAt = activityDelay ? HalPowerManager::IDLE_POWER_SAVING_MS : loopdeadline::LEGACY_IDLE_MS;
  powerManager.setPowerSaving(idleElapsed >= powerSavingAt && !pageturner::holdsCpu.load());
  if (bleturner::holdsHeap())
    next.limit(20);
  else if (SETTINGS.ble.enabled && remoteContext)
    next.limit(250);
  if (activityDelay) {
    next.limit(*activityDelay);
  } else {
    next.limit(idleElapsed >= loopdeadline::LEGACY_IDLE_MS ? loopdeadline::LEGACY_IDLE_POLL_MS
                                                           : loopdeadline::LEGACY_POLL_MS);
  }
  if (!preventAutoSleep && idleElapsed < powerSavingAt) {
    next.after(lastActivityTime, powerSavingAt);
  }
  if (sleepTimeoutMs > 0 && !preventAutoSleep && !devmode::inhibitsSleep()) {
    next.after(lastActivityTime, sleepTimeoutMs);
  }
  if (x4ProDoubleClickPwrLight && lastX4ProPowerClickAt != 0 &&
      (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP ||
       SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::PWR_CONFIRM)) {
    next.after(lastX4ProPowerClickAt, X4PRO_POWER_DOUBLE_CLICK_MS + 1);
  }

  // Serial commands and tilt sampling have no activity semaphore edge.
#if CROSSPOINT_DEV_SERIAL_BRIDGE
  next.limit(loopdeadline::LEGACY_POLL_MS);
#else
  if (Serial || gpio.isUsbConnected()) next.limit(50);
  if (devmode::inhibitsSleep()) next.limit(loopdeadline::LEGACY_POLL_MS);
#endif
  if (SETTINGS.tiltPageTurn && activityManager.isReaderActivity() && halTiltSensor.isAvailable()) next.limit(50);
  next.limit(mappedInputManager.nextActionDelayMs(now, next.delayMs()));
#ifdef SIMULATOR
  // SDL input is polled by the simulator HAL, without device GPIO interrupts.
  delay(std::min(next.delayMs(), loopdeadline::LEGACY_POLL_MS));
#else
  gpio.waitForActivity(gpio.nextInputServiceDelayMs(next.delayMs()));
#endif
}
