#pragma once

#include "wled.h"
#include <type_traits> // Needed for std::is_same

#ifndef UM_MQTT_DEFERRED_QUEUE_DEFINED
#define UM_MQTT_DEFERRED_QUEUE_DEFINED
///////////////////////////////////////////////////////////////////////////////
// MqttDeferredQueue: hands MQTT messages from onMqttMessage() (runs on the
// AsyncTCP network task on ESP32) over to loop() (main loop task), so LED,
// relay and display state is only changed from the main loop.
// push() copies topic and payload; pop() hands both copies to the caller,
// who must release them with d_free(). Allocation happens outside the lock.
// When the queue is full, the newest message is dropped.
///////////////////////////////////////////////////////////////////////////////
class MqttDeferredQueue {
  public:
    static constexpr uint8_t SIZE = 8;

    ~MqttDeferredQueue() { clear(); }

    // Called from the network task.
    bool push(const char* topic, const char* payload) {
      char* t = dupStr(topic);
      char* p = dupStr(payload);
      bool stored = false;
      if (t && p) {
        lock();
        if (_count < SIZE) {
          uint8_t idx = (_head + _count) % SIZE;
          _topic[idx]   = t;
          _payload[idx] = p;
          _count++;
          stored = true;
        }
        unlock();
      }
      if (!stored) {
        d_free(t);
        d_free(p);
      }
      return stored;
    }

    // Called from loop(). On success the caller owns topic and payload.
    bool pop(char*& topic, char*& payload) {
      lock();
      if (_count == 0) {
        unlock();
        return false;
      }
      topic   = _topic[_head];
      payload = _payload[_head];
      _topic[_head]   = nullptr;
      _payload[_head] = nullptr;
      _head = (_head + 1) % SIZE;
      _count--;
      unlock();
      return true;
    }

    void clear() {
      char* t;
      char* p;
      while (pop(t, p)) {
        d_free(t);
        d_free(p);
      }
    }

  private:
    char* _topic[SIZE]   = {};
    char* _payload[SIZE] = {};
    uint8_t _head  = 0;
    uint8_t _count = 0;

    static char* dupStr(const char* s) {
      if (!s) return nullptr;
      size_t n = strlen(s) + 1;
      char* d = static_cast<char*>(d_malloc(n));
      if (d) memcpy(d, s, n);
      return d;
    }

#ifdef ARDUINO_ARCH_ESP32
    portMUX_TYPE _mux = portMUX_INITIALIZER_UNLOCKED;
    void lock()   { portENTER_CRITICAL(&_mux); }
    void unlock() { portEXIT_CRITICAL(&_mux); }
#else
    // ESP8266: network callbacks run between loop() iterations and never
    // preempt it, so no lock is needed.
    void lock()   {}
    void unlock() {}
#endif
};
#endif // UM_MQTT_DEFERRED_QUEUE_DEFINED

// Configuration defines with defaults
#ifndef HOUR_EFFECT_ENABLED_USERMOD
  #define HOUR_EFFECT_ENABLED_USERMOD false
#endif

#ifndef HOUR_EFFECT_ENABLED_3D_BLINK
  #define HOUR_EFFECT_ENABLED_3D_BLINK false
#endif

#ifndef HOUR_EFFECT_ENABLED_HOUR_EFFECT
  #define HOUR_EFFECT_ENABLED_HOUR_EFFECT false
#endif

#ifndef HOUR_EFFECT_ENABLE_NIGHT_MODE_POWER_OFF
  #define HOUR_EFFECT_ENABLE_NIGHT_MODE_POWER_OFF false
#endif

#ifndef HOUR_EFFECT_ENABLED_NIGHT_MODE_POWER_ON
  #define HOUR_EFFECT_ENABLED_NIGHT_MODE_POWER_ON false
#endif

#ifndef HOUR_EFFECT_ENABLE_PRESENCE_DURING_NIGHT_MODE
  #define HOUR_EFFECT_ENABLE_PRESENCE_DURING_NIGHT_MODE false
#endif

#ifndef HOUR_EFFECT_NIGHT_MODE_ON
  #define HOUR_EFFECT_NIGHT_MODE_ON 1
#endif

#ifndef HOUR_EFFECT_NIGHT_MODE_OFF
  #define HOUR_EFFECT_NIGHT_MODE_OFF 8
#endif

#ifndef HOUR_EFFECT_MQTT_PRESENCE
  #define HOUR_EFFECT_MQTT_PRESENCE ""
#endif

#ifndef HOUR_EFFECT_MQTT_PRESENCE_BLOCKER
  #define HOUR_EFFECT_MQTT_PRESENCE_BLOCKER ""
#endif

#ifndef HOUR_EFFECT_MQTT_LUX
  #define HOUR_EFFECT_MQTT_LUX ""
#endif

#ifndef HOUR_EFFECT_LUX_THRESHOLD
  #define HOUR_EFFECT_LUX_THRESHOLD 30
#endif

#ifndef HOUR_EFFECT_TRIGGER_MODE
  #define HOUR_EFFECT_TRIGGER_MODE 0  // 0=none, 1=presence only, 2=lux only (no turn off), 3=lux only (with turn off), 4=lux and presence (off on presence), 5=lux and presence (off on both)
#endif

#ifndef HOUR_EFFECT_INPUT_PIN
  #define HOUR_EFFECT_INPUT_PIN -1
#endif

#ifndef HOUR_EFFECT_INPUT_ACTIVE_LOW
  #define HOUR_EFFECT_INPUT_ACTIVE_LOW false
#endif

#ifndef HOUR_EFFECT_MQTT_LAMPS
  #define HOUR_EFFECT_MQTT_LAMPS ""
#endif

// debounce window to ignore rapid duplicate 3D printer triggers (ms)
#ifndef MIN_3D_TRIGGER_MS
  #define MIN_3D_TRIGGER_MS 3000UL
#endif

// default max age (seconds) of a timestamped /NotificationEffect message before
// it is treated as stale (e.g. a retained message replayed after reconnect)
#ifndef HOUR_EFFECT_NOTIFICATION_MAX_AGE_S
  #define HOUR_EFFECT_NOTIFICATION_MAX_AGE_S 30
#endif

// minimum lux delta (in lux) before a reading is treated as "changed" and
// re-runs the presence/lux trigger logic. Raised from 0.5 to ignore normal
// sensor jitter (e.g. 22 -> 17 -> 22 -> 19 -> 22) that would otherwise
// re-evaluate and re-log on every MQTT message.
#ifndef LUX_CHANGE_DELTA
  #define LUX_CHANGE_DELTA 5.0f
#endif

// how often loop() checks for "presence TRUE but LEDs OFF" (ms)
#ifndef RECONCILE_CHECK_MS
  #define RECONCILE_CHECK_MS 1000UL
#endif

// how long that mismatch must last before the LEDs are switched back on (ms).
// Gives onStateChange() time to flag an external OFF as manualOffOverride
// (the JSON API runs in another task on ESP32) and limits retries when the
// trigger mode decides to keep the LEDs off (e.g. lux above threshold).
#ifndef RECONCILE_DELAY_MS
  #define RECONCILE_DELAY_MS 5000UL
#endif

// logging macro:
#define _logUsermodHourEffect(fmt, ...) \
  DEBUG_PRINTF("[HourEffect] " fmt "\n", ##__VA_ARGS__)

// Sensor/logic evaluation details: only logged when an MQTT message changed a sensor state
#define _logEvalHourEffect(fmt, ...) \
  do { if (_logSensorEval) { _logUsermodHourEffect(fmt, ##__VA_ARGS__); } } while (0)

#ifdef USERMOD_NIXIECLOCK
  #include "nixieclock_v2.h"
#endif

#ifdef USERMOD_SSDR
  #include "seven_segment_display_reloaded_v2.h"
#endif

#define ENABLE_LOOP_STATE_DUMP 0  // Set to 1 to enable periodic state dumps

///////////////////////////////////////////////////////////////////////////////
// Template helper to backup and restore a segment's settings
///////////////////////////////////////////////////////////////////////////////
// Helper struct to backup/restore global color state
struct GlobalColorBackup {
  uint8_t backupPri[4];
  uint8_t backupSec[4];

  void backup();
  void restore();
};

template<typename T>
struct BackupHelper {
  bool hasData = false;
  uint8_t mode       = 0;
  uint8_t speed      = 0;
  uint8_t intensity  = 0;
  uint8_t palette    = 0;
  uint32_t color[3]  = {0,0,0}; // packed per-segment colors
  uint8_t segmentOn  = 0;       // use uint8_t to match seg.getOption(...)
  uint8_t opacity    = 255;
  bool    isSelected = false;
  
  // Add missing effect parameters
  uint8_t custom1 = 0;
  uint8_t custom2 = 0;
  uint8_t custom3 = 0;

  // Backup the current state of a segment.
  void backup(T &seg);

  // Restore the saved state to a segment.
  void restore(T &seg);
};

struct MqttSensor {
  String id;
  String topic;
  String path;           // JSON path (empty = direct value)
  String onValues;       // Comma-separated list of values that mean "true"
  bool currentState;     // Current evaluated state
  
  MqttSensor() : currentState(false) {}
};

struct SensorConfig {
  std::vector<MqttSensor> sensors;
  String logicTrue;      // Logic expression for true state
  String logicFalse;     // Logic expression for false state (optional)
  
  void clear() {
    sensors.clear();
    logicTrue = "";
    logicFalse = "";
  }
};

///////////////////////////////////////////////////////////////////////////////
// UsermodHourEffect: A usermod to trigger hourly effects, handle MQTT commands,
// backup/restore LED states, and interact with other usermods.
///////////////////////////////////////////////////////////////////////////////
class UsermodHourEffect : public Usermod {
private:
  ////////////////// Timing Variables //////////////////
  unsigned long lastTime = 0;        // Used to check hourly trigger (in millis)
  unsigned long lastInputCheck = 0;  // Last time we checked the input pin

  bool isTopicMatch(const char* topic, const char* suffix) const;

  ////////////////// MQTT hand-over to loop() //////////////////
  MqttDeferredQueue mqttQueue;                      // filled by onMqttMessage(), drained in loop()
  bool ownsMqttTopic(const char* topic) const;      // topic-only check, safe on the network task
  void processMqttQueue();
  bool handleMqttMessage(char* topic, char* payload);
  
  ////////////////// Hour-trigger bug fix //////////////////
  int lastEffectTriggerHour = -1;    // which hour we last fired on
  int lastNightModeOnHour = -1;      // which hour we last turned NightMode ON
  int lastNightModeOffHour = -1;     // which hour we last turned NightMode OFF

  ////////////////// NTP sanity check //////////////////
  time_t lastKnownGoodTime = 0;
  unsigned long lastKnownGoodMillis = 0;
  unsigned long lastTimeSanityCheck = 0;
  bool ntpResyncRequested = false;
  static constexpr unsigned long TIME_SANITY_CHECK_INTERVAL_MS = 120000UL; // 2 min
  static constexpr long MAX_ALLOWED_TIME_DRIFT_SEC = 300; // 5 min tolerance
  
  ////////////////// Enable Flags //////////////////
  bool enabledUsermod       = HOUR_EFFECT_ENABLED_USERMOD; // Global on/off for this usermod
  bool enabled3DBlink       = HOUR_EFFECT_ENABLED_3D_BLINK; // Enable 3D printer finished blink effect
  bool enabledNotificationEffect = false; // Enable MQTT notification effect trigger
  int notificationMaxAgeSec = HOUR_EFFECT_NOTIFICATION_MAX_AGE_S; // Max age of a timestamped notification
  bool enabledHourEffect    = HOUR_EFFECT_ENABLED_HOUR_EFFECT; // Enable hourly effect
  bool enableNightModePowerOff  = HOUR_EFFECT_ENABLE_NIGHT_MODE_POWER_OFF; // If true, power off LEDs when NightMode starts
  bool enabledNightModePowerOn  = HOUR_EFFECT_ENABLED_NIGHT_MODE_POWER_ON; // If true, power on LEDs when NightMode ends
  bool enablePresenceDuringNightMode = HOUR_EFFECT_ENABLE_PRESENCE_DURING_NIGHT_MODE; // Enable presence detection during NightMode

  ////////////////// Mode & Presence Flags //////////////////
  bool NightMode = false;
  bool NotHome   = false;
  int NightModeOn  = HOUR_EFFECT_NIGHT_MODE_ON; // Hour to turn NightMode ON (default: 01:00)
  int NightModeOff = HOUR_EFFECT_NIGHT_MODE_OFF; // Hour to turn NightMode OFF (default: 08:00)

  // MQTT-related configuration and state
  String MqttPresence = HOUR_EFFECT_MQTT_PRESENCE;
  bool presenceValue = false;
  String MqttPresenceBlocker = HOUR_EFFECT_MQTT_PRESENCE_BLOCKER;
  bool PresenceBlocker = false;
  std::map<String, bool> topicStates; // Store state of each topic
  
  std::vector<String> parseTopicList(const String& topicList);

  ////////////////// Lux Sensor Configuration //////////////////
  String MqttLux = HOUR_EFFECT_MQTT_LUX;
  float luxValue = 0;
  float lastTriggeredLux = 0;
  int luxThreshold = HOUR_EFFECT_LUX_THRESHOLD;
  uint8_t triggerMode = HOUR_EFFECT_TRIGGER_MODE; // 0=none, 1=presence only, 2=lux only (no turn off), 3=lux only (with turn off), 4=lux+presence (off on presence), 5=lux+presence (off on both)

  ////////////////// Input Pin Configuration //////////////////
  int8_t inputPin[1] = { HOUR_EFFECT_INPUT_PIN };
  int8_t oldInputPin = -1;
  bool inputActiveLow = HOUR_EFFECT_INPUT_ACTIVE_LOW;
  bool inputPinAllocated = false;
  bool lastInputState = false;
  const unsigned long INPUT_CHECK_INTERVAL = 100; // Check input every 100ms

  ////////////////// MQTT Lamp Control //////////////////
  String MqttLamps = HOUR_EFFECT_MQTT_LAMPS; // Comma-separated list of MQTT paths

  ////////////////// Backup/Restore Control //////////////////
  bool BlockTriggers = false;  // Block presence/lux triggers during effects
  unsigned long last3DTriggerTime = 0;
  unsigned long lastNotificationTriggerTime = 0;

  // Signature (mode + primary color) of the last notification / 3D effect seen
  // via MQTT. Used by the leftover check: if the main segment still shows this
  // effect while no effect of our own is running, it is a leftover (e.g. synced
  // via UDP from a lamp with older firmware) and gets reverted.
  bool     notifSigValid = false;
  uint8_t  notifSigMode  = 0;
  uint32_t notifSigColor = 0;
  bool     leftoverCheckPending = false;
  void rememberNotificationSignature(uint8_t mode, uint32_t color);
  bool mainSegmentShowsNotification() const;
  void handleLeftoverNotification();
  int LastBriValue   = 300;     // Backup for brightness

  // Set when the LEDs are turned off externally (e.g. via the Home Assistant
  // WLED integration) while presence is still detected. Prevents
  // reconcilePresenceLed() from immediately switching them back on and
  // fighting the user's manual command. Cleared on the next external ON, or
  // on a genuine presence transition (the room was actually left and
  // re-entered).
  bool manualOffOverride = false;
  bool _logSensorEval = false;     // set by updateSensorState() when a sensor state changed

  // reconcilePresenceLed() state (runs from loop()): when it last checked,
  // and since when "presence TRUE but LEDs OFF" has been seen (0 = not seen).
  unsigned long lastReconcileCheck = 0;
  unsigned long reconcileMismatchSince = 0;

  // Nixie clock LED control flag (if NixieClock usermod is defined)
  bool NixieLed = true;

  // Flags to track backup/restore state
  bool hasBackupRun  = false;
  
  // Track if state change is from this usermod
  bool internalStateChange = false;
  uint8_t lastBrightness = 0;
  
  // Enhanced MQTT sensor configurations
  SensorConfig presenceConfig;
  SensorConfig luxConfig;
  SensorConfig blockerConfig;
  
  // Simple mode flags (backwards compatibility)
  bool useSimplePresence = true;
  bool useSimpleLux = true;
  bool useSimpleBlocker = true;

  ////////////////// Static Config Strings //////////////////
  static const char _name[];
  static const char _enabledUsermod[];
  static const char _enabled3DBlink[];
  static const char _enabledNotificationEffect[];
  static const char _notificationMaxAgeSec[];
  static const char _enabledHourEffect[];
  static const char _enableNightModePowerOff[];
  static const char _enabledNightModePowerOn[];
  static const char _enablePresenceDuringNightMode[];
  static const char _NightModeOn[];
  static const char _NightModeOff[];
  static const char _MqttPresence[];
  static const char _MqttPresenceBlocker[];
  static const char _MqttLux[];
  static const char _luxThreshold[];
  static const char _triggerMode[];
  static const char _inputPin[];
  static const char _inputActiveLow[];
  static const char _MqttLamps[];
  static const char _MqttPresenceAdvanced[];
  static const char _MqttLuxAdvanced[];
  static const char _MqttBlockerAdvanced[];

  ////////////////// Pointers to Other Usermods //////////////////
  #ifdef USERMOD_NIXIECLOCK
    UsermodNixieClock *nixie = nullptr;
  #else
    #define nixie nullptr
  #endif

  #ifdef USERMOD_SSDR
    UsermodSSDR *ssdr = nullptr;
  #else
    #define ssdr nullptr
  #endif

  ////////////////// Helper Methods //////////////////
  void handlePresenceChange();
  void handleLuxChange();
  void handlePresenceLuxTrigger();
  void reconcilePresenceLed();
  void validateHourValues();
  void allocateInputPin();
  void deallocateInputPin();
  void checkInputPin();
  void controlMqttLamps(bool state);

  bool isReasonableTimestamp(time_t t);
  bool isCurrentTimeSane();
  void storeKnownGoodTime(time_t t);
  bool checkTimeSanity();
  
  void handleSimpleMultiTopicPresence(const String& topics, const char* topic, const char* payload);
  void handleSimpleMultiTopicLux(const String& topics, const char* topic, const char* payload);
  bool parseNotificationEffectPayload(const String& payload, uint8_t& r, uint8_t& g, uint8_t& b,
                                      uint8_t& w, uint8_t& effectMode, uint8_t& speed, uint8_t& intensity, uint8_t& palette,
                                      unsigned long& durationMs, String& targetDevice, time_t& msgTimestamp);
  bool matchesNotificationTarget(const String& targetDevice) const;
  
  // Helper methods for sensor management
  bool parseJsonConfig(const String& json, SensorConfig& config);
  bool evaluateLogicExpression(const String& expression, const SensorConfig& config);
  bool evaluatePresenceState(const SensorConfig& config);
  bool evaluateSensorState(const MqttSensor& sensor, const String& payload);
  bool updateSensorState(SensorConfig& config, const char* topic, const char* payload);
  float extractLuxValue(const MqttSensor& sensor, const String& payload);
  bool updateLuxValue(float newLux);
  bool isTopicInList(const String& list, const char* topic);
  bool isConfiguredLuxTopic(const char* topic);

public:
  ////////////////// Effect Parameters //////////////////
  bool ResetEffect = false;   // When true, a reset of the effect is scheduled
  uint8_t GotEffect = 0;      // Effect mode received via MQTT
  uint8_t effectSpeed = 128;   // Effect speed value
  uint8_t effectIntensity = 128; // Effect intensity value
  uint8_t pal = 0;            // Palette index
  
  unsigned long resetScheduledTime = 0;
  const unsigned long RESET_DELAY_MS = 10000UL;
  unsigned long activeResetDelayMs = 10000UL;

  ////////////////// Backup Storage for Segments //////////////////
  BackupHelper<Segment> mainSegmentBackup; // Backup for main segment
  BackupHelper<Segment> *segmentBackup = nullptr; // Dynamic array for other segments
  GlobalColorBackup globalColorBackup;

  // Usermod interface
  void onMqttConnect(bool sessionPresent) override;
  void onStateChange(uint8_t mode) override;
  bool isTimeMatch(int targetHour);
  void NightNothomeTrigger();
  void executeNightModeLogic();
  void publishMessage(const char* topicSuffix, const String& value);
  void setup() override;
  void loop() override;
  void applyEffectSettings(uint8_t r, uint8_t g, uint8_t b, uint8_t w, uint8_t effectMode, bool notify = true);
  bool onMqttMessage(char* topic, char* payload) override;
  void _SetLedsOn(bool state, bool callStateUpdate = true);
  void _BackupCurrentLedState();
  void _RestoreLedState();
  void addToConfig(JsonObject& root) override;
  bool readFromConfig(JsonObject& root) override;
  void appendConfigData() override;
  ~UsermodHourEffect();
  uint16_t getId() override;
};