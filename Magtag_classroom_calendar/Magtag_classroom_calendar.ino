/*
 * MagTag Classroom Calendar & Weather / News Display
 * Adapted from 4.2_Eink_calendar for Adafruit MagTag (ESP32-S2, 2.9" 296x128 4-level grayscale)
 *
 * Features:
 *  - Dead-reckoning clock via ESP32-S2 RTC (NTP resync only on full WiFi fetch)
 *  - Partial refresh every minute for the clock (no WiFi) to save battery
 *  - Full grayscale refresh every FULL_UPDATE_INTERVAL_MINUTES
 *  - Ongoing event in largest font; upcoming events in smaller font
 *  - Outdoor temp (Open-Meteo), indoor temp/humidity (SHT41), AM/MID/PM forecast
 *  - Battery voltage only (no %) + last full update timestamp
 *  - "Ode to Joy" alarm 3 minutes before the ongoing event ends
 *  - LIS3DH orientation modes:
 *      * Landscape: Calendar + weather/battery panel
 *      * Portrait (vertical) + button: Multi-day weather forecast
 *      * Upside down + buttons:
 *          BTN_1: Guardian World News (top 3 + logo)
 *          BTN_2: Guardian World News (next 3)
 *          BTN_3 / BTN_4: Swedish news via texttv.se API
 */

#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <time.h>
#include <sys/time.h>

#include <Adafruit_ThinkInk.h>
#include <Adafruit_LIS3DH.h>
#include <Adafruit_SHT4x.h>

#include "config.h"
#include "icons.h"
#include "melody.h"

#if __has_include("secrets.h")
  #include "secrets.h"
#else
  #include "secrets.h.example"
  #warning "Using secrets.h.example — copy to secrets.h with your real credentials."
#endif

// Optional custom Special Elite Latin-1 GFX fonts (see README.md for conversion).
// Uncomment once you place the generated .h files in this folder:
// #include "SpecialElite_6pt.h"
// #include "SpecialElite_9pt.h"
// #include "SpecialElite_12pt.h"

// Adafruit MagTag 2.9" 4-level grayscale display pins
#define EPD_CS      8
#define EPD_DC      7
#define EPD_RESET   6
#define EPD_BUSY    5

ThinkInk_290_Grayscale4_T5 display(EPD_DC, EPD_RESET, EPD_CS, -1, EPD_BUSY);
Adafruit_LIS3DH lis = Adafruit_LIS3DH();
Adafruit_SHT4x sht4 = Adafruit_SHT4x();

// =============================================================================
// RTC-Persisted State (survives ESP32-S2 deep sleep)
// =============================================================================
struct CalendarEvent {
  char title[MAX_TITLE_LEN];
  char startHHMM[MAX_TIME_LEN];
  char endHHMM[MAX_TIME_LEN];
  int startMinOfDay;
  int endMinOfDay;
};

struct DayForecast {
  char dow[4];
  float tempMax;
  float tempMin;
  int wmoCode;
};

struct RtcState {
  bool valid;
  uint32_t updateCount;
  time_t lastFullUpdateEpoch;
  char lastUpdateHHMM[6];
  float batteryVoltage;
  float indoorTempC;
  float indoorRH;
  float outdoorTempC;
  float amTempC, midTempC, pmTempC;
  int amWmo, midWmo, pmWmo;
  DayForecast days[5];
  int eventCount;
  CalendarEvent events[MAX_EVENTS];
  int lastAlarmEventStart;
  char guardianHeadlines[MAX_HEADLINES][MAX_HEADLINE_LEN];
  int guardianCount;
  char svtHeadlines[MAX_HEADLINES][MAX_HEADLINE_LEN];
  int svtCount;
};

RTC_DATA_ATTR RtcState rtcState;

enum OrientationMode : uint8_t {
  ORIENT_LANDSCAPE = 0,
  ORIENT_PORTRAIT  = 1,
  ORIENT_UPSIDE_DOWN = 2
};

// =============================================================================
// Helpers
// =============================================================================
String utf8ToLatin1(const String &in) {
  String out;
  out.reserve(in.length());
  for (size_t i = 0; i < in.length(); i++) {
    uint8_t c = (uint8_t)in[i];
    if (c < 0x80) {
      out += (char)c;
    } else if ((c & 0xE0) == 0xC0 && i + 1 < in.length()) {
      uint8_t c2 = (uint8_t)in[++i];
      uint16_t cp = ((c & 0x1F) << 6) | (c2 & 0x3F);
      out += (cp <= 0xFF) ? (char)cp : '?';
    } else {
      out += '?';
    }
  }
  return out;
}

float readBatteryVoltage() {
  analogReadResolution(12);
  uint32_t sum = 0;
  for (int i = 0; i < 8; i++) {
    sum += analogRead(BATT_MONITOR_PIN);
    delay(2);
  }
  float avg = sum / 8.0f;
  // MagTag uses a 2:1 voltage divider on a 3.3V reference
  return (avg / 4095.0f) * 3.3f * 2.0f;
}

int parseHHMMToMin(const char *hhmm) {
  if (!hhmm || strlen(hhmm) < 5) return -1;
  int h = (hhmm[0] - '0') * 10 + (hhmm[1] - '0');
  int m = (hhmm[3] - '0') * 10 + (hhmm[4] - '0');
  return h * 60 + m;
}

void applyTestDateTimeIfEnabled() {
#if USE_TEST_DATETIME
  struct tm t = {};
  t.tm_year = TEST_YEAR - 1900;
  t.tm_mon  = TEST_MONTH - 1;
  t.tm_mday = TEST_DAY;
  t.tm_hour = TEST_HOUR;
  t.tm_min  = TEST_MINUTE;
  t.tm_sec  = TEST_SECOND;
  time_t epoch = mktime(&t);
  struct timeval tv = { .tv_sec = epoch, .tv_usec = 0 };
  settimeofday(&tv, nullptr);
#endif
}

OrientationMode detectOrientation() {
  if (!lis.begin(LIS3DH_I2C_ADDR)) {
    return ORIENT_LANDSCAPE;
  }
  lis.setRange(LIS3DH_RANGE_2_G);
  sensors_event_t evt;
  lis.getEvent(&evt);
  float ax = evt.acceleration.x;
  float ay = evt.acceleration.y;
  if (fabsf(ax) > fabsf(ay)) {
    return ORIENT_PORTRAIT;
  }
  if (ay < -4.0f) {
    return ORIENT_UPSIDE_DOWN;
  }
  return ORIENT_LANDSCAPE;
}

int checkPressedButton() {
  const int pins[] = { BTN_1, BTN_2, BTN_3, BTN_4 };
  for (int i = 0; i < 4; i++) {
    pinMode(pins[i], INPUT_PULLUP);
    if (digitalRead(pins[i]) == LOW) {
      return i + 1;
    }
  }
  return 0;
}

void readIndoorSensor() {
  if (!sht4.begin(&Wire)) {
    return;
  }
  sht4.setPrecision(SHT4X_HIGH_PRECISION);
  sensors_event_t humidity, temp;
  if (sht4.getEvent(&humidity, &temp)) {
    rtcState.indoorTempC = temp.temperature;
    rtcState.indoorRH = humidity.relative_humidity;
  }
}

bool connectWiFi(uint32_t timeoutMs = 15000) {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) {
    delay(250);
  }
  return WiFi.status() == WL_CONNECTED;
}

void syncNtpTime() {
#if USE_TEST_DATETIME
  applyTestDateTimeIfEnabled();
  return;
#endif
  configTzTime(TZ_INFO, NTP_SERVER);
  struct tm ti;
  for (int i = 0; i < 20; i++) {
    if (getLocalTime(&ti, 500)) break;
  }
}

void fetchWeather() {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  String url = String("https://api.open-meteo.com/v1/forecast?latitude=") +
               String(WEATHER_LAT, 4) + "&longitude=" + String(WEATHER_LON, 4) +
               "&current=temperature_2m,weather_code" +
               "&hourly=temperature_2m,weather_code" +
               "&daily=weather_code,temperature_2m_max,temperature_2m_min" +
               "&timezone=auto&forecast_days=5";
  if (!http.begin(client, url)) return;
  if (http.GET() == 200) {
    StaticJsonDocument<16384> doc;
    if (!deserializeJson(doc, http.getStream())) {
      rtcState.outdoorTempC = doc["current"]["temperature_2m"] | 0.0f;
      // AM (~08:00), Midday (~12:00), PM (~17:00)
      rtcState.amTempC  = doc["hourly"]["temperature_2m"][8]  | 0.0f;
      rtcState.midTempC = doc["hourly"]["temperature_2m"][12] | 0.0f;
      rtcState.pmTempC  = doc["hourly"]["temperature_2m"][17] | 0.0f;
      rtcState.amWmo    = doc["hourly"]["weather_code"][8]    | 0;
      rtcState.midWmo   = doc["hourly"]["weather_code"][12]   | 0;
      rtcState.pmWmo    = doc["hourly"]["weather_code"][17]   | 0;

      const char *dowNames[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
      time_t now;
      time(&now);
      struct tm *lt = localtime(&now);
      int todayWday = lt ? lt->tm_wday : 0;

      for (int i = 0; i < 5; i++) {
        strncpy(rtcState.days[i].dow, dowNames[(todayWday + i) % 7], 3);
        rtcState.days[i].dow[3] = '\0';
        rtcState.days[i].tempMax = doc["daily"]["temperature_2m_max"][i] | 0.0f;
        rtcState.days[i].tempMin = doc["daily"]["temperature_2m_min"][i] | 0.0f;
        rtcState.days[i].wmoCode = doc["daily"]["weather_code"][i] | 0;
      }
    }
  }
  http.end();
}

void fetchCalendar() {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  String url = String(CALENDAR_URL);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, url)) return;
  if (http.GET() == 200) {
    StaticJsonDocument<8192> doc;
    if (!deserializeJson(doc, http.getStream())) {
      JsonArray arr = doc.is<JsonArray>() ? doc.as<JsonArray>() : doc["events"].as<JsonArray>();
      rtcState.eventCount = 0;
      for (JsonObject ev : arr) {
        if (rtcState.eventCount >= MAX_EVENTS) break;
        const char *title = ev["title"] | "";
        const char *loc   = ev["location"] | "";
        if (strlen(FILTER_LOCATION) > 0 && strstr(loc, FILTER_LOCATION) == nullptr &&
            strstr(title, FILTER_LOCATION) == nullptr) {
          continue;
        }
        CalendarEvent &dst = rtcState.events[rtcState.eventCount++];
        String clean = utf8ToLatin1(String(title));
        if (strlen(FILTER_LOCATION) > 0) clean.replace(FILTER_LOCATION, "");
        clean.trim();
        strncpy(dst.title, clean.c_str(), MAX_TITLE_LEN - 1);
        dst.title[MAX_TITLE_LEN - 1] = '\0';
        strncpy(dst.startHHMM, ev["start"] | "00:00", MAX_TIME_LEN - 1);
        strncpy(dst.endHHMM,   ev["end"]   | "00:00", MAX_TIME_LEN - 1);
        dst.startHHMM[MAX_TIME_LEN - 1] = '\0';
        dst.endHHMM[MAX_TIME_LEN - 1] = '\0';
        dst.startMinOfDay = parseHHMMToMin(dst.startHHMM);
        dst.endMinOfDay   = parseHHMMToMin(dst.endHHMM);
      }
    }
  }
  http.end();
}

void fetchGuardianHeadlines() {
  if (String(GUARDIAN_API_KEY) == "YOUR_GUARDIAN_API_KEY") return;
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  String url = String("https://content.guardianapis.com/world?page-size=6&api-key=") +
               GUARDIAN_API_KEY;
  if (!http.begin(client, url)) return;
  if (http.GET() == 200) {
    StaticJsonDocument<8192> doc;
    if (!deserializeJson(doc, http.getStream())) {
      JsonArray results = doc["response"]["results"].as<JsonArray>();
      rtcState.guardianCount = 0;
      for (JsonObject item : results) {
        if (rtcState.guardianCount >= MAX_HEADLINES) break;
        String t = utf8ToLatin1(String(item["webTitle"] | ""));
        strncpy(rtcState.guardianHeadlines[rtcState.guardianCount++], t.c_str(), MAX_HEADLINE_LEN - 1);
      }
    }
  }
  http.end();
}

void fetchTextTvHeadlines() {
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  // Page 104 = Inrikes / news headlines on SVT Text
  String url = "https://api.texttv.nu/api/get/104?app=magtag_calendar";
  if (!http.begin(client, url)) return;
  if (http.GET() == 200) {
    StaticJsonDocument<8192> doc;
    if (!deserializeJson(doc, http.getStream())) {
      String content = doc[0]["content"][0] | "";
      content = utf8ToLatin1(content);
      rtcState.svtCount = 0;
      int pos = 0;
      while (pos < (int)content.length() && rtcState.svtCount < MAX_HEADLINES) {
        int nl = content.indexOf('\n', pos);
        if (nl < 0) nl = content.length();
        String line = content.substring(pos, nl);
        line.trim();
        if (line.length() > 10) {
          strncpy(rtcState.svtHeadlines[rtcState.svtCount++], line.c_str(), MAX_HEADLINE_LEN - 1);
        }
        pos = nl + 1;
      }
    }
  }
  http.end();
}

// =============================================================================
// Drawing Views
// =============================================================================
void drawClockText(int x, int y) {
  struct tm ti;
  if (!getLocalTime(&ti, 50)) return;
  char buf[6];
  snprintf(buf, sizeof(buf), "%02d:%02d", ti.tm_hour, ti.tm_min);
  display.setTextSize(1);
  display.setTextColor(EPD_BLACK, EPD_WHITE);
  display.setCursor(x, y);
  display.print(buf);
}

void drawMainCalendarView() {
  display.setRotation(1); // Landscape 296x128
  display.clearBuffer();

  // Outer borders matching the reference style
  display.drawRoundRect(2, 2, LEFT_PANEL_W - 4, SCREEN_H - 4, 4, EPD_BLACK);
  display.drawRoundRect(RIGHT_PANEL_X + 2, 2, RIGHT_PANEL_W - 4, SCREEN_H - 4, 4, EPD_BLACK);

  struct tm ti;
  getLocalTime(&ti, 50);
  int nowMin = ti.tm_hour * 60 + ti.tm_min;

  // Header & small clock in left panel
  display.setTextColor(EPD_BLACK);
  display.setTextSize(1);
  display.setCursor(8, 6);
  display.print("SCHEDULE");
  drawClockText(LEFT_PANEL_W - 38, 6);
  display.drawLine(4, 17, LEFT_PANEL_W - 4, 17, EPD_DARK);

  // Find ongoing event (gets the BIGGEST font)
  int ongoingIdx = -1;
  for (int i = 0; i < rtcState.eventCount; i++) {
    if (nowMin >= rtcState.events[i].startMinOfDay && nowMin < rtcState.events[i].endMinOfDay) {
      ongoingIdx = i;
      break;
    }
  }

  int y = 22;
  if (ongoingIdx >= 0) {
    CalendarEvent &ev = rtcState.events[ongoingIdx];
    display.setTextColor(EPD_BLACK);
    display.setTextSize(2);
    display.setCursor(8, y);
    // Truncate neatly for 2x built-in font (~14 chars across 168px)
    char shortTitle[15];
    strncpy(shortTitle, ev.title, 14);
    shortTitle[14] = '\0';
    display.print(shortTitle);
    y += 18;

    display.setTextSize(1);
    display.setTextColor(EPD_DARK);
    display.setCursor(8, y);
    display.printf("%s-%s", ev.startHHMM, ev.endHHMM);
    y += 12;
    display.drawLine(6, y, LEFT_PANEL_W - 6, y, EPD_LIGHT);
    y += 5;
  }

  // Upcoming events list (smaller font)
  display.setTextSize(1);
  display.setTextColor(EPD_BLACK);
  int drawn = 0;
  for (int i = 0; i < rtcState.eventCount && y < SCREEN_H - 12 && drawn < 5; i++) {
    if (i == ongoingIdx) continue;
    if (rtcState.events[i].endMinOfDay <= nowMin) continue;
    display.setCursor(8, y);
    display.printf("%s ", rtcState.events[i].startHHMM);
    char t[22];
    strncpy(t, rtcState.events[i].title, 21);
    t[21] = '\0';
    display.print(t);
    y += 11;
    drawn++;
  }
  if (drawn == 0 && ongoingIdx < 0) {
    display.setCursor(8, y + 6);
    display.print("No more events today");
  }

  // Right panel: Outdoor / Indoor temps
  int rx = RIGHT_PANEL_X + 8;
  display.setTextSize(1);
  display.setTextColor(EPD_BLACK);
  display.setCursor(rx, 6);
  display.printf("OUT %.1fC", rtcState.outdoorTempC);
  display.setCursor(rx, 17);
  display.printf("IN  %.1fC", rtcState.indoorTempC);
  display.drawLine(RIGHT_PANEL_X + 4, 28, SCREEN_W - 4, 28, EPD_DARK);

  // AM / MID / PM rows with grayscale weather icons
  const char *labels[] = { "AM ", "MID", "PM " };
  float temps[] = { rtcState.amTempC, rtcState.midTempC, rtcState.pmTempC };
  int wmos[] = { rtcState.amWmo, rtcState.midWmo, rtcState.pmWmo };
  for (int i = 0; i < 3; i++) {
    int ry = 33 + i * 22;
    display.setCursor(rx, ry + 6);
    display.setTextColor(EPD_BLACK);
    display.print(labels[i]);
    drawWeatherIcon(display, wmoToIconId(wmos[i]), rx + 26, ry, 20, EPD_BLACK, EPD_DARK, EPD_LIGHT);
    display.setCursor(rx + 54, ry + 6);
    display.printf("%.0fC", temps[i]);
  }

  // Bottom of right panel: Battery voltage ONLY + last update time
  display.drawLine(RIGHT_PANEL_X + 4, 100, SCREEN_W - 4, 100, EPD_DARK);
  display.setCursor(rx, 104);
  display.setTextColor(EPD_BLACK);
  display.printf("BAT %.2fV", rtcState.batteryVoltage);
  display.setCursor(rx, 114);
  display.setTextColor(EPD_DARK);
  display.printf("UPD %s", rtcState.lastUpdateHHMM);

  display.display();
}

void drawVerticalForecastView() {
  display.setRotation(0); // Portrait 128x296
  display.clearBuffer();

  display.drawRoundRect(2, 2, 124, 292, 4, EPD_BLACK);
  display.setTextSize(1);
  display.setTextColor(EPD_BLACK);
  display.setCursor(10, 8);
  display.print("FORECAST");
  drawClockText(86, 8);
  display.drawLine(4, 20, 124, 20, EPD_DARK);

  for (int i = 0; i < 5; i++) {
    int y = 28 + i * 48;
    display.setCursor(10, y + 12);
    display.setTextColor(EPD_BLACK);
    display.print(rtcState.days[i].dow);
    drawWeatherIcon(display, wmoToIconId(rtcState.days[i].wmoCode), 38, y, 28, EPD_BLACK, EPD_DARK, EPD_LIGHT);
    display.setCursor(74, y + 6);
    display.printf("%.0fC", rtcState.days[i].tempMax);
    display.setCursor(74, y + 18);
    display.setTextColor(EPD_DARK);
    display.printf("%.0fC", rtcState.days[i].tempMin);
    if (i < 4) display.drawLine(8, y + 40, 120, y + 40, EPD_LIGHT);
  }

  display.setCursor(10, 274);
  display.setTextColor(EPD_BLACK);
  display.printf("%.2fV  UPD %s", rtcState.batteryVoltage, rtcState.lastUpdateHHMM);

  display.display();
}

void drawNewsView(bool isGuardian, int pageOffset) {
  display.setRotation(3); // Upside down landscape 296x128
  display.clearBuffer();

  display.drawRoundRect(2, 2, SCREEN_W - 4, SCREEN_H - 4, 4, EPD_BLACK);
  if (isGuardian) {
    drawGuardianLogo(display, 8, 5, EPD_BLACK, EPD_WHITE);
    display.setTextColor(EPD_BLACK);
    display.setTextSize(1);
    display.setCursor(28, 9);
    display.print("THE GUARDIAN - WORLD");
  } else {
    display.setTextColor(EPD_BLACK);
    display.setTextSize(1);
    display.setCursor(8, 9);
    display.print("SVT TEXT / NYHETER");
  }
  drawClockText(SCREEN_W - 38, 9);
  display.drawLine(4, 24, SCREEN_W - 4, 24, EPD_DARK);

  int count = isGuardian ? rtcState.guardianCount : rtcState.svtCount;
  int y = 30;
  for (int i = pageOffset; i < pageOffset + 3 && i < count; i++) {
    const char *hl = isGuardian ? rtcState.guardianHeadlines[i] : rtcState.svtHeadlines[i];
    display.setCursor(8, y);
    display.setTextColor(EPD_BLACK);
    char line1[46], line2[46];
    strncpy(line1, hl, 45); line1[45] = '\0';
    display.print(line1);
    if (strlen(hl) > 45) {
      strncpy(line2, hl + 45, 45); line2[45] = '\0';
      display.setCursor(8, y + 10);
      display.setTextColor(EPD_DARK);
      display.print(line2);
    }
    y += 28;
    if (i < pageOffset + 2) display.drawLine(8, y - 4, SCREEN_W - 8, y - 4, EPD_LIGHT);
  }

  display.setCursor(8, SCREEN_H - 12);
  display.setTextColor(EPD_DARK);
  display.printf("%.2fV  UPD %s", rtcState.batteryVoltage, rtcState.lastUpdateHHMM);

  display.display();
}

// =============================================================================
// Alarm Check (3 minutes before ongoing event ends)
// =============================================================================
void checkAlarm() {
  struct tm ti;
  if (!getLocalTime(&ti, 50)) return;
  int nowMin = ti.tm_hour * 60 + ti.tm_min;
  for (int i = 0; i < rtcState.eventCount; i++) {
    int alarmMin = rtcState.events[i].endMinOfDay - ALARM_MINUTES_BEFORE_END;
    if (nowMin == alarmMin && rtcState.lastAlarmEventStart != rtcState.events[i].startMinOfDay) {
      rtcState.lastAlarmEventStart = rtcState.events[i].startMinOfDay;
      playOdeToJoy();
      break;
    }
  }
}

void enterDeepSleepUntilNextMinute() {
  struct tm ti;
  int sleepSec = 60;
  if (getLocalTime(&ti, 50)) {
    sleepSec = 60 - ti.tm_sec;
    if (sleepSec < 5) sleepSec += 60;
  }
  esp_sleep_enable_timer_wakeup((uint64_t)sleepSec * 1000000ULL);
  // Wake on any of the 4 buttons (EXT1 low)
  uint64_t btnMask = (1ULL << BTN_1) | (1ULL << BTN_2) | (1ULL << BTN_3) | (1ULL << BTN_4);
  esp_sleep_enable_ext1_wakeup(btnMask, ESP_EXT1_WAKEUP_ALL_LOW);
  esp_deep_sleep_start();
}

// =============================================================================
// Setup & Main Run (single wake cycle)
// =============================================================================
void setup() {
  Serial.begin(115200);
  Wire.begin();

  // Disable NeoPixels to save power
  pinMode(NEOPIXEL_POWER_PIN, OUTPUT);
  digitalWrite(NEOPIXEL_POWER_PIN, HIGH);

  applyTestDateTimeIfEnabled();

  display.begin(THINKINK_GRAYSCALE4);

  rtcState.batteryVoltage = readBatteryVoltage();
  readIndoorSensor();

  time_t nowEpoch;
  time(&nowEpoch);

  bool needFullUpdate = !rtcState.valid ||
                        (nowEpoch - rtcState.lastFullUpdateEpoch) >= (FULL_UPDATE_INTERVAL_MINUTES * 60);

  if (needFullUpdate) {
    if (connectWiFi()) {
      syncNtpTime();
      fetchWeather();
      fetchCalendar();
      fetchGuardianHeadlines();
      fetchTextTvHeadlines();
      WiFi.disconnect(true);
      WiFi.mode(WIFI_OFF);

      time(&rtcState.lastFullUpdateEpoch);
      struct tm ti;
      if (getLocalTime(&ti, 50)) {
        snprintf(rtcState.lastUpdateHHMM, sizeof(rtcState.lastUpdateHHMM), "%02d:%02d", ti.tm_hour, ti.tm_min);
      }
      rtcState.valid = true;
      rtcState.updateCount++;
    }
  }

  checkAlarm();

  OrientationMode orient = detectOrientation();
  int btn = checkPressedButton();

  if (orient == ORIENT_PORTRAIT && btn > 0) {
    drawVerticalForecastView();
  } else if (orient == ORIENT_UPSIDE_DOWN) {
    if (btn == 1)      drawNewsView(true, 0);
    else if (btn == 2) drawNewsView(true, 3);
    else if (btn == 3) drawNewsView(false, 0);
    else if (btn == 4) drawNewsView(false, 3);
    else               drawNewsView(true, 0);
  } else {
    drawMainCalendarView();
  }

  enterDeepSleepUntilNextMinute();
}

void loop() {
  // Never reached; ESP32-S2 wakes into setup() from deep sleep.
}
