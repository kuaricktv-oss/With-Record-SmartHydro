// ===================== START OF PART 1 OF 7 =====================
/*
============================================================================
SmartHydro PRO v11.3.1 S3 - COMMERCIAL HARDWARE-SAFE + CLOUD RECORDS EDITION (ESP32-S3-N16R8)
Updated Build: Editable Fan Temp (29C->27C) + Dry Humidity Mist (35%->55%)
               + Digital Climate Gauges + Animated Web UI + Anti-Drop 24/7 AP + Offline Voice MP3
               + Hardware-Locked Offline License Key System
               + Native I2C DS3231 RTC (Manila UTC+8 Offline & Restart Accuracy)
               + Test-Box Auto-Pump Flow Sync, 10s Valve-First Probe Delay & Live Badges
               + 13 Real Animated SVG Switch Icons (Zero-Flicker Steady UI)
               + Hardware-Safe v11.2.0: 10-Min Manual Valve Coil Cutoff + Optional GPIO 4 NC Float Switch
               + Cloud Records v11.3.0: Firebase Daily/Weekly/Monthly Rollups, Point Logs & Activity Timeline
               + Hardening & Local Records v11.3.1: Offline-First Rollups, Async /api/history Proxy, Local Records Tab
============================================================================
*/

#include <WiFi.h>
#include <WebServer.h>
#include <Update.h>
#include <Preferences.h>
#include <HTTPClient.h>
#include <DNSServer.h>
#include <Wire.h>
#include <LittleFS.h>
#include <time.h>
#include <sys/time.h>
#include <math.h>
#include <esp_task_wdt.h>
#include <esp_wifi.h>
#include "mbedtls/md.h"

#if defined(__has_include)
  #if __has_include(<esp_sntp.h>)
    #include <esp_sntp.h>
    #define HAS_ESP_SNTP_CB 1
  #elif __has_include(<sntp.h>)
    #include <sntp.h>
    #define HAS_ESP_SNTP_CB 1
  #else
    #define HAS_ESP_SNTP_CB 0
  #endif
#else
  #include <esp_sntp.h>
  #define HAS_ESP_SNTP_CB 1
#endif

// Set to 1 if MAX98357A + ESP32-audioI2S library is installed
#define USE_I2S_VOICE 1

#if USE_I2S_VOICE
  #include "Audio.h"
  Audio* audio = nullptr;
#endif

// ===================== 1. CREDENTIALS, DEVICE ID & CLOUD AUTH =====================
String deviceId = "";             // Auto-generated HS_XXXXXX on boot if empty in NVS
#define LICENSE_SECRET "SMARTHYDRO_PRIVATE_SALT_2026" // Palitan ng sarili mong secret (pareho sa keygen.html)
volatile bool isLicensed = false;
String savedLicenseKey = "";

String apSSID = "SmartHydro_Pro";
String apPASS = "Farm12345";
String webUser = "admin";
String webPass = "admin123";

String savedSSID = "";
String savedPASS = "";
String TELEGRAM_BOT_TOKEN = "";
String TELEGRAM_CHAT_ID = "";
String FIREBASE_URL = "";

// Firebase Email/Password Auth (Leave blank for open bench test, fill for commercial lock)
String FB_API_KEY  = "";
String FB_EMAIL    = "";
String FB_PASSWORD = "";
String fbIdToken   = "";          // Exclusively owned by Core 0 (cloudTaskLoop)
unsigned long fbTokenTime = 0;
volatile bool fbTokenResetReq = false;

volatile bool SIMULATE_SENSORS = false;
volatile bool forceSensorRefresh = false;
volatile bool otaInProgress = false;
volatile bool otaAuthorized = false;
volatile bool otaBeginOk = false;
volatile bool otaSuccess = false;
volatile unsigned long otaLastActivityMs = 0;

// Offline Voice MP3 Upload Synchronization Flags (Core 1 <-> Core 0 Safe)
volatile bool voiceUploading = false;
volatile bool voiceStopReq = false;
volatile bool voicePausedAck = false;
volatile bool voiceAuthorized = false;
volatile bool voiceUploadErr = false;
volatile size_t voiceUploadBytes = 0;
volatile unsigned long voiceUploadLastActivityMs = 0;
String voiceUploadFinalPath = "";
String voiceUploadTmpPath = "";
File voiceUploadFile;

String authToken = "";
volatile bool wdtSubscribed = false;

// 24/7 Anti-Drop Wi-Fi AP & Non-Blocking STA State Machine
volatile bool staConnecting = false;
unsigned long staConnectStartMs = 0;
unsigned long lastStaRetryMs = 0;
unsigned long lastApHealthMs = 0;
unsigned long lastWebClientMs = 0;
bool webClientIdle = true;
bool prevStaConnected = false;

// ===================== 2. ESP32-S3-N16R8 SAFE PIN MAPPING (100% ORIGINAL v11.1) ====================
#define PPM_MULTIPLIER 700.0f
#define PROBE_SWITCH_DELAY_SEC 3  // 3-second isolation pause after EC OFF before pH ON

#define PIN_SDA 8                 // ESP32-S3 Default I2C SDA (ADS1, ADS2, LCD2004, DS3231 RTC)
#define PIN_SCL 9                 // ESP32-S3 Default I2C SCL
#define DS3231_ADDR 0x68          // Native I2C DS3231 Hardware RTC (Battery-Backed)
#define PH_TZ_OFFSET_SEC 28800LL  // Asia/Manila (UTC+8, no DST)
#define RELAY_ON LOW
#define RELAY_OFF HIGH

#define PIN_MIST 5
#define PIN_MIXER 6
#define PIN_NUT_A 7
#define PIN_NUT_B 15
#define PIN_PH_UP 16
#define PIN_PH_DOWN 17
#define PIN_FAN 18
#define PIN_RES_PUMP 10           // Reservoir Irrigation Pump Relay Pin
#define PIN_VALVE 11              // DC12V Normally Open Solenoid Valve Diverter Pin
#define PIN_AQI 1                 // MQ-135 Analog Fallback (ADC1_CH0, safe w/ Wi-Fi)
#define PIN_FLOAT_SW 4            // Optional Reservoir Low-Water Float Switch (INPUT_PULLUP, NC Fail-Safe: LOW=Water OK, HIGH=Low Water/Open)
#define FLOAT_DEBOUNCE_LOW_MS 3000UL  // 3s continuous LOW water before safety halt (ignores ripples)
#define FLOAT_DEBOUNCE_OK_MS  5000UL  // 5s continuous WATER OK before auto-resuming

// Optional MOSFET / DPDT Relay Hardware Power-Cut Pins for EC & pH Boards
// (Leave -1 if using Gravity Analog Signal Isolator — recommended commercial setup!)
#define PIN_PWR_EC -1
#define PIN_PWR_PH -1
#define PROBE_PWR_ON HIGH         // Logic-level N-MOSFET / Relay Trigger: HIGH = ON
#define PROBE_PWR_OFF LOW         // Logic-level N-MOSFET / Relay Trigger: LOW = OFF

// MAX98357A I2S Amplifier Pins (Natural Human Voice Speaker)
#define PIN_I2S_BCLK 40
#define PIN_I2S_LRC  41
#define PIN_I2S_DOUT 42
#define VOICE_VOLUME 18           // 0 to 21

// ===================== 3. OBJECTS & THREAD-SAFE STATE ==========================
WebServer server(80);
DNSServer dnsServer;
Preferences prefs;

volatile bool ads1Connected = false;
volatile bool ads2Connected = false;
volatile bool climateConnected = false; // 0-5V Analog Temp & Hum Transmitter status
volatile bool lcdConnected = false;
volatile bool rtcConnected = false;     // DS3231 Hardware RTC (0x68) status
volatile bool rtcBatteryLost = false;   // True if DS3231 OSF bit indicates dead/missing CR2032
volatile bool ntpSyncedThisBoot = false;
volatile bool pendingRtcNtpWrite = false;
volatile bool fsReady = false;
uint8_t lcdAddr = 0x27;
String clockSourceText = "UNSYNCED";    // Protected by stateMutex
uint8_t rtcMissCount = 0;
unsigned long lastNtpSyncMs = 0;
unsigned long lastRtcMaintainMs = 0;
unsigned long lastRtcProbeMs = 0;

SemaphoreHandle_t stateMutex;
SemaphoreHandle_t tgMutex;
SemaphoreHandle_t i2cMutex;
SemaphoreHandle_t nvsMutex;
SemaphoreHandle_t voiceMutex;

// Zero-initialized metrics
float currentPH = 0.00, currentEC = 0.00, currentTemp = 0.0, currentHum = 0.0;
float rawVoltsPH = 0.000, rawVoltsEC = 0.000, rawVoltsTemp = 0.000, rawVoltsHum = 0.000, rawVoltsAQI = 0.000;
int currentAQI = 0;

// 3-Point pH Calibration + Direct Match Offset & SEN0244 TDS/EC
float calPhRef1 = 6.86;
float calPhVolt686 = 2.500;
float calPhRef2 = 4.01;
float calPhVolt401 = 3.010;
float calPhRef3 = 9.18;
float calPhVolt918 = 2.090;
float calPhOffset = 0.00;
float calEcRef = 1.41;            // 987 PPM @ 700 scale
float calEcKValue = 1.000;
float calWaterTemp = 25.0;        // Dedicated Water Temp for SEN0244 EC comp

// 0-5V Analog Temperature & Humidity Transmitter Range Parameters
float calTempMin = -40.0;
float calTempMax = 80.0;
float calSensMaxV = 2.500;

bool enableAutoPH = true;
bool enableAutoEC = true;
volatile bool enableVoiceAlert = true;

// Editable Water & Climate Thresholds
float targetECMin = 1.2, targetECMax = 1.5, targetPHMin = 5.5, targetPHMax = 6.5;
float tempFanOn = 29.0, tempFanOff = 27.0;   // Fan ON >= 29.0C, OFF <= 27.0C
float humMistOn = 35.0, humMistOff = 55.0;   // Mist ON <= 35% (Dry), OFF >= 55% (Perfect)

int sensorReadSec = 2;
int doseBurstSec = 3;
int phUpBurstSec = 3;
int phDownBurstSec = 3;
int mixBurstSec = 240;
int testDelayMin = 30;
int mistBurstSec = 15;
int mistCooldownSec = 60;
int fanRunSec = 180;
int tgIntervalMin = 20;

// Hourly Solenoid Valve & Sequential EC -> pH Test Settings
int valveIntervalMin = 60;
int valveDelaySec = 10;
int valveTestSec = 30;
int maxDoseCycles = 5;
int manualValveMaxMin = 10;         // Auto-shutoff Manual Valve after 10 min (protects 12V coil from overheating)

// Reservoir Pump Schedule & Optional Low-Water Float Switch Safety (GPIO 4)
int resOnMin = 30;
int resOffMin = 10;
int resContStartMin = 9 * 60 + 30;  // 09:30 AM
int resContEndMin = 15 * 60 + 30;   // 03:30 PM
bool resPumpForceOff = false;
bool enableFloatSwitch = false;     // Default OFF until physical NC Float Switch is wired to GPIO 4 + GND
bool floatPinLowRaw = false;        // Instant GPIO 4 reading (true = OPEN / Low Water) for live bench test
bool lowWaterFault = false;         // Debounced active Low-Water Safety Halt
unsigned long floatLowSinceMs = 0;
unsigned long floatOkSinceMs = 0;

bool stateMist = false, stateMixer = false, stateNutA = false, stateNutB = false;
bool statePhUp = false, statePhDown = false, stateFan = false, stateResPump = false;
bool stateValve = false;
bool ecProbeActive = false, phProbeActive = false;

bool resCycleIsOnPhase = true;
bool resCycleInitialized = false;
unsigned long resCycleTimerStart = 0;
int resPumpRemSec = 0;
String resPumpStatusText = "AUTO SCHEDULE";

// Solenoid Valve Hourly Session Tracking (Isolated Sequential EC -> pH)
enum TestPhase { PHASE_EC, PHASE_PH };
TestPhase currentTestPhase = PHASE_EC;

bool manualValveOvr = false;
unsigned long manualValveStartMs = 0;
int manualValveRemSec = 0;          // Countdown remaining until manual valve coil overheat auto-shutoff
bool valveSessionActive = false;
bool manualTestRequested = false;
bool hasValidValveReading = false;
bool sessionHadValidEC = false;
unsigned long lastHourlyTest = 0;
int nextTestRemMin = 60;
int ecDoseCycleCount = 0;
int phDoseCycleCount = 0;
float testSumPH = 0.0, testSumEC = 0.0;
int testSampleCountPH = 0, testSampleCountEC = 0;
unsigned long lastTestSampleMs = 0;
bool testSampleTaken = false;

// I2C EMI Glitch Debounce & LCD Diff Cache
uint8_t ads1MissCount = 0;
uint8_t ads2MissCount = 0;
uint8_t lcdMissCount = 0;
unsigned long lastLcdProbeMs = 0;
String lastLcdLines[4] = {"", "", "", ""};
volatile bool pendingResetTgUid = false;

enum OverrideMode { OVR_NONE, OVR_FORCE_ON, OVR_FORCE_OFF };
OverrideMode ovrFanMode = OVR_NONE, ovrMistMode = OVR_NONE;
unsigned long ovrFanStart = 0, ovrMistStart = 0;
bool ovrMixActive = false;
unsigned long ovrMixStart = 0;

enum DoserState {
  DOSER_IDLE,
  VALVE_PRE_DELAY,
  TESTING_EC,
  EC_TO_PH_PAUSE,
  TESTING_PH,
  DOSING_FIRST_NUT,
  MIXING_FIRST_NUT,
  DOSING_SECOND_NUT,
  MIXING_SECOND_NUT,
  DOSING_PH_UP,
  DOSING_PH_DOWN,
  MIXING_PH,
  WAITING_LOCKOUT
};
volatile DoserState doserState = DOSER_IDLE;
unsigned long doserTimerStart = 0;
bool firstNutIsA = true;
int doserRemSec = 0;

enum MistState { MIST_IDLE, MIST_SPRAYING, MIST_COOLDOWN };
MistState mistState = MIST_IDLE;
unsigned long mistTimerStart = 0;

unsigned long lastSensorRead = 0;
unsigned long lastTgReport = 0;
unsigned long lastWifiCheck = 0;
unsigned long lastLcdUpdate = 0;
long lastUpdateId = 0;

volatile bool pendingTgReport = false;
volatile bool firstMilestoneDone = false;

// 4-Slot Circular Queue for Telegram Alerts
#define TG_QUEUE_SIZE 4
String tgQueue[TG_QUEUE_SIZE];
int tgQueueHead = 0, tgQueueTail = 0, tgQueueCount = 0;

// 6-Slot Circular Queue for Natural Human Voice Alerts
#define VOICE_QUEUE_SIZE 6
struct VoiceItem {
  char mp3Path[36];
  char spokenText[128];
  bool forcePlay;
};
VoiceItem voiceQueue[VOICE_QUEUE_SIZE];
int voiceHead = 0, voiceTail = 0, voiceCount = 0;
String lastSpokenText = "Voice Ready";

// Thread-Safe Core 0 -> Core 1 Command Handoff
volatile bool pendingCloudCal = false;
String cloudCalAction = "";
float cloudCalVal = 6.0f, cloudCalPpm = 987.0f;
float cloudCalRef1 = 6.86f, cloudCalRef2 = 4.01f, cloudCalRef3 = 9.18f;

volatile bool pendingCloudPump = false;
String cloudPumpCmd = "";

volatile bool pendingCloudWifi = false;
String cloudWifiSsid = "", cloudWifiPass = "";

volatile bool pendingCloudAdmin = false;
String cloudAdmU = "", cloudAdmP = "", cloudAdmAs = "", cloudAdmAp = "", cloudAdmDev = "";

volatile bool pendingCloudBatchAdd = false;
String cbCode = "", cbCrop = "";
int cbQty = 1;
unsigned long cbTime = 0;
volatile int pendingCloudBatchDel = -1;

volatile bool pendingSaveSettings = false;
volatile bool pendingSaveCal = false;

String latestAlertMsg = "Optimal conditions for healthy growth.";
String systemStateText = "AUTO AI READY";

#define MAX_BATCHES 10
struct CropBatch {
  char code[16];
  char crop[20];
  int qty;
  unsigned long sownTime;
  bool alert14;
  bool alert30;
  bool active;
};
CropBatch batches[MAX_BATCHES];

// ===================== 3B. CLOUD HISTORICAL LOGGING (v11.3 — FIREBASE RTDB) =====================
#define CLOUD_EVT_QUEUE_SIZE 16
#define DAILY_ROLLUP_MAGIC   0x53484431UL
struct CloudEventItem {
  uint32_t ts;
  uint32_t seqId;
  char cat[12];
  char sev[8];
  char msg[96];
  float ph;
  float ec;
  float t;
  float h;
};
CloudEventItem cloudEvtQueue[CLOUD_EVT_QUEUE_SIZE];
int cloudEvtHead = 0, cloudEvtTail = 0, cloudEvtCount = 0;
uint32_t cloudEvtNextSeqId = 1;
CloudEventItem recentEvts[12];
int recentEvtHead = 0, recentEvtCount = 0;
uint16_t cloudEvtSeq = 0;

struct DailyRollup {
  uint32_t magic;
  char dateKey[12];   // "YYYY-MM-DD" (Manila UTC+8)
  uint16_t n;
  uint16_t phN;
  uint16_t ecN;
  uint16_t cN;
  uint16_t okN;
  float phSum, phMin, phMax;
  float ecSum, ecMin, ecMax;
  float tSum, tMin, tMax;
  float hSum, hMin, hMax;
  uint32_t aqiSum;
  uint16_t dEc, dPhU, dPhD, tests, lowW;
  uint32_t upd;
};
struct PendingCloudPoint {
  bool valid;
  uint32_t ts;
  char dateKey[12];
  char src; // 'T' = Auto Test, 'P' = Periodic
  float ph, ec, t, h;
  int16_t aqi;
  bool phEcValid, climValid;
};
DailyRollup todayRollup;
DailyRollup prevUnsentRollup;
PendingCloudPoint pendingCloudPt = {false, 0, "", 'P', 0, 0, 0, 0, 0, false, false};
volatile bool hasPrevUnsentRollup = false;
int cloudLogIntervalMin = 15; // NVS "cLogMin" (0=Tests/Events Only, 5..120)
volatile bool cloudDailyDirty = false;
volatile bool pendingCloudTestLog = false;
volatile bool pendingSaveRollup = false;
volatile uint32_t rollupRev = 0;
volatile bool rollupLoadedFromNvs = false;
bool hasTakenLocalRollup = false;
unsigned long lastLocalRollupMs = 0;
unsigned long lastRollupNvsSaveMs = 0;
unsigned long lastCloudHistSyncTs = 0;
String lastSyncedMonthKey = "";
String cloudHydratedDateKey = "";
String lastHistBasePath = "";       // Core 0 only: detects deviceId/FIREBASE_URL changes
String lastHistErr = "";            // Protected by stateMutex

// Async Core 1 <-> Core 0 Firebase history proxy (for Local UI Records tab)
#define HIST_PROXY_MAX_BYTES 49152UL
TaskHandle_t cloudTaskHandle = NULL;
String histReqKey = "";
String histReqRelPath = "";
volatile bool histReqPending = false;
unsigned long histReqSetMs = 0;
String histCacheKey = "";
String histCacheJson = "";
String histCacheErr = "";
int histCacheHttp = 0;
unsigned long histCacheMs = 0;
bool histCacheValid = false;

// ===================== 4. FUNCTION PROTOTYPES ==========================
void safeWdtReset();
float safeFloat(float v, float defVal, float minV, float maxV);
String fmtJsonFloat(float v, int dec, float defVal = 0.0f);
String getDeviceIdSafe();
void markWebClientActive();

String getDefaultDeviceId();
String getHardwareUid();
String computeExpectedLicenseRaw(const String &hwUid);
String normalizeLicenseInput(String k);
bool verifyLicenseKey(const String &inputKey);
void saveLicenseKey(const String &key);

void recoverI2CBus();
void lcdExpanderWrite(uint8_t data);
void lcdPulseEnable(uint8_t data);
void lcdWrite4Bits(uint8_t value);
void lcdSendByte(uint8_t value, uint8_t mode);
void lcdInit();
void lcdPrintLine(uint8_t row, const String &txt);
void updateLCDDisplay();

float readAds1115Volts(uint8_t addr, uint8_t ch);

// Native I2C DS3231 RTC & Manila Time (UTC+8) Prototypes
uint8_t bcdToDec(uint8_t val);
uint8_t decToBcd(uint8_t val);
int64_t utcYmdHmsToUnix(int year, int month, int day, int hour, int minute, int second);
void setClockSourceSafe(const String &src);
String getClockSourceSafe();
bool ds3231ReadUnix(time_t &outUnix);
bool ds3231WriteUnix(time_t unixSec);
void onNtpTimeSync(struct timeval *tv);
void rtcInitAndRestoreClock();
void maintainRtcAndClock();
bool setSystemAndRtcTime(unsigned long unixSec, const char* srcTag, bool forceUpdate);
String getManilaTimeStr(bool includeSeconds = true);
String getManilaClockCompact();

bool hasValidWifiSta();
void startSoftAPSafe();
void beginStaConnectNonBlocking(const String &ssid, const String &pass);
void maintainWiFiAndAP();
String sanitizeVoiceFilename(String s);

void setRelay(int pin, bool &stateVar, bool turnOn);
void setProbePower(bool ecOn, bool phOn);
void clearVoiceQueue();
void queueVoiceAlert(const char* mp3File, const char* spokenText, bool forcePlay = false);
void voiceTaskLoop(void * parameter);
void stopDosingAndValve();
void stopAllPumps(bool forceResOff = false);
bool isDoserLocked();
String sanitizeJson(String s);
String escapeJson(const String &s);
String sanitizeDeviceId(String s);
float extractJsonFloat(const String &src, const char* key, float defVal);
unsigned long extractJsonULong(const String &src, const char* key, unsigned long defVal);
String extractJsonString(const String &src, const char* key);
int extractJsonBool(const String &src, const char* key);
String urlEncode(String str);
String formatTimestampPH(unsigned long unixSec, bool includeTime);
String formatMinOfDay24(int minOfDay);
String formatMinOfDay12(int minOfDay);
int parseTimeHHMM(const String &s, int defVal);
void syncClockIfValid(unsigned long unixSec);
void setAlertTextSafe(const String &alert);
void setStateTextSafe(const String &st);
void queueTelegramRaw(const String &taggedMsg);
void queueTelegramAlert(String message);
void sendTelegramAlertNow(String message);
String generateAIStatusReport();
String generateAICropReport();
bool addCropBatchRecord(const String &codeStr, const String &cropStr, int qtyVal, unsigned long sownTs);
String triggerSmartOverride(String pumpName);
void processPendingCloudActions();
void checkTelegramMessages();
bool ensureFirebaseAuth();
void syncWithCloud();
int httpReadBodyBounded(HTTPClient &http, String &out, size_t maxBytes);
int httpGetBounded(HTTPClient &http, const String &url, String &out, size_t maxBytes);
bool isValidMonthKey(const char* s);
bool isValidDateKey(const char* s);
bool isDailyRollupSane(const DailyRollup &r);
void setLastHistErrSafe(const String &err);
void invalidateHistProxyCacheLocked();
void clearSimSensorState();
void formatManilaDateKeys(unsigned long unixSec, char* monthBuf, size_t mSz, char* dateBuf, size_t dSz);
void resetDailyRollupStruct(DailyRollup &r, const char* dateKey);
void ensureRollupDateLocked(const char* dateKey);
void loadDailyRollup();
void saveDailyRollup();
void recordDailySampleLocked(unsigned long nowSec, float ph, float ec, float t, float h, int aqi, bool phEcValid, bool climValid);
void tickDailyRollupSampler();
void queueCloudEvent(const char* cat, const char* sev, const String &msg, bool incDEc = false, bool incDPhU = false, bool incDPhD = false, bool incTest = false, bool incLowW = false);
String buildDailyRollupJson(const DailyRollup &r);
String buildTodayStatusFields();
void flushCloudHistory(const String &baseDevPath, const String &authQ);
void serviceHistoryProxyRequest();
void checkBatchMilestones();
void loadSettings();
bool saveSettings();
void saveBatches();
void saveCalibration();
void saveTgUpdateId(long uid);
float computeBasePH();
float computeBaseEC_mS();
void recalculateFromCurrentVolts(bool forceWaterUpdate = false);
void readAllSensors(bool forceWaterUpdate = false);
void updateFloatSwitchSafety(unsigned long now);
void updateReservoirPumpEngine(unsigned long now);
void runAutomationEngine();
void cloudTaskLoop(void * parameter);
void redirectCaptive();
bool requireAuth();
void setupRoutes();
// ===================== END OF PART 1 OF 7 =====================
  // ===================== START OF PART 2 OF 7 =====================
// ===================== 4A. UNIQUE HARDWARE DEVICE ID & HELPERS =====================
void safeWdtReset() {
  if (wdtSubscribed) esp_task_wdt_reset();
}

float safeFloat(float v, float defVal, float minV, float maxV) {
  if (isnan(v) || isinf(v)) return defVal;
  return constrain(v, minV, maxV);
}

String fmtJsonFloat(float v, int dec, float defVal) {
  if (isnan(v) || isinf(v)) v = defVal;
  return String(v, dec);
}

String getDeviceIdSafe() {
  String out = "";
  if (stateMutex != nullptr && xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    out = deviceId;
    xSemaphoreGive(stateMutex);
  }
  return (out.length() >= 3) ? out : getDefaultDeviceId();
}

void markWebClientActive() {
  lastWebClientMs = millis();
  webClientIdle = false;
}

String getDefaultDeviceId() {
  uint64_t mac = ESP.getEfuseMac();
  uint32_t low24 = (uint32_t)((mac >> 24) & 0xFFFFFFULL);
  char buf[16];
  snprintf(buf, sizeof(buf), "HS_%06lX", (unsigned long)low24);
  return String(buf);
}

String getHardwareUid() {
  uint64_t mac = ESP.getEfuseMac();
  uint32_t hi = (uint32_t)((mac >> 24) & 0xFFFFFFULL);
  uint32_t lo = (uint32_t)(mac & 0xFFFFFFULL);
  char buf[20];
  snprintf(buf, sizeof(buf), "SH-%06lX%06lX", (unsigned long)lo, (unsigned long)hi);
  return String(buf);
}

String computeExpectedLicenseRaw(const String &hwUid) {
  String payload = hwUid + "|" + String(LICENSE_SECRET);
  uint8_t hash[32];
  const mbedtls_md_info_t *mdInfo = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (mdInfo == nullptr) return "";
  if (mbedtls_md(mdInfo, (const unsigned char*)payload.c_str(), payload.length(), hash) != 0) {
    return "";
  }
  char out[17];
  for (int i = 0; i < 8; i++) {
    snprintf(&out[i * 2], 3, "%02X", hash[i]);
  }
  out[16] = '\0';
  return String(out);
}

String normalizeLicenseInput(String k) {
  k.trim();
  k.toUpperCase();
  String clean = "";
  for (unsigned int i = 0; i < k.length(); i++) {
    char c = k.charAt(i);
    if (isxdigit((unsigned char)c)) clean += c;
  }
  return clean;
}

bool verifyLicenseKey(const String &inputKey) {
  String clean = normalizeLicenseInput(inputKey);
  if (clean.length() != 16) return false;
  String expected = computeExpectedLicenseRaw(getHardwareUid());
  return (expected.length() == 16 && clean == expected);
}

String sanitizeDeviceId(String s) {
  s.trim();
  String out = "";
  for (unsigned int i = 0; i < s.length() && out.length() < 20; i++) {
    char c = s.charAt(i);
    if (isalnum((unsigned char)c) || c == '_' || c == '-') out += (char)toupper((unsigned char)c);
  }
  return (out.length() >= 3) ? out : getDefaultDeviceId();
}

String sanitizeVoiceFilename(String s) {
  s.trim();
  s.toLowerCase();
  int sl = s.lastIndexOf('/');
  if (sl >= 0) s = s.substring(sl + 1);
  if (s.endsWith(".mp3")) s = s.substring(0, s.length() - 4);
  String out = "";
  for (unsigned int i = 0; i < s.length() && out.length() < 24; i++) {
    char c = s.charAt(i);
    if (isalnum((unsigned char)c) || c == '_' || c == '-') out += c;
  }
  if (out.length() == 0) out = "test";
  return out + ".mp3";
}

bool hasValidWifiSta() {
  return (WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0));
}

// ===================== 4B. BUILT-IN PCF8574 LCD2004 & I2C BUS RECOVERY ===================
// Caller must already hold i2cMutex
void recoverI2CBus() {
  Wire.end();
  pinMode(PIN_SDA, INPUT_PULLUP);
  pinMode(PIN_SCL, OUTPUT);
  for (int i = 0; i < 9; i++) {
    digitalWrite(PIN_SCL, LOW);
    delayMicroseconds(10);
    digitalWrite(PIN_SCL, HIGH);
    delayMicroseconds(10);
    if (digitalRead(PIN_SDA) == HIGH) break;
  }
  pinMode(PIN_SDA, OUTPUT);
  digitalWrite(PIN_SDA, LOW);
  delayMicroseconds(10);
  digitalWrite(PIN_SCL, HIGH);
  delayMicroseconds(10);
  digitalWrite(PIN_SDA, HIGH);
  delayMicroseconds(10);
  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setTimeOut(50);
  Serial.println("[I2C] Bus recovery pulse executed.");
}

void lcdExpanderWrite(uint8_t data) {
  Wire.beginTransmission(lcdAddr);
  Wire.write(data | 0x08); // 0x08 = Backlight ON
  Wire.endTransmission();
}

void lcdPulseEnable(uint8_t data) {
  lcdExpanderWrite(data | 0x04);
  delayMicroseconds(1);
  lcdExpanderWrite(data & ~0x04);
  delayMicroseconds(50);
}

void lcdWrite4Bits(uint8_t value) {
  lcdExpanderWrite(value);
  lcdPulseEnable(value);
}

void lcdSendByte(uint8_t value, uint8_t mode) {
  uint8_t highNib = value & 0xF0;
  uint8_t lowNib = (value << 4) & 0xF0;
  lcdWrite4Bits(highNib | mode);
  lcdWrite4Bits(lowNib | mode);
}

void lcdInit() {
  if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(100)) != pdTRUE) return;
  uint8_t addrs[2] = {0x27, 0x3F};
  lcdConnected = false;
  for (int i = 0; i < 2; i++) {
    Wire.beginTransmission(addrs[i]);
    if (Wire.endTransmission() == 0) {
      lcdAddr = addrs[i];
      lcdConnected = true;
      break;
    }
  }
  if (!lcdConnected) {
    xSemaphoreGive(i2cMutex);
    return;
  }
  lcdMissCount = 0;
  for (int r = 0; r < 4; r++) lastLcdLines[r] = "";
  delay(50);
  lcdExpanderWrite(0x00);
  delay(100);
  lcdWrite4Bits(0x30); delayMicroseconds(4500);
  lcdWrite4Bits(0x30); delayMicroseconds(4500);
  lcdWrite4Bits(0x30); delayMicroseconds(150);
  lcdWrite4Bits(0x20); // 4-bit mode
  lcdSendByte(0x28, 0); // 4-bit, 2+ lines, 5x8 font
  lcdSendByte(0x0C, 0); // Display ON, Cursor OFF
  lcdSendByte(0x06, 0); // Entry mode
  lcdSendByte(0x01, 0); // Clear
  delay(2);
  xSemaphoreGive(i2cMutex);
}

void lcdPrintLine(uint8_t row, const String &txt) {
  if (!lcdConnected || row > 3) return;
  char lineBuf[21];
  int len = txt.length();
  for (int i = 0; i < 20; i++) {
    char c = (i < len) ? txt[i] : ' ';
    if (c < 32 || c > 126) c = ' ';
    lineBuf[i] = c;
  }
  lineBuf[20] = '\0';
  String normLine(lineBuf);
  if (normLine == lastLcdLines[row]) return; // Skip unchanged row to cut I2C bus load

  if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(60)) != pdTRUE) return;
  Wire.beginTransmission(lcdAddr);
  if (Wire.endTransmission() != 0) {
    lcdMissCount++;
    if (lcdMissCount >= 3) {
      lcdConnected = false;
      for (int r = 0; r < 4; r++) lastLcdLines[r] = "";
    }
    xSemaphoreGive(i2cMutex);
    return;
  }
  lcdMissCount = 0;
  static const uint8_t rowOff[4] = {0x00, 0x40, 0x14, 0x54};
  lcdSendByte(0x80 | rowOff[row], 0);
  for (int i = 0; i < 20; i++) {
    lcdSendByte((uint8_t)lineBuf[i], 0x01);
  }
  lastLcdLines[row] = normLine;
  xSemaphoreGive(i2cMutex);
}

// ===================== 4C. NATIVE LIGHTWEIGHT ADS1115 DRIVER ===================
float readAds1115Volts(uint8_t addr, uint8_t ch) {
  uint16_t cfg = 0xC183 | ((uint16_t)(ch & 0x03) << 12); // Single-shot, +-6.144V, 128SPS
  Wire.beginTransmission(addr);
  Wire.write(0x01);
  Wire.write((uint8_t)(cfg >> 8));
  Wire.write((uint8_t)(cfg & 0xFF));
  if (Wire.endTransmission() != 0) return -1.0f;

  bool ready = false;
  unsigned long t0 = millis();
  while (millis() - t0 < 25UL) {
    delay(2);
    Wire.beginTransmission(addr);
    Wire.write(0x01);
    if (Wire.endTransmission() != 0) return -1.0f;
    if (Wire.requestFrom((int)addr, 2) == 2) {
      uint16_t st = ((uint16_t)Wire.read() << 8) | Wire.read();
      if (st & 0x8000) {
        ready = true;
        break;
      }
    }
  }
  if (!ready) return -1.0f;

  Wire.beginTransmission(addr);
  Wire.write(0x00);
  if (Wire.endTransmission() != 0) return -1.0f;
  if (Wire.requestFrom((int)addr, 2) != 2) return -1.0f;
  int16_t raw = (int16_t)(((uint16_t)Wire.read() << 8) | Wire.read());
  return max(0.0f, (float)raw * 0.0001875f);
}

// ===================== 4C-2. NATIVE LIGHTWEIGHT DS3231 RTC DRIVER (0x68, MANILA UTC+8) ===================
// Stores UTC Unix time inside DS3231 so ESP32 time(), NTP, Browser sync, and Manila (+28800s) math stay 100% consistent.
// Zero external RTC libraries required; shares I2C bus (GPIO 8/9) safely via i2cMutex.
uint8_t bcdToDec(uint8_t val) {
  return (uint8_t)((val >> 4) * 10 + (val & 0x0F));
}

uint8_t decToBcd(uint8_t val) {
  return (uint8_t)(((val / 10) << 4) | (val % 10));
}

// Pure Gregorian UTC civil date/time -> Unix epoch seconds (immune to TZ env shifts from configTime)
int64_t utcYmdHmsToUnix(int year, int month, int day, int hour, int minute, int second) {
  int64_t y = year;
  if (month <= 2) y -= 1;
  int64_t era = (y >= 0 ? y : y - 399) / 400;
  int64_t yoe = y - era * 400;
  int64_t m = month;
  int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  int64_t days = era * 146097 + doe - 719468;
  return days * 86400LL + (int64_t)hour * 3600LL + (int64_t)minute * 60LL + (int64_t)second;
}

void setClockSourceSafe(const String &src) {
  if (stateMutex != nullptr && xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    clockSourceText = sanitizeJson(src);
    xSemaphoreGive(stateMutex);
  }
}

String getClockSourceSafe() {
  String out = "UNSYNCED";
  if (stateMutex != nullptr && xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    out = clockSourceText;
    xSemaphoreGive(stateMutex);
  }
  return out;
}

// Reads UTC Unix timestamp from DS3231 (returns false if disconnected, OSF/battery lost, or invalid date)
bool ds3231ReadUnix(time_t &outUnix) {
  if (i2cMutex == nullptr || xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(100)) != pdTRUE) return false;

  Wire.beginTransmission(DS3231_ADDR);
  bool ack = (Wire.endTransmission() == 0);
  if (!ack && rtcConnected) {
    // Single relay-EMI bus recovery retry if DS3231 was previously detected
    recoverI2CBus();
    Wire.beginTransmission(DS3231_ADDR);
    ack = (Wire.endTransmission() == 0);
  }
  if (!ack) {
    if (rtcConnected) {
      rtcMissCount++;
      if (rtcMissCount >= 2) rtcConnected = false;
    }
    xSemaphoreGive(i2cMutex);
    return false;
  }

  // Read Status Register (0x0F) to check OSF (Oscillator Stop Flag, bit 7)
  uint8_t statusReg = 0x80;
  Wire.beginTransmission(DS3231_ADDR);
  Wire.write(0x0F);
  if (Wire.endTransmission() == 0 && Wire.requestFrom((int)DS3231_ADDR, 1) == 1) {
    statusReg = Wire.read();
  } else {
    if (rtcConnected) {
      rtcMissCount++;
      if (rtcMissCount >= 2) rtcConnected = false;
    }
    xSemaphoreGive(i2cMutex);
    return false;
  }

  // Read 7 timekeeping registers (0x00..0x06)
  Wire.beginTransmission(DS3231_ADDR);
  Wire.write(0x00);
  if (Wire.endTransmission() != 0 || Wire.requestFrom((int)DS3231_ADDR, 7) != 7) {
    if (rtcConnected) {
      rtcMissCount++;
      if (rtcMissCount >= 2) rtcConnected = false;
    }
    xSemaphoreGive(i2cMutex);
    return false;
  }

  uint8_t buf[7];
  for (int i = 0; i < 7; i++) buf[i] = Wire.read();

  // Ensure EOSC# (bit 7 of Control Reg 0x0E) is 0 so battery backup keeps ticking on power loss
  Wire.beginTransmission(DS3231_ADDR);
  Wire.write(0x0E);
  if (Wire.endTransmission() == 0 && Wire.requestFrom((int)DS3231_ADDR, 1) == 1) {
    uint8_t ctrlReg = Wire.read();
    if (ctrlReg & 0x80) {
      Wire.beginTransmission(DS3231_ADDR);
      Wire.write(0x0E);
      Wire.write((uint8_t)(ctrlReg & ~0x80));
      Wire.endTransmission();
    }
  }

  rtcMissCount = 0;
  rtcConnected = true;
  bool osf = ((statusReg & 0x80) != 0);
  rtcBatteryLost = osf;
  xSemaphoreGive(i2cMutex);

  if (osf) return false; // Battery lost or fresh uninitialized DS3231

  int sec = bcdToDec(buf[0] & 0x7F);
  int mn  = bcdToDec(buf[1] & 0x7F);
  int hr  = 0;
  if (buf[2] & 0x40) {
    // 12-hour mode decoding fallback
    hr = bcdToDec(buf[2] & 0x1F);
    bool isPm = ((buf[2] & 0x20) != 0);
    if (hr == 12) hr = 0;
    if (isPm) hr += 12;
  } else {
    hr = bcdToDec(buf[2] & 0x3F);
  }
  int day  = bcdToDec(buf[4] & 0x3F);
  int mon  = bcdToDec(buf[5] & 0x1F);
  int year = 2000 + bcdToDec(buf[6]) + ((buf[5] & 0x80) ? 100 : 0);

  if (year < 2023 || year > 2099 || mon < 1 || mon > 12 || day < 1 || day > 31 ||
      hr < 0 || hr > 23 || mn < 0 || mn > 59 || sec < 0 || sec > 59) {
    return false;
  }

  int64_t u = utcYmdHmsToUnix(year, mon, day, hr, mn, sec);
  if (u < 1700000000LL || u > 4102444799LL) return false;

  outUnix = (time_t)u;
  return true;
}

// Writes UTC Unix timestamp into DS3231 (24-hour mode), enables VBAT oscillator, and clears OSF flag
bool ds3231WriteUnix(time_t unixSec) {
  if ((int64_t)unixSec < 1700000000LL || (int64_t)unixSec > 4102444799LL) return false;
  struct tm ti;
  gmtime_r(&unixSec, &ti);
  int yr = ti.tm_year + 1900;
  if (yr < 2000 || yr > 2099) return false;

  if (i2cMutex == nullptr || xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(120)) != pdTRUE) return false;

  Wire.beginTransmission(DS3231_ADDR);
  bool ack = (Wire.endTransmission() == 0);
  if (!ack && rtcConnected) {
    recoverI2CBus();
    Wire.beginTransmission(DS3231_ADDR);
    ack = (Wire.endTransmission() == 0);
  }
  if (!ack) {
    if (rtcConnected) {
      rtcMissCount++;
      if (rtcMissCount >= 2) rtcConnected = false;
    }
    xSemaphoreGive(i2cMutex);
    return false;
  }

  Wire.beginTransmission(DS3231_ADDR);
  Wire.write(0x00);
  Wire.write(decToBcd((uint8_t)ti.tm_sec));
  Wire.write(decToBcd((uint8_t)ti.tm_min));
  Wire.write(decToBcd((uint8_t)ti.tm_hour));      // Bit 6 = 0 -> 24-hour mode
  Wire.write(decToBcd((uint8_t)(ti.tm_wday + 1)));
  Wire.write(decToBcd((uint8_t)ti.tm_mday));
  Wire.write(decToBcd((uint8_t)(ti.tm_mon + 1))); // Century bit = 0 (2000-2099)
  Wire.write(decToBcd((uint8_t)(yr - 2000)));
  if (Wire.endTransmission() != 0) {
    if (rtcConnected) {
      rtcMissCount++;
      if (rtcMissCount >= 2) rtcConnected = false;
    }
    xSemaphoreGive(i2cMutex);
    return false;
  }

  // Ensure Control Register (0x0E) has EOSC# = 0 (oscillator stays ON under CR2032 battery)
  Wire.beginTransmission(DS3231_ADDR);
  Wire.write(0x0E);
  if (Wire.endTransmission() == 0 && Wire.requestFrom((int)DS3231_ADDR, 1) == 1) {
    uint8_t ctrlReg = Wire.read();
    Wire.beginTransmission(DS3231_ADDR);
    Wire.write(0x0E);
    Wire.write((uint8_t)(ctrlReg & ~0x80));
    Wire.endTransmission();
  }

  // Clear OSF (bit 7) in Status Register (0x0F)
  Wire.beginTransmission(DS3231_ADDR);
  Wire.write(0x0F);
  if (Wire.endTransmission() == 0 && Wire.requestFrom((int)DS3231_ADDR, 1) == 1) {
    uint8_t statusReg = Wire.read();
    Wire.beginTransmission(DS3231_ADDR);
    Wire.write(0x0F);
    Wire.write((uint8_t)(statusReg & ~0x80));
    Wire.endTransmission();
  }

  rtcMissCount = 0;
  rtcConnected = true;
  rtcBatteryLost = false;
  xSemaphoreGive(i2cMutex);
  return true;
}

// lwIP SNTP notification callback — keep lock-free & zero-I2C (handled safely on Core 1 in maintainRtcAndClock)
void onNtpTimeSync(struct timeval *tv) {
  if (tv != nullptr && (int64_t)tv->tv_sec > 1700000000LL) {
    ntpSyncedThisBoot = true;
    pendingRtcNtpWrite = true;
  }
}

bool setSystemAndRtcTime(unsigned long unixSec, const char* srcTag, bool forceUpdate) {
  if (unixSec < 1700000000UL || unixSec > 4102444799UL) return false;

  time_t now = 0;
  time(&now);
  unsigned long nowMs = millis();
  bool ntpFresh = ntpSyncedThisBoot && hasValidWifiSta() && (nowMs - lastNtpSyncMs < 7200000UL);
  if (!forceUpdate) {
    // Do not let passive browser polling override a fresh authoritative NTP sync
    if (ntpFresh && now > 1700000000) return false;
    int64_t diff = (int64_t)now - (int64_t)unixSec;
    if (now > 1700000000 && !rtcBatteryLost && llabs(diff) <= 60LL) return false;
  }

  struct timeval tv;
  tv.tv_sec = (time_t)unixSec;
  tv.tv_usec = 0;
  settimeofday(&tv, NULL);

  bool rtcOk = ds3231WriteUnix((time_t)unixSec);
  String tag = (srcTag && strlen(srcTag) > 0) ? String(srcTag) : String("SYNC");
  setClockSourceSafe(rtcOk ? (tag + " -> RTC") : tag);

  firstMilestoneDone = false;
  if (isLicensed) updateReservoirPumpEngine(nowMs);
  Serial.printf("[CLOCK] Updated via %s | Manila: %s | DS3231: %s\n",
                tag.c_str(), getManilaTimeStr(true).c_str(), rtcOk ? "SAVED" : "NOT FOUND");
  return true;
}

void rtcInitAndRestoreClock() {
  // Enforce Asia/Manila (UTC+8) POSIX TZ immediately even when offline
  setenv("TZ", "UTC-8", 1);
  tzset();

  time_t rtcNow = 0;
  bool rtcValid = ds3231ReadUnix(rtcNow);
  time_t sysNow = 0;
  time(&sysNow);

  if (ntpSyncedThisBoot && sysNow > 1700000000) {
    pendingRtcNtpWrite = false;
    lastNtpSyncMs = millis();
    bool rtcSaved = rtcConnected ? ds3231WriteUnix(sysNow) : false;
    setClockSourceSafe(rtcSaved ? "NTP -> RTC" : "NTP");
    Serial.printf("[RTC] NTP already synced on boot -> Manila: %s | DS3231: %s\n",
                  getManilaTimeStr(true).c_str(), rtcSaved ? "UPDATED" : "OFF");
  } else if (rtcValid && rtcNow > 1700000000) {
    struct timeval tv;
    tv.tv_sec = rtcNow;
    tv.tv_usec = 0;
    settimeofday(&tv, NULL);
    setClockSourceSafe("DS3231 RTC");
    Serial.printf("[RTC] DS3231 restored offline Manila time: %s\n", getManilaTimeStr(true).c_str());
  } else if (rtcConnected) {
    setClockSourceSafe(rtcBatteryLost ? "RTC BAT LOW" : "RTC NEEDS SYNC");
    Serial.println("[RTC] DS3231 detected at 0x68 (OSF/uninitialized) — waiting for NTP, Phone, or Manual sync.");
  } else {
    setClockSourceSafe((sysNow > 1700000000) ? "SOFT CLOCK" : "UNSYNCED");
    Serial.println("[RTC] DS3231 (0x68) not detected — using NTP / Phone Browser clock fallback.");
  }
  lastRtcMaintainMs = millis();
  lastRtcProbeMs = millis();
}

void maintainRtcAndClock() {
  unsigned long nowMs = millis();

  // 1) Handle completed NTP sync -> persist authoritative NTP time into DS3231 hardware RTC
  if (pendingRtcNtpWrite) {
    pendingRtcNtpWrite = false;
    time_t sysNow = 0;
    time(&sysNow);
    if (sysNow > 1700000000) {
      lastNtpSyncMs = nowMs;
      bool rtcSaved = ds3231WriteUnix(sysNow);
      setClockSourceSafe(rtcSaved ? "NTP -> RTC" : "NTP");
      firstMilestoneDone = false;
      if (isLicensed) updateReservoirPumpEngine(nowMs);
      Serial.printf("[RTC] NTP synced -> Manila: %s | DS3231: %s\n",
                    getManilaTimeStr(true).c_str(), rtcSaved ? "UPDATED" : "NOT FOUND");
    }
  }

  // 2) Every 10 minutes: keep ESP32 internal clock locked to DS3231 TCXO (±2 ppm) whenever offline or NTP is stale
  bool ntpFresh = ntpSyncedThisBoot && hasValidWifiSta() && (nowMs - lastNtpSyncMs < 7200000UL);
  if (rtcConnected && !rtcBatteryLost) {
    if (nowMs - lastRtcMaintainMs >= 600000UL) {
      lastRtcMaintainMs = nowMs;
      time_t rtcNow = 0;
      if (ds3231ReadUnix(rtcNow) && rtcNow > 1700000000) {
        time_t sysNow = 0;
        time(&sysNow);
        int64_t diff = (int64_t)sysNow - (int64_t)rtcNow;
        if (sysNow < 1700000000 || (!ntpFresh && llabs(diff) > 2LL)) {
          struct timeval tv;
          tv.tv_sec = rtcNow;
          tv.tv_usec = 0;
          settimeofday(&tv, NULL);
          setClockSourceSafe("DS3231 RTC");
          Serial.printf("[RTC] Drift correction applied from DS3231 (diff=%llds) -> Manila: %s\n",
                        (long long)diff, getManilaTimeStr(true).c_str());
        }
      }
    }
  } else {
    // 3) Re-probe every 60s if DS3231 was disconnected or waiting for initialization
    if (nowMs - lastRtcProbeMs >= 60000UL) {
      lastRtcProbeMs = nowMs;
      time_t rtcNow = 0;
      bool rtcValid = ds3231ReadUnix(rtcNow);
      if (rtcConnected) {
        time_t sysNow = 0;
        time(&sysNow);
        if (rtcValid && sysNow < 1700000000) {
          struct timeval tv;
          tv.tv_sec = rtcNow;
          tv.tv_usec = 0;
          settimeofday(&tv, NULL);
          setClockSourceSafe("DS3231 RTC");
          firstMilestoneDone = false;
          if (isLicensed) updateReservoirPumpEngine(nowMs);
        } else if ((!rtcValid || rtcBatteryLost) && sysNow > 1700000000) {
          if (ds3231WriteUnix(sysNow)) {
            setClockSourceSafe(ntpFresh ? "NTP -> RTC" : "SYNC -> RTC");
          }
        }
      }
    }
  }
}

// ===================== 4D. OFFLINE-FIRST NATURAL HUMAN VOICE ENGINE ===================
// Priority 1: Uploaded local MP3 in LittleFS (/voice/<slot>.mp3) — works 100% OFFLINE
// Priority 2: Online TTS ONLY if local MP3 is missing AND valid Wi-Fi router IP exists
// Priority 3: Skip immediately if offline & no MP3 (ZERO switch delay!)
void clearVoiceQueue() {
  voiceStopReq = true;
  if (voiceMutex != nullptr && xSemaphoreTake(voiceMutex, pdMS_TO_TICKS(30)) == pdTRUE) {
    voiceHead = 0;
    voiceTail = 0;
    voiceCount = 0;
    xSemaphoreGive(voiceMutex);
  }
}

void queueVoiceAlert(const char* mp3File, const char* spokenText, bool forcePlay) {
  if (!enableVoiceAlert && !forcePlay) return;
  if (otaInProgress || voiceUploading) return;

  if (xSemaphoreTake(voiceMutex, pdMS_TO_TICKS(30)) == pdTRUE) {
    int slot = voiceTail;
    if (voiceCount >= VOICE_QUEUE_SIZE) {
      slot = voiceHead;
      voiceHead = (voiceHead + 1) % VOICE_QUEUE_SIZE;
      voiceTail = (voiceTail + 1) % VOICE_QUEUE_SIZE;
    } else {
      voiceTail = (voiceTail + 1) % VOICE_QUEUE_SIZE;
      voiceCount++;
    }
    strncpy(voiceQueue[slot].mp3Path, mp3File ? mp3File : "", sizeof(voiceQueue[slot].mp3Path) - 1);
    voiceQueue[slot].mp3Path[sizeof(voiceQueue[slot].mp3Path) - 1] = '\0';
    strncpy(voiceQueue[slot].spokenText, spokenText ? spokenText : "", sizeof(voiceQueue[slot].spokenText) - 1);
    voiceQueue[slot].spokenText[sizeof(voiceQueue[slot].spokenText) - 1] = '\0';
    voiceQueue[slot].forcePlay = forcePlay;
    xSemaphoreGive(voiceMutex);
  }
}

void voiceTaskLoop(void * parameter) {
#if USE_I2S_VOICE
  vTaskDelay(pdMS_TO_TICKS(2500));
  if (psramFound() || ESP.getFreeHeap() > 110000) {
    audio = new Audio();
    if (audio != nullptr) {
      audio->setPinout(PIN_I2S_BCLK, PIN_I2S_LRC, PIN_I2S_DOUT);
      audio->setVolume(VOICE_VOLUME);
      Serial.println("[VOICE] I2S Audio initialized (Offline-First Mode).");
    }
  } else {
    Serial.println("[VOICE] Bypassed safely (low RAM / no PSRAM) to protect Wi-Fi.");
  }
#endif

  for (;;) {
    // Pause safely during OTA or MP3 upload to prevent LittleFS read/write conflict
    if (otaInProgress || voiceUploading) {
#if USE_I2S_VOICE
      if (audio != nullptr && (voiceStopReq || audio->isRunning())) {
        audio->stopSong();
        voiceStopReq = false;
      }
#endif
      voicePausedAck = true;
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }
    voicePausedAck = false;

#if USE_I2S_VOICE
    if (audio != nullptr) {
      if (voiceStopReq) {
        audio->stopSong();
        voiceStopReq = false;
      }
      audio->loop();
      if (!audio->isRunning()) {
        VoiceItem nextItem;
        bool hasNext = false;
        if (xSemaphoreTake(voiceMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
          if (voiceCount > 0) {
            nextItem = voiceQueue[voiceHead];
            voiceHead = (voiceHead + 1) % VOICE_QUEUE_SIZE;
            voiceCount--;
            hasNext = true;
          }
          xSemaphoreGive(voiceMutex);
        }

        if (hasNext && (enableVoiceAlert || nextItem.forcePlay) && !otaInProgress && !voiceUploading) {
          if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(30)) == pdTRUE) {
            lastSpokenText = String(nextItem.spokenText);
            xSemaphoreGive(stateMutex);
          }

          bool started = false;

          // PRIORITY 1: Always check uploaded offline MP3 in LittleFS FIRST
          if (!otaInProgress && !voiceUploading && fsReady && strlen(nextItem.mp3Path) > 0 && LittleFS.exists(nextItem.mp3Path)) {
            File chk = LittleFS.open(nextItem.mp3Path, FILE_READ);
            size_t fsz = chk ? chk.size() : 0;
            if (chk) chk.close();
            if (fsz > 128 && !otaInProgress && !voiceUploading) {
              Serial.printf("[VOICE] Playing Offline MP3: %s (%u B)\n", nextItem.mp3Path, (unsigned)fsz);
              started = audio->connecttoFS(LittleFS, nextItem.mp3Path);
            }
          }

          // PRIORITY 2: Only search Online TTS if NO uploaded MP3 exists, router has IP, and heap is healthy
          if (!started && !otaInProgress && !voiceUploading && hasValidWifiSta() && strlen(nextItem.spokenText) > 0 && ESP.getFreeHeap() > 45000) {
            Serial.printf("[VOICE] No MP3 -> Online TTS: %s\n", nextItem.spokenText);
            started = audio->connecttospeech(nextItem.spokenText, "en");
          }

          if (!started) {
            Serial.printf("[VOICE] Skipped (Offline & no MP3: %s)\n", nextItem.mp3Path);
          } else {
            vTaskDelay(pdMS_TO_TICKS(20));
          }
        }
      }
      vTaskDelay(pdMS_TO_TICKS(audio->isRunning() ? 1 : 25));
    } else {
      vTaskDelay(pdMS_TO_TICKS(100));
    }
#else
    VoiceItem nextItem;
    bool hasNext = false;
    if (xSemaphoreTake(voiceMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
      if (voiceCount > 0) {
        nextItem = voiceQueue[voiceHead];
        voiceHead = (voiceHead + 1) % VOICE_QUEUE_SIZE;
        voiceCount--;
        hasNext = true;
      }
      xSemaphoreGive(voiceMutex);
    }
    if (hasNext) {
      Serial.printf("[VOICE SIM] %s (MP3: %s)\n", nextItem.spokenText, nextItem.mp3Path);
    }
    vTaskDelay(pdMS_TO_TICKS(100));
#endif
  }
}

// ===================== 5. CORE HELPERS & DATE FORMATTER ====================
void setRelay(int pin, bool &stateVar, bool turnOn) {
  stateVar = turnOn;
  digitalWrite(pin, turnOn ? RELAY_ON : RELAY_OFF);
}

void setProbePower(bool ecOn, bool phOn) {
  ecProbeActive = ecOn;
  phProbeActive = phOn;
  if (PIN_PWR_EC >= 0) digitalWrite(PIN_PWR_EC, ecOn ? PROBE_PWR_ON : PROBE_PWR_OFF);
  if (PIN_PWR_PH >= 0) digitalWrite(PIN_PWR_PH, phOn ? PROBE_PWR_ON : PROBE_PWR_OFF);
}

void setAlertTextSafe(const String &alert) {
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    latestAlertMsg = sanitizeJson(alert);
    xSemaphoreGive(stateMutex);
  }
}

void setStateTextSafe(const String &st) {
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    systemStateText = sanitizeJson(st);
    xSemaphoreGive(stateMutex);
  }
}

void syncClockIfValid(unsigned long unixSec) {
  setSystemAndRtcTime(unixSec, "PHONE", false);
}

String formatMinOfDay24(int minOfDay) {
  int m = constrain(minOfDay, 0, 1439);
  char buf[8];
  snprintf(buf, sizeof(buf), "%02d:%02d", m / 60, m % 60);
  return String(buf);
}

String formatMinOfDay12(int minOfDay) {
  int m = constrain(minOfDay, 0, 1439);
  int hr24 = m / 60;
  int mn = m % 60;
  int hr12 = hr24 % 12;
  if (hr12 == 0) hr12 = 12;
  const char* ampm = (hr24 >= 12) ? "PM" : "AM";
  char buf[12];
  snprintf(buf, sizeof(buf), "%d:%02d %s", hr12, mn, ampm);
  return String(buf);
}

int parseTimeHHMM(const String &s, int defVal) {
  int colon = s.indexOf(':');
  if (colon == -1) return defVal;
  int hh = s.substring(0, colon).toInt();
  int mm = s.substring(colon + 1).toInt();
  if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return defVal;
  return hh * 60 + mm;
}

String formatTimestampPH(unsigned long unixSec, bool includeTime) {
  if (unixSec < 1000000000UL) return "N/A";
  time_t raw = (time_t)((int64_t)unixSec + PH_TZ_OFFSET_SEC);
  struct tm ti;
  gmtime_r(&raw, &ti);
  const char* months[] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
  char buf[44];
  int monIdx = (ti.tm_mon >= 0 && ti.tm_mon < 12) ? ti.tm_mon : 0;
  if (includeTime) {
    int hr12 = ti.tm_hour % 12;
    if (hr12 == 0) hr12 = 12;
    const char* ampm = (ti.tm_hour >= 12) ? "PM" : "AM";
    snprintf(buf, sizeof(buf), "%s %02d, %04d %02d:%02d %s",
             months[monIdx], ti.tm_mday, ti.tm_year + 1900, hr12, ti.tm_min, ampm);
  } else {
    snprintf(buf, sizeof(buf), "%s %02d, %04d",
             months[monIdx], ti.tm_mday, ti.tm_year + 1900);
  }
  return String(buf);
}

String getManilaTimeStr(bool includeSeconds) {
  time_t nowSec = 0;
  time(&nowSec);
  if (nowSec < 1700000000) return "UNSYNCED";
  time_t phRaw = (time_t)((int64_t)nowSec + PH_TZ_OFFSET_SEC);
  struct tm ti;
  gmtime_r(&phRaw, &ti);
  const char* months[] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
  int monIdx = (ti.tm_mon >= 0 && ti.tm_mon < 12) ? ti.tm_mon : 0;
  int hr12 = ti.tm_hour % 12;
  if (hr12 == 0) hr12 = 12;
  const char* ampm = (ti.tm_hour >= 12) ? "PM" : "AM";
  char buf[48];
  if (includeSeconds) {
    snprintf(buf, sizeof(buf), "%s %02d, %04d %02d:%02d:%02d %s",
             months[monIdx], ti.tm_mday, ti.tm_year + 1900, hr12, ti.tm_min, ti.tm_sec, ampm);
  } else {
    snprintf(buf, sizeof(buf), "%s %02d, %04d %02d:%02d %s",
             months[monIdx], ti.tm_mday, ti.tm_year + 1900, hr12, ti.tm_min, ampm);
  }
  return String(buf);
}

// Compact 6-char Manila clock for LCD2004 (e.g. "09:08P" or "--:-- ")
String getManilaClockCompact() {
  time_t nowSec = 0;
  time(&nowSec);
  if (nowSec < 1700000000) return "--:-- ";
  time_t phRaw = (time_t)((int64_t)nowSec + PH_TZ_OFFSET_SEC);
  struct tm ti;
  gmtime_r(&phRaw, &ti);
  int hr12 = ti.tm_hour % 12;
  if (hr12 == 0) hr12 = 12;
  char ap = (ti.tm_hour >= 12) ? 'P' : 'A';
  char buf[8];
  snprintf(buf, sizeof(buf), "%02d:%02d%c", hr12, ti.tm_min, ap);
  return String(buf);
}

// Halts dosing pumps, mixer, solenoid valve, and probes without power-cycling Reservoir Pump, Fan, or Mist
void stopDosingAndValve() {
  bool wasSession = valveSessionActive;
  setRelay(PIN_MIXER, stateMixer, false);
  setRelay(PIN_NUT_A, stateNutA, false);
  setRelay(PIN_NUT_B, stateNutB, false);
  setRelay(PIN_PH_UP, statePhUp, false);
  setRelay(PIN_PH_DOWN, statePhDown, false);
  setRelay(PIN_VALVE, stateValve, false);
  setProbePower(false, false);
  manualValveOvr = false;
  manualValveRemSec = 0;
  valveSessionActive = false;
  manualTestRequested = false;
  ecDoseCycleCount = 0;
  phDoseCycleCount = 0;
  currentTestPhase = PHASE_EC;
  ovrMixActive = false;
  doserState = DOSER_IDLE;
  doserRemSec = 0;
  if (wasSession) lastHourlyTest = millis();
}

void stopAllPumps(bool forceResOff) {
  setRelay(PIN_MIST, stateMist, false);
  setRelay(PIN_MIXER, stateMixer, false);
  setRelay(PIN_NUT_A, stateNutA, false);
  setRelay(PIN_NUT_B, stateNutB, false);
  setRelay(PIN_PH_UP, statePhUp, false);
  setRelay(PIN_PH_DOWN, statePhDown, false);
  setRelay(PIN_FAN, stateFan, false);
  setRelay(PIN_RES_PUMP, stateResPump, false);
  setRelay(PIN_VALVE, stateValve, false);
  setProbePower(false, false);
  if (forceResOff) resPumpForceOff = true;
  manualValveOvr = false;
  manualValveRemSec = 0;
  valveSessionActive = false;
  manualTestRequested = false;
  ecDoseCycleCount = 0;
  phDoseCycleCount = 0;
  currentTestPhase = PHASE_EC;
  ovrFanMode = OVR_NONE;
  ovrMistMode = OVR_NONE;
  ovrMixActive = false;
  doserState = DOSER_IDLE;
  mistState = MIST_IDLE;
  doserRemSec = 0;
  lastHourlyTest = millis();
}

bool isDoserLocked() {
  return (doserState != DOSER_IDLE && doserState != WAITING_LOCKOUT);
}

String sanitizeJson(String s) {
  String out;
  out.reserve(s.length());
  for (unsigned int i = 0; i < s.length(); i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '\\') out += '/';
    else if (c == '"') out += '\'';
    else if (c == '\n') out += ' ';
    else if (c == '\r' || c == 0x7F) continue;
    else if (c < 0x20) out += ' ';
    else out += (char)c;
  }
  return out;
}

String escapeJson(const String &s) {
  String out;
  out.reserve(s.length() + 8);
  for (unsigned int i = 0; i < s.length(); i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '\\') out += "\\\\";
    else if (c == '"') out += "\\\"";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') continue;
    else if (c == '\t') out += "\\t";
    else if (c < 0x20 || c == 0x7F) continue;
    else out += (char)c;
  }
  return out;
}

float extractJsonFloat(const String &src, const char* key, float defVal) {
  int p = src.indexOf(key);
  if (p == -1) return defVal;
  int idx = p + (int)strlen(key);
  const char* cs = src.c_str();
  int len = (int)src.length();
  while (idx < len && (cs[idx] == ' ' || cs[idx] == '\t' || cs[idx] == '\r' || cs[idx] == '\n' || cs[idx] == '"')) idx++;
  if (idx >= len) return defVal;
  char c = cs[idx];
  if (!isdigit((unsigned char)c) && c != '-' && c != '+' && c != '.') return defVal;
  char* endPtr = nullptr;
  float parsed = strtof(cs + idx, &endPtr);
  return (endPtr == cs + idx || !isfinite(parsed)) ? defVal : parsed;
}

unsigned long extractJsonULong(const String &src, const char* key, unsigned long defVal) {
  int p = src.indexOf(key);
  if (p == -1) return defVal;
  int idx = p + strlen(key);
  while (idx < (int)src.length() && (src[idx] == ' ' || src[idx] == '\t' || src[idx] == '\r' || src[idx] == '\n' || src[idx] == '"')) idx++;
  if (idx >= (int)src.length() || !isdigit((unsigned char)src[idx])) return defVal;
  unsigned long val = 0;
  while (idx < (int)src.length() && isdigit((unsigned char)src[idx])) {
    val = val * 10UL + (unsigned long)(src[idx] - '0');
    idx++;
  }
  return val;
}

String extractJsonString(const String &src, const char* key) {
  int p = src.indexOf(key);
  if (p == -1) return "";
  int idx = p + strlen(key);
  while (idx < (int)src.length() && (src[idx] == ' ' || src[idx] == '\t' || src[idx] == '\r' || src[idx] == '\n')) idx++;
  if (idx >= (int)src.length() || src[idx] != '"') return ""; // Strictly require string value (never jump over null!)
  idx++;
  String out;
  while (idx < (int)src.length()) {
    char c = src[idx++];
    if (c == '\\' && idx < (int)src.length()) {
      char n = src[idx++];
      if (n == '"' || n == '\\' || n == '/') out += n;
      else if (n == 'n') out += '\n';
      else if (n == 'r') out += '\r';
      else if (n == 't') out += '\t';
      else out += n;
    } else if (c == '"') {
      return out;
    } else {
      out += c;
    }
  }
  return "";
}

int extractJsonBool(const String &src, const char* key) {
  int p = src.indexOf(key);
  if (p == -1) return -1;
  int idx = p + strlen(key);
  while (idx < (int)src.length() && (src[idx] == ' ' || src[idx] == '\t' || src[idx] == '\r' || src[idx] == '\n')) idx++;
  if (src.startsWith("true", idx)) return 1;
  if (src.startsWith("false", idx)) return 0;
  return -1;
}

String urlEncode(String str) {
  String encoded = "";
  encoded.reserve(str.length() * 2);
  char c, code0, code1;
  for (unsigned int i = 0; i < str.length(); i++) {
    c = str.charAt(i);
    if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '~') {
      encoded += c;
    } else if (c == ' ') {
      encoded += "%20";
    } else if (c == '\n') {
      encoded += "%0A";
    } else {
      code1 = (c & 0xf) + '0'; if ((c & 0xf) > 9) code1 = (c & 0xf) - 10 + 'A';
      c = (c >> 4) & 0xf; code0 = c + '0'; if (c > 9) code0 = c - 10 + 'A';
      encoded += '%'; encoded += code0; encoded += code1;
    }
  }
  return encoded;
}

void queueTelegramRaw(const String &taggedMsg) {
  if (xSemaphoreTake(tgMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    if (tgQueueCount < TG_QUEUE_SIZE) {
      tgQueue[tgQueueTail] = taggedMsg;
      tgQueueTail = (tgQueueTail + 1) % TG_QUEUE_SIZE;
      tgQueueCount++;
    } else {
      tgQueue[tgQueueHead] = taggedMsg;
      tgQueueHead = (tgQueueHead + 1) % TG_QUEUE_SIZE;
      tgQueueTail = (tgQueueTail + 1) % TG_QUEUE_SIZE;
    }
    xSemaphoreGive(tgMutex);
  }
}

void queueTelegramAlert(String message) {
  int firstLineEnd = message.indexOf('\n');
  String headline = (firstLineEnd != -1) ? message.substring(0, firstLineEnd) : message;
  setAlertTextSafe(headline);
  String taggedMsg = "[" + getDeviceIdSafe() + "] " + message;
  queueTelegramRaw(taggedMsg);
}

void sendTelegramAlertNow(String message) {
  if (otaInProgress || voiceUploading || !hasValidWifiSta()) return;
  String tokenCopy = "", chatCopy = "";
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    tokenCopy = TELEGRAM_BOT_TOKEN;
    chatCopy = TELEGRAM_CHAT_ID;
    xSemaphoreGive(stateMutex);
  }
  tokenCopy.trim();
  chatCopy.trim();

  if (tokenCopy.length() > 10 && chatCopy.length() > 3) {
    HTTPClient https;
    https.setReuse(false);
    https.setConnectTimeout(2500);
    https.setTimeout(3000);
    String url = "https://api.telegram.org/bot" + tokenCopy + "/sendMessage";
    if (https.begin(url)) {
      https.addHeader("Content-Type", "application/x-www-form-urlencoded");
      String body = "chat_id=" + urlEncode(chatCopy) + "&text=" + urlEncode(message);
      https.POST(body);
      https.end();
    }
  }
}

bool addCropBatchRecord(const String &codeStr, const String &cropStr, int qtyVal, unsigned long sownTs) {
  String cleanCode = codeStr; cleanCode.trim();
  String cleanCrop = cropStr; cleanCrop.trim();
  if (cleanCode.length() == 0 || cleanCrop.length() == 0) return false;

  if (sownTs < 1600000000UL) {
    time_t nowSec; time(&nowSec);
    if (nowSec > 1600000000) sownTs = (unsigned long)nowSec;
    else return false;
  }

  bool added = false;
  char savedCode[16] = {0}, savedCrop[20] = {0};
  int savedQty = constrain(qtyVal, 1, 100000);

  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    for (int i = 0; i < MAX_BATCHES; i++) {
      if (!batches[i].active) {
        cleanCode.toCharArray(batches[i].code, sizeof(batches[i].code));
        cleanCrop.toCharArray(batches[i].crop, sizeof(batches[i].crop));
        batches[i].qty = savedQty;
        batches[i].sownTime = sownTs;
        batches[i].alert14 = false;
        batches[i].alert30 = false;
        batches[i].active = true;
        strncpy(savedCode, batches[i].code, sizeof(savedCode) - 1);
        savedCode[sizeof(savedCode) - 1] = '\0';
        strncpy(savedCrop, batches[i].crop, sizeof(savedCrop) - 1);
        savedCrop[sizeof(savedCrop) - 1] = '\0';
        added = true;
        break;
      }
    }
    xSemaphoreGive(stateMutex);
  }

  if (added) {
    saveBatches();
    queueVoiceAlert("/voice/batch_new.mp3", "New seed batch logged in the crop calendar.");
    String sownStr = formatTimestampPH(sownTs, true);
    String transStr = formatTimestampPH(sownTs + (14UL * 86400UL), false);
    String harvStart = formatTimestampPH(sownTs + (30UL * 86400UL), false);
    String harvEnd = formatTimestampPH(sownTs + (35UL * 86400UL), false);

    queueTelegramAlert("🌱 NEW SEED BATCH LOGGED!\n• Code: [" + String(savedCode) + "] " + String(savedCrop) +
                       "\n• Qty: " + String(savedQty) + " pcs" +
                       "\n• Sown: " + sownStr +
                       "\n• Transplant (Day 14): " + transStr +
                       "\n• Harvest (Day 30-35): " + harvStart + " to " + harvEnd);
  }
  return added;
}
// ===================== END OF PART 2 OF 7 =====================
    // ===================== START OF PART 3 OF 7 =====================

String triggerSmartOverride(String p) {
  unsigned long now = millis();

  if (!isLicensed) {
    setAlertTextSafe("System Locked: License Key Required.");
    return "ERR:License Key Required";
  }

  if (p == "stop") {
    clearVoiceQueue();
    stopAllPumps(true); // Explicit Emergency Stop forces Reservoir Pump OFF & resets hourly test timer
    // Hold climate relays OFF for their override windows so hot/dry sensors don't immediately snap them back ON
    ovrFanMode = OVR_FORCE_OFF;
    ovrFanStart = now;
    ovrMistMode = OVR_FORCE_OFF;
    ovrMistStart = now;
    saveSettings();
    queueVoiceAlert("/voice/stop.mp3", "Emergency stop activated. All pumps and solenoid valve are now turned off.");
    setAlertTextSafe("Emergency Stop: All relays & Solenoid Valve halted. Tap Reservoir Pump to resume AUTO.");
    queueCloudEvent("MANUAL", "err", "Emergency STOP — all pumps & valve halted");
    return "OK";
  }

  if (p == "voice") {
    enableVoiceAlert = !enableVoiceAlert;
    saveSettings();
    if (enableVoiceAlert) {
      queueVoiceAlert("/voice/voice_on.mp3", "Voice alerts enabled.", true);
      setAlertTextSafe("Voice Alerts: ENABLED.");
    } else {
      clearVoiceQueue();
      setAlertTextSafe("Voice Alerts: MUTED.");
    }
    return "OK";
  }

  if (p == "testvoice") {
    queueVoiceAlert("/voice/test.mp3", "Hello. SmartHydro Pro voice alert system is working properly.", true);
    setAlertTextSafe("Testing Human Voice Speaker...");
    return "OK";
  }

  // Hardware Float Switch Safety Interlock: block all water-dependent relays during LOW WATER fault (Exhaust Fan still allowed!)
  if (lowWaterFault && p != "fan") {
    String msg = "LOW WATER HALT: Refill reservoir tank first (GPIO 4 Float Switch tripped)!";
    setAlertTextSafe("⚠️ " + msg);
    return "ERR:" + msg;
  }

  if (p == "respump") {
    bool flowLocked = (doserState == VALVE_PRE_DELAY || doserState == TESTING_EC || doserState == EC_TO_PH_PAUSE || doserState == TESTING_PH || manualValveOvr);
    if (flowLocked) {
      String msg = "Reservoir Pump Locked: Valve Test Flow active (turn Valve OFF or press Emergency Stop).";
      setAlertTextSafe(msg);
      return "ERR:" + msg;
    }
    if (stateResPump && !resPumpForceOff) {
      resPumpForceOff = true;
      setRelay(PIN_RES_PUMP, stateResPump, false);
      resPumpRemSec = 0;
      if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        resPumpStatusText = "MANUAL OFF (OVERRIDE)";
        xSemaphoreGive(stateMutex);
      }
      saveSettings();
      queueVoiceAlert("/voice/res_off.mp3", "Reservoir irrigation pump turned off.");
      setAlertTextSafe("Reservoir Pump: Forced OFF (Schedule Overridden). Tap again to resume AUTO.");
      queueCloudEvent("MANUAL", "warn", "Reservoir Pump forced OFF (manual override)");
    } else {
      resPumpForceOff = false;
      resCycleIsOnPhase = true;
      resCycleInitialized = true;
      resCycleTimerStart = now;
      setRelay(PIN_RES_PUMP, stateResPump, true);
      updateReservoirPumpEngine(now);
      saveSettings();
      queueVoiceAlert("/voice/res_on.mp3", "Reservoir irrigation pump turned on, returning to auto schedule.");
      setAlertTextSafe("Reservoir Pump: ON & Returned to AUTO Schedule (" + String(resOnMin) + "m ON / " + String(resOffMin) + "m OFF).");
      queueCloudEvent("MANUAL", "info", "Reservoir Pump ON — resumed AUTO schedule");
    }
    return "OK";
  }

  if (p == "valve") {
    if (valveSessionActive || isDoserLocked()) {
      String msg = "Solenoid Valve Locked: Sequential EC -> pH Test & Dosing in progress!";
      setAlertTextSafe(msg);
      return "ERR:" + msg;
    }
    if (stateValve) {
      manualValveOvr = false;
      manualValveRemSec = 0;
      setRelay(PIN_VALVE, stateValve, false);
      setProbePower(false, false);
      updateReservoirPumpEngine(now);
      queueVoiceAlert("/voice/valve_off.mp3", "Solenoid valve is off. Main water supply is open.");
      setAlertTextSafe("Solenoid Valve: OFF (Main Supply Open / Auto Test Ready).");
    } else {
      manualValveOvr = true;
      manualValveStartMs = now;
      manualValveRemSec = constrain(manualValveMaxMin, 1, 30) * 60;
      setProbePower(false, false);
      setRelay(PIN_VALVE, stateValve, true);
      if (!stateResPump) setRelay(PIN_RES_PUMP, stateResPump, true);
      updateReservoirPumpEngine(now);
      queueVoiceAlert("/voice/valve_on.mp3", "Solenoid valve is on. Diverting water to the test box.");
      setAlertTextSafe("Solenoid Valve: Manual ON — Filling Test Box (" + String(valveDelaySec) + "s), Auto-OFF in " + String(manualValveMaxMin) + "m.");
    }
    return "OK";
  }

  if (p == "testnow") {
    if (isDoserLocked()) {
      String msg = "LOCKED: Test or dosing already active (" + String(doserRemSec) + "s left).";
      setAlertTextSafe(msg);
      return "ERR:" + msg;
    }
    if (!ads1Connected && !SIMULATE_SENSORS) {
      String msg = "Cannot start test: ADS1115 #1 (0x48) not connected!";
      setAlertTextSafe(msg);
      return "ERR:" + msg;
    }
    if (resPumpForceOff) {
      resPumpForceOff = false;
      saveSettings();
    }
    ovrMixActive = false;
    setRelay(PIN_MIXER, stateMixer, false);
    manualTestRequested = true;
    doserState = DOSER_IDLE;
    setAlertTextSafe("Starting Sequential Test: EC First -> 3s Pause -> pH...");
    queueCloudEvent("MANUAL", "info", "Manual EC -> pH Sequential Test triggered");
    return "OK";
  }

  if (p == "fan") {
    ovrFanStart = now;
    if (stateFan) {
      setRelay(PIN_FAN, stateFan, false);
      ovrFanMode = OVR_FORCE_OFF;
      queueVoiceAlert("/voice/fan_off.mp3", "Exhaust fan turned off.");
      setAlertTextSafe("Override: Exhaust Fan held OFF for " + String(fanRunSec) + "s.");
    } else {
      setRelay(PIN_FAN, stateFan, true);
      ovrFanMode = OVR_FORCE_ON;
      queueVoiceAlert("/voice/fan_on.mp3", "Exhaust fan turned on.");
      setAlertTextSafe("Override: Exhaust Fan forced ON for " + String(fanRunSec) + "s.");
    }
    return "OK";
  }

  if (p == "mist") {
    ovrMistStart = now;
    if (stateMist) {
      setRelay(PIN_MIST, stateMist, false);
      ovrMistMode = OVR_FORCE_OFF;
      mistState = MIST_IDLE;
      queueVoiceAlert("/voice/mist_off.mp3", "Misting pump turned off.");
      setAlertTextSafe("Override: Misting Pump held OFF for " + String(mistCooldownSec) + "s.");
    } else {
      setRelay(PIN_MIST, stateMist, true);
      ovrMistMode = OVR_FORCE_ON;
      queueVoiceAlert("/voice/mist_on.mp3", "Misting pump turned on.");
      setAlertTextSafe("Override: Misting Pump forced ON for " + String(mistBurstSec) + "s.");
    }
    return "OK";
  }

  if (p == "mixer") {
    if (isDoserLocked()) {
      String msg = "Water Mixer Locked: Active dosing in progress!";
      setAlertTextSafe(msg);
      return "ERR:" + msg;
    }
    if (stateMixer) {
      setRelay(PIN_MIXER, stateMixer, false);
      ovrMixActive = false;
      queueVoiceAlert("/voice/mix_off.mp3", "Reservoir mixer turned off.");
      setAlertTextSafe("Override: Water Mixer turned OFF.");
    } else {
      setRelay(PIN_MIXER, stateMixer, true);
      ovrMixActive = true;
      ovrMixStart = now;
      queueVoiceAlert("/voice/mixing.mp3", "Mixing the reservoir.");
      setAlertTextSafe("Override: Water Mixer ON (" + String(mixBurstSec) + "s).");
    }
    return "OK";
  }

  if (isDoserLocked()) {
    String msg = "LOCKED: Wait " + String(doserRemSec) + "s for active test/mixing to finish!";
    setAlertTextSafe(msg);
    return "ERR:" + msg;
  }

  if (p == "nuta") {
    firstNutIsA = true;
    valveSessionActive = false;
    manualValveOvr = false;
    ovrMixActive = false;
    setRelay(PIN_MIXER, stateMixer, false);
    setRelay(PIN_VALVE, stateValve, false);
    setProbePower(false, false);
    setRelay(PIN_NUT_A, stateNutA, true);
    doserState = DOSING_FIRST_NUT;
    doserTimerStart = now;
    queueVoiceAlert("/voice/dose_nuta.mp3", "Manual override. Dosing Nutrient A now.");
    setAlertTextSafe("Override Nut A (" + String(doseBurstSec) + "s): Dosing A -> " + String(mixBurstSec) + "s Mix -> Auto Nut B!");
    queueCloudEvent("DOSE_EC", "info", "Manual Nut A -> B dose (" + String(doseBurstSec) + "s)", true);
    return "OK";
  } else if (p == "nutb") {
    firstNutIsA = false;
    valveSessionActive = false;
    manualValveOvr = false;
    ovrMixActive = false;
    setRelay(PIN_MIXER, stateMixer, false);
    setRelay(PIN_VALVE, stateValve, false);
    setProbePower(false, false);
    setRelay(PIN_NUT_B, stateNutB, true);
    doserState = DOSING_FIRST_NUT;
    doserTimerStart = now;
    queueVoiceAlert("/voice/dose_nutb.mp3", "Manual override. Dosing Nutrient B now.");
    setAlertTextSafe("Override Nut B (" + String(doseBurstSec) + "s): Dosing B -> " + String(mixBurstSec) + "s Mix -> Auto Nut A!");
    queueCloudEvent("DOSE_EC", "info", "Manual Nut B -> A dose (" + String(doseBurstSec) + "s)", true);
    return "OK";
  } else if (p == "phup") {
    if (phUpBurstSec <= 0) { setAlertTextSafe("pH UP disabled (Burst=0s)."); return "ERR:pH UP disabled (Burst=0s)."; }
    valveSessionActive = false;
    manualValveOvr = false;
    ovrMixActive = false;
    setRelay(PIN_MIXER, stateMixer, false);
    setRelay(PIN_VALVE, stateValve, false);
    setProbePower(false, false);
    setRelay(PIN_PH_UP, statePhUp, true);
    doserState = DOSING_PH_UP;
    doserTimerStart = now;
    queueVoiceAlert("/voice/dose_phup.mp3", "Manual override. Dosing P H Up now.");
    setAlertTextSafe("Override pH UP: Dosing (" + String(phUpBurstSec) + "s) + Mixing.");
    queueCloudEvent("DOSE_PHU", "info", "Manual pH UP dose (" + String(phUpBurstSec) + "s)", false, true);
    return "OK";
  } else if (p == "phdown") {
    if (phDownBurstSec <= 0) { setAlertTextSafe("pH DOWN disabled (Burst=0s)."); return "ERR:pH DOWN disabled (Burst=0s)."; }
    valveSessionActive = false;
    manualValveOvr = false;
    ovrMixActive = false;
    setRelay(PIN_MIXER, stateMixer, false);
    setRelay(PIN_VALVE, stateValve, false);
    setProbePower(false, false);
    setRelay(PIN_PH_DOWN, statePhDown, true);
    doserState = DOSING_PH_DOWN;
    doserTimerStart = now;
    queueVoiceAlert("/voice/dose_phdn.mp3", "Manual override. Dosing P H Down now.");
    setAlertTextSafe("Override pH DOWN: Dosing (" + String(phDownBurstSec) + "s) + Mixing.");
    queueCloudEvent("DOSE_PHD", "info", "Manual pH DOWN dose (" + String(phDownBurstSec) + "s)", false, false, true);
    return "OK";
  }
  return "ERR:Unknown command";
}

String generateAIStatusReport() {
  String r;
  r.reserve(1500);
  String stCopy = "AUTO AI READY", rsCopy = "AUTO SCHEDULE", devCopy = "", clkSrcCopy = "UNSYNCED";
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    stCopy = systemStateText;
    rsCopy = resPumpStatusText;
    devCopy = deviceId;
    clkSrcCopy = clockSourceText;
    xSemaphoreGive(stateMutex);
  }
  if (devCopy.length() < 3) devCopy = getDefaultDeviceId();

  unsigned long upSec = millis() / 1000UL;
  unsigned long upHr = upSec / 3600UL;
  unsigned long upMin = (upSec % 3600UL) / 60UL;
  int issues = 0;
  const char* rtcStatStr = rtcConnected ? (rtcBatteryLost ? "BAT_LOW" : "OK") : "OFF";

  r = "🌱 SmartHydro PRO v11.3 S3 [" + devCopy + "] — AI REPORT\n";
  r += "🕒 Time (Manila): " + getManilaTimeStr(false) + " [" + clkSrcCopy + "]\n";
  r += "⏱️ Uptime: " + String(upHr) + "h " + String(upMin) + "m | Status: 🤖 " + stCopy + "\n";
  r += "🔌 HW: ADS1=" + String(ads1Connected ? "OK" : "OFF") + " | ADS2=" + String(ads2Connected ? "OK" : "OFF") + " | LCD=" + String(lcdConnected ? "OK" : "OFF") + " | RTC=" + String(rtcStatStr) + "\n\n";

  r += "📊 1. WATER & NUTRIENTS (Water Comp: " + fmtJsonFloat(calWaterTemp, 1, 25.0f) + "°C)\n";
  r += "• Acidity (pH): " + fmtJsonFloat(currentPH, 2) + " (Target: " + fmtJsonFloat(targetPHMin, 1, 5.5f) + "-" + fmtJsonFloat(targetPHMax, 1, 6.5f) + ")\n";
  if (currentPH < targetPHMin || currentPH > targetPHMax) issues++;

  int ppm = (int)(safeFloat(currentEC, 0.0f, 0.0f, 15.0f) * PPM_MULTIPLIER + 0.5f);
  r += "• Nutrients (EC/TDS): " + fmtJsonFloat(currentEC, 2) + " EC | " + String(ppm) + " PPM (Target EC: " + fmtJsonFloat(targetECMin, 1, 1.2f) + "-" + fmtJsonFloat(targetECMax, 1, 1.5f) + ")\n";
  if (currentEC < targetECMin || currentEC > targetECMax) issues++;
  r += "• Solenoid Valve (NO): " + String(stateValve ? "ON (Diverting to Test Box)" : ("OFF (Main Open • Next: " + String(nextTestRemMin) + "m)")) + "\n";

  r += "\n🌤️ 2. CLIMATE & IRRIGATION\n";
  r += "• Temp & Hum (0-5V): " + fmtJsonFloat(currentTemp, 1) + "°C | " + fmtJsonFloat(currentHum, 0) + "% RH\n";
  if (currentTemp >= tempFanOn) issues++;
  if (currentHum >= 2.0f && currentHum <= humMistOn) issues++;
  r += "• Exhaust Fan: " + String(stateFan ? "ON 🪭" : "OFF") + " (ON >= " + fmtJsonFloat(tempFanOn, 1, 29.0f) + "°C | OFF <= " + fmtJsonFloat(tempFanOff, 1, 27.0f) + "°C)\n";
  r += "• Misting Pump: " + String(stateMist ? "ON 💨" : "OFF") + " (Dry <= " + fmtJsonFloat(humMistOn, 0, 35.0f) + "% -> Perfect >= " + fmtJsonFloat(humMistOff, 0, 55.0f) + "%)\n";
  r += "• Reservoir Pump: " + String(stateResPump ? "ON 🌊" : "OFF") + " [" + rsCopy + "]\n";
  r += "• Room AQI: " + String(currentAQI) + "%\n";

  r += "\n🧠 AI CONCLUSION:\n";
  if (!ads1Connected && !climateConnected && !SIMULATE_SENSORS) {
    r += "⚠️ Walang naka-detect na sensors (ADS1/ADS2 unplugged). Naka-pause ang Auto Dosing.";
  } else if (issues == 0) {
    r += "🌟 100% OPTIMAL! Susunod na auto-report sa loob ng " + String(tgIntervalMin) + " minuto.";
  } else {
    r += "🔎 May " + String(issues) + " parameter na labas sa target. Kusang nag-a-adjust ang Auto AI Engine.";
  }
  return r;
}

String generateAICropReport() {
  String devCopy = getDeviceIdSafe();
  String r = "📅 SmartHydro PRO [" + devCopy + "] — CROP SCHEDULE (30-35d Cycle)\n\n";
  time_t now; time(&now);
  int count = 0;
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(80)) == pdTRUE) {
    for (int i = 0; i < MAX_BATCHES; i++) {
      if (batches[i].active) {
        count++;
        int days = (now > 1600000000 && batches[i].sownTime > 1600000000UL && now > (time_t)batches[i].sownTime)
                   ? (int)((now - (time_t)batches[i].sownTime) / 86400) : 0;
        r += "🌱 [" + String(batches[i].code) + "] " + String(batches[i].crop) + " — " + String(batches[i].qty) + " pcs (Day " + String(days) + ")\n";
        r += " • Sown: " + formatTimestampPH(batches[i].sownTime, true) + "\n";
        r += " • Transplant (14d): " + formatTimestampPH(batches[i].sownTime + (14UL * 86400UL), false) + "\n";
        r += " • Harvest (30-35d): " + formatTimestampPH(batches[i].sownTime + (30UL * 86400UL), false) + " to " + formatTimestampPH(batches[i].sownTime + (35UL * 86400UL), false) + "\n\n";
      }
    }
    xSemaphoreGive(stateMutex);
  }
  if (count == 0) r += "Wala pang nakatalang Batch sa Calendar.\n";
  return r;
}

void checkTelegramMessages() {
  if (!isLicensed || otaInProgress || voiceUploading || !hasValidWifiSta()) return;
  if (pendingResetTgUid) {
    pendingResetTgUid = false;
    lastUpdateId = 0;
    saveTgUpdateId(0);
  }
  String tokenCopy = "", chatCopy = "", devCopy = "";
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    tokenCopy = TELEGRAM_BOT_TOKEN;
    chatCopy = TELEGRAM_CHAT_ID;
    devCopy = deviceId;
    xSemaphoreGive(stateMutex);
  }
  tokenCopy.trim();
  chatCopy.trim();
  if (devCopy.length() < 3) devCopy = getDefaultDeviceId();
  if (tokenCopy.length() <= 10 || chatCopy.length() <= 3) return;

  HTTPClient https;
  https.setReuse(false);
  https.setConnectTimeout(2500);
  https.setTimeout(3000);
  String url = "https://api.telegram.org/bot" + tokenCopy + "/getUpdates?offset=" + String(lastUpdateId + 1) + "&limit=1";
  if (https.begin(url)) {
    String payload;
    if (https.GET() == 200 && httpReadBodyBounded(https, payload, 24576UL) == HTTP_CODE_OK) {
      unsigned long parsedUid = extractJsonULong(payload, "\"update_id\":", 0);
      if (parsedUid > 0) {
        long newUid = (long)parsedUid;
        if (newUid > lastUpdateId) {
          lastUpdateId = newUid;
          saveTgUpdateId(lastUpdateId);
        }

        // Security check: Only accept commands from authorized TELEGRAM_CHAT_ID
        bool authorized = false;
        int chatObjPos = payload.indexOf("\"chat\":");
        if (chatObjPos != -1) {
          int idPos = payload.indexOf("\"id\":", chatObjPos);
          if (idPos != -1) {
            int s = idPos + 5;
            while (s < (int)payload.length() && payload[s] == ' ') s++;
            int e = s;
            while (e < (int)payload.length() && (isdigit((unsigned char)payload[e]) || payload[e] == '-')) e++;
            authorized = (payload.substring(s, e) == chatCopy);
          }
        }

        if (authorized) {
          String cmd = extractJsonString(payload, "\"text\":");
          cmd.trim();
          cmd.toLowerCase();
          if (cmd.length() > 0) {
            // Strip optional @BotName suffix for group chats or Telegram menu taps
            int spIdx = cmd.indexOf(' ');
            String firstTok = (spIdx != -1) ? cmd.substring(0, spIdx) : cmd;
            int atIdx = firstTok.indexOf('@');
            if (atIdx != -1) firstTok = firstTok.substring(0, atIdx);

            https.end();
            if (firstTok.indexOf("status") != -1 || firstTok.indexOf("report") != -1) sendTelegramAlertNow(generateAIStatusReport());
            else if (firstTok.indexOf("crop") != -1 || firstTok.indexOf("batch") != -1) sendTelegramAlertNow(generateAICropReport());
            else if (firstTok == "/respump" || firstTok == "/pump") {
              if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) { cloudPumpCmd = "respump"; pendingCloudPump = true; xSemaphoreGive(stateMutex); }
              sendTelegramAlertNow("[" + devCopy + "] 🌊 Reservoir Pump toggle queued!");
            } else if (firstTok == "/valve") {
              if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) { cloudPumpCmd = "valve"; pendingCloudPump = true; xSemaphoreGive(stateMutex); }
              sendTelegramAlertNow("[" + devCopy + "] 🚰 Solenoid Valve (NO Diverter) toggle queued!");
            } else if (firstTok == "/testnow") {
              if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) { cloudPumpCmd = "testnow"; pendingCloudPump = true; xSemaphoreGive(stateMutex); }
              sendTelegramAlertNow("[" + devCopy + "] 🧪 Starting Sequential EC -> 3s -> pH Test now!");
            } else if (firstTok == "/mist") {
              if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) { cloudPumpCmd = "mist"; pendingCloudPump = true; xSemaphoreGive(stateMutex); }
              sendTelegramAlertNow("[" + devCopy + "] 💦 Override: Misting toggle queued!");
            } else if (firstTok == "/mixer") {
              if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) { cloudPumpCmd = "mixer"; pendingCloudPump = true; xSemaphoreGive(stateMutex); }
              sendTelegramAlertNow("[" + devCopy + "] 🌀 Override: Water Mixer toggle queued!");
            } else if (firstTok == "/fan") {
              if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) { cloudPumpCmd = "fan"; pendingCloudPump = true; xSemaphoreGive(stateMutex); }
              sendTelegramAlertNow("[" + devCopy + "] 🪭 Override: Exhaust Fan toggle queued!");
            } else if (firstTok == "/nuta") {
              if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) { cloudPumpCmd = "nuta"; pendingCloudPump = true; xSemaphoreGive(stateMutex); }
              sendTelegramAlertNow("[" + devCopy + "] 🧪 Override: Balanced Nut A + B sequence queued!");
            } else if (firstTok == "/voice") {
              if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) { cloudPumpCmd = "voice"; pendingCloudPump = true; xSemaphoreGive(stateMutex); }
              sendTelegramAlertNow("[" + devCopy + "] 🔊 Voice Alerts toggle queued!");
            } else if (firstTok == "/stop") {
              if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) { cloudPumpCmd = "stop"; pendingCloudPump = true; xSemaphoreGive(stateMutex); }
              sendTelegramAlertNow("[" + devCopy + "] 🛑 Emergency Stop queued!");
            } else {
              sendTelegramAlertNow("🤖 SmartHydro v11.3 S3 [" + devCopy + "] Commands:\n/status, /crops, /respump, /valve, /testnow, /nuta, /mist, /mixer, /fan, /voice, /stop");
            }
            return;
          }
        }
      }
    }
    https.end();
  }
}

bool ensureFirebaseAuth() {
  if (otaInProgress || voiceUploading || !hasValidWifiSta()) return false;
  if (fbTokenResetReq) {
    fbTokenResetReq = false;
    fbIdToken = "";
    fbTokenTime = 0;
  }

  String apiKeyCopy = "", emailCopy = "", passCopy = "";
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    apiKeyCopy = FB_API_KEY;
    emailCopy = FB_EMAIL;
    passCopy = FB_PASSWORD;
    xSemaphoreGive(stateMutex);
  }
  apiKeyCopy.trim();
  emailCopy.trim();

  // If Firebase Auth credentials are blank, run in open bench-test mode (no ?auth= query)
  if (apiKeyCopy.length() < 20 || emailCopy.length() < 5 || passCopy.length() < 6) {
    fbIdToken = "";
    return true;
  }

  // Reuse cached ID Token for 50 minutes (3,000,000 ms) before refreshing
  if (fbIdToken.length() > 50 && (millis() - fbTokenTime < 3000000UL)) {
    return true;
  }

  HTTPClient authHttp;
  authHttp.setReuse(false);
  authHttp.setConnectTimeout(2500);
  authHttp.setTimeout(3500);
  String authUrl = "https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=" + urlEncode(apiKeyCopy);
  if (authHttp.begin(authUrl)) {
    authHttp.addHeader("Content-Type", "application/json");
    String body = "{\"email\":\"" + escapeJson(emailCopy) + "\",\"password\":\"" + escapeJson(passCopy) + "\",\"returnSecureToken\":true}";
    int code = authHttp.POST(body);
    String resp;
    if (code == 200 && httpReadBodyBounded(authHttp, resp, 8192UL) == HTTP_CODE_OK) {
      String tok = extractJsonString(resp, "\"idToken\":");
      if (tok.length() > 50) {
        fbIdToken = tok;
        fbTokenTime = millis();
        authHttp.end();
        return true;
      }
    }
    authHttp.end();
  }
  fbIdToken = "";
  fbTokenTime = 0;
  return false;
}

// ===================== 5C. BOUNDED HTTP & CLOUD HISTORICAL LOGGER (v11.3.1 — MANILA UTC+8) =====================
// Chunked-encoding-safe bounded Stream sink for HTTPClient::writeToStream() (prevents OOM on large payloads)
class BoundedStringStream : public Stream {
public:
  String &buf;
  size_t limit;
  bool overflow;
  bool oom;
  BoundedStringStream(String &b, size_t maxB) : buf(b), limit(maxB), overflow(false), oom(false) {}
  size_t write(uint8_t c) override {
    if (overflow || oom) return 0;
    if (otaInProgress || voiceUploading || ESP.getFreeHeap() < 28672UL) { oom = true; return 0; }
    if (buf.length() + 1 > limit) { overflow = true; return 0; }
    if (!buf.concat((char)(c == 0 ? ' ' : c))) { oom = true; return 0; }
    return 1;
  }
  size_t write(const uint8_t *data, size_t size) override {
    if (size == 0) return 0;
    if (overflow || oom || !data) return 0;
    if (otaInProgress || voiceUploading || ESP.getFreeHeap() < 28672UL) { oom = true; return 0; }
    if (buf.length() + size > limit) { overflow = true; return 0; }
    char chunk[257];
    size_t off = 0;
    while (off < size) {
      size_t n = min((size_t)256, size - off);
      memcpy(chunk, data + off, n);
      for (size_t i = 0; i < n; i++) if (chunk[i] == '\0') chunk[i] = ' ';
      chunk[n] = '\0';
      if (!buf.concat(chunk)) { oom = true; return 0; }
      off += n;
    }
    return size;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
};

int httpReadBodyBounded(HTTPClient &http, String &out, size_t maxBytes) {
  out = "";
  int contentLen = http.getSize(); // -1 when Transfer-Encoding: chunked
  if (contentLen > 0 && (size_t)contentLen > maxBytes) return -413;
  size_t reserveSz = (contentLen > 0) ? (size_t)contentLen : min(maxBytes, (size_t)2048);
  if (ESP.getFreeHeap() < reserveSz + 32768UL) return -507;
  if (reserveSz > 0 && !out.reserve(reserveSz + 1)) return -507;
  BoundedStringStream sink(out, maxBytes);
  int written = http.writeToStream(&sink);
  if (sink.overflow) { out = ""; return -413; }
  if (sink.oom) { out = ""; return -507; }
  if (otaInProgress || voiceUploading) { out = ""; return -503; }
  if (written < 0) { out = ""; return written; }
  return HTTP_CODE_OK;
}

int httpGetBounded(HTTPClient &http, const String &url, String &out, size_t maxBytes) {
  out = "";
  http.setReuse(false);
  if (!http.begin(url)) return -1;
  int code = http.GET();
  if (code == HTTP_CODE_OK) {
    int rc = httpReadBodyBounded(http, out, maxBytes);
    http.end();
    return rc;
  }
  http.end();
  return code;
}

bool isValidMonthKey(const char* s) {
  if (!s || strlen(s) != 7 || s[4] != '-') return false;
  for (int i = 0; i < 7; i++) {
    if (i == 4) continue;
    if (!isdigit((unsigned char)s[i])) return false;
  }
  int yr = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 + (s[3] - '0');
  int mo = (s[5] - '0') * 10 + (s[6] - '0');
  return (yr >= 2020 && yr <= 2099 && mo >= 1 && mo <= 12);
}

bool isValidDateKey(const char* s) {
  if (!s || strlen(s) != 10 || s[4] != '-' || s[7] != '-') return false;
  for (int i = 0; i < 10; i++) {
    if (i == 4 || i == 7) continue;
    if (!isdigit((unsigned char)s[i])) return false;
  }
  int yr = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 + (s[3] - '0');
  int mo = (s[5] - '0') * 10 + (s[6] - '0');
  int dy = (s[8] - '0') * 10 + (s[9] - '0');
  if (yr < 2020 || yr > 2099 || mo < 1 || mo > 12 || dy < 1) return false;
  static const uint8_t mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
  int maxD = mdays[mo - 1];
  if (mo == 2 && ((yr % 4 == 0 && yr % 100 != 0) || (yr % 400 == 0))) maxD = 29;
  return (dy <= maxD);
}

bool isDailyRollupSane(const DailyRollup &r) {
  if (r.magic != DAILY_ROLLUP_MAGIC) return false;
  if (r.dateKey[sizeof(r.dateKey) - 1] != '\0') return false;
  if (!isValidDateKey(r.dateKey)) return false;
  if (r.n > 60000 || r.phN > r.n || r.ecN > r.n || r.cN > r.n || r.okN > r.n) return false;
  if (!isfinite(r.phSum) || !isfinite(r.phMin) || !isfinite(r.phMax)) return false;
  if (!isfinite(r.ecSum) || !isfinite(r.ecMin) || !isfinite(r.ecMax)) return false;
  if (!isfinite(r.tSum)  || !isfinite(r.tMin)  || !isfinite(r.tMax))  return false;
  if (!isfinite(r.hSum)  || !isfinite(r.hMin)  || !isfinite(r.hMax))  return false;
  if (r.phSum < 0.0f || r.ecSum < 0.0f || r.hSum < 0.0f) return false;
  if (r.phN > 0 && (r.phMin <= 0.0f || r.phMax >= 15.0f || r.phMin > r.phMax)) return false;
  if (r.ecN > 0 && (r.ecMin < 0.0f  || r.ecMax >= 25.0f || r.ecMin > r.ecMax)) return false;
  if (r.cN > 0  && (r.tMin < -30.0f || r.tMax > 85.0f   || r.tMin > r.tMax || r.hMin < 0.0f || r.hMax > 100.0f || r.hMin > r.hMax)) return false;
  return true;
}

void setLastHistErrSafe(const String &err) {
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(30)) == pdTRUE) {
    lastHistErr = err;
    xSemaphoreGive(stateMutex);
  }
}

void invalidateHistProxyCacheLocked() {
  histCacheKey = "";
  histCacheJson = "";
  histCacheErr = "";
  histCacheHttp = 0;
  histCacheValid = false;
  histCacheMs = 0;
}

void clearSimSensorState() {
  pendingCloudTestLog = false;
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    pendingCloudPt.valid = false;
    xSemaphoreGive(stateMutex);
  }
  ads1Connected = false;
  ads2Connected = false;
  climateConnected = false;
  ads1MissCount = 0;
  ads2MissCount = 0;
  hasValidValveReading = false;
  currentPH = 0.0f;
  currentEC = 0.0f;
  currentTemp = 0.0f;
  currentHum = 0.0f;
}

void formatManilaDateKeys(unsigned long unixSec, char* monthBuf, size_t mSz, char* dateBuf, size_t dSz) {
  time_t raw = (time_t)((int64_t)unixSec + PH_TZ_OFFSET_SEC);
  struct tm ti;
  gmtime_r(&raw, &ti);
  int yr = constrain(ti.tm_year + 1900, 0, 9999);
  int mo = constrain(ti.tm_mon + 1, 1, 12);
  int dy = constrain(ti.tm_mday, 1, 31);
  if (monthBuf && mSz > 0) snprintf(monthBuf, mSz, "%04d-%02d", yr, mo);
  if (dateBuf && dSz > 0) snprintf(dateBuf, dSz, "%04d-%02d-%02d", yr, mo, dy);
}

void resetDailyRollupStruct(DailyRollup &r, const char* dateKey) {
  memset(&r, 0, sizeof(r));
  r.magic = DAILY_ROLLUP_MAGIC;
  if (dateKey && dateKey[0]) {
    strncpy(r.dateKey, dateKey, sizeof(r.dateKey) - 1);
    r.dateKey[sizeof(r.dateKey) - 1] = '\0';
  }
  r.phMin = 99.0f; r.phMax = 0.0f;
  r.ecMin = 99.0f; r.ecMax = 0.0f;
  r.tMin  = 99.0f; r.tMax  = -99.0f;
  r.hMin  = 99.0f; r.hMax  = 0.0f;
}

static inline bool rollupHasActivity(const DailyRollup &r) {
  return (r.n > 0 || r.tests > 0 || r.dEc > 0 || r.dPhU > 0 || r.dPhD > 0 || r.lowW > 0);
}

static inline uint16_t addCapU16(uint16_t a, uint16_t b, uint16_t cap = 60000) {
  uint32_t s = (uint32_t)a + (uint32_t)b;
  return (s > cap) ? cap : (uint16_t)s;
}

void ensureRollupDateLocked(const char* dateKey) {
  if (!dateKey || !dateKey[0]) return;
  if (todayRollup.magic != DAILY_ROLLUP_MAGIC || todayRollup.dateKey[0] == '\0') {
    resetDailyRollupStruct(todayRollup, dateKey);
    rollupRev++;
    return;
  }
  if (strcmp(todayRollup.dateKey, dateKey) != 0) {
    // Preserve yesterday's unsent rollup (e.g. if WiFi was offline across midnight)
    if (cloudDailyDirty && rollupHasActivity(todayRollup)) {
      prevUnsentRollup = todayRollup;
      hasPrevUnsentRollup = true;
    }
    resetDailyRollupStruct(todayRollup, dateKey);
    rollupLoadedFromNvs = false;
    cloudDailyDirty = false;
    pendingSaveRollup = true;
    rollupRev++;
  }
}

void loadDailyRollup() {
  resetDailyRollupStruct(todayRollup, "");
  rollupLoadedFromNvs = false;
  time_t nowSec = 0; time(&nowSec);
  char curDate[12] = "";
  if (nowSec >= 1700000000) formatManilaDateKeys((unsigned long)nowSec, NULL, 0, curDate, sizeof(curDate));

  DailyRollup tmp;
  bool loaded = false;
  bool corrupt = false;
  if (xSemaphoreTake(nvsMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
    if (prefs.begin("sh_hist", true)) {
      if (prefs.getBytesLength("rollup") == sizeof(DailyRollup)) {
        prefs.getBytes("rollup", &tmp, sizeof(DailyRollup));
        tmp.dateKey[sizeof(tmp.dateKey) - 1] = '\0';
        if (isDailyRollupSane(tmp)) loaded = true;
        else corrupt = true;
      }
      prefs.end();
    }
    xSemaphoreGive(nvsMutex);
  }
  if (corrupt) Serial.println("[HIST] Corrupt NVS daily rollup discarded; starting fresh.");

  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    if (loaded && curDate[0] && strcmp(tmp.dateKey, curDate) == 0) {
      todayRollup = tmp;
      rollupLoadedFromNvs = true;
      if (rollupHasActivity(todayRollup)) cloudDailyDirty = true;
    } else if (curDate[0]) {
      resetDailyRollupStruct(todayRollup, curDate);
      if (corrupt) pendingSaveRollup = true;
    } else if (loaded) {
      todayRollup = tmp;
    }
    rollupRev++;
    xSemaphoreGive(stateMutex);
  }
  lastRollupNvsSaveMs = millis();
}

void saveDailyRollup() {
  DailyRollup snap;
  bool valid = false;
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    if (todayRollup.magic == DAILY_ROLLUP_MAGIC && isValidDateKey(todayRollup.dateKey)) {
      snap = todayRollup;
      valid = true;
    }
    xSemaphoreGive(stateMutex);
  }
  if (!valid) return;
  if (xSemaphoreTake(nvsMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
    if (prefs.begin("sh_hist", false)) {
      prefs.putBytes("rollup", &snap, sizeof(DailyRollup));
      prefs.end();
    }
    xSemaphoreGive(nvsMutex);
  }
  lastRollupNvsSaveMs = millis();
}

void recordDailySampleLocked(unsigned long nowSec, float ph, float ec, float t, float h, int aqi, bool phEcValid, bool climValid) {
  if (nowSec < 1700000000UL) return;
  char dateBuf[12];
  formatManilaDateKeys(nowSec, NULL, 0, dateBuf, sizeof(dateBuf));
  ensureRollupDateLocked(dateBuf);
  if (todayRollup.n >= 60000) return;

  todayRollup.n++;
  bool okPh = false, okEc = false;
  if (phEcValid && isfinite(ph) && ph > 0.5f && ph < 13.5f && todayRollup.phN < 60000) {
    todayRollup.phN++;
    todayRollup.phSum += ph;
    if (ph < todayRollup.phMin) todayRollup.phMin = ph;
    if (ph > todayRollup.phMax) todayRollup.phMax = ph;
    okPh = true;
  }
  if (phEcValid && isfinite(ec) && ec > 0.02f && ec < 20.0f && todayRollup.ecN < 60000) {
    todayRollup.ecN++;
    todayRollup.ecSum += ec;
    if (ec < todayRollup.ecMin) todayRollup.ecMin = ec;
    if (ec > todayRollup.ecMax) todayRollup.ecMax = ec;
    okEc = true;
  }
  if (okPh && okEc && ph >= targetPHMin && ph <= targetPHMax && ec >= targetECMin && ec <= targetECMax && todayRollup.okN < 60000) {
    todayRollup.okN++;
  }
  if (climValid && isfinite(t) && t > -20.0f && t < 75.0f && isfinite(h) && h >= 0.0f && h <= 100.0f && todayRollup.cN < 60000) {
    todayRollup.cN++;
    todayRollup.tSum += t;
    if (t < todayRollup.tMin) todayRollup.tMin = t;
    if (t > todayRollup.tMax) todayRollup.tMax = t;
    todayRollup.hSum += h;
    if (h < todayRollup.hMin) todayRollup.hMin = h;
    if (h > todayRollup.hMax) todayRollup.hMax = h;
    todayRollup.aqiSum += (uint32_t)constrain(aqi, 0, 100);
  }
  todayRollup.upd = (uint32_t)nowSec;
  cloudDailyDirty = true;
  rollupRev++;
  // Persist first sample of the day and every 30 min thereafter (works online & offline)
  if (todayRollup.n == 1 || (millis() - lastRollupNvsSaveMs >= 1800000UL)) {
    pendingSaveRollup = true;
  }
}

// Offline-first sampler: updates todayRollup once per test/interval (zero double-counting when WiFi reconnects)
void tickDailyRollupSampler() {
  if (!isLicensed || otaInProgress || voiceUploading) return;
  if (SIMULATE_SENSORS) {
    pendingCloudTestLog = false;
    return;
  }
  time_t nowSec = 0; time(&nowSec);
  if (nowSec < 1700000000) return;

  unsigned long nowMs = millis();
  bool isTestSnap = pendingCloudTestLog;
  bool periodicDue = (cloudLogIntervalMin > 0) && (!hasTakenLocalRollup || (nowMs - lastLocalRollupMs >= (unsigned long)cloudLogIntervalMin * 60000UL));
  if (!isTestSnap && !periodicDue) return;

  float sPh = currentPH, sEc = currentEC, sT = currentTemp, sH = currentHum;
  int sAqi = currentAQI;
  bool phEcValid = hasValidValveReading && ((isfinite(sPh) && sPh > 0.5f && sPh < 13.5f) || (isfinite(sEc) && sEc > 0.02f && sEc < 20.0f));
  bool climValid = climateConnected && isfinite(sT) && sT > -20.0f && sT < 75.0f && isfinite(sH) && sH >= 0.0f && sH <= 100.0f;

  if (!phEcValid && !climValid) {
    if (isTestSnap) pendingCloudTestLog = false; // Avoid stuck flag when all probes are unplugged
    return;
  }

  char dateBuf[12];
  formatManilaDateKeys((unsigned long)nowSec, NULL, 0, dateBuf, sizeof(dateBuf));
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    recordDailySampleLocked((unsigned long)nowSec, sPh, sEc, sT, sH, sAqi, phEcValid, climValid);
    // Queue latest point snapshot for Firebase /history/logs (never overwrite an unsent test point with periodic)
    if (!pendingCloudPt.valid || isTestSnap || pendingCloudPt.src != 'T') {
      pendingCloudPt.valid = true;
      pendingCloudPt.ts = (uint32_t)nowSec;
      strncpy(pendingCloudPt.dateKey, dateBuf, sizeof(pendingCloudPt.dateKey) - 1);
      pendingCloudPt.dateKey[sizeof(pendingCloudPt.dateKey) - 1] = '\0';
      pendingCloudPt.src = isTestSnap ? 'T' : 'P';
      pendingCloudPt.ph = sPh;
      pendingCloudPt.ec = sEc;
      pendingCloudPt.t  = sT;
      pendingCloudPt.h  = sH;
      pendingCloudPt.aqi = (int16_t)constrain(sAqi, 0, 100);
      pendingCloudPt.phEcValid = phEcValid;
      pendingCloudPt.climValid = climValid;
    }
    xSemaphoreGive(stateMutex);
    if (isTestSnap) pendingCloudTestLog = false;
    hasTakenLocalRollup = true;
    lastLocalRollupMs = nowMs;
  }
}

void queueCloudEvent(const char* cat, const char* sev, const String &msg, bool incDEc, bool incDPhU, bool incDPhD, bool incTest, bool incLowW) {
  time_t nowSec = 0; time(&nowSec);
  uint32_t ts = (nowSec >= 1700000000) ? (uint32_t)nowSec : 0UL;
  bool isSim = SIMULATE_SENSORS;

  String clean = sanitizeJson(msg);
  if (clean.length() > 92) clean = clean.substring(0, 92);

  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    CloudEventItem it;
    memset(&it, 0, sizeof(it));
    it.ts = ts;
    it.seqId = cloudEvtNextSeqId++;
    if (cloudEvtNextSeqId == 0) cloudEvtNextSeqId = 1;
    strncpy(it.cat, cat ? cat : "INFO", sizeof(it.cat) - 1);
    strncpy(it.sev, sev ? sev : "info", sizeof(it.sev) - 1);
    strncpy(it.msg, clean.c_str(), sizeof(it.msg) - 1);
    it.ph = currentPH;
    it.ec = currentEC;
    it.t  = currentTemp;
    it.h  = currentHum;

    // Keep last 12 events for offline /api/today inspection
    recentEvts[recentEvtHead] = it;
    recentEvtHead = (recentEvtHead + 1) % 12;
    if (recentEvtCount < 12) recentEvtCount++;

    // Only push real-hardware events (non-SIM) with valid RTC/NTP timestamps to Firebase history
    if (!isSim && ts >= 1700000000UL) {
      if (cloudEvtCount < CLOUD_EVT_QUEUE_SIZE) {
        cloudEvtQueue[cloudEvtTail] = it;
        cloudEvtTail = (cloudEvtTail + 1) % CLOUD_EVT_QUEUE_SIZE;
        cloudEvtCount++;
      } else {
        cloudEvtQueue[cloudEvtHead] = it;
        cloudEvtHead = (cloudEvtHead + 1) % CLOUD_EVT_QUEUE_SIZE;
        cloudEvtTail = (cloudEvtTail + 1) % CLOUD_EVT_QUEUE_SIZE;
      }

      if (incDEc || incDPhU || incDPhD || incTest || incLowW) {
        char dateBuf[12];
        formatManilaDateKeys(ts, NULL, 0, dateBuf, sizeof(dateBuf));
        ensureRollupDateLocked(dateBuf);
        if (incDEc && todayRollup.dEc < 60000) todayRollup.dEc++;
        if (incDPhU && todayRollup.dPhU < 60000) todayRollup.dPhU++;
        if (incDPhD && todayRollup.dPhD < 60000) todayRollup.dPhD++;
        if (incTest && todayRollup.tests < 60000) todayRollup.tests++;
        if (incLowW && todayRollup.lowW < 60000) todayRollup.lowW++;
        todayRollup.upd = ts;
        cloudDailyDirty = true;
        pendingSaveRollup = true;
        rollupRev++;
      }
    }
    xSemaphoreGive(stateMutex);
  }
}

String buildDailyRollupJson(const DailyRollup &r) {
  float phAvg = (r.phN > 0) ? (r.phSum / r.phN) : 0.0f;
  float ecAvg = (r.ecN > 0) ? (r.ecSum / r.ecN) : 0.0f;
  float tAvg  = (r.cN > 0)  ? (r.tSum  / r.cN)  : 0.0f;
  float hAvg  = (r.cN > 0)  ? (r.hSum  / r.cN)  : 0.0f;
  int aqiAvg  = (r.cN > 0)  ? (int)(r.aqiSum / r.cN) : 0;
  float phMinO = (r.phN > 0 && r.phMin < 90.0f) ? r.phMin : 0.0f;
  float ecMinO = (r.ecN > 0 && r.ecMin < 90.0f) ? r.ecMin : 0.0f;
  float tMinO  = (r.cN > 0  && r.tMin  < 90.0f) ? r.tMin  : 0.0f;
  float tMaxO  = (r.cN > 0  && r.tMax  > -90.0f) ? r.tMax : 0.0f;
  float hMinO  = (r.cN > 0  && r.hMin  < 90.0f) ? r.hMin  : 0.0f;

  String j; j.reserve(460);
  j  = "{\"d\":\"" + String(r.dateKey) + "\",\"n\":" + String(r.n) + ",\"phN\":" + String(r.phN) + ",\"ecN\":" + String(r.ecN) + ",\"cN\":" + String(r.cN) + ",\"okN\":" + String(r.okN) + ",";
  j += "\"phSum\":" + fmtJsonFloat(r.phSum, 2) + ",\"phAvg\":" + fmtJsonFloat(phAvg, 2) + ",\"phMin\":" + fmtJsonFloat(phMinO, 2) + ",\"phMax\":" + fmtJsonFloat(r.phMax, 2) + ",";
  j += "\"ecSum\":" + fmtJsonFloat(r.ecSum, 2) + ",\"ecAvg\":" + fmtJsonFloat(ecAvg, 2) + ",\"ecMin\":" + fmtJsonFloat(ecMinO, 2) + ",\"ecMax\":" + fmtJsonFloat(r.ecMax, 2) + ",";
  j += "\"tSum\":" + fmtJsonFloat(r.tSum, 1) + ",\"tAvg\":" + fmtJsonFloat(tAvg, 1) + ",\"tMin\":" + fmtJsonFloat(tMinO, 1) + ",\"tMax\":" + fmtJsonFloat(tMaxO, 1) + ",";
  j += "\"hSum\":" + fmtJsonFloat(r.hSum, 1) + ",\"hAvg\":" + fmtJsonFloat(hAvg, 1) + ",\"hMin\":" + fmtJsonFloat(hMinO, 1) + ",\"hMax\":" + fmtJsonFloat(r.hMax, 1) + ",";
  j += "\"aqiSum\":" + String(r.aqiSum) + ",\"aqiAvg\":" + String(aqiAvg) + ",";
  j += "\"dEc\":" + String(r.dEc) + ",\"dPhU\":" + String(r.dPhU) + ",\"dPhD\":" + String(r.dPhD) + ",\"tests\":" + String(r.tests) + ",\"lowW\":" + String(r.lowW) + ",";
  j += "\"phMinT\":" + fmtJsonFloat(targetPHMin, 2, 5.5f) + ",\"phMaxT\":" + fmtJsonFloat(targetPHMax, 2, 6.5f) + ",\"ecMinT\":" + fmtJsonFloat(targetECMin, 2, 1.2f) + ",\"ecMaxT\":" + fmtJsonFloat(targetECMax, 2, 1.5f) + ",";
  j += "\"upd\":" + String(r.upd) + "}";
  return j;
}

String buildTodayStatusFields() {
  DailyRollup s;
  resetDailyRollupStruct(s, "");
  int pend = 0;
  bool fbCfg = false;
  String hErr = "";
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(40)) == pdTRUE) {
    s = todayRollup;
    pend = cloudEvtCount + (pendingCloudPt.valid ? 1 : 0);
    fbCfg = (FIREBASE_URL.length() > 12 && (FIREBASE_URL.startsWith("http://") || FIREBASE_URL.startsWith("https://")));
    hErr = lastHistErr;
    xSemaphoreGive(stateMutex);
  }
  String o; o.reserve(280);
  o  = "\"logMin\":" + String(cloudLogIntervalMin) + ",\"histSyncTs\":" + String(lastCloudHistSyncTs) + ",\"histPend\":" + String(pend) + ",\"fbCfg\":" + String(fbCfg ? "true" : "false") + ",\"histErr\":\"" + escapeJson(hErr) + "\",";
  o += "\"tdN\":" + String(s.n) + ",\"tdPh\":" + fmtJsonFloat(s.phN > 0 ? s.phSum / s.phN : 0.0f, 2) + ",\"tdEc\":" + fmtJsonFloat(s.ecN > 0 ? s.ecSum / s.ecN : 0.0f, 2) + ",\"tdT\":" + fmtJsonFloat(s.cN > 0 ? s.tSum / s.cN : 0.0f, 1) + ",\"tdH\":" + fmtJsonFloat(s.cN > 0 ? s.hSum / s.cN : 0.0f, 1) + ",\"tdTests\":" + String(s.tests) + ",\"tdDEc\":" + String(s.dEc) + ",\"tdDPh\":" + String(s.dPhU + s.dPhD) + ",\"tdLowW\":" + String(s.lowW) + ",";
  return o;
}

void flushCloudHistory(const String &baseDevPath, const String &authQ) {
  if (!isLicensed || otaInProgress || voiceUploading || !hasValidWifiSta()) return;
  if (SIMULATE_SENSORS) {
    pendingCloudTestLog = false;
    return;
  }
  time_t nowSec = 0; time(&nowSec);
  if (nowSec < 1700000000) return;

  char monthBuf[10], dateBuf[12];
  formatManilaDateKeys((unsigned long)nowSec, monthBuf, sizeof(monthBuf), dateBuf, sizeof(dateBuf));
  String monthKey = String(monthBuf);
  String dateKey  = String(dateBuf);

  // 0. Detect deviceId rename or FIREBASE_URL change to prevent cross-device rollup pollution
  if (lastHistBasePath.length() > 0 && lastHistBasePath != baseDevPath) {
    lastSyncedMonthKey = "";
    cloudHydratedDateKey = "";
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(60)) == pdTRUE) {
      resetDailyRollupStruct(todayRollup, dateBuf);
      hasPrevUnsentRollup = false;
      pendingCloudPt.valid = false;
      rollupLoadedFromNvs = false;
      cloudDailyDirty = false;
      pendingSaveRollup = true;
      rollupRev++;
      invalidateHistProxyCacheLocked();
      xSemaphoreGive(stateMutex);
    }
  }
  lastHistBasePath = baseDevPath;

  HTTPClient hHttp;
  hHttp.setReuse(false);
  hHttp.setConnectTimeout(2200);
  hHttp.setTimeout(2800);

  auto putJson = [&](const String &relPath, const String &body) -> bool {
    if (otaInProgress || voiceUploading || !hasValidWifiSta()) return false;
    String url = baseDevPath + relPath + authQ;
    if (!hHttp.begin(url)) return false;
    hHttp.addHeader("Content-Type", "application/json");
    int code = hHttp.PUT(body);
    hHttp.end();
    if (code == 401) { fbIdToken = ""; fbTokenTime = 0; setLastHistErrSafe("HTTP 401"); return false; }
    if (code != 200) { setLastHistErrSafe("HTTP " + String(code)); return false; }
    setLastHistErrSafe("");
    return true;
  };

  // 1. Flush yesterday's unsent rollup first if offline across Manila midnight
  bool doPrev = false;
  DailyRollup prevSnap;
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(40)) == pdTRUE) {
    if (hasPrevUnsentRollup && isValidDateKey(prevUnsentRollup.dateKey)) {
      prevSnap = prevUnsentRollup;
      doPrev = true;
    }
    xSemaphoreGive(stateMutex);
  }
  if (doPrev) {
    String prevMonth = String(prevSnap.dateKey).substring(0, 7);
    if (putJson("/history/daily/" + prevMonth + "/" + String(prevSnap.dateKey) + ".json", buildDailyRollupJson(prevSnap))) {
      putJson("/history/months/" + prevMonth + ".json", "true");
      if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(40)) == pdTRUE) { hasPrevUnsentRollup = false; xSemaphoreGive(stateMutex); }
    } else {
      return;
    }
  }

  // 2. Once per boot/day: if NOT restored from today's NVS (or empty), merge cloud rollup + any pre-sync local delta
  if (cloudHydratedDateKey != dateKey) {
    bool shouldHydrate = false;
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(40)) == pdTRUE) {
      ensureRollupDateLocked(dateBuf);
      shouldHydrate = (!rollupLoadedFromNvs || !rollupHasActivity(todayRollup));
      xSemaphoreGive(stateMutex);
    }
    if (shouldHydrate) {
      String body;
      String gUrl = baseDevPath + "/history/daily/" + monthKey + "/" + dateKey + ".json" + authQ;
      int gc = httpGetBounded(hHttp, gUrl, body, 4096UL);
      if (gc == HTTP_CODE_OK) {
        body.trim();
        if (body != "null" && body.length() > 16) {
          uint16_t rn     = (uint16_t)constrain((long)extractJsonFloat(body, "\"n\":", 0), 0L, 60000L);
          uint16_t rPhN   = (uint16_t)constrain((long)extractJsonFloat(body, "\"phN\":", 0), 0L, 60000L);
          uint16_t rEcN   = (uint16_t)constrain((long)extractJsonFloat(body, "\"ecN\":", 0), 0L, 60000L);
          uint16_t rCN    = (uint16_t)constrain((long)extractJsonFloat(body, "\"cN\":", 0), 0L, 60000L);
          uint16_t rOkN   = (uint16_t)constrain((long)extractJsonFloat(body, "\"okN\":", 0), 0L, 60000L);
          uint16_t rDEc   = (uint16_t)constrain((long)extractJsonFloat(body, "\"dEc\":", 0), 0L, 60000L);
          uint16_t rDPhU  = (uint16_t)constrain((long)extractJsonFloat(body, "\"dPhU\":", 0), 0L, 60000L);
          uint16_t rDPhD  = (uint16_t)constrain((long)extractJsonFloat(body, "\"dPhD\":", 0), 0L, 60000L);
          uint16_t rTests = (uint16_t)constrain((long)extractJsonFloat(body, "\"tests\":", 0), 0L, 60000L);
          uint16_t rLowW  = (uint16_t)constrain((long)extractJsonFloat(body, "\"lowW\":", 0), 0L, 60000L);
          if ((rn > 0 || rTests > 0 || rDEc > 0 || rDPhU > 0 || rDPhD > 0 || rLowW > 0) &&
              xSemaphoreTake(stateMutex, pdMS_TO_TICKS(60)) == pdTRUE) {
            ensureRollupDateLocked(dateBuf);
            bool locHadData = rollupHasActivity(todayRollup);
            todayRollup.n     = addCapU16(todayRollup.n, rn);
            if (rPhN > 0) {
              float rPhSum = max(0.0f, extractJsonFloat(body, "\"phSum\":", 0));
              float rPhMin = extractJsonFloat(body, "\"phMin\":", 99.0f);
              float rPhMax = extractJsonFloat(body, "\"phMax\":", 0.0f);
              todayRollup.phN   = addCapU16(todayRollup.phN, rPhN);
              todayRollup.phSum += rPhSum;
              if (rPhMin > 0.1f && rPhMin < todayRollup.phMin) todayRollup.phMin = rPhMin;
              if (rPhMax > 0.1f && rPhMax < 15.0f && rPhMax > todayRollup.phMax) todayRollup.phMax = rPhMax;
            }
            if (rEcN > 0) {
              float rEcSum = max(0.0f, extractJsonFloat(body, "\"ecSum\":", 0));
              float rEcMin = extractJsonFloat(body, "\"ecMin\":", 99.0f);
              float rEcMax = extractJsonFloat(body, "\"ecMax\":", 0.0f);
              todayRollup.ecN   = addCapU16(todayRollup.ecN, rEcN);
              todayRollup.ecSum += rEcSum;
              if (rEcMin > 0.01f && rEcMin < todayRollup.ecMin) todayRollup.ecMin = rEcMin;
              if (rEcMax > 0.01f && rEcMax < 25.0f && rEcMax > todayRollup.ecMax) todayRollup.ecMax = rEcMax;
            }
            if (rCN > 0) {
              float rTSum = extractJsonFloat(body, "\"tSum\":", 0);
              float rTMin = extractJsonFloat(body, "\"tMin\":", 99.0f);
              float rTMax = extractJsonFloat(body, "\"tMax\":", -99.0f);
              float rHSum = max(0.0f, extractJsonFloat(body, "\"hSum\":", 0));
              float rHMin = extractJsonFloat(body, "\"hMin\":", 99.0f);
              float rHMax = extractJsonFloat(body, "\"hMax\":", 0.0f);
              todayRollup.cN   = addCapU16(todayRollup.cN, rCN);
              todayRollup.tSum += rTSum;
              if (rTMin > -30.0f && rTMin < 85.0f && rTMin < todayRollup.tMin) todayRollup.tMin = rTMin;
              if (rTMax > -30.0f && rTMax < 85.0f && rTMax > todayRollup.tMax) todayRollup.tMax = rTMax;
              todayRollup.hSum += rHSum;
              if (rHMin >= 0.0f && rHMin <= 100.0f && rHMin < todayRollup.hMin) todayRollup.hMin = rHMin;
              if (rHMax >= 0.0f && rHMax <= 100.0f && rHMax > todayRollup.hMax) todayRollup.hMax = rHMax;
              todayRollup.aqiSum += (uint32_t)max(0.0f, extractJsonFloat(body, "\"aqiSum\":", 0));
            }
            todayRollup.okN   = addCapU16(todayRollup.okN, rOkN);
            todayRollup.dEc   = addCapU16(todayRollup.dEc, rDEc);
            todayRollup.dPhU  = addCapU16(todayRollup.dPhU, rDPhU);
            todayRollup.dPhD  = addCapU16(todayRollup.dPhD, rDPhD);
            todayRollup.tests = addCapU16(todayRollup.tests, rTests);
            todayRollup.lowW  = addCapU16(todayRollup.lowW, rLowW);
            todayRollup.upd   = (uint32_t)nowSec;
            rollupLoadedFromNvs = true;
            if (locHadData) cloudDailyDirty = true;
            pendingSaveRollup = true;
            rollupRev++;
            xSemaphoreGive(stateMutex);
          }
        }
        cloudHydratedDateKey = dateKey;
        setLastHistErrSafe("");
      } else if (gc == 401) {
        fbIdToken = "";
        fbTokenTime = 0;
        setLastHistErrSafe("HTTP 401");
        return;
      } else {
        setLastHistErrSafe("HTTP " + String(gc));
      }
      if (cloudHydratedDateKey != dateKey) return; // Retry next cycle if GET failed so we never clobber cloud today
    } else {
      cloudHydratedDateKey = dateKey;
    }
  }

  // 3. Ensure month index entry exists once per month/boot
  if (lastSyncedMonthKey != monthKey) {
    if (putJson("/history/months/" + monthKey + ".json", "true")) {
      lastSyncedMonthKey = monthKey;
    } else {
      return;
    }
  }

  // 4. Push pending periodic/post-test point snapshot (already recorded once in todayRollup by tickDailyRollupSampler)
  PendingCloudPoint ptSnap;
  ptSnap.valid = false;
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(40)) == pdTRUE) {
    if (pendingCloudPt.valid && isValidDateKey(pendingCloudPt.dateKey) && pendingCloudPt.ts >= 1700000000UL) {
      ptSnap = pendingCloudPt;
    }
    xSemaphoreGive(stateMutex);
  }
  if (ptSnap.valid) {
    String pt; pt.reserve(140);
    pt  = "{\"ts\":" + String(ptSnap.ts) + ",\"src\":\"" + String(ptSnap.src) + "\",";
    pt += "\"ph\":" + (ptSnap.phEcValid && isfinite(ptSnap.ph) && ptSnap.ph > 0.5f && ptSnap.ph < 13.5f ? fmtJsonFloat(ptSnap.ph, 2) : String("null")) + ",";
    pt += "\"ec\":" + (ptSnap.phEcValid && isfinite(ptSnap.ec) && ptSnap.ec > 0.02f && ptSnap.ec < 20.0f ? fmtJsonFloat(ptSnap.ec, 2) : String("null")) + ",";
    pt += "\"t\":"  + (ptSnap.climValid ? fmtJsonFloat(ptSnap.t, 1) : String("null")) + ",";
    pt += "\"h\":"  + (ptSnap.climValid ? fmtJsonFloat(ptSnap.h, 1) : String("null")) + ",";
    pt += "\"aqi\":" + String(constrain((int)ptSnap.aqi, 0, 100)) + "}";

    if (putJson("/history/logs/" + String(ptSnap.dateKey) + "/" + String(ptSnap.ts) + ".json", pt)) {
      if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(40)) == pdTRUE) {
        if (pendingCloudPt.valid && pendingCloudPt.ts == ptSnap.ts && pendingCloudPt.src == ptSnap.src) {
          pendingCloudPt.valid = false;
        }
        xSemaphoreGive(stateMutex);
      }
      lastCloudHistSyncTs = (unsigned long)nowSec;
    } else {
      return;
    }
  }

  // 5. Flush up to 2 queued activity events ("ganap") per 5s cycle so cmd.json stays fast
  for (int sent = 0; sent < 2; sent++) {
    CloudEventItem ev;
    bool hasEv = false;
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(40)) == pdTRUE) {
      if (cloudEvtCount > 0) {
        ev = cloudEvtQueue[cloudEvtHead];
        hasEv = true;
      }
      xSemaphoreGive(stateMutex);
    }
    if (!hasEv) break;

    char evDate[12];
    formatManilaDateKeys(ev.ts, NULL, 0, evDate, sizeof(evDate));
    cloudEvtSeq = (cloudEvtSeq + 1) % 1000;
    String key = String(ev.ts) + "_" + String(cloudEvtSeq);
    String ej; ej.reserve(220);
    ej  = "{\"ts\":" + String(ev.ts) + ",\"cat\":\"" + String(ev.cat) + "\",\"sev\":\"" + String(ev.sev) + "\",";
    ej += "\"msg\":\"" + escapeJson(String(ev.msg)) + "\",";
    ej += "\"ph\":" + (isfinite(ev.ph) && ev.ph > 0.5f && ev.ph < 13.5f ? fmtJsonFloat(ev.ph, 2) : String("null")) + ",";
    ej += "\"ec\":" + (isfinite(ev.ec) && ev.ec > 0.02f && ev.ec < 20.0f ? fmtJsonFloat(ev.ec, 2) : String("null")) + ",";
    ej += "\"t\":"  + (isfinite(ev.t) && ev.t > -20.0f && ev.t < 75.0f ? fmtJsonFloat(ev.t, 1) : String("null")) + ",";
    ej += "\"h\":"  + (isfinite(ev.h) && ev.h >= 0.0f && ev.h <= 100.0f ? fmtJsonFloat(ev.h, 1) : String("null")) + "}";

    if (putJson("/history/events/" + String(evDate) + "/" + key + ".json", ej)) {
      if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(40)) == pdTRUE) {
        if (cloudEvtCount > 0 && cloudEvtQueue[cloudEvtHead].seqId == ev.seqId) {
          cloudEvtHead = (cloudEvtHead + 1) % CLOUD_EVT_QUEUE_SIZE;
          cloudEvtCount--;
        }
        xSemaphoreGive(stateMutex);
      }
      lastCloudHistSyncTs = (unsigned long)nowSec;
    } else {
      break;
    }
  }

  // 6. Push updated daily rollup summary if dirty (race-free via monotonic rollupRev)
  bool pushDaily = false;
  DailyRollup curSnap;
  uint32_t curRev = 0;
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(40)) == pdTRUE) {
    if (cloudDailyDirty && isValidDateKey(todayRollup.dateKey)) {
      curSnap = todayRollup;
      curRev = rollupRev;
      pushDaily = true;
    }
    xSemaphoreGive(stateMutex);
  }
  if (pushDaily) {
    String curMonth = String(curSnap.dateKey).substring(0, 7);
    if (putJson("/history/daily/" + curMonth + "/" + String(curSnap.dateKey) + ".json", buildDailyRollupJson(curSnap))) {
      if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(40)) == pdTRUE) {
        if (rollupRev == curRev && strcmp(todayRollup.dateKey, curSnap.dateKey) == 0) {
          cloudDailyDirty = false;
        }
        xSemaphoreGive(stateMutex);
      }
      lastCloudHistSyncTs = (unsigned long)nowSec;
    }
  }

  // 7. Persist today's rollup in NVS (~112 bytes, survives brownout/restart)
  if (pendingSaveRollup) {
    pendingSaveRollup = false;
    saveDailyRollup();
  }
}

// Non-blocking Firebase GET proxy executed on Core 0 when Local UI calls GET /api/history
void serviceHistoryProxyRequest() {
  if (!histReqPending || otaInProgress || voiceUploading || !isLicensed || !hasValidWifiSta()) return;
  String reqKey = "", relPath = "", fbCopy = "", devCopy = "";
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    if (!histReqPending) { xSemaphoreGive(stateMutex); return; }
    reqKey = histReqKey;
    relPath = histReqRelPath;
    fbCopy = FIREBASE_URL;
    devCopy = deviceId;
    // Free previous buffer before fetching a different key so internal heap never peaks at 2x48KB
    invalidateHistProxyCacheLocked();
    xSemaphoreGive(stateMutex);
  } else {
    return;
  }

  fbCopy.trim();
  while (fbCopy.endsWith("/")) fbCopy.remove(fbCopy.length() - 1);
  String body = "", errStr = "";
  int httpCode = 0;

  if (fbCopy.length() <= 12 || devCopy.length() < 3 || (!fbCopy.startsWith("http://") && !fbCopy.startsWith("https://"))) {
    errStr = "NO_FIREBASE";
  } else if (!ensureFirebaseAuth()) {
    errStr = "AUTH_FAILED";
    httpCode = 401;
  } else {
    String baseDevPath = fbCopy + "/SmartHydro/devices/" + devCopy;
    String authQ = (fbIdToken.length() > 50) ? ("?auth=" + fbIdToken) : "";
    HTTPClient pHttp;
    pHttp.setReuse(false);
    pHttp.setConnectTimeout(2500);
    pHttp.setTimeout(3800);

    httpCode = httpGetBounded(pHttp, baseDevPath + relPath + authQ, body, HIST_PROXY_MAX_BYTES);
    if (httpCode == 401) {
      fbIdToken = "";
      fbTokenTime = 0;
      if (ensureFirebaseAuth()) {
        authQ = (fbIdToken.length() > 50) ? ("?auth=" + fbIdToken) : "";
        httpCode = httpGetBounded(pHttp, baseDevPath + relPath + authQ, body, HIST_PROXY_MAX_BYTES);
      }
    }

    if (httpCode == HTTP_CODE_OK) {
      body.trim();
      if (body.length() == 0) body = "null";
      char fc = body[0];
      if (fc != '{' && fc != '[' && body != "null") {
        body = "";
        errStr = "BAD_JSON";
      }
    } else if (httpCode == -413) {
      errStr = "TOO_LARGE";
    } else if (httpCode == -507) {
      errStr = "LOW_HEAP";
    } else if (httpCode == -503) {
      errStr = "BUSY";
    } else {
      errStr = "HTTP " + String(httpCode);
    }
  }

  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(80)) == pdTRUE) {
    histCacheKey = reqKey;
    histCacheJson = body;
    histCacheErr = errStr;
    histCacheHttp = httpCode;
    histCacheMs = millis();
    histCacheValid = true;
    lastHistErr = errStr;
    if (histReqKey == reqKey) histReqPending = false;
    xSemaphoreGive(stateMutex);
  }
}
void syncWithCloud() {
  if (!isLicensed || otaInProgress || voiceUploading || !hasValidWifiSta()) return;
  String fbCopy = "", devCopy = "";
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    fbCopy = FIREBASE_URL;
    devCopy = deviceId;
    xSemaphoreGive(stateMutex);
  }
  fbCopy.trim();
  while (fbCopy.endsWith("/")) fbCopy.remove(fbCopy.length() - 1);
  if (fbCopy.length() <= 12 || devCopy.length() < 3) return;
  if (!fbCopy.startsWith("http://") && !fbCopy.startsWith("https://")) return;
  if (!ensureFirebaseAuth()) return;

  String authQ = (fbIdToken.length() > 50) ? ("?auth=" + fbIdToken) : "";
  String baseDevPath = fbCopy + "/SmartHydro/devices/" + devCopy;

  HTTPClient https;
  https.setReuse(false);
  https.setConnectTimeout(2500);
  https.setTimeout(3000);

  bool shouldClearCmd = false;
  bool got401 = false;
  bool logCloudCfgEvt = false;
  bool logCloudCalEvt = false;
  String cmdUrl = baseDevPath + "/cmd.json" + authQ;
  if (https.begin(cmdUrl)) {
    int getCode = https.GET();
    if (getCode == 401) {
      fbIdToken = "";
      fbTokenTime = 0;
      got401 = true;
    }
    String cmd;
    if (getCode == 200 && httpReadBodyBounded(https, cmd, 16384UL) == HTTP_CODE_OK) {
      if (cmd != "null" && cmd.length() > 4) {
        if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(150)) == pdTRUE) {
          shouldClearCmd = true;
          int bVal;
          bVal = extractJsonBool(cmd, "\"enAutoPH\":");
          if (bVal != -1) { enableAutoPH = (bVal == 1); pendingSaveSettings = true; }
          bVal = extractJsonBool(cmd, "\"enAutoEC\":");
          if (bVal != -1) { enableAutoEC = (bVal == 1); pendingSaveSettings = true; }
          bVal = extractJsonBool(cmd, "\"enVoice\":");
          if (bVal != -1) { enableVoiceAlert = (bVal == 1); pendingSaveSettings = true; }
          bVal = extractJsonBool(cmd, "\"enFloatSw\":");
          if (bVal != -1) { enableFloatSwitch = (bVal == 1); pendingSaveSettings = true; }

          bVal = extractJsonBool(cmd, "\"simMode\":");
          if (bVal == 1) {
            SIMULATE_SENSORS = true; pendingCloudTestLog = false; pendingCloudPt.valid = false;
            pendingSaveSettings = true; forceSensorRefresh = true;
            latestAlertMsg = "Test Simulation Mode ENABLED.";
          } else if (bVal == 0) {
            SIMULATE_SENSORS = false; pendingCloudTestLog = false; pendingCloudPt.valid = false;
            ads1Connected = false; ads2Connected = false; climateConnected = false;
            ads1MissCount = 0; ads2MissCount = 0; hasValidValveReading = false;
            currentPH = 0.0f; currentEC = 0.0f; currentTemp = 0.0f; currentHum = 0.0f;
            pendingSaveSettings = true; forceSensorRefresh = true;
            latestAlertMsg = "Real Hardware Sensor Mode ENABLED.";
          }

          String tp = extractJsonString(cmd, "\"togglePump\":");
          if (tp.length() > 0) { cloudPumpCmd = tp; pendingCloudPump = true; }

          if (extractJsonBool(cmd, "\"saveSettings\":") == 1) {
            targetECMin = safeFloat(extractJsonFloat(cmd, "\"ecMin\":", targetECMin), targetECMin, 0.1f, 10.0f);
            targetECMax = safeFloat(extractJsonFloat(cmd, "\"ecMax\":", targetECMax), targetECMax, targetECMin + 0.1f, 15.0f);
            targetPHMin = safeFloat(extractJsonFloat(cmd, "\"phMin\":", targetPHMin), targetPHMin, 1.0f, 13.0f);
            targetPHMax = safeFloat(extractJsonFloat(cmd, "\"phMax\":", targetPHMax), targetPHMax, targetPHMin + 0.1f, 14.0f);
            sensorReadSec = constrain((int)extractJsonFloat(cmd, "\"sensSec\":", sensorReadSec), 1, 300);
            doseBurstSec = constrain((int)extractJsonFloat(cmd, "\"dose\":", doseBurstSec), 1, 120);
            phUpBurstSec = constrain((int)extractJsonFloat(cmd, "\"phUpDose\":", phUpBurstSec), 0, 120);
            phDownBurstSec = constrain((int)extractJsonFloat(cmd, "\"phDnDose\":", phDownBurstSec), 0, 120);
            mixBurstSec = constrain((int)extractJsonFloat(cmd, "\"mix\":", mixBurstSec), 5, 3600);
            testDelayMin = constrain((int)extractJsonFloat(cmd, "\"wait\":", testDelayMin), 1, 240);
            mistBurstSec = constrain((int)extractJsonFloat(cmd, "\"mistSec\":", mistBurstSec), 2, 600);
            mistCooldownSec = constrain((int)extractJsonFloat(cmd, "\"mistCool\":", mistCooldownSec), 5, 3600);
            fanRunSec = constrain((int)extractJsonFloat(cmd, "\"fanSec\":", fanRunSec), 5, 3600);
            tgIntervalMin = constrain((int)extractJsonFloat(cmd, "\"tgIntMin\":", tgIntervalMin), 1, 1440);

            // Editable Fan Temp (ON/OFF) & Dry Humidity Mist (ON/OFF) Thresholds
            tempFanOn  = safeFloat(extractJsonFloat(cmd, "\"tFanOn\":", extractJsonFloat(cmd, "\"tmist\":", tempFanOn)), 29.0f, 15.0f, 50.0f);
            tempFanOff = safeFloat(extractJsonFloat(cmd, "\"tFanOff\":", tempFanOff), 27.0f, 10.0f, tempFanOn - 0.5f);
            humMistOn  = safeFloat(extractJsonFloat(cmd, "\"hMistOn\":", humMistOn), 35.0f, 10.0f, 85.0f);
            humMistOff = safeFloat(extractJsonFloat(cmd, "\"hMistOff\":", humMistOff), 55.0f, humMistOn + 2.0f, 95.0f);

            valveIntervalMin = constrain((int)extractJsonFloat(cmd, "\"valveIntMin\":", valveIntervalMin), 1, 1440);
            valveDelaySec = constrain((int)extractJsonFloat(cmd, "\"valveDelSec\":", valveDelaySec), 1, 300);
            valveTestSec = constrain((int)extractJsonFloat(cmd, "\"valveTstSec\":", valveTestSec), 5, 600);
            maxDoseCycles = constrain((int)extractJsonFloat(cmd, "\"maxCycles\":", maxDoseCycles), 1, 20);
            manualValveMaxMin = constrain((int)extractJsonFloat(cmd, "\"valveMaxMin\":", manualValveMaxMin), 1, 30);
            int rawLogMin = (int)extractJsonFloat(cmd, "\"logMin\":", cloudLogIntervalMin);
            cloudLogIntervalMin = (rawLogMin <= 0) ? 0 : constrain(rawLogMin, 5, 120);

            resOnMin = constrain((int)extractJsonFloat(cmd, "\"resOnMin\":", resOnMin), 1, 720);
            resOffMin = constrain((int)extractJsonFloat(cmd, "\"resOffMin\":", resOffMin), 1, 720);
            String rsStr = extractJsonString(cmd, "\"resStart\":");
            String reStr = extractJsonString(cmd, "\"resEnd\":");
            if (rsStr.length() >= 4) resContStartMin = parseTimeHHMM(rsStr, resContStartMin);
            if (reStr.length() >= 4) resContEndMin = parseTimeHHMM(reStr, resContEndMin);

            String newTgChat = extractJsonString(cmd, "\"tgChat\":");
            String newTgToken = extractJsonString(cmd, "\"tgToken\":");
            newTgChat.trim(); newTgToken.trim();
            if (newTgChat.length() > 0) TELEGRAM_CHAT_ID = newTgChat;
            if (newTgToken.length() > 0 && newTgToken != TELEGRAM_BOT_TOKEN) {
              TELEGRAM_BOT_TOKEN = newTgToken;
              pendingResetTgUid = true;
            }
            pendingSaveSettings = true;
            latestAlertMsg = "Cloud Sync: Settings & Climate Thresholds updated!";
            logCloudCfgEvt = true;
          }

          if (extractJsonBool(cmd, "\"saveCal\":") == 1) {
            calPhRef1 = safeFloat(extractJsonFloat(cmd, "\"phRef1\":", calPhRef1), 6.86f, 1.0f, 13.0f);
            calPhRef2 = safeFloat(extractJsonFloat(cmd, "\"phRef2\":", calPhRef2), 4.01f, 1.0f, 13.0f);
            calPhRef3 = safeFloat(extractJsonFloat(cmd, "\"phRef3\":", calPhRef3), 9.18f, 1.0f, 13.0f);
            calEcRef = safeFloat(extractJsonFloat(cmd, "\"ecRef\":", calEcRef), 1.41f, 0.1f, 20.0f);
            calEcKValue = safeFloat(extractJsonFloat(cmd, "\"ecK\":", calEcKValue), 1.0f, 0.05f, 20.0f);
            calWaterTemp = safeFloat(extractJsonFloat(cmd, "\"waterTemp\":", calWaterTemp), 25.0f, 5.0f, 45.0f);
            calTempMin = safeFloat(extractJsonFloat(cmd, "\"tMin0V\":", calTempMin), -40.0f, -60.0f, 50.0f);
            calTempMax = safeFloat(extractJsonFloat(cmd, "\"tMax5V\":", calTempMax), 80.0f, calTempMin + 1.0f, 150.0f);
            calSensMaxV = safeFloat(extractJsonFloat(cmd, "\"sensMaxV\":", calSensMaxV), 2.5f, 1.0f, 5.5f);
            pendingSaveCal = true;
            latestAlertMsg = "Calibration values updated & saved!";
            logCloudCalEvt = true;
          }

          String calAct = extractJsonString(cmd, "\"calAction\":");
          if (calAct.length() > 0) {
            cloudCalAction = calAct;
            cloudCalVal = safeFloat(extractJsonFloat(cmd, "\"val\":", 6.0f), 6.0f, 1.0f, 13.0f);
            cloudCalPpm = safeFloat(extractJsonFloat(cmd, "\"ppm\":", 987.0f), 987.0f, 20.0f, 7000.0f);
            cloudCalRef1 = safeFloat(extractJsonFloat(cmd, "\"ref1\":", calPhRef1), calPhRef1, 1.0f, 13.0f);
            cloudCalRef2 = safeFloat(extractJsonFloat(cmd, "\"ref2\":", calPhRef2), calPhRef2, 1.0f, 13.0f);
            cloudCalRef3 = safeFloat(extractJsonFloat(cmd, "\"ref3\":", calPhRef3), calPhRef3, 1.0f, 13.0f);
            pendingCloudCal = true;
          }

          if (extractJsonBool(cmd, "\"addBatch\":") == 1) {
            String bCode = extractJsonString(cmd, "\"code\":");
            String bCrop = extractJsonString(cmd, "\"crop\":");
            int bQty = constrain((int)extractJsonFloat(cmd, "\"qty\":", 1), 1, 100000);
            unsigned long bTs = extractJsonULong(cmd, "\"time\":", 0);
            if (bCode.length() > 0 && bCrop.length() > 0 && bTs > 1600000000UL) {
              cbCode = bCode; cbCrop = bCrop; cbQty = bQty; cbTime = bTs;
              pendingCloudBatchAdd = true;
            }
          }

          if (cmd.indexOf("\"delBatch\":") != -1) {
            int bid = (int)extractJsonFloat(cmd, "\"delBatch\":", -1);
            if (bid >= 0 && bid < MAX_BATCHES) pendingCloudBatchDel = bid;
          }

          if (extractJsonBool(cmd, "\"saveAdmin\":") == 1) {
            cloudAdmU = extractJsonString(cmd, "\"u\":");
            cloudAdmP = extractJsonString(cmd, "\"p\":");
            cloudAdmAs = extractJsonString(cmd, "\"as\":");
            cloudAdmAp = extractJsonString(cmd, "\"ap\":");
            cloudAdmDev = extractJsonString(cmd, "\"devId\":");
            pendingCloudAdmin = true;
          }

          if (extractJsonBool(cmd, "\"saveWifi\":") == 1) {
            String ws = extractJsonString(cmd, "\"ssid\":");
            String wp = extractJsonString(cmd, "\"pass\":");
            if (ws.length() > 0) {
              cloudWifiSsid = ws; cloudWifiPass = wp;
              pendingCloudWifi = true;
            }
          }

          if (extractJsonBool(cmd, "\"aiReport\":") == 1) pendingTgReport = true;
          xSemaphoreGive(stateMutex);
        }
      }
    }
    https.end();
  }

  // If token expired on GET, refresh immediately before PUT so status push succeeds
  if (got401) {
    if (!ensureFirebaseAuth()) return;
    authQ = (fbIdToken.length() > 50) ? ("?auth=" + fbIdToken) : "";
    cmdUrl = baseDevPath + "/cmd.json" + authQ;
  }

  if (logCloudCfgEvt) queueCloudEvent("CONFIG", "info", "Cloud settings updated (pH " + fmtJsonFloat(targetPHMin,1) + "-" + fmtJsonFloat(targetPHMax,1) + ", EC " + fmtJsonFloat(targetECMin,1) + "-" + fmtJsonFloat(targetECMax,1) + ")");
  if (logCloudCalEvt) queueCloudEvent("CONFIG", "info", "Cloud calibration parameters updated");

  if (shouldClearCmd && !otaInProgress && !voiceUploading) {
    if (https.begin(cmdUrl)) {
      https.addHeader("Content-Type", "application/json");
      https.PUT("null");
      https.end();
    }
  }

  if (otaInProgress || voiceUploading) return;

  String stCopy = "AUTO AI READY", alCopy = "Optimal conditions for healthy growth.";
  String tgChatCopy = "", fbUrlCopy = "", fbKeyCopy = "", fbMailCopy = "", wuCopy = "", apCopy = "", ssCopy = "", rsCopy = "", clkSrcCopy = "UNSYNCED";
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    stCopy = systemStateText;
    alCopy = latestAlertMsg;
    tgChatCopy = TELEGRAM_CHAT_ID;
    fbUrlCopy = FIREBASE_URL;
    fbKeyCopy = FB_API_KEY;
    fbMailCopy = FB_EMAIL;
    wuCopy = webUser;
    apCopy = apSSID;
    ssCopy = savedSSID;
    rsCopy = resPumpStatusText;
    clkSrcCopy = clockSourceText;
    xSemaphoreGive(stateMutex);
  }

  int activeCycleDisp = (currentTestPhase == PHASE_EC) ? ecDoseCycleCount : phDoseCycleCount;
  time_t nowSec = 0;
  time(&nowSec);
  bool clockOk = (nowSec >= 1700000000);
  String phTimeStr = getManilaTimeStr(true);
  String statusUrl = baseDevPath + "/status.json" + authQ;
  if (https.begin(statusUrl)) {
    https.addHeader("Content-Type", "application/json");
    String json; json.reserve(3800);
    json = "{\"deviceId\":\"" + escapeJson(devCopy) + "\",\"ph\":" + fmtJsonFloat(currentPH, 2) + ",\"ec\":" + fmtJsonFloat(currentEC, 2) + ",\"temp\":" + fmtJsonFloat(currentTemp, 1) + ",\"hum\":" + fmtJsonFloat(currentHum, 1) + ",\"aqi\":" + String(currentAQI) + ",";
    json += "\"simMode\":" + String(SIMULATE_SENSORS ? "true" : "false") + ",\"adsOk\":" + String(ads1Connected ? "true" : "false") + ",\"ads2Ok\":" + String(ads2Connected ? "true" : "false") + ",\"lcdOk\":" + String(lcdConnected ? "true" : "false") + ",\"dhtOk\":" + String(climateConnected ? "true" : "false") + ",";
    json += "\"rtcOk\":" + String(rtcConnected ? "true" : "false") + ",\"rtcBatLow\":" + String(rtcBatteryLost ? "true" : "false") + ",\"clockOk\":" + String(clockOk ? "true" : "false") + ",\"unixTime\":" + String(clockOk ? (unsigned long)nowSec : 0UL) + ",\"phTime\":\"" + escapeJson(phTimeStr) + "\",\"clockSrc\":\"" + escapeJson(clkSrcCopy) + "\",";
    json += "\"calPhRef1\":" + fmtJsonFloat(calPhRef1, 2, 6.86f) + ",\"calPhRef2\":" + fmtJsonFloat(calPhRef2, 2, 4.01f) + ",\"calPhRef3\":" + fmtJsonFloat(calPhRef3, 2, 9.18f) + ",\"calPhOff\":" + fmtJsonFloat(calPhOffset, 2) + ",\"calEcRef\":" + fmtJsonFloat(calEcRef, 2, 1.41f) + ",\"calEcK\":" + fmtJsonFloat(calEcKValue, 3, 1.0f) + ",\"waterTemp\":" + fmtJsonFloat(calWaterTemp, 1, 25.0f) + ",\"sensMaxV\":" + fmtJsonFloat(calSensMaxV, 2, 2.5f) + ",";
    json += "\"calTempMin\":" + fmtJsonFloat(calTempMin, 1, -40.0f) + ",\"calTempMax\":" + fmtJsonFloat(calTempMax, 1, 80.0f) + ",";
    json += "\"resOnMin\":" + String(resOnMin) + ",\"resOffMin\":" + String(resOffMin) + ",\"resStart\":\"" + formatMinOfDay24(resContStartMin) + "\",\"resEnd\":\"" + formatMinOfDay24(resContEndMin) + "\",";
    json += "\"resForceOff\":" + String(resPumpForceOff ? "true" : "false") + ",\"resStatus\":\"" + escapeJson(rsCopy) + "\",";
    json += "\"valveIntMin\":" + String(valveIntervalMin) + ",\"valveDelSec\":" + String(valveDelaySec) + ",\"valveTstSec\":" + String(valveTestSec) + ",\"maxCycles\":" + String(maxDoseCycles) + ",\"valveMaxMin\":" + String(manualValveMaxMin) + ",\"valveRemSec\":" + String(manualValveRemSec) + ",\"nextTestMin\":" + String(nextTestRemMin) + ",\"valveCycle\":" + String(activeCycleDisp) + ",";
    json += "\"autoMode\":true,\"enAutoPH\":" + String(enableAutoPH ? "true" : "false") + ",\"enAutoEC\":" + String(enableAutoEC ? "true" : "false") + ",\"enVoice\":" + String(enableVoiceAlert ? "true" : "false") + ",\"enFloatSw\":" + String(enableFloatSwitch ? "true" : "false") + ",\"lowWater\":" + String(lowWaterFault ? "true" : "false") + ",\"floatRawLow\":" + String(floatPinLowRaw ? "true" : "false") + ",";
    json += "\"locked\":" + String(isDoserLocked() ? "true" : "false") + ",\"remSec\":" + String(doserRemSec) + ",";
    json += "\"stateText\":\"" + escapeJson(stCopy) + "\",\"alert\":\"" + escapeJson(alCopy) + "\",\"uptime\":" + String(millis() / 1000UL) + ",";
    json += "\"ecMin\":" + fmtJsonFloat(targetECMin, 2, 1.2f) + ",\"ecMax\":" + fmtJsonFloat(targetECMax, 2, 1.5f) + ",\"phMin\":" + fmtJsonFloat(targetPHMin, 2, 5.5f) + ",\"phMax\":" + fmtJsonFloat(targetPHMax, 2, 6.5f) + ",";
    json += "\"sensSec\":" + String(sensorReadSec) + ",\"dose\":" + String(doseBurstSec) + ",\"phUpDose\":" + String(phUpBurstSec) + ",\"phDnDose\":" + String(phDownBurstSec) + ",\"mix\":" + String(mixBurstSec) + ",\"wait\":" + String(testDelayMin) + ",";
    json += "\"mistSec\":" + String(mistBurstSec) + ",\"mistCool\":" + String(mistCooldownSec) + ",\"fanSec\":" + String(fanRunSec) + ",\"tgIntMin\":" + String(tgIntervalMin) + ",\"tMist\":" + fmtJsonFloat(tempFanOn, 1, 29.0f) + ",\"tFanOn\":" + fmtJsonFloat(tempFanOn, 1, 29.0f) + ",\"tFanOff\":" + fmtJsonFloat(tempFanOff, 1, 27.0f) + ",\"hMistOn\":" + fmtJsonFloat(humMistOn, 0, 35.0f) + ",\"hMistOff\":" + fmtJsonFloat(humMistOff, 0, 55.0f) + ",";
    json += "\"tgChat\":\"" + escapeJson(tgChatCopy) + "\",\"tgToken\":\"\",\"fbUrl\":\"" + escapeJson(fbUrlCopy) + "\",\"fbApiKey\":\"" + escapeJson(fbKeyCopy) + "\",\"fbEmail\":\"" + escapeJson(fbMailCopy) + "\",";
    json += "\"webUser\":\"" + escapeJson(wuCopy) + "\",\"apSSID\":\"" + escapeJson(apCopy) + "\",\"savedSSID\":\"" + escapeJson(ssCopy) + "\",\"staIP\":\"" + WiFi.localIP().toString() + "\",";
    json += buildTodayStatusFields();
    json += "\"pumps\":{\"mist\":" + String(stateMist ? "true" : "false") + ",\"mixer\":" + String(stateMixer ? "true" : "false") + ",\"nuta\":" + String(stateNutA ? "true" : "false") + ",\"nutb\":" + String(stateNutB ? "true" : "false") + ",\"phup\":" + String(statePhUp ? "true" : "false") + ",\"phdown\":" + String(statePhDown ? "true" : "false") + ",\"fan\":" + String(stateFan ? "true" : "false") + ",\"respump\":" + String(stateResPump ? "true" : "false") + ",\"valve\":" + String(stateValve ? "true" : "false") + "},";
    json += "\"batches\":[";
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(80)) == pdTRUE) {
      bool first = true;
      for (int i = 0; i < MAX_BATCHES; i++) {
        if (batches[i].active) {
          if (!first) json += ",";
          json += "{\"id\":" + String(i) + ",\"code\":\"" + escapeJson(String(batches[i].code)) + "\",\"crop\":\"" + escapeJson(String(batches[i].crop)) + "\",\"qty\":" + String(batches[i].qty) + ",\"sown\":" + String(batches[i].sownTime) + "}";
          first = false;
        }
      }
      xSemaphoreGive(stateMutex);
    }
    json += "]}";
    int putCode = https.PUT(json);
    if (putCode == 401) { fbIdToken = ""; fbTokenTime = 0; }
    https.end();
    if (putCode == 200) {
      flushCloudHistory(baseDevPath, authQ);
    }
  }
}

void checkBatchMilestones() {
  if (otaInProgress || voiceUploading) return;
  static unsigned long lastBatchCheck = 0;
  if (firstMilestoneDone && (millis() - lastBatchCheck < 3600000UL)) return;

  time_t now; time(&now);
  if (now < 1600000000) return;

  lastBatchCheck = millis();
  firstMilestoneDone = true;

  bool updated = false;
  String alertsToSend[MAX_BATCHES];
  int alertCount = 0;

  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
    for (int i = 0; i < MAX_BATCHES; i++) {
      if (batches[i].active && batches[i].sownTime > 1600000000UL && now > (time_t)batches[i].sownTime) {
        int d = (int)((now - (time_t)batches[i].sownTime) / 86400);
        if (d >= 30 && !batches[i].alert30) {
          batches[i].alert14 = true;
          batches[i].alert30 = true;
          updated = true;
          if (alertCount < MAX_BATCHES) {
            String hEnd = formatTimestampPH(batches[i].sownTime + (35UL * 86400UL), false);
            alertsToSend[alertCount++] = "[" + deviceId + "] 🥬 HARVEST WINDOW OPEN (Day 30–35):\nBatch [" + String(batches[i].code) + "] " + String(batches[i].crop) + " (" + String(batches[i].qty) + " pcs) ay handa nang anihin hanggang " + hEnd + "!";
            queueVoiceAlert("/voice/harvest.mp3", "Attention. A crop batch is now ready for harvest.");
          }
        } else if (d >= 14 && !batches[i].alert14) {
          batches[i].alert14 = true;
          updated = true;
          if (alertCount < MAX_BATCHES) {
            alertsToSend[alertCount++] = "[" + deviceId + "] 🌱 TRANSPLANT MILESTONE (Day 14):\nBatch [" + String(batches[i].code) + "] " + String(batches[i].crop) + " (" + String(batches[i].qty) + " pcs) ay Day 14 na! Ilipat na sa Grow Box.";
            queueVoiceAlert("/voice/transplant.mp3", "Attention. A seedling batch is ready for transplant.");
          }
        }
      }
    }
    xSemaphoreGive(stateMutex);
  }

  if (updated) saveBatches();
  for (int i = 0; i < alertCount; i++) {
    if (hasValidWifiSta()) sendTelegramAlertNow(alertsToSend[i]);
    else queueTelegramRaw(alertsToSend[i]);
  }
}

void saveBatches() {
  CropBatch snap[MAX_BATCHES];
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(150)) == pdTRUE) {
    memcpy(snap, batches, sizeof(snap));
    xSemaphoreGive(stateMutex);
  } else {
    return;
  }

  if (xSemaphoreTake(nvsMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
    if (prefs.begin("hydro", false)) {
      prefs.putBytes("batches", snap, sizeof(snap));
      prefs.end();
    }
    xSemaphoreGive(nvsMutex);
  }
}

void saveTgUpdateId(long uid) {
  if (xSemaphoreTake(nvsMutex, pdMS_TO_TICKS(150)) == pdTRUE) {
    if (prefs.begin("hydro", false)) {
      prefs.putLong("tgLastUid", uid);
      prefs.end();
    }
    xSemaphoreGive(nvsMutex);
  }
}

void loadSettings() {
  if (xSemaphoreTake(nvsMutex, pdMS_TO_TICKS(200)) != pdTRUE) return;
  if (!prefs.begin("hydro", false)) {
    xSemaphoreGive(nvsMutex);
    return;
  }
  String storedDev = prefs.getString("devId", "");
  deviceId = (storedDev.length() >= 3) ? sanitizeDeviceId(storedDev) : getDefaultDeviceId();

  apSSID = prefs.getString("apSSID", "SmartHydro_Pro");
  apPASS = prefs.getString("apPASS", "Farm12345");
  webUser = prefs.getString("webUser", "admin");
  webPass = prefs.getString("webPass", "admin123");
  if (webUser.length() == 0) webUser = "admin";
  if (webPass.length() == 0) webPass = "admin123";
  savedSSID = prefs.getString("wifiSSID", "");
  savedPASS = prefs.getString("wifiPASS", "");

  SIMULATE_SENSORS = prefs.getBool("simMode", false);
  enableAutoPH = prefs.getBool("enAutoPH", true);
  enableAutoEC = prefs.getBool("enAutoEC", true);
  enableVoiceAlert = prefs.getBool("enVoice", true);
  targetECMin = safeFloat(prefs.getFloat("ecMin", 1.2f), 1.2f, 0.1f, 10.0f);
  targetECMax = safeFloat(prefs.getFloat("ecMax", 1.5f), 1.5f, targetECMin + 0.1f, 15.0f);
  targetPHMin = safeFloat(prefs.getFloat("phMin", 5.5f), 5.5f, 1.0f, 13.0f);
  targetPHMax = safeFloat(prefs.getFloat("phMax", 6.5f), 6.5f, targetPHMin + 0.1f, 14.0f);

  tempFanOn  = safeFloat(prefs.getFloat("tFanOn", 29.0f), 29.0f, 15.0f, 50.0f);
  tempFanOff = safeFloat(prefs.getFloat("tFanOff", 27.0f), 27.0f, 10.0f, tempFanOn - 0.5f);
  humMistOn  = safeFloat(prefs.getFloat("hMistOn", 35.0f), 35.0f, 10.0f, 85.0f);
  humMistOff = safeFloat(prefs.getFloat("hMistOff", 55.0f), 55.0f, humMistOn + 2.0f, 95.0f);

  sensorReadSec = constrain(prefs.getInt("sensSec", 2), 1, 300);
  doseBurstSec = constrain(prefs.getInt("doseSec", 3), 1, 120);
  phUpBurstSec = constrain(prefs.getInt("phUpSec", doseBurstSec), 0, 120);
  phDownBurstSec = constrain(prefs.getInt("phDnSec", doseBurstSec), 0, 120);
  mixBurstSec = constrain(prefs.getInt("mixSec", 240), 5, 3600);
  testDelayMin = constrain(prefs.getInt("waitMin", 30), 1, 240);
  mistBurstSec = constrain(prefs.getInt("mistSec", 15), 2, 600);
  mistCooldownSec = constrain(prefs.getInt("mistCool", 60), 5, 3600);
  fanRunSec = constrain(prefs.getInt("fanSec", 180), 5, 3600);
  tgIntervalMin = constrain(prefs.getInt("tgIntMin", 20), 1, 1440);

  valveIntervalMin = constrain(prefs.getInt("valIntMin", 60), 1, 1440);
  valveDelaySec = constrain(prefs.getInt("valDelSec", 10), 1, 300);
  valveTestSec = constrain(prefs.getInt("valTstSec", 30), 5, 600);
  maxDoseCycles = constrain(prefs.getInt("maxCycles", 5), 1, 20);
  manualValveMaxMin = constrain(prefs.getInt("valMaxMin", 10), 1, 30);
  { int rlm = prefs.getInt("cLogMin", 15); cloudLogIntervalMin = (rlm <= 0) ? 0 : constrain(rlm, 5, 120); }

  resOnMin = constrain(prefs.getInt("resOnMin", 30), 1, 720);
  resOffMin = constrain(prefs.getInt("resOffMin", 10), 1, 720);
  resContStartMin = constrain(prefs.getInt("resStart", 9 * 60 + 30), 0, 1439);
  resContEndMin = constrain(prefs.getInt("resEnd", 15 * 60 + 30), 0, 1439);
  resPumpForceOff = prefs.getBool("resForceOff", false);
  enableFloatSwitch = prefs.getBool("enFloatSw", false);

  TELEGRAM_BOT_TOKEN = prefs.getString("tgToken", ""); TELEGRAM_BOT_TOKEN.trim();
  TELEGRAM_CHAT_ID = prefs.getString("tgChat", "");    TELEGRAM_CHAT_ID.trim();
  FIREBASE_URL = prefs.getString("fbUrl", "");         FIREBASE_URL.trim();
  while (FIREBASE_URL.endsWith("/")) FIREBASE_URL.remove(FIREBASE_URL.length() - 1);
  FB_API_KEY = prefs.getString("fbApiKey", "");        FB_API_KEY.trim();
  FB_EMAIL = prefs.getString("fbEmail", "");           FB_EMAIL.trim();
  FB_PASSWORD = prefs.getString("fbPass", "");
  lastUpdateId = max(0L, (long)prefs.getLong("tgLastUid", 0));

  calPhRef1 = safeFloat(prefs.getFloat("calPhRef1", 6.86f), 6.86f, 1.0f, 13.0f);
  calPhVolt686 = safeFloat(prefs.getFloat("calPh686", 2.500f), 2.500f, 0.05f, 5.5f);
  calPhRef2 = safeFloat(prefs.getFloat("calPhRef2", 4.01f), 4.01f, 1.0f, 13.0f);
  calPhVolt401 = safeFloat(prefs.getFloat("calPh401", 3.010f), 3.010f, 0.05f, 5.5f);
  calPhRef3 = safeFloat(prefs.getFloat("calPhRef3", 9.18f), 9.18f, 1.0f, 13.0f);
  calPhVolt918 = safeFloat(prefs.getFloat("calPh918", 2.090f), 2.090f, 0.05f, 5.5f);
  calPhOffset = safeFloat(prefs.getFloat("calPhOff", 0.00f), 0.00f, -3.5f, 3.5f);
  calEcRef = safeFloat(prefs.getFloat("calEcRef", 1.41f), 1.41f, 0.1f, 20.0f);
  calEcKValue = safeFloat(prefs.getFloat("calEcK", 1.000f), 1.000f, 0.05f, 20.0f);
  calWaterTemp = safeFloat(prefs.getFloat("calWTemp", 25.0f), 25.0f, 5.0f, 45.0f);

  calTempMin = safeFloat(prefs.getFloat("calTempMin", -40.0f), -40.0f, -60.0f, 50.0f);
  calTempMax = safeFloat(prefs.getFloat("calTempMax", 80.0f), 80.0f, calTempMin + 1.0f, 150.0f);
  calSensMaxV = safeFloat(prefs.getFloat("calSensMaxV", 2.500f), 2.500f, 1.0f, 5.5f);

  memset(batches, 0, sizeof(batches));
  if (prefs.getBytesLength("batches") == sizeof(batches)) {
    prefs.getBytes("batches", &batches, sizeof(batches));
    for (int i = 0; i < MAX_BATCHES; i++) {
      batches[i].code[sizeof(batches[i].code) - 1] = '\0';
      batches[i].crop[sizeof(batches[i].crop) - 1] = '\0';
      if (batches[i].qty < 1) batches[i].qty = 1;
    }
  }
  savedLicenseKey = prefs.getString("licKey", "");
  prefs.end();
  xSemaphoreGive(nvsMutex);
  isLicensed = verifyLicenseKey(savedLicenseKey);
}

bool saveSettings() {
  String sDevId, sApSSID, sApPASS, sWebUser, sWebPass, sTgToken, sTgChat, sFbUrl, sFbKey, sFbEmail, sFbPass;
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(250)) == pdTRUE) {
    FIREBASE_URL.trim();
    while (FIREBASE_URL.endsWith("/")) FIREBASE_URL.remove(FIREBASE_URL.length() - 1);
    TELEGRAM_BOT_TOKEN.trim();
    TELEGRAM_CHAT_ID.trim();
    FB_API_KEY.trim();
    FB_EMAIL.trim();
    deviceId = sanitizeDeviceId(deviceId);
    sDevId = deviceId;
    sApSSID = apSSID; sApPASS = apPASS;
    sWebUser = webUser; sWebPass = webPass;
    sTgToken = TELEGRAM_BOT_TOKEN; sTgChat = TELEGRAM_CHAT_ID;
    sFbUrl = FIREBASE_URL;
    sFbKey = FB_API_KEY; sFbEmail = FB_EMAIL; sFbPass = FB_PASSWORD;
    xSemaphoreGive(stateMutex);
  } else return false;

  bool saved = false;
  if (xSemaphoreTake(nvsMutex, pdMS_TO_TICKS(250)) == pdTRUE) {
    if (prefs.begin("hydro", false)) {
      prefs.putString("devId", sDevId);
      prefs.putString("apSSID", sApSSID);
      prefs.putString("apPASS", sApPASS);
      prefs.putString("webUser", sWebUser);
      prefs.putString("webPass", sWebPass);
      prefs.putBool("simMode", SIMULATE_SENSORS);
      prefs.putBool("enAutoPH", enableAutoPH);
      prefs.putBool("enAutoEC", enableAutoEC);
      prefs.putBool("enVoice", enableVoiceAlert);
      prefs.putFloat("ecMin", targetECMin);
      prefs.putFloat("ecMax", targetECMax);
      prefs.putFloat("phMin", targetPHMin);
      prefs.putFloat("phMax", targetPHMax);
      prefs.putFloat("tFanOn", tempFanOn);
      prefs.putFloat("tFanOff", tempFanOff);
      prefs.putFloat("hMistOn", humMistOn);
      prefs.putFloat("hMistOff", humMistOff);
      prefs.putInt("sensSec", sensorReadSec);
      prefs.putInt("doseSec", doseBurstSec);
      prefs.putInt("phUpSec", phUpBurstSec);
      prefs.putInt("phDnSec", phDownBurstSec);
      prefs.putInt("mixSec", mixBurstSec);
      prefs.putInt("waitMin", testDelayMin);
      prefs.putInt("mistSec", mistBurstSec);
      prefs.putInt("mistCool", mistCooldownSec);
      prefs.putInt("fanSec", fanRunSec);
      prefs.putInt("tgIntMin", tgIntervalMin);
      prefs.putInt("valIntMin", valveIntervalMin);
      prefs.putInt("valDelSec", valveDelaySec);
      prefs.putInt("valTstSec", valveTestSec);
      prefs.putInt("maxCycles", maxDoseCycles);
      prefs.putInt("valMaxMin", manualValveMaxMin);
      prefs.putInt("cLogMin", cloudLogIntervalMin);
      prefs.putInt("resOnMin", resOnMin);
      prefs.putInt("resOffMin", resOffMin);
      prefs.putInt("resStart", resContStartMin);
      prefs.putInt("resEnd", resContEndMin);
      prefs.putBool("resForceOff", resPumpForceOff);
      prefs.putBool("enFloatSw", enableFloatSwitch);
      prefs.putString("tgToken", sTgToken);
      prefs.putString("tgChat", sTgChat);
      prefs.putString("fbUrl", sFbUrl);
      prefs.putString("fbApiKey", sFbKey);
      prefs.putString("fbEmail", sFbEmail);
      prefs.putString("fbPass", sFbPass);
      prefs.end();
      saved = true;
    }
    xSemaphoreGive(nvsMutex);
  }
  return saved;
}

void saveCalibration() {
  float cPhRef1, cPhV686, cPhRef2, cPhV401, cPhRef3, cPhV918, cPhOff;
  float cEcRef, cEcK, cWTemp, cTMin, cTMax, cSMaxV;
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
    cPhRef1 = calPhRef1; cPhV686 = calPhVolt686;
    cPhRef2 = calPhRef2; cPhV401 = calPhVolt401;
    cPhRef3 = calPhRef3; cPhV918 = calPhVolt918;
    cPhOff = calPhOffset;
    cEcRef = calEcRef; cEcK = calEcKValue; cWTemp = calWaterTemp;
    cTMin = calTempMin; cTMax = calTempMax; cSMaxV = calSensMaxV;
    xSemaphoreGive(stateMutex);
  } else return;

  if (xSemaphoreTake(nvsMutex, pdMS_TO_TICKS(250)) == pdTRUE) {
    if (prefs.begin("hydro", false)) {
      prefs.putFloat("calPhRef1", cPhRef1);
      prefs.putFloat("calPh686", cPhV686);
      prefs.putFloat("calPhRef2", cPhRef2);
      prefs.putFloat("calPh401", cPhV401);
      prefs.putFloat("calPhRef3", cPhRef3);
      prefs.putFloat("calPh918", cPhV918);
      prefs.putFloat("calPhOff", cPhOff);
      prefs.putFloat("calEcRef", cEcRef);
      prefs.putFloat("calEcK", cEcK);
      prefs.putFloat("calWTemp", cWTemp);
      prefs.putFloat("calTempMin", cTMin);
      prefs.putFloat("calTempMax", cTMax);
      prefs.putFloat("calSensMaxV", cSMaxV);
      prefs.end();
    }
    xSemaphoreGive(nvsMutex);
  }
}

void saveLicenseKey(const String &key) {
  String clean = normalizeLicenseInput(key);
  if (xSemaphoreTake(nvsMutex, pdMS_TO_TICKS(250)) == pdTRUE) {
    if (prefs.begin("hydro", false)) {
      prefs.putString("licKey", clean);
      prefs.end();
    }
    xSemaphoreGive(nvsMutex);
  }
  savedLicenseKey = clean;
  isLicensed = verifyLicenseKey(clean);
}
// ===================== END OF PART 3 OF 7 =====================
    // ===================== START OF PART 4 OF 7 =====================
// ===================== 6. 3-POINT pH + OFFICIAL DFROBOT SEN0244 MATH ========================
float computeBasePH() {
  if (isnan(rawVoltsPH) || isinf(rawVoltsPH) || rawVoltsPH < 0.05f) return 0.00f;
  float dAlk = calPhVolt918 - calPhVolt686;
  float dCur = rawVoltsPH - calPhVolt686;
  if ((dCur * dAlk) > 0.0f && fabsf(dAlk) >= 0.01f) {
    float slope = (calPhRef3 - calPhRef1) / dAlk;
    return safeFloat(calPhRef1 + slope * dCur, 0.0f, 0.0f, 14.0f);
  } else {
    float dAcid = calPhVolt401 - calPhVolt686;
    if (fabsf(dAcid) < 0.01f) dAcid = (calPhVolt401 >= calPhVolt686) ? 0.01f : -0.01f;
    float slope = (calPhRef2 - calPhRef1) / dAcid;
    return safeFloat(calPhRef1 + slope * dCur, 0.0f, 0.0f, 14.0f);
  }
}

// Official DFRobot SEN0244 Temperature-Compensated Cubic Curve (uses Water Temp)
float computeBaseEC_mS() {
  if (isnan(rawVoltsEC) || isinf(rawVoltsEC) || rawVoltsEC < 0.02f) return 0.00f;
  float compCoeff = 1.0f + 0.02f * (calWaterTemp - 25.0f);
  float cv = rawVoltsEC / max(0.5f, compCoeff);
  float ec_uS = (133.42f * cv * cv * cv) - (255.86f * cv * cv) + (857.39f * cv);
  return safeFloat(ec_uS / 1000.0f, 0.0f, 0.0f, 30.0f); // Convert uS/cm -> mS/cm (PPM = mS/cm * 700)
}

void recalculateFromCurrentVolts(bool forceWaterUpdate) {
  // Pure 0-5V Analog Temp & Humidity Transmitter via ADS1115 #2 (0x49 A0/A1) or ADS1 fallback (A2/A3)
  bool analogCliActive = SIMULATE_SENSORS ||
                         (ads2Connected && (rawVoltsTemp > 0.04f || rawVoltsHum > 0.04f)) ||
                         (!ads2Connected && ads1Connected && (rawVoltsTemp > 0.08f && rawVoltsHum > 0.08f));

  if (analogCliActive) {
    climateConnected = true;
    float maxV = max(1.0f, calSensMaxV);
    float normT = safeFloat(rawVoltsTemp / maxV, 0.0f, 0.0f, 1.0f);
    float normH = safeFloat(rawVoltsHum / maxV, 0.0f, 0.0f, 1.0f);
    currentTemp = safeFloat(calTempMin + normT * (calTempMax - calTempMin), 0.0f, -60.0f, 150.0f);
    currentHum = safeFloat(normH * 100.0f, 0.0f, 0.0f, 100.0f);
  } else {
    climateConnected = false;
    currentTemp = 0.0f;
    currentHum = 0.0f;
  }

  if (!ads1Connected && !SIMULATE_SENSORS) {
    currentPH = 0.00f;
    currentEC = 0.00f;
    return;
  }

  bool manualValveFilling = manualValveOvr && (!ecProbeActive && !phProbeActive);
  bool shouldUpdateWater = !manualValveFilling && (forceWaterUpdate || stateValve || SIMULATE_SENSORS || !hasValidValveReading);
  // Strict isolation during sequential test session: NEVER update EC and pH at the same time
  bool allowPHUpdate = valveSessionActive ? (doserState == TESTING_PH) : shouldUpdateWater;
  bool allowECUpdate = valveSessionActive ? (doserState == TESTING_EC) : shouldUpdateWater;

  if (allowPHUpdate) {
    if (rawVoltsPH < 0.05f) currentPH = 0.00f;
    else currentPH = safeFloat(computeBasePH() + calPhOffset, 0.0f, 0.0f, 14.0f);
  }

  if (allowECUpdate) {
    if (rawVoltsEC < 0.02f) currentEC = 0.00f;
    else currentEC = safeFloat(computeBaseEC_mS() * calEcKValue, 0.0f, 0.0f, 15.0f);
  }
}

static float readAdsChannelFiltered(uint8_t addr, uint8_t ch) {
  float minV = 99.0f, maxV = -1.0f, sum = 0.0f;
  int valid = 0;
  for (int i = 0; i < 5; i++) {
    float v = readAds1115Volts(addr, ch);
    if (v < 0.0f) continue;
    sum += v;
    if (v < minV) minV = v;
    if (v > maxV) maxV = v;
    valid++;
  }
  if (valid == 0) return -1.0f; // Signal I2C error (distinct from valid 0.00V reading)
  if (valid >= 3) return max(0.0f, (sum - minV - maxV) / (float)(valid - 2));
  return max(0.0f, sum / (float)valid);
}

void readAllSensors(bool forceWaterUpdate) {
  bool manualValveFilling = manualValveOvr && (!ecProbeActive && !phProbeActive);
  bool readPHNow = valveSessionActive ? (doserState == TESTING_PH) : !manualValveFilling;
  bool readECNow = valveSessionActive ? (doserState == TESTING_EC) : !manualValveFilling;

  if (SIMULATE_SENSORS) {
    climateConnected = true;
    ads1Connected = true;
    ads2Connected = true;
    ads1MissCount = 0;
    ads2MissCount = 0;
    float simT = 28.4f + (random(-4, 5) * 0.1f);
    float simH = 67.0f + (random(-10, 10) * 0.1f);
    rawVoltsTemp = ((simT - calTempMin) / max(1.0f, (calTempMax - calTempMin))) * calSensMaxV;
    rawVoltsHum = (simH / 100.0f) * calSensMaxV;
    if (readPHNow) rawVoltsPH = calPhVolt686 + (random(-6, 7) * 0.003f);
    if (readECNow) rawVoltsEC = 1.480f + (random(-4, 5) * 0.003f); // ~1.41 EC (987 PPM @ 700 scale)
    currentAQI = 72 + random(-2, 3);
    recalculateFromCurrentVolts(forceWaterUpdate);
    return;
  }

  if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(150)) == pdTRUE) {
    bool prevAds1 = ads1Connected;
    bool prevAds2 = ads2Connected;

    // 1) ADS1115 #1 (0x48, ADDR->GND): Water Probes (A0=pH, A1=TDS/EC)
    Wire.beginTransmission(0x48);
    bool ack1 = (Wire.endTransmission() == 0);

    // 2) ADS1115 #2 (0x49, ADDR->3.3V): 0-5V Climate Transmitter & MQ-135 (A0=Temp, A1=Hum, A2=AQI)
    Wire.beginTransmission(0x49);
    bool ack2 = (Wire.endTransmission() == 0);

    // If a previously working bus suddenly loses all I2C slaves (relay EMI hang), pulse-recover I2C once
    if (!ack1 && !ack2 && (prevAds1 || prevAds2)) {
      recoverI2CBus();
      Wire.beginTransmission(0x48); ack1 = (Wire.endTransmission() == 0);
      Wire.beginTransmission(0x49); ack2 = (Wire.endTransmission() == 0);
    }

    // 3-miss EMI glitch debounce before declaring ADS1/ADS2 unplugged
    if (ack1) {
      ads1MissCount = 0;
      ads1Connected = true;
    } else if (ads1Connected) {
      ads1MissCount++;
      if (ads1MissCount >= 3) ads1Connected = false;
    }

    if (ack2) {
      ads2MissCount = 0;
      ads2Connected = true;
    } else if (ads2Connected) {
      ads2MissCount++;
      if (ads2MissCount >= 3) ads2Connected = false;
    }

    if (ack1) {
      if (readPHNow) {
        float v = readAdsChannelFiltered(0x48, 0);
        if (v >= 0.0f) rawVoltsPH = v;
      }
      if (readECNow) {
        float v = readAdsChannelFiltered(0x48, 1);
        if (v >= 0.0f) rawVoltsEC = v;
      }
      if (!ads2Connected) {
        // Fallback single-ADS1115 wiring: Temp=A2, Hum=A3 on 0x48
        float vt = readAdsChannelFiltered(0x48, 2);
        float vh = readAdsChannelFiltered(0x48, 3);
        if (vt >= 0.0f) rawVoltsTemp = vt;
        if (vh >= 0.0f) rawVoltsHum = vh;
        rawVoltsAQI = 0.0f;
      }
    } else if (!ads1Connected) {
      rawVoltsPH = 0.000f;
      rawVoltsEC = 0.000f;
      currentPH = 0.00f;
      currentEC = 0.00f;
    }

    if (ack2) {
      float vt = readAdsChannelFiltered(0x49, 0);
      float vh = readAdsChannelFiltered(0x49, 1);
      float va = readAdsChannelFiltered(0x49, 2);
      if (vt >= 0.0f) rawVoltsTemp = vt;
      if (vh >= 0.0f) rawVoltsHum = vh;
      if (va >= 0.0f) rawVoltsAQI = va;
    } else if (!ads2Connected && !ads1Connected) {
      rawVoltsTemp = 0.000f;
      rawVoltsHum  = 0.000f;
      rawVoltsAQI  = 0.000f;
    }

    xSemaphoreGive(i2cMutex);
  }

  recalculateFromCurrentVolts(forceWaterUpdate);

  // MQ-135 AQI reads from ADS2 A2 if wired (>0.04V), else ESP32-S3 GPIO 1 averaged fallback
  if (ads2Connected && rawVoltsAQI > 0.04f) {
    currentAQI = constrain((int)((rawVoltsAQI / max(1.0f, calSensMaxV)) * 100.0f + 0.5f), 0, 100);
  } else {
    int adcSum = 0;
    for (int i = 0; i < 4; i++) adcSum += analogRead(PIN_AQI);
    int rawAdc = adcSum / 4;
    currentAQI = (rawAdc > 25) ? constrain(map(rawAdc, 0, 4095, 0, 100), 0, 100) : 0;
  }
}

void updateLCDDisplay() {
  if (!lcdConnected) {
    // Periodically re-probe every 30s so a reconnected LCD recovers automatically
    unsigned long now = millis();
    if (now - lastLcdProbeMs >= 30000UL) {
      lastLcdProbeMs = now;
      lcdInit();
    }
    if (!lcdConnected) return;
  }
  if (!isLicensed) {
    lcdPrintLine(0, "SmartHydro LOCKED   ");
    lcdPrintLine(1, "License Key Needed  ");
    lcdPrintLine(2, "ID:" + getHardwareUid());
    lcdPrintLine(3, "Web: 192.168.4.1    ");
    return;
  }

  int ppm = (int)(safeFloat(currentEC, 0.0f, 0.0f, 15.0f) * PPM_MULTIPLIER + 0.5f);
  char l0[32], l1[32], l2[32], l3[32];

  // Primary EC + compact 700x PPM on LCD line 0 (20 chars exact)
  snprintf(l0, sizeof(l0), "pH:%4.2f EC:%4.2f %4d", safeFloat(currentPH, 0.0f, 0.0f, 14.0f), safeFloat(currentEC, 0.0f, 0.0f, 15.0f), ppm);
  snprintf(l1, sizeof(l1), "T:%4.1fC H:%3.0f%% A:%2d%%", safeFloat(currentTemp, 0.0f, -60.0f, 150.0f), safeFloat(currentHum, 0.0f, 0.0f, 100.0f), constrain(currentAQI, 0, 99));
  snprintf(l2, sizeof(l2), "P:%s V:%s M:%s F:%s",
           stateResPump ? "ON " : "OFF",
           stateValve ? "ON" : "OF",
           stateMist ? "ON" : "OF",
           stateFan ? "ON" : "OF");

  String stCopy = "AUTO AI READY";
  if (lowWaterFault) {
    stCopy = "LOW WATER! REFILL!";
  } else if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(30)) == pdTRUE) {
    stCopy = systemStateText;
    xSemaphoreGive(stateMutex);
  }
  if (stCopy.length() <= 13) {
    String clk = getManilaClockCompact();
    snprintf(l3, sizeof(l3), "%-13.13s %6.6s", stCopy.c_str(), clk.c_str());
  } else {
    snprintf(l3, sizeof(l3), "%-20.20s", stCopy.c_str());
  }

  lcdPrintLine(0, String(l0));
  lcdPrintLine(1, String(l1));
  lcdPrintLine(2, String(l2));
  lcdPrintLine(3, String(l3));
}

// ===================== 6A. CORE 1 HANDOFF PROCESSOR (THREAD-SAFE) ========================
void processPendingCloudActions() {
  if (pendingSaveSettings) {
    if (saveSettings()) {
      pendingSaveSettings = false;
      updateReservoirPumpEngine(millis());
    }
  }

  if (pendingSaveCal) {
    pendingSaveCal = false;
    saveCalibration();
    recalculateFromCurrentVolts(true);
  }

  if (pendingCloudPump) {
    String pCmd = "";
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      pCmd = cloudPumpCmd;
      pendingCloudPump = false;
      xSemaphoreGive(stateMutex);
    }
    if (pCmd.length() > 0) triggerSmartOverride(pCmd);
  }

  if (pendingCloudCal) {
    String act = "";
    float v = 6.0f, p = 987.0f, r1 = 6.86f, r2 = 4.01f, r3 = 9.18f;
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      act = cloudCalAction; v = cloudCalVal; p = cloudCalPpm;
      r1 = cloudCalRef1; r2 = cloudCalRef2; r3 = cloudCalRef3;
      pendingCloudCal = false;
      xSemaphoreGive(stateMutex);
    }
    if (act.length() > 0) {
      stopDosingAndValve();
      if (act == "tdsmatch") setProbePower(true, false);
      else setProbePower(false, true);
      delay(150);
      readAllSensors(true);
      if (!ads1Connected && !SIMULATE_SENSORS) {
        setAlertTextSafe("Cloud Cal Error: ADS1115 #1 (0x48) not detected!");
      } else if (act == "phmatch") {
        float targetPH = safeFloat(v, 6.0f, 1.0f, 13.0f);
        float basePH = computeBasePH();
        if (basePH > 0.10f) {
          calPhOffset = safeFloat(targetPH - basePH, 0.0f, -3.5f, 3.5f);
          saveCalibration(); recalculateFromCurrentVolts(true);
          setAlertTextSafe("Cloud Cal: Live pH matched to " + String(currentPH, 2) + " pH!");
          queueVoiceAlert("/voice/cal_ok.mp3", "P H calibration saved.");
        } else {
          setAlertTextSafe("Cloud Cal Error: pH probe not reading.");
        }
      } else if (act == "tdsmatch") {
        float targetEC = safeFloat(p, 987.0f, 20.0f, 7000.0f) / PPM_MULTIPLIER;
        float baseEC = computeBaseEC_mS();
        if (baseEC > 0.02f) {
          calEcRef = targetEC;
          calEcKValue = safeFloat(targetEC / baseEC, 1.0f, 0.05f, 20.0f);
          saveCalibration(); recalculateFromCurrentVolts(true);
          setAlertTextSafe("Cloud Cal: Live EC matched to " + String(currentEC, 2) + " EC (" + String((int)(currentEC * PPM_MULTIPLIER + 0.5f)) + " PPM)!");
          queueVoiceAlert("/voice/cal_ok.mp3", "E C calibration saved.");
        } else {
          setAlertTextSafe("Cloud Cal Error: TDS probe reading too low.");
        }
      } else if (act == "ph401") {
        if (rawVoltsPH < 0.05f) {
          setAlertTextSafe("Cloud Cal Error: pH probe not reading (0.00V).");
        } else if (fabsf(rawVoltsPH - calPhVolt686) < 0.02f) {
          setAlertTextSafe("Cloud Cal Error: Acid voltage too close to Neutral buffer.");
        } else {
          calPhRef2 = safeFloat(r2, 4.01f, 1.0f, 13.0f);
          calPhVolt401 = rawVoltsPH; calPhOffset = 0.0f; saveCalibration(); recalculateFromCurrentVolts(true);
          setAlertTextSafe("Cloud Cal: Acid pH " + String(calPhRef2, 2) + " saved!");
          queueVoiceAlert("/voice/cal_ok.mp3", "Acid P H buffer calibrated.");
        }
      } else if (act == "ph686") {
        if (rawVoltsPH < 0.05f) {
          setAlertTextSafe("Cloud Cal Error: pH probe not reading (0.00V).");
        } else {
          calPhRef1 = safeFloat(r1, 6.86f, 1.0f, 13.0f);
          calPhVolt686 = rawVoltsPH; calPhOffset = 0.0f; saveCalibration(); recalculateFromCurrentVolts(true);
          setAlertTextSafe("Cloud Cal: Neutral pH " + String(calPhRef1, 2) + " saved!");
          queueVoiceAlert("/voice/cal_ok.mp3", "Neutral P H buffer calibrated.");
        }
      } else if (act == "ph918") {
        if (rawVoltsPH < 0.05f) {
          setAlertTextSafe("Cloud Cal Error: pH probe not reading (0.00V).");
        } else if (fabsf(rawVoltsPH - calPhVolt686) < 0.02f) {
          setAlertTextSafe("Cloud Cal Error: Alkaline voltage too close to Neutral buffer.");
        } else {
          calPhRef3 = safeFloat(r3, 9.18f, 1.0f, 13.0f);
          calPhVolt918 = rawVoltsPH; calPhOffset = 0.0f; saveCalibration(); recalculateFromCurrentVolts(true);
          setAlertTextSafe("Cloud Cal: Alkaline pH " + String(calPhRef3, 2) + " saved!");
          queueVoiceAlert("/voice/cal_ok.mp3", "Alkaline P H buffer calibrated.");
        }
      }
      setProbePower(false, false);
    }
  }

  if (pendingCloudBatchAdd) {
    String c = "", cr = ""; int q = 1; unsigned long t = 0;
    bool got = false;
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      c = cbCode; cr = cbCrop; q = cbQty; t = cbTime;
      pendingCloudBatchAdd = false;
      got = true;
      xSemaphoreGive(stateMutex);
    }
    if (got && c.length() > 0 && cr.length() > 0) addCropBatchRecord(c, cr, q, t);
  }

  if (pendingCloudBatchDel >= 0) {
    int bid = pendingCloudBatchDel;
    pendingCloudBatchDel = -1;
    if (bid < MAX_BATCHES) {
      if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        batches[bid].active = false;
        xSemaphoreGive(stateMutex);
      }
      saveBatches();
      setAlertTextSafe("Cloud Sync: Crop batch removed.");
    }
  }

  if (pendingCloudAdmin) {
    String nu, np, nas, nap, ndev;
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      nu = cloudAdmU; np = cloudAdmP; nas = cloudAdmAs; nap = cloudAdmAp; ndev = cloudAdmDev;
      pendingCloudAdmin = false;
      bool apChg = false;
      if (nu.length() > 0) webUser = nu;
      if (np.length() > 0) webPass = np;
      if (nas.length() > 0 && nas != apSSID) { apSSID = nas; apChg = true; }
      if (nap.length() >= 8 && nap != apPASS) { apPASS = nap; apChg = true; }
      if (ndev.length() >= 3) { String _sd = sanitizeDeviceId(ndev); if (_sd != deviceId) { deviceId = _sd; invalidateHistProxyCacheLocked(); } }
      xSemaphoreGive(stateMutex);
      saveSettings();
      if (apChg) startSoftAPSafe();
      setAlertTextSafe("Cloud Sync: Device ID, Admin & AP updated!");
    }
  }

  if (pendingCloudWifi) {
    String ws = "", wp = "";
    bool got = false;
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      ws = cloudWifiSsid; wp = cloudWifiPass;
      if (ws.length() > 0) {
        savedSSID = ws; savedPASS = wp;
        got = true;
      }
      pendingCloudWifi = false;
      xSemaphoreGive(stateMutex);
    }
    if (got) {
      if (xSemaphoreTake(nvsMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        if (prefs.begin("hydro", false)) {
          prefs.putString("wifiSSID", ws);
          prefs.putString("wifiPASS", wp);
          prefs.end();
        }
        xSemaphoreGive(nvsMutex);
      }
      setAlertTextSafe("Cloud Sync: Switching WiFi router to " + ws);
      beginStaConnectNonBlocking(ws, wp);
    }
  }
}

// ===================== 6B-0. OPTIONAL LOW-WATER FLOAT SWITCH SAFETY INTERLOCK (GPIO 4, NC FAIL-SAFE) ========================
void updateFloatSwitchSafety(unsigned long now) {
  // Always read physical GPIO 4 (INPUT_PULLUP) so user can bench-test wiring BEFORE enabling cutoff!
  // NC Fail-Safe wiring: submerged/OK = closed to GND (LOW); low water or broken wire = open (HIGH).
  floatPinLowRaw = (digitalRead(PIN_FLOAT_SW) == HIGH);

  if (!enableFloatSwitch || SIMULATE_SENSORS) {
    floatLowSinceMs = 0;
    floatOkSinceMs = 0;
    if (lowWaterFault) {
      lowWaterFault = false;
      updateReservoirPumpEngine(now);
      setAlertTextSafe("Float Switch Safety disabled/simulated — Low-Water Halt cleared.");
    }
    return;
  }

  if (floatPinLowRaw) {
    floatOkSinceMs = 0;
    if (!lowWaterFault) {
      if (floatLowSinceMs == 0) {
        floatLowSinceMs = now;
      } else if (now - floatLowSinceMs >= FLOAT_DEBOUNCE_LOW_MS) {
        lowWaterFault = true;
        stopDosingAndValve();
        setRelay(PIN_RES_PUMP, stateResPump, false);
        setRelay(PIN_MIST, stateMist, false);
        ovrMistMode = OVR_NONE;
        mistState = MIST_IDLE;
        setStateTextSafe("LOW WATER HALT");
        setAlertTextSafe("⚠️ LOW WATER TANK! Pumps, Valve & Dosing halted — Refill Reservoir!");
        queueCloudEvent("LOW_WATER", "err", "Low-Water Float Switch tripped — pumps & dosing halted", false, false, false, false, true);
        queueVoiceAlert("/voice/low_water.mp3", "Warning. Reservoir water level is critically low. All water pumps and dosing have been stopped. Please refill tank.");
        queueTelegramAlert("🚨 LOW WATER SAFETY HALT:\nReservoir Float Switch (GPIO 4) detected LOW WATER! Reservoir Pump, Mixer, Valve, Misting & Auto Dosing halted to prevent dry-run damage. Refill tank to auto-resume.");
      }
    }
  } else {
    floatLowSinceMs = 0;
    if (lowWaterFault) {
      if (floatOkSinceMs == 0) {
        floatOkSinceMs = now;
      } else if (now - floatOkSinceMs >= FLOAT_DEBOUNCE_OK_MS) {
        lowWaterFault = false;
        floatOkSinceMs = 0;
        updateReservoirPumpEngine(now);
        setAlertTextSafe("✅ Reservoir Water Level Restored — Auto AI Resumed.");
        queueCloudEvent("LOW_WATER", "ok", "Reservoir water level restored — Auto AI resumed");
        queueVoiceAlert("/voice/water_ok.mp3", "Reservoir water level restored. Resuming normal operation.");
        queueTelegramAlert("✅ WATER LEVEL RESTORED:\nReservoir Float Switch is back to NORMAL. Pumps and Auto AI resumed.");
      }
    }
  }
}

// ===================== 6B. RESERVOIR PUMP SCHEDULER & NO-VALVE DIVERTER SYNC ========================
void updateReservoirPumpEngine(unsigned long now) {
  String newStatus = "";

  bool autoTestNeedsFlow = (doserState == VALVE_PRE_DELAY || doserState == TESTING_EC || doserState == EC_TO_PH_PAUSE || doserState == TESTING_PH);
  if (lowWaterFault) {
    if (stateResPump) setRelay(PIN_RES_PUMP, stateResPump, false);
    resPumpRemSec = 0;
    newStatus = "LOW WATER HALT";
  } else if (autoTestNeedsFlow || manualValveOvr) {
    if (!stateResPump) setRelay(PIN_RES_PUMP, stateResPump, true);
    resPumpRemSec = autoTestNeedsFlow ? doserRemSec : 0;
    newStatus = autoTestNeedsFlow ? "TEST FLOW (VALVE DIVERT)" : "MANUAL VALVE FLOW";
  } else if (resPumpForceOff) {
    if (stateResPump) setRelay(PIN_RES_PUMP, stateResPump, false);
    resPumpRemSec = 0;
    newStatus = "MANUAL OFF (OVERRIDE)";
  } else {
    time_t rawNow;
    time(&rawNow);
    bool inContinuousWindow = false;

    if (rawNow > 1600000000) {
      time_t phTime = (time_t)((int64_t)rawNow + PH_TZ_OFFSET_SEC);
      struct tm ti;
      gmtime_r(&phTime, &ti);
      int curMinOfDay = ti.tm_hour * 60 + ti.tm_min;

      if (resContStartMin <= resContEndMin) {
        inContinuousWindow = (curMinOfDay >= resContStartMin && curMinOfDay < resContEndMin);
      } else {
        inContinuousWindow = (curMinOfDay >= resContStartMin || curMinOfDay < resContEndMin);
      }
    }

    if (inContinuousWindow) {
      if (!stateResPump) setRelay(PIN_RES_PUMP, stateResPump, true);
      resCycleIsOnPhase = true;
      resCycleInitialized = true;
      resCycleTimerStart = now;
      resPumpRemSec = 0;
      newStatus = "CONT. ON (" + formatMinOfDay12(resContStartMin) + "-" + formatMinOfDay12(resContEndMin) + ")";
    } else {
      if (!resCycleInitialized) {
        resCycleInitialized = true;
        resCycleTimerStart = now;
        resCycleIsOnPhase = true;
      }

      unsigned long phaseDurSec = (resCycleIsOnPhase ? (unsigned long)max(1, resOnMin) : (unsigned long)max(1, resOffMin)) * 60UL;
      unsigned long elapsedSec = (now - resCycleTimerStart) / 1000UL;

      if (elapsedSec >= phaseDurSec) {
        resCycleIsOnPhase = !resCycleIsOnPhase;
        resCycleTimerStart = now;
        elapsedSec = 0;
        phaseDurSec = (resCycleIsOnPhase ? (unsigned long)max(1, resOnMin) : (unsigned long)max(1, resOffMin)) * 60UL;
      }

      if (stateResPump != resCycleIsOnPhase) {
        setRelay(PIN_RES_PUMP, stateResPump, resCycleIsOnPhase);
      }

      resPumpRemSec = max(0, (int)phaseDurSec - (int)elapsedSec);
      int remMin = (resPumpRemSec + 59) / 60;
      newStatus = resCycleIsOnPhase ? ("AUTO ON (" + String(remMin) + "m left)") : ("AUTO REST (" + String(remMin) + "m left)");
    }
  }

  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(30)) == pdTRUE) {
    resPumpStatusText = newStatus;
    xSemaphoreGive(stateMutex);
  }
}

// ===================== 6C. SEQUENTIAL EC -> 3s PAUSE -> pH + CLIMATE AUTOMATION ENGINE ========================
void runAutomationEngine() {
  unsigned long now = millis();

  if (!isLicensed) {
    stopAllPumps(false);
    setStateTextSafe("LICENSE REQUIRED");
    setAlertTextSafe("Enter License Key for ID: " + getHardwareUid());
    return;
  }

  updateFloatSwitchSafety(now);
  updateReservoirPumpEngine(now);

  unsigned long intervalMs = (unsigned long)max(1, valveIntervalMin) * 60000UL;
  unsigned long sinceLastTest = now - lastHourlyTest;
  nextTestRemMin = (sinceLastTest >= intervalMs) ? 0 : (int)(((intervalMs - sinceLastTest) + 59999UL) / 60000UL);

  bool climateActive = (climateConnected || SIMULATE_SENSORS);

  if (ovrFanMode != OVR_NONE && (now - ovrFanStart >= (unsigned long)fanRunSec * 1000UL)) {
    bool autoWantsFan = climateActive && (currentTemp >= tempFanOn || currentAQI >= 85);
    if (ovrFanMode == OVR_FORCE_ON && !autoWantsFan) setRelay(PIN_FAN, stateFan, false);
    ovrFanMode = OVR_NONE;
  }

  unsigned long mistOvrDur = (ovrMistMode == OVR_FORCE_ON) ? ((unsigned long)mistBurstSec * 1000UL) : ((unsigned long)mistCooldownSec * 1000UL);
  if (ovrMistMode != OVR_NONE && (now - ovrMistStart >= mistOvrDur)) {
    bool autoWantsMist = climateActive && (currentHum >= 2.0f && currentHum <= humMistOn);
    if (ovrMistMode == OVR_FORCE_ON && !autoWantsMist) {
      setRelay(PIN_MIST, stateMist, false);
      mistState = MIST_IDLE;
    }
    ovrMistMode = OVR_NONE;
  }

  if (ovrMixActive && (now - ovrMixStart >= (unsigned long)mixBurstSec * 1000UL)) {
    ovrMixActive = false;
    if (!isDoserLocked()) setRelay(PIN_MIXER, stateMixer, false);
  }

  if (climateActive) {
    // 1) EXHAUST FAN: Editable Temp Hysteresis (Default: ON >= 29.0°C, OFF <= 27.0°C)
    if (ovrFanMode == OVR_NONE) {
      if (currentTemp >= tempFanOn || currentAQI >= 85) {
        if (!stateFan) {
          setRelay(PIN_FAN, stateFan, true);
          String spk = "Greenhouse temperature reached " + String(tempFanOn, 1) + " degrees. Exhaust fan is now on.";
          queueCloudEvent("FAN", "info", "Auto Exhaust Fan ON (" + String(currentTemp, 1) + "C)");
          queueVoiceAlert("/voice/fan_on.mp3", spk.c_str());
          queueTelegramAlert("🪭 EXHAUST FAN ON:\nTemp is " + String(currentTemp, 1) + "°C (Trigger: >= " + String(tempFanOn, 1) + "°C). Fan stops at <= " + String(tempFanOff, 1) + "°C.");
        }
      } else if (currentTemp <= tempFanOff && currentAQI < 75) {
        if (stateFan) {
          setRelay(PIN_FAN, stateFan, false);
          String spk = "Temperature cooled to " + String(tempFanOff, 1) + " degrees. Exhaust fan is now off.";
          queueCloudEvent("FAN", "info", "Auto Exhaust Fan OFF (cooled to " + String(currentTemp, 1) + "C)");
          queueVoiceAlert("/voice/fan_off.mp3", spk.c_str());
          queueTelegramAlert("❄️ EXHAUST FAN OFF:\nTemp cooled to " + String(currentTemp, 1) + "°C (<= " + String(tempFanOff, 1) + "°C).");
        }
      }
    }

    // 2) MISTING PUMP: Editable Dry -> Perfect Humidity (Default: ON <= 35% RH, OFF >= 55% RH)
    if (lowWaterFault) {
      if (stateMist) setRelay(PIN_MIST, stateMist, false);
      mistState = MIST_IDLE;
      ovrMistMode = OVR_NONE;
    } else if (ovrMistMode == OVR_NONE) {
      if (currentHum >= 2.0f && currentHum <= humMistOn) {
        if (!stateMist) {
          setRelay(PIN_MIST, stateMist, true);
          mistState = MIST_SPRAYING;
          String spk = "Air humidity is dry at " + String(currentHum, 0) + " percent. Activating misting pump.";
          queueCloudEvent("MIST", "info", "Auto Misting ON (Dry " + String(currentHum, 0) + "% RH)");
          queueVoiceAlert("/voice/mist_auto.mp3", spk.c_str());
          queueTelegramAlert("💦 HUMIDITY MISTING ON (DRY):\nHumidity dropped to " + String(currentHum, 0) + "% RH (<= " + String(humMistOn, 0) + "%). Misting ON until Perfect (>= " + String(humMistOff, 0) + "%).");
        }
      } else if (currentHum >= humMistOff) {
        if (stateMist) {
          setRelay(PIN_MIST, stateMist, false);
          mistState = MIST_IDLE;
          String spk = "Humidity reached perfect level at " + String(currentHum, 0) + " percent. Misting pump is now off.";
          queueCloudEvent("MIST", "info", "Auto Misting OFF (Reached " + String(currentHum, 0) + "% RH)");
          queueVoiceAlert("/voice/mist_off.mp3", spk.c_str());
          queueTelegramAlert("✅ HUMIDITY PERFECT — MISTING OFF:\nHumidity reached " + String(currentHum, 0) + "% RH (>= " + String(humMistOff, 0) + "%).");
        }
      } else if (currentHum < 2.0f && stateMist) {
        // Failsafe: humidity wire lost while temp still reading -> stop misting to prevent flooding
        setRelay(PIN_MIST, stateMist, false);
        mistState = MIST_IDLE;
        setAlertTextSafe("Failsafe: Humidity reading lost (<2%) — Misting Pump turned OFF.");
      }
    }
  } else {
    // Failsafe: if climate transmitter disconnects while auto fan/mist is running, shut them OFF safely
    if (ovrFanMode == OVR_NONE && stateFan) {
      setRelay(PIN_FAN, stateFan, false);
      setAlertTextSafe("Failsafe: Climate sensor disconnected — Exhaust Fan turned OFF.");
    }
    if (ovrMistMode == OVR_NONE && stateMist) {
      setRelay(PIN_MIST, stateMist, false);
      mistState = MIST_IDLE;
      setAlertTextSafe("Failsafe: Climate sensor disconnected — Misting Pump turned OFF.");
    }
  }

  // Hardware Float Switch Low-Water Fault: keep Exhaust Fan climate protection active, halt ALL water dosing/valve/testing!
  if (lowWaterFault) {
    if (valveSessionActive || manualValveOvr || doserState != DOSER_IDLE || stateValve || stateMixer || stateNutA || stateNutB || statePhUp || statePhDown) {
      stopDosingAndValve();
    }
    if (stateResPump) setRelay(PIN_RES_PUMP, stateResPump, false);
    if (stateMist) { setRelay(PIN_MIST, stateMist, false); mistState = MIST_IDLE; }
    setStateTextSafe("LOW WATER HALT");
    return;
  }

  switch (doserState) {
    case DOSER_IDLE: {
      doserRemSec = 0;
      if (!manualValveOvr && stateValve) setRelay(PIN_VALVE, stateValve, false);
      if (!manualValveOvr && (ecProbeActive || phProbeActive)) setProbePower(false, false);
      if (!manualValveOvr) manualValveRemSec = 0;

      if (!ads1Connected && !climateConnected && !SIMULATE_SENSORS) {
        setStateTextSafe("NO SENSORS");
        break;
      }

      if (manualValveOvr) {
        unsigned long mvElapsed = (now - manualValveStartMs) / 1000UL;
        unsigned long mvMaxSec = (unsigned long)constrain(manualValveMaxMin, 1, 30) * 60UL;
        if (mvElapsed >= mvMaxSec) {
          // Coil Overheat Auto-Shutoff Protection: prevent 12V solenoid valve burnout if forgotten ON!
          manualValveOvr = false;
          manualValveRemSec = 0;
          setRelay(PIN_VALVE, stateValve, false);
          setProbePower(false, false);
          updateReservoirPumpEngine(now);
          setStateTextSafe("VALVE AUTO-OFF");
          setAlertTextSafe("🛡️ Solenoid Valve Auto-OFF (" + String(manualValveMaxMin) + "m Coil Protection).");
          queueCloudEvent("VALVE", "warn", "Manual Valve Auto-OFF (" + String(manualValveMaxMin) + "m coil protection)");
          queueVoiceAlert("/voice/valve_off.mp3", "Solenoid valve automatically turned off to protect coil from overheating.");
          queueTelegramAlert("🛡️ SOLENOID VALVE AUTO-OFF:\nManual Valve reached " + String(manualValveMaxMin) + "-minute coil overheat limit and turned OFF automatically.");
        } else {
          manualValveRemSec = (int)(mvMaxSec - mvElapsed);
          if (mvElapsed < (unsigned long)valveDelaySec) {
            if (ecProbeActive || phProbeActive) setProbePower(false, false);
            setStateTextSafe("VALVE FILL (" + String((int)valveDelaySec - (int)mvElapsed) + "s)");
          } else {
            if (!ecProbeActive || !phProbeActive) {
              setProbePower(true, true);
              forceSensorRefresh = true;
              setAlertTextSafe("Solenoid Valve: Test Box Filled — Probes Active (Auto-OFF in " + String((manualValveRemSec + 59) / 60) + "m).");
            }
            int rm = manualValveRemSec / 60;
            int rs = manualValveRemSec % 60;
            char vBuf[24];
            snprintf(vBuf, sizeof(vBuf), "VALVE ON (%dm%02ds)", rm, rs);
            setStateTextSafe(String(vBuf));
          }
        }
      }
      else if (resPumpForceOff) setStateTextSafe("RES PUMP OFF");
      else setStateTextSafe(SIMULATE_SENSORS ? ("SIM • TEST IN " + String(nextTestRemMin) + "m") : ("NEXT TEST: " + String(nextTestRemMin) + "m"));

      if (!(ads1Connected || SIMULATE_SENSORS)) break;

      bool hourlyDue = !resPumpForceOff && (sinceLastTest >= intervalMs) && (enableAutoEC || enableAutoPH);
      if (manualTestRequested || hourlyDue) {
        manualTestRequested = false;
        manualValveOvr = false;
        manualValveRemSec = 0;
        ovrMixActive = false;
        setRelay(PIN_MIXER, stateMixer, false);
        valveSessionActive = true;
        sessionHadValidEC = false;
        currentTestPhase = PHASE_EC;   // Always start with EC first!
        ecDoseCycleCount = 0;
        phDoseCycleCount = 0;

        setProbePower(false, false);
        setRelay(PIN_VALVE, stateValve, true);
        if (!stateResPump) setRelay(PIN_RES_PUMP, stateResPump, true);
        doserState = VALVE_PRE_DELAY;
        doserTimerStart = now;
        updateReservoirPumpEngine(now);
        queueVoiceAlert("/voice/valve_divert.mp3", "The valve is on. Diverting water to the test box.");
        setAlertTextSafe("NO Valve ON (Test Box): Waiting " + String(valveDelaySec) + "s before EC Test (pH OFF)...");
      }
      break;
    }

    case VALVE_PRE_DELAY: {
      if (!stateValve) setRelay(PIN_VALVE, stateValve, true);
      setProbePower(false, false);
      int elapsed = (now - doserTimerStart) / 1000UL;
      doserRemSec = max(0, valveDelaySec - elapsed);
      setStateTextSafe(currentTestPhase == PHASE_EC ? ("EC DELAY (" + String(doserRemSec) + "s)") : ("pH DELAY (" + String(doserRemSec) + "s)"));

      if (elapsed >= valveDelaySec) {
        testSampleTaken = false;
        if (currentTestPhase == PHASE_EC) {
          testSumEC = 0.0f; testSampleCountEC = 0;
          setProbePower(true, false);  // EC ON, pH OFF
          doserState = TESTING_EC;
          doserTimerStart = now;
          queueVoiceAlert("/voice/test_ec.mp3", "The valve is on and E C is now testing.");
          setAlertTextSafe("Testing EC ONLY in Test Box for " + String(valveTestSec) + "s (pH OFF)...");
        } else {
          testSumPH = 0.0f; testSampleCountPH = 0;
          setProbePower(false, true);  // pH ON, EC OFF
          doserState = TESTING_PH;
          doserTimerStart = now;
          queueVoiceAlert("/voice/test_ph.mp3", "The valve is on and P H is now testing.");
          setAlertTextSafe("Testing pH ONLY in Test Box for " + String(valveTestSec) + "s (EC OFF)...");
        }
      }
      break;
    }

    // ---------- PHASE 1: EC TESTING & REPEAT NUT A -> MIX -> NUT B -> MIX ----------
    case TESTING_EC: {
      if (!stateValve) setRelay(PIN_VALVE, stateValve, true);
      if (!ecProbeActive || phProbeActive) setProbePower(true, false);

      int elapsed = (now - doserTimerStart) / 1000UL;
      doserRemSec = max(0, valveTestSec - elapsed);
      setStateTextSafe("TESTING EC (" + String(doserRemSec) + "s)");

      if (!testSampleTaken || (now - lastTestSampleMs >= 1000UL)) {
        testSampleTaken = true;
        lastTestSampleMs = now;
        readAllSensors(true);
        if ((rawVoltsEC > 0.02f || SIMULATE_SENSORS) && currentEC > 0.01f) {
          testSumEC += currentEC;
          testSampleCountEC++;
        }
      }

      if (elapsed >= valveTestSec) {
        if (testSampleCountEC > 0) {
          currentEC = testSumEC / testSampleCountEC;
          hasValidValveReading = true;
          sessionHadValidEC = true;
        }

        // Turn OFF EC probe immediately after sampling
        setProbePower(false, false);

        int curPPM = (int)(currentEC * PPM_MULTIPLIER + 0.5f);
        bool needEC = (testSampleCountEC > 0) && enableAutoEC && (currentEC > 0.05f && currentEC < targetECMin);

        if (needEC && ecDoseCycleCount < maxDoseCycles) {
          setRelay(PIN_VALVE, stateValve, false);
          ecDoseCycleCount++;
          firstNutIsA = true;
          setRelay(PIN_NUT_A, stateNutA, true);
          doserState = DOSING_FIRST_NUT;
          doserTimerStart = now;
          queueCloudEvent("DOSE_EC", "warn", "Auto Nut A/B Cycle " + String(ecDoseCycleCount) + "/" + String(maxDoseCycles) + " (EC " + String(currentEC, 2) + ", " + String(doseBurstSec) + "s)", true);
          queueVoiceAlert("/voice/ec_low.mp3", "Your water is low in nutrients. Dosing Nutrient A now.");
          queueTelegramAlert("⚡ AUTO EC DOSE [Cycle " + String(ecDoseCycleCount) + "/" + String(maxDoseCycles) + "]:\nEC is " + String(currentEC, 2) + " EC (" + String(curPPM) + " PPM). Dosing Nut A (" + String(doseBurstSec) + "s) -> " + String(mixBurstSec) + "s Mix -> Nut B.");
        } else {
          if (testSampleCountEC == 0) {
            setAlertTextSafe("EC Probe returned no reading (0.00V). Check probe/water flow -> Switching to pH test in " + String(PROBE_SWITCH_DELAY_SEC) + "s...");
          } else if (needEC && ecDoseCycleCount >= maxDoseCycles) {
            queueCloudEvent("TEST_WARN", "warn", "EC safety limit reached (" + String(maxDoseCycles) + " cycles) — EC " + String(currentEC, 2));
            queueVoiceAlert("/voice/ec_limit.mp3", "Warning. Maximum nutrient dosing limit reached. Switching to P H test in three seconds.");
            queueTelegramAlert("⚠️ EC SAFETY LIMIT (" + String(maxDoseCycles) + " Cycles):\nTarget EC not reached (" + String(currentEC, 2) + " EC | " + String(curPPM) + " PPM). Check Nut A/B tanks. Switching to pH test in " + String(PROBE_SWITCH_DELAY_SEC) + "s.");
          } else if (currentEC > targetECMax) {
            queueTelegramAlert("⚠️ HIGH EC DETECTED:\nEC is " + String(currentEC, 2) + " EC (" + String(curPPM) + " PPM, Max: " + String(targetECMax, 2) + "). Dilute with fresh water. Switching to pH test in " + String(PROBE_SWITCH_DELAY_SEC) + "s.");
          } else {
            queueVoiceAlert("/voice/ec_ok.mp3", "E C target reached. Turning off E C sensor. P H testing starts in three seconds.");
            setAlertTextSafe("EC OK (" + String(currentEC, 2) + " EC / " + String(curPPM) + " PPM). EC OFF -> Starting pH test in " + String(PROBE_SWITCH_DELAY_SEC) + "s...");
          }
          currentTestPhase = PHASE_PH;
          doserState = EC_TO_PH_PAUSE;
          doserTimerStart = now;
        }
      }
      break;
    }

    // ---------- 3-SECOND ISOLATION PAUSE (EC OFF -> WAIT 3s -> pH ON) ----------
    case EC_TO_PH_PAUSE: {
      if (!stateValve) setRelay(PIN_VALVE, stateValve, true);
      setProbePower(false, false);
      unsigned long elapsedMs = now - doserTimerStart;
      unsigned long pauseMs = (unsigned long)PROBE_SWITCH_DELAY_SEC * 1000UL;
      doserRemSec = (elapsedMs >= pauseMs) ? 0 : (int)(((pauseMs - elapsedMs) + 999UL) / 1000UL);
      setStateTextSafe("EC OFF • pH IN " + String(doserRemSec) + "s");

      if (elapsedMs >= pauseMs) {
        testSumPH = 0.0f; testSampleCountPH = 0;
        testSampleTaken = false;
        setProbePower(false, true);  // pH ON, EC OFF
        doserState = TESTING_PH;
        doserTimerStart = now;
        queueVoiceAlert("/voice/test_ph.mp3", "The valve is on and P H is now testing.");
        setAlertTextSafe("Testing pH ONLY in Test Box for " + String(valveTestSec) + "s (EC OFF)...");
      }
      break;
    }

    // ---------- PHASE 2: pH TESTING & REPEAT pH UP/DOWN -> MIX ----------
    case TESTING_PH: {
      if (!stateValve) setRelay(PIN_VALVE, stateValve, true);
      if (ecProbeActive || !phProbeActive) setProbePower(false, true);

      int elapsed = (now - doserTimerStart) / 1000UL;
      doserRemSec = max(0, valveTestSec - elapsed);
      setStateTextSafe("TESTING pH (" + String(doserRemSec) + "s)");

      if (!testSampleTaken || (now - lastTestSampleMs >= 1000UL)) {
        testSampleTaken = true;
        lastTestSampleMs = now;
        readAllSensors(true);
        if ((rawVoltsPH > 0.05f || SIMULATE_SENSORS) && currentPH > 0.10f) {
          testSumPH += currentPH;
          testSampleCountPH++;
        }
      }

      if (elapsed >= valveTestSec) {
        if (testSampleCountPH > 0) {
          currentPH = testSumPH / testSampleCountPH;
          hasValidValveReading = true;
        }

        setProbePower(false, false);

        int curPPM = (int)(currentEC * PPM_MULTIPLIER + 0.5f);
        bool needPhUp   = (testSampleCountPH > 0) && enableAutoPH && (phUpBurstSec > 0) && (currentPH > 0.50f && currentPH < targetPHMin);
        bool needPhDown = (testSampleCountPH > 0) && enableAutoPH && (phDownBurstSec > 0) && (currentPH > 0.50f && currentPH > targetPHMax);

        if ((needPhUp || needPhDown) && phDoseCycleCount < maxDoseCycles) {
          setRelay(PIN_VALVE, stateValve, false);
          phDoseCycleCount++;
          if (needPhUp) {
            setRelay(PIN_PH_UP, statePhUp, true);
            doserState = DOSING_PH_UP;
            doserTimerStart = now;
            queueCloudEvent("DOSE_PHU", "warn", "Auto pH UP Cycle " + String(phDoseCycleCount) + "/" + String(maxDoseCycles) + " (pH " + String(currentPH, 2) + ", " + String(phUpBurstSec) + "s)", false, true);
            queueVoiceAlert("/voice/ph_low.mp3", "Your water is low in P H. Dosing P H Up now.");
            queueTelegramAlert("⬆️ AUTO pH UP [Cycle " + String(phDoseCycleCount) + "/" + String(maxDoseCycles) + "]:\npH is " + String(currentPH, 2) + ". Dosing pH UP (" + String(phUpBurstSec) + "s) + Mix.");
          } else {
            setRelay(PIN_PH_DOWN, statePhDown, true);
            doserState = DOSING_PH_DOWN;
            doserTimerStart = now;
            queueCloudEvent("DOSE_PHD", "warn", "Auto pH DOWN Cycle " + String(phDoseCycleCount) + "/" + String(maxDoseCycles) + " (pH " + String(currentPH, 2) + ", " + String(phDownBurstSec) + "s)", false, false, true);
            queueVoiceAlert("/voice/ph_high.mp3", "Your water is high in P H. Dosing P H Down now.");
            queueTelegramAlert("⬇️ AUTO pH DOWN [Cycle " + String(phDoseCycleCount) + "/" + String(maxDoseCycles) + "]:\npH is " + String(currentPH, 2) + ". Dosing pH DOWN (" + String(phDownBurstSec) + "s) + Mix.");
          }
        } else {
          setRelay(PIN_VALVE, stateValve, false);
          valveSessionActive = false;
          lastHourlyTest = now;
          doserState = DOSER_IDLE;
          updateReservoirPumpEngine(now);

          if ((needPhUp || needPhDown) && phDoseCycleCount >= maxDoseCycles) {
            queueVoiceAlert("/voice/ph_limit.mp3", "Warning. Maximum P H dosing cycles reached. Closing solenoid valve.");
            queueTelegramAlert("⚠️ pH SAFETY LIMIT (" + String(maxDoseCycles) + " Cycles):\nTarget pH not reached (pH: " + String(currentPH, 2) + " | EC: " + String(currentEC, 2) + " EC). Check pH tanks & probe. Main Supply Open.");
          } else if (testSampleCountPH == 0 || !sessionHadValidEC) {
            setAlertTextSafe("Test Finished (Missing Probe Reading: EC=" + String(currentEC, 2) + " | pH=" + String(currentPH, 2) + "). Check probes & flow. Main Open.");
          } else {
            bool allOpt = (currentEC >= targetECMin && currentEC <= targetECMax && currentPH >= targetPHMin && currentPH <= targetPHMax);
            if (allOpt) {
              queueVoiceAlert("/voice/test_done.mp3", "Water test complete. Your E C and P H levels are optimal. Closing solenoid valve.");
              String doneMsg = "✅ SEQUENTIAL TEST COMPLETE (TARGET REACHED):\n• EC/TDS: " + String(currentEC, 2) + " EC (" + String(curPPM) + " PPM)\n• pH: " + String(currentPH, 2) + "\n• NO Valve OFF (Main Supply Open). Next test in " + String(valveIntervalMin) + "m.";
              if (ecDoseCycleCount > 0 || phDoseCycleCount > 0) queueTelegramAlert(doneMsg);
              else setAlertTextSafe("Hourly Test OK (EC: " + String(currentEC, 2) + " / " + String(curPPM) + " PPM | pH: " + String(currentPH, 2) + "). Main Open.");
            } else {
              queueVoiceAlert("/voice/valve_off.mp3", "Water test complete. Closing solenoid valve.");
              String warnNote = (currentEC > targetECMax) ? "EC HIGH - DILUTE WITH FRESH WATER" : "OUT OF TARGET RANGE";
              String warnMsg = "⚠️ SEQUENTIAL TEST COMPLETE (" + warnNote + "):\n• EC/TDS: " + String(currentEC, 2) + " EC (" + String(curPPM) + " PPM)\n• pH: " + String(currentPH, 2) + "\n• NO Valve OFF (Main Supply Open). Next test in " + String(valveIntervalMin) + "m.";
              if (ecDoseCycleCount > 0 || phDoseCycleCount > 0 || currentEC > targetECMax) queueTelegramAlert(warnMsg);
              else setAlertTextSafe("Test Finished (" + warnNote + ": EC " + String(currentEC, 2) + " / " + String(curPPM) + " PPM | pH " + String(currentPH, 2) + "). Main Open.");
            }
          }
          bool _testOpt = (testSampleCountPH > 0 && sessionHadValidEC && currentEC >= targetECMin && currentEC <= targetECMax && currentPH >= targetPHMin && currentPH <= targetPHMax);
          String _tMsg = String(_testOpt ? "Test OK: " : "Test Alert: ") + "pH " + String(currentPH, 2) + " | EC " + String(currentEC, 2) + " (" + String(curPPM) + " PPM)";
          if (ecDoseCycleCount > 0 || phDoseCycleCount > 0) _tMsg += " [ECx" + String(ecDoseCycleCount) + " pHx" + String(phDoseCycleCount) + "]";
          queueCloudEvent(_testOpt ? "TEST_OK" : "TEST_WARN", _testOpt ? "ok" : "warn", _tMsg, false, false, false, true);
          if (!SIMULATE_SENSORS) pendingCloudTestLog = true;
          ecDoseCycleCount = 0;
          phDoseCycleCount = 0;
          currentTestPhase = PHASE_EC;
        }
      }
      break;
    }

    case DOSING_FIRST_NUT: {
      int elapsed = (now - doserTimerStart) / 1000UL;
      doserRemSec = max(0, doseBurstSec - elapsed);
      setStateTextSafe(firstNutIsA ? ("DOSING NUT A (" + String(doserRemSec) + "s)") : ("DOSING NUT B (" + String(doserRemSec) + "s)"));
      if (now - doserTimerStart >= (unsigned long)doseBurstSec * 1000UL) {
        if (firstNutIsA) setRelay(PIN_NUT_A, stateNutA, false);
        else setRelay(PIN_NUT_B, stateNutB, false);
        setRelay(PIN_MIXER, stateMixer, true);
        doserState = MIXING_FIRST_NUT; doserTimerStart = now;
        queueVoiceAlert("/voice/mixing.mp3", "Mixing the reservoir.");
      }
      break;
    }

    case MIXING_FIRST_NUT: {
      int elapsed = (now - doserTimerStart) / 1000UL;
      doserRemSec = max(0, mixBurstSec - elapsed);
      int pct = constrain((elapsed * 100) / max(1, mixBurstSec), 0, 100);
      setStateTextSafe("MIXING 1/2 (" + String(pct) + "%)");
      if (elapsed >= mixBurstSec) {
        setRelay(PIN_MIXER, stateMixer, false);
        if (firstNutIsA) {
          setRelay(PIN_NUT_B, stateNutB, true);
          queueVoiceAlert("/voice/dose_nutb.mp3", "Mixing complete. Now dosing Nutrient B.");
        } else {
          setRelay(PIN_NUT_A, stateNutA, true);
          queueVoiceAlert("/voice/dose_nuta.mp3", "Mixing complete. Now dosing Nutrient A.");
        }
        doserState = DOSING_SECOND_NUT; doserTimerStart = now;
      }
      break;
    }

    case DOSING_SECOND_NUT: {
      int elapsed = (now - doserTimerStart) / 1000UL;
      doserRemSec = max(0, doseBurstSec - elapsed);
      setStateTextSafe(firstNutIsA ? ("AUTO NUT B (" + String(doserRemSec) + "s)") : ("AUTO NUT A (" + String(doserRemSec) + "s)"));
      if (now - doserTimerStart >= (unsigned long)doseBurstSec * 1000UL) {
        setRelay(PIN_NUT_A, stateNutA, false);
        setRelay(PIN_NUT_B, stateNutB, false);
        setRelay(PIN_MIXER, stateMixer, true);
        doserState = MIXING_SECOND_NUT; doserTimerStart = now;
        queueVoiceAlert("/voice/mixing.mp3", "Mixing the reservoir.");
      }
      break;
    }

    case MIXING_SECOND_NUT:
    case MIXING_PH: {
      int elapsed = (now - doserTimerStart) / 1000UL;
      doserRemSec = max(0, mixBurstSec - elapsed);
      int pct = constrain((elapsed * 100) / max(1, mixBurstSec), 0, 100);
      setStateTextSafe("FINAL MIX (" + String(pct) + "%)");
      if (elapsed >= mixBurstSec) {
        setRelay(PIN_MIXER, stateMixer, false);
        if (valveSessionActive) {
          setRelay(PIN_VALVE, stateValve, true);
          if (!stateResPump) setRelay(PIN_RES_PUMP, stateResPump, true);
          doserState = VALVE_PRE_DELAY;
          doserTimerStart = now;
          updateReservoirPumpEngine(now);
          if (currentTestPhase == PHASE_EC) {
            queueVoiceAlert("/voice/retest_ec.mp3", "Mixing complete. Diverting water to retest E C.");
            setAlertTextSafe("Mixing done! Diverting to Test Box & re-testing EC in " + String(valveDelaySec) + "s...");
          } else {
            queueVoiceAlert("/voice/retest_ph.mp3", "Mixing complete. Diverting water to retest P H.");
            setAlertTextSafe("Mixing done! Diverting to Test Box & re-testing pH in " + String(valveDelaySec) + "s...");
          }
        } else {
          doserState = WAITING_LOCKOUT;
          doserTimerStart = now;
          queueVoiceAlert("/voice/mix_done.mp3", "Manual dosing and mixing complete.");
          setAlertTextSafe("Manual Dosing & Mixing Complete! Stabilizing for " + String(testDelayMin) + "m.");
        }
      }
      break;
    }

    case DOSING_PH_UP: {
      int elapsed = (now - doserTimerStart) / 1000UL;
      doserRemSec = max(0, phUpBurstSec - elapsed);
      setStateTextSafe("DOSING pH UP (" + String(doserRemSec) + "s)");
      if (now - doserTimerStart >= (unsigned long)phUpBurstSec * 1000UL) {
        setRelay(PIN_PH_UP, statePhUp, false); setRelay(PIN_MIXER, stateMixer, true);
        doserState = MIXING_PH; doserTimerStart = now;
        queueVoiceAlert("/voice/mixing.mp3", "Mixing the reservoir.");
      }
      break;
    }

    case DOSING_PH_DOWN: {
      int elapsed = (now - doserTimerStart) / 1000UL;
      doserRemSec = max(0, phDownBurstSec - elapsed);
      setStateTextSafe("DOSING pH DN (" + String(doserRemSec) + "s)");
      if (now - doserTimerStart >= (unsigned long)phDownBurstSec * 1000UL) {
        setRelay(PIN_PH_DOWN, statePhDown, false); setRelay(PIN_MIXER, stateMixer, true);
        doserState = MIXING_PH; doserTimerStart = now;
        queueVoiceAlert("/voice/mixing.mp3", "Mixing the reservoir.");
      }
      break;
    }

    case WAITING_LOCKOUT: {
      unsigned long waitElapsed = (now - doserTimerStart) / 1000UL;
      unsigned long totalWaitSec = (unsigned long)testDelayMin * 60UL;
      doserRemSec = max(0, (int)totalWaitSec - (int)waitElapsed);
      if (doserRemSec >= 60) setStateTextSafe("STABILIZING (" + String((doserRemSec + 59) / 60) + "m)");
      else setStateTextSafe("STABILIZING (" + String(doserRemSec) + "s)");
      if (waitElapsed >= totalWaitSec) doserState = DOSER_IDLE;
      break;
    }
  }
}

// ===================== 7. CORE 0 BACKGROUND CLOUD & TELEGRAM TASK ========================
void cloudTaskLoop(void * parameter) {
  const unsigned long SYNC_INTERVAL_MS = 5000UL;
  unsigned long lastCloudSyncMs = 0;
  bool firstCloudSyncDone = false;
  ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(3500));

  for (;;) {
    if (otaInProgress || voiceUploading) {
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    if (!isLicensed) {
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));
      continue;
    }

    // Milestones, daily rollup sampling, and NVS persistence ALL run even while 100% offline
    checkBatchMilestones();
    tickDailyRollupSampler();
    if (pendingSaveRollup) {
      pendingSaveRollup = false;
      saveDailyRollup();
    }

    // Strict offline guard: skip all HTTP/TLS sockets when router is not connected
    if (!hasValidWifiSta()) {
      if (histReqPending && xSemaphoreTake(stateMutex, pdMS_TO_TICKS(30)) == pdTRUE) {
        histReqPending = false;
        xSemaphoreGive(stateMutex);
      }
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2500));
      continue;
    }

    // Service local UI /api/history proxy immediately (<5ms wakeup via xTaskNotifyGive)
    if (histReqPending && !otaInProgress && !voiceUploading && hasValidWifiSta()) {
      serviceHistoryProxyRequest();
    }

    unsigned long nowMs = millis();
    if (!firstCloudSyncDone || (nowMs - lastCloudSyncMs >= SYNC_INTERVAL_MS)) {
      for (int k = 0; k < TG_QUEUE_SIZE; k++) {
        String msgToSend = "";
        if (xSemaphoreTake(tgMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
          if (tgQueueCount > 0) {
            msgToSend = tgQueue[tgQueueHead];
            tgQueue[tgQueueHead] = "";
            tgQueueHead = (tgQueueHead + 1) % TG_QUEUE_SIZE;
            tgQueueCount--;
          }
          xSemaphoreGive(tgMutex);
        }
        if (msgToSend.length() == 0) break;
        if (otaInProgress || voiceUploading || !hasValidWifiSta()) {
          queueTelegramRaw(msgToSend);
          break;
        }
        sendTelegramAlertNow(msgToSend);
      }

      if (pendingTgReport && !otaInProgress && !voiceUploading && hasValidWifiSta()) {
        pendingTgReport = false;
        sendTelegramAlertNow(generateAIStatusReport());
      }

      if (!otaInProgress && !voiceUploading && hasValidWifiSta()) checkTelegramMessages();
      if (!otaInProgress && !voiceUploading && hasValidWifiSta()) syncWithCloud();

      lastCloudSyncMs = millis();
      firstCloudSyncDone = true;

      // Catch any /api/history tap that arrived during the sync cycle
      if (histReqPending && !otaInProgress && !voiceUploading && hasValidWifiSta()) {
        serviceHistoryProxyRequest();
      }
    }

    if (!histReqPending) {
      unsigned long elapsed = millis() - lastCloudSyncMs;
      unsigned long waitMs = (elapsed >= SYNC_INTERVAL_MS) ? 50UL : (SYNC_INTERVAL_MS - elapsed);
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(waitMs));
    }
  }
}
// ===================== END OF PART 4 OF 7 =====================
   // ===================== START OF PART 5 OF 7 =====================
// ===================== 8. EXACT v11.1 COMMERCIAL UI + DIGITAL CLIMATE GAUGES + EDITABLE FAN/MIST ==================
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0, viewport-fit=cover">
<meta name="theme-color" content="#020c06">
<title>SmartHydro Pro v11.3.1 S3 | Commercial Hydroponic Telemetry</title>
<style>
:root{--bg-deep:#020c06;--neon-green:#10b981;--neon-bright:#22c55e;--neon-lime:#4ade80;--neon-cyan:#06b6d4;--neon-amber:#f59e0b;--neon-purple:#a855f7;--neon-red:#ef4444;--text-main:#f8fafc;--text-sub:#cbd5e1;--text-muted:#94a3b8;--border-glass:rgba(52,211,153,.38);--radius-xl:22px;--radius-lg:18px;--safe-bottom:env(safe-area-inset-bottom,0px)}
*,*::before,*::after{box-sizing:border-box;margin:0;padding:0;-webkit-tap-highlight-color:transparent}
html{font-size:16px;scroll-behavior:smooth;-webkit-text-size-adjust:100%}
body{font-family:'Inter',-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;background-color:var(--bg-deep);background-image:radial-gradient(circle at 10% 10%,rgba(34,197,94,.22) 0%,transparent 40%),radial-gradient(circle at 90% 15%,rgba(6,182,212,.16) 0%,transparent 42%),linear-gradient(180deg,#020e07 0%,#051c10 52%,#020904 100%);background-attachment:fixed;color:var(--text-main);min-height:100vh;min-height:100dvh;padding:12px 14px calc(88px + var(--safe-bottom)) 14px;overflow-x:hidden;line-height:1.45}
.tnum{font-variant-numeric:tabular-nums;font-feature-settings:"tnum" 1}
.wrap{width:100%;max-width:540px;margin:0 auto}
@media(min-width:768px){body{padding:20px 28px calc(98px + var(--safe-bottom)) 28px}.wrap{max-width:960px}}
@media(min-width:1120px){.wrap{max-width:1100px}}
#toastBox{position:fixed;top:16px;left:50%;transform:translateX(-50%);z-index:10000;display:flex;flex-direction:column;gap:8px;width:calc(100% - 28px);max-width:420px;pointer-events:none}
.toast{pointer-events:auto;padding:12px 16px;border-radius:14px;background:rgba(6,34,21,.96);border:1.5px solid #4ade80;color:#f8fafc;font-size:.82rem;font-weight:700;box-shadow:0 10px 28px rgba(0,0,0,.65);backdrop-filter:blur(14px)}
.toast.warn{border-color:#fbbf24;background:rgba(42,24,6,.96)}
.toast.err{border-color:#f87171;background:rgba(48,12,12,.96)}
.top-bar{display:flex;justify-content:space-between;align-items:center;gap:12px;padding:4px 2px 12px 2px}
.brand-row{display:flex;align-items:center;gap:12px;min-width:0}
.leaf-logo{width:44px;height:44px;border-radius:14px;background:radial-gradient(circle at 30% 30%,rgba(34,197,94,.38),rgba(5,46,22,.94));border:1.5px solid rgba(74,222,128,.65);box-shadow:0 0 18px rgba(34,197,94,.4);display:flex;align-items:center;justify-content:center;flex-shrink:0}
.brand-title{min-width:0}
.brand-title h1{font-size:clamp(1.12rem,3.5vw,1.38rem);font-weight:800;letter-spacing:-.02em;color:#fff;line-height:1.15;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.brand-title p{font-size:.75rem;color:#a7f3d0;font-weight:500;opacity:.9;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.top-icons{display:flex;align-items:center;gap:8px;flex-shrink:0}
.icon-btn{position:relative;width:42px;height:42px;border-radius:50%;background:rgba(14,38,25,.88);border:1.2px solid rgba(52,211,153,.42);display:flex;align-items:center;justify-content:center;color:#f8fafc;cursor:pointer}
.icon-btn.muted{border-color:rgba(248,113,113,.65);color:#fca5a5}
.notif-badge{position:absolute;top:-3px;right:-3px;background:#10b981;color:#022c22;font-size:.62rem;font-weight:800;min-width:18px;height:18px;padding:0 4px;border-radius:999px;display:flex;align-items:center;justify-content:center;border:1.5px solid #020c06}
.notif-badge.warn{background:#ef4444;color:#fff}
.avatar-circle{width:42px;height:42px;border-radius:50%;background:radial-gradient(circle at 35% 30%,#4ade80 0%,#059669 100%);border:1.5px solid #86efac;display:flex;align-items:center;justify-content:center;cursor:pointer}
.pills-row{display:flex;flex-wrap:wrap;justify-content:space-between;align-items:center;gap:8px;margin-bottom:14px}
.conn-pill{display:inline-flex;align-items:center;gap:7px;padding:6px 13px;border-radius:999px;background:rgba(8,52,33,.78);border:1px solid rgba(52,211,153,.52);color:#d1fae5;font-size:.74rem;font-weight:700;max-width:100%}
.pulse-dot{width:8px;height:8px;border-radius:50%;background:#4ade80;color:#4ade80;box-shadow:0 0 8px #4ade80;flex-shrink:0}
.state-pill{display:inline-flex;align-items:center;gap:6px;padding:6px 14px;border-radius:999px;background:linear-gradient(90deg,rgba(6,78,59,.92),rgba(20,83,45,.95));border:1px solid #4ade80;color:#fff;font-size:.73rem;font-weight:800;cursor:pointer}
.hero-banner{position:relative;border-radius:var(--radius-xl);padding:16px 18px;margin-bottom:14px;background:linear-gradient(105deg,rgba(3,28,15,.96) 0%,rgba(6,52,28,.88) 55%,rgba(16,185,129,.28) 100%);border:1.5px solid rgba(74,222,128,.62);box-shadow:0 10px 26px rgba(0,0,0,.55);display:flex;justify-content:space-between;align-items:center;gap:14px;overflow:hidden}
.hero-banner.warn{background:linear-gradient(105deg,rgba(38,22,5,.96) 0%,rgba(68,38,8,.88) 55%,rgba(245,158,11,.26) 100%);border-color:rgba(251,191,36,.7)}
.hero-art{position:absolute;right:0;top:0;bottom:0;width:55%;pointer-events:none;opacity:.38;z-index:1}
.hero-left{display:flex;align-items:center;gap:13px;z-index:2;min-width:0;flex:1}
.hero-icon{width:44px;height:44px;border-radius:13px;background:rgba(34,197,94,.2);border:1px solid rgba(74,222,128,.55);display:flex;align-items:center;justify-content:center;flex-shrink:0}
.hero-banner.warn .hero-icon{background:rgba(245,158,11,.22);border-color:rgba(251,191,36,.65)}
.hero-text{min-width:0}
.hero-text h2{font-size:clamp(.9rem,2.5vw,1.05rem);font-weight:800;line-height:1.25;color:#fff}
.hero-text p{font-size:.75rem;color:#bbf7d0;margin-top:3px;font-weight:600;display:-webkit-box;-webkit-line-clamp:2;-webkit-box-orient:vertical;overflow:hidden}
.hero-banner.warn .hero-text p{color:#fde68a}
.hero-check{width:36px;height:36px;border-radius:50%;background:radial-gradient(circle,#4ade80 0%,#16a34a 100%);display:flex;align-items:center;justify-content:center;flex-shrink:0;z-index:2;border:2px solid #dcfce7}
.hero-banner.warn .hero-check{background:radial-gradient(circle,#fbbf24 0%,#d97706 100%);border-color:#fef3c7}
.telemetry-grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:11px;margin-bottom:14px}
@media(min-width:860px){.telemetry-grid{grid-template-columns:repeat(4,minmax(0,1fr));gap:14px}}
@media(max-width:350px){.telemetry-grid{grid-template-columns:1fr}}
.t-card{position:relative;border-radius:var(--radius-lg);padding:13px 13px 11px 13px;backdrop-filter:blur(12px);display:flex;flex-direction:column;justify-content:space-between;gap:8px;overflow:hidden}
.t-card.cyan{background:linear-gradient(145deg,rgba(8,36,50,.90) 0%,rgba(6,55,76,.56) 100%);border:1.5px solid rgba(34,211,238,.62)}
.t-card.green{background:linear-gradient(145deg,rgba(7,40,23,.90) 0%,rgba(16,80,44,.56) 100%);border:1.5px solid rgba(74,222,128,.66)}
.t-card.amber{background:linear-gradient(145deg,rgba(44,27,8,.90) 0%,rgba(80,48,10,.54) 100%);border:1.5px solid rgba(251,191,36,.65)}
.t-card.purple{background:linear-gradient(145deg,rgba(30,16,48,.90) 0%,rgba(60,28,92,.56) 100%);border:1.5px solid rgba(192,132,252,.65)}
.t-head{display:flex;justify-content:space-between;align-items:center;gap:6px}
.t-ico-wrap{display:flex;align-items:center;gap:7px;min-width:0}
.t-ico{width:30px;height:30px;border-radius:9px;background:rgba(255,255,255,.08);display:flex;align-items:center;justify-content:center;flex-shrink:0}
.t-label{font-size:.75rem;font-weight:700;color:#f1f5f9;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.t-badge{font-size:.62rem;font-weight:800;padding:2px 8px;border-radius:999px;background:rgba(16,185,129,.28);color:#6ee7b7;border:1px solid rgba(52,211,153,.55);white-space:nowrap;flex-shrink:0}
.t-badge.warn{background:rgba(245,158,11,.30);color:#fde68a;border-color:rgba(251,191,36,.65)}
.t-val{font-size:clamp(1.38rem,4.2vw,1.65rem);font-weight:800;color:#fff;letter-spacing:-.03em;line-height:1.1;display:flex;align-items:baseline;gap:4px}
.t-val small{font-size:.82rem;font-weight:700;color:#cbd5e1;letter-spacing:0}
.t-val.center{justify-content:center;margin-top:0}
.gauge-wrap{display:flex;justify-content:center;align-items:center;margin:2px 0}
.gauge-svg{width:100%;max-width:146px;height:106px;display:block;overflow:visible}
#tempFill,#tempBulb{transition:all .45s ease}
.t-sub{font-size:.69rem;color:#cbd5e1;font-weight:600;padding-top:6px;border-top:1px solid rgba(255,255,255,.10);display:flex;justify-content:space-between;align-items:center;gap:4px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.dash-columns{display:grid;grid-template-columns:1fr;gap:14px}
@media(min-width:860px){.dash-columns{grid-template-columns:1.08fr .92fr;align-items:stretch}.dash-columns .glass-panel{margin-bottom:0;display:flex;flex-direction:column;justify-content:space-between}}
.glass-panel{background:linear-gradient(180deg,rgba(8,28,18,.88) 0%,rgba(4,16,10,.94) 100%);border:1.5px solid var(--border-glass);box-shadow:0 10px 28px rgba(0,0,0,.52);border-radius:var(--radius-xl);padding:16px;margin-bottom:14px}
.panel-head{display:flex;justify-content:space-between;align-items:center;gap:10px;margin-bottom:6px;flex-wrap:wrap}
.panel-title{display:flex;align-items:center;gap:8px;font-size:.95rem;font-weight:800;color:#fff}
.unlock-pill{display:inline-flex;align-items:center;gap:5px;padding:4px 10px;border-radius:999px;background:rgba(16,185,129,.2);border:1px solid rgba(52,211,153,.6);color:#a7f3d0;font-size:.68rem;font-weight:800;white-space:nowrap}
.unlock-pill.locked{background:rgba(239,68,68,.25);border-color:#f87171;color:#fecaca}
.panel-desc{font-size:.73rem;color:#cbd5e1;line-height:1.42;margin-bottom:12px;opacity:.92}
.live-cal-grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:10px;margin-bottom:12px}
.live-box{padding:11px 12px;border-radius:14px;background:rgba(3,18,12,.88);border:1.5px solid rgba(56,189,248,.55);text-align:center}
.live-box.tds{border-color:rgba(74,222,128,.6)}
.live-box-lbl{font-size:.66rem;font-weight:800;text-transform:uppercase;letter-spacing:.05em;color:#94a3b8;margin-bottom:3px}
.live-box-val{font-size:1.45rem;font-weight:900;color:#fff;line-height:1.15}
.live-box-sub{font-size:.69rem;font-weight:700;color:#6ee7b7;margin-top:2px}
.ovr-grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:9px}
@media(max-width:370px){.ovr-grid{grid-template-columns:1fr}}
.ovr-pill{display:flex;justify-content:space-between;align-items:center;gap:8px;min-height:48px;padding:8px 11px;border-radius:14px;background:rgba(16,39,27,.88);border:1.2px solid rgba(148,163,184,.28);color:#f1f5f9;cursor:pointer;text-align:left;width:100%}
.ovr-pill:active{transform:scale(.97)}
.ovr-pill.wide{grid-column:1/-1}
.ovr-left{display:flex;align-items:center;gap:8px;min-width:0;flex:1}
.ovr-ico{width:28px;height:28px;border-radius:8px;background:rgba(255,255,255,.07);display:flex;align-items:center;justify-content:center;flex-shrink:0;font-size:.88rem}
.ovr-txt-wrap{min-width:0;flex:1}
.ovr-txt{display:block;font-size:.74rem;font-weight:700;color:#f8fafc;line-height:1.2;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.ovr-sub{display:block;font-size:.62rem;color:#94a3b8;font-weight:600;line-height:1.15;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.sw{width:36px;height:20px;border-radius:999px;background:rgba(71,85,105,.85);border:1px solid rgba(148,163,184,.4);padding:2px;display:flex;align-items:center;transition:.16s ease;flex-shrink:0}
.knob{width:14px;height:14px;border-radius:50%;background:#f8fafc;transition:.16s ease}
.ovr-pill.on{background:linear-gradient(90deg,rgba(6,78,59,.94) 0%,rgba(16,185,129,.42) 100%);border-color:#4ade80;box-shadow:0 0 14px rgba(34,197,94,.35)}
.ovr-pill.on .sw{background:linear-gradient(90deg,#10b981,#22c55e);border-color:#bbf7d0}
.ovr-pill.on .knob{transform:translateX(16px);background:#fff}
.ovr-pill.locked{opacity:.45;cursor:not-allowed}
.ovr-pill.stop-btn{background:linear-gradient(90deg,rgba(127,29,29,.90) 0%,rgba(185,28,28,.75) 100%);border:1.4px solid rgba(248,113,113,.78)}
.ovr-pill.stop-btn .ovr-txt{color:#fecaca;font-weight:800}
.ovr-pill.stop-btn .ovr-sub{color:#fca5a5}
.sub-rules{margin-top:12px;padding-top:10px;border-top:1px solid rgba(52,211,153,.2);display:flex;flex-wrap:wrap;justify-content:space-between;align-items:center;gap:10px}
.sub-chk{display:inline-flex;align-items:center;gap:6px;font-size:.73rem;color:#e2e8f0;font-weight:600;cursor:pointer;user-select:none}
.sub-chk input{width:16px;height:16px;accent-color:#10b981}
.view-btn{font-size:.7rem;font-weight:700;padding:5px 11px;border-radius:999px;background:rgba(15,45,30,.88);color:#d1fae5;border:1px solid rgba(52,211,153,.45);cursor:pointer}
.legend-row{display:flex;flex-wrap:wrap;justify-content:center;gap:14px;margin:6px 0 8px 0;font-size:.73rem;font-weight:700;color:#e2e8f0}
.leg-item{display:inline-flex;align-items:center;gap:6px}
.leg-dot{width:9px;height:9px;border-radius:50%}
.canvas-wrap{position:relative;width:100%;height:160px;background:rgba(3,14,9,.62);border-radius:14px;border:1px solid rgba(52,211,153,.24);overflow:hidden}
canvas#trendCanvas{width:100%;height:100%;display:block}
.axis-time{display:flex;justify-content:space-between;font-size:.68rem;color:#94a3b8;margin-top:6px;padding:0 6px;font-weight:600}
.page-grid-2{display:grid;grid-template-columns:1fr;gap:14px}
@media(min-width:860px){.page-grid-2{grid-template-columns:1fr 1fr;align-items:start}.page-grid-2 .glass-panel{margin-bottom:0}}
.row{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:10px;margin-bottom:10px}
.row-3{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:8px;margin-bottom:10px}
@media(max-width:380px){.row,.row-3{grid-template-columns:1fr}}
.fg label{display:block;font-size:.71rem;font-weight:700;color:#a7f3d0;margin-bottom:4px}
.fg input,.fg select{width:100%;min-height:42px;padding:9px 12px;border-radius:11px;border:1.2px solid rgba(52,211,153,.35);background:rgba(4,18,11,.88);color:#fff;font-size:.84rem;font-weight:600;outline:none;color-scheme:dark}
.fg input:focus,.fg select:focus{border-color:#22c55e}
.btn-neon{width:100%;min-height:44px;padding:11px 10px;border-radius:13px;border:1px solid #34d399;background:linear-gradient(90deg,#059669 0%,#10b981 100%);color:#fff;font-weight:800;font-size:.82rem;cursor:pointer;margin-top:6px}
.btn-dark{background:rgba(15,38,27,.92);border:1px solid rgba(52,211,153,.42)}
.btn-red{background:linear-gradient(90deg,#b91c1c,#ef4444);border-color:#fca5a5}
.btn-blue{background:linear-gradient(90deg,#1d4ed8,#3b82f6);border-color:#93c5fd}
.btn-cyan{background:linear-gradient(90deg,#0284c7,#06b6d4);border-color:#67e8f9}
.table-wrap{width:100%;overflow-x:auto;margin-top:12px;border-radius:12px;border:1px solid rgba(52,211,153,.2);background:rgba(3,14,9,.45)}
table{width:100%;border-collapse:collapse;font-size:.78rem;color:#e2e8f0;min-width:340px}
th,td{padding:10px;text-align:left;border-bottom:1px solid rgba(52,211,153,.14);vertical-align:middle}
th{color:#6ee7b7;font-size:.68rem;text-transform:uppercase;background:rgba(6,32,20,.7)}
.code-link{color:#38bdf8;font-weight:800;cursor:pointer;padding:4px 9px;border-radius:8px;background:rgba(6,182,212,.16);border:1px solid rgba(56,189,248,.42);display:inline-flex;align-items:center;gap:4px}
.del-btn{width:32px;height:32px;border-radius:8px;border:1px solid rgba(248,113,113,.4);background:rgba(127,29,29,.35);color:#fca5a5;cursor:pointer}
.play-btn{padding:5px 9px;border-radius:8px;border:1px solid rgba(52,211,153,.5);background:rgba(6,78,59,.55);color:#a7f3d0;font-size:.72rem;font-weight:800;cursor:pointer}
.v-item{display:flex;justify-content:space-between;align-items:center;gap:8px;padding:8px 10px;border-bottom:1px solid rgba(52,211,153,.16);font-size:.76rem}
.v-item:last-child{border-bottom:none}
.net-item{padding:10px 12px;border-bottom:1px solid rgba(52,211,153,.18);cursor:pointer;font-size:.82rem;display:flex;justify-content:space-between;align-items:center;color:#e2e8f0}
.batch-inspector{display:none;margin-top:12px;padding:15px;border-radius:16px;background:linear-gradient(145deg,rgba(6,48,30,.92),rgba(4,22,14,.96));border:1.5px solid #4ade80}
.bi-progress-wrap{margin:10px 0 12px 0;background:rgba(2,12,6,.75);border-radius:999px;height:10px;overflow:hidden;border:1px solid rgba(74,222,128,.35)}
.bi-progress-bar{height:100%;background:linear-gradient(90deg,#06b6d4,#10b981,#4ade80);width:0%}
.bi-row{display:flex;justify-content:space-between;align-items:center;gap:8px;padding:6px 0;border-bottom:1px dashed rgba(74,222,128,.22);font-size:.77rem}
.bi-lbl{color:#a7f3d0;font-weight:600}
.bi-val{color:#fff;font-weight:800;text-align:right}
.page{display:none}
.page.active{display:block}
.bottom-nav{position:fixed;bottom:0;left:0;width:100%;height:calc(68px + var(--safe-bottom));padding-bottom:var(--safe-bottom);background:linear-gradient(180deg,rgba(6,28,16,.95) 0%,rgba(2,12,7,.99) 100%);backdrop-filter:blur(18px);border-top:1.5px solid rgba(52,211,153,.48);display:flex;justify-content:space-around;align-items:center;z-index:100}
@media(min-width:768px){.bottom-nav{left:50%;transform:translateX(-50%);bottom:16px;width:600px;height:66px;padding-bottom:0;border-radius:999px;border:1.5px solid rgba(74,222,128,.55)}}
.nav-tab{flex:1;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:3px;color:#94a3b8;font-size:.63rem;font-weight:700;cursor:pointer;height:100%;position:relative;white-space:nowrap;padding:0 2px}
.nav-tab svg{width:20px;height:20px;stroke:currentColor;fill:none;stroke-width:2}
.nav-tab.active{color:#4ade80;font-weight:800}
.nav-tab.active::before{content:'';position:absolute;top:0;width:44px;height:3px;background:#4ade80;border-radius:99px}
#loginOverlay{position:fixed;inset:0;background:rgba(2,12,6,.96);backdrop-filter:blur(14px);z-index:9999;display:flex;align-items:center;justify-content:center;padding:20px}
.login-card{background:linear-gradient(180deg,rgba(10,35,22,.96),rgba(4,17,10,.99));border:1.5px solid rgba(52,211,153,.58);border-radius:24px;padding:28px 24px;width:100%;max-width:360px;text-align:center}
.dev-chip{display:inline-block;padding:2px 7px;border-radius:6px;background:rgba(6,182,212,.2);border:1px solid rgba(56,189,248,.5);color:#7dd3fc;font-size:.66rem;font-weight:800;margin-left:5px;vertical-align:middle}
/* ===== CLEAN STEADY UI & REAL PHYSICAL SVG SWITCH ANIMATIONS (Zero Blink / Zero Flicker) ===== */
.icon-btn,.avatar-circle,.state-pill,.view-btn,.code-link,.play-btn,.del-btn,.btn-neon{transition:transform .16s cubic-bezier(.22,1,.36,1),box-shadow .22s ease,border-color .22s ease,filter .2s ease}
.icon-btn:hover,.avatar-circle:hover,.state-pill:hover,.view-btn:hover{border-color:rgba(74,222,128,.85);box-shadow:0 0 14px rgba(34,197,94,.35)}
.icon-btn:active,.avatar-circle:active,.state-pill:active,.btn-neon:active,.code-link:active,.play-btn:active,.del-btn:active{transform:scale(.94)}
.btn-neon:hover{filter:brightness(1.06);box-shadow:0 6px 18px rgba(16,185,129,.28)}
.hero-banner{transition:border-color .35s ease,box-shadow .35s ease,background .35s ease}
.t-card{transition:transform .22s ease,box-shadow .25s ease,border-color .25s ease}
.t-card::before{content:'';position:absolute;inset:0;background:linear-gradient(125deg,rgba(255,255,255,.08) 0%,transparent 42%,transparent 100%);pointer-events:none;opacity:.75}
.t-card:hover{transform:translateY(-2px);box-shadow:0 12px 24px rgba(0,0,0,.45)}
.t-card.is-warn{border-color:rgba(251,191,36,.88)!important;box-shadow:0 0 12px rgba(245,158,11,.22),0 8px 20px rgba(0,0,0,.42)}
#tempFill{transition:y .58s cubic-bezier(.22,1,.36,1),height .58s cubic-bezier(.22,1,.36,1),fill .45s ease}
#tempBulb{transition:fill .45s ease,filter .45s ease}
#tempBulb.hot{filter:drop-shadow(0 0 5px rgba(239,68,68,.78))}
#tempMistLine{transition:y1 .45s ease,y2 .45s ease}
#humNeedle{transform-origin:70px 59px;transition:transform .75s cubic-bezier(.22,1.18,.36,1);will-change:transform}
.ovr-pill{position:relative;overflow:hidden;transition:background .24s ease,border-color .24s ease,box-shadow .24s ease,transform .14s ease}
.ovr-pill:hover:not(.locked){border-color:rgba(74,222,128,.55)}
.sw{transition:background .22s ease,border-color .22s ease,box-shadow .22s ease}
.knob{transition:transform .22s cubic-bezier(.34,1.56,.64,1),background .2s ease}
.ovr-pill.on .sw{box-shadow:0 0 10px rgba(34,197,94,.5)}
.ovr-ico{width:30px;height:30px;border-radius:9px;overflow:hidden;transition:background .25s ease,box-shadow .25s ease}
.ico-svg{width:20px;height:20px;display:block;overflow:visible}
/* 1. Reservoir Pump: Smooth flowing wave + steady floating droplets */
#pResPump.on .ovr-ico{background:rgba(6,182,212,.26);box-shadow:0 0 12px rgba(56,189,248,.45)}
#pResPump.on .rp-wave{animation:shWaveFlow 1.3s linear infinite}
#pResPump.on .rp-drop1{animation:shDropBob 1.2s ease-in-out infinite alternate}
#pResPump.on .rp-drop2{animation:shDropBob 1.2s ease-in-out .6s infinite alternate}
@keyframes shWaveFlow{0%{transform:translateX(0)}100%{transform:translateX(-12px)}}
@keyframes shDropBob{0%{transform:translateY(1.5px)}100%{transform:translateY(-2.4px)}}
/* 2. NO Valve Diverter: Gate pivots 90 deg + steady water stream to Test Box */
#pValve.on .ovr-ico{background:rgba(56,189,248,.26);box-shadow:0 0 12px rgba(56,189,248,.48)}
#pValve .vlv-gate{transform-origin:12px 10px;transition:transform .38s cubic-bezier(.34,1.56,.64,1)}
#pValve.on .vlv-gate{transform:rotate(90deg)}
#pValve .vlv-flow{opacity:0;transition:opacity .25s ease}
#pValve.on .vlv-flow{opacity:1;stroke-dasharray:2.4 2.4;animation:shPipeFlow .75s linear infinite}
@keyframes shPipeFlow{from{stroke-dashoffset:9.6}to{stroke-dashoffset:0}}
/* 3. Test EC -> pH Now: Smooth steady rising bubbles inside lab test tube */
#pTestNow.on .ovr-ico,#pTestNow:hover .ovr-ico{background:rgba(6,182,212,.25);box-shadow:0 0 12px rgba(34,211,238,.44)}
#pTestNow.on .tb-b1,#pTestNow:hover .tb-b1{animation:shBubbleBob 1.1s ease-in-out infinite alternate}
#pTestNow.on .tb-b2,#pTestNow:hover .tb-b2{animation:shBubbleBob 1.1s ease-in-out .35s infinite alternate}
#pTestNow.on .tb-b3,#pTestNow:hover .tb-b3{animation:shBubbleBob 1.1s ease-in-out .7s infinite alternate}
@keyframes shBubbleBob{0%{transform:translateY(2.2px) scale(.86)}100%{transform:translateY(-3.6px) scale(1.06)}}
/* 4 & 5. Nutrient A & B: Smooth growing & swaying hydroponic plant (Always visible, zero blink) */
#pNutA.on .ovr-ico{background:rgba(56,189,248,.24);box-shadow:0 0 12px rgba(56,189,248,.48)}
#pNutB.on .ovr-ico{background:rgba(34,197,94,.26);box-shadow:0 0 12px rgba(74,222,128,.5)}
#pNutA .pl-stem,#pNutB .pl-stem{transform-origin:12px 20px}
#pNutA .pl-l,#pNutB .pl-l{transform-origin:12px 14px}
#pNutA .pl-r,#pNutB .pl-r{transform-origin:12px 12px}
#pNutA .pl-top,#pNutB .pl-top{transform-origin:12px 7px}
#pNutA.on .pl-stem,#pNutB.on .pl-stem{animation:shStemGrow 2.1s ease-in-out infinite alternate}
#pNutA.on .pl-l,#pNutB.on .pl-l{animation:shLeafL 2.1s ease-in-out infinite alternate}
#pNutA.on .pl-r,#pNutB.on .pl-r{animation:shLeafR 2.1s ease-in-out infinite alternate}
#pNutA.on .pl-top,#pNutB.on .pl-top{animation:shBudGrow 2.1s ease-in-out infinite alternate}
@keyframes shStemGrow{0%{transform:scaleY(.58)}100%{transform:scaleY(1.02)}}
@keyframes shLeafL{0%{transform:scale(.66) rotate(14deg)}100%{transform:scale(1.05) rotate(-4deg)}}
@keyframes shLeafR{0%{transform:scale(.66) rotate(-14deg)}100%{transform:scale(1.05) rotate(4deg)}}
@keyframes shBudGrow{0%{transform:scale(.7) translateY(2.4px)}100%{transform:scale(1.08) translateY(-1px)}}
/* 6 & 7. pH UP & pH DOWN: Smooth gliding arrows (Zero blink) */
#pPhUp.on .ovr-ico{background:rgba(168,85,247,.28);box-shadow:0 0 12px rgba(192,132,252,.48)}
#pPhDown.on .ovr-ico{background:rgba(245,158,11,.26);box-shadow:0 0 12px rgba(251,191,36,.48)}
#pPhUp.on .ar-u1{animation:shGlideUp 1.05s ease-in-out infinite alternate}
#pPhUp.on .ar-u2{animation:shGlideUp 1.05s ease-in-out .35s infinite alternate}
@keyframes shGlideUp{0%{transform:translateY(2.2px)}100%{transform:translateY(-2.6px)}}
#pPhDown.on .ar-d1{animation:shGlideDown 1.05s ease-in-out infinite alternate}
#pPhDown.on .ar-d2{animation:shGlideDown 1.05s ease-in-out .35s infinite alternate}
@keyframes shGlideDown{0%{transform:translateY(-2.6px)}100%{transform:translateY(2.2px)}}
/* 8. Water Mixer: Smooth swirling double-ring water vortex */
#pMixer.on .ovr-ico{background:rgba(6,182,212,.28);box-shadow:0 0 12px rgba(34,211,238,.5)}
#pMixer .vx-outer,#pMixer .vx-inner{transform-origin:12px 12px}
#pMixer.on .vx-outer{animation:shFanSpin 1.15s linear infinite}
#pMixer.on .vx-inner{animation:shFanSpin .72s linear infinite}
/* 9. Misting Pump: Smooth mist spray drift (Zero blink) */
#pMist.on .ovr-ico{background:rgba(168,85,247,.28);box-shadow:0 0 12px rgba(192,132,252,.48)}
#pMist .ms-p1,#pMist .ms-p2,#pMist .ms-p3{opacity:.55;transition:opacity .25s ease}
#pMist.on .ms-p1,#pMist.on .ms-p2,#pMist.on .ms-p3{opacity:.95}
#pMist.on .ms-p1{animation:shMistDriftL 1.15s ease-in-out infinite alternate}
#pMist.on .ms-p2{animation:shMistDriftC 1.15s ease-in-out .25s infinite alternate}
#pMist.on .ms-p3{animation:shMistDriftR 1.15s ease-in-out .5s infinite alternate}
@keyframes shMistDriftL{0%{transform:translate(1.2px,-1.5px) scale(.84)}100%{transform:translate(-2px,2.4px) scale(1.08)}}
@keyframes shMistDriftC{0%{transform:translate(0,-1.5px) scale(.84)}100%{transform:translate(0,2.8px) scale(1.1)}}
@keyframes shMistDriftR{0%{transform:translate(-1.2px,-1.5px) scale(.84)}100%{transform:translate(2px,2.4px) scale(1.08)}}
/* 10. Exhaust Fan: Smooth spinning 4-blade turbine */
#pFan.on .ovr-ico{background:rgba(56,189,248,.26);box-shadow:0 0 12px rgba(56,189,248,.5)}
#pFan .fan-blades{transform-origin:12px 12px}
#pFan.on .fan-blades{animation:shFanSpin .85s linear infinite}
@keyframes shFanSpin{from{transform:rotate(0deg)}to{transform:rotate(360deg)}}
/* 11. Emergency Stop: Crisp steady safety octagon */
.ovr-pill.stop-btn:hover{box-shadow:0 0 16px rgba(239,68,68,.5);border-color:#fca5a5}
/* 12. Voice Alerts: Steady sound waves with gentle motion when ON / Mute Slash when OFF */
#pVoiceMute.on .ovr-ico{background:rgba(34,197,94,.22);box-shadow:0 0 10px rgba(74,222,128,.38)}
#pVoiceMute .sp-w1,#pVoiceMute .sp-w2{opacity:0;transition:opacity .2s ease}
#pVoiceMute.on .sp-w1{opacity:.95;animation:shSoundShift 1.5s ease-in-out infinite alternate}
#pVoiceMute.on .sp-w2{opacity:.95;animation:shSoundShift 1.5s ease-in-out .35s infinite alternate}
#pVoiceMute .sp-slash{opacity:1;transition:opacity .2s ease}
#pVoiceMute.on .sp-slash{opacity:0}
@keyframes shSoundShift{0%{transform:translateX(0)}100%{transform:translateX(1.3px)}}
/* 13. Test Speaker: Smooth audio equalizer bars on Play/Hover */
#pTestVoice.playing .ovr-ico,#pTestVoice:hover .ovr-ico{background:rgba(56,189,248,.24);box-shadow:0 0 12px rgba(56,189,248,.42)}
#pTestVoice .eq-1,#pTestVoice .eq-2,#pTestVoice .eq-3{transform-origin:center bottom;transform-box:fill-box}
#pTestVoice.playing .eq-1,#pTestVoice:hover .eq-1{animation:shEqBar .62s ease-in-out infinite}
#pTestVoice.playing .eq-2,#pTestVoice:hover .eq-2{animation:shEqBar .62s ease-in-out .18s infinite}
#pTestVoice.playing .eq-3,#pTestVoice:hover .eq-3{animation:shEqBar .62s ease-in-out .36s infinite}
@keyframes shEqBar{0%,100%{transform:scaleY(.38)}50%{transform:scaleY(1.12)}}
.page.active{animation:shPageIn .24s cubic-bezier(.22,1,.36,1) both}
@keyframes shPageIn{from{opacity:0;transform:translateY(8px)}to{opacity:1;transform:translateY(0)}}
.nav-tab{transition:color .2s ease}
.nav-tab svg{transition:transform .22s cubic-bezier(.34,1.56,.64,1),filter .2s ease}
.nav-tab.active svg{transform:translateY(-2px) scale(1.08);filter:drop-shadow(0 0 6px rgba(74,222,128,.6))}
.nav-tab.active::before{box-shadow:0 0 8px #4ade80}
.toast{animation:shToastIn .26s cubic-bezier(.22,1.18,.36,1) both}
@keyframes shToastIn{from{opacity:0;transform:translateY(-12px) scale(.96)}to{opacity:1;transform:translateY(0) scale(1)}}
.login-card{box-shadow:0 20px 50px rgba(0,0,0,.68),0 0 28px rgba(16,185,129,.16)}
.login-card.shake{animation:shShake .42s ease both!important;border-color:#f87171!important}
@keyframes shShake{0%,100%{transform:translateX(0)}18%,54%{transform:translateX(-8px)}36%,72%{transform:translateX(8px)}86%{transform:translateX(-4px)}}
.bi-progress-bar{transition:width .72s cubic-bezier(.22,1,.36,1)}
/* ===== CLOUD & LOCAL RECORDS + LETTUCE ANALYTICS (v11.3.1 — ZERO FLICKER) ===== */
.rec-toolbar{display:flex;flex-direction:column;gap:9px;margin-bottom:12px}
.rec-seg{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:5px;padding:4px;border-radius:14px;background:rgba(2,15,9,.9);border:1px solid rgba(52,211,153,.34)}
.rec-seg button{border:none;border-radius:10px;padding:8px 4px;background:transparent;color:#94a3b8;font-size:.73rem;font-weight:800;cursor:pointer;transition:background .16s ease,color .16s ease}
.rec-seg button.active{background:linear-gradient(135deg,#10b981 0%,#06b6d4 100%);color:#022c22;box-shadow:0 4px 12px rgba(16,185,129,.28)}
.rec-nav-row{display:flex;align-items:center;gap:6px;flex-wrap:wrap}
.rec-step-btn{width:36px;height:36px;border-radius:10px;border:1px solid rgba(52,211,153,.4);background:rgba(4,24,14,.92);color:#e2e8f0;font-size:.9rem;font-weight:800;cursor:pointer;flex-shrink:0}
.rec-step-btn:active{transform:scale(.94)}
.rec-picker-wrap{flex:1;min-width:140px}
.rec-picker-wrap input,.rec-picker-wrap select{width:100%;height:36px;padding:0 10px;border-radius:10px;background:rgba(3,18,12,.92);border:1px solid rgba(56,189,248,.45);color:#fff;color-scheme:dark;font-size:.78rem;font-weight:800;text-align:center}
.rec-act-btn{height:36px;padding:0 11px;border-radius:10px;border:1px solid rgba(56,189,248,.45);background:rgba(6,40,56,.82);color:#bae6fd;font-size:.72rem;font-weight:800;cursor:pointer;white-space:nowrap}
.rec-act-btn.green{border-color:rgba(74,222,128,.55);background:rgba(6,64,42,.82);color:#bbf7d0}
.rec-act-btn:active{transform:scale(.95)}
.rec-period-lbl{font-size:.74rem;color:#a7f3d0;font-weight:700;display:flex;justify-content:space-between;align-items:center;gap:8px;flex-wrap:wrap;padding:0 2px}
.rec-notice{display:none;padding:10px 12px;border-radius:13px;background:rgba(42,26,6,.88);border:1px solid rgba(251,191,36,.58);color:#fde68a;font-size:.74rem;line-height:1.4;margin-bottom:12px;font-weight:600}
.rec-notice.err{background:rgba(46,12,12,.86);border-color:rgba(248,113,113,.6);color:#fecaca}
.rec-notice.info{background:rgba(6,32,48,.86);border-color:rgba(56,189,248,.55);color:#bae6fd}
.rec-csv-box{display:none;margin-bottom:12px;padding:10px;border-radius:12px;background:rgba(2,14,10,.92);border:1px solid rgba(74,222,128,.45)}
.rec-csv-box textarea{width:100%;height:92px;margin:6px 0;padding:7px;border-radius:8px;background:rgba(2,10,6,.95);border:1px solid rgba(52,211,153,.3);color:#e2e8f0;font-family:monospace;font-size:.66rem;resize:vertical}
.rec-kpi-grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:10px;margin-bottom:12px}
@media(min-width:860px){.rec-kpi-grid{grid-template-columns:repeat(4,minmax(0,1fr));gap:12px}}
.rec-kpi{border-radius:16px;padding:11px 12px;background:linear-gradient(145deg,rgba(6,34,22,.9),rgba(3,18,12,.92));border:1.4px solid rgba(52,211,153,.42)}
.rec-kpi.cyan{border-color:rgba(34,211,238,.55);background:linear-gradient(145deg,rgba(8,36,50,.9),rgba(4,22,32,.92))}
.rec-kpi.amber{border-color:rgba(251,191,36,.52);background:linear-gradient(145deg,rgba(42,26,8,.9),rgba(24,14,4,.92))}
.rec-kpi.purple{border-color:rgba(192,132,252,.52);background:linear-gradient(145deg,rgba(30,16,48,.9),rgba(18,10,30,.92))}
.rec-kpi-top{display:flex;justify-content:space-between;align-items:center;gap:4px;font-size:.69rem;color:#cbd5e1;font-weight:700;margin-bottom:4px}
.rec-kpi-val{font-size:1.38rem;font-weight:800;color:#fff;letter-spacing:-.03em;line-height:1.1}
.rec-kpi-sub{font-size:.66rem;color:#94a3b8;font-weight:700;margin-top:4px}
.rec-stats-strip{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:7px;margin-bottom:4px}
@media(min-width:720px){.rec-stats-strip{grid-template-columns:repeat(6,minmax(0,1fr))}}
.rec-stat-chip{padding:7px 8px;border-radius:11px;background:rgba(3,19,12,.86);border:1px solid rgba(52,211,153,.28);text-align:center}
.rec-stat-chip .v{font-size:.9rem;font-weight:800;color:#fff;display:block;line-height:1.15}
.rec-stat-chip .k{font-size:.6rem;color:#94a3b8;font-weight:700;display:block;margin-top:2px}
.rec-metric-toggle{display:inline-flex;gap:4px;padding:3px;border-radius:10px;background:rgba(2,14,8,.9);border:1px solid rgba(52,211,153,.3)}
.rec-metric-toggle button{border:none;border-radius:7px;padding:4px 9px;background:transparent;color:#94a3b8;font-size:.67rem;font-weight:800;cursor:pointer}
.rec-metric-toggle button.active{background:rgba(16,185,129,.28);color:#86efac;border:1px solid rgba(74,222,128,.55)}
.rec-canvas-wrap{position:relative;width:100%;height:220px;margin-top:6px;border-radius:12px;background:rgba(2,12,7,.78);border:1px solid rgba(52,211,153,.22);overflow:hidden}
.rec-canvas-wrap canvas{width:100%;height:100%;display:block;touch-action:pan-y}
.rec-chart-tip{min-height:20px;margin-top:6px;font-size:.7rem;color:#bae6fd;font-weight:700;text-align:center}
.rec-insight-list{display:flex;flex-direction:column;gap:7px;margin-top:8px}
.rec-ins{padding:9px 11px;border-radius:12px;background:rgba(3,20,12,.84);border:1px solid rgba(52,211,153,.32);font-size:.74rem;color:#e2e8f0;line-height:1.4}
.rec-ins.warn{background:rgba(42,26,6,.76);border-color:rgba(251,191,36,.52);color:#fef3c7}
.rec-ins.err{background:rgba(46,12,12,.76);border-color:rgba(248,113,113,.55);color:#fee2e2}
.rec-filter-row{display:flex;gap:5px;flex-wrap:wrap;margin:6px 0 10px 0}
.rec-flt{padding:4px 9px;border-radius:999px;border:1px solid rgba(52,211,153,.32);background:rgba(3,18,12,.85);color:#cbd5e1;font-size:.66rem;font-weight:800;cursor:pointer}
.rec-flt.active{background:rgba(16,185,129,.3);border-color:#4ade80;color:#dcfce7}
.rec-evt-list{display:flex;flex-direction:column;gap:7px;max-height:380px;overflow-y:auto;padding-right:2px}
.rec-evt{display:flex;align-items:flex-start;gap:9px;padding:9px 10px;border-radius:12px;background:rgba(3,18,12,.85);border:1px solid rgba(52,211,153,.24)}
.rec-evt.warn{border-color:rgba(251,191,36,.45)}
.rec-evt.err{border-color:rgba(248,113,113,.52);background:rgba(38,10,10,.78)}
.rec-evt.ok{border-color:rgba(74,222,128,.45)}
.rec-evt-tm{font-size:.66rem;font-weight:800;color:#7dd3fc;min-width:58px;flex-shrink:0;padding-top:1px}
.rec-evt-body{flex:1;min-width:0}
.rec-evt-msg{font-size:.75rem;font-weight:700;color:#f1f5f9;line-height:1.35;word-break:break-word}
.rec-evt-meta{font-size:.64rem;color:#94a3b8;font-weight:700;margin-top:3px;display:flex;gap:8px;flex-wrap:wrap}
.rec-tbl-row{cursor:pointer}
.rec-tbl-row:hover td{background:rgba(16,185,129,.12)}
@media(prefers-reduced-motion:reduce){*,*::before,*::after{animation-duration:.01ms!important;animation-iteration-count:1!important;transition-duration:.01ms!important}}
</style>
</head>
<body>
<div id="toastBox"></div>
<div id="loginOverlay">
  <div class="login-card">
    <div style="font-size:2.4rem;margin-bottom:6px;">🌱</div>
    <h2 style="font-size:1.25rem;font-weight:800;color:#fff;margin-bottom:3px;">SmartHydro Pro</h2>
    <p style="font-size:0.72rem;color:#6ee7b7;margin-bottom:20px;font-weight:700;letter-spacing:0.6px;">ESP32-S3 COMMERCIAL v11.3.1</p>
    <div class="fg" style="text-align:left;margin-bottom:12px;"><label for="lUser">Admin Username</label><input type="text" id="lUser" placeholder="admin" autocomplete="username" onkeydown="if(event.key==='Enter')doLogin()"></div>
    <div class="fg" style="text-align:left;margin-bottom:18px;"><label for="lPass">Password</label><input type="password" id="lPass" placeholder="••••••••" autocomplete="current-password" onkeydown="if(event.key==='Enter')doLogin()"></div>
    <button class="btn-neon" onclick="doLogin()">Unlock Smart System</button>
  </div>
</div>

<div id="licenseOverlay" style="position:fixed;inset:0;background:rgba(2,12,6,.96);backdrop-filter:blur(14px);z-index:9998;display:none;align-items:center;justify-content:center;padding:20px;">
  <div class="login-card" style="max-width:390px;">
    <div style="font-size:2.2rem;margin-bottom:6px;">🔑</div>
    <h2 style="font-size:1.2rem;font-weight:800;color:#fff;margin-bottom:4px;">License Activation Required</h2>
    <p style="font-size:.74rem;color:#cbd5e1;margin-bottom:14px;">Ipadala ang Hardware ID sa ibaba upang makuha ang iyong permanenteng License Key.</p>
    <div style="padding:10px 12px;border-radius:12px;background:rgba(3,18,12,.9);border:1.5px solid rgba(56,189,248,.5);margin-bottom:14px;">
      <div style="font-size:.66rem;color:#94a3b8;font-weight:800;text-transform:uppercase;">Unique Hardware ID</div>
      <div id="licHwId" class="tnum" style="font-size:1.05rem;font-weight:900;color:#38bdf8;margin:4px 0 8px 0;letter-spacing:.5px;">SH-000000000000</div>
      <button type="button" class="btn-neon btn-dark" style="margin:0;min-height:36px;font-size:.75rem;" onclick="copyHwId()">📋 Copy Hardware ID</button>
    </div>
    <div class="fg" style="text-align:left;margin-bottom:14px;">
      <label for="inLicKey">License Key</label>
      <input type="text" id="inLicKey" placeholder="XXXX-XXXX-XXXX-XXXX" style="text-transform:uppercase;text-align:center;letter-spacing:1px;" onkeydown="if(event.key==='Enter')activateLicense()">
    </div>
    <button type="button" class="btn-neon" onclick="activateLicense()">Activate SmartHydro</button>
  </div>
</div>

<div class="wrap">
  <header class="top-bar">
    <div class="brand-row">
      <div class="leaf-logo"><svg width="26" height="26" viewBox="0 0 24 24" fill="none"><path d="M17 3C11 3 5 7 5 15C5 18.5 7.5 21 11 21C19 21 21 13 21 5C21 3.89543 20.1046 3 19 3H17Z" fill="#22c55e" fill-opacity="0.35" stroke="#4ade80" stroke-width="2"/><path d="M5 19C8 15 12 12 18 8" stroke="#bbf7d0" stroke-width="2" stroke-linecap="round"/></svg></div>
      <div class="brand-title"><h1>SmartHydro Pro S3 <span class="dev-chip tnum" id="hdrDevId">HS_---</span></h1><p>Dual ADS1115 + LCD2004 + DS3231 RTC • <span id="hdrPhClock" class="tnum">Manila: --</span></p></div>
    </div>
    <div class="top-icons">
      <button class="icon-btn" id="btnMutePopups" onclick="toggleMutePopups()" title="Mute/Unmute Pop-ups"><span id="muteIcon" style="font-size:0.95rem;">🔔</span></button>
      <button class="icon-btn" onclick="sendTestReport()" title="Send Telegram AI Report"><svg width="18" height="18" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M18 8A6 6 0 0 0 6 8c0 7-3 9-3 9h18s-3-2-3-9"/><path d="M13.73 21a2 2 0 0 1-3.46 0"/></svg><span class="notif-badge tnum" id="notifBadge">✓</span></button>
      <button class="icon-btn" onclick="lockSession()" title="Lock Console"><svg width="17" height="17" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><rect x="3" y="11" width="18" height="11" rx="2"/><path d="M7 11V7a5 5 0 0 1 10 0v4"/></svg></button>
      <div class="avatar-circle" onclick="switchTab('net')" title="Settings"><svg width="20" height="20" viewBox="0 0 24 24" fill="#022c22"><path d="M12 12c2.76 0 5-2.24 5-5s-2.24-5-5-5-5 2.24-5 5 2.24 5 5 5zm0 2c-3.33 0-10 1.67-10 5v3h20v-3c0-3.33-6.67-5-10-5z"/></svg></div>
    </div>
  </header>

  <div class="pills-row">
    <div class="conn-pill"><span class="pulse-dot" id="connDot"></span><span id="connText" class="tnum">Connecting...</span></div>
    <div class="state-pill" onclick="switchTab('timers')"><span style="color:#fbbf24;">⚡</span><span id="statePill" class="tnum">AUTO AI READY</span><span style="opacity:0.8;">›</span></div>
  </div>

  <main id="page-dash" class="page active">
    <div class="hero-banner" id="heroBanner" style="display:none;">

      <svg class="hero-art" viewBox="0 0 260 90" preserveAspectRatio="none"><polygon points="125,38 20,90 65,90 135,38" fill="#16a34a" fill-opacity="0.45"/><polygon points="140,38 85,90 140,90 152,38" fill="#22c55e" fill-opacity="0.55"/><polygon points="156,38 158,90 215,90 168,38" fill="#4ade80" fill-opacity="0.50"/><polygon points="172,38 228,90 260,90 185,38" fill="#15803d" fill-opacity="0.55"/></svg>
      <div class="hero-left">
        <div class="hero-icon"><svg width="24" height="24" viewBox="0 0 24 24" fill="none"><path d="M17 3C11 3 5 7 5 15C5 18.5 7.5 21 11 21C19 21 21 13 21 5C21 3.89543 20.1046 3 19 3H17Z" fill="#4ade80" fill-opacity="0.3" stroke="#4ade80" stroke-width="2"/><path d="M5 19C8 15 12 12 18 8" stroke="#bbf7d0" stroke-width="2" stroke-linecap="round"/></svg></div>
        <div class="hero-text"><h2 id="heroTitle">Your Hydroponic System is Running Smoothly!</h2><p id="alertText">Optimal conditions for healthy growth.</p></div>
      </div>
      <div class="hero-check" id="heroBadgeIcon"><svg width="18" height="18" viewBox="0 0 24 24" fill="none" stroke="#fff" stroke-width="3" stroke-linecap="round" stroke-linejoin="round"><polyline points="20 6 9 17 4 12"/></svg></div>
    </div>

    <div class="telemetry-grid">
      <div class="t-card cyan" id="cardPH">
        <div class="t-head"><div class="t-ico-wrap"><div class="t-ico"><svg width="18" height="20" viewBox="0 0 24 26" fill="none"><path d="M12 2.2l6.2 6.5a8.8 8.8 0 1 1-12.4 0z" fill="#06b6d4" fill-opacity="0.45" stroke="#38bdf8" stroke-width="2"/></svg></div><span class="t-label">Acidity (pH)</span></div><span class="t-badge" id="tagPH">Optimal</span></div>
        <div class="t-val tnum"><span id="valPH">0.00</span> <small>pH</small></div>
        <div class="t-sub tnum"><span>Target: <b id="lblPH">5.5–6.5</b></span><span>3-Pt Cal</span></div>
      </div>
      <div class="t-card green" id="cardEC">
        <div class="t-head"><div class="t-ico-wrap"><div class="t-ico"><svg width="18" height="20" viewBox="0 0 24 26" fill="none"><path d="M9 3h6m-5 0v5.2L4.7 14.5A2 2 0 0 0 4 16v3a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2v-3a2 2 0 0 0-.7-1.5L14 8.2V3" fill="#22c55e" fill-opacity="0.38" stroke="#4ade80" stroke-width="2" stroke-linecap="round"/></svg></div><span class="t-label">Nutrient EC</span></div><span class="t-badge" id="tagEC">Optimal</span></div>
        <div class="t-val tnum" style="justify-content:space-between;align-items:center;flex-wrap:wrap;gap:6px;"><span><span id="valEC">0.00</span> <small>EC</small></span><span style="font-size:0.76rem;font-weight:800;color:#86efac;background:rgba(16,185,129,0.22);border:1px solid rgba(74,222,128,0.48);padding:3px 8px;border-radius:999px;"><span id="valPPM">0</span> PPM</span></div>
        <div class="t-sub tnum"><span>Target EC: <b id="lblEC">1.2–1.5 mS/cm</b></span></div>
      </div>
      <div class="t-card amber" id="cardTemp">
        <div class="t-head"><div class="t-ico-wrap"><div class="t-ico"><svg width="18" height="20" viewBox="0 0 24 26" fill="none"><path d="M14 14.8V4a2.5 2.5 0 0 0-5 0v10.8a4.5 4.5 0 1 0 5 0z" fill="#f59e0b" fill-opacity="0.4" stroke="#fbbf24" stroke-width="2"/></svg></div><span class="t-label">Temperature</span></div><span class="t-badge" id="tagTemp">Good</span></div>
        <div class="gauge-wrap"><svg class="gauge-svg" viewBox="0 0 120 106"><rect x="16" y="3" width="88" height="100" rx="22" fill="rgba(2,12,6,.58)" stroke="rgba(251,191,36,.35)" stroke-width="1.3"/><g fill="#cbd5e1" font-size="6.8" font-weight="700" text-anchor="end"><text x="42" y="14.5">50</text><text x="42" y="27.7">40</text><text x="42" y="40.9">30</text><text x="42" y="54.1">20</text><text x="42" y="67.3">10</text><text x="42" y="80.5">0</text></g><g stroke="#94a3b8" stroke-width="1"><line x1="45" y1="12" x2="52" y2="12"/><line x1="45" y1="25.2" x2="52" y2="25.2"/><line x1="45" y1="38.4" x2="52" y2="38.4"/><line x1="45" y1="51.6" x2="52" y2="51.6"/><line x1="45" y1="64.8" x2="52" y2="64.8"/><line x1="45" y1="78" x2="52" y2="78"/></g><g fill="#94a3b8" font-size="6.4" font-weight="700" text-anchor="start"><text x="78" y="14.5">122</text><text x="78" y="27.7">104</text><text x="78" y="40.9">86</text><text x="78" y="54.1">68</text><text x="78" y="67.3">50</text><text x="78" y="80.5">32</text></g><g stroke="#94a3b8" stroke-width="1"><line x1="68" y1="12" x2="75" y2="12"/><line x1="68" y1="25.2" x2="75" y2="25.2"/><line x1="68" y1="38.4" x2="75" y2="38.4"/><line x1="68" y1="51.6" x2="75" y2="51.6"/><line x1="68" y1="64.8" x2="75" y2="64.8"/><line x1="68" y1="78" x2="75" y2="78"/></g><rect x="55" y="10" width="10" height="75" rx="5" fill="rgba(15,23,42,.92)" stroke="rgba(255,255,255,.26)" stroke-width="1.2"/><rect id="tempFill" x="57" y="42" width="6" height="42" rx="3" fill="#22c55e"/><line id="tempMistLine" x1="51" y1="39.7" x2="69" y2="39.7" stroke="#fde047" stroke-width="1.4" stroke-dasharray="2 2"/><circle id="tempBulb" cx="60" cy="87" r="9.5" fill="#22c55e" stroke="rgba(255,255,255,.35)" stroke-width="1.5"/><circle cx="57" cy="84" r="2.3" fill="rgba(255,255,255,.55)"/><text x="36" y="96" fill="#fde68a" font-size="8" font-weight="800" text-anchor="middle">°C</text><text x="84" y="96" fill="#94a3b8" font-size="8" font-weight="800" text-anchor="middle">°F</text></svg></div>
        <div class="t-val tnum center"><span id="valTemp">0.0</span> <small>°C</small></div>
        <div class="t-sub tnum"><span>Fan: <b id="lblFanOn">29</b>°C→<b id="lblFanOff">27</b>°C</span></div>
      </div>
      <div class="t-card purple" id="cardHum">
        <div class="t-head"><div class="t-ico-wrap"><div class="t-ico"><svg width="18" height="20" viewBox="0 0 24 26" fill="none"><path d="M12 2.2l6.2 6.5a8.8 8.8 0 1 1-12.4 0z" fill="#a855f7" fill-opacity="0.42" stroke="#c084fc" stroke-width="2"/></svg></div><span class="t-label">Air Humidity</span></div><span class="t-badge" id="tagHum">Perfect</span></div>
        <div class="gauge-wrap"><svg class="gauge-svg" viewBox="0 0 140 114"><circle cx="70" cy="59" r="54" fill="rgba(2,12,6,.58)" stroke="rgba(192,132,252,.38)" stroke-width="1.4"/><path d="M 34.1 79.8 A 41.5 41.5 0 1 1 105.9 79.8" fill="none" stroke="rgba(203,213,225,.42)" stroke-width="3.2" stroke-dasharray="1.4 3.5"/><path d="M 38.8 77.0 A 36 36 0 0 1 48.8 29.9" fill="none" stroke="#ef4444" stroke-width="6.2"/><path d="M 48.8 29.9 A 36 36 0 0 1 96.8 34.9" fill="none" stroke="#22c55e" stroke-width="6.2"/><path d="M 96.8 34.9 A 36 36 0 0 1 101.2 77.0" fill="none" stroke="#06b6d4" stroke-width="6.2"/><g fill="#e2e8f0" font-size="7.2" font-weight="800" text-anchor="middle"><text x="29" y="87">0</text><text x="27" y="38">25</text><text x="70" y="15">50</text><text x="113" y="38">75</text><text x="110" y="87">100</text></g><text x="48" y="61" fill="#fca5a5" font-size="5.6" font-weight="800" text-anchor="middle">DRY</text><text x="70" y="38" fill="#86efac" font-size="5.6" font-weight="800" text-anchor="middle">PERFECT</text><text x="92" y="61" fill="#67e8f9" font-size="5.6" font-weight="800" text-anchor="middle">HUMID</text><text x="70" y="81" fill="#94a3b8" font-size="6.1" font-weight="700" text-anchor="middle">HYGROMETER %</text><g id="humNeedle" style="transform:rotate(-120deg)"><polygon points="68.4,61 70,21 71.6,61" fill="#f8fafc"/><circle cx="70" cy="59" r="4.6" fill="#c084fc" stroke="#f8fafc" stroke-width="1.5"/></g></svg></div>
        <div class="t-val tnum center"><span id="valHum">0</span> <small>% RH</small></div>
        <div class="t-sub tnum"><span>Mist: <b id="lblMistOn">35</b>%→<b id="lblMistOff">55</b>%</span><span>AQI: <b id="valAqi">0</b>%</span></div>
      </div>
    </div>

    <div class="dash-columns">
      <div class="glass-panel">
        <div>
          <div class="panel-head"><div class="panel-title"><span style="color:#fbbf24;font-size:1.1rem;">⚡</span><span>Smart Override & Voice Speaker</span></div><div class="unlock-pill tnum" id="lockBadge">🔒 Unlocked</div></div>
          <p class="panel-desc">Tap <b>Reservoir Irrigation Pump</b> to toggle ON/OFF. Tap <b>Test EC → pH Now</b> to run isolated EC first, then pH after 3s.</p>
          <div class="ovr-grid">
            <button id="pResPump" class="ovr-pill wide" onclick="togglePump('respump')"><div class="ovr-left"><div class="ovr-ico"><svg class="ico-svg" viewBox="0 0 24 24" fill="none"><defs><clipPath id="rpClip"><circle cx="12" cy="12" r="9.5"/></clipPath></defs><circle cx="12" cy="12" r="9.5" fill="rgba(6,182,212,.14)" stroke="#38bdf8" stroke-width="1.5"/><g clip-path="url(#rpClip)"><path class="rp-wave" d="M-2 13.5Q1 10.8 4 13.5T10 13.5T16 13.5T22 13.5T28 13.5T34 13.5V23H-2Z" fill="#06b6d4" fill-opacity=".68" stroke="#67e8f9" stroke-width="1.2"/></g><circle class="rp-drop1" cx="9" cy="8.2" r="1.4" fill="#bae6fd"/><circle class="rp-drop2" cx="15.2" cy="7.2" r="1.1" fill="#67e8f9"/></svg></div><div class="ovr-txt-wrap"><span class="ovr-txt">Reservoir Irrigation Pump (Dilig)</span><span class="ovr-sub tnum" id="subResPump">AUTO: 30m ON / 10m OFF • Cont: 9:30 AM–3:30 PM</span></div></div><div class="sw"><div class="knob"></div></div></button>
            <button id="pValve" class="ovr-pill" onclick="togglePump('valve')"><div class="ovr-left"><div class="ovr-ico"><svg class="ico-svg" viewBox="0 0 24 24" fill="none"><path d="M2 10H22M12 10V21" stroke="#64748b" stroke-width="4.2" stroke-linecap="round"/><path d="M2 10H22M12 10V21" stroke="#0f172a" stroke-width="2.2" stroke-linecap="round"/><path class="vlv-flow" d="M3 10H12V21" stroke="#38bdf8" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"/><circle cx="12" cy="10" r="4.2" fill="#064e3b" stroke="#4ade80" stroke-width="1.4"/><line class="vlv-gate" x1="8.8" y1="10" x2="15.2" y2="10" stroke="#f8fafc" stroke-width="2" stroke-linecap="round"/><path d="M9.5 4.2H14.5M12 4.2V6" stroke="#38bdf8" stroke-width="1.6" stroke-linecap="round"/></svg></div><div class="ovr-txt-wrap"><span class="ovr-txt">NO Valve Diverter</span><span class="ovr-sub tnum" id="subValve">MAIN OPEN • Next: 60m</span></div></div><div class="sw"><div class="knob"></div></div></button>
            <button id="pTestNow" class="ovr-pill" onclick="togglePump('testnow')"><div class="ovr-left"><div class="ovr-ico"><svg class="ico-svg" viewBox="0 0 24 24" fill="none"><path d="M8.5 3H15.5M10 3V9.5L6.2 17.5A2.2 2.2 0 0 0 8.2 20.5H15.8A2.2 2.2 0 0 0 17.8 17.5L14 9.5V3" stroke="#67e8f9" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round"/><path d="M7.6 15.2H16.4L17.4 17.6A1.5 1.5 0 0 1 16 19.6H8A1.5 1.5 0 0 1 6.6 17.6Z" fill="#06b6d4" fill-opacity=".68"/><circle class="tb-b1" cx="10" cy="16.5" r="1.15" fill="#dcfce7"/><circle class="tb-b2" cx="13.8" cy="17.2" r="1.35" fill="#bae6fd"/><circle class="tb-b3" cx="11.9" cy="14.2" r=".95" fill="#4ade80"/></svg></div><div class="ovr-txt-wrap"><span class="ovr-txt">Test EC → pH Now</span><span class="ovr-sub tnum" id="subTestNow">EC (30s) → 3s → pH (30s)</span></div></div></button>
            <button id="pNutA" class="ovr-pill" onclick="togglePump('nuta')"><div class="ovr-left"><div class="ovr-ico"><svg class="ico-svg" viewBox="0 0 24 24" fill="none"><path d="M6 20.5H18" stroke="#38bdf8" stroke-width="2" stroke-linecap="round" stroke-opacity=".75"/><path class="pl-stem" d="M12 20V8.5" stroke="#4ade80" stroke-width="2" stroke-linecap="round"/><path class="pl-l" d="M12 14.5C8.2 14.5 5.6 12.2 5.8 9C8.8 9 11.4 11 12 14.5Z" fill="#38bdf8" fill-opacity=".78" stroke="#bae6fd" stroke-width="1.2" stroke-linejoin="round"/><path class="pl-r" d="M12 12.2C15.8 12.2 18.4 9.8 18.2 6.6C15.2 6.6 12.6 8.8 12 12.2Z" fill="#22c55e" fill-opacity=".78" stroke="#86efac" stroke-width="1.2" stroke-linejoin="round"/><path class="pl-top" d="M12 3.2C12 3.2 10 5.4 10 6.8A2 2 0 0 0 14 6.8C14 5.4 12 3.2 12 3.2Z" fill="#38bdf8" stroke="#e0f2fe" stroke-width="1"/></svg></div><div class="ovr-txt-wrap"><span class="ovr-txt">Nutrient A</span><span class="ovr-sub" id="subNutA">Auto Mix → Nut B (3s)</span></div></div><div class="sw"><div class="knob"></div></div></button>
            <button id="pNutB" class="ovr-pill" onclick="togglePump('nutb')"><div class="ovr-left"><div class="ovr-ico"><svg class="ico-svg" viewBox="0 0 24 24" fill="none"><path d="M6 20.5H18" stroke="#4ade80" stroke-width="2" stroke-linecap="round" stroke-opacity=".75"/><path class="pl-stem" d="M12 20V8" stroke="#86efac" stroke-width="2" stroke-linecap="round"/><path class="pl-l" d="M12 14.5C8.2 14.5 5.6 12.2 5.8 9C8.8 9 11.4 11 12 14.5Z" fill="#22c55e" fill-opacity=".82" stroke="#bbf7d0" stroke-width="1.2" stroke-linejoin="round"/><path class="pl-r" d="M12 12.2C15.8 12.2 18.4 9.8 18.2 6.6C15.2 6.6 12.6 8.8 12 12.2Z" fill="#10b981" fill-opacity=".85" stroke="#a7f3d0" stroke-width="1.2" stroke-linejoin="round"/><circle class="pl-top" cx="12" cy="5.6" r="2.2" fill="#4ade80" stroke="#dcfce7" stroke-width="1.1"/></svg></div><div class="ovr-txt-wrap"><span class="ovr-txt">Nutrient B</span><span class="ovr-sub" id="subNutB">Auto Mix → Nut A (3s)</span></div></div><div class="sw"><div class="knob"></div></div></button>
            <button id="pPhUp" class="ovr-pill" onclick="togglePump('phup')"><div class="ovr-left"><div class="ovr-ico"><svg class="ico-svg" viewBox="0 0 24 24" fill="none"><rect x="3.5" y="3.5" width="17" height="17" rx="5" fill="rgba(168,85,247,.16)" stroke="#c084fc" stroke-width="1.4"/><path class="ar-u1" d="M8 14.5L12 10.2L16 14.5" stroke="#e9d5ff" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"/><path class="ar-u2" d="M8 18L12 13.7L16 18" stroke="#a855f7" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"/></svg></div><div class="ovr-txt-wrap"><span class="ovr-txt">pH UP Dose</span><span class="ovr-sub" id="subPhUp">Alkaline Burst (3s)</span></div></div><div class="sw"><div class="knob"></div></div></button>
            <button id="pPhDown" class="ovr-pill" onclick="togglePump('phdown')"><div class="ovr-left"><div class="ovr-ico"><svg class="ico-svg" viewBox="0 0 24 24" fill="none"><rect x="3.5" y="3.5" width="17" height="17" rx="5" fill="rgba(245,158,11,.16)" stroke="#fbbf24" stroke-width="1.4"/><path class="ar-d1" d="M8 9.5L12 13.8L16 9.5" stroke="#fef3c7" stroke-width="2.2" stroke-linecap="round" stroke-linejoin="round"/><path class="ar-d2" d="M8 6L12 10.3L16 6" stroke="#f59e0b" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"/></svg></div><div class="ovr-txt-wrap"><span class="ovr-txt">pH DOWN Dose</span><span class="ovr-sub" id="subPhDn">Acidic Burst (3s)</span></div></div><div class="sw"><div class="knob"></div></div></button>
            <button id="pMixer" class="ovr-pill" onclick="togglePump('mixer')"><div class="ovr-left"><div class="ovr-ico"><svg class="ico-svg" viewBox="0 0 24 24" fill="none"><g class="vx-outer"><path d="M12 3.2A8.8 8.8 0 0 1 20.5 9.8" stroke="#38bdf8" stroke-width="2.2" stroke-linecap="round"/><path d="M19.8 16.4A8.8 8.8 0 0 1 9.5 20.4" stroke="#06b6d4" stroke-width="2.2" stroke-linecap="round"/><path d="M4.2 15.8A8.8 8.8 0 0 1 7.6 4.4" stroke="#67e8f9" stroke-width="2.2" stroke-linecap="round"/></g><g class="vx-inner"><path d="M12 6.8A5.2 5.2 0 0 1 17.1 11.4" stroke="#bae6fd" stroke-width="1.8" stroke-linecap="round"/><path d="M12 17.2A5.2 5.2 0 0 1 6.9 12.6" stroke="#4ade80" stroke-width="1.8" stroke-linecap="round"/></g><circle cx="12" cy="12" r="2.1" fill="#e0f2fe"/></svg></div><div class="ovr-txt-wrap"><span class="ovr-txt">Water Mixer</span><span class="ovr-sub">Reservoir Circulation</span></div></div><div class="sw"><div class="knob"></div></div></button>
            <button id="pMist" class="ovr-pill" onclick="togglePump('mist')"><div class="ovr-left"><div class="ovr-ico"><svg class="ico-svg" viewBox="0 0 24 24" fill="none"><path d="M9 3.5H15L14 7.5H10L9 3.5Z" fill="#c084fc" stroke="#f3e8ff" stroke-width="1.2" stroke-linejoin="round"/><g class="ms-p1"><circle cx="7.5" cy="12.5" r="1.4" fill="#d8b4fe"/><circle cx="5.5" cy="16.5" r="1.1" fill="#a855f7"/></g><g class="ms-p2"><circle cx="12" cy="12.2" r="1.5" fill="#e0f2fe"/><circle cx="12" cy="17.2" r="1.2" fill="#38bdf8"/></g><g class="ms-p3"><circle cx="16.5" cy="12.5" r="1.4" fill="#d8b4fe"/><circle cx="18.5" cy="16.5" r="1.1" fill="#a855f7"/></g></svg></div><div class="ovr-txt-wrap"><span class="ovr-txt">Misting Pump</span><span class="ovr-sub">Dry Humidity Control</span></div></div><div class="sw"><div class="knob"></div></div></button>
            <button id="pFan" class="ovr-pill" onclick="togglePump('fan')"><div class="ovr-left"><div class="ovr-ico"><svg class="ico-svg" viewBox="0 0 24 24" fill="none"><circle cx="12" cy="12" r="9.6" stroke="#38bdf8" stroke-opacity=".35" stroke-width="1.2"/><g class="fan-blades"><path d="M12 12C12 7.2 15.6 3.8 17.6 5.8C19.6 7.8 16.5 11.4 12 12ZM12 12C16.8 12 20.2 15.6 18.2 17.6C16.2 19.6 12.6 16.5 12 12ZM12 12C12 16.8 8.4 20.2 6.4 18.2C4.4 16.2 7.5 12.6 12 12ZM12 12C7.2 12 3.8 8.4 5.8 6.4C7.8 4.4 11.4 7.5 12 12Z" fill="#38bdf8" fill-opacity=".88" stroke="#bae6fd" stroke-width="1.1" stroke-linejoin="round"/></g><circle cx="12" cy="12" r="2.3" fill="#f8fafc"/></svg></div><div class="ovr-txt-wrap"><span class="ovr-txt">Exhaust Fan</span><span class="ovr-sub">Temp & Air Exchange</span></div></div><div class="sw"><div class="knob"></div></div></button>
            <button class="ovr-pill stop-btn" onclick="togglePump('stop')"><div class="ovr-left"><div class="ovr-ico" style="background:rgba(239,68,68,0.28);"><svg class="ico-svg" viewBox="0 0 24 24" fill="none"><circle class="stp-ring" cx="12" cy="12" r="10" stroke="#fca5a5" stroke-width="1.3" stroke-dasharray="3 2.5"/><polygon points="8.2,3.8 15.8,3.8 20.2,8.2 20.2,15.8 15.8,20.2 8.2,20.2 3.8,15.8 3.8,8.2" fill="#ef4444" stroke="#fecaca" stroke-width="1.3"/><rect x="8.8" y="8.8" width="6.4" height="6.4" rx="1.2" fill="#fff"/></svg></div><div class="ovr-txt-wrap"><span class="ovr-txt">Emergency Stop</span><span class="ovr-sub">Halt All Relays</span></div></div></button>
            <button id="pVoiceMute" class="ovr-pill on" onclick="togglePump('voice')"><div class="ovr-left"><div class="ovr-ico" id="icoVoice"><svg class="ico-svg" viewBox="0 0 24 24" fill="none"><path d="M4.5 9.5H8L12.8 5.5V18.5L8 14.5H4.5A1.2 1.2 0 0 1 3.3 13.3V10.7A1.2 1.2 0 0 1 4.5 9.5Z" fill="#4ade80" fill-opacity=".82" stroke="#dcfce7" stroke-width="1.2" stroke-linejoin="round"/><path class="sp-w1" d="M15.6 9.2A4 4 0 0 1 15.6 14.8" stroke="#86efac" stroke-width="1.8" stroke-linecap="round"/><path class="sp-w2" d="M18.2 6.8A7.2 7.2 0 0 1 18.2 17.2" stroke="#4ade80" stroke-width="1.8" stroke-linecap="round"/><line class="sp-slash" x1="4" y1="4" x2="20" y2="20" stroke="#f87171" stroke-width="2.2" stroke-linecap="round"/></svg></div><div class="ovr-txt-wrap"><span class="ovr-txt" id="txtVoice">Voice Alerts</span><span class="ovr-sub" id="subVoice">Human Voice Active</span></div></div><div class="sw"><div class="knob"></div></div></button>
            <button id="pTestVoice" class="ovr-pill" onclick="togglePump('testvoice')"><div class="ovr-left"><div class="ovr-ico"><svg class="ico-svg" viewBox="0 0 24 24" fill="none"><rect x="4.5" y="4" width="6.5" height="10.5" rx="3.2" fill="#38bdf8" fill-opacity=".75" stroke="#bae6fd" stroke-width="1.3"/><path d="M3 11.5A4.8 4.8 0 0 0 12.5 11.5M7.75 16.3V19.5M5.5 19.5H10" stroke="#94a3b8" stroke-width="1.5" stroke-linecap="round"/><rect class="eq-1" x="14.5" y="11" width="2" height="7" rx="1" fill="#4ade80"/><rect class="eq-2" x="17.5" y="7" width="2" height="11" rx="1" fill="#38bdf8"/><rect class="eq-3" x="20.5" y="10" width="2" height="8" rx="1" fill="#67e8f9"/></svg></div><div class="ovr-txt-wrap"><span class="ovr-txt">Test Speaker</span><span class="ovr-sub">Play Voice Sample</span></div></div></button>
          </div>
        </div>
        <div class="sub-rules">
          <label class="sub-chk"><input type="checkbox" id="chkAutoPH" checked onchange="updateSubAuto()"><span>Auto AI pH</span></label>
          <label class="sub-chk"><input type="checkbox" id="chkAutoEC" checked onchange="updateSubAuto()"><span>Auto AI Nutrient</span></label>
          <label class="sub-chk" style="color:#fde68a;"><input type="checkbox" id="chkSimMode" onchange="toggleSimMode()"><span>🧪 Test Sim Mode</span></label>
        </div>
      </div>

      <div class="glass-panel">
        <div>
          <div class="panel-head" style="flex-wrap:wrap;gap:6px;"><div class="panel-title"><span style="color:#38bdf8;">📊</span><span>Live Telemetry Trend</span></div><div style="display:flex;gap:6px;align-items:center;"><button type="button" class="view-btn" onclick="switchTab('records')">☁️ Records →</button><button type="button" class="view-btn tnum" id="uptimeText" onclick="switchTab('timers')">AI &amp; Cal →</button></div></div>
          <div class="legend-row">
            <div class="leg-item"><span class="leg-dot" style="background:#38bdf8;"></span>pH</div>
            <div class="leg-item"><span class="leg-dot" style="background:#4ade80;"></span>EC</div>
            <div class="leg-item"><span class="leg-dot" style="background:#f59e0b;"></span>Temp</div>
            <div class="leg-item"><span class="leg-dot" style="background:#a855f7;"></span>Humidity</div>
          </div>
          <div class="canvas-wrap"><canvas id="trendCanvas"></canvas></div>
        </div>
        <div class="axis-time tnum"><span>History Window</span><span id="hwBadges">ADS1 • ADS2 • LCD • RTC</span><span>Now</span></div>
      </div>
    </div>
  </main>

  <section id="page-records" class="page">
    <div class="glass-panel" style="margin-bottom:12px;">
      <div class="panel-head" style="flex-wrap:wrap;gap:6px;">
        <div class="panel-title">☁️ Cloud &amp; Local Records</div>
        <span class="t-badge tnum" id="recSyncBadge">READY</span>
      </div>
      <div class="rec-toolbar">
        <div class="rec-seg" role="tablist" aria-label="Record period">
          <button type="button" id="recMode-day" class="active" onclick="setRecMode('day')">Day</button>
          <button type="button" id="recMode-week" onclick="setRecMode('week')">Week</button>
          <button type="button" id="recMode-month" onclick="setRecMode('month')">Month</button>
          <button type="button" id="recMode-all" onclick="setRecMode('all')">All Months</button>
        </div>
        <div class="rec-nav-row" id="recNavRow">
          <button type="button" class="rec-step-btn" id="recPrevBtn" onclick="stepRecPeriod(-1)" title="Previous">◀</button>
          <div class="rec-picker-wrap">
            <input type="date" id="recDateInput" onchange="onRecDatePick()" style="display:block;">
            <select id="recMonthSelect" onchange="onRecMonthPick()" style="display:none;"></select>
            <div id="recAllLabel" style="display:none;height:36px;line-height:36px;text-align:center;font-size:.78rem;font-weight:800;color:#bae6fd;background:rgba(3,18,12,.92);border:1px solid rgba(56,189,248,.45);border-radius:10px;">All Saved Months</div>
          </div>
          <button type="button" class="rec-step-btn" id="recNextBtn" onclick="stepRecPeriod(1)" title="Next">▶</button>
        </div>
        <div style="display:grid;grid-template-columns:1fr 1fr;gap:6px;">
          <button type="button" class="rec-act-btn" onclick="loadRecordsView(true)" title="Reload via ESP32">🔄 Sync from Cloud</button>
          <button type="button" class="rec-act-btn green" onclick="exportRecordsCsv()" title="Download CSV for Excel">📥 Export CSV (Excel)</button>
        </div>
        <div class="rec-period-lbl">
          <span id="recPeriodTitle" class="tnum">Loading records...</span>
          <span id="recSampleMeta" class="tnum" style="color:#7dd3fc;">--</span>
        </div>
      </div>
      <div id="recNoticeBox" class="rec-notice"></div>
      <div id="recCsvBox" class="rec-csv-box">
        <div style="display:flex;justify-content:space-between;align-items:center;gap:6px;font-size:.71rem;font-weight:800;color:#86efac;">
          <span id="recCsvHint">📋 CSV Copy (para sa Captive Portal)</span>
          <button type="button" onclick="document.getElementById('recCsvBox').style.display='none'" style="background:none;border:none;color:#cbd5e1;font-weight:800;cursor:pointer;">✕</button>
        </div>
        <textarea id="recCsvText" readonly></textarea>
        <button type="button" class="rec-act-btn green" style="width:100%;" onclick="copyRecCsvFallback()">📋 Copy CSV Text</button>
      </div>

      <div class="rec-kpi-grid">
        <div class="rec-kpi cyan">
          <div class="rec-kpi-top"><span>💧 Avg pH</span><span class="t-badge" id="rkPhBadge">--</span></div>
          <div class="rec-kpi-val tnum" id="rkPhVal">--</div>
          <div class="rec-kpi-sub tnum" id="rkPhSub">Min -- • Max --</div>
        </div>
        <div class="rec-kpi">
          <div class="rec-kpi-top"><span>🌿 Avg EC</span><span class="t-badge" id="rkEcBadge">--</span></div>
          <div class="rec-kpi-val tnum" id="rkEcVal">--</div>
          <div class="rec-kpi-sub tnum" id="rkEcSub">-- PPM • Min --</div>
        </div>
        <div class="rec-kpi amber">
          <div class="rec-kpi-top"><span>🌡️ Avg Temp</span><span class="t-badge" id="rkTempBadge">--</span></div>
          <div class="rec-kpi-val tnum" id="rkTempVal">--</div>
          <div class="rec-kpi-sub tnum" id="rkTempSub">Min -- • Max --</div>
        </div>
        <div class="rec-kpi purple">
          <div class="rec-kpi-top"><span>💨 Avg Hum</span><span class="t-badge" id="rkHumBadge">--</span></div>
          <div class="rec-kpi-val tnum" id="rkHumVal">--</div>
          <div class="rec-kpi-sub tnum" id="rkHumSub">Min -- • Max --</div>
        </div>
      </div>

      <div class="rec-stats-strip tnum">
        <div class="rec-stat-chip"><span class="v" id="rsOkPct" style="color:#4ade80;">--%</span><span class="k">🎯 In-Target</span></div>
        <div class="rec-stat-chip"><span class="v" id="rsTests" style="color:#38bdf8;">0</span><span class="k">🧪 Auto Tests</span></div>
        <div class="rec-stat-chip"><span class="v" id="rsDEc" style="color:#86efac;">0</span><span class="k">⚡ Nut A/B</span></div>
        <div class="rec-stat-chip"><span class="v" id="rsDPhU" style="color:#fde68a;">0</span><span class="k">⬆️ pH UP</span></div>
        <div class="rec-stat-chip"><span class="v" id="rsDPhD" style="color:#fca5a5;">0</span><span class="k">⬇️ pH DOWN</span></div>
        <div class="rec-stat-chip"><span class="v" id="rsLowW" style="color:#f87171;">0</span><span class="k">🛡️ Low Water</span></div>
      </div>
    </div>

    <div class="glass-panel" style="margin-bottom:12px;">
      <div class="panel-head" style="flex-wrap:wrap;gap:6px;">
        <div class="panel-title">📈 Average Trend &amp; Target Band</div>
        <div class="rec-metric-toggle">
          <button type="button" id="recMet-water" class="active" onclick="setRecMetric('water')">pH &amp; EC</button>
          <button type="button" id="recMet-climate" onclick="setRecMetric('climate')">Temp &amp; RH</button>
        </div>
      </div>
      <div class="legend-row" id="recLegendRow">
        <div class="leg-item"><span class="leg-dot" style="background:#38bdf8;"></span>pH (Left)</div>
        <div class="leg-item"><span class="leg-dot" style="background:#4ade80;"></span>EC mS/cm (Right)</div>
        <div class="leg-item"><span class="leg-dot" style="background:rgba(56,189,248,.32);border:1px dashed #38bdf8;"></span>pH Target Band</div>
      </div>
      <div class="rec-canvas-wrap"><canvas id="recCanvas"></canvas></div>
      <div class="rec-chart-tip tnum" id="recChartTip">I-tap o i-drag sa graph para makita ang eksaktong reading.</div>
    </div>

    <div class="page-grid-2">
      <div class="glass-panel" style="margin-bottom:12px;">
        <div class="panel-head"><div class="panel-title">🥬 Lettuce Propagation Insight</div><span class="t-badge" id="recScoreBadge">--</span></div>
        <p class="panel-desc" style="margin-bottom:6px;">Awtomatikong gabay kung saan mag-a-adjust base sa average pH, EC, Temp, Humidity, at dalas ng dosing sa napiling period:</p>
        <div class="rec-insight-list" id="recInsightList"></div>
      </div>

      <div class="glass-panel" id="recBreakdownPanel" style="margin-bottom:12px;display:none;">
        <div class="panel-head"><div class="panel-title" id="recBreakTitle">📅 Daily Breakdown</div><span class="t-badge">TAP ROW TO OPEN</span></div>
        <div class="table-wrap" style="max-height:360px;overflow-y:auto;">
          <table>
            <thead><tr><th>Date</th><th>Avg pH</th><th>Avg EC</th><th>Temp</th><th>Doses</th><th>OK%</th></tr></thead>
            <tbody id="recBreakTbody"></tbody>
          </table>
        </div>
      </div>

      <div class="glass-panel" id="recEventsPanel" style="margin-bottom:12px;">
        <div class="panel-head"><div class="panel-title">📝 Mga Ganap (Activity Log)</div><span class="t-badge tnum" id="recEvtCount">0</span></div>
        <div class="rec-filter-row">
          <button type="button" class="rec-flt active" onclick="setRecEvtFilter('ALL',this)">All</button>
          <button type="button" class="rec-flt" onclick="setRecEvtFilter('TEST',this)">Tests</button>
          <button type="button" class="rec-flt" onclick="setRecEvtFilter('DOSE',this)">Dosing</button>
          <button type="button" class="rec-flt" onclick="setRecEvtFilter('CLIM',this)">Climate</button>
          <button type="button" class="rec-flt" onclick="setRecEvtFilter('SAFE',this)">Safety</button>
          <button type="button" class="rec-flt" onclick="setRecEvtFilter('MAN',this)">Manual</button>
        </div>
        <div class="rec-evt-list" id="recEvtList"></div>
        <details style="margin-top:10px;padding:8px 10px;border-radius:11px;background:rgba(2,14,8,.82);border:1px solid rgba(52,211,153,.24);">
          <summary style="cursor:pointer;font-size:.72rem;font-weight:800;color:#7dd3fc;">🔎 View Timestamped Sensor Readings (<span id="recRawCount">0</span>)</summary>
          <div class="table-wrap" style="max-height:240px;overflow-y:auto;margin-top:8px;">
            <table>
              <thead><tr><th>Time</th><th>Type</th><th>pH</th><th>EC (PPM)</th><th>Temp</th><th>RH</th></tr></thead>
              <tbody id="recRawTbody"></tbody>
            </table>
          </div>
        </details>
      </div>
    </div>
  </section>

  <section id="page-timers" class="page">
    <div class="page-grid-2">
      <div class="glass-panel">
        <div class="panel-head"><div class="panel-title">🔬 Live Probe Monitor & Calibration</div><span class="t-badge">LIVE 1s</span></div>
        <p class="panel-desc">Tingnan ang eksaktong live reading sa ibaba. I-type ang <b>Desired Result</b> (mula sa Bluelab meter o buffer solution) at i-tap ang Match button.</p>
        <div class="live-cal-grid">
          <div class="live-box">
            <div class="live-box-lbl">LIVE pH PROBE</div>
            <div class="live-box-val tnum"><span id="calLivePH">0.00</span> <small style="font-size:.75rem;color:#38bdf8;">pH</small></div>
            <div class="live-box-sub tnum" id="calLivePhOff">Offset: 0.00</div>
          </div>
          <div class="live-box tds">
            <div class="live-box-lbl">LIVE EC / TDS PROBE</div>
            <div class="live-box-val tnum"><span id="calLiveEC">0.00</span> <small style="font-size:.75rem;color:#4ade80;">EC</small></div>
            <div class="live-box-sub tnum"><span id="calLivePPM">0</span> PPM (700)</div>
          </div>
        </div>
        <div style="margin:6px 0 8px 0;font-size:0.76rem;font-weight:800;color:#38bdf8;">🎯 Editable Desired Result</div>
        <div class="row">
          <div class="fg"><label>Desired pH Result</label><input type="number" step="0.01" id="inDesPH" value="6.00"></div>
          <div class="fg" style="display:flex;align-items:flex-end;"><button class="btn-neon btn-cyan" style="margin:0;" onclick="matchPH()">🎯 Match Live pH</button></div>
        </div>
        <div class="row">
          <div class="fg"><label>Desired TDS Result (PPM x700)</label><input type="number" step="1" id="inDesPPM" value="987"></div>
          <div class="fg" style="display:flex;align-items:flex-end;"><button class="btn-neon" style="margin:0;" onclick="matchTDS()">🎯 Match Live TDS</button></div>
        </div>
        <div style="margin:12px 0 8px 0;padding-top:10px;border-top:1px solid rgba(52,211,153,0.22);font-size:0.76rem;font-weight:800;color:#a7f3d0;">🧪 3-Point pH Buffer Calibration (4.01 / 6.86 / 9.18)</div>
        <div class="row-3">
          <div class="fg"><label>🔴 Acid</label><input type="number" step="0.01" id="inCalPhRef2" value="4.01"></div>
          <div class="fg"><label>🟢 Neutral</label><input type="number" step="0.01" id="inCalPhRef1" value="6.86"></div>
          <div class="fg"><label>🔵 Alkaline</label><input type="number" step="0.01" id="inCalPhRef3" value="9.18"></div>
        </div>
        <div class="row-3" style="margin-bottom:12px;">
          <button class="btn-neon btn-red" style="margin:0;" onclick="calibrate('ph401')">Cal 4.01</button>
          <button class="btn-neon" style="margin:0;" onclick="calibrate('ph686')">Cal 6.86</button>
          <button class="btn-neon btn-blue" style="margin:0;" onclick="calibrate('ph918')">Cal 9.18</button>
        </div>
        <div style="margin:10px 0 8px 0;padding-top:10px;border-top:1px solid rgba(52,211,153,0.22);font-size:0.76rem;font-weight:800;color:#fde68a;">🌡️ SEN0244 Factor & 0-5V Analog Transmitter Scale</div>
        <div class="row">
          <div class="fg"><label>EC Ref (mS/cm)</label><input type="number" step="0.01" id="inEcRef" value="1.41"></div>
          <div class="fg"><label>EC K-Value Factor</label><input type="number" step="0.001" id="inCalEcK" value="1.000"></div>
        </div>
        <div class="row">
          <div class="fg"><label>Water Temp Comp (°C)</label><input type="number" step="0.5" id="inWaterTemp" value="25.0"></div>
          <div class="fg"><label>Analog Max V (2.5=10k Div)</label><input type="number" step="0.05" id="inSensMaxV" value="2.50"></div>
        </div>
        <div class="row">
          <div class="fg"><label>Temp Min (°C)</label><input type="number" step="0.5" id="inCalTempMin" value="-40.0"></div>
          <div class="fg"><label>Temp Max (°C)</label><input type="number" step="0.5" id="inCalTempMax" value="80.0"></div>
        </div>
        <button class="btn-neon btn-dark" onclick="saveManualCalibration()">💾 Save Calibration & Analog Scale</button>
      </div>

      <div>
        <div class="glass-panel" style="margin-bottom:14px;">
          <div class="panel-head"><div class="panel-title">🌊 Reservoir Irrigation Pump Schedule</div><span class="t-badge tnum" id="resSchedBadge">AUTO</span></div>
          <div class="row"><div class="fg"><label>Cycle ON (min)</label><input type="number" id="inResOnMin" value="30"></div><div class="fg"><label>Cycle OFF (min)</label><input type="number" id="inResOffMin" value="10"></div></div>
          <div class="row"><div class="fg"><label>Continuous Start</label><input type="time" id="inResStart" value="09:30"></div><div class="fg"><label>Continuous End</label><input type="time" id="inResEnd" value="15:30"></div></div>
          <div style="margin:6px 0 10px 0;padding:9px 11px;border-radius:12px;background:rgba(3,18,12,.82);border:1px solid rgba(52,211,153,.32);display:flex;justify-content:space-between;align-items:center;gap:8px;flex-wrap:wrap;">
            <label class="sub-chk" style="font-size:.74rem;"><input type="checkbox" id="chkFloatSw" onchange="toggleFloatSw()"> 🛡️ Low-Water Float Switch (GPIO 4, NC)</label>
            <span class="t-badge tnum" id="floatStatBadge">OFF • Pin4: --</span>
          </div>
          <button class="btn-neon" onclick="saveConfig()">💾 Save Reservoir Schedule & Timers</button>
        </div>

        <div class="glass-panel" style="margin-bottom:14px;">
          <div class="panel-head"><div class="panel-title">🚰 Hourly NO Valve Diverter & Seq Test</div><span class="t-badge tnum" id="valveSchedBadge">60m</span></div>
          <div class="row"><div class="fg"><label>Auto Test Interval (min)</label><input type="number" id="inValveInt" value="60"></div><div class="fg"><label>Valve Pre-Test Delay (sec)</label><input type="number" id="inValveDel" value="10"></div></div>
          <div class="row"><div class="fg"><label>EC / pH Sampling (sec each)</label><input type="number" id="inValveTst" value="30"></div><div class="fg"><label>Max Dose Cycles (each)</label><input type="number" id="inMaxCycles" value="5"></div></div>
          <div class="fg" style="margin-bottom:10px;"><label>🛡️ Manual Valve Coil Auto-OFF Limit (1–30 min)</label><input type="number" id="inValveMaxMin" min="1" max="30" value="10"></div>
          <button class="btn-neon" onclick="saveConfig()">💾 Save Valve Test Schedule</button>
        </div>

        <div class="glass-panel" style="margin-bottom:14px;">
          <div class="panel-head"><div class="panel-title">⏱️ Dosing & Climate Timers</div></div>
          <div class="row"><div class="fg"><label>Sensor Read (sec)</label><input type="number" id="inSensSec"></div><div class="fg"><label>Nut A/B Dose (sec)</label><input type="number" id="inDose"></div></div>
          <div class="row"><div class="fg"><label>pH UP (sec, 0=OFF)</label><input type="number" id="inPhUpDose"></div><div class="fg"><label>pH DOWN (sec, 0=OFF)</label><input type="number" id="inPhDnDose"></div></div>
          <div class="row"><div class="fg"><label>Mixing (sec, 240=4m)</label><input type="number" id="inMix"></div><div class="fg"><label>Manual Lockout (min)</label><input type="number" id="inWait"></div></div>
          <div class="row"><div class="fg"><label>Mist Spray (sec)</label><input type="number" id="inMistSec"></div><div class="fg"><label>Mist Cooldown (sec)</label><input type="number" id="inMistCool"></div></div>
          <div class="row"><div class="fg"><label>Fan Override (sec)</label><input type="number" id="inFanSec"></div><div class="fg"><label>Telegram Interval (min)</label><input type="number" id="inTgInt"></div></div>
        </div>

        <div class="glass-panel">
          <div class="panel-head"><div class="panel-title">🎯 AI Target Thresholds & Commercial Cloud</div></div>
          <div class="row"><div class="fg"><label>EC Min (mS/cm)</label><input type="number" step="0.1" id="inEcMin"></div><div class="fg"><label>EC Max (mS/cm)</label><input type="number" step="0.1" id="inEcMax"></div></div>
          <div class="row"><div class="fg"><label>pH Min</label><input type="number" step="0.1" id="inPhMin"></div><div class="fg"><label>pH Max</label><input type="number" step="0.1" id="inPhMax"></div></div>
          <div class="row"><div class="fg"><label>Fan ON Temp (°C)</label><input type="number" step="0.5" id="inFanOn" value="29.0"></div><div class="fg"><label>Fan OFF Temp (°C)</label><input type="number" step="0.5" id="inFanOff" value="27.0"></div></div>
          <div class="row"><div class="fg"><label>Mist ON — Dry (% RH)</label><input type="number" step="1" id="inMistOn" value="35"></div><div class="fg"><label>Mist OFF — Perfect (% RH)</label><input type="number" step="1" id="inMistOff" value="55"></div></div>
          <div class="fg" style="margin-bottom:10px;"><label>Telegram Chat ID</label><input type="text" id="inTgChat"></div>
          <div class="fg" style="margin-bottom:10px;"><label>Telegram Bot Token</label><input type="text" id="inTgToken"></div>
          <div class="fg" style="margin-bottom:10px;"><label>Firebase Realtime DB URL</label><input type="text" id="inFbUrl" placeholder="https://your-db.firebaseio.com"></div>
          <div class="fg" style="margin-bottom:10px;"><label>☁️ Cloud History Log Interval (Firebase Records)</label><select id="inLogMin" style="width:100%;padding:10px;border-radius:10px;background:rgba(3,18,12,.9);border:1px solid rgba(52,211,153,.4);color:#fff;font-weight:700;"><option value="5">Every 5 min (High Detail)</option><option value="15" selected>Every 15 min (Recommended • ~2.5MB/yr)</option><option value="30">Every 30 min</option><option value="60">Every 60 min (Hourly)</option><option value="0">Auto Tests &amp; Events Only</option></select></div>
          <div class="fg" style="margin-bottom:10px;"><label>Firebase Web API Key (Blank = Open Bench Test)</label><input type="text" id="inFbApiKey" placeholder="AIzaSy..."></div>
          <div class="row"><div class="fg"><label>Firebase Auth Email</label><input type="email" id="inFbEmail" placeholder="client1@SmartHydro.com"></div><div class="fg"><label>Firebase Auth Password</label><input type="password" id="inFbPass" placeholder="Blank = keep current"></div></div>
          <button class="btn-neon" onclick="saveConfig()">💾 Save All Timers & Cloud Auth</button>
          <button class="btn-neon btn-dark" onclick="sendTestReport()">📨 Send Telegram AI Report Now</button>
        </div>
      </div>
    </div>
  </section>

  <section id="page-crop" class="page">
    <div class="glass-panel">
      <div class="panel-head"><div class="panel-title">🌱 Log New Seed Sowing Batch</div><span class="t-badge">14d Box • 30–35d Harvest</span></div>
      <div class="row"><div class="fg"><label>Batch Code</label><input type="text" id="bCode" placeholder="OLM-W1"></div><div class="fg"><label>Crop Variety</label><input type="text" id="bCrop" placeholder="Olmetie Lettuce"></div></div>
      <div class="row"><div class="fg"><label>Date Sown</label><input type="date" id="bDate"></div><div class="fg"><label>Time Sown</label><input type="time" id="bTime"></div></div>
      <div class="row"><div class="fg"><label>Quantity (Seedlings)</label><input type="number" id="bQty" placeholder="120"></div><div class="fg" style="display:flex;align-items:flex-end;"><button class="btn-neon" style="margin:0;" onclick="addBatch()">+ Save Seed Batch</button></div></div>

      <div id="batchInspector" class="batch-inspector">
        <div style="display:flex;justify-content:space-between;align-items:center;margin-bottom:6px;"><div style="font-size:0.9rem;font-weight:800;color:#4ade80;" id="biTitle">🔍 BATCH DETAILS</div><button onclick="document.getElementById('batchInspector').style.display='none'" style="background:none;border:none;color:#cbd5e1;font-size:0.82rem;font-weight:700;cursor:pointer;">✕ Close</button></div>
        <div class="bi-progress-wrap"><div class="bi-progress-bar" id="biProgBar"></div></div>
        <div class="bi-row"><span class="bi-lbl">Batch Code & Crop:</span><span class="bi-val" id="biCrop">--</span></div>
        <div class="bi-row"><span class="bi-lbl">Quantity Sown:</span><span class="bi-val tnum" id="biQty">--</span></div>
        <div class="bi-row"><span class="bi-lbl">🌱 Date & Time Sown:</span><span class="bi-val tnum" id="biSown">--</span></div>
        <div class="bi-row"><span class="bi-lbl">📦 Transplant (Day 14):</span><span class="bi-val tnum" style="color:#38bdf8;" id="biTrans">--</span></div>
        <div class="bi-row"><span class="bi-lbl">🥬 Harvest Start (Day 30):</span><span class="bi-val tnum" style="color:#4ade80;" id="biHarv30">--</span></div>
        <div class="bi-row"><span class="bi-lbl">🏆 Full Harvest (Day 35):</span><span class="bi-val tnum" style="color:#fde68a;" id="biHarv35">--</span></div>
        <div class="bi-row"><span class="bi-lbl">⏳ Current Stage:</span><span class="bi-val" id="biStatus">--</span></div>
        <button type="button" class="btn-neon btn-cyan" style="margin-top:10px;font-size:.76rem;" onclick="openInspectedBatchHistory()">📊 View Sowing Month in Records</button>
      </div>

      <div class="table-wrap">
        <table id="batchTable">
          <thead><tr><th>Batch Code</th><th>Crop</th><th>Qty</th><th>Stage (30–35d)</th><th style="text-align:right;">Action</th></tr></thead>
          <tbody id="batchTbody"><tr><td colspan="5" style="text-align:center;padding:18px;color:#94a3b8;">No active crop batches logged yet.</td></tr></tbody>
        </table>
      </div>
    </div>
  </section>

  <section id="page-net" class="page">
    <div class="page-grid-2">
      <div>
        <div class="glass-panel" style="margin-bottom:14px;">
          <div class="panel-head"><div class="panel-title">🔐 Unit Device ID, Admin & AP Hotspot</div></div>
          <p class="panel-desc">Active Firebase Path: <code id="lblFbPath" style="color:#7dd3fc;">/SmartHydro/devices/HS_---</code></p>
          <div id="localTodayRecBox" class="tnum" style="padding:9px 11px;border-radius:11px;background:rgba(3,18,12,.85);border:1px solid rgba(56,189,248,.35);font-size:.73rem;color:#cbd5e1;margin-bottom:8px;line-height:1.45;">☁️ <b>Today (Local Rollup):</b> Waiting...</div>
          <button type="button" class="btn-neon btn-cyan" style="margin:0 0 10px 0;font-size:.75rem;" onclick="switchTab('records')">📊 Open Full Records →</button>
          <div class="fg" style="margin-bottom:10px;"><label>Unique Unit Device ID (Commercial Multi-Client)</label><input type="text" id="inDevId" placeholder="HS_FARM01"></div>
          <div class="row"><div class="fg"><label>Admin Username</label><input type="text" id="inWebUser"></div><div class="fg"><label>New Admin Password</label><input type="password" id="inWebPass" placeholder="Blank = keep current"></div></div>
          <div class="row"><div class="fg"><label>Hotspot AP SSID</label><input type="text" id="inApSsid"></div><div class="fg"><label>New AP Password (8+ chars)</label><input type="password" id="inApPass" placeholder="Blank = keep current"></div></div>
          <button class="btn-neon" onclick="saveAdminAp()">🔐 Update Device ID, Admin & AP</button>
        </div>

        <div class="glass-panel">
          <div class="panel-head"><div class="panel-title">🕒 System Clock & DS3231 RTC (Manila)</div><span class="t-badge warn tnum" id="rtcStatBadge">CHECKING</span></div>
          <div id="rtcStatBox" class="tnum" style="padding:9px 11px;border-radius:11px;background:rgba(3,18,12,.85);border:1px solid rgba(52,211,153,.3);font-size:.76rem;color:#cbd5e1;margin-bottom:10px;font-weight:700;">🕒 Manila (UTC+8): --</div>
          <p class="panel-desc">Naka-save sa <b>DS3231 Hardware RTC (0x68, CR2032 battery)</b> para eksakto pa rin ang Manila time kahit mag-brownout, mag-restart, o 100% offline.</p>
          <button class="btn-neon btn-cyan" style="margin-top:0;margin-bottom:10px;" onclick="syncClockFromPhone()">📱 Sync Clock & DS3231 to Phone Time</button>
          <div class="row"><div class="fg"><label>Manila Date (YYYY-MM-DD)</label><input type="date" id="inManilaDate"></div><div class="fg"><label>Manila Time (UTC+8)</label><input type="time" id="inManilaTime"></div></div>
          <button class="btn-neon btn-dark" onclick="setManualManilaTime()">💾 Set Manual Manila Time (UTC+8)</button>
        </div>
      </div>
      <div>
        <div class="glass-panel" style="margin-bottom:14px;">
          <div class="panel-head"><div class="panel-title">🌐 Connect to Farm WiFi Router</div><span class="t-badge warn tnum" id="wifiStatBadge">OFFLINE</span></div>
          <div id="wifiStatBox" class="tnum" style="padding:9px 11px;border-radius:11px;background:rgba(3,18,12,.85);border:1px solid rgba(52,211,153,.3);font-size:.75rem;color:#cbd5e1;margin-bottom:10px;font-weight:700;">📡 Router Status: Checking...</div>
          <button class="btn-neon btn-dark" style="margin-bottom:10px;margin-top:0;" onclick="scanWifi()">📡 Scan Nearby WiFi Networks</button>
          <div id="wifiList" style="max-height:150px;overflow-y:auto;border:1px solid rgba(52,211,153,0.3);border-radius:10px;margin-bottom:10px;"></div>
          <div class="row"><div class="fg"><label>Router WiFi SSID</label><input type="text" id="inSsid"></div><div class="fg"><label>Router Password</label><input type="password" id="inPass"></div></div>
          <button class="btn-neon" onclick="saveWifi()">🔗 Save & Connect Router</button>
        </div>

        <div class="glass-panel" style="margin-bottom:14px;">
          <div class="panel-head"><div class="panel-title">🎙️ Offline Voice MP3 Uploader</div><span class="t-badge tnum" id="vFsBadge">LittleFS</span></div>
          <p class="panel-desc"><b>Priority:</b> Babasahin muna ng speaker ang na-upload na offline <code>.mp3</code>. Kung walang file ang slot, saka lang gagamit ng Online TTS (kung may Wi-Fi).</p>
          <div class="fg" style="margin-bottom:10px;">
            <label>Select Logic Voice Slot</label>
            <select id="vSlot">
              <option value="test.mp3">Test Speaker Sample (test.mp3)</option>
              <option value="boot.mp3">System Boot Ready (boot.mp3)</option>
              <option value="voice_on.mp3">Voice Alerts Enabled (voice_on.mp3)</option>
              <option value="stop.mp3">Emergency Stop (stop.mp3)</option>
              <option value="res_on.mp3">Reservoir Pump ON (res_on.mp3)</option>
              <option value="res_off.mp3">Reservoir Pump OFF (res_off.mp3)</option>
              <option value="valve_on.mp3">Solenoid Valve Manual ON (valve_on.mp3)</option>
              <option value="valve_off.mp3">Solenoid Valve OFF (valve_off.mp3)</option>
              <option value="valve_divert.mp3">Auto Test: Valve Diverting (valve_divert.mp3)</option>
              <option value="test_ec.mp3">Auto Test: Testing EC (test_ec.mp3)</option>
              <option value="test_ph.mp3">Auto Test: Testing pH (test_ph.mp3)</option>
              <option value="ec_low.mp3">Auto EC Low -> Dosing Nut A (ec_low.mp3)</option>
              <option value="ec_ok.mp3">EC Target Reached -> pH in 3s (ec_ok.mp3)</option>
              <option value="ec_limit.mp3">EC Max Dose Limit Warning (ec_limit.mp3)</option>
              <option value="ph_low.mp3">Auto pH Low -> Dosing pH UP (ph_low.mp3)</option>
              <option value="ph_high.mp3">Auto pH High -> Dosing pH DOWN (ph_high.mp3)</option>
              <option value="ph_limit.mp3">pH Max Dose Limit Warning (ph_limit.mp3)</option>
              <option value="test_done.mp3">Water Test Complete / Optimal (test_done.mp3)</option>
              <option value="retest_ec.mp3">Mixing Done -> Retest EC (retest_ec.mp3)</option>
              <option value="retest_ph.mp3">Mixing Done -> Retest pH (retest_ph.mp3)</option>
              <option value="dose_nuta.mp3">Dosing Nutrient A (dose_nuta.mp3)</option>
              <option value="dose_nutb.mp3">Dosing Nutrient B (dose_nutb.mp3)</option>
              <option value="dose_phup.mp3">Manual Dosing pH UP (dose_phup.mp3)</option>
              <option value="dose_phdn.mp3">Manual Dosing pH DOWN (dose_phdn.mp3)</option>
              <option value="mixing.mp3">Mixing Reservoir (mixing.mp3)</option>
              <option value="mix_off.mp3">Mixer Turned OFF (mix_off.mp3)</option>
              <option value="mix_done.mp3">Manual Mix Complete (mix_done.mp3)</option>
              <option value="mist_on.mp3">Misting Pump Manual ON (mist_on.mp3)</option>
              <option value="mist_auto.mp3">Dry Humidity Auto Misting ON (mist_auto.mp3)</option>
              <option value="mist_off.mp3">Misting Pump OFF / Perfect RH (mist_off.mp3)</option>
              <option value="fan_on.mp3">Exhaust Fan ON (fan_on.mp3)</option>
              <option value="fan_off.mp3">Exhaust Fan OFF (fan_off.mp3)</option>
              <option value="cal_ok.mp3">Calibration Saved (cal_ok.mp3)</option>
              <option value="batch_new.mp3">New Seed Batch Logged (batch_new.mp3)</option>
              <option value="transplant.mp3">Day 14 Transplant Alert (transplant.mp3)</option>
              <option value="harvest.mp3">Day 30 Harvest Ready Alert (harvest.mp3)</option>
              <option value="low_water.mp3">Low Water Tank Safety Halt (low_water.mp3)</option>
              <option value="water_ok.mp3">Reservoir Water Level Restored (water_ok.mp3)</option>
            </select>
          </div>
          <input type="file" id="vFile" accept=".mp3,audio/mpeg" style="display:none" onchange="voiceFilePicked()">
          <button type="button" class="btn-neon btn-dark" style="margin-top:0;border-style:dashed;" onclick="document.getElementById('vFile').click()">📂 Tap to Pick .mp3 File</button>
          <div id="vFileName" style="font-size:.73rem;color:#cbd5e1;margin:8px 0;text-align:center;word-break:break-all;">No MP3 selected</div>
          <div id="vProgWrap" style="display:none;width:100%;background:#020c06;border-radius:99px;height:10px;margin-bottom:8px;overflow:hidden;border:1px solid #10b981;"><div id="vProgBar" style="width:0%;height:100%;background:linear-gradient(90deg,#059669,#4ade80);"></div></div>
          <button type="button" id="vUpBtn" class="btn-neon" onclick="uploadVoiceMp3()">⬆️ Upload Offline MP3</button>
          <div id="vStat" style="font-size:.74rem;color:#6ee7b7;margin-top:6px;text-align:center;font-weight:700;"></div>
          <div id="vList" style="margin-top:10px;border:1px solid rgba(52,211,153,.24);border-radius:12px;background:rgba(3,14,9,.5);max-height:220px;overflow-y:auto;"></div>
        </div>

        <div class="glass-panel">
          <div class="panel-head"><div class="panel-title">📦 OTA Firmware Update</div></div>
          <p class="panel-desc">Upload a compiled <code>.bin</code> firmware image over WiFi.</p>
          <button class="btn-neon btn-dark" onclick="openOta()">☁️ Open OTA Firmware Uploader</button>
        </div>
      </div>
    </div>
  </section>

  <footer style="text-align:center;margin-top:16px;padding:12px 8px 4px 8px;border-top:1px solid rgba(52,211,153,.2);font-size:.72rem;color:#94a3b8;font-weight:600;">
    Engineered by <span style="color:#4ade80;font-weight:800;">JERICK CORTAVISTA</span> • SmartHydro Pro S3
  </footer>
</div>

<nav class="bottom-nav">
  <div class="nav-tab active" id="nav-dash" onclick="switchTab('dash')"><svg viewBox="0 0 24 24"><path d="M3 10.5L12 3l9 7.5V20a1 1 0 0 1-1 1h-5v-6H9v6H4a1 1 0 0 1-1-1v-9.5z"/></svg><span>Dashboard</span></div>
  <div class="nav-tab" id="nav-records" onclick="switchTab('records')"><svg viewBox="0 0 24 24"><path d="M3 3v18h18"/><rect x="7" y="10" width="3" height="7" rx="1"/><rect x="12" y="6" width="3" height="11" rx="1"/><rect x="17" y="13" width="3" height="4" rx="1"/></svg><span>Records</span></div>
  <div class="nav-tab" id="nav-timers" onclick="switchTab('timers')"><svg viewBox="0 0 24 24"><polyline points="22 12 18 12 15 21 9 3 6 12 2 12"/></svg><span>AI &amp; Cal</span></div>
  <div class="nav-tab" id="nav-crop" onclick="switchTab('crop')"><svg viewBox="0 0 24 24"><rect x="3" y="4" width="18" height="18" rx="2"/><line x1="16" y1="2" x2="16" y2="6"/><line x1="8" y1="2" x2="8" y2="6"/><line x1="3" y1="10" x2="21" y2="10"/></svg><span>Calendar</span></div>
  <div class="nav-tab" id="nav-net" onclick="switchTab('net')"><svg viewBox="0 0 24 24"><circle cx="12" cy="12" r="3"/><path d="M19.4 15a1.65 1.65 0 0 0 .33 1.82l.06.06a2 2 0 0 1-2.83 2.83l-.06-.06a1.65 1.65 0 0 0-1.82-.33 1.65 1.65 0 0 0-1 1.51V21a2 2 0 0 1-4 0v-.09A1.65 1.65 0 0 0 9 19.4a1.65 1.65 0 0 0-1.82.33l-.06.06a2 2 0 0 1-2.83-2.83l.06-.06a1.65 1.65 0 0 0 .33-1.82 1.65 1.65 0 0 0-1.51-1H3a2 2 0 0 1 0-4h.09A1.65 1.65 0 0 0 4.6 9a1.65 1.65 0 0 0-.33-1.82l-.06-.06a2 2 0 0 1 2.83-2.83l.06.06a1.65 1.65 0 0 0 1.82.33H9a1.65 1.65 0 0 0 1-1.51V3a2 2 0 0 1 4 0v.09a1.65 1.65 0 0 0 1 1.51 1.65 1.65 0 0 0 1.82-.33l.06-.06a2 2 0 0 1 2.83 2.83l-.06.06a1.65 1.65 0 0 0-.33 1.82V9a1.65 1.65 0 0 0 1.51 1H21a2 2 0 0 1 0 4h-.09a1.65 1.65 0 0 0-1.51 1z"/></svg><span>Settings</span></div>
</nav>
<script src="/app.js"></script>
</body>
</html>
)rawliteral";
// ===================== END OF PART 5 OF 7 =====================
    // ===================== START OF PART 6 OF 7 =====================
// ===================== 8B. DASHBOARD JS (/app.js) — DIGITAL CLIMATE GAUGES + EDITABLE FAN/MIST + VOICE UPLOADER ==================
const char APP_JS[] PROGMEM = R"rawliteral(
const PPM_MULT=700;
if('Notification' in window){window.Notification.requestPermission=()=>Promise.resolve('denied');}
let mutePopups=localStorage.getItem('hs_mute_popups')==='1',firstLoad=true,fetchBusy=false,voiceUploadingJs=false,activeTab='dash',cachedBatches=[],histPH=[],histEC=[],histTemp=[],histHum=[];
let tapSeq=0,statusReqId=0,pollTimer=null,lastLocked=false;

function escHtml(s){return String(s??'').replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));}
function syncMuteUI(){const b=document.getElementById('btnMutePopups'),i=document.getElementById('muteIcon');if(b)b.classList.toggle('muted',mutePopups);if(i)i.innerText=mutePopups?'🔕':'🔔';}
syncMuteUI();
function toggleMutePopups(){mutePopups=!mutePopups;localStorage.setItem('hs_mute_popups',mutePopups?'1':'0');syncMuteUI();}
function showToast(msg,type='ok',isUser=true){if(!isUser||mutePopups)return;const box=document.getElementById('toastBox');if(!box)return;box.innerHTML='';const el=document.createElement('div');el.className='toast'+(type==='warn'?' warn':(type==='err'?' err':''));el.innerText=msg;box.appendChild(el);setTimeout(()=>el.remove(),2500);}
(function(){const ph=new Date(Date.now()+28800000),dStr=`${ph.getUTCFullYear()}-${String(ph.getUTCMonth()+1).padStart(2,'0')}-${String(ph.getUTCDate()).padStart(2,'0')}`,tStr=`${String(ph.getUTCHours()).padStart(2,'0')}:${String(ph.getUTCMinutes()).padStart(2,'0')}`;const d=document.getElementById('bDate'),t=document.getElementById('bTime'),md=document.getElementById('inManilaDate'),mt=document.getElementById('inManilaTime');if(d&&!d.value)d.value=dStr;if(t&&!t.value)t.value=tStr;if(md&&!md.value)md.value=dStr;if(mt&&!mt.value)mt.value=tStr;})();
function fmtFullDate(u,wt){const d=new Date(u*1000),o={year:'numeric',month:'short',day:'2-digit',timeZone:'Asia/Manila'};if(wt){o.hour='2-digit';o.minute='2-digit';o.hour12=true;}try{return d.toLocaleString('en-US',o);}catch(_){delete o.timeZone;return d.toLocaleString('en-US',o);}}
function fmtUptime(s){const h=Math.floor(s/3600),m=Math.floor((s%3600)/60);return h>0?`Uptime ${h}h ${m}m →`:`Uptime ${m}m ${s%60}s →`;}

function setValAnim(id,txt){
  const el=document.getElementById(id);if(!el)return;
  const s=String(txt);
  if(el.innerText!==s)el.innerText=s;
}
function shakeModal(ovId){
  const card=document.querySelector('#'+ovId+' .login-card');if(!card)return;
  card.classList.remove('shake');void card.offsetWidth;card.classList.add('shake');
  setTimeout(()=>card.classList.remove('shake'),460);
}

function updateClimateGauges(temp,hum,tFanOn,tFanOff){
  const fill=document.getElementById('tempFill'),bulb=document.getElementById('tempBulb'),mistLn=document.getElementById('tempMistLine');
  if(fill&&bulb){
    const tC=Math.max(0,Math.min(50,Number(temp)||0)),barH=6+(tC/50)*66,barY=84-barH;
    const tOn=Number(tFanOn!==undefined?tFanOn:29),tOff=Number(tFanOff!==undefined?tFanOff:27);
    fill.setAttribute('y',barY.toFixed(1));fill.setAttribute('height',barH.toFixed(1));
    const col=tC>=tOn?'#ef4444':(tC>tOff?'#f59e0b':'#22c55e');
    fill.setAttribute('fill',col);bulb.setAttribute('fill',col);
    bulb.classList.toggle('hot',tC>=tOn);
    if(mistLn){const mY=84-(6+(Math.max(0,Math.min(50,tOn))/50)*66);mistLn.setAttribute('y1',mY.toFixed(1));mistLn.setAttribute('y2',mY.toFixed(1));}
  }
  const needle=document.getElementById('humNeedle');
  if(needle){
    const hC=Math.max(0,Math.min(100,Number(hum)||0)),deg=-120+(hC/100)*240;
    needle.removeAttribute('transform');
    needle.style.transform=`rotate(${deg.toFixed(1)}deg)`;
  }
}

function api(u,timeoutMs=4500){
  const t=sessionStorage.getItem('hs_tok')||'';
  const ctrl=new AbortController();
  const tid=setTimeout(()=>ctrl.abort(),timeoutMs);
  return fetch(u+(u.includes('?')?'&':'?')+'tok='+encodeURIComponent(t),{cache:'no-store',signal:ctrl.signal})
    .finally(()=>clearTimeout(tid))
    .then(r=>{
      if(r.status===401){lockSession();throw new Error('401');}
      if(r.status===403){showToast('🔑 License Key Required','err');throw new Error('403');}
      if(!r.ok)throw new Error('HTTP '+r.status);
      return r;
    });
}

function openOta(){window.location.href='/update?tok='+encodeURIComponent(sessionStorage.getItem('hs_tok')||'');}
if(sessionStorage.getItem('hs_tok'))document.getElementById('loginOverlay').style.display='none';

function doLogin(){
  const body='u='+encodeURIComponent(document.getElementById('lUser').value.trim())+'&p='+encodeURIComponent(document.getElementById('lPass').value);
  fetch('/api/login',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:body,cache:'no-store'})
  .then(r=>r.text()).then(res=>{
    if(res.startsWith('OK:')){
      sessionStorage.setItem('hs_tok',res.slice(3));
      document.getElementById('loginOverlay').style.display='none';
      firstLoad=true;showToast('🔓 Welcome back!');fetchStatus(true);
    }else if(res==='BUSY'){
      showToast('⏳ System busy — tap again','warn');
    }else{shakeModal('loginOverlay');showToast('❌ Incorrect Login','err');}
  }).catch(()=>{shakeModal('loginOverlay');showToast('⚠️ Connection error','err');});
}
function lockSession(){
  sessionStorage.removeItem('hs_tok');
  if(typeof clearRecordsCache==='function')clearRecordsCache();
  document.getElementById('lPass').value='';
  const lic=document.getElementById('licenseOverlay');if(lic)lic.style.display='none';
  document.getElementById('loginOverlay').style.display='flex';
}
function switchTab(id){
  activeTab=id;
  document.querySelectorAll('.page').forEach(p=>p.classList.remove('active'));
  document.querySelectorAll('.nav-tab').forEach(n=>n.classList.remove('active'));
  document.getElementById('page-'+id).classList.add('active');
  document.getElementById('nav-'+id).classList.add('active');
  window.scrollTo({top:0,behavior:'smooth'});
  if(id==='dash')setTimeout(drawChart,50);
  if(id==='records'){clearTimeout(window.__SH_REC_TIMER__);window.__SH_REC_TIMER__=setTimeout(()=>loadRecordsView(false),20);}
  if(id==='net')loadVoiceFiles();
}
function setBtn(id,on,lk){const e=document.getElementById(id);if(!e)return;e.classList.toggle('on',on);e.classList.toggle('locked',lk&&!on);}

function drawSmoothWave(ctx,arr,col,w,h){
  if(arr.length<2)return;
  const pL=32,pR=14,pT=16,pB=16,pW=Math.max(10,w-pL-pR),pH=Math.max(10,h-pT-pB),sX=pW/Math.max(1,arr.length-1);
  let lx=pL,ly=pT+pH;
  ctx.save();
  ctx.beginPath();
  for(let i=0;i<arr.length;i++){
    const x=pL+i*sX,y=pT+pH-(Math.min(100,Math.max(0,arr[i]))/100)*pH;
    if(i===0)ctx.moveTo(x,y);
    else{const px=pL+(i-1)*sX,py=pT+pH-(Math.min(100,Math.max(0,arr[i-1]))/100)*pH,cx=(px+x)/2;ctx.bezierCurveTo(cx,py,cx,y,x,y);}
    lx=x;ly=y;
  }
  ctx.strokeStyle=col;ctx.lineWidth=2.4;ctx.shadowColor=col;ctx.shadowBlur=7;ctx.stroke();
  ctx.shadowBlur=0;
  ctx.lineTo(lx,pT+pH);ctx.lineTo(pL,pT+pH);ctx.closePath();
  const grd=ctx.createLinearGradient(0,pT,0,pT+pH);
  grd.addColorStop(0,col+'2e');grd.addColorStop(1,col+'00');
  ctx.fillStyle=grd;ctx.fill();
  ctx.beginPath();ctx.arc(lx,ly,3.2,0,Math.PI*2);ctx.fillStyle=col;ctx.fill();
  ctx.beginPath();ctx.arc(lx,ly,1.4,0,Math.PI*2);ctx.fillStyle='#fff';ctx.fill();
  ctx.restore();
}
function drawChart(){
  const c=document.getElementById('trendCanvas');if(!c)return;
  const r=c.getBoundingClientRect();if(r.width<=0||r.height<=0)return;
  const dpr=window.devicePixelRatio||1,tW=Math.round(r.width*dpr),tH=Math.round(r.height*dpr);
  if(c.width!==tW||c.height!==tH){c.width=tW;c.height=tH;}
  const ctx=c.getContext('2d');ctx.save();ctx.scale(dpr,dpr);
  const w=r.width,h=r.height;ctx.clearRect(0,0,w,h);
  ctx.fillStyle='#94a3b8';ctx.font='600 10px sans-serif';
  const lbs=['100%','50%','0%'],pT=16,pB=16,pH=Math.max(10,h-pT-pB);
  for(let g=0;g<3;g++){const gy=pT+g*(pH/2);ctx.fillText(lbs[g],4,gy+3);ctx.strokeStyle='rgba(148,163,184,.15)';ctx.beginPath();ctx.moveTo(32,gy);ctx.lineTo(w-10,gy);ctx.stroke();}
  drawSmoothWave(ctx,histPH,'#38bdf8',w,h);
  drawSmoothWave(ctx,histEC,'#4ade80',w,h);
  drawSmoothWave(ctx,histTemp,'#f59e0b',w,h);
  drawSmoothWave(ctx,histHum,'#a855f7',w,h);
  ctx.restore();
}
window.addEventListener('resize',()=>drawChart());

function inspectBatch(idx){const b=cachedBatches.find(x=>x.id===idx);if(!b)return;window.__SH_INSPECTED_BATCH__=b;const s=Number(b.sown),now=Math.floor(Date.now()/1000),days=Math.max(0,Math.floor((now-s)/86400)),pct=Math.min(100,Math.max(4,Math.round((days/35)*100)));let st=days<14?`Day ${days}/35 — Seedling (Transplant in ${14-days}d)`:(days<30?`Day ${days}/35 — Grow Box (Harvest in ${30-days}d)`:(days<=35?`Day ${days}/35 — HARVEST WINDOW!`:`Day ${days} — Completed`));document.getElementById('biTitle').innerText=`🔍 BATCH [${b.code}]`;document.getElementById('biCrop').innerText=`${b.code} — ${b.crop}`;document.getElementById('biQty').innerText=`${b.qty} pcs`;document.getElementById('biSown').innerText=fmtFullDate(s,true);document.getElementById('biTrans').innerText=fmtFullDate(s+1209600,true);document.getElementById('biHarv30').innerText=fmtFullDate(s+2592000,false);document.getElementById('biHarv35').innerText=fmtFullDate(s+3024000,false);document.getElementById('biStatus').innerText=st;document.getElementById('biProgBar').style.width=pct+'%';document.getElementById('batchInspector').style.display='block';}
function loadBatches(){api('/api/batches').then(r=>r.json()).then(d=>{cachedBatches=Array.isArray(d)?d:[];const tb=document.getElementById('batchTbody');if(!cachedBatches.length){tb.innerHTML='<tr><td colspan="5" style="text-align:center;padding:18px;color:#94a3b8;">No active crop batches logged yet.</td></tr>';return;}let h='',now=Math.floor(Date.now()/1000);cachedBatches.forEach(b=>{const days=Math.max(0,Math.floor((now-Number(b.sown||0))/86400)),st=days<14?'Transplant '+(14-days)+'d':(days<30?'Harvest '+(30-days)+'d':'HARVEST NOW'),cls=days>=30?'t-badge warn':'t-badge';const bid=Number(b.id)||0;h+=`<tr><td><button type="button" class="code-link" onclick="inspectBatch(${bid})">🔍 ${escHtml(b.code)}</button></td><td style="font-weight:700;">${escHtml(b.crop)}</td><td class="tnum">${Number(b.qty)||0}</td><td><span class="${cls} tnum">${st}</span></td><td style="text-align:right;"><button type="button" class="del-btn" onclick="delBatch(${bid})">✕</button></td></tr>`;});tb.innerHTML=h;const bi=document.getElementById('batchInspector');if(cachedBatches.length&&bi&&bi.style.display!=='block')inspectBatch(cachedBatches[cachedBatches.length-1].id);}).catch(()=>{});}
function addBatch(){const c=document.getElementById('bCode').value.trim(),cr=document.getElementById('bCrop').value.trim(),q=parseInt(document.getElementById('bQty').value,10),dv=document.getElementById('bDate').value,tv=document.getElementById('bTime').value||'08:00';if(!c||!cr||isNaN(q)||q<1||!dv){showToast('⚠️ Complete all batch fields (Qty >= 1)','warn');return;}const u=Math.floor(new Date(`${dv}T${tv}:00+08:00`).getTime()/1000);if(isNaN(u)||u<1600000000){showToast('⚠️ Invalid Date/Time','err');return;}api('/api/addbatch?code='+encodeURIComponent(c)+'&crop='+encodeURIComponent(cr)+'&qty='+q+'&time='+u).then(r=>r.text()).then(res=>{if(res==='FULL'){showToast('⚠️ Max 10 batches reached! Delete old batch first.','warn');return;}if(res!=='OK'){showToast('⚠️ Could not log batch','err');return;}document.getElementById('bCode').value='';showToast('🌱 Batch Logged!');loadBatches();}).catch(()=>{});}
function delBatch(id){if(!confirm('Remove this batch?'))return;api('/api/delbatch?id='+encodeURIComponent(id)).then(()=>{document.getElementById('batchInspector').style.display='none';showToast('🗑️ Batch removed');loadBatches();}).catch(()=>{});}

function scheduleNextPoll(){
  if(pollTimer)clearTimeout(pollTimer);
  const ms=(activeTab==='timers')?1200:(activeTab==='records'?2600:2000);
  pollTimer=setTimeout(()=>fetchStatus(false),ms);
}

function fetchStatus(forceNow=false){
  if(voiceUploadingJs||!sessionStorage.getItem('hs_tok')){scheduleNextPoll();return;}
  if(fetchBusy&&!forceNow){scheduleNextPoll();return;}
  fetchBusy=true;
  const myReq=++statusReqId;
  const mySeq=tapSeq;
  const liveQ=(activeTab==='timers')?'&live=1':'';
  api('/api/status?ts='+Math.floor(Date.now()/1000)+liveQ).then(r=>r.json()).then(d=>{
    if(myReq!==statusReqId)return;
    window.__SH_LAST_STATUS__=d;
    if(window.__SH_LAST_DEV__&&d.deviceId&&window.__SH_LAST_DEV__!==d.deviceId&&typeof clearRecordsCache==='function')clearRecordsCache();
    if(d.deviceId)window.__SH_LAST_DEV__=d.deviceId;
    const licOv=document.getElementById('licenseOverlay');
    if(licOv){
      if(d.licensed===false){
        licOv.style.display='flex';
        const hwEl=document.getElementById('licHwId');
        if(hwEl&&d.hwId)hwEl.innerText=d.hwId;
      }else{
        licOv.style.display='none';
      }
    }
    const ph=Number(d.ph)||0,ec=Number(d.ec)||0,temp=Number(d.temp)||0,hum=Number(d.hum)||0,aqi=Number(d.aqi)||0;
    const phMin=Number(d.phMin!==undefined?d.phMin:5.5),phMax=Number(d.phMax!==undefined?d.phMax:6.5);
    const ecMin=Number(d.ecMin!==undefined?d.ecMin:1.2),ecMax=Number(d.ecMax!==undefined?d.ecMax:1.5);
    const calPhOff=Number(d.calPhOff)||0;
    const ppm=Math.round(ec*PPM_MULT),dev=d.deviceId||'HS_---';
    const tFanOn=Number(d.tFanOn!==undefined?d.tFanOn:(d.tMist!==undefined?d.tMist:29));
    const tFanOff=Number(d.tFanOff!==undefined?d.tFanOff:27);
    const hMistOn=Number(d.hMistOn!==undefined?d.hMistOn:35);
    const hMistOff=Number(d.hMistOff!==undefined?d.hMistOff:55);
    lastLocked=!!d.locked;
    document.getElementById('hdrDevId').innerText=dev;document.getElementById('lblFbPath').innerText='/SmartHydro/devices/'+dev;
    setValAnim('valPH',ph.toFixed(2));setValAnim('valEC',ec.toFixed(2));setValAnim('valPPM',ppm);setValAnim('valTemp',temp.toFixed(1));setValAnim('valHum',hum.toFixed(0));document.getElementById('valAqi').innerText=aqi;
    updateClimateGauges(temp,hum,tFanOn,tFanOff);
    document.getElementById('calLivePH').innerText=ph.toFixed(2);document.getElementById('calLivePPM').innerText=ppm;document.getElementById('calLiveEC').innerText=ec.toFixed(2);
    document.getElementById('calLivePhOff').innerText='Offset: '+(calPhOff>=0?'+':'')+calPhOff.toFixed(2);
    document.getElementById('statePill').innerText=d.stateText||'AUTO AI READY';
    const alEl=document.getElementById('alertText');if(alEl)alEl.innerText=d.alert||'';
    document.getElementById('lblPH').innerText=phMin.toFixed(1)+'–'+phMax.toFixed(1);document.getElementById('lblEC').innerText=ecMin.toFixed(1)+'–'+ecMax.toFixed(1)+' mS/cm';
    document.getElementById('lblFanOn').innerText=Number.isInteger(tFanOn)?tFanOn.toFixed(0):tFanOn.toFixed(1);
    document.getElementById('lblFanOff').innerText=Number.isInteger(tFanOff)?tFanOff.toFixed(0):tFanOff.toFixed(1);
    document.getElementById('lblMistOn').innerText=hMistOn.toFixed(0);
    document.getElementById('lblMistOff').innerText=hMistOff.toFixed(0);
    document.getElementById('uptimeText').innerText=fmtUptime(d.uptime||0);
    const hc=document.getElementById('hdrPhClock');if(hc)hc.innerText='Manila: '+(d.phTime||'UNSYNCED');
    const rtcMark=d.rtcOk?(d.rtcBatLow?'BAT!':'✓'):'✕';
    const flMark=d.enFloatSw?(d.lowWater?'LOW!':'OK'):'OFF';
    const hb=document.getElementById('hwBadges');if(hb)hb.innerText=`ADS1:${d.adsOk?'✓':'✕'} ADS2:${d.ads2Ok?'✓':'✕'} LCD:${d.lcdOk?'✓':'✕'} RTC:${rtcMark} FL:${flMark}`;
    const fb=document.getElementById('floatStatBadge');
    if(fb){
      if(d.enFloatSw){fb.innerText=d.lowWater?'LOW WATER HALT!':'ACTIVE • WATER OK';fb.className=d.lowWater?'t-badge warn tnum':'t-badge tnum';}
      else{fb.innerText='OFF • Pin4: '+(d.floatRawLow?'OPEN (LOW)':'CLOSED (OK)');fb.className='t-badge tnum';}
    }
    const ns=d.dose||3,us=(d.phUpDose!==undefined?d.phUpDose:ns),ds=(d.phDnDose!==undefined?d.phDnDose:ns);
    document.getElementById('subNutA').innerText=`Auto Mix → Nut B (${ns}s)`;document.getElementById('subNutB').innerText=`Auto Mix → Nut A (${ns}s)`;
    document.getElementById('subPhUp').innerText=us>0?`Alkaline Burst (${us}s)`:'Disabled (0s)';document.getElementById('subPhDn').innerText=ds>0?`Acidic Burst (${ds}s)`:'Disabled (0s)';
    document.getElementById('subResPump').innerText=d.lowWater?'🚨 LOW WATER HALT — Refill Reservoir Tank!':`${d.resStatus||'AUTO'} • Sched: ${d.resOnMin}m ON/${d.resOffMin}m OFF (${d.resStart}–${d.resEnd} Cont.)`;
    const rb=document.getElementById('resSchedBadge');if(rb){rb.innerText=d.lowWater?'LOW WATER':(d.resStatus||'AUTO');rb.className=(d.resForceOff||d.lowWater)?'t-badge warn tnum':'t-badge tnum';}
    const vOn=!!(d.pumps&&d.pumps.valve),vNext=(d.nextTestMin!==undefined)?d.nextTestMin:60,vRem=Number(d.valveRemSec)||0;
    const vRemTxt=vRem>0?` • Auto-OFF ${Math.floor(vRem/60)}m${String(vRem%60).padStart(2,'0')}s`:'';
    document.getElementById('subValve').innerText=vOn?(d.valveCycle>0?`DIVERTING • Cycle ${d.valveCycle}/${d.maxCycles||5}`:`DIVERTING${vRemTxt||' • Test Box'}`):`MAIN OPEN • Next: ${vNext}m`;document.getElementById('subTestNow').innerText=`EC (${d.valveTstSec||30}s) → 3s → pH (${d.valveTstSec||30}s)`;
    const vb=document.getElementById('valveSchedBadge');if(vb){vb.innerText=vOn?'DIVERT ON':`Every ${d.valveIntMin||60}m`;vb.className=vOn?'t-badge warn tnum':'t-badge tnum';}

    const rSsid=d.staSsid||d.savedSSID||'';
    const wDot=document.getElementById('connDot');
    if(d.wifiOk&&d.staIP){
      document.getElementById('connText').innerText=`WiFi: ${rSsid} • ${d.staIP}`;
      if(wDot){wDot.style.background='#4ade80';wDot.style.color='#4ade80';wDot.style.boxShadow='0 0 8px #4ade80';}
    }else if(d.staTrying&&rSsid){
      document.getElementById('connText').innerText=`Connecting: ${rSsid}... • AP 192.168.4.1`;
      if(wDot){wDot.style.background='#fbbf24';wDot.style.color='#fbbf24';wDot.style.boxShadow='0 0 8px #fbbf24';}
    }else{
      document.getElementById('connText').innerText='AP Hotspot • 192.168.4.1';
      if(wDot){wDot.style.background='#38bdf8';wDot.style.color='#38bdf8';wDot.style.boxShadow='0 0 8px #38bdf8';}
    }
    const wb=document.getElementById('wifiStatBadge'),wx=document.getElementById('wifiStatBox');
    if(wb&&wx){
      if(d.wifiOk&&d.staIP){
        wb.innerText='CONNECTED';wb.className='t-badge tnum';
        wx.style.borderColor='rgba(74,222,128,.65)';wx.style.color='#86efac';
        wx.innerText=`✅ Connected to Router: ${rSsid} • IP: ${d.staIP} (${d.staRssi||0} dBm)`;
      }else if(d.staTrying&&rSsid){
        wb.innerText='CONNECTING';wb.className='t-badge warn tnum';
        wx.style.borderColor='rgba(251,191,36,.65)';wx.style.color='#fde68a';
        wx.innerText=`⏳ Connecting to "${rSsid}"... (Wait up to 25s)`;
      }else if(rSsid){
        wb.innerText='NOT CONNECTED';wb.className='t-badge warn tnum';
        wx.style.borderColor='rgba(248,113,113,.65)';wx.style.color='#fca5a5';
        wx.innerText=`⚠️ Disconnected from "${rSsid}" — ${d.staStatus||'Check 2.4GHz / Password'}`;
      }else{
        wb.innerText='AP ONLY';wb.className='t-badge warn tnum';
        wx.style.borderColor='rgba(148,163,184,.35)';wx.style.color='#cbd5e1';
        wx.innerText='📡 No home router configured yet. Tap Scan or enter 2.4GHz SSID.';
      }
    }
    const rcb=document.getElementById('rtcStatBadge'),rcx=document.getElementById('rtcStatBox');
    if(rcb&&rcx){
      const phT=d.phTime||'UNSYNCED',cSrc=d.clockSrc||'UNSYNCED';
      if(d.rtcOk&&!d.rtcBatLow&&d.clockOk){
        rcb.innerText='DS3231 OK';rcb.className='t-badge tnum';
        rcx.style.borderColor='rgba(74,222,128,.65)';rcx.style.color='#86efac';
        rcx.innerText=`✅ ${phT} PHT • Source: ${cSrc}`;
      }else if(d.rtcOk&&d.rtcBatLow){
        rcb.innerText='BAT LOW / SYNC';rcb.className='t-badge warn tnum';
        rcx.style.borderColor='rgba(251,191,36,.65)';rcx.style.color='#fde68a';
        rcx.innerText=`⚠️ ${phT} PHT • DS3231 CR2032 battery lost — tap Sync below!`;
      }else if(d.clockOk){
        rcb.innerText='NO RTC (SOFT)';rcb.className='t-badge warn tnum';
        rcx.style.borderColor='rgba(251,191,36,.55)';rcx.style.color='#fde68a';
        rcx.innerText=`🕒 ${phT} PHT • Source: ${cSrc} (Wire DS3231 to SDA 8/SCL 9 for backup)`;
      }else{
        rcb.innerText='UNSYNCED';rcb.className='t-badge warn tnum';
        rcx.style.borderColor='rgba(248,113,113,.65)';rcx.style.color='#fca5a5';
        rcx.innerText='❌ Clock unsynced — tap Sync to Phone or connect WiFi/DS3231.';
      }
    }

    const humHigh=Math.max(70,hMistOff);
    const hW=d.adsOk||d.simMode,hA=d.dhtOk||d.simMode,pOk=hW&&(ph>=phMin&&ph<=phMax),eOk=hW&&(ec>=ecMin&&ec<=ecMax),tOk=hA&&(temp>-35&&temp<tFanOn),humOk=hA&&(hum>hMistOn&&hum<=humHigh);
    const stU=String(d.stateText||'').toUpperCase();
    const pPhUp=!!(d.pumps&&d.pumps.phup),pPhDn=!!(d.pumps&&d.pumps.phdown),pNutA=!!(d.pumps&&d.pumps.nuta),pNutB=!!(d.pumps&&d.pumps.nutb);
    const phTag=!hW?'No Probe':(pPhUp?'Dosing UP':(pPhDn?'Dosing DN':(stU.startsWith('TESTING PH')?'Testing':(stU.startsWith('PH DELAY')||stU.startsWith('VALVE FILL')?'Valve Fill':(pOk?'Optimal':(ph>phMax?'High pH':'Low pH'))))));
    const ecTag=!hW?'No Probe':(pNutA?'Dosing A':(pNutB?'Dosing B':(stU.startsWith('TESTING EC')?'Testing':(stU.startsWith('EC DELAY')||stU.startsWith('VALVE FILL')?'Valve Fill':(eOk?'Optimal':(ec>ecMax?'High EC':'Low EC'))))));
    document.getElementById('tagPH').innerText=phTag;document.getElementById('tagPH').className=(pOk&&!pPhUp&&!pPhDn)?'t-badge':'t-badge warn';
    document.getElementById('tagEC').innerText=ecTag;document.getElementById('tagEC').className=(eOk&&!pNutA&&!pNutB)?'t-badge':'t-badge warn';
    document.getElementById('tagTemp').innerText=!hA?'No Sensor':(temp>=tFanOn?'Fan ON':(temp<=tFanOff?'Good':'Normal'));document.getElementById('tagTemp').className=tOk?'t-badge':'t-badge warn';
    document.getElementById('tagHum').innerText=!hA?'No Sensor':(hum<=hMistOn?'Dry':(hum>humHigh?'Humid':'Perfect'));document.getElementById('tagHum').className=humOk?'t-badge':'t-badge warn';
    const cPH=document.getElementById('cardPH'),cEC=document.getElementById('cardEC'),cTp=document.getElementById('cardTemp'),cHm=document.getElementById('cardHum');
    if(cPH)cPH.classList.toggle('is-warn',!pOk);if(cEC)cEC.classList.toggle('is-warn',!eOk);if(cTp)cTp.classList.toggle('is-warn',!tOk);if(cHm)cHm.classList.toggle('is-warn',!humOk);
    let iss=(!hW||!pOk?1:0)+(!hW||!eOk?1:0)+(!hA||!tOk?1:0)+(!hA||!humOk?1:0)+(d.lowWater?1:0);const nb=document.getElementById('notifBadge'),hr=document.getElementById('heroBanner'),ht=document.getElementById('heroTitle');
    if(d.lowWater){if(nb){nb.innerText='!';nb.className='notif-badge warn tnum';}if(hr)hr.className='hero-banner warn';if(ht)ht.innerText='🚨 LOW WATER TANK — Pumps & Dosing Halted!';}
    else if(!hW&&!hA){if(nb){nb.innerText='!';nb.className='notif-badge warn tnum';}if(hr)hr.className='hero-banner warn';if(ht)ht.innerText='Sensors Unplugged — Auto Dosing Paused';}
    else if(iss>0){if(nb){nb.innerText=String(iss);nb.className='notif-badge warn tnum';}if(hr)hr.className='hero-banner';if(ht)ht.innerText=d.simMode?'Simulation Mode Active — Testing Telemetry':'Auto AI Actively Balancing Nutrients & Climate';}
    else{if(nb){nb.innerText='✓';nb.className='notif-badge tnum';}if(hr)hr.className='hero-banner';if(ht)ht.innerText='Your Hydroponic System is Running Smoothly!';}
    const lb=document.getElementById('lockBadge');lb.innerText=d.lowWater?'🚨 LOW WATER LOCK':(d.locked?'🔒 Locked ('+d.remSec+'s)':'🔒 Unlocked');lb.className=(d.locked||d.lowWater)?'unlock-pill locked tnum':'unlock-pill tnum';

    if(mySeq===tapSeq&&d.pumps){
      const testRun=stU.startsWith('EC DELAY')||stU.startsWith('TESTING EC')||stU.startsWith('EC OFF')||stU.startsWith('PH DELAY')||stU.startsWith('TESTING PH');
      const wLk=!!d.lowWater,dLk=!!d.locked||wLk;
      setBtn('pResPump',!!d.pumps.respump,wLk);setBtn('pValve',vOn,dLk);setBtn('pTestNow',testRun,dLk);setBtn('pNutA',!!d.pumps.nuta,dLk);setBtn('pNutB',!!d.pumps.nutb,dLk);setBtn('pPhUp',!!d.pumps.phup,dLk);setBtn('pPhDown',!!d.pumps.phdown,dLk);setBtn('pMixer',!!d.pumps.mixer,dLk);setBtn('pMist',!!d.pumps.mist,wLk);setBtn('pFan',!!d.pumps.fan,false);
      const vEn=(d.enVoice!==undefined)?!!d.enVoice:true;setBtn('pVoiceMute',vEn,false);document.getElementById('txtVoice').innerText=vEn?'Voice Alerts':'Voice Muted';document.getElementById('subVoice').innerText=vEn?'Human Voice Active':'Speaker Silent';
      const simEl=document.getElementById('chkSimMode');if(simEl)simEl.checked=!!d.simMode;
      const flEl=document.getElementById('chkFloatSw');if(flEl)flEl.checked=!!d.enFloatSw;
    const trb=document.getElementById('localTodayRecBox');if(trb){const lm=d.logMin!==undefined?d.logMin:15;const he=d.histErr?(' • <span style="color:#fca5a5;">Err: '+escHtml(d.histErr)+'</span>'):'';const srcTag=!d.fbCfg?'No Firebase':(!d.wifiOk?'Offline (Local NVS)':'Cloud Sync ON');trb.innerHTML='☁️ <b>Today Avg:</b> pH '+(d.tdN>0?Number(d.tdPh||0).toFixed(2):'--')+' • EC '+(d.tdN>0?Number(d.tdEc||0).toFixed(2):'--')+' • Tests: '+(d.tdTests||0)+' • Doses: '+((d.tdDEc||0)+(d.tdDPh||0))+(d.simMode?' <span style="color:#fbbf24;">(SIM paused)</span>':'')+'<br><span style="color:#7dd3fc;font-size:.67rem;">'+srcTag+' • Log: '+(lm>0?(lm+'m'):'Tests Only')+' • Pending: '+(d.histPend||0)+he+'</span>';}
    }

    const nPH=(ph/12)*100,nEC=Math.min(100,ec*45),nTp=Math.min(100,Math.max(0,temp*1.8)),nHm=Math.min(100,hum);
    if(!histPH.length){histPH.push(nPH);histEC.push(nEC);histTemp.push(nTp);histHum.push(nHm);}if(histPH.length>=24){histPH.shift();histEC.shift();histTemp.shift();histHum.shift();}histPH.push(nPH);histEC.push(nEC);histTemp.push(nTp);histHum.push(nHm);drawChart();

    if(firstLoad){
      document.getElementById('inCalPhRef1').value=Number(d.calPhRef1!==undefined?d.calPhRef1:6.86).toFixed(2);document.getElementById('inCalPhRef2').value=Number(d.calPhRef2!==undefined?d.calPhRef2:4.01).toFixed(2);document.getElementById('inCalPhRef3').value=Number(d.calPhRef3!==undefined?d.calPhRef3:9.18).toFixed(2);
      document.getElementById('inEcRef').value=Number(d.calEcRef!==undefined?d.calEcRef:1.41).toFixed(2);document.getElementById('inCalEcK').value=Number(d.calEcK!==undefined?d.calEcK:1.0).toFixed(3);
      document.getElementById('inWaterTemp').value=Number(d.waterTemp!==undefined?d.waterTemp:25.0).toFixed(1);
      document.getElementById('inSensMaxV').value=Number(d.sensMaxV!==undefined?d.sensMaxV:2.50).toFixed(2);
      document.getElementById('inDesPPM').value=Math.round(Number(d.calEcRef!==undefined?d.calEcRef:1.41)*PPM_MULT);
      document.getElementById('inCalTempMin').value=Number(d.calTempMin!==undefined?d.calTempMin:-40).toFixed(1);document.getElementById('inCalTempMax').value=Number(d.calTempMax!==undefined?d.calTempMax:80).toFixed(1);
      document.getElementById('inResOnMin').value=d.resOnMin!==undefined?d.resOnMin:30;document.getElementById('inResOffMin').value=d.resOffMin!==undefined?d.resOffMin:10;document.getElementById('inResStart').value=d.resStart||'09:30';document.getElementById('inResEnd').value=d.resEnd||'15:30';
      document.getElementById('inValveInt').value=d.valveIntMin!==undefined?d.valveIntMin:60;document.getElementById('inValveDel').value=d.valveDelSec!==undefined?d.valveDelSec:10;document.getElementById('inValveTst').value=d.valveTstSec!==undefined?d.valveTstSec:30;document.getElementById('inMaxCycles').value=d.maxCycles!==undefined?d.maxCycles:5;
      const vmEl=document.getElementById('inValveMaxMin');if(vmEl)vmEl.value=d.valveMaxMin!==undefined?d.valveMaxMin:10;
      const lmEl=document.getElementById('inLogMin');if(lmEl)lmEl.value=String(d.logMin!==undefined?d.logMin:15);
      const flEl0=document.getElementById('chkFloatSw');if(flEl0)flEl0.checked=!!d.enFloatSw;
      document.getElementById('inSensSec').value=d.sensSec;document.getElementById('inDose').value=d.dose;document.getElementById('inPhUpDose').value=d.phUpDose!==undefined?d.phUpDose:d.dose;document.getElementById('inPhDnDose').value=d.phDnDose!==undefined?d.phDnDose:d.dose;document.getElementById('inMix').value=d.mix;document.getElementById('inWait').value=d.wait;document.getElementById('inMistSec').value=d.mistSec;document.getElementById('inMistCool').value=d.mistCool;document.getElementById('inFanSec').value=d.fanSec;document.getElementById('inTgInt').value=d.tgIntMin;
      document.getElementById('inEcMin').value=ecMin;document.getElementById('inEcMax').value=ecMax;document.getElementById('inPhMin').value=phMin;document.getElementById('inPhMax').value=phMax;
      document.getElementById('inFanOn').value=tFanOn.toFixed(1);document.getElementById('inFanOff').value=tFanOff.toFixed(1);
      document.getElementById('inMistOn').value=hMistOn.toFixed(0);document.getElementById('inMistOff').value=hMistOff.toFixed(0);
      document.getElementById('inTgChat').value=d.tgChat||'';document.getElementById('inTgToken').value=d.tgToken||'';document.getElementById('inFbUrl').value=d.fbUrl||'';
      document.getElementById('inFbApiKey').value=d.fbApiKey||'';document.getElementById('inFbEmail').value=d.fbEmail||'';
      document.getElementById('inDevId').value=dev;document.getElementById('inWebUser').value=d.webUser||'';document.getElementById('inApSsid').value=d.apSSID||'';document.getElementById('inSsid').value=d.savedSSID||'';
      document.getElementById('chkAutoPH').checked=!!d.enAutoPH;document.getElementById('chkAutoEC').checked=!!d.enAutoEC;loadBatches();loadVoiceFiles();firstLoad=false;
    }
  }).catch(()=>{if(myReq===statusReqId)document.getElementById('connText').innerText='Reconnecting...';})
    .finally(()=>{if(myReq===statusReqId){fetchBusy=false;scheduleNextPoll();}});
}

function togglePump(n){
  tapSeq++;
  const map={respump:'pResPump',valve:'pValve',mixer:'pMixer',mist:'pMist',fan:'pFan',voice:'pVoiceMute'};
  if(n==='stop'){
    ['pResPump','pValve','pTestNow','pNutA','pNutB','pPhUp','pPhDown','pMixer','pMist','pFan'].forEach(id=>{const e=document.getElementById(id);if(e)e.classList.remove('on');});
  }else if(n==='testvoice'){
    const tv=document.getElementById('pTestVoice');if(tv){tv.classList.add('playing');setTimeout(()=>tv.classList.remove('playing'),2600);}
  }else if(map[n]&&!(lastLocked&&(n==='valve'||n==='mixer'))){
    const e=document.getElementById(map[n]);
    if(e)e.classList.toggle('on');
  }
  api('/api/pump?name='+encodeURIComponent(n),3500).then(r=>r.text()).then(res=>{
    if(res.startsWith('ERR:')){
      showToast('⚠️ '+res.slice(4),'warn');
    }else{
      if(n==='respump')showToast('🌊 Reservoir Pump Toggled!');
      if(n==='valve')showToast('🚰 Solenoid Valve Toggled!');
      if(n==='testnow')showToast('🧪 Sequential EC → pH Test Started!');
      if(n==='voice')showToast('🔊 Voice Alert Setting Updated!');
      if(n==='testvoice')showToast('🎙️ Testing Voice Speaker...');
      if(n==='stop')showToast('🛑 Emergency Stop Activated!','warn');
    }
    setTimeout(()=>fetchStatus(true),120);
  }).catch(err=>{if(err.message!=='401'&&err.message!=='403')showToast('⚠️ Switch timeout — retrying...','warn');fetchStatus(true);});
}

function updateSubAuto(){api('/api/submode?ph='+(document.getElementById('chkAutoPH').checked?1:0)+'&ec='+(document.getElementById('chkAutoEC').checked?1:0)).then(()=>showToast('🤖 Auto AI Rules Updated')).catch(()=>{});}
function toggleSimMode(){const simEl=document.getElementById('chkSimMode');if(!simEl)return;tapSeq++;const s=simEl.checked?1:0;api('/api/sim?en='+s).then(()=>{if(typeof clearRecordsCache==='function')clearRecordsCache();showToast(s?'🧪 Sim Mode Enabled':'🔬 Hardware Sensor Mode Enabled');fetchStatus(true);}).catch(()=>{fetchStatus(true);});}
function toggleFloatSw(){const flEl=document.getElementById('chkFloatSw');if(!flEl)return;tapSeq++;const en=flEl.checked?1:0;api('/api/settings?enFloatSw='+en).then(()=>{showToast(en?'🛡️ Low-Water Float Switch Cutoff ENABLED (GPIO 4)':'🛡️ Low-Water Float Switch Cutoff DISABLED');fetchStatus(true);}).catch(()=>{fetchStatus(true);});}
function saveManualCalibration(){
  if(firstLoad){showToast('⏳ Loading current settings...','warn');fetchStatus(true);return;}
  const q='phRef1='+encodeURIComponent(document.getElementById('inCalPhRef1').value)+'&phRef2='+encodeURIComponent(document.getElementById('inCalPhRef2').value)+'&phRef3='+encodeURIComponent(document.getElementById('inCalPhRef3').value)+'&ecRef='+encodeURIComponent(document.getElementById('inEcRef').value)+'&ecK='+encodeURIComponent(document.getElementById('inCalEcK').value)+'&waterTemp='+encodeURIComponent(document.getElementById('inWaterTemp').value)+'&sensMaxV='+encodeURIComponent(document.getElementById('inSensMaxV').value)+'&tMin0V='+encodeURIComponent(document.getElementById('inCalTempMin').value)+'&tMax5V='+encodeURIComponent(document.getElementById('inCalTempMax').value);
  api('/api/savecal?'+q).then(r=>r.text()).then(m=>{showToast('✅ '+m);firstLoad=true;fetchStatus(true);}).catch(()=>{});
}
function matchPH(){const v=document.getElementById('inDesPH').value;if(!v){showToast('⚠️ Enter Desired pH','warn');return;}api('/api/calibrate?type=phmatch&val='+encodeURIComponent(v)).then(r=>r.text()).then(m=>{showToast(m.indexOf('Error')!==-1?'⚠️ '+m:'🎯 '+m,m.indexOf('Error')!==-1?'warn':'ok');firstLoad=true;fetchStatus(true);}).catch(()=>{});}
function matchTDS(){const p=document.getElementById('inDesPPM').value;if(!p){showToast('⚠️ Enter Desired TDS (PPM)','warn');return;}api('/api/calibrate?type=tdsmatch&ppm='+encodeURIComponent(p)).then(r=>r.text()).then(m=>{showToast(m.indexOf('Error')!==-1?'⚠️ '+m:'🎯 '+m,m.indexOf('Error')!==-1?'warn':'ok');firstLoad=true;fetchStatus(true);}).catch(()=>{});}
function calibrate(t){api(`/api/calibrate?type=${encodeURIComponent(t)}&ref=${encodeURIComponent(document.getElementById('inEcRef').value||1.41)}&ref1=${encodeURIComponent(document.getElementById('inCalPhRef1').value||6.86)}&ref2=${encodeURIComponent(document.getElementById('inCalPhRef2').value||4.01)}&ref3=${encodeURIComponent(document.getElementById('inCalPhRef3').value||9.18)}`).then(r=>r.text()).then(m=>{showToast(m.indexOf('Error')!==-1?'⚠️ '+m:'🎯 '+m,m.indexOf('Error')!==-1?'warn':'ok');firstLoad=true;fetchStatus(true);}).catch(()=>{});}

function saveConfig(){
  if(firstLoad){showToast('⏳ Loading current settings...','warn');fetchStatus(true);return;}
  let tFanOn=parseFloat(document.getElementById('inFanOn').value);
  if(isNaN(tFanOn))tFanOn=29.0;
  tFanOn=Math.max(15.0,Math.min(50.0,tFanOn));
  let tFanOff=parseFloat(document.getElementById('inFanOff').value);
  if(isNaN(tFanOff))tFanOff=27.0;
  if(tFanOff>=tFanOn)tFanOff=Number((tFanOn-1.0).toFixed(1));
  let hMistOn=parseFloat(document.getElementById('inMistOn').value);
  if(isNaN(hMistOn))hMistOn=35;
  hMistOn=Math.max(10,Math.min(85,hMistOn));
  let hMistOff=parseFloat(document.getElementById('inMistOff').value);
  if(isNaN(hMistOff))hMistOff=55;
  if(hMistOff<=hMistOn)hMistOff=Math.min(95,hMistOn+5);
  const ecMin=parseFloat(document.getElementById('inEcMin').value),ecMax=parseFloat(document.getElementById('inEcMax').value);
  const phMin=parseFloat(document.getElementById('inPhMin').value),phMax=parseFloat(document.getElementById('inPhMax').value);
  if(!isNaN(ecMin)&&!isNaN(ecMax)&&ecMin>=ecMax){showToast('⚠️ EC Min must be less than EC Max','warn');return;}
  if(!isNaN(phMin)&&!isNaN(phMax)&&phMin>=phMax){showToast('⚠️ pH Min must be less than pH Max','warn');return;}
  const vmVal=document.getElementById('inValveMaxMin')?document.getElementById('inValveMaxMin').value:'10';
  const flVal=(document.getElementById('chkFloatSw')&&document.getElementById('chkFloatSw').checked)?'1':'0';
  const q='sensSec='+encodeURIComponent(document.getElementById('inSensSec').value)+'&dose='+encodeURIComponent(document.getElementById('inDose').value)+'&phUpDose='+encodeURIComponent(document.getElementById('inPhUpDose').value)+'&phDnDose='+encodeURIComponent(document.getElementById('inPhDnDose').value)+'&mix='+encodeURIComponent(document.getElementById('inMix').value)+'&wait='+encodeURIComponent(document.getElementById('inWait').value)+'&mistSec='+encodeURIComponent(document.getElementById('inMistSec').value)+'&mistCool='+encodeURIComponent(document.getElementById('inMistCool').value)+'&fanSec='+encodeURIComponent(document.getElementById('inFanSec').value)+'&tgIntMin='+encodeURIComponent(document.getElementById('inTgInt').value)+'&valveIntMin='+encodeURIComponent(document.getElementById('inValveInt').value)+'&valveDelSec='+encodeURIComponent(document.getElementById('inValveDel').value)+'&valveTstSec='+encodeURIComponent(document.getElementById('inValveTst').value)+'&maxCycles='+encodeURIComponent(document.getElementById('inMaxCycles').value)+'&valveMaxMin='+encodeURIComponent(vmVal)+'&logMin='+encodeURIComponent((document.getElementById('inLogMin')||{value:'15'}).value)+'&enFloatSw='+flVal+'&resOnMin='+encodeURIComponent(document.getElementById('inResOnMin').value)+'&resOffMin='+encodeURIComponent(document.getElementById('inResOffMin').value)+'&resStart='+encodeURIComponent(document.getElementById('inResStart').value)+'&resEnd='+encodeURIComponent(document.getElementById('inResEnd').value)+'&ecMin='+encodeURIComponent(document.getElementById('inEcMin').value)+'&ecMax='+encodeURIComponent(document.getElementById('inEcMax').value)+'&phMin='+encodeURIComponent(document.getElementById('inPhMin').value)+'&phMax='+encodeURIComponent(document.getElementById('inPhMax').value)+'&tFanOn='+tFanOn+'&tFanOff='+tFanOff+'&hMistOn='+hMistOn+'&hMistOff='+hMistOff+'&tgChat='+encodeURIComponent(document.getElementById('inTgChat').value)+'&tgToken='+encodeURIComponent(document.getElementById('inTgToken').value)+'&fbUrl='+encodeURIComponent(document.getElementById('inFbUrl').value)+'&fbApiKey='+encodeURIComponent(document.getElementById('inFbApiKey').value)+'&fbEmail='+encodeURIComponent(document.getElementById('inFbEmail').value)+'&fbPass='+encodeURIComponent(document.getElementById('inFbPass').value);
  api('/api/settings?'+q).then(()=>{document.getElementById('inFbPass').value='';if(typeof clearRecordsCache==='function')clearRecordsCache();showToast('💾 Settings, Safety & Cloud Auth Saved!');firstLoad=true;fetchStatus(true);}).catch(()=>{});
}

function saveAdminAp(){
  if(firstLoad){showToast('⏳ Loading current settings...','warn');fetchStatus(true);return;}
  const apP=document.getElementById('inApPass').value;
  if(apP.length>0&&apP.length<8){showToast('⚠️ AP Password must be at least 8 characters','warn');return;}
  api('/api/saveadmin?devId='+encodeURIComponent(document.getElementById('inDevId').value.trim())+'&u='+encodeURIComponent(document.getElementById('inWebUser').value.trim())+'&p='+encodeURIComponent(document.getElementById('inWebPass').value)+'&as='+encodeURIComponent(document.getElementById('inApSsid').value.trim())+'&ap='+encodeURIComponent(apP)).then(r=>r.text()).then(m=>{if(typeof clearRecordsCache==='function')clearRecordsCache();showToast('🔐 '+m);document.getElementById('inWebPass').value='';document.getElementById('inApPass').value='';firstLoad=true;fetchStatus(true);}).catch(()=>{});
}
function syncClockFromPhone(){
  const ts=Math.floor(Date.now()/1000);
  if(isNaN(ts)||ts<1700000000){showToast('⚠️ Phone clock is invalid','err');return;}
  api('/api/settime?ts='+ts).then(r=>r.text()).then(res=>{
    if(res.startsWith('OK:')){showToast('🕒 Clock & DS3231 Synced: '+res.slice(3).split('|')[0]);fetchStatus(true);}
    else showToast('⚠️ '+res,'warn');
  }).catch(()=>showToast('⚠️ Clock sync failed','err'));
}
function setManualManilaTime(){
  const dv=document.getElementById('inManilaDate').value,tv=document.getElementById('inManilaTime').value;
  if(!dv||!tv){showToast('⚠️ Select both Manila Date & Time','warn');return;}
  api('/api/settime?date='+encodeURIComponent(dv)+'&time='+encodeURIComponent(tv)).then(r=>r.text()).then(res=>{
    if(res.startsWith('OK:')){showToast('🕒 Manila Time Saved: '+res.slice(3).split('|')[0]);fetchStatus(true);}
    else showToast('⚠️ '+res,'warn');
  }).catch(()=>showToast('⚠️ Invalid date/time','err'));
}
function sendTestReport(){api('/api/aireport').then(()=>showToast('📨 Telegram AI Report Queued!')).catch(()=>{});}
function scanWifi(){const l=document.getElementById('wifiList');l.innerHTML='<div style="padding:12px;text-align:center;color:#a7f3d0;">📡 Scanning 2.4GHz WiFi...</div>';api('/api/scan',12000).then(r=>r.json()).then(ns=>{l.innerHTML='';if(!ns||!ns.length){l.innerHTML='<div style="padding:12px;text-align:center;color:#94a3b8;">No 2.4GHz WiFi found</div>';return;}ns.forEach(n=>{const row=document.createElement('div');row.className='net-item';row.onclick=()=>{document.getElementById('inSsid').value=n.s;showToast('📶 Selected: '+n.s);};row.innerHTML=`<span>📶 ${escHtml(n.s)}</span><span class="tnum">${Number(n.r)||0} dBm</span>`;l.appendChild(row);});}).catch(()=>{l.innerHTML='<div style="padding:12px;text-align:center;color:#fca5a5;">Scan failed — try again</div>';});}
function saveWifi(){
  const rawS=document.getElementById('inSsid').value.trim(),s=encodeURIComponent(rawS),p=encodeURIComponent(document.getElementById('inPass').value);
  if(!rawS){showToast('⚠️ Enter WiFi SSID','warn');return;}
  const wb=document.getElementById('wifiStatBadge'),wx=document.getElementById('wifiStatBox');
  if(wb){wb.innerText='CONNECTING';wb.className='t-badge warn tnum';}
  if(wx){wx.style.borderColor='rgba(251,191,36,.65)';wx.style.color='#fde68a';wx.innerText=`⏳ Connecting to "${rawS}"...`;}
  api('/api/savewifi?ssid='+s+'&pass='+p,6000).then(()=>{
    showToast('🔗 Connecting to '+rawS+'...');
    setTimeout(()=>fetchStatus(true),1500);
  }).catch(()=>{showToast('⚠️ Reconnecting to AP...','warn');setTimeout(()=>fetchStatus(true),2500);});
}

// ===================== OFFLINE VOICE MP3 UPLOADER =====================
function voiceFilePicked(){
  const f=document.getElementById('vFile').files[0];
  document.getElementById('vFileName').innerText=f?`${f.name} (${(f.size/1024).toFixed(1)} KB)`:'No MP3 selected';
}

function uploadVoiceMp3(){
  const f=document.getElementById('vFile').files[0];
  const slot=document.getElementById('vSlot').value;
  if(!f){showToast('⚠️ Pumili muna ng .mp3 file','warn');return;}
  if(f.size>1048576){showToast('⚠️ Max 1 MB per MP3 file','err');return;}
  const tok=sessionStorage.getItem('hs_tok')||'';
  const fd=new FormData();
  fd.append('file',f,slot);
  const xhr=new XMLHttpRequest();
  xhr.timeout=60000;
  voiceUploadingJs=true;
  document.getElementById('vProgWrap').style.display='block';
  document.getElementById('vProgBar').style.width='0%';
  document.getElementById('vUpBtn').disabled=true;
  document.getElementById('vStat').innerText='Uploading '+slot+'...';
  xhr.open('POST','/api/voice/upload?slot='+encodeURIComponent(slot)+'&tok='+encodeURIComponent(tok),true);
  xhr.upload.onprogress=function(e){
    if(e.lengthComputable){
      const p=Math.round((e.loaded/e.total)*100);
      document.getElementById('vProgBar').style.width=p+'%';
      document.getElementById('vStat').innerText='Uploading '+slot+'... '+p+'%';
    }
  };
  xhr.onload=function(){
    voiceUploadingJs=false;
    document.getElementById('vUpBtn').disabled=false;
    if(xhr.status===401){lockSession();return;}
    if(xhr.status===200){
      document.getElementById('vStat').innerText='✅ Saved /voice/'+slot+' (Offline-First Active!)';
      document.getElementById('vFile').value='';
      document.getElementById('vFileName').innerText='No MP3 selected';
      showToast('🎙️ Uploaded '+slot);
      loadVoiceFiles();
    }else{
      const reason=xhr.responseText?(' — '+xhr.responseText):'';
      document.getElementById('vStat').innerText='❌ Upload Failed (HTTP '+xhr.status+reason+')';
      showToast('❌ MP3 Upload Failed','err');
    }
  };
  xhr.onerror=function(){
    voiceUploadingJs=false;
    document.getElementById('vUpBtn').disabled=false;
    document.getElementById('vStat').innerText='❌ Connection Interrupted';
  };
  xhr.ontimeout=function(){
    voiceUploadingJs=false;
    document.getElementById('vUpBtn').disabled=false;
    document.getElementById('vStat').innerText='❌ Upload Timeout — try again';
  };
  xhr.send(fd);
}

function loadVoiceFiles(){
  api('/api/voice/list').then(r=>r.json()).then(d=>{
    const b=document.getElementById('vFsBadge');
    if(b)b.innerText=d.fsOk?`${d.usedKB}/${d.totalKB} KB`:'FS ERR';
    const box=document.getElementById('vList');
    if(!box)return;
    const files=d.files||[];
    if(!files.length){
      box.innerHTML='<div style="padding:12px;text-align:center;font-size:.74rem;color:#94a3b8;">Walang uploaded MP3 pa (gagamit ng Online TTS kung may Wi-Fi).</div>';
      return;
    }
    box.innerHTML=files.map(f=>{const fn=escHtml(f.name);return `<div class="v-item"><div><b style="color:#e2e8f0;">🔊 ${fn}</b><div style="font-size:.66rem;color:#94a3b8;" class="tnum">${Math.max(1,Math.round((Number(f.size)||0)/1024))} KB • Offline Priority</div></div><div style="display:flex;gap:6px;align-items:center;"><button type="button" class="play-btn" onclick="playVoiceSlot('${fn}')">▶ Play</button><button type="button" class="del-btn" onclick="delVoiceFile('${fn}')">✕</button></div></div>`;}).join('');
  }).catch(()=>{});
}

function playVoiceSlot(name){
  api('/api/voice/play?name='+encodeURIComponent(name)).then(()=>showToast('🔊 Playing '+name)).catch(()=>{});
}

function delVoiceFile(name){
  if(!confirm('Delete '+name+'? Babalik sa Online TTS ang slot na ito.'))return;
  api('/api/voice/delete?name='+encodeURIComponent(name)).then(()=>{showToast('🗑️ Deleted '+name);loadVoiceFiles();}).catch(()=>{});
}

function copyHwId(){
  const t=document.getElementById('licHwId').innerText;
  if(navigator.clipboard&&window.isSecureContext){
    navigator.clipboard.writeText(t).then(()=>showToast('📋 Copied: '+t));
  }else{
    const ta=document.createElement('textarea');
    ta.value=t;ta.style.position='fixed';ta.style.opacity='0';
    document.body.appendChild(ta);ta.select();
    try{document.execCommand('copy');showToast('📋 Copied: '+t);}catch(e){showToast('ID: '+t);}
    ta.remove();
  }
}

function activateLicense(){
  const k=document.getElementById('inLicKey').value.trim();
  if(!k){showToast('⚠️ Ilagay ang License Key','warn');return;}
  api('/api/activate?key='+encodeURIComponent(k)).then(r=>r.text()).then(res=>{
    if(res==='OK'){
      document.getElementById('licenseOverlay').style.display='none';
      showToast('🔓 SmartHydro License Activated!');
      firstLoad=true;
      fetchStatus(true);
    }else{
      shakeModal('licenseOverlay');
      showToast('❌ Invalid License Key','err');
    }
  }).catch(()=>{shakeModal('licenseOverlay');showToast('⚠️ Activation error','err');});
}


/* ===================== CLOUD & LOCAL RECORDS + LETTUCE ANALYTICS (v11.3.1 — ASYNC ESP32 PROXY) ===================== */
const REC_MONTH_NAMES=['Jan','Feb','Mar','Apr','May','Jun','Jul','Aug','Sep','Oct','Nov','Dec'];
const REC_DAY_NAMES=['Sun','Mon','Tue','Wed','Thu','Fri','Sat'];
let recState={
  mode:'day',metric:'water',evtFilter:'ALL',
  dateKey:'',monthKey:'',monthsList:[],
  chartPoints:[],hoverIdx:-1,
  lastExportRows:[],lastExportHeaders:[],lastExportName:'SmartHydro_Records.csv',
  curEvents:[],curLogs:[],reqSeq:0,chartBound:false,
  lastSource:'cloud',lastErr:'',tooLarge:false,monthsCapped:false
};
let recMonthCache=new Map(),recDayLogsCache=new Map(),recDayEvtsCache=new Map(),recMonthsLoaded=false;
let espHistChain=Promise.resolve();

function clearRecordsCache(){
  recMonthCache.clear();recDayLogsCache.clear();recDayEvtsCache.clear();
  recMonthsLoaded=false;recState.monthsList=[];
}

function getManilaDateParts(ms=Date.now()){
  const ph=new Date(ms+28800000),y=ph.getUTCFullYear(),m=ph.getUTCMonth()+1,d=ph.getUTCDate();
  return {y,m,d,dow:ph.getUTCDay(),dateKey:`${y}-${String(m).padStart(2,'0')}-${String(d).padStart(2,'0')}`,monthKey:`${y}-${String(m).padStart(2,'0')}`};
}
function parseDateKeyUTC(dk){const [y,m,d]=dk.split('-').map(Number);return Date.UTC(y,(m||1)-1,d||1);}
function addDaysToKey(dk,delta){const dt=new Date(parseDateKeyUTC(dk)+delta*86400000);return `${dt.getUTCFullYear()}-${String(dt.getUTCMonth()+1).padStart(2,'0')}-${String(dt.getUTCDate()).padStart(2,'0')}`;}
function addMonthsToKey(mk,delta){const [y,m]=mk.split('-').map(Number);const dt=new Date(Date.UTC(y,(m||1)-1+delta,1));return `${dt.getUTCFullYear()}-${String(dt.getUTCMonth()+1).padStart(2,'0')}`;}
function getWeekRangeKeys(dk){
  const dt=new Date(parseDateKeyUTC(dk)),dow=dt.getUTCDay(),diff=(dow===0)?-6:(1-dow),mon=addDaysToKey(dk,diff),keys=[];
  for(let i=0;i<7;i++)keys.push(addDaysToKey(mon,i));
  return keys;
}
function fmtMonthLabel(mk){const [y,m]=mk.split('-').map(Number);return `${REC_MONTH_NAMES[(m||1)-1]} ${y}`;}
function fmtShortDateLabel(dk){const dt=new Date(parseDateKeyUTC(dk));return `${REC_MONTH_NAMES[dt.getUTCMonth()]} ${String(dt.getUTCDate()).padStart(2,'0')}`;}
function fmtManilaTimeShort(u){
  const n=Number(u)||0;if(n<1600000000)return '--:--';
  const ph=new Date(n*1000+28800000);let h=ph.getUTCHours();
  const min=String(ph.getUTCMinutes()).padStart(2,'0'),ap=h>=12?'PM':'AM';
  h=h%12;if(h===0)h=12;return `${h}:${min} ${ap}`;
}
function ensureRecDefaults(){const p=getManilaDateParts();if(!recState.dateKey)recState.dateKey=p.dateKey;if(!recState.monthKey)recState.monthKey=p.monthKey;}

function recSleep(ms){return new Promise(r=>setTimeout(r,ms));}

// Serialized 1-at-a-time caller for ESP32 non-blocking GET /api/history (polls HTTP 202 without clobbering proxy slot)
function fetchEspHistory(type,key,force,mySeq){
  const run=async()=>{
    if(mySeq!==undefined&&mySeq!==recState.reqSeq)return {aborted:true};
    const base='/api/history?type='+encodeURIComponent(type)+(key?'&key='+encodeURIComponent(key):'');
    for(let attempt=0;attempt<24;attempt++){
      if(mySeq!==undefined&&mySeq!==recState.reqSeq)return {aborted:true};
      const url=base+(force&&attempt===0?'&force=1':'');
      let res;
      try{
        res=await api(url,6000);
      }catch(e){
        const em=String((e&&e.message)||'NET_ERR');
        if(em==='401'||em==='403')return {ok:false,err:'HTTP '+em,auth:true};
        return {ok:false,offline:true,err:em};
      }
      if(res.status===202){await recSleep(320);continue;}
      let js=null;
      try{js=await res.json();}catch(_){return {ok:false,err:'BAD_JSON'};}
      if(js&&js.pending){await recSleep(320);continue;}
      return js||{ok:false,err:'EMPTY'};
    }
    return {ok:false,err:'TIMEOUT'};
  };
  const next=espHistChain.then(run,run);
  espHistChain=next.catch(()=>{});
  return next;
}

function recordProxyOutcome(resp){
  if(!resp||resp.aborted)return;
  if(resp.ok)return;
  if(resp.noFb){recState.lastSource='nofb';recState.lastErr='';return;}
  if(resp.offline){recState.lastSource='offline';recState.lastErr='';return;}
  if(resp.err==='TOO_LARGE'){recState.tooLarge=true;return;}
  recState.lastSource='err';recState.lastErr=resp.err||'ERROR';
}

async function fetchRecMonths(force,mySeq){
  const nowP=getManilaDateParts();
  if(recMonthsLoaded&&!force&&recState.monthsList.length)return recState.monthsList;
  const set=new Set([nowP.monthKey]);
  const r=await fetchEspHistory('months','',force,mySeq);
  if(r&&r.aborted)return [];
  recordProxyOutcome(r);
  if(r&&r.ok&&r.data&&typeof r.data==='object'){
    Object.keys(r.data).forEach(k=>{if(/^\d{4}-\d{2}$/.test(k)&&r.data[k])set.add(k);});
    recMonthsLoaded=true;
  }
  recState.monthsList=Array.from(set).sort().reverse();
  return recState.monthsList;
}

async function fetchRecMonthDaily(mk,force,mySeq){
  if(!force&&recMonthCache.has(mk))return recMonthCache.get(mk);
  const r=await fetchEspHistory('daily',mk,force,mySeq);
  if(r&&r.aborted)return {};
  recordProxyOutcome(r);
  if(r&&r.ok){
    const out=(r.data&&typeof r.data==='object')?r.data:{};
    recMonthCache.set(mk,out);
    return out;
  }
  return {};
}

async function fetchRecDayLogs(dk,force,mySeq){
  if(!force&&recDayLogsCache.has(dk))return recDayLogsCache.get(dk);
  const r=await fetchEspHistory('logs',dk,force,mySeq);
  if(r&&r.aborted)return [];
  recordProxyOutcome(r);
  if(r&&r.ok){
    const arr=(r.data&&typeof r.data==='object')
      ?Object.entries(r.data).map(([k,v])=>({ts:Number((v&&v.ts)||k),...v})).filter(x=>x.ts>1700000000).sort((a,b)=>a.ts-b.ts)
      :[];
    recDayLogsCache.set(dk,arr);
    return arr;
  }
  return [];
}

async function fetchRecDayEvents(dk,force,mySeq){
  if(!force&&recDayEvtsCache.has(dk))return recDayEvtsCache.get(dk);
  const r=await fetchEspHistory('events',dk,force,mySeq);
  if(r&&r.aborted)return [];
  recordProxyOutcome(r);
  if(r&&r.ok){
    const arr=(r.data&&typeof r.data==='object')
      ?Object.values(r.data).filter(x=>x&&x.ts>1700000000).sort((a,b)=>b.ts-a.ts)
      :[];
    recDayEvtsCache.set(dk,arr);
    return arr;
  }
  return [];
}

async function fetchLocalTodayFallback(){
  try{
    const r=await api('/api/today',4500);
    return await r.json();
  }catch(_){return null;}
}

function aggregateDailyList(rows){
  const a={days:0,n:0,phN:0,ecN:0,cN:0,okN:0,phSum:0,phMin:Infinity,phMax:-Infinity,ecSum:0,ecMin:Infinity,ecMax:-Infinity,tSum:0,tMin:Infinity,tMax:-Infinity,hSum:0,hMin:Infinity,hMax:-Infinity,aqiSum:0,dEc:0,dPhU:0,dPhD:0,tests:0,lowW:0};
  rows.forEach(r=>{
    if(!r||typeof r!=='object')return;
    const rn=Number(r.n||0),rPhN=Number(r.phN!==undefined?r.phN:rn),rEcN=Number(r.ecN!==undefined?r.ecN:rn),rCN=Number(r.cN!==undefined?r.cN:rn);
    if(rn>0||Number(r.tests||0)>0||Number(r.dEc||0)>0||Number(r.dPhU||0)>0||Number(r.dPhD||0)>0||Number(r.lowW||0)>0)a.days++;
    a.n+=rn;a.okN+=Number(r.okN||0);
    if(rPhN>0){
      a.phN+=rPhN;a.phSum+=(r.phSum!==undefined)?Number(r.phSum):(Number(r.phAvg||0)*rPhN);
      if(Number(r.phMin)>0.1)a.phMin=Math.min(a.phMin,Number(r.phMin));
      if(Number(r.phMax)>0.1)a.phMax=Math.max(a.phMax,Number(r.phMax));
    }
    if(rEcN>0){
      a.ecN+=rEcN;a.ecSum+=(r.ecSum!==undefined)?Number(r.ecSum):(Number(r.ecAvg||0)*rEcN);
      if(Number(r.ecMin)>0.01)a.ecMin=Math.min(a.ecMin,Number(r.ecMin));
      if(Number(r.ecMax)>0.01)a.ecMax=Math.max(a.ecMax,Number(r.ecMax));
    }
    if(rCN>0){
      a.cN+=rCN;
      a.tSum+=(r.tSum!==undefined)?Number(r.tSum):(Number(r.tAvg||0)*rCN);
      a.hSum+=(r.hSum!==undefined)?Number(r.hSum):(Number(r.hAvg||0)*rCN);
      if(r.tMin!==undefined&&Number(r.tMin)>-80&&Number(r.tMin)<85)a.tMin=Math.min(a.tMin,Number(r.tMin));
      if(r.tMax!==undefined&&Number(r.tMax)>-80&&Number(r.tMax)<85)a.tMax=Math.max(a.tMax,Number(r.tMax));
      if(r.hMin!==undefined&&Number(r.hMin)>=0&&Number(r.hMin)<=100)a.hMin=Math.min(a.hMin,Number(r.hMin));
      if(r.hMax!==undefined&&Number(r.hMax)>=0&&Number(r.hMax)<=100)a.hMax=Math.max(a.hMax,Number(r.hMax));
      a.aqiSum+=Number(r.aqiSum||0);
    }
    a.dEc+=Number(r.dEc||0);a.dPhU+=Number(r.dPhU||0);a.dPhD+=Number(r.dPhD||0);a.tests+=Number(r.tests||0);a.lowW+=Number(r.lowW||0);
  });
  a.phAvg=a.phN>0?a.phSum/a.phN:null;
  a.ecAvg=a.ecN>0?a.ecSum/a.ecN:null;
  a.tAvg=a.cN>0?a.tSum/a.cN:null;
  a.hAvg=a.cN>0?a.hSum/a.cN:null;
  a.aqiAvg=a.cN>0?Math.round(a.aqiSum/a.cN):null;
  const okDen=Math.min(a.phN,a.ecN);
  a.okPct=okDen>0?Math.min(100,Math.round((a.okN/okDen)*100)):null;
  ['phMin','phMax','ecMin','ecMax','tMin','tMax','hMin','hMax'].forEach(k=>{if(!isFinite(a[k]))a[k]=null;});
  return a;
}

function getRecTargets(){
  const st=window.__SH_LAST_STATUS__||{};
  return {phMin:Number(st.phMin??5.5),phMax:Number(st.phMax??6.5),ecMin:Number(st.ecMin??1.2),ecMax:Number(st.ecMax??1.5),tFanOn:Number(st.tFanOn??29.0),hMistOn:Number(st.hMistOn??35),simMode:!!st.simMode,wifiOk:st.wifiOk!==false,fbCfg:st.fbCfg!==false,staIP:st.staIP||'',devId:st.deviceId||'UNIT'};
}
function setRecBadge(id,text,isWarn){const el=document.getElementById(id);if(!el)return;el.innerText=text;el.className='t-badge'+(isWarn?' warn':'');}
function setRecMode(mode){
  ensureRecDefaults();recState.mode=mode;recState.hoverIdx=-1;
  ['day','week','month','all'].forEach(m=>{const b=document.getElementById('recMode-'+m);if(b)b.classList.toggle('active',m===mode);});
  syncRecPickers();loadRecordsView(false);
}
function syncRecPickers(){
  ['day','week','month','all'].forEach(m=>{const b=document.getElementById('recMode-'+m);if(b)b.classList.toggle('active',m===recState.mode);});
  const di=document.getElementById('recDateInput'),ms=document.getElementById('recMonthSelect'),al=document.getElementById('recAllLabel'),pb=document.getElementById('recPrevBtn'),nb=document.getElementById('recNextBtn');
  if(di){di.style.display=(recState.mode==='day'||recState.mode==='week')?'block':'none';di.value=recState.dateKey;}
  if(ms){
    ms.style.display=(recState.mode==='month')?'block':'none';
    const opts=new Set(recState.monthsList);opts.add(recState.monthKey);
    ms.innerHTML=Array.from(opts).sort().reverse().map(mk=>`<option value="${mk}"${mk===recState.monthKey?' selected':''}>${fmtMonthLabel(mk)}</option>`).join('');
  }
  if(al)al.style.display=(recState.mode==='all')?'block':'none';
  if(pb)pb.style.display=(recState.mode==='all')?'none':'inline-block';
  if(nb)nb.style.display=(recState.mode==='all')?'none':'inline-block';
}
function stepRecPeriod(delta){
  ensureRecDefaults();
  if(recState.mode==='day')recState.dateKey=addDaysToKey(recState.dateKey,delta);
  else if(recState.mode==='week')recState.dateKey=addDaysToKey(recState.dateKey,delta*7);
  else if(recState.mode==='month')recState.monthKey=addMonthsToKey(recState.monthKey,delta);
  if(recState.mode!=='month')recState.monthKey=recState.dateKey.slice(0,7);
  recState.hoverIdx=-1;syncRecPickers();loadRecordsView(false);
}
function onRecDatePick(){const v=(document.getElementById('recDateInput')||{}).value;if(/^\d{4}-\d{2}-\d{2}$/.test(v)){recState.dateKey=v;recState.monthKey=v.slice(0,7);recState.hoverIdx=-1;loadRecordsView(false);}}
function onRecMonthPick(){const v=(document.getElementById('recMonthSelect')||{}).value;if(/^\d{4}-\d{2}$/.test(v)){recState.monthKey=v;recState.hoverIdx=-1;loadRecordsView(false);}}
function setRecMetric(metric){
  recState.metric=metric;recState.hoverIdx=-1;
  const bw=document.getElementById('recMet-water'),bc=document.getElementById('recMet-climate');
  if(bw)bw.classList.toggle('active',metric==='water');if(bc)bc.classList.toggle('active',metric==='climate');
  const leg=document.getElementById('recLegendRow');
  if(leg)leg.innerHTML=metric==='water'
    ?'<div class="leg-item"><span class="leg-dot" style="background:#38bdf8;"></span>pH (Left)</div><div class="leg-item"><span class="leg-dot" style="background:#4ade80;"></span>EC mS/cm (Right)</div><div class="leg-item"><span class="leg-dot" style="background:rgba(56,189,248,.32);border:1px dashed #38bdf8;"></span>pH Target Band</div>'
    :'<div class="leg-item"><span class="leg-dot" style="background:#f59e0b;"></span>Temp °C (Left)</div><div class="leg-item"><span class="leg-dot" style="background:#a855f7;"></span>RH % (Right)</div><div class="leg-item"><span class="leg-dot" style="background:rgba(74,222,128,.22);border:1px dashed #4ade80;"></span>Lettuce Ideal 18–26°C</div>';
  drawRecChart();
}
function setRecEvtFilter(flt,btn){recState.evtFilter=flt;document.querySelectorAll('.rec-flt').forEach(b=>b.classList.remove('active'));if(btn)btn.classList.add('active');renderRecEventsList();}
function drillToDay(dk){recState.dateKey=dk;recState.monthKey=dk.slice(0,7);setRecMode('day');}
function drillToMonth(mk){recState.monthKey=mk;setRecMode('month');}
function openInspectedBatchHistory(){
  const b=window.__SH_INSPECTED_BATCH__;if(!b||!b.sown)return;
  const p=getManilaDateParts(Number(b.sown)*1000);
  recState.monthKey=p.monthKey;recState.dateKey=p.dateKey;
  switchTab('records');setRecMode('month');
}

async function loadRecordsView(force=false){
  clearTimeout(window.__SH_REC_TIMER__);
  ensureRecDefaults();bindRecChartPointer();
  const mySeq=++recState.reqSeq;
  if(force){clearRecordsCache();}
  recState.lastSource='cloud';recState.lastErr='';recState.tooLarge=false;recState.monthsCapped=false;
  const csvBox=document.getElementById('recCsvBox');if(csvBox)csvBox.style.display='none';

  const badge=document.getElementById('recSyncBadge');
  if(badge){badge.innerText='LOADING...';badge.className='t-badge tnum';}

  const tgt=getRecTargets(),nowP=getManilaDateParts(),devLabel=tgt.devId||'UNIT';
  const notice=document.getElementById('recNoticeBox'),breakPanel=document.getElementById('recBreakdownPanel'),evtsPanel=document.getElementById('recEventsPanel');

  if(!tgt.fbCfg){
    recState.lastSource='nofb';
    recState.monthsList=[nowP.monthKey];
  }else if(!tgt.wifiOk){
    recState.lastSource='offline';
    recState.monthsList=[nowP.monthKey];
  }else{
    await fetchRecMonths(force,mySeq);
    if(mySeq!==recState.reqSeq)return;
  }
  syncRecPickers();

  let agg=aggregateDailyList([]),titleStr='',metaStr='',hasData=false,usedLocalFallback=false;
  const canQueryCloud=(recState.lastSource==='cloud');

  if(recState.mode==='day'){
    const dk=recState.dateKey,mk=dk.slice(0,7);
    let mMap={},logs=[],evts=[];
    if(canQueryCloud){
      mMap=await fetchRecMonthDaily(mk,force,mySeq);
      if(mySeq!==recState.reqSeq)return;
      if(recState.lastSource==='cloud'){
        logs=await fetchRecDayLogs(dk,force,mySeq);
        if(mySeq!==recState.reqSeq)return;
      }
      if(recState.lastSource==='cloud'){
        evts=await fetchRecDayEvents(dk,force,mySeq);
        if(mySeq!==recState.reqSeq)return;
      }
    }
    let dayRow=(mMap&&mMap[dk])?mMap[dk]:null;
    // Offline / unsynced fallback: pull today's NVS DailyRollup + last 12 RAM events directly from ESP32
    if(dk===nowP.dateKey&&(!dayRow||(recState.lastSource!=='cloud'))){
      const loc=await fetchLocalTodayFallback();
      if(mySeq!==recState.reqSeq)return;
      if(loc&&loc.daily&&(!loc.daily.d||loc.daily.d===dk)){
        const ld=loc.daily;
        if(!dayRow&&(Number(ld.n||0)>0||Number(ld.tests||0)>0||Number(ld.dEc||0)>0||Number(ld.dPhU||0)>0||Number(ld.dPhD||0)>0||Number(ld.lowW||0)>0)){
          dayRow=ld;usedLocalFallback=true;
        }
        if(!evts.length&&Array.isArray(loc.events)&&loc.events.length){
          evts=[...loc.events].reverse();usedLocalFallback=true;
        }
      }
    }
    recState.curLogs=logs;recState.curEvents=evts;

    if(dayRow){
      agg=aggregateDailyList([dayRow]);
    }else if(logs.length){
      const synth={d:dk,n:0,phN:0,ecN:0,cN:0,okN:0,phSum:0,phMin:99,phMax:0,ecSum:0,ecMin:99,ecMax:0,tSum:0,tMin:99,tMax:-99,hSum:0,hMin:99,hMax:0,aqiSum:0,dEc:0,dPhU:0,dPhD:0,tests:0,lowW:0};
      logs.forEach(p=>{
        synth.n++;
        const vp=p.ph!==null&&p.ph!==undefined&&Number(p.ph)>0.5,ve=p.ec!==null&&p.ec!==undefined&&Number(p.ec)>0.02;
        if(vp){const v=Number(p.ph);synth.phN++;synth.phSum+=v;synth.phMin=Math.min(synth.phMin,v);synth.phMax=Math.max(synth.phMax,v);}
        if(ve){const v=Number(p.ec);synth.ecN++;synth.ecSum+=v;synth.ecMin=Math.min(synth.ecMin,v);synth.ecMax=Math.max(synth.ecMax,v);}
        if(vp&&ve&&p.ph>=tgt.phMin&&p.ph<=tgt.phMax&&p.ec>=tgt.ecMin&&p.ec<=tgt.ecMax)synth.okN++;
        if(p.t!==null&&p.t!==undefined){const t=Number(p.t),h=Number(p.h??0);synth.cN++;synth.tSum+=t;synth.tMin=Math.min(synth.tMin,t);synth.tMax=Math.max(synth.tMax,t);synth.hSum+=h;synth.hMin=Math.min(synth.hMin,h);synth.hMax=Math.max(synth.hMax,h);synth.aqiSum+=Number(p.aqi||0);}
        if(p.src==='T')synth.tests++;
      });
      agg=aggregateDailyList([synth]);
    }
    hasData=agg.n>0||agg.tests>0||agg.dEc>0||agg.dPhU>0||agg.dPhD>0||agg.lowW>0||logs.length>0||evts.length>0;
    const dt=new Date(parseDateKeyUTC(dk));
    titleStr=`📅 ${REC_DAY_NAMES[dt.getUTCDay()]}, ${fmtShortDateLabel(dk)}, ${dt.getUTCFullYear()}`;
    metaStr=usedLocalFallback&&!logs.length?`${agg.n} local samples • ${evts.length} recent events`:`${logs.length||agg.n} readings • ${evts.length} events`;

    recState.chartPoints=logs.map(p=>({
      xLbl:fmtManilaTimeShort(p.ts),tipTitle:`${fmtManilaTimeShort(p.ts)} (${p.src==='T'?'Auto Test':'Log'})`,
      ph:(p.ph!==null&&p.ph!==undefined&&Number(p.ph)>0.5)?Number(p.ph):null,
      ec:(p.ec!==null&&p.ec!==undefined&&Number(p.ec)>0.02)?Number(p.ec):null,
      t:(p.t!==null&&p.t!==undefined)?Number(p.t):null,
      h:(p.h!==null&&p.h!==undefined)?Number(p.h):null,
      extra:`AQI ${p.aqi??'--'}`
    }));

    if(breakPanel)breakPanel.style.display='none';
    if(evtsPanel)evtsPanel.style.display='block';
    renderRecEventsList();renderRecRawTable();

    recState.lastExportName=`SmartHydro_${devLabel}_Day_${dk}.csv`;
    if(logs.length){
      recState.lastExportHeaders=['Date','Time (Manila)','Type','pH','EC (mS/cm)','PPM (x700)','Temp (C)','Humidity (%RH)','AQI'];
      recState.lastExportRows=logs.map(p=>[dk,fmtManilaTimeShort(p.ts),p.src==='T'?'Auto Test':'Periodic',p.ph??'',p.ec??'',p.ec?Math.round(p.ec*PPM_MULT):'',p.t??'',p.h??'',p.aqi??'']);
    }else if(hasData){
      recState.lastExportHeaders=['Date','Samples','Avg pH','Min pH','Max pH','Avg EC','Min EC','Max EC','Avg Temp (C)','Avg RH (%)','In-Target %','Tests','Nut A/B','pH UP','pH DOWN','Low Water'];
      recState.lastExportRows=[[dk,agg.n,agg.phAvg!==null?agg.phAvg.toFixed(2):'',agg.phMin!==null?agg.phMin.toFixed(2):'',agg.phMax!==null?agg.phMax.toFixed(2):'',agg.ecAvg!==null?agg.ecAvg.toFixed(2):'',agg.ecMin!==null?agg.ecMin.toFixed(2):'',agg.ecMax!==null?agg.ecMax.toFixed(2):'',agg.tAvg!==null?agg.tAvg.toFixed(1):'',agg.hAvg!==null?agg.hAvg.toFixed(1):'',agg.okPct??'',agg.tests,agg.dEc,agg.dPhU,agg.dPhD,agg.lowW]];
    }else{recState.lastExportRows=[];}
  }else if(recState.mode==='week'){
    const keys=getWeekRangeKeys(recState.dateKey);
    const needed=Array.from(new Set(keys.map(k=>k.slice(0,7))));
    const merged={};
    if(canQueryCloud){
      for(const mk of needed){
        const mm=await fetchRecMonthDaily(mk,force,mySeq);
        if(mySeq!==recState.reqSeq)return;
        Object.assign(merged,mm);
        if(recState.lastSource!=='cloud')break;
      }
    }
    const rows=keys.map(k=>merged[k]).filter(Boolean);
    agg=aggregateDailyList(rows);hasData=rows.length>0;
    titleStr=`📆 Week: ${fmtShortDateLabel(keys[0])} – ${fmtShortDateLabel(keys[6])}, ${keys[6].slice(0,4)}`;
    metaStr=`${rows.length}/7 days recorded • ${agg.n} samples`;
    recState.chartPoints=keys.map(k=>{
      const r=merged[k],dt=new Date(parseDateKeyUTC(k)),ra=r?aggregateDailyList([r]):null;
      return {xLbl:`${REC_DAY_NAMES[dt.getUTCDay()]} ${k.slice(8)}`,tipTitle:`${REC_DAY_NAMES[dt.getUTCDay()]} ${fmtShortDateLabel(k)}`,ph:ra?ra.phAvg:null,ec:ra?ra.ecAvg:null,t:ra?ra.tAvg:null,h:ra?ra.hAvg:null,extra:ra?`Doses ${ra.dEc+ra.dPhU+ra.dPhD} • OK ${ra.okPct??'--'}%`:'No data'};
    });
    if(breakPanel)breakPanel.style.display='block';
    if(evtsPanel)evtsPanel.style.display='none';
    document.getElementById('recBreakTitle').innerText='📅 Weekly Daily Averages (Tap day)';
    renderRecBreakdownDays(keys,merged);
    recState.lastExportName=`SmartHydro_${devLabel}_Week_${keys[0]}_to_${keys[6]}.csv`;
    recState.lastExportHeaders=['Date','Samples','Avg pH','Min pH','Max pH','Avg EC','Min EC','Max EC','Avg Temp (C)','Avg RH (%)','In-Target %','Tests','Nut A/B','pH UP','pH DOWN','Low Water'];
    recState.lastExportRows=keys.map(k=>{const r=merged[k];if(!r)return [k,0,'','','','','','','','','',0,0,0,0,0];const ra=aggregateDailyList([r]);return [k,ra.n,ra.phAvg!==null?ra.phAvg.toFixed(2):'',ra.phMin!==null?ra.phMin.toFixed(2):'',ra.phMax!==null?ra.phMax.toFixed(2):'',ra.ecAvg!==null?ra.ecAvg.toFixed(2):'',ra.ecMin!==null?ra.ecMin.toFixed(2):'',ra.ecMax!==null?ra.ecMax.toFixed(2):'',ra.tAvg!==null?ra.tAvg.toFixed(1):'',ra.hAvg!==null?ra.hAvg.toFixed(1):'',ra.okPct??'',ra.tests,ra.dEc,ra.dPhU,ra.dPhD,ra.lowW];});
  }else if(recState.mode==='month'){
    const mk=recState.monthKey;
    const mMap=canQueryCloud?(await fetchRecMonthDaily(mk,force,mySeq)):{};
    if(mySeq!==recState.reqSeq)return;
    const [yr,mo]=mk.split('-').map(Number),daysInMo=new Date(Date.UTC(yr,mo,0)).getUTCDate(),keys=[];
    for(let dy=1;dy<=daysInMo;dy++)keys.push(`${yr}-${String(mo).padStart(2,'0')}-${String(dy).padStart(2,'0')}`);
    const rows=keys.map(k=>mMap[k]).filter(Boolean);
    agg=aggregateDailyList(rows);hasData=rows.length>0;
    titleStr=`🗓️ Month: ${fmtMonthLabel(mk)}`;metaStr=`${rows.length}/${daysInMo} days recorded • ${agg.n} samples`;
    recState.chartPoints=keys.map(k=>{
      const r=mMap[k],ra=r?aggregateDailyList([r]):null;
      return {xLbl:String(Number(k.slice(8))),tipTitle:`${fmtShortDateLabel(k)}, ${yr}`,ph:ra?ra.phAvg:null,ec:ra?ra.ecAvg:null,t:ra?ra.tAvg:null,h:ra?ra.hAvg:null,extra:ra?`Doses ${ra.dEc+ra.dPhU+ra.dPhD} • OK ${ra.okPct??'--'}%`:'No data'};
    });
    if(breakPanel)breakPanel.style.display='block';
    if(evtsPanel)evtsPanel.style.display='none';
    document.getElementById('recBreakTitle').innerText=`📅 ${fmtMonthLabel(mk)} — Daily Averages`;
    renderRecBreakdownDays([...keys].reverse(),mMap);
    recState.lastExportName=`SmartHydro_${devLabel}_Month_${mk}.csv`;
    recState.lastExportHeaders=['Date','Samples','Avg pH','Min pH','Max pH','Avg EC','Min EC','Max EC','Avg Temp (C)','Avg RH (%)','In-Target %','Tests','Nut A/B','pH UP','pH DOWN','Low Water'];
    recState.lastExportRows=keys.filter(k=>mMap[k]).map(k=>{const ra=aggregateDailyList([mMap[k]]);return [k,ra.n,ra.phAvg!==null?ra.phAvg.toFixed(2):'',ra.phMin!==null?ra.phMin.toFixed(2):'',ra.phMax!==null?ra.phMax.toFixed(2):'',ra.ecAvg!==null?ra.ecAvg.toFixed(2):'',ra.ecMin!==null?ra.ecMin.toFixed(2):'',ra.ecMax!==null?ra.ecMax.toFixed(2):'',ra.tAvg!==null?ra.tAvg.toFixed(1):'',ra.hAvg!==null?ra.hAvg.toFixed(1):'',ra.okPct??'',ra.tests,ra.dEc,ra.dPhU,ra.dPhD,ra.lowW];});
  }else{
    let months=[...recState.monthsList].sort();
    if(months.length>12){months=months.slice(-12);recState.monthsCapped=true;}
    const allRows=[],monthSummaries=[];
    for(const mk of months){
      const mm=canQueryCloud&&recState.lastSource==='cloud'?(await fetchRecMonthDaily(mk,force,mySeq)):{};
      if(mySeq!==recState.reqSeq)return;
      const rows=Object.values(mm||{});rows.forEach(r=>allRows.push(r));
      monthSummaries.push({mk,agg:aggregateDailyList(rows)});
    }
    agg=aggregateDailyList(allRows);hasData=allRows.length>0;
    titleStr=`📚 Previous Months (${months.length}${recState.monthsCapped?' latest':''})`;
    metaStr=`${agg.days} total days • ${agg.n} samples`;
    recState.chartPoints=monthSummaries.map(({mk,agg:ma})=>({xLbl:fmtMonthLabel(mk).replace(' 20'," '"),tipTitle:fmtMonthLabel(mk),ph:ma.phAvg,ec:ma.ecAvg,t:ma.tAvg,h:ma.hAvg,extra:`${ma.days}d • Doses ${ma.dEc+ma.dPhU+ma.dPhD} • OK ${ma.okPct??'--'}%`}));
    if(breakPanel)breakPanel.style.display='block';
    if(evtsPanel)evtsPanel.style.display='none';
    document.getElementById('recBreakTitle').innerText='📚 Monthly Comparison (Tap month)';
    const tb=document.getElementById('recBreakTbody');
    if(tb){
      tb.innerHTML=[...monthSummaries].reverse().map(({mk,agg:ma})=>{
        const doses=ma.dEc+ma.dPhU+ma.dPhD;
        return `<tr class="rec-tbl-row" onclick="drillToMonth('${mk}')"><td><b>${fmtMonthLabel(mk)}</b><div style="font-size:.6rem;color:#94a3b8;">${ma.days}d</div></td><td class="tnum" style="color:#38bdf8;font-weight:800;">${ma.phAvg!==null?ma.phAvg.toFixed(2):'--'}</td><td class="tnum" style="color:#4ade80;font-weight:800;">${ma.ecAvg!==null?ma.ecAvg.toFixed(2):'--'}</td><td class="tnum" style="color:#fbbf24;">${ma.tAvg!==null?ma.tAvg.toFixed(1)+'°':'--'}</td><td class="tnum">${doses}</td><td class="tnum" style="font-weight:800;color:${(ma.okPct??0)>=80?'#4ade80':'#fde68a'};">${ma.okPct!==null?ma.okPct+'%':'--'}</td></tr>`;
      }).join('')||'<tr><td colspan="6" style="text-align:center;padding:16px;color:#94a3b8;">No monthly records yet.</td></tr>';
    }
    recState.lastExportName=`SmartHydro_${devLabel}_AllMonths.csv`;
    recState.lastExportHeaders=['Month','Days','Samples','Avg pH','Min pH','Max pH','Avg EC','Min EC','Max EC','Avg Temp (C)','Avg RH (%)','In-Target %','Tests','Nut A/B','pH UP','pH DOWN','Low Water'];
    recState.lastExportRows=[...monthSummaries].reverse().map(({mk,agg:ma})=>[mk,ma.days,ma.n,ma.phAvg!==null?ma.phAvg.toFixed(2):'',ma.phMin!==null?ma.phMin.toFixed(2):'',ma.phMax!==null?ma.phMax.toFixed(2):'',ma.ecAvg!==null?ma.ecAvg.toFixed(2):'',ma.ecMin!==null?ma.ecMin.toFixed(2):'',ma.ecMax!==null?ma.ecMax.toFixed(2):'',ma.tAvg!==null?ma.tAvg.toFixed(1):'',ma.hAvg!==null?ma.hAvg.toFixed(1):'',ma.okPct??'',ma.tests,ma.dEc,ma.dPhU,ma.dPhD,ma.lowW]);
  }

  document.getElementById('recPeriodTitle').innerText=titleStr;
  document.getElementById('recSampleMeta').innerText=metaStr;
  if(badge){
    if(recState.lastSource==='nofb')setRecBadge('recSyncBadge','LOCAL ONLY',true);
    else if(recState.lastSource==='offline')setRecBadge('recSyncBadge','OFFLINE • TODAY',true);
    else if(recState.lastSource==='err')setRecBadge('recSyncBadge',recState.lastErr||'SYNC ERR',true);
    else if(usedLocalFallback)setRecBadge('recSyncBadge','LOCAL TODAY',false);
    else setRecBadge('recSyncBadge',hasData?'CLOUD SYNCED':'NO DATA',!hasData);
  }

  if(notice){
    notice.className='rec-notice';
    if(recState.lastSource==='nofb'){
      notice.className='rec-notice info';notice.style.display='block';
      notice.innerHTML='ℹ️ <b>Wala pang naka-save na Firebase URL sa Settings.</b> Ipinapakita muna ang <b>local Today rollup</b> ng ESP32. Ilagay ang Firebase URL + Auth sa <b>AI &amp; Cal → Settings</b> para ma-save ang full Week/Month history.';
    }else if(recState.lastSource==='offline'){
      notice.style.display='block';
      notice.innerHTML='📡 <b>OFFLINE MODE (Walang Router WiFi ang ESP32):</b> Ipinapakita ang <b>Today local average at huling 12 events</b> mula sa ESP32 memory. Awtomatikong ia-upload ito sa Firebase at lalabas ang Week/Month/Previous Months kapag nakakonekta ulit ang ESP32 sa WiFi router.';
    }else if(recState.lastSource==='err'){
      notice.className='rec-notice err';notice.style.display='block';
      const tip=(recState.lastErr==='HTTP 403')?'I-check ang <b>Firebase Realtime Database Rules</b> para may read/write permission ang unit account.':((recState.lastErr==='HTTP 401'||recState.lastErr==='AUTH_FAILED')?'I-check ang <b>Firebase API Key, Email, at Password</b> sa Settings.':'I-check ang internet connection ng router at i-tap ang <b>🔄 Sync from Cloud</b>.');
      notice.innerHTML=`⚠️ <b>Hindi makuha ang cloud history (${escHtml(recState.lastErr)}):</b> ${tip}`;
    }else if(recState.tooLarge){
      notice.style.display='block';
      notice.innerHTML='📦 <b>Sobrang dami ng raw logs ngayong araw (&gt;48 KB):</b> Pinrotektahan ng ESP32 ang memory nito kaya naka-display pa rin ang <b>Daily Average</b>. Buksan ang Online Android App para sa kumpletong raw list.';
    }else if(tgt.simMode){
      notice.style.display='block';
      notice.innerHTML='🧪 <b>Simulation Mode is ON:</b> Pansamantalang naka-pause ang pag-save ng bagong readings para hindi mahaluan ng fake values ang totoong harvest record ng lettuce mo. I-off ang Sim Mode kapag nakakabit na ang real probes.';
    }else if(recState.monthsCapped){
      notice.className='rec-notice info';notice.style.display='block';
      notice.innerHTML='📚 <b>Pinapakita ang huling 12 buwan</b> para manatiling mabilis ang ESP32. Pumunta sa <b>Month</b> tab dropdown para tingnan ang mas lumang buwan.';
    }else if(!hasData){
      notice.style.display='block';
      notice.innerHTML='ℹ️ <b>Wala pang saved record para sa petsang ito.</b> Siguraduhing naka-sync ang <b>DS3231/NTP Manila time</b> at naka-off ang Sim Mode. Awtomatiko itong maglo-log tuwing 15 min at pagkatapos ng bawat Auto pH/EC Test!';
    }else{notice.style.display='none';}
  }

  renderRecKpis(agg,tgt);renderRecInsights(agg,tgt,hasData);drawRecChart();
}

function renderRecKpis(a,tgt){
  document.getElementById('rkPhVal').innerText=a.phAvg!==null?a.phAvg.toFixed(2):'--';
  document.getElementById('rkPhSub').innerText=a.phAvg!==null&&a.phMin!==null?`Min ${a.phMin.toFixed(2)} • Max ${a.phMax.toFixed(2)}`:`Target ${tgt.phMin.toFixed(1)}–${tgt.phMax.toFixed(1)}`;
  if(a.phAvg===null)setRecBadge('rkPhBadge','NO DATA',true);else if(a.phAvg<tgt.phMin)setRecBadge('rkPhBadge','LOW',true);else if(a.phAvg>tgt.phMax)setRecBadge('rkPhBadge','HIGH',true);else setRecBadge('rkPhBadge','OPTIMAL',false);

  document.getElementById('rkEcVal').innerText=a.ecAvg!==null?a.ecAvg.toFixed(2):'--';
  document.getElementById('rkEcSub').innerText=a.ecAvg!==null&&a.ecMin!==null?`${Math.round(a.ecAvg*PPM_MULT)} PPM • ${a.ecMin.toFixed(2)}–${a.ecMax.toFixed(2)}`:`Target ${tgt.ecMin.toFixed(1)}–${tgt.ecMax.toFixed(1)}`;
  if(a.ecAvg===null)setRecBadge('rkEcBadge','NO DATA',true);else if(a.ecAvg<tgt.ecMin)setRecBadge('rkEcBadge','LOW',true);else if(a.ecAvg>tgt.ecMax)setRecBadge('rkEcBadge','HIGH',true);else setRecBadge('rkEcBadge','OPTIMAL',false);

  document.getElementById('rkTempVal').innerText=a.tAvg!==null?`${a.tAvg.toFixed(1)}°C`:'--';
  document.getElementById('rkTempSub').innerText=a.tAvg!==null&&a.tMin!==null?`Min ${a.tMin.toFixed(1)}° • Max ${a.tMax.toFixed(1)}°`:'Ideal 18–26°C';
  if(a.tAvg===null)setRecBadge('rkTempBadge','NO DATA',true);else if(a.tAvg>=tgt.tFanOn)setRecBadge('rkTempBadge','HOT',true);else if(a.tAvg>26.5)setRecBadge('rkTempBadge','WARM',true);else setRecBadge('rkTempBadge','GOOD',false);

  document.getElementById('rkHumVal').innerText=a.hAvg!==null?`${a.hAvg.toFixed(0)}%`:'--';
  document.getElementById('rkHumSub').innerText=a.hAvg!==null&&a.hMin!==null?`Min ${a.hMin.toFixed(0)}% • Max ${a.hMax.toFixed(0)}%`:'Ideal 50–70% RH';
  if(a.hAvg===null)setRecBadge('rkHumBadge','NO DATA',true);else if(a.hAvg<tgt.hMistOn)setRecBadge('rkHumBadge','DRY',true);else if(a.hAvg>80)setRecBadge('rkHumBadge','HUMID',true);else setRecBadge('rkHumBadge','PERFECT',false);

  document.getElementById('rsOkPct').innerText=a.okPct!==null?`${a.okPct}%`:'--%';
  document.getElementById('rsTests').innerText=a.tests;document.getElementById('rsDEc').innerText=a.dEc;
  document.getElementById('rsDPhU').innerText=a.dPhU;document.getElementById('rsDPhD').innerText=a.dPhD;document.getElementById('rsLowW').innerText=a.lowW;
}

function renderRecInsights(a,tgt,hasData){
  const box=document.getElementById('recInsightList');if(!box)return;
  if(!hasData||(a.phAvg===null&&a.ecAvg===null&&a.tAvg===null)){
    setRecBadge('recScoreBadge','WAITING',true);
    box.innerHTML='<div class="rec-ins">Maghintay ng ilang logged readings para makita ang automatic Lettuce Propagation recommendations.</div>';
    return;
  }
  const items=[];let score=100;
  if(a.phAvg!==null){
    if(a.phAvg<tgt.phMin){score-=18;items.push({cls:'warn',txt:`⬆️ <b>Mababa ang Avg pH (${a.phAvg.toFixed(2)}):</b> Nasa ibaba ng target (${tgt.phMin.toFixed(1)}–${tgt.phMax.toFixed(1)}). Puwedeng magka-Calcium deficiency (tipburn) ang lettuce. I-check ang pH UP dosing o bawasan nang bahagya ang pH DOWN burst.`});}
    else if(a.phAvg>tgt.phMax){score-=18;items.push({cls:'warn',txt:`⬇️ <b>Mataas ang Avg pH (${a.phAvg.toFixed(2)}):</b> Lampas sa target (${tgt.phMin.toFixed(1)}–${tgt.phMax.toFixed(1)}). Hirap humigop ng Iron/Micronutrients (maninilaw ang dahon). I-check ang pH DOWN tank o raw water alkalinity.`});}
    else if(a.phAvg>6.3){score-=6;items.push({cls:'',txt:`💧 <b>pH Medyo Nasa Upper Edge (${a.phAvg.toFixed(2)}):</b> Pasok pa sa target, pero para sa pinaka-mabilis na paglaki ng lettuce seedlings, ideal i-center sa <b>5.8–6.1 pH</b>.`});}
    if(a.phMax!==null&&a.phMin!==null&&(a.phMax-a.phMin)>0.8){score-=10;items.push({cls:'warn',txt:`〰️ <b>Malawak ang pH Swing (${a.phMin.toFixed(2)} → ${a.phMax.toFixed(2)}):</b> Babaan ng 1s ang pH UP/DOWN burst o habaan ang Mixing time para hindi mag-overshoot ang dosing.`});}
  }
  if(a.ecAvg!==null){
    if(a.ecAvg<tgt.ecMin){score-=14;items.push({cls:'warn',txt:`⚡ <b>Mababa ang Avg EC (${a.ecAvg.toFixed(2)} / ${Math.round(a.ecAvg*PPM_MULT)} PPM):</b> Kung <i>seedling</i> (Day 1–14) pa lang, ok ang 0.8–1.2 EC; kung <i>grow-out lettuce</i> na, itaas ang Nut A/B dose o i-check kung ubos na ang concentrate tank.`});}
    else if(a.ecAvg>tgt.ecMax){score-=14;items.push({cls:'warn',txt:`⚠️ <b>Mataas ang Avg EC (${a.ecAvg.toFixed(2)} / ${Math.round(a.ecAvg*PPM_MULT)} PPM):</b> Panganib sa root burn at tipburn sa mainit na panahon! Magdagdag ng malinis na tubig (top-up) para bumaba sa target.`});}
    else if(a.ecAvg>1.55){items.push({cls:'',txt:`🌿 <b>EC Note (${a.ecAvg.toFixed(2)}):</b> Maganda para sa mature Romaine/Crisphead, pero kung bagong lipat na seedling pa lang, mas ligtas ibaba sa <b>1.0–1.2 EC</b>.`});}
  }
  if(a.tAvg!==null){
    if(a.tAvg>=29.0||(a.tMax!==null&&a.tMax>=33.0)){score-=18;items.push({cls:'err',txt:`🌡️ <b>Heat Stress Risk (Avg ${a.tAvg.toFixed(1)}°C${a.tMax!==null?', Peak '+a.tMax.toFixed(1)+'°C':''}):</b> Puwedeng mag-bolting (pumait) o magka-tipburn ang lettuce. Ibaba ang <b>Fan ON Temp</b> sa 27–28°C, dagdagan ng shade net, at siguraduhing tuloy-tuloy ang circulation tuwing tanghali.`});}
    else if(a.tAvg>27.0){score-=6;items.push({cls:'',txt:`☀️ <b>Medyo Mainit (Avg ${a.tAvg.toFixed(1)}°C):</b> Typical sa PH climate — panatilihing malakas ang exhaust fan at bahagyang ibaba ang EC (~1.2–1.3) kapag mainit ang tanghali.`});}
  }
  if(a.hAvg!==null){
    if(a.hAvg<42){score-=8;items.push({cls:'warn',txt:`💨 <b>Tuyo ang Hangin (Avg ${a.hAvg.toFixed(0)}% RH):</b> Mabilis mauhaw ang dahon at tataas ang EC. Itaas ang Mist ON trigger (hal. 40–45% RH).`});}
    else if(a.hAvg>80){score-=8;items.push({cls:'warn',txt:`🍄 <b>Masyadong Humid (Avg ${a.hAvg.toFixed(0)}% RH):</b> Iwas fungal/downy mildew at tipburn — palakasin ang exhaust airflow.`});}
  }
  if(a.dPhD>=6&&a.dPhD>a.dPhU*3)items.push({cls:'',txt:`🧪 <b>pH DOWN Usage (${a.dPhD}×):</b> Normal umakyat ang pH habang malakas humigop ng nitrate ang lettuce, pero i-double check ang raw water kung mataas ang alkalinity.`});
  if(a.lowW>0){score-=15;items.push({cls:'err',txt:`🛡️ <b>Low-Water Safety Halts (${a.lowW}×):</b> May pagkakataong bumaba ang tangke — paikliin ang refill interval o magkabit ng mechanical float top-up valve.`});}
  if(!items.length)items.push({cls:'',txt:`✅ <b>Napakagandang Stability!</b> Pasok ang average pH (${a.phAvg!==null?a.phAvg.toFixed(2):'--'}), EC (${a.ecAvg!==null?a.ecAvg.toFixed(2):'--'}), at klima sa target. I-keep ang settings na ito bilang reference recipe para sa susunod na lettuce batch!`});
  else if(a.okPct!==null&&a.okPct>=85)items.unshift({cls:'',txt:`✅ <b>${a.okPct}% In-Target Stability:</b> Maganda ang pangkalahatang kontrol ng pH at EC sa period na ito.`});
  score=Math.max(0,Math.min(100,score));
  setRecBadge('recScoreBadge',score>=88?`A • ${score}%`:(score>=74?`B • ${score}%`:(score>=58?`C • ${score}%`:`D • ${score}%`)),score<74);
  box.innerHTML=items.map(it=>`<div class="rec-ins${it.cls?' '+it.cls:''}">${it.txt}</div>`).join('');
}

function renderRecBreakdownDays(keys,dayMap){
  const tb=document.getElementById('recBreakTbody');if(!tb)return;
  const rows=[];
  keys.forEach(k=>{
    const r=dayMap[k];if(!r)return;
    const ra=aggregateDailyList([r]),dt=new Date(parseDateKeyUTC(k)),doses=ra.dEc+ra.dPhU+ra.dPhD;
    rows.push(`<tr class="rec-tbl-row" onclick="drillToDay('${k}')"><td><b>${fmtShortDateLabel(k)}</b><div style="font-size:.6rem;color:#94a3b8;">${REC_DAY_NAMES[dt.getUTCDay()]}</div></td><td class="tnum" style="color:#38bdf8;font-weight:800;">${ra.phAvg!==null?ra.phAvg.toFixed(2):'--'}</td><td class="tnum" style="color:#4ade80;font-weight:800;">${ra.ecAvg!==null?ra.ecAvg.toFixed(2):'--'}</td><td class="tnum" style="color:#fbbf24;">${ra.tAvg!==null?ra.tAvg.toFixed(1)+'°':'--'}</td><td class="tnum">${doses}${ra.lowW?' <span style="color:#f87171;">⚠️</span>':''}</td><td class="tnum" style="font-weight:800;color:${(ra.okPct??0)>=80?'#4ade80':'#fde68a'};">${ra.okPct!==null?ra.okPct+'%':'--'}</td></tr>`);
  });
  tb.innerHTML=rows.join('')||'<tr><td colspan="6" style="text-align:center;padding:16px;color:#94a3b8;">Walang daily record sa period na ito.</td></tr>';
}

function matchEvtFilter(cat,flt){
  if(flt==='ALL')return true;const c=String(cat||'');
  if(flt==='TEST')return c.startsWith('TEST');if(flt==='DOSE')return c.startsWith('DOSE');
  if(flt==='CLIM')return c==='FAN'||c==='MIST';if(flt==='SAFE')return c==='LOW_WATER'||c==='VALVE'||c==='BOOT';
  if(flt==='MAN')return c==='MANUAL'||c==='CONFIG';return true;
}
function renderRecEventsList(){
  const box=document.getElementById('recEvtList'),cnt=document.getElementById('recEvtCount');if(!box)return;
  const filtered=(recState.curEvents||[]).filter(e=>matchEvtFilter(e.cat,recState.evtFilter));
  if(cnt)cnt.innerText=filtered.length;
  if(!filtered.length){box.innerHTML='<div style="text-align:center;padding:18px;font-size:.75rem;color:#94a3b8;">Walang naitalang ganap para sa filter/araw na ito.</div>';return;}
  const icons={TEST_OK:'🧪',TEST_WARN:'⚠️',DOSE_EC:'⚡',DOSE_PHU:'⬆️',DOSE_PHD:'⬇️',FAN:'🌀',MIST:'💦',LOW_WATER:'🛡️',VALVE:'🚰',MANUAL:'👆',CONFIG:'⚙️',BOOT:'🔌'};
  box.innerHTML=filtered.map(e=>{
    const ico=icons[e.cat]||'•',sev=(e.sev==='ok'||e.sev==='warn'||e.sev==='err')?(' '+e.sev):'',meta=[];
    if(e.ph!==null&&e.ph!==undefined&&Number(e.ph)>0.5)meta.push(`pH ${Number(e.ph).toFixed(2)}`);
    if(e.ec!==null&&e.ec!==undefined&&Number(e.ec)>0.02)meta.push(`EC ${Number(e.ec).toFixed(2)}`);
    if(e.t!==null&&e.t!==undefined&&(Number(e.t)>-20&&Number(e.t)!==0))meta.push(`${Number(e.t).toFixed(1)}°C`);
    if(e.h!==null&&e.h!==undefined&&Number(e.h)>0)meta.push(`${Number(e.h).toFixed(0)}%`);
    return `<div class="rec-evt${sev}"><div class="rec-evt-tm tnum">${fmtManilaTimeShort(e.ts)}</div><div class="rec-evt-body"><div class="rec-evt-msg">${ico} ${escHtml(e.msg||e.cat||'Event')}</div>${meta.length?`<div class="rec-evt-meta tnum"><span>${meta.join(' • ')}</span></div>`:''}</div></div>`;
  }).join('');
}
function renderRecRawTable(){
  const tb=document.getElementById('recRawTbody'),cnt=document.getElementById('recRawCount');
  const logs=[...(recState.curLogs||[])].reverse();
  if(cnt)cnt.innerText=logs.length;if(!tb)return;
  tb.innerHTML=logs.map(p=>{
    const ph=(p.ph!==null&&p.ph!==undefined&&Number(p.ph)>0.5)?Number(p.ph).toFixed(2):'--';
    const ec=(p.ec!==null&&p.ec!==undefined&&Number(p.ec)>0.02)?`${Number(p.ec).toFixed(2)} (${Math.round(p.ec*PPM_MULT)})`:'--';
    return `<tr class="tnum"><td>${fmtManilaTimeShort(p.ts)}</td><td style="color:${p.src==='T'?'#4ade80':'#94a3b8'};font-weight:800;">${p.src==='T'?'TEST':'LOG'}</td><td style="color:#38bdf8;font-weight:800;">${ph}</td><td style="color:#4ade80;">${ec}</td><td style="color:#fbbf24;">${p.t!==null&&p.t!==undefined?Number(p.t).toFixed(1)+'°':'--'}</td><td style="color:#c084fc;">${p.h!==null&&p.h!==undefined?Number(p.h).toFixed(0)+'%':'--'}</td></tr>`;
  }).join('')||'<tr><td colspan="6" style="text-align:center;padding:12px;color:#94a3b8;">No readings yet.</td></tr>';
}

function bindRecChartPointer(){
  if(recState.chartBound)return;const cv=document.getElementById('recCanvas');if(!cv)return;
  recState.chartBound=true;
  const pick=cx=>{
    const pts=recState.chartPoints;if(!pts.length)return;
    const rect=cv.getBoundingClientRect(),padL=34,padR=34,pW=Math.max(10,rect.width-padL-padR);
    const rel=Math.max(0,Math.min(1,(cx-rect.left-padL)/pW));
    const idx=pts.length===1?0:Math.round(rel*(pts.length-1));
    if(idx!==recState.hoverIdx){recState.hoverIdx=idx;drawRecChart();}
  };
  cv.addEventListener('pointermove',e=>{if(e.pointerType!=='touch'||e.buttons)pick(e.clientX);});
  cv.addEventListener('pointerdown',e=>pick(e.clientX));
  window.addEventListener('resize',()=>{if(activeTab==='records')drawRecChart();});
}

function drawRecChart(){
  const cv=document.getElementById('recCanvas');if(!cv)return;
  const rect=cv.getBoundingClientRect();if(rect.width<20||rect.height<20)return;
  const dpr=Math.min(window.devicePixelRatio||1,2);
  cv.width=Math.round(rect.width*dpr);cv.height=Math.round(rect.height*dpr);
  const ctx=cv.getContext('2d');ctx.scale(dpr,dpr);
  const W=rect.width,H=rect.height;ctx.clearRect(0,0,W,H);
  const pts=recState.chartPoints||[],tip=document.getElementById('recChartTip'),isWater=recState.metric==='water',tgt=getRecTargets();
  const kA=isWater?'ph':'t',kB=isWater?'ec':'h',colA=isWater?'#38bdf8':'#f59e0b',colB=isWater?'#4ade80':'#a855f7';
  const valsA=pts.map(p=>p[kA]).filter(v=>v!==null&&v!==undefined&&isFinite(v));
  const valsB=pts.map(p=>p[kB]).filter(v=>v!==null&&v!==undefined&&isFinite(v));
  if(!pts.length||(!valsA.length&&!valsB.length)){
    ctx.fillStyle='#64748b';ctx.font='700 12px sans-serif';ctx.textAlign='center';
    ctx.fillText(recState.lastSource==='offline'?'Graph requires WiFi / Cloud sync':'Walang graph data para sa napiling period',W/2,H/2);
    if(tip)tip.innerText=recState.lastSource==='offline'?'Today average & recent events ay makikita sa taas/ibaba kahit offline.':'Pumili ng ibang petsa/buwan o i-tap ang 🔄 Sync.';
    return;
  }
  const padL=34,padR=34,padT=16,padB=26,pW=W-padL-padR,pH=H-padT-padB;
  const minA=isWater?Math.min(4.8,tgt.phMin-0.5,...(valsA.length?valsA:[5.5])):Math.min(18,...(valsA.length?valsA:[22]))-1;
  const maxA=isWater?Math.max(7.2,tgt.phMax+0.5,...(valsA.length?valsA:[6.5])):Math.max(34,...(valsA.length?valsA:[30]))+1;
  const minB=isWater?Math.max(0,Math.min(0.4,tgt.ecMin-0.4,...(valsB.length?valsB:[1.0]))):20;
  const maxB=isWater?Math.max(2.2,tgt.ecMax+0.4,...(valsB.length?valsB:[1.6])):100;
  const xOf=i=>padL+(pts.length===1?pW/2:(i/(pts.length-1))*pW);
  const yOfA=v=>padT+pH-((v-minA)/Math.max(0.01,maxA-minA))*pH;
  const yOfB=v=>padT+pH-((v-minB)/Math.max(0.01,maxB-minB))*pH;

  const by1=Math.max(padT,yOfA(isWater?tgt.phMax:26)),by2=Math.min(padT+pH,yOfA(isWater?tgt.phMin:18));
  if(by2>by1){
    ctx.fillStyle=isWater?'rgba(56,189,248,0.10)':'rgba(74,222,128,0.09)';ctx.fillRect(padL,by1,pW,by2-by1);
    ctx.strokeStyle=isWater?'rgba(56,189,248,0.28)':'rgba(74,222,128,0.28)';ctx.setLineDash([4,3]);ctx.lineWidth=1;
    ctx.beginPath();ctx.moveTo(padL,by1);ctx.lineTo(padL+pW,by1);ctx.moveTo(padL,by2);ctx.lineTo(padL+pW,by2);ctx.stroke();ctx.setLineDash([]);
  }
  ctx.font='700 9px sans-serif';
  for(let s=0;s<=4;s++){
    const f=s/4,y=padT+f*pH;
    ctx.strokeStyle='rgba(148,163,184,0.12)';ctx.lineWidth=1;ctx.beginPath();ctx.moveTo(padL,y);ctx.lineTo(padL+pW,y);ctx.stroke();
    ctx.fillStyle=colA;ctx.textAlign='right';ctx.fillText(isWater?(maxA-f*(maxA-minA)).toFixed(1):Math.round(maxA-f*(maxA-minA))+'°',padL-4,y+3);
    ctx.fillStyle=colB;ctx.textAlign='left';ctx.fillText(isWater?(maxB-f*(maxB-minB)).toFixed(1):Math.round(maxB-f*(maxB-minB))+'%',padL+pW+4,y+3);
  }
  const drawSeries=(key,yFn,color)=>{
    ctx.strokeStyle=color;ctx.lineWidth=2.2;ctx.lineJoin='round';ctx.lineCap='round';ctx.beginPath();let pen=false;
    pts.forEach((p,i)=>{const v=p[key];if(v===null||v===undefined||!isFinite(v)){pen=false;return;}const x=xOf(i),y=yFn(v);if(!pen){ctx.moveTo(x,y);pen=true;}else ctx.lineTo(x,y);});
    ctx.stroke();
    if(pts.length<=35){ctx.fillStyle=color;pts.forEach((p,i)=>{const v=p[key];if(v===null||v===undefined||!isFinite(v))return;ctx.beginPath();ctx.arc(xOf(i),yFn(v),2.5,0,Math.PI*2);ctx.fill();});}
  };
  drawSeries(kA,yOfA,colA);drawSeries(kB,yOfB,colB);

  ctx.fillStyle='#94a3b8';ctx.font='700 9px sans-serif';ctx.textAlign='center';
  const step=Math.max(1,Math.ceil((pts.length-1)/5));let lastLblX=-999;
  for(let i=0;i<pts.length;i+=step){const lx=xOf(i);if(lx-lastLblX>=48){ctx.fillText(pts[i].xLbl,lx,H-8);lastLblX=lx;}}
  if(pts.length>1){const endX=xOf(pts.length-1);if(endX-lastLblX>=52)ctx.fillText(pts[pts.length-1].xLbl,endX,H-8);}

  let defHi=pts.length-1;for(let i=pts.length-1;i>=0;i--){if(pts[i].ph!==null||pts[i].ec!==null||pts[i].t!==null||pts[i].h!==null){defHi=i;break;}}
  const hi=(recState.hoverIdx>=0&&recState.hoverIdx<pts.length)?recState.hoverIdx:defHi,hp=pts[hi];
  if(hp){
    if(recState.hoverIdx>=0){
      const hx=xOf(hi);ctx.strokeStyle='rgba(226,232,240,0.45)';ctx.lineWidth=1;ctx.beginPath();ctx.moveTo(hx,padT);ctx.lineTo(hx,padT+pH);ctx.stroke();
      if(hp[kA]!==null){ctx.fillStyle=colA;ctx.beginPath();ctx.arc(hx,yOfA(hp[kA]),4.5,0,Math.PI*2);ctx.fill();ctx.strokeStyle='#fff';ctx.lineWidth=1.5;ctx.stroke();}
      if(hp[kB]!==null){ctx.fillStyle=colB;ctx.beginPath();ctx.arc(hx,yOfB(hp[kB]),4.5,0,Math.PI*2);ctx.fill();ctx.strokeStyle='#fff';ctx.lineWidth=1.5;ctx.stroke();}
    }
    if(tip){
      const phS=hp.ph!==null?`pH ${hp.ph.toFixed(2)}`:'pH --',ecS=hp.ec!==null?`EC ${hp.ec.toFixed(2)} (${Math.round(hp.ec*PPM_MULT)})`:'EC --';
      const tS=hp.t!==null?`${hp.t.toFixed(1)}°C`:'--°C',hS=hp.h!==null?`${hp.h.toFixed(0)}%`:'--%';
      tip.innerText=`${recState.hoverIdx>=0?'📍 ':'Latest: '}${hp.tipTitle} — ${isWater?(phS+' • '+ecS):(tS+' • '+hS)} • ${hp.extra}`;
    }
  }
}

function buildRecCsvText(){
  const esc=v=>{const s=String(v??'');return /[",\n\r]/.test(s)?('"'+s.replace(/"/g,'""')+'"'):s;};
  const lines=[recState.lastExportHeaders.map(esc).join(',')];
  recState.lastExportRows.forEach(r=>lines.push(r.map(esc).join(',')));
  return lines.join('\r\n');
}
function copyRecCsvFallback(){
  const ta=document.getElementById('recCsvText');if(!ta||!ta.value)return;
  if(navigator.clipboard&&window.isSecureContext){navigator.clipboard.writeText(ta.value).then(()=>showToast('📋 CSV copied to clipboard!')).catch(()=>{ta.select();document.execCommand('copy');showToast('📋 CSV copied!');});}
  else{ta.select();try{document.execCommand('copy');showToast('📋 CSV copied!');}catch(_){showToast('⚠️ Select all text above & copy','warn');}}
}
function exportRecordsCsv(){
  if(!recState.lastExportRows||!recState.lastExportRows.length){showToast('⚠️ Walang records na mae-export.','warn');return;}
  const csv=buildRecCsvText();
  try{
    const blob=new Blob(['\uFEFF'+csv],{type:'text/csv;charset=utf-8;'}),url=URL.createObjectURL(blob),a=document.createElement('a');
    a.href=url;a.download=recState.lastExportName||'SmartHydro_Records.csv';
    document.body.appendChild(a);a.click();setTimeout(()=>{a.remove();URL.revokeObjectURL(url);},1000);
  }catch(_){}
  const isWv=/\bwv\b|CaptivePortal/i.test(navigator.userAgent||'');
  if(isWv){
    const box=document.getElementById('recCsvBox'),ta=document.getElementById('recCsvText'),hint=document.getElementById('recCsvHint');
    const tgt=getRecTargets(),lanNote=tgt.staIP?` o buksan ang http://${tgt.staIP}/ sa Chrome`:' o buksan sa Chrome';
    if(ta)ta.value=csv;if(hint)hint.innerText=`📋 Captive Portal? I-copy below${lanNote}`;if(box)box.style.display='block';
    showToast('📋 CSV ready — copy below kung hindi nag-download','warn');
  }else{
    showToast(`📥 Exported ${recState.lastExportName} (${recState.lastExportRows.length} rows)`);
  }
}

fetchStatus();
)rawliteral";
// ===================== END OF PART 6 OF 7 =====================
    // ===================== START OF PART 7 OF 7 =====================
// ===================== 9. UNIVERSAL 2.4GHz ALL-AUTH DUAL AP+STA MANAGER ====================
volatile int staLastReason = 0;
volatile bool ignoreNextDisc = false;
volatile bool staEventGotIp = false;
volatile bool reconnectWifiFlag = false;
int activeApChannel = 1;
String staStatusText = "Not Connected";
String staDiagInfo = "";

String normalizeSsidForMatch(String s) {
  String out = "";
  bool lastSpace = true;
  for (unsigned int i = 0; i < s.length(); i++) {
    unsigned char c = (unsigned char)s[i];
    if (c <= 0x20 || c == 0xA0) {
      if (!lastSpace) { out += ' '; lastSpace = true; }
    } else {
      out += (char)tolower(c);
      lastSpace = false;
    }
  }
  out.trim();
  return out;
}

String getSafeHostname() {
  String devCopy = getDeviceIdSafe();
  String h = "";
  for (unsigned int i = 0; i < devCopy.length(); i++) {
    char c = devCopy[i];
    if (isalnum((unsigned char)c) || c == '-') h += c;
    else if (c == '_' || c == ' ') h += '-';
  }
  if (h.length() < 3) h = "SmartHydro-S3";
  return h;
}

String authModeName(wifi_auth_mode_t m) {
  switch (m) {
    case WIFI_AUTH_OPEN:            return "OPEN";
    case WIFI_AUTH_WEP:             return "WEP";
    case WIFI_AUTH_WPA_PSK:         return "WPA";
    case WIFI_AUTH_WPA2_PSK:        return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK:    return "WPA/WPA2";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "802.1X-ENT";
    case WIFI_AUTH_WPA3_PSK:        return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK:   return "WPA2/WPA3";
    default:                        return "SEC-" + String((int)m);
  }
}

String wifiReasonText(int r) {
  switch (r) {
    case 0:   return "No Reply / DHCP Timeout (Code 0)";
    case 2:   return "Auth Expired / Router Busy (Code 2)";
    case 15:  return "4-Way Handshake Timeout - Check Password (Code 15)";
    case 200: return "Beacon Timeout - Signal Lost (Code 200)";
    case 201: return "2.4GHz WiFi Not Found (Code 201)";
    case 202:
    case 204: return "Wrong Password / Auth Fail (Code " + String(r) + ")";
    case 203:
    case 205: return "Router Rejected Association (Code " + String(r) + ")";
    case 210:
    case 211: return "Unsupported Enterprise/Security Mode (Code " + String(r) + ")";
    default:  return "Router Disconnected (Code " + String(r) + ")";
  }
}

void applyUniversalS3WiFiRadio() {
  // Enable all 2.4GHz Channels 1-13 + legacy/modern 802.11 b/g/n compatibility
  wifi_country_t countryCfg = {};
  countryCfg.cc[0] = 'P';
  countryCfg.cc[1] = 'H';
  countryCfg.cc[2] = '\0';
  countryCfg.schan = 1;
  countryCfg.nchan = 13;
  countryCfg.max_tx_power = 20;
  countryCfg.policy = WIFI_COUNTRY_POLICY_MANUAL;
  esp_wifi_set_country(&countryCfg);

  esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N);
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);
  WiFi.setTxPower(WIFI_POWER_11dBm);
}

void onWiFiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
    staLastReason = 0;
    staConnecting = false;
    staEventGotIp = true;
  } else if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    int r = info.wifi_sta_disconnected.reason;
    if (ignoreNextDisc || r == 8 || r == 36) {
      ignoreNextDisc = false;
      return;
    }
    staLastReason = r;
  }
}

void startSoftAPSafe() {
  String ssidCopy = apSSID, passCopy = apPASS;
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
    ssidCopy = apSSID;
    passCopy = apPASS;
    xSemaphoreGive(stateMutex);
  }
  if (ssidCopy.length() < 1) ssidCopy = "SmartHydro_Pro";
  if (passCopy.length() < 8) passCopy = "Farm12345";

  if (hasValidWifiSta()) {
    int ch = WiFi.channel();
    if (ch >= 1 && ch <= 13) activeApChannel = ch;
  }
  if (activeApChannel < 1 || activeApChannel > 13) activeApChannel = 1;

  bool apOk = WiFi.softAP(ssidCopy.c_str(), passCopy.c_str(), activeApChannel, 0, 4);
  applyUniversalS3WiFiRadio();

  dnsServer.stop();
  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  dnsServer.start(53, "*", WiFi.softAPIP());
  Serial.printf("[WIFI AP] SSID:%s | Ch:%d | IP:%s | OK:%d\n",
                ssidCopy.c_str(), activeApChannel, WiFi.softAPIP().toString().c_str(), apOk ? 1 : 0);
}

void beginStaConnectNonBlocking(const String &ssid, const String &pass) {
  if (ssid.length() == 0) {
    ignoreNextDisc = true;
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false, false);
    staConnecting = false;
    prevStaConnected = false;
    staStatusText = "No Router Configured";
    return;
  }

  // Safety guard: halt active chemical dosing bursts before blocking WiFi.scanNetworks()
  if (stateNutA || stateNutB || statePhUp || statePhDown) {
    stopDosingAndValve();
  }

  staLastReason = 0;
  staDiagInfo = "";
  staStatusText = "Connecting...";
  staConnecting = true;
  staConnectStartMs = millis();
  lastStaRetryMs = staConnectStartMs;

  if ((WiFi.getMode() & WIFI_STA) == 0) {
    WiFi.mode(WIFI_AP_STA);
    delay(120);
  }

  ignoreNextDisc = true;
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);
  delay(200);
  applyUniversalS3WiFiRadio();
  WiFi.setHostname(getSafeHostname().c_str());

  String exactSsid = ssid;
  String normTarget = normalizeSsidForMatch(ssid);
  int targetChan = 0;
  int bestRssi = -999;
  bool exactFound = false;
  bool foundInScan = false;
  wifi_auth_mode_t detectedAuth = WIFI_AUTH_OPEN;

  safeWdtReset();
  int n = WiFi.scanNetworks(false, true);
  safeWdtReset();

  for (int i = 0; i < n; i++) {
    String cand = WiFi.SSID(i);
    int rssi = WiFi.RSSI(i);
    if (cand == ssid) {
      if (!exactFound || rssi > bestRssi) {
        exactFound = true;
        foundInScan = true;
        bestRssi = rssi;
        exactSsid = cand;
        targetChan = WiFi.channel(i);
        detectedAuth = WiFi.encryptionType(i);
      }
    } else if (!exactFound && normTarget.length() > 0 && normalizeSsidForMatch(cand) == normTarget) {
      if (rssi > bestRssi) {
        foundInScan = true;
        bestRssi = rssi;
        exactSsid = cand;
        targetChan = WiFi.channel(i);
        detectedAuth = WiFi.encryptionType(i);
      }
    }
  }
  WiFi.scanDelete();

  if (foundInScan && exactSsid != ssid) {
    if (xSemaphoreTake(nvsMutex, pdMS_TO_TICKS(150)) == pdTRUE) {
      if (prefs.begin("hydro", false)) {
        prefs.putString("wifiSSID", exactSsid);
        prefs.end();
      }
      xSemaphoreGive(nvsMutex);
    }
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      savedSSID = exactSsid;
      xSemaphoreGive(stateMutex);
    }
  }

  staDiagInfo = foundInScan
    ? (" [Ch" + String(targetChan) + " " + authModeName(detectedAuth) + " " + String(bestRssi) + "dBm, Pw:" + String(pass.length()) + "]")
    : (" [Hidden/NotInScan N:" + String(n) + ", Pw:" + String(pass.length()) + "]");

  applyUniversalS3WiFiRadio();
  WiFi.setMinSecurity(WIFI_AUTH_OPEN);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  WiFi.setAutoReconnect(true);
  ignoreNextDisc = false;

  bool isOpenNetwork = (pass.length() == 0) || (foundInScan && detectedAuth == WIFI_AUTH_OPEN);
  if (isOpenNetwork) {
    WiFi.begin(exactSsid.c_str());
  } else {
    WiFi.begin(exactSsid.c_str(), pass.c_str());
  }
  applyUniversalS3WiFiRadio();
  Serial.printf("[WIFI STA] Connecting to '%s'%s\n", exactSsid.c_str(), staDiagInfo.c_str());
}

void maintainWiFiAndAP() {
  unsigned long now = millis();

  // Rollover-safe web client idle latch (immune to 24.85d signed and 49.7d unsigned wrap)
  if (!webClientIdle && (now - lastWebClientMs >= 25000UL)) {
    webClientIdle = true;
  }

  if (reconnectWifiFlag) {
    reconnectWifiFlag = false;
    String sCopy = "", pCopy = "";
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      sCopy = savedSSID;
      pCopy = savedPASS;
      xSemaphoreGive(stateMutex);
    }
    beginStaConnectNonBlocking(sCopy, pCopy);
    return;
  }

  bool curStaConnected = hasValidWifiSta();
  if (curStaConnected) {
    prevStaConnected = true;
    lastStaRetryMs = now;
  } else if (prevStaConnected && !staConnecting) {
    // Router just dropped while previously connected: refresh status & schedule retry in 30s
    prevStaConnected = false;
    staStatusText = wifiReasonText(staLastReason);
    lastStaRetryMs = now - 150000UL;
  }

  if (staEventGotIp) {
    staEventGotIp = false;
    staConnecting = false;
    prevStaConnected = true;
    lastStaRetryMs = now;
    int ch = WiFi.channel();
    if (ch >= 1 && ch <= 13) activeApChannel = ch;
    staStatusText = "Connected (Ch " + String(activeApChannel) + ")";
    applyUniversalS3WiFiRadio();
    if (!ntpSyncedThisBoot || (now - lastNtpSyncMs >= 300000UL)) {
      configTime(8 * 3600, 0, "pool.ntp.org", "time.nist.gov", "time.google.com");
    }
    Serial.println("[WIFI STA] Connected to " + WiFi.SSID() + " | IP: " + WiFi.localIP().toString());
  }

  if (staConnecting) {
    if (curStaConnected) {
      staConnecting = false;
      staLastReason = 0;
      prevStaConnected = true;
      lastStaRetryMs = now;
      int ch = WiFi.channel();
      if (ch >= 1 && ch <= 13) activeApChannel = ch;
      staStatusText = "Connected (Ch " + String(activeApChannel) + ")";
      applyUniversalS3WiFiRadio();
    } else if (now - staConnectStartMs >= 25000UL) {
      int realReason = staLastReason;
      int wlStat = (int)WiFi.status();
      ignoreNextDisc = true;
      WiFi.setAutoReconnect(false);
      WiFi.disconnect(false, false);
      staConnecting = false;
      lastStaRetryMs = now;
      staStatusText = wifiReasonText(realReason) + " (WL:" + String(wlStat) + ")" + staDiagInfo;
      Serial.println("[WIFI STA] Timeout -> " + staStatusText);
    }
  }

  String staCopy = "", passCopy = "";
  if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(30)) == pdTRUE) {
    staCopy = savedSSID;
    passCopy = savedPASS;
    xSemaphoreGive(stateMutex);
  }
  if (staCopy.length() > 0 && !staConnecting && !curStaConnected) {
    if ((now - lastStaRetryMs >= 180000UL) && webClientIdle && !isDoserLocked()) {
      beginStaConnectNonBlocking(staCopy, passCopy);
      return;
    }
  }

  if (now - lastApHealthMs >= 15000UL) {
    lastApHealthMs = now;
    WiFi.setSleep(false);
    esp_wifi_set_ps(WIFI_PS_NONE);

    wifi_mode_t mode;
    esp_wifi_get_mode(&mode);
    bool apAlive = (mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA) &&
                   (WiFi.softAPIP() != IPAddress(0, 0, 0, 0));
    if (!apAlive) {
      Serial.println("[WIFI AP] Watchdog detected AP drop -> restoring SoftAP!");
      WiFi.mode(WIFI_AP_STA);
      delay(100);
      startSoftAPSafe();
    }
  }
}

// ===================== 10. CAPTIVE PORTAL & PROTECTED API ENDPOINTS ====================
void redirectCaptive() {
  markWebClientActive();
  String targetIp = server.client().localIP().toString();
  if (targetIp == "0.0.0.0" || targetIp.length() == 0) targetIp = "192.168.4.1";
  server.sendHeader("Location", String("http://") + targetIp + "/", true);
  server.send(302, "text/plain", "");
}

bool requireAuth() {
  markWebClientActive();
  if (authToken.length() > 0 && server.arg("tok") == authToken) return true;
  server.send(401, "text/plain", "UNAUTHORIZED");
  return false;
}

void setupRoutes() {
  server.on("/favicon.ico", HTTP_GET, []() { server.send(204, "text/plain", ""); });
  server.on("/generate_204", HTTP_GET, redirectCaptive);
  server.on("/gen_204", HTTP_GET, redirectCaptive);
  server.on("/hotspot-detect.html", HTTP_GET, redirectCaptive);
  server.on("/library/test/success.html", HTTP_GET, redirectCaptive);
  server.on("/ncsi.txt", HTTP_GET, redirectCaptive);
  server.on("/connecttest.txt", HTTP_GET, redirectCaptive);
  server.on("/redirect", HTTP_GET, redirectCaptive);
  server.onNotFound(redirectCaptive);

  server.on("/", HTTP_GET, []() {
    markWebClientActive();
    server.sendHeader("Cache-Control", "no-cache");
    server.send_P(200, "text/html", INDEX_HTML);
  });

  server.on("/app.js", HTTP_GET, []() {
    markWebClientActive();
    server.sendHeader("Cache-Control", "no-cache");
    server.send_P(200, "application/javascript", APP_JS);
  });

  auto handleLogin = []() {
    markWebClientActive();
    String uCopy, pCopy;
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(200)) != pdTRUE) {
      server.send(503, "text/plain", "BUSY");
      return;
    }
    uCopy = webUser; pCopy = webPass;
    xSemaphoreGive(stateMutex);

    if (uCopy.length() > 0 && pCopy.length() > 0 && server.arg("u") == uCopy && server.arg("p") == pCopy) {
      server.send(200, "text/plain", "OK:" + authToken);
    } else {
      server.send(401, "text/plain", "FAIL");
    }
  };
  server.on("/api/login", HTTP_POST, handleLogin);
  server.on("/api/login", HTTP_GET, handleLogin);

  server.on("/api/activate", HTTP_GET, []() {
    if (!requireAuth()) return;
    String k = server.arg("key");
    if (verifyLicenseKey(k)) {
      saveLicenseKey(k);
      setAlertTextSafe("License Activated! System Ready.");
      queueVoiceAlert("/voice/boot.mp3", "SmartHydro Pro license activated.");
      server.send(200, "text/plain", "OK");
    } else {
      server.send(200, "text/plain", "INVALID");
    }
  });

  server.on("/api/sim", HTTP_GET, []() {
    if (!requireAuth()) return;
    if (!isLicensed) { server.send(403, "text/plain", "LICENSE_REQUIRED"); return; }
    bool newSim = (server.arg("en") == "1");
    if (newSim != SIMULATE_SENSORS) {
      SIMULATE_SENSORS = newSim;
      clearSimSensorState();
    } else {
      pendingCloudTestLog = false;
    }
    saveSettings();
    readAllSensors(true);
    setAlertTextSafe(SIMULATE_SENSORS ? "Test Simulation Mode ENABLED." : "Real Hardware Sensor Mode ENABLED.");
    server.send(200, "text/plain", "OK");
  });

  server.on("/api/savecal", HTTP_GET, []() {
    if (!requireAuth()) return;
    if (!isLicensed) { server.send(403, "text/plain", "LICENSE_REQUIRED"); return; }
    if (server.hasArg("phRef1") && server.arg("phRef1").length() > 0) calPhRef1 = safeFloat(server.arg("phRef1").toFloat(), calPhRef1, 1.0f, 13.0f);
    if (server.hasArg("phRef2") && server.arg("phRef2").length() > 0) calPhRef2 = safeFloat(server.arg("phRef2").toFloat(), calPhRef2, 1.0f, 13.0f);
    if (server.hasArg("phRef3") && server.arg("phRef3").length() > 0) calPhRef3 = safeFloat(server.arg("phRef3").toFloat(), calPhRef3, 1.0f, 13.0f);
    if (server.hasArg("ecRef") && server.arg("ecRef").length() > 0) calEcRef = safeFloat(server.arg("ecRef").toFloat(), calEcRef, 0.1f, 20.0f);
    if (server.hasArg("ecK") && server.arg("ecK").length() > 0) calEcKValue = safeFloat(server.arg("ecK").toFloat(), calEcKValue, 0.05f, 20.0f);
    if (server.hasArg("waterTemp") && server.arg("waterTemp").length() > 0) calWaterTemp = safeFloat(server.arg("waterTemp").toFloat(), calWaterTemp, 5.0f, 45.0f);
    if (server.hasArg("sensMaxV") && server.arg("sensMaxV").length() > 0) calSensMaxV = safeFloat(server.arg("sensMaxV").toFloat(), calSensMaxV, 1.0f, 5.5f);
    if (server.hasArg("tMin0V") && server.arg("tMin0V").length() > 0) calTempMin = safeFloat(server.arg("tMin0V").toFloat(), calTempMin, -60.0f, 50.0f);
    if (server.hasArg("tMax5V") && server.arg("tMax5V").length() > 0) calTempMax = safeFloat(server.arg("tMax5V").toFloat(), calTempMax, calTempMin + 1.0f, 150.0f);
    if (calTempMax <= calTempMin + 1.0f) calTempMax = calTempMin + 1.0f;
    saveCalibration();
    recalculateFromCurrentVolts(true);
    setAlertTextSafe("Calibration Factors & Analog Scale Saved!");
    server.send(200, "text/plain", "Calibration Factors & Analog Scale Saved!");
  });

  server.on("/api/saveadmin", HTTP_GET, []() {
    if (!requireAuth()) return;
    String apArg = server.arg("ap");
    if (apArg.length() > 0 && apArg.length() < 8) {
      server.send(200, "text/plain", "Error: AP Password must be at least 8 characters!");
      return;
    }
    bool apChanged = false;
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(150)) == pdTRUE) {
      if (server.arg("devId").length() >= 3) { String _sd = sanitizeDeviceId(server.arg("devId")); if (_sd != deviceId) { deviceId = _sd; invalidateHistProxyCacheLocked(); } }
      if (server.arg("u").length() > 0) webUser = server.arg("u");
      if (server.arg("p").length() > 0) webPass = server.arg("p");
      if (server.arg("as").length() > 0 && server.arg("as") != apSSID) { apSSID = server.arg("as"); apChanged = true; }
      if (apArg.length() >= 8 && apArg != apPASS) { apPASS = apArg; apChanged = true; }
      xSemaphoreGive(stateMutex);
    }
    saveSettings();
    server.send(200, "text/plain", "Device ID, Admin & AP Hotspot Updated!");
    if (apChanged) {
      delay(200);
      startSoftAPSafe();
    }
  });

  server.on("/api/aireport", HTTP_GET, []() {
    if (!requireAuth()) return;
    if (!isLicensed) { server.send(403, "text/plain", "LICENSE_REQUIRED"); return; }
    pendingTgReport = true;
    server.send(200, "text/plain", "QUEUED");
  });

  server.on("/api/scan", HTTP_GET, []() {
    if (!requireAuth()) return;
    if (stateNutA || stateNutB || statePhUp || statePhDown) {
      stopDosingAndValve();
    }
    if ((WiFi.getMode() & WIFI_STA) == 0) {
      WiFi.mode(WIFI_AP_STA);
      applyUniversalS3WiFiRadio();
    }
    if (staConnecting) {
      ignoreNextDisc = true;
      WiFi.setAutoReconnect(false);
      WiFi.disconnect(false, false);
      staConnecting = false;
      delay(120);
    }
    applyUniversalS3WiFiRadio();
    safeWdtReset();
    int n = WiFi.scanNetworks(false, true);
    safeWdtReset();
    String json = "[";
    bool first = true;
    for (int i = 0; i < n; ++i) {
      String s = WiFi.SSID(i);
      if (s.length() == 0) continue;
      if (!first) json += ",";
      json += "{\"s\":\"" + escapeJson(s) + "\",\"r\":" + String(WiFi.RSSI(i)) + "}";
      first = false;
    }
    json += "]";
    WiFi.scanDelete();
    applyUniversalS3WiFiRadio();
    server.send(200, "application/json", json);
  });

  server.on("/api/savewifi", HTTP_GET, []() {
    if (!requireAuth()) return;
    String newSSID = server.arg("ssid");
    String newPASS = server.arg("pass");
    if (xSemaphoreTake(nvsMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
      if (prefs.begin("hydro", false)) {
        prefs.putString("wifiSSID", newSSID);
        prefs.putString("wifiPASS", newPASS);
        prefs.end();
      }
      xSemaphoreGive(nvsMutex);
    }
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      savedSSID = newSSID; savedPASS = newPASS;
      xSemaphoreGive(stateMutex);
    }
    staLastReason = 0;
    staConnecting = (newSSID.length() > 0);
    staConnectStartMs = millis();
    staStatusText = (newSSID.length() > 0) ? "Connecting..." : "No Router Configured";
    reconnectWifiFlag = true;
    server.send(200, "text/plain", "OK");
  });

  server.on("/api/batches", HTTP_GET, []() {
    if (!requireAuth()) return;
    String json; json.reserve(768); json = "[";
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(80)) == pdTRUE) {
      bool first = true;
      for (int i = 0; i < MAX_BATCHES; i++) {
        if (batches[i].active) {
          if (!first) json += ",";
          json += "{\"id\":" + String(i) + ",\"code\":\"" + escapeJson(String(batches[i].code)) + "\",\"crop\":\"" + escapeJson(String(batches[i].crop)) + "\",\"qty\":" + String(batches[i].qty) + ",\"sown\":" + String(batches[i].sownTime) + "}";
          first = false;
        }
      }
      xSemaphoreGive(stateMutex);
    }
    json += "]";
    server.send(200, "application/json", json);
  });

  server.on("/api/addbatch", HTTP_GET, []() {
    if (!requireAuth()) return;
    if (!isLicensed) { server.send(403, "text/plain", "LICENSE_REQUIRED"); return; }
    unsigned long sownTs = strtoul(server.arg("time").c_str(), nullptr, 10);
    String c = server.arg("code"), cr = server.arg("crop");
    c.trim(); cr.trim();
    if (c.length() == 0 || cr.length() == 0 || sownTs < 1600000000UL) {
      server.send(200, "text/plain", "INVALID");
      return;
    }
    bool ok = addCropBatchRecord(c, cr, server.arg("qty").toInt(), sownTs);
    server.send(200, "text/plain", ok ? "OK" : "FULL");
  });

  server.on("/api/delbatch", HTTP_GET, []() {
    if (!requireAuth()) return;
    if (!isLicensed) { server.send(403, "text/plain", "LICENSE_REQUIRED"); return; }
    if (!server.hasArg("id") || server.arg("id").length() == 0) {
      server.send(400, "text/plain", "BAD_ID");
      return;
    }
    int id = server.arg("id").toInt();
    if (id >= 0 && id < MAX_BATCHES) {
      if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(80)) == pdTRUE) {
        batches[id].active = false;
        xSemaphoreGive(stateMutex);
      }
      saveBatches();
    }
    server.send(200, "text/plain", "OK");
  });

  server.on("/api/settime", HTTP_GET, []() {
    if (!requireAuth()) return;
    unsigned long targetUnix = 0;
    const char* srcTag = "MANUAL";
    if (server.hasArg("ts") && server.arg("ts").length() >= 10) {
      targetUnix = strtoul(server.arg("ts").c_str(), nullptr, 10);
      srcTag = "PHONE";
    } else if (server.hasArg("date") && server.hasArg("time")) {
      int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0;
      String dStr = server.arg("date");
      String tStr = server.arg("time");
      if (sscanf(dStr.c_str(), "%d-%d-%d", &yr, &mo, &dy) == 3 &&
          sscanf(tStr.c_str(), "%d:%d:%d", &hr, &mn, &sc) >= 2) {
        if (yr >= 2024 && yr <= 2099 && mo >= 1 && mo <= 12 && hr >= 0 && hr <= 23 && mn >= 0 && mn <= 59 && sc >= 0 && sc <= 59) {
          static const int dim[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
          bool isLeap = ((yr % 4 == 0 && yr % 100 != 0) || (yr % 400 == 0));
          int maxDay = (mo == 2 && isLeap) ? 29 : dim[mo - 1];
          if (dy >= 1 && dy <= maxDay) {
            int64_t manilaAsUtc = utcYmdHmsToUnix(yr, mo, dy, hr, mn, sc);
            int64_t utcEpoch = manilaAsUtc - PH_TZ_OFFSET_SEC;
            if (utcEpoch >= 1700000000LL && utcEpoch <= 4102444799LL) {
              targetUnix = (unsigned long)utcEpoch;
            }
          }
        }
      }
    }

    if (targetUnix < 1700000000UL || targetUnix > 4102444799UL) {
      server.send(400, "text/plain", "ERR:Invalid Manila date or time");
      return;
    }

    setSystemAndRtcTime(targetUnix, srcTag, true);
    setAlertTextSafe("Clock synced (Manila): " + getManilaTimeStr(false) + (rtcConnected ? " [DS3231 Saved]" : " [Soft Clock]"));
    server.send(200, "text/plain", "OK:" + getManilaTimeStr(true) + "|" + getClockSourceSafe());
  });

  server.on("/api/status", HTTP_GET, []() {
    if (!requireAuth()) return;
    if (server.hasArg("ts") && server.arg("ts").length() > 0) {
      syncClockIfValid(strtoul(server.arg("ts").c_str(), nullptr, 10));
    }
    if (server.arg("live") == "1" && !valveSessionActive && (millis() - lastSensorRead >= 750UL)) {
      lastSensorRead = millis();
      readAllSensors(true);
    }

    String devCopy = "", stCopy = "AUTO AI READY", alCopy = "Optimal conditions for healthy growth.";
    String tgChatCopy = "", tgTokenCopy = "", fbUrlCopy = "", fbKeyCopy = "", fbMailCopy = "";
    String wuCopy = "", apCopy = "", ssCopy = "", rsCopy = "", clkSrcCopy = "UNSYNCED";
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      devCopy = deviceId;
      stCopy = systemStateText;
      alCopy = latestAlertMsg;
      tgChatCopy = TELEGRAM_CHAT_ID;
      tgTokenCopy = TELEGRAM_BOT_TOKEN;
      fbUrlCopy = FIREBASE_URL;
      fbKeyCopy = FB_API_KEY;
      fbMailCopy = FB_EMAIL;
      wuCopy = webUser;
      apCopy = apSSID;
      ssCopy = savedSSID;
      rsCopy = resPumpStatusText;
      clkSrcCopy = clockSourceText;
      xSemaphoreGive(stateMutex);
    }

    bool wifiConnected = hasValidWifiSta();
    String staIpStr = wifiConnected ? WiFi.localIP().toString() : "";
    String activeStaSsid = wifiConnected ? WiFi.SSID() : ssCopy;
    int staRssiVal = wifiConnected ? WiFi.RSSI() : 0;
    int activeCycleDisp = (currentTestPhase == PHASE_EC) ? ecDoseCycleCount : phDoseCycleCount;
    time_t nowSec = 0;
    time(&nowSec);
    bool clockOk = (nowSec >= 1700000000);
    String phTimeStr = getManilaTimeStr(true);

    String json; json.reserve(3800);
    json = "{\"deviceId\":\"" + escapeJson(devCopy) + "\",";
    json += "\"licensed\":" + String(isLicensed ? "true" : "false") + ",\"hwId\":\"" + getHardwareUid() + "\",";
    json += "\"ph\":" + fmtJsonFloat(currentPH, 2) + ",\"ec\":" + fmtJsonFloat(currentEC, 2) + ",\"temp\":" + fmtJsonFloat(currentTemp, 1) + ",\"hum\":" + fmtJsonFloat(currentHum, 1) + ",\"aqi\":" + String(currentAQI) + ",";
    json += "\"simMode\":" + String(SIMULATE_SENSORS ? "true" : "false") + ",\"adsOk\":" + String(ads1Connected ? "true" : "false") + ",\"ads2Ok\":" + String(ads2Connected ? "true" : "false") + ",\"lcdOk\":" + String(lcdConnected ? "true" : "false") + ",\"dhtOk\":" + String(climateConnected ? "true" : "false") + ",";
    json += "\"rtcOk\":" + String(rtcConnected ? "true" : "false") + ",\"rtcBatLow\":" + String(rtcBatteryLost ? "true" : "false") + ",\"clockOk\":" + String(clockOk ? "true" : "false") + ",\"unixTime\":" + String(clockOk ? (unsigned long)nowSec : 0UL) + ",\"phTime\":\"" + escapeJson(phTimeStr) + "\",\"clockSrc\":\"" + escapeJson(clkSrcCopy) + "\",";
    json += "\"wifiOk\":" + String(wifiConnected ? "true" : "false") + ",\"staIP\":\"" + staIpStr + "\",";
    json += "\"staSsid\":\"" + escapeJson(activeStaSsid) + "\",\"staRssi\":" + String(staRssiVal) + ",";
    json += "\"staTrying\":" + String(staConnecting ? "true" : "false") + ",\"staStatus\":\"" + escapeJson(staStatusText) + "\",";
    json += "\"calPhRef1\":" + fmtJsonFloat(calPhRef1, 2, 6.86f) + ",\"calPhRef2\":" + fmtJsonFloat(calPhRef2, 2, 4.01f) + ",\"calPhRef3\":" + fmtJsonFloat(calPhRef3, 2, 9.18f) + ",\"calPhOff\":" + fmtJsonFloat(calPhOffset, 2) + ",\"calEcRef\":" + fmtJsonFloat(calEcRef, 2, 1.41f) + ",\"calEcK\":" + fmtJsonFloat(calEcKValue, 3, 1.0f) + ",\"waterTemp\":" + fmtJsonFloat(calWaterTemp, 1, 25.0f) + ",\"sensMaxV\":" + fmtJsonFloat(calSensMaxV, 2, 2.5f) + ",";
    json += "\"calTempMin\":" + fmtJsonFloat(calTempMin, 1, -40.0f) + ",\"calTempMax\":" + fmtJsonFloat(calTempMax, 1, 80.0f) + ",";
    json += "\"resOnMin\":" + String(resOnMin) + ",\"resOffMin\":" + String(resOffMin) + ",\"resStart\":\"" + formatMinOfDay24(resContStartMin) + "\",\"resEnd\":\"" + formatMinOfDay24(resContEndMin) + "\",";
    json += "\"resForceOff\":" + String(resPumpForceOff ? "true" : "false") + ",\"resStatus\":\"" + escapeJson(rsCopy) + "\",";
    json += "\"valveIntMin\":" + String(valveIntervalMin) + ",\"valveDelSec\":" + String(valveDelaySec) + ",\"valveTstSec\":" + String(valveTestSec) + ",\"maxCycles\":" + String(maxDoseCycles) + ",\"valveMaxMin\":" + String(manualValveMaxMin) + ",\"valveRemSec\":" + String(manualValveRemSec) + ",\"nextTestMin\":" + String(nextTestRemMin) + ",\"valveCycle\":" + String(activeCycleDisp) + ",";
    json += "\"enAutoPH\":" + String(enableAutoPH ? "true" : "false") + ",\"enAutoEC\":" + String(enableAutoEC ? "true" : "false") + ",\"enVoice\":" + String(enableVoiceAlert ? "true" : "false") + ",\"enFloatSw\":" + String(enableFloatSwitch ? "true" : "false") + ",\"lowWater\":" + String(lowWaterFault ? "true" : "false") + ",\"floatRawLow\":" + String(floatPinLowRaw ? "true" : "false") + ",";
    json += "\"locked\":" + String(isDoserLocked() ? "true" : "false") + ",\"remSec\":" + String(doserRemSec) + ",";
    json += "\"stateText\":\"" + escapeJson(stCopy) + "\",\"alert\":\"" + escapeJson(alCopy) + "\",\"uptime\":" + String(millis() / 1000UL) + ",";
    json += "\"ecMin\":" + fmtJsonFloat(targetECMin, 2, 1.2f) + ",\"ecMax\":" + fmtJsonFloat(targetECMax, 2, 1.5f) + ",\"phMin\":" + fmtJsonFloat(targetPHMin, 2, 5.5f) + ",\"phMax\":" + fmtJsonFloat(targetPHMax, 2, 6.5f) + ",";
    json += "\"sensSec\":" + String(sensorReadSec) + ",\"dose\":" + String(doseBurstSec) + ",\"phUpDose\":" + String(phUpBurstSec) + ",\"phDnDose\":" + String(phDownBurstSec) + ",\"mix\":" + String(mixBurstSec) + ",\"wait\":" + String(testDelayMin) + ",";
    json += "\"mistSec\":" + String(mistBurstSec) + ",\"mistCool\":" + String(mistCooldownSec) + ",\"fanSec\":" + String(fanRunSec) + ",\"tgIntMin\":" + String(tgIntervalMin) + ",\"tMist\":" + fmtJsonFloat(tempFanOn, 1, 29.0f) + ",\"tFanOn\":" + fmtJsonFloat(tempFanOn, 1, 29.0f) + ",\"tFanOff\":" + fmtJsonFloat(tempFanOff, 1, 27.0f) + ",\"hMistOn\":" + fmtJsonFloat(humMistOn, 0, 35.0f) + ",\"hMistOff\":" + fmtJsonFloat(humMistOff, 0, 55.0f) + ",";
    json += "\"tgChat\":\"" + escapeJson(tgChatCopy) + "\",\"tgToken\":\"" + escapeJson(tgTokenCopy) + "\",\"fbUrl\":\"" + escapeJson(fbUrlCopy) + "\",\"fbApiKey\":\"" + escapeJson(fbKeyCopy) + "\",\"fbEmail\":\"" + escapeJson(fbMailCopy) + "\",";
    json += "\"webUser\":\"" + escapeJson(wuCopy) + "\",\"apSSID\":\"" + escapeJson(apCopy) + "\",\"savedSSID\":\"" + escapeJson(ssCopy) + "\",";
    json += buildTodayStatusFields();
    json += "\"pumps\":{\"mist\":" + String(stateMist ? "true" : "false") + ",\"mixer\":" + String(stateMixer ? "true" : "false") + ",";
    json += "\"nuta\":" + String(stateNutA ? "true" : "false") + ",\"nutb\":" + String(stateNutB ? "true" : "false") + ",";
    json += "\"phup\":" + String(statePhUp ? "true" : "false") + ",\"phdown\":" + String(statePhDown ? "true" : "false") + ",\"fan\":" + String(stateFan ? "true" : "false") + ",\"respump\":" + String(stateResPump ? "true" : "false") + ",\"valve\":" + String(stateValve ? "true" : "false") + "}}";
    server.send(200, "application/json", json);
  });

  server.on("/api/today", HTTP_GET, []() {
    if (!requireAuth()) return;
    DailyRollup snap;
    CloudEventItem evCopy[12];
    int evCnt = 0, evHead = 0;
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(80)) == pdTRUE) {
      snap = todayRollup;
      evCnt = recentEvtCount;
      evHead = recentEvtHead;
      for (int i = 0; i < 12; i++) evCopy[i] = recentEvts[i];
      xSemaphoreGive(stateMutex);
    } else {
      resetDailyRollupStruct(snap, "");
    }
    String j; j.reserve(2400);
    j = "{\"logMin\":" + String(cloudLogIntervalMin) + ",\"histSyncTs\":" + String(lastCloudHistSyncTs) + ",\"histPend\":" + String(cloudEvtCount) + ",\"simMode\":" + String(SIMULATE_SENSORS ? "true" : "false") + ",\"daily\":" + buildDailyRollupJson(snap) + ",\"events\":[";
    bool first = true;
    int start = (evHead - evCnt + 12) % 12;
    for (int i = 0; i < evCnt; i++) {
      const CloudEventItem &e = evCopy[(start + i) % 12];
      if (!first) j += ",";
      j += "{\"ts\":" + String(e.ts) + ",\"cat\":\"" + String(e.cat) + "\",\"sev\":\"" + String(e.sev) + "\",\"msg\":\"" + escapeJson(String(e.msg)) + "\",\"ph\":" + fmtJsonFloat(e.ph, 2) + ",\"ec\":" + fmtJsonFloat(e.ec, 2) + ",\"t\":" + fmtJsonFloat(e.t, 1) + ",\"h\":" + fmtJsonFloat(e.h, 1) + "}";
      first = false;
    }
    j += "]}";
    server.send(200, "application/json", j);
  });

  // Safe non-blocking async Firebase RTDB history proxy (Core 1 returns 202, Core 0 fetches & caches <=48KB)
  server.on("/api/history", HTTP_GET, []() {
    if (!requireAuth()) return;
    if (!isLicensed) { server.send(403, "application/json", "{\"ok\":false,\"err\":\"LICENSE_REQUIRED\"}"); return; }
    if (otaInProgress || voiceUploading) { server.send(503, "application/json", "{\"ok\":false,\"err\":\"BUSY\"}"); return; }

    String typ = server.arg("type");
    String key = server.arg("key");
    bool force = (server.arg("force") == "1");
    String relPath = "";
    if (typ == "months") {
      relPath = "/history/months.json";
      key = "";
    } else if (typ == "daily") {
      if (!isValidMonthKey(key.c_str())) { server.send(400, "application/json", "{\"ok\":false,\"err\":\"BAD_MONTH\"}"); return; }
      relPath = "/history/daily/" + key + ".json";
    } else if (typ == "logs") {
      if (!isValidDateKey(key.c_str())) { server.send(400, "application/json", "{\"ok\":false,\"err\":\"BAD_DATE\"}"); return; }
      relPath = "/history/logs/" + key + ".json";
    } else if (typ == "events") {
      if (!isValidDateKey(key.c_str())) { server.send(400, "application/json", "{\"ok\":false,\"err\":\"BAD_DATE\"}"); return; }
      relPath = "/history/events/" + key + ".json";
    } else {
      server.send(400, "application/json", "{\"ok\":false,\"err\":\"BAD_TYPE\"}");
      return;
    }

    String fbCopy = "", devCopy = "";
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      fbCopy = FIREBASE_URL;
      devCopy = deviceId;
      xSemaphoreGive(stateMutex);
    }
    fbCopy.trim();
    if (fbCopy.length() <= 12 || devCopy.length() < 3 || (!fbCopy.startsWith("http://") && !fbCopy.startsWith("https://"))) {
      server.send(200, "application/json", "{\"ok\":false,\"offline\":true,\"noFb\":true,\"data\":null}");
      return;
    }
    if (!hasValidWifiSta()) {
      server.send(200, "application/json", "{\"ok\":false,\"offline\":true,\"data\":null}");
      return;
    }

    String reqKey = devCopy + "|" + typ + "|" + key;
    time_t nowSec = 0; time(&nowSec);
    char curMo[10] = "", curDy[12] = "";
    if (nowSec >= 1700000000) formatManilaDateKeys((unsigned long)nowSec, curMo, sizeof(curMo), curDy, sizeof(curDy));
    bool isCurrent = (typ == "months") || (typ == "daily" && curMo[0] && key == curMo) || ((typ == "logs" || typ == "events") && curDy[0] && key == curDy);
    unsigned long okTtlMs = isCurrent ? 60000UL : 600000UL;
    unsigned long nowMs = millis();

    bool hitOk = false, hitErr = false, queued = false, busyOther = false, lowHeap = false;
    String bodyCopy = "", respErr = "";
    int respHttp = 0;
    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(60)) == pdTRUE) {
      if (!force && histCacheValid && histCacheKey == reqKey) {
        unsigned long age = nowMs - histCacheMs;
        if (histCacheErr.length() == 0 && age < okTtlMs && histCacheJson.length() > 0) {
          if (ESP.getFreeHeap() >= histCacheJson.length() + 28672UL) {
            bodyCopy = histCacheJson;
            hitOk = true;
          } else {
            lowHeap = true;
          }
        } else if (histCacheErr.length() > 0 && age < 3000UL) {
          hitErr = true;
          respErr = histCacheErr;
          respHttp = histCacheHttp;
        }
      }
      if (!hitOk && !hitErr && !lowHeap) {
        if (histReqPending && (nowMs - histReqSetMs > 12000UL)) histReqPending = false;
        if (!histReqPending || histReqKey == reqKey) {
          if (force && histCacheKey == reqKey) invalidateHistProxyCacheLocked();
          histReqKey = reqKey;
          histReqRelPath = relPath;
          histReqSetMs = nowMs;
          histReqPending = true;
          queued = true;
        } else {
          busyOther = true;
        }
      }
      xSemaphoreGive(stateMutex);
    } else {
      server.send(202, "application/json", "{\"pending\":true,\"busy\":true}");
      return;
    }

    if (hitOk) {
      const char* hdr = "{\"ok\":true,\"data\":";
      server.setContentLength(strlen(hdr) + bodyCopy.length() + 1);
      server.send(200, "application/json", "");
      server.sendContent(hdr);
      server.sendContent(bodyCopy);
      server.sendContent("}");
      return;
    }
    if (lowHeap) {
      server.send(200, "application/json", "{\"ok\":false,\"err\":\"LOW_HEAP\",\"data\":null}");
      return;
    }
    if (hitErr) {
      server.send(200, "application/json", "{\"ok\":false,\"err\":\"" + escapeJson(respErr) + "\",\"http\":" + String(respHttp) + ",\"data\":null}");
      return;
    }
    if (queued && cloudTaskHandle != NULL) xTaskNotifyGive(cloudTaskHandle);
    server.send(202, "application/json", busyOther ? "{\"pending\":true,\"busy\":true}" : "{\"pending\":true}");
  });

  server.on("/api/submode", HTTP_GET, []() {
    if (!requireAuth()) return;
    if (!isLicensed) { server.send(403, "text/plain", "LICENSE_REQUIRED"); return; }
    if (server.hasArg("ph")) enableAutoPH = (server.arg("ph") == "1");
    if (server.hasArg("ec")) enableAutoEC = (server.arg("ec") == "1");
    saveSettings();
    server.send(200, "text/plain", "OK");
  });

  server.on("/api/pump", HTTP_GET, []() {
    if (!requireAuth()) return;
    if (!isLicensed) { server.send(403, "text/plain", "LICENSE_REQUIRED"); return; }
    String res = triggerSmartOverride(server.arg("name"));
    server.send(200, "text/plain", res);
  });

  server.on("/api/calibrate", HTTP_GET, []() {
    if (!requireAuth()) return;
    if (!isLicensed) { server.send(403, "text/plain", "LICENSE_REQUIRED"); return; }
    stopDosingAndValve();
    String type = server.arg("type");
    if (type == "tdsmatch") setProbePower(true, false);
    else setProbePower(false, true);
    delay(150);
    readAllSensors(true);
    String msg = "";
    if (!ads1Connected && !SIMULATE_SENSORS) {
      setProbePower(false, false);
      server.send(200, "text/plain", "Error: ADS1115 #1 (0x48) not detected! Connect probe or enable Sim Mode.");
      return;
    }
    if (type == "phmatch") {
      float rawTargetPH = server.arg("val").toFloat();
      if (server.arg("val").length() == 0 || isnan(rawTargetPH) || isinf(rawTargetPH) || rawTargetPH < 1.0f || rawTargetPH > 13.0f) {
        msg = "Error: Enter a valid pH between 1.0 and 13.0.";
      } else {
        float targetPH = rawTargetPH;
        float basePH = computeBasePH();
        if (basePH > 0.10f) {
          calPhOffset = safeFloat(targetPH - basePH, 0.0f, -3.5f, 3.5f);
          saveCalibration(); recalculateFromCurrentVolts(true);
          msg = "Live pH Matched to " + String(currentPH, 2) + " pH!";
          queueVoiceAlert("/voice/cal_ok.mp3", "P H calibration saved.");
        } else {
          msg = "Error: pH probe not reading. Submerge probe in solution.";
        }
      }
    } else if (type == "tdsmatch") {
      float rawTargetPPM = server.arg("ppm").toFloat();
      if (server.arg("ppm").length() == 0 || isnan(rawTargetPPM) || isinf(rawTargetPPM) || rawTargetPPM < 20.0f || rawTargetPPM > 7000.0f) {
        msg = "Error: Enter a valid TDS between 20 and 7000 PPM.";
      } else {
        float targetEC = rawTargetPPM / PPM_MULTIPLIER;
        float baseEC = computeBaseEC_mS();
        if (baseEC > 0.02f) {
          calEcRef = targetEC;
          calEcKValue = safeFloat(targetEC / baseEC, 1.0f, 0.05f, 20.0f);
          saveCalibration(); recalculateFromCurrentVolts(true);
          msg = "Live EC Matched to " + String(currentEC, 2) + " EC (" + String((int)(currentEC * PPM_MULTIPLIER + 0.5f)) + " PPM)!";
          queueVoiceAlert("/voice/cal_ok.mp3", "E C calibration saved.");
        } else {
          msg = "Error: TDS probe reading too low. Submerge probe in solution.";
        }
      }
    } else if (type == "ph401") {
      if (rawVoltsPH < 0.05f) {
        msg = "Error: pH probe not reading (0.00V). Submerge probe in Acid buffer.";
      } else if (fabsf(rawVoltsPH - calPhVolt686) < 0.02f) {
        msg = "Error: Voltage too close to Neutral buffer! Rinse & dip in Acid buffer.";
      } else {
        if (server.hasArg("ref2") && server.arg("ref2").length() > 0) calPhRef2 = safeFloat(server.arg("ref2").toFloat(), calPhRef2, 1.0f, 13.0f);
        calPhVolt401 = rawVoltsPH; calPhOffset = 0.0f; saveCalibration(); recalculateFromCurrentVolts(true);
        msg = "Acid Buffer pH " + String(calPhRef2, 2) + " Calibrated!";
        queueVoiceAlert("/voice/cal_ok.mp3", "Acid P H buffer calibrated.");
      }
    } else if (type == "ph686") {
      if (rawVoltsPH < 0.05f) {
        msg = "Error: pH probe not reading (0.00V). Submerge probe in Neutral buffer.";
      } else {
        if (server.hasArg("ref1") && server.arg("ref1").length() > 0) calPhRef1 = safeFloat(server.arg("ref1").toFloat(), calPhRef1, 1.0f, 13.0f);
        calPhVolt686 = rawVoltsPH; calPhOffset = 0.0f; saveCalibration(); recalculateFromCurrentVolts(true);
        msg = "Neutral Buffer pH " + String(calPhRef1, 2) + " Calibrated!";
        queueVoiceAlert("/voice/cal_ok.mp3", "Neutral P H buffer calibrated.");
      }
    } else if (type == "ph918") {
      if (rawVoltsPH < 0.05f) {
        msg = "Error: pH probe not reading (0.00V). Submerge probe in Alkaline buffer.";
      } else if (fabsf(rawVoltsPH - calPhVolt686) < 0.02f) {
        msg = "Error: Voltage too close to Neutral buffer! Rinse & dip in Alkaline buffer.";
      } else {
        if (server.hasArg("ref3") && server.arg("ref3").length() > 0) calPhRef3 = safeFloat(server.arg("ref3").toFloat(), calPhRef3, 1.0f, 13.0f);
        calPhVolt918 = rawVoltsPH; calPhOffset = 0.0f; saveCalibration(); recalculateFromCurrentVolts(true);
        msg = "Alkaline Buffer pH " + String(calPhRef3, 2) + " Calibrated!";
        queueVoiceAlert("/voice/cal_ok.mp3", "Alkaline P H buffer calibrated.");
      }
    } else {
      msg = "Error: Unknown calibration type.";
    }
    setProbePower(false, false);
    server.send(200, "text/plain", msg);
  });

  server.on("/api/settings", HTTP_GET, []() {
    if (!requireAuth()) return;
    if (!isLicensed) { server.send(403, "text/plain", "LICENSE_REQUIRED"); return; }
    if (server.hasArg("sensSec") && server.arg("sensSec").length() > 0) sensorReadSec = constrain((int)server.arg("sensSec").toInt(), 1, 300);
    if (server.hasArg("dose") && server.arg("dose").length() > 0) doseBurstSec = constrain((int)server.arg("dose").toInt(), 1, 120);
    if (server.hasArg("phUpDose") && server.arg("phUpDose").length() > 0) phUpBurstSec = constrain((int)server.arg("phUpDose").toInt(), 0, 120);
    if (server.hasArg("phDnDose") && server.arg("phDnDose").length() > 0) phDownBurstSec = constrain((int)server.arg("phDnDose").toInt(), 0, 120);
    if (server.hasArg("mix") && server.arg("mix").length() > 0) mixBurstSec = constrain((int)server.arg("mix").toInt(), 5, 3600);
    if (server.hasArg("wait") && server.arg("wait").length() > 0) testDelayMin = constrain((int)server.arg("wait").toInt(), 1, 240);
    if (server.hasArg("mistSec") && server.arg("mistSec").length() > 0) mistBurstSec = constrain((int)server.arg("mistSec").toInt(), 2, 600);
    if (server.hasArg("mistCool") && server.arg("mistCool").length() > 0) mistCooldownSec = constrain((int)server.arg("mistCool").toInt(), 5, 3600);
    if (server.hasArg("fanSec") && server.arg("fanSec").length() > 0) fanRunSec = constrain((int)server.arg("fanSec").toInt(), 5, 3600);
    if (server.hasArg("tgIntMin") && server.arg("tgIntMin").length() > 0) tgIntervalMin = constrain((int)server.arg("tgIntMin").toInt(), 1, 1440);
    if (server.hasArg("valveIntMin") && server.arg("valveIntMin").length() > 0) valveIntervalMin = constrain((int)server.arg("valveIntMin").toInt(), 1, 1440);
    if (server.hasArg("valveDelSec") && server.arg("valveDelSec").length() > 0) valveDelaySec = constrain((int)server.arg("valveDelSec").toInt(), 1, 300);
    if (server.hasArg("valveTstSec") && server.arg("valveTstSec").length() > 0) valveTestSec = constrain((int)server.arg("valveTstSec").toInt(), 5, 600);
    if (server.hasArg("maxCycles") && server.arg("maxCycles").length() > 0) maxDoseCycles = constrain((int)server.arg("maxCycles").toInt(), 1, 20);
    if (server.hasArg("valveMaxMin") && server.arg("valveMaxMin").length() > 0) manualValveMaxMin = constrain((int)server.arg("valveMaxMin").toInt(), 1, 30);
    if (server.hasArg("logMin") && server.arg("logMin").length() > 0) { int rlm = (int)server.arg("logMin").toInt(); cloudLogIntervalMin = (rlm <= 0) ? 0 : constrain(rlm, 5, 120); }
    if (server.hasArg("enFloatSw") && server.arg("enFloatSw").length() > 0) {
      enableFloatSwitch = (server.arg("enFloatSw") == "1" || server.arg("enFloatSw") == "true");
      updateFloatSwitchSafety(millis());
    }
    if (server.hasArg("resOnMin") && server.arg("resOnMin").length() > 0) resOnMin = constrain((int)server.arg("resOnMin").toInt(), 1, 720);
    if (server.hasArg("resOffMin") && server.arg("resOffMin").length() > 0) resOffMin = constrain((int)server.arg("resOffMin").toInt(), 1, 720);
    if (server.hasArg("resStart") && server.arg("resStart").length() >= 4) resContStartMin = parseTimeHHMM(server.arg("resStart"), resContStartMin);
    if (server.hasArg("resEnd") && server.arg("resEnd").length() >= 4) resContEndMin = parseTimeHHMM(server.arg("resEnd"), resContEndMin);
    if (server.hasArg("ecMin") && server.arg("ecMin").length() > 0) targetECMin = safeFloat(server.arg("ecMin").toFloat(), targetECMin, 0.1f, 10.0f);
    if (server.hasArg("ecMax") && server.arg("ecMax").length() > 0) targetECMax = safeFloat(server.arg("ecMax").toFloat(), targetECMax, targetECMin + 0.1f, 15.0f);
    if (targetECMax <= targetECMin) targetECMax = min(15.0f, targetECMin + 0.2f);
    if (server.hasArg("phMin") && server.arg("phMin").length() > 0) targetPHMin = safeFloat(server.arg("phMin").toFloat(), targetPHMin, 1.0f, 13.0f);
    if (server.hasArg("phMax") && server.arg("phMax").length() > 0) targetPHMax = safeFloat(server.arg("phMax").toFloat(), targetPHMax, targetPHMin + 0.1f, 14.0f);
    if (targetPHMax <= targetPHMin) targetPHMax = min(14.0f, targetPHMin + 0.5f);

    // Editable Fan Temp (ON/OFF) & Dry Humidity Mist (ON/OFF) Thresholds
    if (server.hasArg("tFanOn") && server.arg("tFanOn").length() > 0) tempFanOn = safeFloat(server.arg("tFanOn").toFloat(), tempFanOn, 15.0f, 50.0f);
    else if (server.hasArg("tmist") && server.arg("tmist").length() > 0) tempFanOn = safeFloat(server.arg("tmist").toFloat(), tempFanOn, 15.0f, 50.0f);
    if (server.hasArg("tFanOff") && server.arg("tFanOff").length() > 0) tempFanOff = safeFloat(server.arg("tFanOff").toFloat(), tempFanOff, 10.0f, tempFanOn - 0.5f);
    else if (tempFanOff >= tempFanOn) tempFanOff = tempFanOn - 1.0f;
    if (server.hasArg("hMistOn") && server.arg("hMistOn").length() > 0) humMistOn = safeFloat(server.arg("hMistOn").toFloat(), humMistOn, 10.0f, 85.0f);
    if (server.hasArg("hMistOff") && server.arg("hMistOff").length() > 0) humMistOff = safeFloat(server.arg("hMistOff").toFloat(), humMistOff, humMistOn + 2.0f, 95.0f);
    else if (humMistOff <= humMistOn) humMistOff = min(95.0f, humMistOn + 5.0f);

    if (xSemaphoreTake(stateMutex, pdMS_TO_TICKS(150)) == pdTRUE) {
      if (server.hasArg("tgChat")) { TELEGRAM_CHAT_ID = server.arg("tgChat"); TELEGRAM_CHAT_ID.trim(); }
      if (server.hasArg("tgToken")) {
        String newTok = server.arg("tgToken"); newTok.trim();
        if (newTok != TELEGRAM_BOT_TOKEN) {
          TELEGRAM_BOT_TOKEN = newTok;
          pendingResetTgUid = true;
        }
      }
      if (server.hasArg("fbUrl")) {
        String newUrl = server.arg("fbUrl"); newUrl.trim();
        while (newUrl.endsWith("/")) newUrl.remove(newUrl.length() - 1);
        if (newUrl != FIREBASE_URL) { FIREBASE_URL = newUrl; fbTokenResetReq = true; invalidateHistProxyCacheLocked(); }
      }
      if (server.hasArg("fbApiKey")) {
        String newKey = server.arg("fbApiKey"); newKey.trim();
        if (newKey != FB_API_KEY) { FB_API_KEY = newKey; fbTokenResetReq = true; invalidateHistProxyCacheLocked(); }
      }
      if (server.hasArg("fbEmail")) {
        String newMail = server.arg("fbEmail"); newMail.trim();
        if (newMail != FB_EMAIL) { FB_EMAIL = newMail; fbTokenResetReq = true; invalidateHistProxyCacheLocked(); }
      }
      if (server.hasArg("fbPass") && server.arg("fbPass").length() > 0) {
        FB_PASSWORD = server.arg("fbPass");
        fbTokenResetReq = true;
        invalidateHistProxyCacheLocked();
      }
      xSemaphoreGive(stateMutex);
    }
    saveSettings();
    updateReservoirPumpEngine(millis());
    setAlertTextSafe("Settings, Climate Thresholds & Valve Schedule Saved!");
    server.send(200, "text/plain", "SAVED");
  });

  // ===================== OFFLINE VOICE MP3 MANAGEMENT APIS =====================
  server.on("/api/voice/upload", HTTP_POST, []() {
    voiceUploading = false;
    bool wasAuth = voiceAuthorized;
    bool hadErr = voiceUploadErr;
    size_t totalB = voiceUploadBytes;
    voiceAuthorized = false;
    voiceUploadErr = false;
    voiceUploadBytes = 0;

    server.sendHeader("Connection", "close");
    if (!wasAuth || authToken.length() == 0 || server.arg("tok") != authToken) {
      server.send(401, "text/plain", "UNAUTHORIZED");
      return;
    }
    if (!fsReady) {
      server.send(500, "text/plain", "FS_NOT_READY");
      return;
    }
    if (hadErr || totalB <= 128) {
      server.send(507, "text/plain", "STORAGE_FULL_OR_INVALID");
      return;
    }
    server.send(200, "text/plain", "OK");
  }, []() {
    HTTPUpload& upload = server.upload();
    safeWdtReset();
    markWebClientActive();
    voiceUploadLastActivityMs = millis();

    if (upload.status == UPLOAD_FILE_START) {
      voiceAuthorized = (authToken.length() > 0 && server.arg("tok") == authToken);
      voiceUploadErr = false;
      voiceUploadBytes = 0;
      if (!voiceAuthorized) return;
      if (!fsReady) { voiceUploadErr = true; return; }

      if (voiceUploadFile) voiceUploadFile.close();
      voiceUploading = true;
      voiceStopReq = true;
      unsigned long waitStart = millis();
      while (!voicePausedAck && (millis() - waitStart < 1000UL)) {
        safeWdtReset();
        delay(10);
      }

      if (!LittleFS.exists("/voice")) LittleFS.mkdir("/voice");
      String fn = sanitizeVoiceFilename(server.arg("slot"));
      voiceUploadFinalPath = "/voice/" + fn;
      voiceUploadTmpPath = "/voice/" + fn + ".tmp";
      if (LittleFS.exists(voiceUploadTmpPath)) LittleFS.remove(voiceUploadTmpPath);
      voiceUploadFile = LittleFS.open(voiceUploadTmpPath, FILE_WRITE);
      if (!voiceUploadFile) {
        voiceUploadErr = true;
        voiceUploading = false;
      } else {
        Serial.println("[VOICE UP] Writing " + voiceUploadTmpPath);
      }
    } else if (upload.status == UPLOAD_FILE_WRITE && voiceAuthorized && !voiceUploadErr) {
      if (voiceUploadFile) {
        if (voiceUploadBytes + upload.currentSize > 1572864UL) { // 1.5 MB safety cap
          voiceUploadErr = true;
          voiceUploadFile.close();
          if (voiceUploadTmpPath.length() > 0 && LittleFS.exists(voiceUploadTmpPath)) LittleFS.remove(voiceUploadTmpPath);
        } else {
          size_t written = voiceUploadFile.write(upload.buf, upload.currentSize);
          if (written != upload.currentSize) {
            voiceUploadErr = true;
            voiceUploadFile.close();
            if (voiceUploadTmpPath.length() > 0 && LittleFS.exists(voiceUploadTmpPath)) LittleFS.remove(voiceUploadTmpPath);
          } else {
            voiceUploadBytes += written;
          }
        }
      }
    } else if (upload.status == UPLOAD_FILE_END) {
      if (voiceUploadFile) {
        voiceUploadFile.close();
      }
      if (voiceAuthorized && fsReady && !voiceUploadErr && voiceUploadBytes > 128 && voiceUploadTmpPath.length() > 0) {
        if (LittleFS.exists(voiceUploadFinalPath)) LittleFS.remove(voiceUploadFinalPath);
        if (!LittleFS.rename(voiceUploadTmpPath, voiceUploadFinalPath)) {
          voiceUploadErr = true;
          if (LittleFS.exists(voiceUploadTmpPath)) LittleFS.remove(voiceUploadTmpPath);
        }
      } else if (fsReady && voiceUploadTmpPath.length() > 0 && LittleFS.exists(voiceUploadTmpPath)) {
        LittleFS.remove(voiceUploadTmpPath);
      }
      voiceUploading = false;
      Serial.printf("[VOICE UP] Done (%u bytes, err=%d)\n", (unsigned)voiceUploadBytes, voiceUploadErr ? 1 : 0);
    } else if (upload.status == UPLOAD_FILE_ABORTED) {
      if (voiceUploadFile) {
        voiceUploadFile.close();
      }
      if (fsReady && voiceUploadTmpPath.length() > 0 && LittleFS.exists(voiceUploadTmpPath)) {
        LittleFS.remove(voiceUploadTmpPath);
      }
      voiceUploadErr = true;
      voiceUploading = false;
    }
  });

  server.on("/api/voice/list", HTTP_GET, []() {
    if (!requireAuth()) return;
    unsigned long usedKB = fsReady ? (LittleFS.usedBytes() / 1024UL) : 0;
    unsigned long totalKB = fsReady ? (LittleFS.totalBytes() / 1024UL) : 0;
    String json;
    json.reserve(1024);
    json = "{\"fsOk\":" + String(fsReady ? "true" : "false") +
           ",\"usedKB\":" + String(usedKB) +
           ",\"totalKB\":" + String(totalKB) + ",\"files\":[";
    if (fsReady) {
      if (!LittleFS.exists("/voice")) LittleFS.mkdir("/voice");
      File root = LittleFS.open("/voice");
      if (root && root.isDirectory()) {
        File f = root.openNextFile();
        bool first = true;
        while (f) {
          if (!f.isDirectory()) {
            String fn = String(f.name());
            int sl = fn.lastIndexOf('/');
            if (sl >= 0) fn = fn.substring(sl + 1);
            if (fn.endsWith(".mp3")) {
              if (!first) json += ",";
              json += "{\"name\":\"" + escapeJson(fn) + "\",\"size\":" + String(f.size()) + "}";
              first = false;
            }
          }
          f.close();
          f = root.openNextFile();
        }
        root.close();
      }
    }
    json += "]}";
    server.send(200, "application/json", json);
  });

  server.on("/api/voice/play", HTTP_GET, []() {
    if (!requireAuth()) return;
    String fn = sanitizeVoiceFilename(server.arg("name"));
    String path = "/voice/" + fn;
    queueVoiceAlert(path.c_str(), "Playing offline voice alert test.", true);
    server.send(200, "text/plain", "OK");
  });

  server.on("/api/voice/delete", HTTP_GET, []() {
    if (!requireAuth()) return;
    if (!fsReady) { server.send(500, "text/plain", "FS_ERR"); return; }
    String fn = sanitizeVoiceFilename(server.arg("name"));
    String path = "/voice/" + fn;

    voiceUploading = true;
    voiceUploadLastActivityMs = millis();
    voiceStopReq = true;
    unsigned long waitStart = millis();
    while (!voicePausedAck && (millis() - waitStart < 1000UL)) {
      safeWdtReset();
      delay(10);
    }
    if (LittleFS.exists(path)) LittleFS.remove(path);
    voiceUploading = false;

    server.send(200, "text/plain", "OK");
  });

  // ===================== PROTECTED OTA UPLOADER =====================
  server.on("/update", HTTP_GET, []() {
    if (!requireAuth()) return;
    server.sendHeader("Connection", "close");
    server.send(200, "text/html",
      "<!DOCTYPE html><html><head><meta charset='UTF-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<title>SmartHydro Pro v11.3 S3 OTA</title></head>"
      "<body style='font-family:Inter,sans-serif;text-align:center;padding:32px 16px;background:#020c06;color:#f8fafc;'>"
      "<div style='max-width:400px;margin:0 auto;padding:24px;border-radius:20px;background:#071f12;border:1.5px solid #10b981;'>"
      "<h2 style='margin-bottom:6px;color:#4ade80;'>SmartHydro Pro v11.3 S3 OTA</h2>"
      "<p style='font-size:0.78rem;color:#fde68a;background:rgba(245,158,11,0.15);border:1px solid rgba(251,191,36,0.4);padding:8px 10px;border-radius:10px;margin-bottom:16px;'>"
      "⚠️ Tip: Buksan mula sa Dashboard Settings sa <b>Google Chrome</b> para gumana ang file picker.</p>"
      "<input type='file' id='binFile' accept='.bin' style='display:none' onchange='filePicked()'>"
      "<button type='button' onclick=\"document.getElementById('binFile').click()\" style='width:100%;padding:12px;background:#0f2d1e;color:#a7f3d0;border:1.5px dashed #34d399;border-radius:12px;font-weight:700;cursor:pointer;margin-bottom:10px;'>📂 Tap to Select .bin Firmware</button>"
      "<div id='fileName' style='font-size:0.78rem;color:#cbd5e1;margin-bottom:14px;word-break:break-all;'>No file selected</div>"
      "<div id='progWrap' style='display:none;width:100%;background:#020c06;border-radius:99px;height:14px;margin-bottom:14px;overflow:hidden;border:1px solid #10b981;'>"
      "<div id='progBar' style='width:0%;height:100%;background:linear-gradient(90deg,#059669,#4ade80);'></div></div>"
      "<button id='upBtn' type='button' onclick='startUpload()' style='width:100%;padding:12px 24px;background:linear-gradient(90deg,#059669,#10b981);color:#fff;border:none;border-radius:12px;font-weight:800;cursor:pointer;'>⚡ Flash .bin Firmware</button>"
      "<div id='statMsg' style='margin-top:12px;font-size:0.82rem;font-weight:700;color:#6ee7b7;'></div>"
      "<br><a href='/' style='color:#94a3b8;font-size:0.8rem;text-decoration:none;'>← Back to Dashboard</a></div>"
      "<script>"
      "function filePicked(){const f=document.getElementById('binFile').files[0];document.getElementById('fileName').innerText=f?(f.name+' ('+(f.size/1048576).toFixed(2)+' MB)'):'No file selected';}"
      "function startUpload(){const f=document.getElementById('binFile').files[0];if(!f){alert('Pumili muna ng .bin file!');return;}if(f.size<1024||f.size>8388608){alert('Invalid .bin firmware size!');return;}"
      "const fd=new FormData();fd.append('update',f,f.name);const xhr=new XMLHttpRequest();xhr.timeout=180000;xhr.open('POST','/update'+location.search,true);"
      "document.getElementById('progWrap').style.display='block';document.getElementById('upBtn').disabled=true;"
      "xhr.upload.onprogress=function(e){if(e.lengthComputable){const p=Math.round((e.loaded/e.total)*100);document.getElementById('progBar').style.width=p+'%';document.getElementById('statMsg').innerText='Uploading... '+p+'%';}};"
      "xhr.onload=function(){if(xhr.status===200){const ok=xhr.responseText.indexOf('SUCCESS')!==-1;document.getElementById('statMsg').innerText=(ok?'✅ ':'❌ ')+xhr.responseText;if(ok)setTimeout(()=>location.href='/',5000);else document.getElementById('upBtn').disabled=false;}else{document.getElementById('statMsg').innerText='❌ HTTP '+xhr.status;document.getElementById('upBtn').disabled=false;}};"
      "xhr.onerror=function(){document.getElementById('statMsg').innerText='❌ Connection Interrupted';document.getElementById('upBtn').disabled=false;};"
      "xhr.ontimeout=function(){document.getElementById('statMsg').innerText='❌ Upload Timeout';document.getElementById('upBtn').disabled=false;};xhr.send(fd);}"
      "</script></body></html>");
  });

  server.on("/update", HTTP_POST, []() {
    otaInProgress = false;
    bool wasAuth = otaAuthorized && (authToken.length() > 0 && server.arg("tok") == authToken);
    bool wasOk = otaSuccess && otaBeginOk && !Update.hasError();
    otaAuthorized = false;
    otaBeginOk = false;
    otaSuccess = false;

    server.sendHeader("Connection", "close");
    if (!wasAuth) {
      server.send(401, "text/plain", "UNAUTHORIZED");
      return;
    }
    if (!wasOk) {
      String err = Update.hasError() ? String(Update.errorString()) : String("No valid firmware uploaded");
      server.send(200, "text/plain", String("UPDATE FAILED: ") + err);
    } else {
      server.send(200, "text/plain", "UPDATE SUCCESS! Rebooting ESP32-S3...");
      delay(1000);
      ESP.restart();
    }
  }, []() {
    HTTPUpload& upload = server.upload();
    safeWdtReset();
    markWebClientActive();
    otaLastActivityMs = millis();

    if (upload.status == UPLOAD_FILE_START) {
      otaAuthorized = (authToken.length() > 0 && server.arg("tok") == authToken);
      otaBeginOk = false;
      otaSuccess = false;
      if (!otaAuthorized) return;
      otaInProgress = true;
      voiceStopReq = true;
      stopAllPumps(false);

      // Wait briefly for VoiceTask to close LittleFS files before erasing/writing flash
      unsigned long waitStart = millis();
      while (!voicePausedAck && (millis() - waitStart < 500UL)) {
        safeWdtReset();
        delay(10);
      }

      if (lcdConnected) {
        lcdPrintLine(0, "  OTA FLASHING...   ");
        lcdPrintLine(1, "  DO NOT POWER OFF  ");
      }
      otaBeginOk = Update.begin(UPDATE_SIZE_UNKNOWN);
      if (!otaBeginOk) Update.printError(Serial);
    } else if (upload.status == UPLOAD_FILE_WRITE && otaAuthorized && otaBeginOk) {
      if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) Update.printError(Serial);
    } else if (upload.status == UPLOAD_FILE_END && otaAuthorized && otaBeginOk) {
      if (Update.end(true)) {
        otaSuccess = true;
        Serial.println("OTA Success");
      } else {
        Update.printError(Serial);
      }
    } else if (upload.status == UPLOAD_FILE_ABORTED) {
      otaInProgress = false;
      if (otaAuthorized && otaBeginOk) Update.abort();
      otaBeginOk = false;
      otaSuccess = false;
    }
  });
}

// ===================== 11. MAIN SETUP & LOOP (ESP32-S3-N16R8) ===============================
void setup() {
  Serial.begin(115200);
  delay(400);
  Serial.println("\n[BOOT] Starting SmartHydro Pro v11.3.1 S3 (Cloud + Local Records + Hardened RTC)...");

  stateMutex = xSemaphoreCreateMutex();
  tgMutex    = xSemaphoreCreateMutex();
  i2cMutex   = xSemaphoreCreateMutex();
  nvsMutex   = xSemaphoreCreateMutex();
  voiceMutex = xSemaphoreCreateMutex();

  digitalWrite(PIN_MIST, RELAY_OFF);     pinMode(PIN_MIST, OUTPUT);
  digitalWrite(PIN_MIXER, RELAY_OFF);    pinMode(PIN_MIXER, OUTPUT);
  digitalWrite(PIN_NUT_A, RELAY_OFF);    pinMode(PIN_NUT_A, OUTPUT);
  digitalWrite(PIN_NUT_B, RELAY_OFF);    pinMode(PIN_NUT_B, OUTPUT);
  digitalWrite(PIN_PH_UP, RELAY_OFF);    pinMode(PIN_PH_UP, OUTPUT);
  digitalWrite(PIN_PH_DOWN, RELAY_OFF);  pinMode(PIN_PH_DOWN, OUTPUT);
  digitalWrite(PIN_FAN, RELAY_OFF);      pinMode(PIN_FAN, OUTPUT);
  digitalWrite(PIN_RES_PUMP, RELAY_OFF); pinMode(PIN_RES_PUMP, OUTPUT);
  digitalWrite(PIN_VALVE, RELAY_OFF);    pinMode(PIN_VALVE, OUTPUT);
  analogSetPinAttenuation(PIN_AQI, ADC_11db);
  pinMode(PIN_FLOAT_SW, INPUT_PULLUP);

  if (PIN_PWR_EC >= 0) { digitalWrite(PIN_PWR_EC, PROBE_PWR_OFF); pinMode(PIN_PWR_EC, OUTPUT); }
  if (PIN_PWR_PH >= 0) { digitalWrite(PIN_PWR_PH, PROBE_PWR_OFF); pinMode(PIN_PWR_PH, OUTPUT); }

  stopAllPumps(false);
  loadSettings();

  if (apSSID.length() < 1) apSSID = "SmartHydro_Pro";
  if (apPASS.length() < 8) apPASS = "Farm12345";

  // 1) UNIVERSAL DUAL AP+STA INIT (Ch 1-13, 802.11 b/g/n, All Auth Modes)
  WiFi.persistent(false);
  WiFi.onEvent(onWiFiEvent);
  WiFi.mode(WIFI_AP_STA);
  delay(150);

  // Generate session authToken AFTER WiFi radio is active so esp_random() uses hardware RF entropy
  char tokBuf[20];
  snprintf(tokBuf, sizeof(tokBuf), "%08lX%08lX", (unsigned long)esp_random(), (unsigned long)esp_random());
  authToken = String(tokBuf);

  applyUniversalS3WiFiRadio();
  WiFi.setHostname(getSafeHostname().c_str());

  if (savedSSID.length() > 0) {
    beginStaConnectNonBlocking(savedSSID, savedPASS);
    unsigned long t0 = millis();
    while (!hasValidWifiSta() && (millis() - t0 < 8000UL)) {
      delay(150);
    }
    if (hasValidWifiSta()) {
      int ch = WiFi.channel();
      if (ch >= 1 && ch <= 13) activeApChannel = ch;
      staConnecting = false;
      staEventGotIp = false;
      prevStaConnected = true;
      staStatusText = "Connected (Ch " + String(activeApChannel) + ")";
    }
  }

  startSoftAPSafe();
#if HAS_ESP_SNTP_CB
  sntp_set_time_sync_notification_cb(onNtpTimeSync);
#endif
  configTime(8 * 3600, 0, "pool.ntp.org", "time.nist.gov", "time.google.com");
  setupRoutes();
  server.begin();

  // 2) AUTO-FORMAT LITTLEFS & CLEAN STALE UPLOAD .TMP FILES + I2C INIT
  fsReady = LittleFS.begin(true);
  if (fsReady) {
    if (!LittleFS.exists("/voice")) LittleFS.mkdir("/voice");
    File root = LittleFS.open("/voice");
    if (root && root.isDirectory()) {
      File f = root.openNextFile();
      while (f) {
        String fn = String(f.name());
        bool isTmp = !f.isDirectory() && fn.endsWith(".tmp");
        f.close();
        if (isTmp) {
          String fullPath = fn.startsWith("/") ? fn : ("/voice/" + fn);
          LittleFS.remove(fullPath);
        }
        f = root.openNextFile();
      }
      root.close();
    }
  }

  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setTimeOut(50);

  // Restore exact Manila time immediately from battery-backed DS3231 RTC (works 100% offline/post-brownout)
  rtcInitAndRestoreClock();
  loadDailyRollup();

  lcdInit();
  if (lcdConnected) {
    lcdPrintLine(0, "SmartHydro v11.3 S3 ");
    lcdPrintLine(1, "ID: " + deviceId);
    lcdPrintLine(2, hasValidWifiSta() ? ("W:" + WiFi.localIP().toString()) : ("AP:" + apSSID));
    lcdPrintLine(3, "IP: 192.168.4.1     ");
  }

  if (xSemaphoreTake(i2cMutex, pdMS_TO_TICKS(150)) == pdTRUE) {
    Wire.beginTransmission(0x48);
    ads1Connected = (Wire.endTransmission() == 0);
    Wire.beginTransmission(0x49);
    ads2Connected = (Wire.endTransmission() == 0);
    xSemaphoreGive(i2cMutex);
  }

  readAllSensors(true);
  lastHourlyTest = millis();
  // Immediate boot-time float switch check: never run Reservoir Pump dry even for 1ms after brownout!
  floatPinLowRaw = (digitalRead(PIN_FLOAT_SW) == HIGH);
  if (enableFloatSwitch && !SIMULATE_SENSORS && floatPinLowRaw) {
    lowWaterFault = true;
    setStateTextSafe("LOW WATER HALT");
    setAlertTextSafe("⚠️ LOW WATER ON BOOT! Pumps & Dosing halted — Refill Reservoir!");
  }
  if (isLicensed) updateReservoirPumpEngine(millis());
  updateLCDDisplay();

  #if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
    esp_task_wdt_config_t wdt_cfg = {};
    wdt_cfg.timeout_ms = 30000;
    wdt_cfg.idle_core_mask = 0;
    wdt_cfg.trigger_panic = true;
    if (esp_task_wdt_reconfigure(&wdt_cfg) != ESP_OK) esp_task_wdt_init(&wdt_cfg);
  #else
    esp_task_wdt_init(30, true);
  #endif
  esp_task_wdt_add(NULL);
  wdtSubscribed = true;

  Serial.printf("[BOOT] Ready! ID:%s | STA:%d | Ch:%d | ADS1:%d ADS2:%d LCD:%d RTC:%d FS:%d | Heap:%u\n",
                deviceId.c_str(), hasValidWifiSta() ? 1 : 0, activeApChannel,
                ads1Connected, ads2Connected, lcdConnected, rtcConnected, fsReady, ESP.getFreeHeap());
  Serial.printf("[CLOCK] Manila Time: %s | Source: %s\n",
                getManilaTimeStr(true).c_str(), getClockSourceSafe().c_str());
  Serial.printf("[LICENSE] HW ID: %s | Status: %s\n",
                getHardwareUid().c_str(), isLicensed ? "ACTIVATED" : "LOCKED");

  xTaskCreatePinnedToCore(cloudTaskLoop, "CloudTask", 16384, NULL, 1, &cloudTaskHandle, 0);
  xTaskCreatePinnedToCore(voiceTaskLoop, "VoiceTask", 8192,  NULL, 1, NULL, 0);

  if (isLicensed) {
    queueCloudEvent(lowWaterFault ? "LOW_WATER" : "BOOT", lowWaterFault ? "err" : "info", lowWaterFault ? "System booted — LOW WATER HALT active (GPIO 4)" : ("System booted online (Clock: " + getClockSourceSafe() + ")"), false, false, false, false, lowWaterFault);
    queueVoiceAlert("/voice/boot.mp3", "SmartHydro Pro system is online and ready.");
  } else {
    queueVoiceAlert("", "SmartHydro Pro is locked. License activation required.");
  }
}

void loop() {
  safeWdtReset();
  dnsServer.processNextRequest();
  server.handleClient();

  unsigned long now = millis();

  // Safety inactivity timeout: never allow a dropped upload/OTA socket to freeze the controller permanently
  if (otaInProgress && (now - otaLastActivityMs > 45000UL)) {
    Serial.println("[OTA] Inactivity timeout -> aborting stale OTA session.");
    if (otaBeginOk) Update.abort();
    otaInProgress = false;
    otaAuthorized = false;
    otaBeginOk = false;
    otaSuccess = false;
  }
  if (voiceUploading && (now - voiceUploadLastActivityMs > 20000UL)) {
    Serial.println("[VOICE UP] Inactivity timeout -> releasing upload lock.");
    if (voiceUploadFile) voiceUploadFile.close();
    if (fsReady && voiceUploadTmpPath.length() > 0 && LittleFS.exists(voiceUploadTmpPath)) {
      LittleFS.remove(voiceUploadTmpPath);
    }
    voiceUploading = false;
    voiceAuthorized = false;
    voiceUploadErr = false;
  }

  if (otaInProgress || voiceUploading) {
    delay(2);
    return;
  }

  processPendingCloudActions();
  maintainWiFiAndAP();
  maintainRtcAndClock();

  now = millis();

  static uint8_t lowHeapStrikes = 0;
  if (now - lastWifiCheck >= 30000UL) {
    lastWifiCheck = now;
    if (ESP.getFreeHeap() < 20000) {
      if (lowHeapStrikes < 10) lowHeapStrikes++;
      if (lowHeapStrikes >= 3 && !isDoserLocked() && !valveSessionActive && !otaInProgress && !voiceUploading) {
        Serial.println("[SYS] Sustained low heap guard triggered while idle — rebooting cleanly...");
        stopAllPumps(false);
        if (pendingSaveRollup || cloudDailyDirty) saveDailyRollup();
        delay(200);
        ESP.restart();
      }
    } else {
      lowHeapStrikes = 0;
    }
  }

  if (forceSensorRefresh || (now - lastSensorRead >= (unsigned long)sensorReadSec * 1000UL)) {
    forceSensorRefresh = false;
    lastSensorRead = now;
    readAllSensors(false);
  }

  static unsigned long lastEngineTick = 0;
  if (now - lastEngineTick >= 200UL) {
    lastEngineTick = now;
    runAutomationEngine();
  }

  if (now - lastLcdUpdate >= 1000UL) {
    lastLcdUpdate = now;
    updateLCDDisplay();
  }

  if (isLicensed && (now - lastTgReport >= (unsigned long)tgIntervalMin * 60000UL)) {
    lastTgReport = now;
    pendingTgReport = true;
  }

  delay(2);
}
// ===================== END OF PART 7 OF 7 =====================
