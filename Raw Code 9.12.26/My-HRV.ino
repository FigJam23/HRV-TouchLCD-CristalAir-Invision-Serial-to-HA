/***********************
 *  DISPLAY + TOUCH (CYD) + HRV + SHT31 + Web UI + HA MQTT Discovery
 ***********************/
#include <Arduino.h>
#define LV_CONF_INCLUDE_SIMPLE
#include "lv_conf.h"
#define USER_SETUP_LOADED
#include "User_Setup.h"
#include <SPI.h>
#include <TFT_eSPI.h>
#include <lvgl.h>
#include <XPT2046_Touchscreen.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <time.h>
#include <vector>
#include <math.h>
#include <Preferences.h>   // NVS persistence
#include <SD.h> 
static bool sd_ok = false;
static bool ntp_started = false;
#define SD_CS   5      // IO5 per board silk
#define SD_FREQ 20000000  // 40MHz is fine; drop to 20MHz if your card is picky
#include <limits.h>
#define LV_USE_ANIMATION 1

// --- Web UI / FS / mDNS ---
#include <FS.h>
using fs::FS;
#include <WebServer.h>
#include <ESPmDNS.h>

// --- SHT31 ---
#include <Wire.h>
#include <Adafruit_SHT31.h>

// SquareLine
#include "ui.h"
#include <Update.h>


// Filter Days
#define KEY_FILTER_DAYS      "f_days"
#define KEY_FILTER_LAST_DAY  "f_last"   // epoch day we last decremented

// If your SquareLine IDs use "Ideal Temp", map them to the generic Setpoint ones:
#ifndef UI_HAS_SETPOINT
#define UI_HAS_SETPOINT
#endif
#ifndef ui_Setpoint_Slider
#define ui_Setpoint_Slider  uic_Ideal_Temp_Slider // or ui_Ideal_Temp_Slider
#endif
#ifndef ui_Setpoint_Value
#define ui_Setpoint_Value   uic_Ideal_Temp_Value  // or ui_Ideal_Temp_Value   // numeric label (NOT the caption)
#endif
#ifndef ui_Reboot_Button
#define ui_Reboot_Button ui_Reboot_Button
#endif

/***********************
 *  WIFI + MQTT CONFIG
 ***********************/
// Compiled-in defaults (used on first boot; then NVS takes over)
static const char* WIFI_SSID_DEF     = "Reaver";
static const char* WIFI_PASSWORD_DEF = "Figjam";

static const char* AP_SSID       = "HRV-Keypad";
static const char* AP_PASS       = "12345678";  // 8+ chars required by ESP

// MQTT defaults (first boot)
static const char* MQTT_HOST     = "0.0.0.0";
static const uint16_t MQTT_PORT  = 1883;
static const char* MQTT_USER     = "mqtt";
static const char* MQTT_PASS     = "12345678";
static String MQTT_CLIENTID;  // built at runtime from MAC

// Mutable (runtime/NVS) WiFi + MQTT settings
String   sta_ssid = WIFI_SSID_DEF;
String   sta_pass = WIFI_PASSWORD_DEF;

String   mqtt_host  = MQTT_HOST;
uint16_t mqtt_port  = MQTT_PORT;
String   mqtt_user  = MQTT_USER;
String   mqtt_pass  = MQTT_PASS;

// MQTT state topics (updated for touchscreen_hrv)
static const char* T_FILTER_DAYS     = "hassio/touchscreen_hrv/filter_days_remaining/state";
static const char* C_FILTER_DAYS_SET  = "hassio/touchscreen_hrv/filter_days_remaining/set";   // <-- new
static const char* T_FILTER_LIFE     = "hassio/touchscreen_hrv/filter_life/state";
static const char* T_FAN_PERCENT     = "hassio/touchscreen_hrv/fan_percent/state";
static const char* T_FAN_CMD         = "hassio/touchscreen_hrv/fan_percent/set";     // <-- NEW: COMMAND
static const char* T_BOOST_ACTIVE    = "hassio/touchscreen_hrv/boost_active/state";
static const char* T_FILTER_NEEDED   = "hassio/touchscreen_hrv/filter_replacement_needed";
static const char* T_HOUSE_TEMP      = "hassio/touchscreen_hrv/house_temp/state";
static const char* T_HOUSE_HUM       = "hassio/touchscreen_hrv/house_humidity/state";
static const char* T_SETPOINT_STATE  = "hassio/touchscreen_hrv/setpoint/state"; // retained
static const char* T_SETPOINT_CMD    = "hassio/touchscreen_hrv/setpoint/set";   // retained command (optional from HA)
                                      
// Burnt Toast countdown
static const char* T_BOOST_REMAIN_S  = "hassio/touchscreen_hrv/boost_remaining_s/state";
static const char* T_BOOST_TOTAL_S   = "hassio/touchscreen_hrv/boost_total_s/state";

// New topics for discovery-friendly control/state
static const char* T_ROOF_TEMP     = "hassio/touchscreen_hrv/roof_temp/state";   // sensor
static const char* T_POWER_STATE   = "hassio/touchscreen_hrv/power/state";       // "ON"/"OFF"
static const char* T_POWER_CMD     = "hassio/touchscreen_hrv/power/set";         // "ON"/"OFF"
static const char* T_BOOST_CMD     = "hassio/touchscreen_hrv/boost/set";         // "ON"/"OFF"
static const char* T_AVAIL         = "hassio/touchscreen_hrv/status";            // availability (online/offline)

WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);

/***********************
 *  NTP / TIME ZONE (NZ, with DST)
 ***********************/
static const char* TIMEZONE = "NZST-12NZDT,M9.5.0/2,M4.1.0/3";
static const char* NTP1 = "pool.ntp.org";
static const char* NTP2 = "time.nist.gov";
static const char* NTP3 = "time.google.com";
static uint32_t last_clock_ms = 0;

// --- Inactivity → auto-return-to-Home ---
static uint32_t last_ui_touch_ms = 0;
static const uint32_t IDLE_TO_HOME_MS = 15000;  // 15s

/***********************
 *  TFT/TOUCH
 ***********************/
TFT_eSPI tft;

// XPT2046 on HSPI (CYD)
static const int PIN_TOUCH_CS   = 33;
static const int PIN_TOUCH_IRQ  = 36;
static const int PIN_TOUCH_MOSI = 32;
static const int PIN_TOUCH_MISO = 39;
static const int PIN_TOUCH_SCLK = 25;
static const int PIN_TFT_BL     = 21;

// --- BUZZER: 2-pin header on back of screen ---
static const int BUZZER_PIN = 26;   // Method 1 (works on your board)
static bool     buzzer_ready = false;
static bool     beep_active  = false;
static uint32_t beep_end_ms  = 0;

SPIClass touchSPI(HSPI);
XPT2046_Touchscreen ts(PIN_TOUCH_CS, PIN_TOUCH_IRQ);


static const uint16_t SCREEN_W = 240;
static const uint16_t SCREEN_H = 320;
static lv_color_t buf1[SCREEN_W * 40];
static lv_disp_draw_buf_t draw_buf;
static int16_t rxMin = 300,  rxMax = 3800;
static int16_t ryMin = 300,  ryMax = 3800;
static uint8_t TS_ROT = 0;
static bool    FLIP_X = false;
static bool    FLIP_Y = false;

// --- UI guards ---
static bool ui_prog = false;
static bool slider_drag = false;
static uint32_t ui_reflect_block_until = 0;

#ifdef UI_HAS_SETPOINT
static bool sp_prog = false;   // single definition
#endif

static inline bool ui_reflect_blocked() {
  return slider_drag || (int32_t)(millis() - ui_reflect_block_until) < 0;
}

/***********************
 *  HRV UART  (half-duplex bus on GPIO3/1)
 ***********************/
#define HRV_RX_PIN 35
#define HRV_TX_PIN 1
HardwareSerial HRV(2);
static uint32_t last_tx_ms = 0;
static uint32_t last_rx_any_ms = 0;

/***********************
 *  SHT31 on I²C
 ***********************/
static const int PIN_I2C_SDA = 27;
static const int PIN_I2C_SCL = 22;
Adafruit_SHT31 sht31 = Adafruit_SHT31();
static bool sht_ok = false;
static bool got_sht_once = false;   // becomes true after first valid SHT31 reading
static uint32_t last_sht_ms = 0;
static const uint32_t SHT_PERIOD_MS = 30000;


// --- Prefer MQTT overrides when fresh ---
static const uint32_t OVERRIDE_FRESH_MS = 60000;  // 60s window

static uint32_t ts_in_house_temp_ms = 0;  // last time we got MQTT override
static uint32_t ts_in_roof_temp_ms  = 0;
static uint32_t ts_in_house_hum_ms  = 0;
static uint32_t ts_in_roof_hum_ms   = 0;
static uint32_t ts_house_hum = 0;

// Only treat an override as "fresh" if a topic is configured AND we've actually received one recently
static inline bool override_fresh(const String& topic, uint32_t last_ts) {
  return topic.length() > 0 && last_ts > 0 &&
         (int32_t)(millis() - last_ts) < (int32_t)OVERRIDE_FRESH_MS;
}

extern lv_obj_t *ui_Burn_Toast_Runtime_Time_Value;

static lv_timer_t *toast_timer = nullptr;
static uint32_t    toast_end_ms = 0;
static bool        toast_styles_inited = false;
static lv_style_t  toast_style_red;
static lv_color_t  toast_old_color;   // remember previous color to restore
static bool        toast_old_color_saved = false;
static bool toast_label_is_red = false;
static bool     toast_label_styled = false;          // apply red style once
static uint32_t toast_last_secs_shown = UINT32_MAX;  // throttle label updates to 1 Hz

// Optional: tiny debug string for MQTT + /status
static String last_ctrl_debug = "";
// Topic to publish control debug (retained so you can see it in HA)
static const char* T_CTRL_DEBUG = "hassio/touchscreen_hrv/control_debug";



/***********************
 *  STATE
 ***********************/
static float  last_house_temp = 255;   // 255 = unknown
static float  last_roof_temp  = 255;
static float  last_house_hum  = NAN;
static int    last_fan_speed  = 255;

static uint32_t ts_house = 0, ts_roof = 0, ts_fan = 0;
static uint32_t sensor_timeout_ms = 30000;

static int   hrv_days_remaining  = 730;
static long  filter_last_epoch_day = -1; // persisted “day counter”
static int   target_percent      = 30;  // target holder
static int   last_nonzero_percent= 30;

static bool  power_off           = false;
static bool  boost_active        = false;           // Burnt Toast
static uint32_t boost_duration_ms = 5UL  * 60UL * 1000UL;  // default 5 min
static uint32_t boost_end_ms     = 0;

static float setpoint_c          = 18.0f;

static uint32_t last_sent_ms     = 0;

/******** Auto/Setpoint controller ********/
static bool  auto_mode = true;                    // start in AUTO
static uint32_t manual_hold_until_ms = 0;         // manual override window
static uint32_t manual_hold_ms    = 20UL * 60UL * 1000UL;  // default 20 min

// Tunables
static const float SP_TOL_C            = 0.5f;    // ±0.5°C -> hold/trickle
static const float ROOF_HELP_DEADBAND  = 0.3f;    // roof must be this much "better"
static const int   MIN_TRICKLE         = 10;      // %
static const int   MIN_HELP_SPEED      = 20;      // %
static const float GAIN_PCT_PER_C      = 12.0f;   // % per °C beyond deadband
static const int   NEAR_SP_MAX         = 30;      // cap when near target
static const int   UNKNOWN_FAN_FALLBACK= 30;      // % when temps unknown (matches post-toast)
static int         last_auto_percent   = -1;      // force first auto push

/***********************
 *  Persistence (NVS)
 ***********************/
Preferences prefs;
static const char* NVS_NS        = "hrv";
static const char* KEY_SETPOINT  = "setpoint";
static const char* KEY_MQTT_HOST = "mqtt_host";
static const char* KEY_MQTT_PORT = "mqtt_port";
static const char* KEY_MQTT_USER = "mqtt_user";
static const char* KEY_MQTT_PASS = "mqtt_pass";
static const char* KEY_WIFI_SSID = "wifi_ssid";
static const char* KEY_WIFI_PASS = "wifi_pass";

static const char* KEY_POWER_OFF    = "pwr_off";
static const char* KEY_TARGET_PCT   = "tgt_pct";
static const char* KEY_AUTO_MODE    = "auto_mode";
static const char* KEY_LAST_NONZERO = "last_pct";

/***********************
 *  OPTIONAL MQTT SENSOR OVERRIDES
 *  (Empty string = disabled; if set, incoming numeric payloads will override)
 ***********************/

// We already publish to these in your code; keeping constants for completeness:
static const char* T_ROOF_HUM = "hassio/touchscreen_hrv/roof_humidity/state"; // publish if roof humidity available

// NVS keys to persist inbound topic names
static const char* KEY_MQTT_IN_HT = "in_ht_topic"; // House Temp   IN
static const char* KEY_MQTT_IN_HH = "in_hh_topic"; // House Hum    IN
static const char* KEY_MQTT_IN_RT = "in_rt_topic"; // Roof Temp    IN
static const char* KEY_MQTT_IN_RH = "in_rh_topic"; // Roof Hum     IN

// Runtime topic strings (empty => override disabled)
String mqtt_in_house_temp_topic;
String mqtt_in_house_hum_topic;
String mqtt_in_roof_temp_topic;
String mqtt_in_roof_hum_topic;

// Extra state for optional roof humidity
static float  last_roof_hum  = NAN;
static uint32_t ts_roof_hum  = 0;

// --- Timer settings in minutes (persisted) ---
static const char* KEY_BOOST_MIN = "boost_min";  // default 5
static const char* KEY_HOLD_MIN  = "hold_min";   // default 20

/***********************
 *  WIFI / MQTT (non-blocking)
 ***********************/
static bool ap_mode = false;
static bool web_started = false;
static bool mdns_started = false;
static uint32_t wifi_begin_ms = 0;
static uint32_t next_mqtt_try_ms = 0;
static uint32_t next_sta_retry_ms = 0;
static const uint32_t STA_RETRY_MS = 30000;   // retry STA every 30s while in AP



/***********************
 *  WEB UI
 ***********************/
WebServer web(80);

// forward decls
static inline void apply_new_setpoint(float v, bool do_beep);
static void apply_power_on();
static void apply_power_off();
static void start_burnt_toast();
static void stop_burnt_toast();

// Burnt Toast timer + label updaters (prototypes so earlier code can call them)
static void toast_tick(lv_timer_t *t);
static void toast_update_label(bool active, uint32_t secs_remaining);

static void handle_setpoint();
static void handle_auto();
static void poll_sht31();
static void handle_mqtt_cfg();
static void handle_wifi_cfg();
static void publish_discovery();

// Use Arduino core tone() on ESP32 (non-blocking, hardware-driven)
static inline void buzzer_init() {
  if (BUZZER_PIN < 0) return;
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  buzzer_ready = true;
}


// Call this to chirp
static inline void beep_now(uint16_t ms = 30, uint16_t freq = 2500) {
  if (!buzzer_ready) return;
  if (freq < 50) freq = 50;
  tone(BUZZER_PIN, freq, ms);
  beep_end_ms = millis() + ms + 10;
  beep_active = true;
}

// Triple-beep confirmation (e.g. filter reset)
static void beep_triple_reset() {
  beep_now(50, 2100);  delay(70);
  beep_now(50, 2400);  delay(70);
  beep_now(80, 1800);
}


// Keep the pin quiet after the tone finishes
static inline void beep_service() {
  if (!beep_active) return;
  if ((int32_t)(millis() - beep_end_ms) >= 0) {
    noTone(BUZZER_PIN);
    digitalWrite(BUZZER_PIN, LOW);
    beep_active = false;
 }
}

// Short, gated UI beep with cooldown; no beeps during Boost
static uint32_t last_ui_beep_ms = 0;
static inline void beep_edge(uint16_t ms = 30, uint16_t freq = 2500, uint16_t cooldown_ms = 80) {
  uint32_t now = millis();
  if ((int32_t)(now - last_ui_beep_ms) > (int32_t)cooldown_ms) {
    beep_now(ms, freq);
    last_ui_beep_ms = now;
  }
}

// ---- Minimal JSON number extractor (no ArduinoJson) ----
static bool sd_read_text(const char* path, String& out){
  if (!sd_ok) return false;
  File f = SD.open(path, FILE_READ);
  if (!f) return false;
  out = "";
  while (f.available()) out += (char)f.read();
  f.close();
  return out.length() > 0;
}

// Find a number like:  "key":123   or  "key":12.3
static bool json_find_number(const String& s, const char* key, long* out){
  String pat = String("\"") + key + "\"";
  int k = s.indexOf(pat); if (k < 0) return false;
  int c = s.indexOf(':', k); if (c < 0) return false;
  // skip spaces
  while (c+1 < (int)s.length() && isspace((unsigned char)s[c+1])) c++;
  char* endp = nullptr;
  long v = strtol(s.c_str() + c + 1, &endp, 10);
  if (endp == s.c_str() + c + 1) return false;
  *out = v; return true;
}
static bool json_find_number_f(const String& s, const char* key, float* out){
  String pat = String("\"") + key + "\"";
  int k = s.indexOf(pat); if (k < 0) return false;
  int c = s.indexOf(':', k); if (c < 0) return false;
  while (c+1 < (int)s.length() && isspace((unsigned char)s[c+1])) c++;
  char* endp = nullptr;
  float v = strtof(s.c_str() + c + 1, &endp);
  if (endp == s.c_str() + c + 1) return false;
  *out = v; return true;
}

// ---- Restore from SD if present ----
static void sd_restore_on_boot(){
  if (!sd_ok) return;

  // 1) Setpoint
  String js;
  if (sd_read_text("/hrv/setpoint.json", js)) {
    float sp;
    if (json_find_number_f(js, "setpoint", &sp)) {
      // keep within limits
      sp = constrain(sp, 5.0f, 35.0f);
      if (fabsf(sp - setpoint_c) > 0.01f) {
        setpoint_c = sp;
        // persist to NVS so it sticks even without SD later
        prefs.putFloat(KEY_SETPOINT, setpoint_c);
      }
    }
  }

  // 2) Filter days (+ optional day anchor)
  js = "";
  if (sd_read_text("/hrv/filter.json", js)) {
    long days, lastday;
    bool got_days    = json_find_number(js, "filter_days", &days);
    bool got_lastday = json_find_number(js, "last_day",    &lastday);
    if (got_days) {
      // sanity range 0..2000
      days = (long)constrain((int)days, 0, 2000);
      hrv_days_remaining = (int)days;
      prefs.putInt(KEY_FILTER_DAYS, hrv_days_remaining);
    }
    if (got_lastday) {
      // accept only non-negative epoch-day anchors
      if (lastday >= 0) {
        filter_last_epoch_day = lastday;
        prefs.putLong(KEY_FILTER_LAST_DAY, filter_last_epoch_day);
      }
    }
  }
}

// -------- SD card helpers --------
static void sd_init() {
  pinMode(SD_CS, OUTPUT);
  digitalWrite(SD_CS, HIGH);                // deselect before begin
  // If other SPI devices share the bus, make sure their CS pins are HIGH as well.

  sd_ok = SD.begin(SD_CS, SPI, SD_FREQ);    // VSPI default (CLK=18, MOSI=23, MISO=19)
  if (sd_ok) {
    if (!SD.exists("/hrv")) SD.mkdir("/hrv");
  }
}

// Write /hrv/filter.json only if the value has changed.
// Also records the last epoch "day anchor" and a timestamp.
static void sd_sync_filter_days(const char* reason = nullptr) {
  static int last_written_days = INT32_MIN;   // sentinel so first call always writes
  if (!sd_ok) return;
  if (hrv_days_remaining == last_written_days) return;

  const char* path = "/hrv/filter.json";
  SD.remove(path);                            // overwrite, not append
  File f = SD.open(path, FILE_WRITE);
  if (!f) return;

  time_t now = time(nullptr);
  f.print("{\"filter_days\":");     f.print(hrv_days_remaining);
  f.print(",\"last_day\":");        f.print(filter_last_epoch_day);
  f.print(",\"ts\":");              f.print((long)(now > 0 ? now : 0));
  if (reason) { f.print(",\"reason\":\""); f.print(reason); f.print("\""); }
  f.println("}");
  f.close();
  last_written_days = hrv_days_remaining;
}

// ---- Setpoint + status SD logging state ----
static float    last_written_setpoint   = NAN;
static bool     sp_sd_dirty             = false;
static uint32_t sp_last_change_ms       = 0;
static long     last_status_hour_bucket = -1;

// Human-readable uptime "Xd Yh Zm Ws"
static String human_uptime(){
  uint64_t ms = (uint64_t)millis();
  uint64_t s  = ms / 1000ULL;
  uint64_t d  = s / 86400ULL; s %= 86400ULL;
  uint64_t h  = s / 3600ULL;  s %= 3600ULL;
  uint64_t m  = s / 60ULL;    s %= 60ULL;
  String out;
  if (d) out += String((unsigned long)d) + "d ";
  if (h) out += String((unsigned long)h) + "h ";
  if (m) out += String((unsigned long)m) + "m ";
  out += String((unsigned long)s) + "s";
  return out;
}

// Write current setpoint to SD (overwrites /hrv/setpoint.json)
static void sd_write_setpoint(const char* reason = nullptr){
  if (!sd_ok) return;
  const char* path = "/hrv/setpoint.json";
  SD.remove(path);
  File f = SD.open(path, FILE_WRITE);
  if (!f) return;
  time_t now = time(nullptr);
  f.print("{\"setpoint\":");         f.print(setpoint_c, 1);
  f.print(",\"ts\":");               f.print((long)(now > 0 ? now : 0));
  if (reason){ f.print(",\"reason\":\""); f.print(reason); f.print("\""); }
  f.println("}");
  f.close();
  last_written_setpoint = setpoint_c;
}

// Write hourly status snapshot (overwrites /hrv/status.json)
static void sd_write_status(const char* reason = nullptr){
  if (!sd_ok) return;
  const char* path = "/hrv/status.json";
  SD.remove(path);
  File f = SD.open(path, FILE_WRITE);
  if (!f) return;
  time_t now = time(nullptr);
  struct tm tmNow;
  char iso[24] = "";
  if (now > 0 && localtime_r(&now, &tmNow)) {
    strftime(iso, sizeof(iso), "%Y-%m-%d %H:%M:%S", &tmNow);
  }

  f.print("{\"ts\":");                f.print((long)(now > 0 ? now : 0));
  f.print(",\"datetime\":\"");        f.print(iso);                    f.print("\"");
  f.print(",\"uptime_s\":");          f.print((unsigned long)(millis()/1000UL));
  f.print(",\"uptime_human\":\"");    f.print(human_uptime());         f.print("\"");
  f.print(",\"setpoint\":");          f.print(setpoint_c, 1);
  f.print(",\"filter_days\":");       f.print(hrv_days_remaining);
  if (reason){ f.print(",\"reason\":\""); f.print(reason); f.print("\""); }
  f.println("}");
  f.close();
}

// Flush setpoint to SD after 30s of no further changes
static void service_setpoint_sd_flush(){
  if (!sp_sd_dirty) return;
  if (millis() - sp_last_change_ms < 30000UL) return;   // wait for 30s quiet period
  if (isnan(last_written_setpoint) || fabsf(setpoint_c - last_written_setpoint) > 0.01f){
    sd_write_setpoint("debounced");
  }
  sp_sd_dirty = false;
}

// Write status once per hour (on hour-bucket change)
static void service_status_hourly(){
  time_t now = time(nullptr);
  if (now <= 0) return;                     // no time yet
  long bucket = (long)(now / 3600L);
  if (bucket != last_status_hour_bucket){
    last_status_hour_bucket = bucket;
    sd_write_status("hourly");
  }
}

static String current_mode() {
  if (power_off)    return "Off";
  if (boost_active) return "Burnt Toast";
  if (target_percent <= MIN_TRICKLE + 2) return "Trickle";  // = 12 with your defaults
  if (last_house_temp != 255 && last_roof_temp != 255) {
    float err = setpoint_c - last_house_temp;
    if (fabsf(err) <= SP_TOL_C) return "Hold";
    float roof_delta = last_roof_temp - last_house_temp;
    bool heating = err > 0;
    bool helpful = (heating && roof_delta >  ROOF_HELP_DEADBAND) ||
                   (!heating && roof_delta < -ROOF_HELP_DEADBAND);
    if (helpful) return heating ? "Heating" : "Cooling";
  }
  return "Ventilate";
}

// -- Burnt Toast helpers
static inline int boost_remaining_s(){
  if (!boost_active) return 0;
  int32_t ms_left = (int32_t)(boost_end_ms - millis());
  return (ms_left > 0) ? (ms_left / 1000) : 0;
}
static int last_boost_pub_s = -1;


// Helper: go to Home if not already there
static inline void go_home_now() {
  // SquareLine usually provides _ui_screen_change()
  // If your project does not have it, uncomment the lv_scr_load_anim() fallback.
  if (lv_scr_act() != ui_Home_Screen) {
    _ui_screen_change(&ui_Home_Screen, LV_SCR_LOAD_ANIM_FADE_ON, 300, 0, &ui_Home_Screen_screen_init);
    // Fallback if you don't have _ui_screen_change:
    // lv_scr_load_anim(ui_Home_Screen, LV_SCR_LOAD_ANIM_FADE_ON, 300, 0, false);
  }
}

// ---- OTA (web upload) ----
static const char OTA_HTML[] PROGMEM = R"OTA(
<!doctype html><html><head><meta charset=utf-8><meta name=viewport content="width=device-width,initial-scale=1">
<title>HRV OTA</title>
<style>body{font-family:system-ui,Arial;margin:16px}</style>
</head><body>
<h3>HRV Keypad OTA Update</h3>
<form method="POST" action="/ota" enctype="multipart/form-data">
  <input type="file" name="update" required>
  <input type="submit" value="Upload & Flash">
</form>
<p>After a successful upload the device will reboot automatically.</p>
</body></html>
)OTA";

static void handle_ota_root(){
  web.send_P(200, "text/html", OTA_HTML);
}

static void handle_ota_upload(){
  HTTPUpload& up = web.upload();
  if (up.status == UPLOAD_FILE_START) {
    uint32_t maxSketchSpace = (ESP.getFreeSketchSpace() - 0x1000) & 0xFFFFF000;
    if (!Update.begin(maxSketchSpace)) {
    }
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (Update.write(up.buf, up.currentSize) != up.currentSize) {
    }
  } else if (up.status == UPLOAD_FILE_END) {
    if (!Update.end(true)) {
    }
  }
}

static void handle_ota_result(){
  if (Update.hasError()) web.send(200, "text/plain", "OTA FAILED");
  else                   web.send(200, "text/plain", "OK. Rebooting…");
  delay(500);
  ESP.restart();
}

// --- Reboot endpoint ---
static void handle_reboot() {
  // tell the UI ASAP
  web.send(200, "application/json", "{\"ok\":true,\"msg\":\"rebooting\"}");

  // optional: announce offline before restarting
  if (mqtt.connected()) {
    mqtt.publish(T_AVAIL, "offline", true);
    mqtt.disconnect();
  }

  // tiny pause so the HTTP response flushes
  delay(300);

  // optional: a little chirp so you know it's happening
  beep_now(80, 2200);

  // full software reset
  ESP.restart();
}


static const char INDEX_HTML[] PROGMEM = R"HTML(
<!doctype html><html><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1">
<title>HRV Keypad</title>
<style>
:root {
  --accent:#0078d7;
  --bg:#f7f9fb;
  --card:#fff;
  --text:#333;
}
body{font-family:system-ui,Arial;margin:0;padding:0;background:var(--bg);color:var(--text)}
header{background:var(--accent);color:#fff;padding:12px 16px}
h2{margin:0;font-size:20px}
main{padding:16px;max-width:600px;margin:auto}
.row{margin:10px 0}
.val{font-weight:600}
.card{background:var(--card);border-radius:10px;padding:14px 16px;
      box-shadow:0 2px 5px rgba(0,0,0,0.08);margin-bottom:16px}
fieldset{border:none;padding:0;margin:0}
legend{font-weight:bold;margin-bottom:6px;color:var(--accent)}
label{display:block;margin:6px 0 2px;font-size:14px}
input,button,select{font:inherit;padding:8px;border:1px solid #ccc;
  border-radius:6px;width:100%;box-sizing:border-box}
input[type=file]{border:none}
.btn{display:inline-block;background:var(--accent);color:#fff;border:none;
  padding:10px 16px;margin:4px 2px;border-radius:6px;cursor:pointer;
  transition:background 0.2s}
.btn:hover{background:#005a9e}
.btn:active{background:#004578}
.range{width:100%;-webkit-appearance:none;height:6px;border-radius:3px;
  background:#ddd;outline:none}
.range::-webkit-slider-thumb{-webkit-appearance:none;appearance:none;
  width:18px;height:18px;border-radius:50%;background:var(--accent);
  cursor:pointer}
.range::-moz-range-thumb{width:18px;height:18px;border-radius:50%;
  background:var(--accent);cursor:pointer;border:none}
.ok{color:#0a0}.bad{color:#c00}
small{color:#666}
summary{cursor:pointer;padding:6px 0;font-weight:bold;color:var(--accent)}
</style></head>
<body>
<header><h2>HRV Keypad</h2></header>
<main>
<div class="card">
  <div class=row>
    IP: <span id=ip class=val></span> | RSSI: <span id=rssi class=val></span>dBm
  </div>
  <div class=row>
    WiFi: <span id=wf class=val></span> | SSID: <span id=ssid class=val></span> | MAC: <span id=mac class=val></span>
  </div>
  <div class=row>Time: <span id=time class=val></span> | Mode: <span id=mode class=val></span></div>
  <div class=row>House: <span id=house class=val></span>°C | Hum: <span id=hum class=val></span>% | Roof: <span id=roof class=val></span>°C</div>
  <div class=row>Setpoint: <span id=setpoint class=val></span>°C</div>
  <div class=row>
    <input id=setpointRange class=range type=range min=5 max=35 step=1>
  </div>
  <div class=row>Fan Target: <span id=fanT class=val></span>% | Actual: <span id=fanA class=val></span>%</div>
  <div class=row>Filter: <span id=filter class=val></span> (<span id=filterPct></span>%)</div>
  <div class=row>
    <button class=btn id=powerBtn>Power</button>
    <button class=btn id=boostBtn>Burnt Toast</button> <small id=btinfo></small>
  </div>
  <div class=row>
    <input id=fanRange class=range type=range min=0 max=100 step=1>
  </div>
</div>

<details class="card">
  <summary>Timer Settings</summary>
  <fieldset>
    <legend>Durations</legend>
    <label>Burnt Toast duration</label>
    <select id="boostMin">
      <option value="5">5 min</option>
      <option value="10">10 min</option>
      <option value="30">30 min</option>
      <option value="60">1 hour</option>
      <option value="120">2 hours</option>
      <option value="240">4 hours</option>
    </select>

    <label>Manual override hold</label>
    <select id="holdMin">
      <option value="5">5 min</option>
      <option value="10">10 min</option>
      <option value="20">20 min</option>
      <option value="30">30 min</option>
      <option value="60">1 hour</option>
      <option value="120">2 hours</option>
    </select>
  </fieldset>
  <div class="row">
    <button class="btn" id="tmrSave">Save Timers</button>
    <span id="tmrMsg"></span>
  </div>
  <small>Changes affect new Boosts and new manual overrides.</small>
</details>

<details class="card">
  <summary>Sensor Overrides (optional)</summary>
  <fieldset>
    <legend>Incoming MQTT topics (numeric payloads)</legend>
    <label>House Temp topic</label>
    <input id="in_ht" placeholder="e.g. home/inside/temperature">
    <label>House Humidity topic</label>
    <input id="in_hh" placeholder="e.g. home/inside/humidity">
    <label>Roof Temp topic</label>
    <input id="in_rt" placeholder="e.g. roof/probe/temperature">
    <label>Roof Humidity topic</label>
    <input id="in_rh" placeholder="(optional)">
  </fieldset>
  <div class="row">
    <button class="btn" id="ovrSave">Save Overrides</button>
    <span id="ovrMsg"></span>
  </div>
  <small>Leave any field blank to disable that override. Values are mirrored to the standard state topics.</small>
</details>

<details class="card">
  <summary>MQTT Settings</summary>
  <fieldset>
    <legend>Broker</legend>
    <label>Host/IP</label><input id=mqtthost placeholder="host">
    <label>Port</label><input id=mqttport type=number min=1 max=65535 placeholder="1883">
  </fieldset>
  <fieldset>
    <legend>Auth</legend>
    <label>User</label><input id=mqttuser placeholder="user">
    <label>Password</label><input id=mqttpass type=password placeholder="password">
  </fieldset>
  <div class=row>
    <button class=btn id=mqttSave>Save & Reconnect</button>
    <span id=mqttMsg></span>
  </div>
</details>

<details class="card">
  <summary>Wi-Fi Settings</summary>
  <fieldset>
    <legend>Station</legend>
    <label>SSID</label><input id=wfssid placeholder="Wi-Fi SSID">
    <label>Password</label><input id=wfpw type=password placeholder="Wi-Fi password">
  </fieldset>
  <div class=row>
    <button class=btn id=wfSave>Save & Reconnect</button>
    <span id=wfMsg></span>
  </div>
  <small>If connection fails, device will fall back to AP "<b>HRV-Keypad</b>"</small>
</details>

<details class="card">
  <summary>Firmware Update (OTA)</summary>
  <fieldset>
    <legend>Upload .bin</legend>
    <form method="POST" action="/ota" enctype="multipart/form-data" onsubmit="setTimeout(()=>location.reload(),5000)">
      <input type="file" name="update" required>
      <button class="btn" type="submit">Upload & Flash</button>
    </form>
    <small>After upload the device will reboot automatically.</small>
  </fieldset>
  <div class=row><a class="btn" href="/ota">Open full OTA page</a></div>
</details>

<details class="card">
  <summary>Maintenance</summary>
  <div class="row">
    <button class="btn" id="rebootBtn">Reboot device</button>
    <span id="rbMsg"></span>
  </div>
  <small>Performs a full software restart (same as power cycling the ESP).</small>
</details>

</main>

<script>
async function q(p){return fetch(p).then(r=>r.json())}
function g(id){return document.getElementById(id)}

async function loadMQTT(){
  try{
    const m=await q('/mqtt');
    g('mqtthost').value=m.host||'';
    g('mqttport').value=m.port||'1883';
    g('mqttuser').value=m.user||'';
    g('mqttpass').value=m.pass||'';
  }catch(e){}
}

async function loadWiFi(){
  try{
    const w=await q('/wifi');
    g('wfssid').value=w.ssid||'';
    g('wfpw').value=w.pass||'';
  }catch(e){}
}

async function saveMQTT(){
  const host=encodeURIComponent(g('mqtthost').value.trim());
  const port=encodeURIComponent(g('mqttport').value.trim());
  const user=encodeURIComponent(g('mqttuser').value.trim());
  const pass=encodeURIComponent(g('mqttpass').value);
  try{
    const r=await q(`/mqtt?host=${host}&port=${port}&user=${user}&pass=${pass}`);
    g('mqttMsg').textContent=r.ok?'Saved. Reconnecting…':'Failed';
    setTimeout(()=>g('mqttMsg').textContent='',2000);
  }catch(e){
    g('mqttMsg').textContent='Error';
  }
}

async function saveWiFi(){
  const ssid=encodeURIComponent(g('wfssid').value.trim());
  const pass=encodeURIComponent(g('wfpw').value);
  try{
    const r=await q(`/wifi?ssid=${ssid}&pass=${pass}`);
    g('wfMsg').textContent=r.ok?'Saved. Reconnecting…':'Failed';
    setTimeout(()=>g('wfMsg').textContent='',2500);
  }catch(e){
    g('wfMsg').textContent='Error';
  }
}

g('mqttSave').onclick=saveMQTT;
g('wfSave').onclick=saveWiFi;

async function loadOverrides(){
  try{
    const o = await q('/mqtt_overrides');
    g('in_ht').value = o.in_ht || '';
    g('in_hh').value = o.in_hh || '';
    g('in_rt').value = o.in_rt || '';
    g('in_rh').value = o.in_rh || '';
  }catch(e){}
}

async function saveOverrides(){
  const in_ht = encodeURIComponent(g('in_ht').value.trim());
  const in_hh = encodeURIComponent(g('in_hh').value.trim());
  const in_rt = encodeURIComponent(g('in_rt').value.trim());
  const in_rh = encodeURIComponent(g('in_rh').value.trim());
  try{
    const r = await q(`/mqtt_overrides?in_ht=${in_ht}&in_hh=${in_hh}&in_rt=${in_rt}&in_rh=${in_rh}`);
    g('ovrMsg').textContent = r.ok ? 'Saved. Re-subscribing…' : 'Failed';
    setTimeout(()=>g('ovrMsg').textContent='',2500);
  }catch(e){
    g('ovrMsg').textContent='Error';
  }
}
g('ovrSave').onclick = saveOverrides;

// call at startup
loadMQTT();
loadWiFi();
loadOverrides();
loadTimers();

async function loadTimers(){
  try{
    const t = await q('/timers');
    if (t && typeof t.boost_min !== 'undefined') {
      g('boostMin').value = String(t.boost_min);
    }
    if (t && typeof t.hold_min !== 'undefined') {
      g('holdMin').value = String(t.hold_min);
    }
  }catch(e){}
}

async function saveTimers(){
  const bm = encodeURIComponent(g('boostMin').value);
  const hm = encodeURIComponent(g('holdMin').value);
  try{
    const r = await q(`/timers?boost_min=${bm}&hold_min=${hm}`);
    g('tmrMsg').textContent = r.ok ? 'Saved.' : 'Failed';
    setTimeout(()=>g('tmrMsg').textContent='',2000);
  }catch(e){
    g('tmrMsg').textContent='Error';
  }
}
g('tmrSave').onclick = saveTimers;

async function doReboot(){
  if(!confirm("Reboot the device now?")) return;
  g('rbMsg').textContent = 'Rebooting…';
  try{
    const r = await fetch('/reboot', {method:'POST'});
    if (r.ok){
      g('rbMsg').textContent = 'Rebooting… (page will become unreachable briefly)';
      setTimeout(()=>{
        const iv = setInterval(()=>location.reload(), 5000);
        setTimeout(()=>clearInterval(iv), 60000);
      }, 1000);
    }else{
      g('rbMsg').textContent = 'Failed to trigger reboot';
    }
  }catch(e){
    g('rbMsg').textContent = 'Rebooting…';
  }
}
g('rebootBtn').onclick = doReboot;

async function tick(){
  try{
    const s=await q('/status');

    g('ip').textContent=s.ip;
    g('rssi').textContent=s.rssi;
    g('wf').textContent=s.wifi_mode;
    g('ssid').textContent=s.ssid||'';
    g('mac').textContent=s.mac||'';

    g('time').textContent=s.time;
    g('mode').textContent=s.mode;

    g('house').textContent=(s.house===null?'--':s.house.toFixed(1));
    g('hum').textContent=(s.hum===null?'--':s.hum.toFixed(1));
    g('roof').textContent=(s.roof===null?'--':s.roof.toFixed(1));
    g('setpoint').textContent=(s.setpoint===null?'--':s.setpoint.toFixed(1));

    g('fanT').textContent=s.fan_target;
    g('fanA').textContent=s.fan_actual;

    g('powerBtn').textContent = s.power_off ? 'Turn Power On' : 'Turn Power Off';
    g('powerBtn').style.background = s.power_off ? '#c62828' : '#2e7d32';

    g('filter').textContent=s.filter_text;
    g('filter').className=s.filter_text=='REPLACE'?'val bad':'val ok';
    g('filterPct').textContent=s.filter_pct;

    const fr=g('fanRange');
    fr.disabled=s.slider_disabled;
    if(!fr.dragging) fr.value=s.fan_target;

    const sr=g('setpointRange');
    sr.disabled=s.slider_disabled;
    if(!sr.dragging) sr.value=Math.round(s.setpoint);

    const br=s.boost_remaining_s||0,bt=s.boost_total_s||300;
    if(s.boost && br>0){
      const m=Math.floor(br/60),sec=br%60;
      g('boostBtn').textContent=`Burnt Toast (${m}:${sec<10?'0':''}${sec})`;
      g('btinfo').textContent=` ${Math.round(100*br/bt)}% left`;
      g('boostBtn').style.background = '#ef6c00';
    }else{
      g('boostBtn').textContent=s.boost?'Burnt Toast (ON)':'Burnt Toast (OFF)';
      g('btinfo').textContent='';
      g('boostBtn').style.background = s.power_off ? '#9e9e9e' : '#1976d2';
    }

    g('boostBtn').disabled=s.power_off;
  }catch(e){}
}

g('powerBtn').onclick=()=>q('/api/power?toggle=1');
g('boostBtn').onclick=()=>q('/api/boost?toggle=1');

const fr=g('fanRange');
fr.oninput =()=>{
  fr.dragging=true;
  g('fanT').textContent=fr.value;
};
fr.onchange=()=>{
  fetch('/api/setfan?val='+fr.value);
  fr.dragging=false;
};

const sr=g('setpointRange');
sr.oninput =()=>{
  sr.dragging=true;
  g('setpoint').textContent=sr.value;
};
sr.onchange=()=>{
  fetch('/api/setpoint?c='+sr.value);
  sr.dragging=false;
};

setInterval(tick,1000);
tick();
</script>
</body></html>
)HTML";


/***********************
 *  UI helpers
 ***********************/
static void ui_set_label_text(lv_obj_t* lbl, const String& s){
  if (!lbl) return; static char buf[64]; s.toCharArray(buf,sizeof(buf)); lv_label_set_text(lbl, buf);
}
static void set_filter_text_by_pct(int lifePct){
  if (ui_Filter_Life_Value) ui_set_label_text(ui_Filter_Life_Value, (lifePct<=0) ? "REPLACE" : "OK");
}
static void set_slider_enabled(bool en){
  if (!ui_Fan_Speed_Slider) return;
  if (en) lv_obj_clear_state(ui_Fan_Speed_Slider, LV_STATE_DISABLED);
  else    lv_obj_add_state(ui_Fan_Speed_Slider,  LV_STATE_DISABLED);
}
static void set_boost_button_enabled(bool en){
  if (!ui_Burnt_Toast) return;
  if (en) lv_obj_clear_state(ui_Burnt_Toast, LV_STATE_DISABLED);
  else    lv_obj_add_state(ui_Burnt_Toast,  LV_STATE_DISABLED);
}
static void set_setpoint_enabled(bool en){
#ifdef UI_HAS_SETPOINT
  if (ui_Setpoint_Slider){
    if (en) lv_obj_clear_state(ui_Setpoint_Slider, LV_STATE_DISABLED);
    else    lv_obj_add_state(ui_Setpoint_Slider,  LV_STATE_DISABLED);
  }
#endif
}
static void reflect_power_button_state() {
  if (!ui_Power) return;

  // CHECKED = OFF (red)
  if (power_off) {
    lv_obj_add_state(ui_Power, LV_STATE_CHECKED);
  } else {
    lv_obj_clear_state(ui_Power, LV_STATE_CHECKED);
  }
}

static void reflect_setpoint_ui(){
#ifdef UI_HAS_SETPOINT
  if (ui_Setpoint_Value) {
    ui_set_label_text(ui_Setpoint_Value, String(setpoint_c, 0)); // integer °C
  }
  if (ui_Setpoint_Slider) {
    int v = (int)lroundf(setpoint_c);  // slider is whole °C (10..34)
    v = constrain(
          v,
          lv_slider_get_min_value(ui_Setpoint_Slider),
          lv_slider_get_max_value(ui_Setpoint_Slider)
        );
    sp_prog = true;
    lv_slider_set_value(ui_Setpoint_Slider, v, LV_ANIM_OFF);
    sp_prog = false;
  }
#endif
}

static void reflect_fan_percent_on_ui(int p){
  if (ui_reflect_blocked()) return;
  if (ui_Fan_Speed_Slider) {
    int cur = lv_slider_get_value(ui_Fan_Speed_Slider);
    if (abs(cur - p) >= 2) { // hysteresis
      ui_prog = true;
      lv_slider_set_value(ui_Fan_Speed_Slider, p, LV_ANIM_OFF);
      ui_prog = false;
    }
  }
  if (ui_Fan_Speed_Value) ui_set_label_text(ui_Fan_Speed_Value, String(p));
}

static void reflect_off_ui_state() {
  reflect_fan_percent_on_ui(0);
  if (ui_Fan_Speed_Value) ui_set_label_text(ui_Fan_Speed_Value, "0");
}

// ---------- Roof/House temperature icon logic ----------
static inline bool temps_known() {
  return last_house_temp != 255 && last_roof_temp != 255;
}

static inline bool fan_is_on() {
  // Prefer actual fan if known, else target
  int f = (last_fan_speed == 255) ? target_percent : last_fan_speed;
  return !power_off && f > 0;
}



// Works for both lv_img and generic objects (sets both styles; harmless)
static inline void set_any_opa(lv_obj_t* obj, uint8_t opa) {
  if (!obj) return;
  lv_obj_set_style_img_opa(obj, opa, LV_PART_MAIN); // lv_img
  lv_obj_set_style_opa(obj,     opa, LV_PART_MAIN); // generic
}

// --- Pulse animation helpers (LVGL v8) -------------------------------
static void set_obj_opa_cb(void* obj, int32_t v) {
  // Touch both image and generic opacity so it works for lv_img or lv_obj
  lv_obj_set_style_img_opa((lv_obj_t*)obj, (lv_opa_t)v, LV_PART_MAIN | LV_STATE_DEFAULT);
  lv_obj_set_style_opa    ((lv_obj_t*)obj, (lv_opa_t)v, LV_PART_MAIN | LV_STATE_DEFAULT);
}

// Start a gentle min→max→min loop forever
static void pulse_start(lv_obj_t* obj,
                        uint16_t fade_ms = 1200,
                        uint16_t hold_ms = 150,
                        uint8_t  min_opa = 70,
                        uint8_t  max_opa = 255)
{
  if (!obj) return;
  lv_anim_del(obj, set_obj_opa_cb);               // clear prior opacity anim
  lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);

  lv_anim_t a; lv_anim_init(&a);
  lv_anim_set_var(&a, obj);
  lv_anim_set_values(&a, min_opa, max_opa);
  lv_anim_set_time(&a, fade_ms);
  lv_anim_set_playback_time(&a, fade_ms);
  lv_anim_set_repeat_delay(&a, hold_ms);
  lv_anim_set_playback_delay(&a, hold_ms);
  lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
  lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
  lv_anim_set_exec_cb(&a, set_obj_opa_cb);
  lv_anim_start(&a);
}

// Stop pulsing; choose final opacity and whether to hide if 0
static void pulse_stop(lv_obj_t* obj, uint8_t final_opa = 0, bool hide_when_zero = true) {
  if (!obj) return;
  lv_anim_del(obj, set_obj_opa_cb);
  lv_obj_set_style_img_opa(obj, final_opa, LV_PART_MAIN | LV_STATE_DEFAULT);
  lv_obj_set_style_opa    (obj, final_opa, LV_PART_MAIN | LV_STATE_DEFAULT);
  if (hide_when_zero && final_opa == 0) lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
  else                                  lv_obj_clear_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

// Return true if an opacity animation for this object is already running
static bool pulse_is_running(lv_obj_t* obj) {
  return lv_anim_get(obj, set_obj_opa_cb) != NULL;   // LVGL v8
}

// Start the pulse only if it's not already running
static void pulse_ensure(lv_obj_t* obj,
                         uint16_t fade_ms,
                         uint16_t hold_ms,
                         uint8_t  min_opa,
                         uint8_t  max_opa) {
  if (!obj) return;
  if (!pulse_is_running(obj)) {
    pulse_start(obj, fade_ms, hold_ms, min_opa, max_opa);
  }
}


// 1) Indicators that show ONLY when the fan is ON
static void update_roof_air_icons() {
  uint8_t warm = 0, cold = 0;

  if (fan_is_on() && temps_known()) {
    float d = last_roof_temp - last_house_temp; // + = roof hotter
    if      (d >  ROOF_HELP_DEADBAND) { warm = 100; cold = 0;   }
    else if (d < -ROOF_HELP_DEADBAND) { warm = 0;   cold = 100; }
    // else inside deadband -> both hidden
  }

  // Warm arrow
  if (warm)
    pulse_ensure(ui_Warm_Air_From_Roof_Icon_Indicator, /*fade_ms*/1400, /*hold_ms*/150, /*min*/5, /*max*/255);
  else
    pulse_stop (ui_Warm_Air_From_Roof_Icon_Indicator, /*final*/0, true);

  // Cold arrow
  if (cold)
    pulse_ensure(ui_Cold_Air_From_Roof_Icon_Indicator, /*fade_ms*/1400, /*hold_ms*/150, /*min*/5, /*max*/255);
  else
    pulse_stop (ui_Cold_Air_From_Roof_Icon_Indicator, /*final*/0, true);
}

// 2) Always-on temp icons (show regardless of fan)
// - Sun when roof is hotter than house
// - Cold when roof is colder than house
static void update_simple_temp_icons() {
  uint8_t sun = 0, cold = 0;

  if (temps_known()) {
    float d = last_roof_temp - last_house_temp;
    if      (d >  ROOF_HELP_DEADBAND) { sun = 255; cold = 0;   }
    else if (d < -ROOF_HELP_DEADBAND) { sun = 0;   cold = 255; }
    // else deadband -> both hidden
  }

  set_any_opa(ui_Sun_Icon, sun);
  set_any_opa(ui_Cold_Icon, cold);
}

// One call to rule them all
static void update_all_icons() {
  update_roof_air_icons();
  update_simple_temp_icons();
}


// ===== Reboot info flash helpers (tap shows text for 5s) =====
static lv_timer_t* rb_info_timer = nullptr;

static void rb_info_hide_cb(lv_timer_t* /*t*/) {
  if (ui_Reboot_Info_Text) set_any_opa(ui_Reboot_Info_Text, 0);   // hide again
}

static void show_reboot_info_for(uint32_t ms) {
  if (!ui_Reboot_Info_Text) return;
  set_any_opa(ui_Reboot_Info_Text, 255); // show now
  if (rb_info_timer) { lv_timer_del(rb_info_timer); rb_info_timer = nullptr; }
  rb_info_timer = lv_timer_create(rb_info_hide_cb, ms, nullptr);
  rb_info_timer->repeat_count = 1;       // fire once then auto-delete
}


// --- Info screen updater (IP, MAC, MQTT broker & status, filter life) ---
static inline void set_text_color(lv_obj_t* lbl, uint32_t rgb) {
  if (lbl) lv_obj_set_style_text_color(lbl, lv_color_hex(rgb), LV_PART_MAIN);
}

static bool broker_reachable(const char* host, uint16_t port) {
  IPAddress ip;
  // Fast DNS check (don’t block long if the name is bad)
  if (!WiFi.hostByName(host, ip)) return false;     // ~quick, returns false fast on failure

  WiFiClient probe;
  probe.setTimeout(200);                             // 200 ms TCP dial budget
  bool ok = probe.connect(ip, port);
  probe.stop();
  return ok;
}



static void update_info_labels() {
  // IP & MAC (works in STA or AP fallback)
  IPAddress ip = WiFi.isConnected() ? WiFi.localIP() : WiFi.softAPIP();
  String mac   = WiFi.isConnected() ? WiFi.macAddress() : WiFi.softAPmacAddress();
  if (ui_IP_Address_Value)       ui_set_label_text(ui_IP_Address_Value, ip.toString());
  if (ui_Mac_Status_Value)       ui_set_label_text(ui_Mac_Status_Value, mac);

  // MQTT broker (host:port) and connection status
  String broker = (mqtt_host.length() ? mqtt_host : String("—")) + ":" + String(mqtt_port);
  if (ui_MQTT_IP_Status_Value)   ui_set_label_text(ui_MQTT_IP_Status_Value, broker);

  const bool m_ok = mqtt.connected();
  if (ui_MQTT_Conection_Status_Value)
    ui_set_label_text(ui_MQTT_Conection_Status_Value, m_ok ? "Connected" : "Disconnected");
  set_text_color(ui_MQTT_Conection_Status_Value, m_ok ? 0x24C13B : 0xE74C3C);

  // Filter life (days + %)
  int lifePct = (int)lround(hrv_days_remaining * 100.0 / 730.0);
  if (ui_Filter_Life_Text_Value)    ui_set_label_text(ui_Filter_Life_Text_Value, String(hrv_days_remaining) + " days");
  if (ui_Filter_Life_Percent_Value) ui_set_label_text(ui_Filter_Life_Percent_Value, String(lifePct) + "%");

  // Uptime label (e.g., "3d 2h 14m 08s")
  if (ui_Up_Time_Text_Value) {
    ui_set_label_text(ui_Up_Time_Text_Value, human_uptime());
  }
}

static void publish_filter_life_now() {
  int pct = (int)lround(hrv_days_remaining * 100.0 / 730.0);
  set_filter_text_by_pct(pct);
  if (mqtt.connected()) {
    mqtt.publish(T_FILTER_DAYS,   String(hrv_days_remaining).c_str(), true);
    mqtt.publish(T_FILTER_LIFE,   String(pct).c_str(),               true);
    mqtt.publish(T_FILTER_NEEDED, (pct <= 0 ? "ON" : "OFF"),         true);
  }
}  

/***********************
 *  DISPLAY / TOUCH
 ***********************/
static void my_disp_flush(lv_disp_drv_t *disp, const lv_area_t *area, lv_color_t *color_p){
  const int32_t w = (area->x2 - area->x1 + 1);
  const int32_t h = (area->y2 - area->y1 + 1);
  tft.startWrite();
  tft.setAddrWindow(area->x1, area->y1, w, h);
#if LV_COLOR_16_SWAP
  tft.pushColors((uint16_t*)&color_p->full, w*h, false);
#else
  tft.pushColors((uint16_t*)&color_p->full, w*h, true);
#endif
  tft.endWrite();
  lv_disp_flush_ready(disp);
}
static void mapToScreen(int32_t rx,int32_t ry,int16_t &sx,int16_t &sy){
  int16_t x0 = FLIP_X ? rxMax : rxMin;
  int16_t x1 = FLIP_X ? rxMin : rxMax;
  int16_t y0 = FLIP_Y ? ryMax : ryMin;
  int16_t y1 = FLIP_Y ? ryMin : ryMax;
  sx = map(rx, x0, x1, 0, SCREEN_W - 1);
  sy = map(ry, y0, y1, 0, SCREEN_H - 1);
}
static void my_touch_read(lv_indev_drv_t * indev, lv_indev_data_t * data){
  static bool last_down = false;

  bool down = ts.touched();
  if (!down) {
    data->state = LV_INDEV_STATE_REL;
    // Count a release as activity too (optional, harmless)
    if (last_down) last_ui_touch_ms = millis();
    last_down = false;
    return;
  }

  TS_Point p = ts.getPoint();
  int16_t sx, sy; mapToScreen(p.x, p.y, sx, sy);
  data->state = LV_INDEV_STATE_PR;
  data->point.x = sx; 
  data->point.y = sy;

  // Mark activity on every press sample
  last_ui_touch_ms = millis();
  last_down = true;
}




static void reboot_now(const char* why = "ui-button"){
  // tell HA first (optional, nice to have)
  if (mqtt.connected()) {
    mqtt.publish(T_AVAIL, "offline", true);
    mqtt.disconnect();
  }
  // quick chirp so you know it took
  beep_now(80, 2200);
  delay(250);              // let HTTP/MQTT flush
  ESP.restart();           // full software restart
}

// Touchscreen "Reboot" button callback
// - Tap (CLICKED): show info text for 5 seconds (no reboot)
// - Long press: reboot
static void on_reboot_button_cb(lv_event_t* e){
  lv_event_code_t code = lv_event_get_code(e);

  if (code == LV_EVENT_CLICKED) {
    show_reboot_info_for(5000);   // show text for 5s
    beep_edge();                  // light tap beep
    return;
  }

  if (code == LV_EVENT_LONG_PRESSED) {
    // reboot_now() already chirps via beep_now()
    reboot_now("ui-longpress");
    return;
  }
}

// Beep on every button click (does nothing on long-press, value change, etc.)
static void on_click_beep(lv_event_t* e) {
  if (lv_event_get_code(e) == LV_EVENT_CLICKED) {
    beep_edge();   // uses your cooldown; stays quiet during Boost
  }
}

/***********************
 *  HRV BUS helpers
 ***********************/
static void send_frame(const uint8_t* body, size_t n){
  uint32_t gap = millis() - last_tx_ms; if (gap < 140) delay(140 - gap);
  uint8_t sum = 0; for (size_t i=0;i<n;i++) sum -= body[i];
  HRV.write(0x7E); HRV.write(body, n); HRV.write(sum); HRV.write(0x7E); HRV.flush();
  last_tx_ms = millis();
}
static void send2(uint8_t b1,uint8_t b2){ uint8_t b[]={b1,b2}; send_frame(b,sizeof(b)); }
static void send4(uint8_t b1,uint8_t b2,uint8_t b3,uint8_t b4){ uint8_t b[]={b1,b2,b3,b4}; send_frame(b,sizeof(b)); }
static void send6(uint8_t b1,uint8_t b2,uint8_t b3,uint8_t b4,uint8_t b5,uint8_t b6){ uint8_t b[]={b1,b2,b3,b4,b5,b6}; send_frame(b,sizeof(b)); }

static void send_fan_now(int p){
  p = constrain(p, 0, 100);
  uint8_t code = (p<=30) ? 0x4E : (p<=75 ? 0x4F : 0x50);
  uint8_t body[] = {0x31,0x01,code,(uint8_t)p,0x1E,0x84,0xF0};
  send_frame(body,sizeof(body));
  last_sent_ms = millis(); ts_fan = last_sent_ms;
  reflect_fan_percent_on_ui(p);
  // PUBLISH: non-retained to avoid echo on restart
  if (mqtt.connected()) mqtt.publish(T_FAN_PERCENT, String(p).c_str(), false);
}

static void send_fan_quiet(int p){
  p = constrain(p, 0, 100);
  uint8_t code = (p<=30) ? 0x4E : (p<=75 ? 0x4F : 0x50);
  uint8_t body[] = {0x31,0x01,code,(uint8_t)p,0x1E,0x84,0xF0};
  send_frame(body,sizeof(body));
  last_sent_ms = millis();
  ts_fan = last_sent_ms;
  // No UI reflect, no MQTT publish
}

/***********************
 *  HRV handshake
 ***********************/
static void boot_handshake(){
  send4(0x36,0x00,0x00,0x00); delay(200);
  send4(0x36,0x00,0x00,0x00); delay(200);
  send4(0x36,0x00,0x00,0x00); delay(200);
  send4(0x36,0x00,0x00,0x00); delay(250);
  send6(0x37,0x01,0x6A,0x00,0x1E,0x84); delay(180);
  send2(0x34,0xE3); delay(120);
  send2(0x33,0xC3); delay(120);
  send2(0x43,0xC3); delay(120);
  send2(0x35,0x83);
}

/********** UART frame parser + roof probe **********/
static bool got_roof_once = false;
static uint32_t last_probe_ms = 0;

static void process_uart(){
  static std::vector<uint8_t> frame;

  while (HRV.available()) {
    uint8_t b = HRV.read();

    // Frame start
    if (frame.empty()) {
      if (b == 0x7E) frame.push_back(b);
      continue;
    }

    frame.push_back(b);

    // Frame end
    if (b == 0x7E && frame.size() >= 7) {
      size_t cks = frame.size() - 2;
      int sum = 0;
      for (size_t i = 1; i < cks; ++i) sum -= frame[i];
      bool ok = ((uint8_t)(sum & 0xFF) == frame[cks]);

      if (ok) {
        last_rx_any_ms = millis();
        uint8_t t = frame[1];

        // 0x31: House temp + actual fan %
        if (t == 0x31 && frame.size() == 10) {
          uint16_t raw = (frame[2] << 8) | frame[3];
          float tmpc = raw * 0.0625f;

          // House temperature from HRV UART (guard against fresh MQTT override)
          if (tmpc >= 0 && tmpc <= 45) {
            bool prefer_override = override_fresh(mqtt_in_house_temp_topic, ts_in_house_temp_ms);

            // Accept UART house temp if:
            //  - there isn't a fresh override, AND
            //  - SHT31 is missing OR SHT31 hasn't produced its first value yet
            if (!prefer_override && (!sht_ok || !got_sht_once)) {
              last_house_temp = roundf(tmpc * 10) / 10.0f;
              ts_house = millis();
              if (ui_House_Temp_Value) ui_set_label_text(ui_House_Temp_Value, String(last_house_temp, 1));
              if (mqtt.connected())    mqtt.publish(T_HOUSE_TEMP, String(last_house_temp, 1).c_str(), true);
            }
          }


          // Actual fan % (always safe to take)
          int fan = frame[4];
          if (fan >= 0 && fan <= 100) {
            last_fan_speed = fan;
            ts_fan = millis();
          }

        // 0x30: Roof temp
        } else if (t == 0x30 && frame.size() == 7) {
          uint16_t raw = (frame[2] << 8) | frame[3];
          float tmpc = raw * 0.0625f;

          if (tmpc >= 0 && tmpc <= 45) {
            bool prefer_override = override_fresh(mqtt_in_roof_temp_topic, ts_in_roof_temp_ms);

            // Only update from UART if no fresh MQTT override is present
            if (!prefer_override) {
              last_roof_temp = roundf(tmpc * 10) / 10.0f;
              ts_roof = millis();
              got_roof_once = true;
              if (ui_Roof_Temp_Value) ui_set_label_text(ui_Roof_Temp_Value, String(last_roof_temp, 1));
              if (mqtt.connected())    mqtt.publish(T_ROOF_TEMP, String(last_roof_temp, 1).c_str(), true);
            } else {
              got_roof_once = true; // still mark that we’ve seen roof frames
            }
          }

        }
      }

      frame.clear();
    }

    if (frame.size() > 24) frame.clear();
  }
}


/***********************
 *  Auto control task
 ***********************/
static void auto_control_task(bool force_send=false){
  if (power_off || boost_active) return;

  // Manual override active?
  if (!auto_mode){
    if ((int32_t)(millis() - manual_hold_until_ms) < 0) return; // still manual
    auto_mode = true; // timeout -> back to auto
    prefs.putBool(KEY_AUTO_MODE, auto_mode);
  }

  // AUTO fallback when temps unknown -> 30%
  if (last_house_temp==255 || last_roof_temp==255){
    int p = UNKNOWN_FAN_FALLBACK; // 30%
    if (!force_send && abs(p - target_percent) < 2 && abs(p - last_auto_percent) < 2) return;
    last_auto_percent = p;
    target_percent = p;
    prefs.putInt(KEY_TARGET_PCT, target_percent);
    if (p > 0) {
      last_nonzero_percent = p;
      prefs.putInt(KEY_LAST_NONZERO, last_nonzero_percent);
    }
  // Build a one-line debug summary
  {
    float err = setpoint_c - last_house_temp;
    float roof_delta = last_roof_temp - last_house_temp;
    bool heating = (err > 0);
    bool helpful = (heating && roof_delta >  ROOF_HELP_DEADBAND) ||
                   (!heating && roof_delta < -ROOF_HELP_DEADBAND);

    last_ctrl_debug =
      String("auto: set=") + String(setpoint_c,1) +
      " house=" + (last_house_temp==255 ? String("unk") : String(last_house_temp,1)) +
      " roof="  + (last_roof_temp==255  ? String("unk") : String(last_roof_temp,1)) +
      " err="   + String(err,1) +
      " rΔ="    + String(roof_delta,1) +
      " helpful=" + (helpful?"Y":"N") +
      " -> " + String(p) + "%";

    if (mqtt.connected()) mqtt.publish(T_CTRL_DEBUG, last_ctrl_debug.c_str(), true);
}

    send_fan_now(p);
    return;
  }
  float err = setpoint_c - last_house_temp;          // + => want warmer
  float abs_err = fabsf(err);
  float roof_delta = last_roof_temp - last_house_temp; // + => roof warmer
  int p = MIN_TRICKLE;
  if (abs_err <= SP_TOL_C) {
    p = MIN_TRICKLE;
  } else {
    bool heating = (err > 0);
    bool helpful = (heating && roof_delta >  ROOF_HELP_DEADBAND) ||
                   (!heating && roof_delta < -ROOF_HELP_DEADBAND);
    if (!helpful) {
      p = MIN_TRICKLE;
    } else {
      float mag = fabsf(roof_delta) - ROOF_HELP_DEADBAND;
      float raw = MIN_HELP_SPEED + GAIN_PCT_PER_C * mag;
      if (abs_err < 1.0f) raw = fminf(raw, (float)NEAR_SP_MAX);
      p = constrain((int)roundf(raw), MIN_TRICKLE, 100);
    }
  }
  if (!force_send && abs(p - target_percent) < 2 && abs(p - last_auto_percent) < 2) return;
  last_auto_percent = p;
  target_percent = p;
  prefs.putInt(KEY_TARGET_PCT, target_percent);
  if (p > 0) {
    last_nonzero_percent = p;
    prefs.putInt(KEY_LAST_NONZERO, last_nonzero_percent);
  }
  send_fan_now(p);
}

/***********************
 *  MQTT
 ***********************/
static void mqtt_callback(char* topic, byte* payload, unsigned int len){
  String t(topic); String x; x.reserve(len); for (unsigned int i=0;i<len;i++) x+=(char)payload[i];
  x.trim();


// ---------- OPTIONAL SENSOR OVERRIDES ----------
// If an override topic is configured and matches, parse numeric payload and mirror to your normal state topics.
// This does not disable SHT31/HRV bus — latest data wins.

if (mqtt_in_house_temp_topic.length() && t == mqtt_in_house_temp_topic) {
  float v = x.toFloat();
  if (v > -50 && v < 80) {
    last_house_temp = roundf(v * 10) / 10.0f;
    ts_house = millis();
    ts_in_house_temp_ms = millis();          // <--- NEW
    if (ui_House_Temp_Value) ui_set_label_text(ui_House_Temp_Value, String(last_house_temp,1));
    if (mqtt.connected())    mqtt.publish(T_HOUSE_TEMP, String(last_house_temp,1).c_str(), true);
  }
  return;
}



if (mqtt_in_roof_temp_topic.length() && t == mqtt_in_roof_temp_topic) {
  float v = x.toFloat();
  if (v > -50 && v < 80) {
    last_roof_temp = roundf(v * 10) / 10.0f;
    ts_roof = millis();
    ts_in_roof_temp_ms = millis();           // <--- NEW
    if (ui_Roof_Temp_Value) ui_set_label_text(ui_Roof_Temp_Value, String(last_roof_temp,1));
    if (mqtt.connected())    mqtt.publish(T_ROOF_TEMP, String(last_roof_temp,1).c_str(), true);
  }
  return;
}

if (mqtt_in_house_hum_topic.length() && t == mqtt_in_house_hum_topic) {
  float v = x.toFloat();
  if (v >= 0 && v <= 100) {
    last_house_hum = roundf(v * 10) / 10.0f;
    ts_in_house_hum_ms = millis();
    ts_house_hum = millis();  // <-- add this
    if (ui_House_Humidity_Value) ui_set_label_text(ui_House_Humidity_Value, String(last_house_hum,1));
    if (mqtt.connected())        mqtt.publish(T_HOUSE_HUM, String(last_house_hum,1).c_str(), true);
  }
  return;
}
if (mqtt_in_roof_hum_topic.length() && t == mqtt_in_roof_hum_topic) {
  float v = x.toFloat();
  if (v >= 0 && v <= 100) {
    last_roof_hum = roundf(v * 10) / 10.0f;
    ts_roof_hum = millis();
    ts_in_roof_hum_ms = millis();            // <--- NEW
    if (ui_Roof_Humidity_Value) ui_set_label_text(ui_Roof_Humidity_Value, String(last_roof_hum,1));
    if (mqtt.connected())       mqtt.publish(T_ROOF_HUM, String(last_roof_hum,1).c_str(), true);
  }
  return;
}
// ---------- END OVERRIDES ----------


  // NEW: Power command
  if (t==T_POWER_CMD){
    if (x.equalsIgnoreCase("ON"))  { if (power_off) apply_power_on();  }
    if (x.equalsIgnoreCase("OFF")) { if (!power_off) apply_power_off(); }
    if (mqtt.connected()) mqtt.publish(T_POWER_STATE, power_off?"OFF":"ON", true);
    return;
  }

  // NEW: Boost command
  if (t==T_BOOST_CMD){
    if (x.equalsIgnoreCase("ON"))  start_burnt_toast();
    if (x.equalsIgnoreCase("OFF")) stop_burnt_toast();
    return;
  }

  // add near the other "if (t==...)" blocks
  if (t==C_FILTER_DAYS_SET) {
    int d = x.toInt();
    d = constrain(d, 0, 2000);               // allow 0..2000 days
    hrv_days_remaining = d;
    prefs.putInt(KEY_FILTER_DAYS, hrv_days_remaining);

    // anchor "last day" to today so auto-decrement resumes cleanly tomorrow
    time_t now = time(nullptr);
    if (now > 0) {
      filter_last_epoch_day = (long)(now / 86400);
      prefs.putLong(KEY_FILTER_LAST_DAY, filter_last_epoch_day);
    }
    publish_filter_life_now();               // updates % + MQTT
	sd_sync_filter_days("mqtt_set");
    return;
  }
  if (t==T_FILTER_DAYS){
    int d = x.toInt(); hrv_days_remaining = d;
    int life = (int)round(d*100.0/730.0); set_filter_text_by_pct(life);
    if (mqtt.connected()){
      mqtt.publish(T_FILTER_LIFE, String(life).c_str(), true);
      mqtt.publish(T_FILTER_NEEDED, (life<=0)?"ON":"OFF", true);
    }
  } else if (t==T_FILTER_LIFE){
    int lf = x.toInt(); set_filter_text_by_pct(lf);
  } else if (t==T_FAN_CMD){
    if (power_off || boost_active) return;       // ignore when disabled
    int p = constrain(x.toInt(), 0, 100);
    if (p == target_percent) return;             // no change
    target_percent = p;
    if (p > 0) {
      last_nonzero_percent = p;
      prefs.putInt(KEY_LAST_NONZERO, last_nonzero_percent);
    }
    prefs.putInt(KEY_TARGET_PCT, target_percent);

    send_fan_now(p);                              // updates bus + UI + MQTT (non-retained)

// manual override window (takes over from AUTO)
    auto_mode = false;
    prefs.putBool(KEY_AUTO_MODE, auto_mode);
    manual_hold_until_ms = millis() + manual_hold_ms;
    ui_reflect_block_until = millis() + 350;

  } else if (t==T_SETPOINT_CMD){
    float v = constrain(x.toFloat(), 5.0f, 35.0f);
    if (fabsf(v - setpoint_c) > 0.01f) {
      apply_new_setpoint(v, false);   // NVS + MQTT + AUTO + 30s SD debounce
      return;                         // <-- leave after this call
  } 
 }
}

// Publish Home Assistant discovery configs (retained)
static void publish_discovery(){
  // Shared device descriptor
  String deviceJson = F("\"identifiers\":[\"hrv-keypad\"],\"manufacturer\":\"Figjam\",\"model\":\"HRV Keypad\",\"name\":\"HRV\",\"sw_version\":\"1.0\"");
  String availabilityJson = String(F("\"availability\":[{\"topic\":\"")) + T_AVAIL + F("\",\"payload_available\":\"online\",\"payload_not_available\":\"offline\"}]");

  auto pubCfg = [&](const char* topic, const String& json){
    mqtt.publish(topic, json.c_str(), true);
  };

  // ---- sensors ----
  pubCfg("homeassistant/sensor/hrv_house_temp/config",
    String("{\"name\":\"HRV House Temp\",\"unique_id\":\"hrv_house_temp\",") +
    "\"state_topic\":\"" + T_HOUSE_TEMP + "\"," +
    "\"unit_of_measurement\":\"°C\",\"device_class\":\"temperature\",\"state_class\":\"measurement\"," +
    availabilityJson + ",\"device\":{" + deviceJson + "}}"
  );

  pubCfg("homeassistant/sensor/hrv_house_humidity/config",
    String("{\"name\":\"HRV House Humidity\",\"unique_id\":\"hrv_house_humidity\",") +
    "\"state_topic\":\"" + T_HOUSE_HUM + "\"," +
    "\"unit_of_measurement\":\"%\",\"device_class\":\"humidity\",\"state_class\":\"measurement\"," +
    availabilityJson + ",\"device\":{" + deviceJson + "}}"
  );

  pubCfg("homeassistant/sensor/hrv_roof_temp/config",
    String("{\"name\":\"HRV Roof Temp\",\"unique_id\":\"hrv_roof_temp\",") +
    "\"state_topic\":\"" + T_ROOF_TEMP + "\"," +
    "\"unit_of_measurement\":\"°C\",\"device_class\":\"temperature\",\"state_class\":\"measurement\"," +
    availabilityJson + ",\"device\":{" + deviceJson + "}}"
  );

  pubCfg("homeassistant/sensor/hrv_roof_humidity/config",
    String("{\"name\":\"HRV Roof Humidity\",\"unique_id\":\"hrv_roof_humidity\",") +
    "\"state_topic\":\"" + T_ROOF_HUM + "\"," +
    "\"unit_of_measurement\":\"%\",\"device_class\":\"humidity\",\"state_class\":\"measurement\"," +
    availabilityJson + ",\"device\":{" + deviceJson + "}}"
  );


  pubCfg("homeassistant/sensor/hrv_fan_actual/config",
    String("{\"name\":\"HRV Fan Actual\",\"unique_id\":\"hrv_fan_actual\",") +
    "\"state_topic\":\"" + T_FAN_PERCENT + "\"," +
    "\"unit_of_measurement\":\"%\",\"icon\":\"mdi:fan\",\"state_class\":\"measurement\"," +
    availabilityJson + ",\"device\":{" + deviceJson + "}}"
  );

  pubCfg("homeassistant/sensor/hrv_filter_days/config",
    String("{\"name\":\"HRV Filter Days\",\"unique_id\":\"hrv_filter_days\",") +
    "\"state_topic\":\"" + T_FILTER_DAYS + "\"," +
    "\"unit_of_measurement\":\"d\",\"state_class\":\"measurement\"," +
    availabilityJson + ",\"device\":{" + deviceJson + "}}"
  );

  pubCfg("homeassistant/sensor/hrv_filter_life/config",
    String("{\"name\":\"HRV Filter Life\",\"unique_id\":\"hrv_filter_life\",") +
    "\"state_topic\":\"" + T_FILTER_LIFE + "\"," +
    "\"unit_of_measurement\":\"%\",\"state_class\":\"measurement\"," +
    availabilityJson + ",\"device\":{" + deviceJson + "}}"
  );

  pubCfg("homeassistant/binary_sensor/hrv_filter_needed/config",
    String("{\"name\":\"HRV Filter Needed\",\"unique_id\":\"hrv_filter_needed\",") +
    "\"state_topic\":\"" + T_FILTER_NEEDED + "\"," +
    "\"payload_on\":\"ON\",\"payload_off\":\"OFF\",\"device_class\":\"problem\"," +
    availabilityJson + ",\"device\":{" + deviceJson + "}}"
  );

  pubCfg("homeassistant/binary_sensor/hrv_boost_active/config",
    String("{\"name\":\"HRV Boost Active\",\"unique_id\":\"hrv_boost_active\",") +
    "\"state_topic\":\"" + T_BOOST_ACTIVE + "\"," +
    "\"payload_on\":\"ON\",\"payload_off\":\"OFF\"," +
    availabilityJson + ",\"device\":{" + deviceJson + "}}"
  );

  pubCfg("homeassistant/sensor/hrv_boost_remaining/config",
    String("{\"name\":\"HRV Boost Remaining\",\"unique_id\":\"hrv_boost_remaining\",") +
    "\"state_topic\":\"" + T_BOOST_REMAIN_S + "\"," +
    "\"unit_of_measurement\":\"s\",\"icon\":\"mdi:timer-outline\",\"state_class\":\"measurement\"," +
    availabilityJson + ",\"device\":{" + deviceJson + "}}"
  );

  // ---- controls ----
  pubCfg("homeassistant/switch/hrv_power/config",
    String("{\"name\":\"HRV Power\",\"unique_id\":\"hrv_power\",") +
    "\"command_topic\":\"" + T_POWER_CMD + "\"," +
    "\"state_topic\":\"" + T_POWER_STATE + "\"," +
    "\"payload_on\":\"ON\",\"payload_off\":\"OFF\"," +
    availabilityJson + ",\"device\":{" + deviceJson + "}}"
  );

  pubCfg("homeassistant/switch/hrv_boost/config",
    String("{\"name\":\"HRV Boost\",\"unique_id\":\"hrv_boost\",") +
    "\"command_topic\":\"" + T_BOOST_CMD + "\"," +
    "\"state_topic\":\"" + T_BOOST_ACTIVE + "\"," +
    "\"payload_on\":\"ON\",\"payload_off\":\"OFF\"," +
    availabilityJson + ",\"device\":{" + deviceJson + "}}"
  );

  // Fan % control (mirrors current % via state_topic)
  pubCfg("homeassistant/number/hrv_fan_percent/config",
    String("{\"name\":\"HRV Fan %\",\"unique_id\":\"hrv_fan_percent\",") +
    "\"command_topic\":\"" + T_FAN_CMD + "\"," +
    "\"state_topic\":\""  + T_FAN_PERCENT + "\"," +   // <-- added
    "\"min\":0,\"max\":100,\"step\":1," +
    "\"unit_of_measurement\":\"%\",\"icon\":\"mdi:fan\"," +
    availabilityJson + ",\"device\":{" + deviceJson + "}}"
  );


  // add this block with your other pubCfg(...) calls
  pubCfg("homeassistant/number/hrv_filter_days_remaining/config",
    String("{\"name\":\"HRV Filter Days Remaining\",\"unique_id\":\"hrv_filter_days_remaining\",") +
    "\"command_topic\":\"" + C_FILTER_DAYS_SET + "\"," +
    "\"state_topic\":\""   + T_FILTER_DAYS     + "\"," +
    "\"min\":0,\"max\":2000,\"step\":1,\"unit_of_measurement\":\"d\"," +
    availabilityJson + ",\"device\":{" + deviceJson + "}}"
  );

  pubCfg("homeassistant/number/hrv_setpoint_c/config",
    String("{\"name\":\"HRV Setpoint\",\"unique_id\":\"hrv_setpoint_c\",") +
    "\"command_topic\":\"" + T_SETPOINT_CMD + "\"," +
    "\"state_topic\":\"" + T_SETPOINT_STATE + "\"," +
    "\"min\":5,\"max\":35,\"step\":1,\"unit_of_measurement\":\"°C\",\"icon\":\"mdi:thermostat\"," +
    availabilityJson + ",\"device\":{" + deviceJson + "}}"
  );
}

static void mqtt_loop_task(){
  // Only run MQTT in STA mode with Wi-Fi up
  if (!WiFi.isConnected() || ap_mode) return;

  // Service an already-connected client (non-blocking)
  if (mqtt.connected()) { mqtt.loop(); return; }

  // Retry cadence gate
  if (millis() < next_mqtt_try_ms) return;

// In mqtt_loop_task(), after the length check:
if (mqtt_host.length() == 0 || mqtt_host == "0.0.0.0") {
  next_mqtt_try_ms = millis() + 10000;
  return;
}

  // If the broker/port isn't reachable quickly, skip the blocking connect()
  if (!broker_reachable(mqtt_host.c_str(), mqtt_port)) {
    next_mqtt_try_ms = millis() + 15000;   // 15s backoff when unreachable
    return;
  }

  // Keep any potential blocking window tiny
  mqtt.setServer(mqtt_host.c_str(), mqtt_port);
  mqtt.setCallback(mqtt_callback);
  mqtt.setSocketTimeout(1);                // ↓ from 4s to 1s
  wifiClient.setTimeout(1000);             // align underlying client

  // Connect with LWT (availability)
  if (mqtt.connect(MQTT_CLIENTID.c_str(), mqtt_user.c_str(), mqtt_pass.c_str(),
                   T_AVAIL, 1, true, "offline")) {

    // Subscriptions
    mqtt.subscribe(T_FILTER_DAYS,1);
    mqtt.subscribe(T_FILTER_LIFE,1);
    mqtt.subscribe(C_FILTER_DAYS_SET);
    mqtt.subscribe(T_FAN_CMD,1);
    mqtt.subscribe(T_SETPOINT_CMD,1);
    mqtt.subscribe(T_POWER_CMD,1);
    mqtt.subscribe(T_BOOST_CMD,1);

    // Dynamic override topics
    if (mqtt_in_house_temp_topic.length()) mqtt.subscribe(mqtt_in_house_temp_topic.c_str(), 0);
    if (mqtt_in_house_hum_topic.length())  mqtt.subscribe(mqtt_in_house_hum_topic.c_str(),  0);
    if (mqtt_in_roof_temp_topic.length())  mqtt.subscribe(mqtt_in_roof_temp_topic.c_str(),  0);
    if (mqtt_in_roof_hum_topic.length())   mqtt.subscribe(mqtt_in_roof_hum_topic.c_str(),   0);

    // Birth / availability
    mqtt.publish(T_AVAIL, "online", true);

    // (Re)publish retained state
    mqtt.publish(T_SETPOINT_STATE, String(setpoint_c,1).c_str(), true);
    mqtt.publish(T_BOOST_TOTAL_S, String((int)(boost_duration_ms/1000)).c_str(), true);
    mqtt.publish(T_BOOST_REMAIN_S, String(boost_remaining_s()).c_str(), true);
    if (last_house_temp!=255) mqtt.publish(T_HOUSE_TEMP, String(last_house_temp,1).c_str(), true);
    if (!isnan(last_house_hum)) mqtt.publish(T_HOUSE_HUM, String(last_house_hum,1).c_str(), true);
    mqtt.publish(T_POWER_STATE, power_off?"OFF":"ON", true);
    if (last_roof_temp!=255) mqtt.publish(T_ROOF_TEMP, String(last_roof_temp,1).c_str(), true);
    mqtt.publish(T_FAN_PERCENT, String(target_percent).c_str(), true); // seed HA with current %, retained

    // Home Assistant Discovery (retain)
    publish_discovery();

    // After a success, normal retry cadence for future reconnects
    next_mqtt_try_ms = millis() + 5000;
    return;
  }

  // Failed connect() despite being reachable → shorter backoff than "unreachable"
  next_mqtt_try_ms = millis() + 5000;      // 5s
}


/***********************
 *  ACTIONS
 ***********************/
static void apply_power_off(){
  power_off = true;
  prefs.putBool(KEY_POWER_OFF, true);

  if (boost_active) {
    boost_active = false;
    if (ui_Burnt_Toast) lv_obj_clear_state(ui_Burnt_Toast, LV_STATE_CHECKED);
    toast_end_ms = millis();
    toast_update_label(false, 0);
    if (toast_timer) lv_timer_pause(toast_timer);
  }

  set_boost_button_enabled(false);
  set_slider_enabled(false);
  set_setpoint_enabled(false);
  reflect_power_button_state();

  // Keep last saved running target in NVS,
  // but show/send zero while power is off.
  target_percent = 0;
  send_fan_now(0);
  reflect_off_ui_state();

  prefs.putBool(KEY_AUTO_MODE, auto_mode);

  if (mqtt.connected()) {
    mqtt.publish(T_POWER_STATE, "OFF", true);
    mqtt.publish(T_FAN_PERCENT, "0", true);
  }
}
static void apply_power_on(){
  power_off = false;
  prefs.putBool(KEY_POWER_OFF, false);

  set_boost_button_enabled(true);
  set_slider_enabled(true);
  set_setpoint_enabled(true);
  reflect_power_button_state();

  manual_hold_until_ms = 0;

  prefs.putBool(KEY_AUTO_MODE, auto_mode);

  if (auto_mode) {
    auto_control_task(true);
  } else {
    if (target_percent <= 0) {
      target_percent = (last_nonzero_percent > 0) ? last_nonzero_percent : 30;
    }

    if (target_percent > 0) {
      last_nonzero_percent = target_percent;
      prefs.putInt(KEY_LAST_NONZERO, last_nonzero_percent);
    }

    prefs.putInt(KEY_TARGET_PCT, target_percent);
    send_fan_now(target_percent);
    reflect_fan_percent_on_ui(target_percent);
  }

  if (mqtt.connected()) mqtt.publish(T_POWER_STATE, "ON", true);
}


static void start_burnt_toast(){
  if (power_off || boost_active) return;

  boost_active = true;
  boost_end_ms = millis() + boost_duration_ms;
  toast_last_secs_shown = UINT32_MAX;   // ensure the first tick updates immediately

  // NEW: drive the on-screen red countdown
  toast_end_ms = boost_end_ms;
  if (!toast_timer) {
    toast_timer = lv_timer_create(toast_tick, 250, nullptr);
  } else {
    lv_timer_resume(toast_timer);
  }
  toast_tick(nullptr); // immediate UI update

  if (mqtt.connected()){
    mqtt.publish(T_BOOST_ACTIVE,"ON",true);
    mqtt.publish(T_BOOST_TOTAL_S, String((int)(boost_duration_ms/1000)).c_str(), true);
    mqtt.publish(T_BOOST_REMAIN_S, String((int)(boost_duration_ms/1000)).c_str(), true);
  }
  last_boost_pub_s = -1;

  set_slider_enabled(false);
  set_setpoint_enabled(false);
  auto_mode = false; // Toast overrides auto
  prefs.putBool(KEY_AUTO_MODE, auto_mode);

  target_percent = 100;
  last_nonzero_percent = 100;
  prefs.putInt(KEY_TARGET_PCT, target_percent);
  prefs.putInt(KEY_LAST_NONZERO, last_nonzero_percent);
  send_fan_now(100);

  if (ui_Burnt_Toast) lv_obj_add_state(ui_Burnt_Toast, LV_STATE_CHECKED);
}

static void stop_burnt_toast(){
  if (!boost_active) return;
  boost_active = false;

  // NEW: clear UI & pause ticking
  toast_end_ms = millis();
  toast_update_label(false, 0);
  if (toast_timer) lv_timer_pause(toast_timer);

  if (mqtt.connected()){
    mqtt.publish(T_BOOST_ACTIVE,"OFF",true);
    mqtt.publish(T_BOOST_REMAIN_S,"0",true);
  }

  if (!power_off){
    set_slider_enabled(true);
    set_setpoint_enabled(true);

    auto_mode = false;
    prefs.putBool(KEY_AUTO_MODE, auto_mode);

    manual_hold_until_ms = millis() + manual_hold_ms;

    target_percent = 30;
    last_nonzero_percent = 30;
    prefs.putInt(KEY_TARGET_PCT, target_percent);
    prefs.putInt(KEY_LAST_NONZERO, last_nonzero_percent);

    send_fan_now(30);
  }
  if (ui_Burnt_Toast) lv_obj_clear_state(ui_Burnt_Toast, LV_STATE_CHECKED);
}

// Create the button in UI (SquareLine or manual) and keep its pointer as ui_Reset_Button
// Then add a callback:
// Reset button: single click resets filter life + triple beep
static void on_reset_button(lv_event_t* e) {
  lv_event_code_t code = lv_event_get_code(e);

  if (code == LV_EVENT_CLICKED) {
    // Reset filter days
    hrv_days_remaining = 730;
    prefs.putInt(KEY_FILTER_DAYS, hrv_days_remaining);

    // Reset the "last day" anchor
    time_t now = time(nullptr);
    if (now > 0) {
      long today = (long)(now / 86400);
      filter_last_epoch_day = today;
      prefs.putLong(KEY_FILTER_LAST_DAY, filter_last_epoch_day);
    }

    // Update UI + MQTT
    int pct = (int)lround(hrv_days_remaining * 100.0 / 730.0);
    set_filter_text_by_pct(pct);
    if (mqtt.connected()) {
      mqtt.publish(T_FILTER_DAYS,   String(hrv_days_remaining).c_str(), true);
      mqtt.publish(T_FILTER_LIFE,   String(pct).c_str(),               true);
      mqtt.publish(T_FILTER_NEEDED, (pct <= 0 ? "ON" : "OFF"),         true);
    }
    sd_sync_filter_days("reset_button");

    // Triple beep confirmation
    beep_triple_reset();
  }
}

/***********************
 *  Setpoint button + slider
 ***********************/
static const float SETPOINT_STEP = 1.0f;   // previously 0.5f
static inline void save_setpoint_to_nvs(float v){
  prefs.putFloat(KEY_SETPOINT, v);
}
static inline void apply_new_setpoint(float v, bool do_beep){
  v = constrain(v, 5.0f, 35.0f);
  if (fabsf(v - setpoint_c) < 0.01f) return;
  setpoint_c = v;
  reflect_setpoint_ui();
  save_setpoint_to_nvs(setpoint_c);

  // mark for SD write with 30s debounce
  sp_sd_dirty       = true;
  sp_last_change_ms = millis();

  if (mqtt.connected()) mqtt.publish(T_SETPOINT_STATE, String(setpoint_c,1).c_str(), true);
  if (do_beep) beep_now();

  if (!power_off && !boost_active){
    auto_mode = true;
    prefs.putBool(KEY_AUTO_MODE, auto_mode);
    manual_hold_until_ms = 0;
    auto_control_task(true);
  }
}
#ifdef UI_HAS_SETPOINT
static void on_setpoint_up_cb(lv_event_t*)   { apply_new_setpoint(setpoint_c + SETPOINT_STEP, false); beep_edge(); }
static void on_setpoint_down_cb(lv_event_t*) { apply_new_setpoint(setpoint_c - SETPOINT_STEP, false); beep_edge(); }

static void on_setpoint_slider_cb(lv_event_t* e){
  if (sp_prog) return;
  lv_event_code_t code = lv_event_get_code(e);
  lv_obj_t* obj = (lv_obj_t*)lv_event_get_target(e);
  int v = lv_slider_get_value(obj);
  if (code == LV_EVENT_VALUE_CHANGED){
    if (ui_Setpoint_Value) ui_set_label_text(ui_Setpoint_Value, String(v));
  } else if (code == LV_EVENT_RELEASED){
    apply_new_setpoint((float)v, false);
    beep_edge();
  }
}
#endif

/***********************
 *  UI callbacks (fan/power/toast)
 ***********************/
static void on_power_cb(lv_event_t*){
  if (!power_off) apply_power_off(); else apply_power_on();
  beep_edge();
}
static void on_burnt_toast_cb(lv_event_t*){
  if (power_off) return;
  if (boost_active) stop_burnt_toast(); else start_burnt_toast();
  beep_edge();
}
static void on_fan_slider_cb(lv_event_t* e){
  lv_event_code_t code = lv_event_get_code(e);
  if (code == LV_EVENT_PRESSED){ slider_drag = true; return; }
  if (code != LV_EVENT_RELEASED) return;
  slider_drag = false;
  if (boost_active || ui_prog || power_off) return;

  int p = lv_slider_get_value((lv_obj_t*)lv_event_get_target(e));
  p = constrain(p, 0, 100);
  target_percent = p;
  if (p > 0) {
    last_nonzero_percent = p;
    prefs.putInt(KEY_LAST_NONZERO, last_nonzero_percent);
  }
  prefs.putInt(KEY_TARGET_PCT, target_percent);

  send_fan_now(p);
  ui_reflect_block_until = millis() + 350;

// manual override sticky window (takes over from AUTO)
  auto_mode = false;
  prefs.putBool(KEY_AUTO_MODE, auto_mode);
  manual_hold_until_ms = millis() + manual_hold_ms;

  beep_edge();
}

/***********************
 *  HTTP handlers
 ***********************/
static void handle_root(){ web.send_P(200,"text/html",INDEX_HTML); }
static void handle_status() {
  char hhmm[6] = "--:--";
  time_t now = time(nullptr);
  if (now > 0) {
    struct tm tmNow;
    localtime_r(&now, &tmNow);
    strftime(hhmm, sizeof(hhmm), "%H:%M", &tmNow);
  }

  const int lifePct = (int)round(hrv_days_remaining * 100.0 / 730.0);

  IPAddress ip  = WiFi.isConnected() ? WiFi.localIP()  : WiFi.softAPIP();
  String    mac = WiFi.isConnected() ? WiFi.macAddress(): WiFi.softAPmacAddress();
  String wifiMode = WiFi.isConnected() ? "STA" : (ap_mode ? "AP" : "DISCONNECTED");
  String ssid     = WiFi.isConnected() ? WiFi.SSID() : (ap_mode ? String(AP_SSID) : "");

  String json = "{";
  json += "\"ip\":\""+ ip.toString() +"\",";
  json += "\"rssi\":"+ String(WiFi.isConnected()?WiFi.RSSI():0) + ",";
  json += "\"wifi_mode\":\""+ wifiMode +"\",";
  json += "\"ssid\":\""+ ssid +"\",";
  json += "\"mac\":\""+ mac +"\",";

  json += "\"time\":\""+ String(hhmm) +"\",";

  json += "\"house\":"; json += (last_house_temp==255) ? "null," : String(last_house_temp,1)+",";
  json += "\"hum\":";   json += (isnan(last_house_hum)) ? "null," : String(last_house_hum,1)+",";
  json += "\"roof\":";  json += (last_roof_temp==255) ? "null," : String(last_roof_temp,1)+",";

  json += "\"power_off\":" + String(power_off ? "true" : "false") + ",";
  json += "\"boost\":"     + String(boost_active ? "true" : "false") + ",";
  json += "\"boost_remaining_s\":" + String(boost_remaining_s()) + ",";
  json += "\"boost_total_s\":"     + String((int)(boost_duration_ms/1000)) + ",";
  json += "\"slider_disabled\":" + String((power_off||boost_active) ? "true" : "false") + ",";

  json += "\"auto\":"     + String(auto_mode ? "true" : "false") + ",";
  json += "\"setpoint\":" + String(setpoint_c,1) + ",";

  json += "\"fan_target\":"+ String(power_off ? 0 : target_percent) + ",";
  json += "\"fan_actual\":"+ String(power_off ? 0 : (last_fan_speed==255 ? target_percent : last_fan_speed)) + ",";
  json += "\"filter_pct\":"+ String(lifePct) + ",";
  json += "\"filter_text\":\""+ String(lifePct<=0 ? "REPLACE" : "OK") + "\",";

  json += "\"mode\":\""+ current_mode() +"\"";
  json += "}";
  web.send(200, "application/json", json);
}

static void handle_setfan() {
  if (boost_active || power_off) { web.send(200,"application/json","{\"ok\":false}"); return; }
  int p = web.hasArg("val") ? web.arg("val").toInt() : target_percent;
  p = constrain(p,0,100);
  target_percent = p;
  if (p > 0) {
    last_nonzero_percent = p;
    prefs.putInt(KEY_LAST_NONZERO, last_nonzero_percent);
  }
  prefs.putInt(KEY_TARGET_PCT, target_percent);

  send_fan_now(p);

// manual override sticky window
  auto_mode = false;
  prefs.putBool(KEY_AUTO_MODE, auto_mode);
  manual_hold_until_ms = millis() + manual_hold_ms;
  web.send(200,"application/json","{\"ok\":true}");
}
static void handle_power() {
  if (!power_off) apply_power_off(); else apply_power_on();
  web.send(200,"application/json","{\"ok\":true}");
}
static void handle_boost() {
  if (power_off){ web.send(200,"application/json","{\"ok\":false}"); return; }
  if (boost_active) stop_burnt_toast(); else start_burnt_toast();
  web.send(200,"application/json","{\"ok\":true}");
}

// setpoint + auto endpoints
static void handle_setpoint(){
  if (!web.hasArg("c")) { web.send(400,"application/json","{\"ok\":false,\"err\":\"missing c\"}"); return; }
  float v = constrain(web.arg("c").toFloat(), 5.0f, 35.0f);
  apply_new_setpoint(v, false);
  web.send(200,"application/json","{\"ok\":true}");
}
static void handle_auto(){
  if (web.hasArg("mode")){
    String m = web.arg("mode");
    if (m == "manual"){
      auto_mode = false;
      prefs.putBool(KEY_AUTO_MODE, auto_mode);
      manual_hold_until_ms = millis() + manual_hold_ms;
    } else {
      auto_mode = true;
      prefs.putBool(KEY_AUTO_MODE, auto_mode);
      manual_hold_until_ms = 0;
      if (!power_off && !boost_active) auto_control_task(true);
    }
  }
  web.send(200,"application/json","{\"ok\":true}");
}

// MQTT config GET/SET (persist to NVS + trigger reconnect)
static void handle_mqtt_cfg(){
  bool changed = false;

  if (web.hasArg("host")) {
    String v = web.arg("host"); v.trim();
    if (v.length()) { mqtt_host = v; prefs.putString(KEY_MQTT_HOST, mqtt_host); changed = true; }
  }
  if (web.hasArg("port")) {
    int v = web.arg("port").toInt();
    if (v >= 1 && v <= 65535) { mqtt_port = (uint16_t)v; prefs.putUInt(KEY_MQTT_PORT, mqtt_port); changed = true; }
  }
  if (web.hasArg("user")) {
    mqtt_user = web.arg("user");
    prefs.putString(KEY_MQTT_USER, mqtt_user);
    changed = true;
  }
  if (web.hasArg("pass")) {
    mqtt_pass = web.arg("pass");
    prefs.putString(KEY_MQTT_PASS, mqtt_pass);
    changed = true;
  }
  update_info_labels();
  if (changed){
    mqtt.disconnect();
    next_mqtt_try_ms = 0;         // reconnect ASAP
    web.send(200,"application/json","{\"ok\":true}");
    return;
  }




  // GET current
  String json="{";
  json+="\"host\":\""+mqtt_host+"\",";
  json+="\"port\":"+String(mqtt_port)+",";
  json+="\"user\":\""+mqtt_user+"\",";
  json+="\"pass\":\""+mqtt_pass+"\"";
  json+="}";
  web.send(200,"application/json",json);
}

// Wi-Fi config GET/SET (persist to NVS + reconnect)
static void handle_wifi_cfg(){
  bool changed = false;

  if (web.hasArg("ssid")) {
    String v = web.arg("ssid"); v.trim();
    if (v.length()) { sta_ssid = v; prefs.putString(KEY_WIFI_SSID, sta_ssid); changed = true; }
  }
  if (web.hasArg("pass")) {
    sta_pass = web.arg("pass");
    prefs.putString(KEY_WIFI_PASS, sta_pass);
    changed = true;
  }
  update_info_labels();

  if (changed){
    WiFi.disconnect(true, true);
    delay(100);
    ap_mode = false;
    wifi_begin_ms = 0;  // cause wifi_loop_task() to try STA begin() again quickly
    web.send(200,"application/json","{\"ok\":true}");
    return;
  }

  // GET current
  String json="{";
  json+="\"ssid\":\""+sta_ssid+"\",";
  json+="\"pass\":\""+sta_pass+"\"";
  json+="}";
  web.send(200,"application/json",json);
}

static void handle_mqtt_overrides(){
  bool changed = false;

  if (web.hasArg("in_ht")) {
    mqtt_in_house_temp_topic = web.arg("in_ht"); mqtt_in_house_temp_topic.trim();
    prefs.putString(KEY_MQTT_IN_HT, mqtt_in_house_temp_topic);
    changed = true;
  }
  if (web.hasArg("in_hh")) {
    mqtt_in_house_hum_topic = web.arg("in_hh"); mqtt_in_house_hum_topic.trim();
    prefs.putString(KEY_MQTT_IN_HH, mqtt_in_house_hum_topic);
    changed = true;
  }
  if (web.hasArg("in_rt")) {
    mqtt_in_roof_temp_topic = web.arg("in_rt"); mqtt_in_roof_temp_topic.trim();
    prefs.putString(KEY_MQTT_IN_RT, mqtt_in_roof_temp_topic);
    changed = true;
  }
  if (web.hasArg("in_rh")) {
    mqtt_in_roof_hum_topic = web.arg("in_rh"); mqtt_in_roof_hum_topic.trim();
    prefs.putString(KEY_MQTT_IN_RH, mqtt_in_roof_hum_topic);
    changed = true;
  }

  if (changed) {
    // Re-subscribe with new topics quickly
    if (mqtt.connected()) mqtt.disconnect();
    next_mqtt_try_ms = 0;
    web.send(200,"application/json","{\"ok\":true}");
    return;
  }

  // GET current
  String json = "{";
  json += "\"in_ht\":\"" + mqtt_in_house_temp_topic + "\",";
  json += "\"in_hh\":\"" + mqtt_in_house_hum_topic  + "\",";
  json += "\"in_rt\":\"" + mqtt_in_roof_temp_topic  + "\",";
  json += "\"in_rh\":\"" + mqtt_in_roof_hum_topic   + "\"";
  json += "}";
  web.send(200,"application/json",json);
}


static void handle_timers_cfg(){
  bool changed = false;

  // Setters: /timers?boost_min=5&hold_min=20
  if (web.hasArg("boost_min")) {
    int m = web.arg("boost_min").toInt();
    m = constrain(m, 1, 240);
    prefs.putInt(KEY_BOOST_MIN, m);
    boost_duration_ms = (uint32_t)m * 60000UL;
    changed = true;
  }
  if (web.hasArg("hold_min")) {
    int m = web.arg("hold_min").toInt();
    m = constrain(m, 1, 240);
    prefs.putInt(KEY_HOLD_MIN, m);
    manual_hold_ms = (uint32_t)m * 60000UL;
    changed = true;
  }

  if (changed) {
    // Update the retained “total toast seconds” for HA
    if (mqtt.connected()) {
      mqtt.publish(T_BOOST_TOTAL_S, String((int)(boost_duration_ms/1000)).c_str(), true);
    }
    web.send(200,"application/json","{\"ok\":true}");
    return;
  }

  // Getter: returns current minutes
  String json="{";
  json += "\"boost_min\":" + String((int)(boost_duration_ms/60000UL)) + ",";
  json += "\"hold_min\":"  + String((int)(manual_hold_ms/60000UL));
  json += "}";
  web.send(200,"application/json",json);
}



/***********************
 *  CLOCK UI
 ***********************/
// AFTER (non-blocking):
static void update_clock_ui_once(){
  if (!ui_Time_Value) return;
  time_t now = time(nullptr);
  if (now <= 0) {                         // no NTP yet → don't block
    ui_set_label_text(ui_Time_Value, "--:--");
    return;
  }
  struct tm tmNow;
  localtime_r(&now, &tmNow);
  char hhmm[6];
  strftime(hhmm, sizeof(hhmm), "%H:%M", &tmNow);
  ui_set_label_text(ui_Time_Value, String(hhmm));
}

/***********************
 *  SHT31 poller
 ***********************/
// --- SHT31 poller
static void poll_sht31(){
  if (!sht_ok) return;
  float t = sht31.readTemperature();
  float h = sht31.readHumidity();

  if (!isnan(t)){
    // only accept SHT31 temp if no fresh MQTT override
    if (!override_fresh(mqtt_in_house_temp_topic, ts_in_house_temp_ms)) {
      last_house_temp = roundf(t*10)/10.0f; 
      ts_house = millis();
      got_sht_once = true;  // SHT31 has now produced a valid sample
      if (ui_House_Temp_Value) ui_set_label_text(ui_House_Temp_Value, String(last_house_temp,1));
      if (mqtt.connected())    mqtt.publish(T_HOUSE_TEMP, String(last_house_temp,1).c_str(), true);
    }
  }

  if (!isnan(h)){
    // only accept SHT31 humidity if no fresh MQTT override
    if (!override_fresh(mqtt_in_house_hum_topic, ts_in_house_hum_ms)) {
      last_house_hum = roundf(h*10)/10.0f;
      ts_house_hum = millis();
      got_sht_once = true; // also OK to mark here
      if (ui_House_Humidity_Value) ui_set_label_text(ui_House_Humidity_Value, String(last_house_hum,1));
      if (mqtt.connected())        mqtt.publish(T_HOUSE_HUM, String(last_house_hum,1).c_str(), true);
    }
  }

}

// (next functions must be at global scope, not inside poll_sht31)
static void start_web_if_needed(){
  if (web_started) return;

  // Routes
  web.on("/",           handle_root);
  web.on("/status",     handle_status);
  web.on("/api/setfan", handle_setfan);
  web.on("/api/power",  handle_power);
  web.on("/api/boost",  handle_boost);
  web.on("/api/setpoint", handle_setpoint);
  web.on("/api/auto",     handle_auto);
  web.on("/mqtt",         handle_mqtt_cfg);
  web.on("/wifi",         handle_wifi_cfg);
  web.on("/ota", HTTP_GET,  handle_ota_root);
  web.on("/ota", HTTP_POST, handle_ota_result, handle_ota_upload);
  web.on("/mqtt_overrides", handle_mqtt_overrides);
  web.on("/timers",        handle_timers_cfg);   // if you added the timers feature
  web.on("/reboot", HTTP_POST, handle_reboot);

  web.begin();
  web_started = true;
}

static void wifi_loop_task(){
  wl_status_t st = WiFi.status();

  // --- Connected as STA ---
  if (st == WL_CONNECTED){
    // if we were in AP fallback, shut AP down and return to STA-only
    if (ap_mode){
      WiFi.softAPdisconnect(true);
      WiFi.mode(WIFI_STA);
      ap_mode = false;
      next_sta_retry_ms = 0;
    }

    if (!mdns_started){
      if (MDNS.begin("hrv-keypad")) MDNS.addService("http","tcp",80);
      mdns_started = true;
    }
    if (!ntp_started){
      configTzTime(TIMEZONE, NTP1, NTP3, NTP2);
      ntp_started = true;
    }
    if (!web_started) start_web_if_needed();
    update_info_labels();
    return;
  }

  // --- Not connected as STA ---
  // 1) If we haven't kicked off a STA attempt yet, do it once
  if (wifi_begin_ms == 0 && !ap_mode){
    WiFi.mode(WIFI_STA);
    WiFi.begin(sta_ssid.c_str(), sta_pass.c_str());    // non-blocking
    wifi_begin_ms = millis();
    return;
  }

  // 2) Give STA ~8s, then go to AP+STA fallback
  if (!ap_mode && (millis() - wifi_begin_ms > 8000)){
    WiFi.disconnect(true, true);
    delay(100);
    WiFi.mode(WIFI_AP_STA);                 // <— CHANGED: keep AP up, still try STA
    WiFi.softAP(AP_SSID, AP_PASS);
    ap_mode = true;
    next_sta_retry_ms = millis() + 10000;   // first retry in 10s
    if (!web_started) start_web_if_needed();
    update_info_labels();                   // show AP IP/MAC in UI
    return;
  }

  // 3) In AP fallback: keep web running and retry STA periodically
  if (ap_mode){
    if (!web_started) start_web_if_needed();
    if (millis() >= next_sta_retry_ms){
      next_sta_retry_ms = millis() + STA_RETRY_MS;
      // (Re)attempt STA join using saved credentials
      WiFi.disconnect(true, false);         // drop previous STA attempt only
      WiFi.begin(sta_ssid.c_str(), sta_pass.c_str());
    }
  }
}


static void service_filter_daily_decrement() {
  time_t now = time(nullptr);
  if (now <= 0) return;
  long today = (long)(now / 86400);   // epoch days

  // First-time init of the "last decremented" day
  if (filter_last_epoch_day < 0) {
    filter_last_epoch_day = today;
    prefs.putLong(KEY_FILTER_LAST_DAY, filter_last_epoch_day);
    return;
  }

  // Only run when the calendar day has advanced
  if (today > filter_last_epoch_day) {
    long delta = today - filter_last_epoch_day;

    // Days passed since last decrement
    if (delta > 0 && hrv_days_remaining > 0) {
      hrv_days_remaining = max(0, hrv_days_remaining - (int)delta);
      prefs.putInt(KEY_FILTER_DAYS, hrv_days_remaining);
      filter_last_epoch_day = today;
      prefs.putLong(KEY_FILTER_LAST_DAY, filter_last_epoch_day);
      int pct = (int)lround(hrv_days_remaining * 100.0 / 730.0);
      set_filter_text_by_pct(pct);
      if (mqtt.connected()) {
        mqtt.publish(T_FILTER_DAYS,   String(hrv_days_remaining).c_str(), true);
        mqtt.publish(T_FILTER_LIFE,   String(pct).c_str(),               true);
        mqtt.publish(T_FILTER_NEEDED, (pct <= 0 ? "ON" : "OFF"),         true);
      }
	  sd_sync_filter_days("daily_decrement");   // <-- add this
    }
  }
}

/***********************
 *  SETUP / LOOP
 ***********************/
void setup(){
  // Screen + LVGL first
  pinMode(PIN_TFT_BL, OUTPUT);
  digitalWrite(PIN_TFT_BL, HIGH);
  tft.init(); tft.setRotation(0); tft.fillScreen(TFT_BLACK);
  touchSPI.begin(PIN_TOUCH_SCLK, PIN_TOUCH_MISO, PIN_TOUCH_MOSI, PIN_TOUCH_CS);
  ts.begin(touchSPI); ts.setRotation(TS_ROT);
  lv_init();
  lv_disp_draw_buf_init(&draw_buf, buf1, NULL, SCREEN_W * 40);
  static lv_disp_drv_t disp_drv; lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res=SCREEN_W; disp_drv.ver_res=SCREEN_H; disp_drv.flush_cb=my_disp_flush; disp_drv.draw_buf=&draw_buf; lv_disp_drv_register(&disp_drv);
  static lv_indev_drv_t indev_drv; lv_indev_drv_init(&indev_drv);
  indev_drv.type=LV_INDEV_TYPE_POINTER; indev_drv.read_cb=my_touch_read; lv_indev_drv_register(&indev_drv);
  Serial.end();  



  // UI
  ui_init();
  sd_init();
  // buzzer
  buzzer_init();
  beep_now(200, 1800);   // should chirp at boot
  last_ui_touch_ms = millis();


// Burnt Toast runtime label: initial text + timer (paused)
if (ui_Burn_Toast_Runtime_Time_Value) {
  lv_label_set_text(ui_Burn_Toast_Runtime_Time_Value, "--:--");
}
if (!toast_timer) {
  toast_timer = lv_timer_create(toast_tick, 1000, nullptr); // 1 Hz
  lv_timer_pause(toast_timer);
}
// --- Universal beep decorator for navigation/buttons ---
if (ui_Menu)                      lv_obj_add_event_cb(ui_Menu,                      on_click_beep, LV_EVENT_CLICKED, NULL);
if (ui_Menu_Screen_Home_Button)   lv_obj_add_event_cb(ui_Menu_Screen_Home_Button,   on_click_beep, LV_EVENT_CLICKED, NULL);
if (ui_Info_Button)               lv_obj_add_event_cb(ui_Info_Button,               on_click_beep, LV_EVENT_CLICKED, NULL);
if (ui_Help_Button)               lv_obj_add_event_cb(ui_Help_Button,               on_click_beep, LV_EVENT_CLICKED, NULL);
if (ui_Info_Screen_Menu_Button)   lv_obj_add_event_cb(ui_Info_Screen_Menu_Button,   on_click_beep, LV_EVENT_CLICKED, NULL);
if (ui_Info_Screen_Home_Button_)  lv_obj_add_event_cb(ui_Info_Screen_Home_Button_,  on_click_beep, LV_EVENT_CLICKED, NULL);
if (ui_Help_Screen_Home_Button)   lv_obj_add_event_cb(ui_Help_Screen_Home_Button,   on_click_beep, LV_EVENT_CLICKED, NULL);
if (ui_Help_Screen_Menu_Button)   lv_obj_add_event_cb(ui_Help_Screen_Menu_Button,   on_click_beep, LV_EVENT_CLICKED, NULL);
if (ui_Settings_Button)           lv_obj_add_event_cb(ui_Settings_Button,           on_click_beep, LV_EVENT_CLICKED, NULL);  // if you use it
if (ui_Reboot_Button)             lv_obj_add_event_cb(ui_Reboot_Button,             on_click_beep, LV_EVENT_CLICKED, NULL);  // tap shows info + beep; long-press still reboots
if (ui_Reset_Button)              lv_obj_add_event_cb(ui_Reset_Button,              on_click_beep, LV_EVENT_CLICKED, NULL);  // already beeps in your handler; harmless double-guard


// ---------------- Persistence: load once from NVS ----------------
prefs.begin(NVS_NS, false);

// Core settings
setpoint_c = prefs.getFloat(KEY_SETPOINT, 18.0f);
sta_ssid   = prefs.getString(KEY_WIFI_SSID, WIFI_SSID_DEF);
sta_pass   = prefs.getString(KEY_WIFI_PASS, WIFI_PASSWORD_DEF);
mqtt_host  = prefs.getString(KEY_MQTT_HOST, MQTT_HOST);
mqtt_port  = (uint16_t)prefs.getUInt(KEY_MQTT_PORT, MQTT_PORT);
mqtt_user  = prefs.getString(KEY_MQTT_USER, MQTT_USER);
mqtt_pass  = prefs.getString(KEY_MQTT_PASS, MQTT_PASS);
power_off            = prefs.getBool(KEY_POWER_OFF, false);
target_percent       = prefs.getInt(KEY_TARGET_PCT, 30);
auto_mode            = prefs.getBool(KEY_AUTO_MODE, true);
last_nonzero_percent = prefs.getInt(KEY_LAST_NONZERO, 30);

target_percent       = constrain(target_percent, 0, 100);
last_nonzero_percent = constrain(last_nonzero_percent, 1, 100);

if (target_percent > 0) {
  last_nonzero_percent = target_percent;
}
prefs.putInt(KEY_LAST_NONZERO, last_nonzero_percent);
// --- Load override topic names (empty means disabled) ---
mqtt_in_house_temp_topic = prefs.getString(KEY_MQTT_IN_HT, "");
mqtt_in_house_hum_topic  = prefs.getString(KEY_MQTT_IN_HH, "");
mqtt_in_roof_temp_topic  = prefs.getString(KEY_MQTT_IN_RT, "");
mqtt_in_roof_hum_topic   = prefs.getString(KEY_MQTT_IN_RH, "");


// Filter counters (baseline from NVS)
hrv_days_remaining    = (int)prefs.getInt(KEY_FILTER_DAYS, 730);
filter_last_epoch_day = (long)prefs.getLong(KEY_FILTER_LAST_DAY, -1);

// --- Load timer settings (minutes) with sane defaults and limits ---
int boost_min = prefs.getInt(KEY_BOOST_MIN, 5);
int hold_min  = prefs.getInt(KEY_HOLD_MIN,  20);
// clamp to 1..240 (up to 4 hours)
boost_min = constrain(boost_min, 1, 240);
hold_min  = constrain(hold_min,  1, 240);
boost_duration_ms = (uint32_t)boost_min * 60000UL;
manual_hold_ms    = (uint32_t)hold_min  * 60000UL;


// Unique client id: hrv-<MAC-without-colons>
MQTT_CLIENTID = "hrv-" + WiFi.macAddress();
MQTT_CLIENTID.replace(":", "");
if (MQTT_CLIENTID.length() < 8) {  // fallback just in case
  MQTT_CLIENTID = "hrv-" + String((uint32_t)ESP.getEfuseMac(), HEX);
}

// Make MQTT a bit more tolerant
mqtt.setBufferSize(1024);
mqtt.setKeepAlive(30);     // seconds (default 15)
mqtt.setSocketTimeout(1);  // seconds
wifiClient.setTimeout(1000);

// ---------------- SD overrides (if card present) ----------------
// sd_restore_on_boot() safely updates setpoint + filter values from SD
// and writes them back to NVS so they persist even without SD later.
sd_restore_on_boot();

// Reflect setpoint on the UI after possible SD override
reflect_setpoint_ui();

// ---------------- Initial UI state ----------------
pulse_stop(ui_Warm_Air_From_Roof_Icon_Indicator, 0, true);
pulse_stop(ui_Cold_Air_From_Roof_Icon_Indicator, 0, true);
set_any_opa(ui_Sun_Icon, 0);
set_any_opa(ui_Cold_Icon, 0);
if (ui_Reboot_Info_Text) set_any_opa(ui_Reboot_Info_Text, 0);

update_all_icons();
update_info_labels();

// Attach handler
// Attach handlers for Reboot button: tap shows info; long-press reboots
if (ui_Reboot_Button){
  lv_obj_add_event_cb(ui_Reboot_Button, on_reboot_button_cb, LV_EVENT_CLICKED,      NULL);  // tap -> show text 5s
  lv_obj_add_event_cb(ui_Reboot_Button, on_reboot_button_cb, LV_EVENT_LONG_PRESSED, NULL);  // hold -> reboot
}

// Wire UI events
if (ui_Fan_Speed_Slider) {
  lv_slider_set_range(ui_Fan_Speed_Slider, 0, 100);
  lv_obj_set_style_anim_time(ui_Fan_Speed_Slider, 0, LV_PART_MAIN);
  lv_obj_set_style_anim_time(ui_Fan_Speed_Slider, 0, LV_PART_KNOB);
  lv_obj_add_event_cb(ui_Fan_Speed_Slider, on_fan_slider_cb, LV_EVENT_PRESSED,  NULL);
  lv_obj_add_event_cb(ui_Fan_Speed_Slider, on_fan_slider_cb, LV_EVENT_RELEASED, NULL);
}
if (ui_Power)       lv_obj_add_event_cb(ui_Power, on_power_cb, LV_EVENT_CLICKED, NULL);
if (ui_Burnt_Toast) lv_obj_add_event_cb(ui_Burnt_Toast, on_burnt_toast_cb, LV_EVENT_CLICKED, NULL);

// Temp/Humidity placeholders
if (ui_House_Temp_Value)       ui_set_label_text(ui_House_Temp_Value, "--");
if (ui_House_Humidity_Value)   ui_set_label_text(ui_House_Humidity_Value, "--");
if (ui_Roof_Temp_Value)        ui_set_label_text(ui_Roof_Temp_Value, "--");
if (ui_Roof_Humidity_Value)    ui_set_label_text(ui_Roof_Humidity_Value, "--");

// Reset filter button
if (ui_Reset_Button) {
  lv_obj_add_event_cb(ui_Reset_Button, on_reset_button, LV_EVENT_CLICKED, NULL);
}

#ifdef UI_HAS_SETPOINT
if (ui_Setpoint_Up)    lv_obj_add_event_cb(ui_Setpoint_Up,    on_setpoint_up_cb,   LV_EVENT_CLICKED, NULL);
if (ui_Setpoint_Down)  lv_obj_add_event_cb(ui_Setpoint_Down,  on_setpoint_down_cb, LV_EVENT_CLICKED, NULL);
if (ui_Setpoint_Slider){
  lv_obj_add_event_cb(ui_Setpoint_Slider, on_setpoint_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);
  lv_obj_add_event_cb(ui_Setpoint_Slider, on_setpoint_slider_cb, LV_EVENT_RELEASED,      NULL);
}
#endif

// ---------------- I2C + SHT31 ----------------
Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
sht_ok = sht31.begin(0x44);
if (!sht_ok) sht_ok = sht31.begin(0x45);
// Immediate first sample so UI/MQTT seed instantly (no 30s wait)
if (sht_ok) {
  poll_sht31();           // blocking first read
  last_sht_ms = millis(); // schedule next read in SHT_PERIOD_MS
} else {
  last_sht_ms = millis(); // avoid hammering if sensor absent
}

// ---------------- HRV UART + handshake ----------------
HRV.begin(1200, SERIAL_8N1, HRV_RX_PIN, HRV_TX_PIN);
boot_handshake();

// ---------------- Control mode startup ----------------
manual_hold_until_ms = 0;
last_auto_percent = -1;

if (power_off) {
  set_boost_button_enabled(false);
  set_slider_enabled(false);
  set_setpoint_enabled(false);
  reflect_power_button_state();

  target_percent = 0;
  send_fan_now(0);
  reflect_off_ui_state();
} else {
  set_boost_button_enabled(true);
  set_slider_enabled(true);
  set_setpoint_enabled(true);
  reflect_power_button_state();

  if (auto_mode) {
    auto_control_task(true);
  } else {
    if (target_percent <= 0) {
      target_percent = (last_nonzero_percent > 0) ? last_nonzero_percent : 30;
    }

    if (target_percent > 0) {
      last_nonzero_percent = target_percent;
      prefs.putInt(KEY_LAST_NONZERO, last_nonzero_percent);
    }

    prefs.putInt(KEY_TARGET_PCT, target_percent);
    send_fan_now(target_percent);
    reflect_fan_percent_on_ui(target_percent);
  }
}

// ---------------- Filter: publish + SD mirror once ----------------
publish_filter_life_now();
sd_sync_filter_days("boot");

// Reflect fan % on UI and filter text at boot
if (power_off) {
  reflect_off_ui_state();
} else {
  reflect_fan_percent_on_ui(target_percent);
}
{
  int lifePct = (int)lround(hrv_days_remaining * 100.0 / 730.0);
  set_filter_text_by_pct(lifePct);
}

}


static void toast_init_styles_once() {
  if (toast_styles_inited) return;
  toast_styles_inited = true;
  lv_style_init(&toast_style_red);
  lv_style_set_text_color(&toast_style_red, lv_palette_main(LV_PALETTE_RED));
}




static void toast_tick(lv_timer_t * /*t*/) {
  if (!ui_Burn_Toast_Runtime_Time_Value) return;

  uint32_t now = millis();
  int32_t  rem_ms = (int32_t)toast_end_ms - (int32_t)now;
  if (rem_ms < 0) rem_ms = 0;

  uint32_t rem_secs = (uint32_t)(rem_ms / 1000U);
  static uint32_t prev_secs = UINT32_MAX;   // force first update

  // Only touch the UI when the number of seconds actually changes
  if (rem_secs != prev_secs) {
    prev_secs = rem_secs;
    toast_update_label(rem_secs > 0, rem_secs);
  }

  // Stop the timer when finished (saves cycles and SPI)
  if (rem_secs == 0 && toast_timer) {
    lv_timer_pause(toast_timer);
  }
}


// Update the label safely; show mm:ss and make it red while active.
// Red style is applied/removed once; text changes only when seconds change.
static void toast_update_label(bool active, uint32_t secs_remaining) {
  if (!ui_Burn_Toast_Runtime_Time_Value) return;

  if (!toast_old_color_saved) {
    toast_old_color = lv_obj_get_style_text_color(
        ui_Burn_Toast_Runtime_Time_Value, LV_PART_MAIN | LV_STATE_DEFAULT);
    toast_old_color_saved = true;
  }

  if (active) {
    toast_init_styles_once();
    if (!toast_label_is_red) {
      lv_obj_add_style(ui_Burn_Toast_Runtime_Time_Value, &toast_style_red, LV_PART_MAIN);
      toast_label_is_red = true;
    }
    uint32_t mm = secs_remaining / 60;
    uint32_t ss = secs_remaining % 60;
    lv_label_set_text_fmt(ui_Burn_Toast_Runtime_Time_Value, "%02u:%02u", mm, ss);
  } else {
    if (toast_label_is_red) {
      lv_obj_remove_style(ui_Burn_Toast_Runtime_Time_Value, &toast_style_red, LV_PART_MAIN);
      toast_label_is_red = false;
    }
    lv_obj_set_style_text_color(ui_Burn_Toast_Runtime_Time_Value, toast_old_color,
                                LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_label_set_text(ui_Burn_Toast_Runtime_Time_Value, "--:--");
  }
}

void loop(){
  lv_timer_handler(); delay(5);
  service_filter_daily_decrement();
  service_setpoint_sd_flush();        // flush setpoint to SD after debounce
  service_status_hourly();            // hourly status snapshot to SD

  // service the software buzzer
  beep_service();

  wifi_loop_task();     // brings up STA or AP, then web/mDNS
  mqtt_loop_task();     // only runs when STA connected
  if (web_started) web.handleClient();

  process_uart();

  // probe for roof until we see a 0x30 frame once
  if (!got_roof_once && millis() - last_probe_ms > 2000) {
    last_probe_ms = millis();
    send2(0x33, 0xC3); delay(50); send2(0x43, 0xC3);
  }

  if (sht_ok && millis()-last_sht_ms >= SHT_PERIOD_MS){
    last_sht_ms = millis();
    poll_sht31();
  }

  // keepalive to HRV (quiet: keeps controller alive without MQTT spam)
  if (millis()-last_sent_ms > 5000) send_fan_quiet(target_percent);

  // Burnt Toast timeout
  if (boost_active && (int32_t)(millis()-boost_end_ms)>=0) stop_burnt_toast();

  // Sensor timeouts → show 0 on UI
  if (!sht_ok && millis()-ts_house>sensor_timeout_ms && ui_House_Temp_Value) ui_set_label_text(ui_House_Temp_Value,"0");
  if (millis()-ts_roof>sensor_timeout_ms && ui_Roof_Temp_Value) ui_set_label_text(ui_Roof_Temp_Value,"0");
  // use ts_house_hum for humidity, not ts_house
  if (!sht_ok && millis()-ts_house_hum>sensor_timeout_ms && ui_House_Humidity_Value) ui_set_label_text(ui_House_Humidity_Value,"0");

  // Auto control from setpoint (respects power/boost/manual)
  auto_control_task(false);

  // Publish remaining Burnt Toast seconds over MQTT (retained)
  int br = boost_remaining_s();
  if (mqtt.connected() && (br != last_boost_pub_s)) {
    mqtt.publish(T_BOOST_REMAIN_S, String(br).c_str(), true);
    last_boost_pub_s = br;
  }

  // Periodically refresh icon state (avoids adding calls everywhere)
  static uint32_t last_icon_update_ms = 0;
  if (millis() - last_icon_update_ms >= 250) {
    last_icon_update_ms = millis();
    update_all_icons();
  }

  // --- Auto return to Home after 15s of no touches (only if not already on Home) ---
  {
    uint32_t now = millis();
    if (lv_scr_act() != ui_Home_Screen &&
        (int32_t)(now - last_ui_touch_ms) >= (int32_t)IDLE_TO_HOME_MS) {
      go_home_now();
      // Optional: reset the timer so we don't bounce again immediately
      last_ui_touch_ms = now;
    }
  }


  // Periodic info refresh (IP/MAC/MQTT/filter text)
  static uint32_t last_info_ms = 0;
  if (millis() - last_info_ms >= 1000) {
    last_info_ms = millis();
    update_info_labels();
  }

  // Clock
  if (millis()-last_clock_ms>=1000){
    last_clock_ms=millis();
    update_clock_ui_once();
  }
}

static_assert(sizeof(lv_color_t)==2, "LV_COLOR_DEPTH must be 16");
