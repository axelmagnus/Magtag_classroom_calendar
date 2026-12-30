/*
 * MagTag Classroom Calendar & Weather / News Display
 * Adapted from 4.2_Eink_calendar for Adafruit MagTag (ESP32-S2, 2.9" 296x128 4-level grayscale)
 *
 * Features:
 *  - Dead-reckoning clock via ESP32-S2 RTC (NTP resync only on full WiFi fetch)
 *  - Partial refresh every minute for the clock (no WiFi) to save battery
 *  - Full grayscale refresh every FULL_UPDATE_INTERVAL_MINUTES
 *  - Ongoing event (or the next one, between events) in largest font; the rest in smaller font
 *  - Outdoor temp (Open-Meteo), indoor temp/humidity (SHT41), next 08/12/16 forecast
 *  - Battery voltage only (no %) + last full update timestamp
 *  - "Ode to Joy" + NeoPixel alarm 3 minutes before an event starts (blue) and ends (orange)
 *  - Buttons choose the view:
 *      * BTN_1 (D15): Calendar
 *      * BTN_2 (D14): Guardian World News (press again for more)
 *      * BTN_3 (D12): SVT Text news (press again for more)
 *      * BTN_4 (D11): 5-day forecast
 *  - Turned on either side (LIS3DH): 5-day forecast in portrait
 */

#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <time.h>
#include <sys/time.h>
#include <driver/rtc_io.h>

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

// Custom 8-bit Latin-1 Special Elite GFX fonts
#include "fonts/SpecialElite_Regular6pt8b.h"
#include "fonts/SpecialElite_Regular9pt8b.h"
#include "fonts/SpecialElite_Regular16pt8b.h"

// Adafruit MagTag 2.9" 4-level grayscale display pins
#define EPD_CS 8
#define EPD_DC 7
#define EPD_RESET 6
#define EPD_BUSY 5

ThinkInk_290_Grayscale4_EAAMFGN display(EPD_DC, EPD_RESET, EPD_CS, -1, EPD_BUSY);
Adafruit_LIS3DH lis = Adafruit_LIS3DH();
Adafruit_SHT4x sht4 = Adafruit_SHT4x();

// =============================================================================
// RTC-Persisted State (survives ESP32-S2 deep sleep)
// =============================================================================
struct CalendarEvent
{
  char title[MAX_TITLE_LEN];
  char startHHMM[MAX_TIME_LEN];
  char endHHMM[MAX_TIME_LEN];
  int startMinOfDay;
  int endMinOfDay;
};

struct DayForecast
{
  char dow[4];
  float tempMax;
  float tempMin;
  float feelsMax;
  float feelsMin;
  int pop;        // Max precipitation probability, %
  float precipMm; // Precipitation for the whole day (snow as melted water)
  int wmoCode;
};

// One row per hour in FORECAST_HOUR_1..3 (config.h)
#define FORECAST_SLOTS 3
const int FORECAST_HOURS[FORECAST_SLOTS] = {FORECAST_HOUR_1, FORECAST_HOUR_2, FORECAST_HOUR_3};

struct HourForecast
{
  int hour; // -1 = no data
  float tempC;
  int wmoCode;
};

struct RtcState
{
  bool valid;
  uint32_t updateCount;
  time_t lastFullUpdateEpoch;
  char lastUpdateHHMM[6];
  float batteryVoltage;
  float indoorTempC;
  float indoorRH;
  float outdoorTempC;
  HourForecast slots[FORECAST_SLOTS]; // Next upcoming forecast hours, soonest first
  DayForecast days[5];
  char sunrise[6]; // Today, HH:MM
  char sunset[6];
  int eventCount;
  CalendarEvent events[MAX_EVENTS];
  int32_t lastAlarmKey; // Day and minute of the last alarm, so none is played twice
  char guardianHeadlines[MAX_HEADLINES][MAX_HEADLINE_LEN];
  int guardianCount;
  char svtHeadlines[MAX_HEADLINES][MAX_HEADLINE_LEN];
  int svtCount;
  uint8_t view;      // ViewId picked with the buttons
  int newsStart;     // First headline on the current news page
  int nextNewsStart; // First headline on the page after that
};

RTC_DATA_ATTR RtcState rtcState;

// Rotation the screen was last drawn with (0 = landscape, 1/3 = portrait)
RTC_DATA_ATTR int shownRotation = 0;

enum ViewId : uint8_t
{
  VIEW_CALENDAR = 0, // BTN_1 (also the default after power-on)
  VIEW_GUARDIAN = 1, // BTN_2
  VIEW_SVT = 2,      // BTN_3
  VIEW_FORECAST = 3  // BTN_4
};

// =============================================================================
// Helpers
// =============================================================================
String utf8ToLatin1(const String &in)
{
  String out;
  out.reserve(in.length());
  for (size_t i = 0; i < in.length(); i++)
  {
    uint8_t c = (uint8_t)in[i];
    if (c < 0x80)
    {
      out += (char)c;
    }
    else if ((c & 0xE0) == 0xC0 && i + 1 < in.length())
    {
      uint8_t c2 = (uint8_t)in[++i];
      uint16_t cp = ((c & 0x1F) << 6) | (c2 & 0x3F);
      out += (cp <= 0xFF) ? (char)cp : '?';
    }
    else if ((c & 0xF0) == 0xE0 && i + 2 < in.length())
    {
      uint16_t cp = ((c & 0x0F) << 12) | (((uint8_t)in[i + 1] & 0x3F) << 6) | ((uint8_t)in[i + 2] & 0x3F);
      i += 2;
      // Typographic punctuation (common in news headlines) -> plain ASCII
      if (cp == 0x2018 || cp == 0x2019)
        out += '\'';
      else if (cp == 0x201C || cp == 0x201D)
        out += '"';
      else if (cp >= 0x2010 && cp <= 0x2015)
        out += '-';
      else if (cp == 0x2026)
        out += "...";
      else
        out += '?';
    }
    else
    {
      out += '?';
    }
  }
  return out;
}

float readBatteryVoltage()
{
  uint32_t sumMv = 0;
  for (int i = 0; i < 8; i++)
  {
    sumMv += analogReadMilliVolts(BATT_MONITOR_PIN);
    delay(2);
  }
  float avgMv = sumMv / 8.0f;
  // MagTag has a 2:1 voltage divider on BATT_MONITOR_PIN
  return (avgMv * 2.0f) / 1000.0f;
}

int parseHHMMToMin(const char *hhmm)
{
  if (!hhmm || strlen(hhmm) < 5)
    return -1;
  int h = (hhmm[0] - '0') * 10 + (hhmm[1] - '0');
  int m = (hhmm[3] - '0') * 10 + (hhmm[4] - '0');
  return h * 60 + m;
}

void applyTestDateTimeIfEnabled()
{
#if USE_TEST_DATETIME
  struct tm t = {};
  t.tm_year = TEST_YEAR - 1900;
  t.tm_mon = TEST_MONTH - 1;
  t.tm_mday = TEST_DAY;
  t.tm_hour = TEST_HOUR;
  t.tm_min = TEST_MINUTE;
  t.tm_sec = TEST_SECOND;
  time_t epoch = mktime(&t);
  struct timeval tv = {.tv_sec = epoch, .tv_usec = 0};
  settimeofday(&tv, nullptr);
#endif
}

// Returns the display rotation for portrait (1 or 3, depending on which side the
// MagTag stands on), or 0 when it is in landscape or lying flat.
// Axis mapping from Adafruit's MagTag shipping_demo.
int detectRotation()
{
  static bool ready = false;
  if (!ready)
  {
    ready = lis.begin(LIS3DH_I2C_ADDR);
    if (!ready)
      return 0;
    lis.setRange(LIS3DH_RANGE_2_G);
    delay(30); // Let the first sample arrive
  }
  sensors_event_t evt;
  lis.getEvent(&evt);
  float ax = evt.acceleration.x;
  float ay = evt.acceleration.y;
  if (fabsf(ay) < 5.0f)
  {
    if (ax < -5.0f)
      return 1;
    if (ax > 5.0f)
      return 3;
  }
  return 0;
}

const uint8_t BUTTON_PINS[4] = {BTN_1, BTN_2, BTN_3, BTN_4};

// Last pressed button (1-4), set by interrupt so presses made while the screen
// refreshes or WiFi is busy are not lost.
volatile uint8_t pendingButton = 0;
volatile uint32_t lastButtonEdgeMs[4] = {0, 0, 0, 0};

void IRAM_ATTR onButtonEdge(void *arg)
{
  int i = (int)(intptr_t)arg;
  uint32_t now = millis();
  // A press is a falling edge after 50 ms of quiet (debounce)
  if (digitalRead(BUTTON_PINS[i]) == LOW && now - lastButtonEdgeMs[i] > 50)
    pendingButton = i + 1;
  lastButtonEdgeMs[i] = now;
}

void setupButtons()
{
  // After a button wake from deep sleep the button is usually released by now,
  // so ask the wake-up controller which one it was.
  uint64_t wakeMask = 0;
  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1)
    wakeMask = esp_sleep_get_ext1_wakeup_status();

  for (int i = 0; i < 4; i++)
  {
    rtc_gpio_deinit((gpio_num_t)BUTTON_PINS[i]);
    pinMode(BUTTON_PINS[i], INPUT_PULLUP);
    if (wakeMask & (1ULL << BUTTON_PINS[i]))
      pendingButton = i + 1;
    attachInterruptArg(BUTTON_PINS[i], onButtonEdge, (void *)(intptr_t)i, CHANGE);
  }
}

int takePressedButton()
{
  noInterrupts();
  int btn = pendingButton;
  pendingButton = 0;
  interrupts();
  return btn;
}

void readIndoorSensor()
{
  if (!sht4.begin(&Wire))
  {
    Serial.println("[MagTag] SHT41 not found on I2C");
    return;
  }
  sht4.setPrecision(SHT4X_HIGH_PRECISION);
  sensors_event_t humidity, temp;
  if (sht4.getEvent(&humidity, &temp))
  {
    rtcState.indoorTempC = temp.temperature;
    rtcState.indoorRH = humidity.relative_humidity;
    Serial.printf("[MagTag] Indoor SHT41: %.1fC  %.0f%% RH\n", rtcState.indoorTempC, rtcState.indoorRH);
  }
}

bool connectWiFi(uint32_t timeoutMs = 15000)
{
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs)
  {
    delay(250);
  }
  return WiFi.status() == WL_CONNECTED;
}

void syncNtpTime()
{
#if USE_TEST_DATETIME
  return; // Test time is set once at boot; don't rewind it on every update
#endif
  configTzTime(TZ_INFO, NTP_SERVER);
  struct tm ti;
  for (int i = 0; i < 20; i++)
  {
    if (getLocalTime(&ti, 500))
      break;
  }
}

// Sets "UPD HH:MM" from the server's own clock, so it is the real time of the
// download even when USE_TEST_DATETIME fakes the device clock.
// Header format: "Wed, 30 Dec 2026 16:23:54 GMT"
void setLastUpdateFromHttpDate(const String &date, int utcOffsetSec)
{
  int h, m;
  if (sscanf(date.c_str(), "%*[^,], %*d %*s %*d %d:%d", &h, &m) != 2)
  {
    Serial.println("[MagTag] No usable Date header; UPD unchanged");
    return;
  }
  int localMin = ((h * 60 + m + utcOffsetSec / 60) % 1440 + 1440) % 1440;
  snprintf(rtcState.lastUpdateHHMM, sizeof(rtcState.lastUpdateHHMM), "%02d:%02d",
           localMin / 60, localMin % 60);
  Serial.printf("[MagTag] UPD (real time): %s\n", rtcState.lastUpdateHHMM);
}

void fetchWeather()
{
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  String url = String("https://api.open-meteo.com/v1/forecast?latitude=") +
               String(WEATHER_LAT, 4) + "&longitude=" + String(WEATHER_LON, 4) +
               "&current=temperature_2m,weather_code" +
               "&hourly=temperature_2m,weather_code&forecast_hours=26" +
               "&daily=weather_code,temperature_2m_max,temperature_2m_min" +
               ",apparent_temperature_max,apparent_temperature_min" +
               ",precipitation_probability_max,precipitation_sum,sunrise,sunset&forecast_days=5" +
               "&timezone=auto";
  if (!http.begin(client, url))
    return;
  const char *wantedHeaders[] = {"Date"};
  http.collectHeaders(wantedHeaders, 1);
  int code = http.GET();
  Serial.printf("[MagTag] Weather HTTP %d\n", code);
  if (code == 200)
  {
    // Use a filter so ArduinoJson only keeps the fields we need (saves RAM).
    StaticJsonDocument<512> filter;
    filter["current"]["temperature_2m"] = true;
    filter["current"]["weather_code"] = true;
    filter["utc_offset_seconds"] = true;
    filter["hourly"]["time"] = true;
    filter["hourly"]["temperature_2m"] = true;
    filter["hourly"]["weather_code"] = true;
    for (const char *key : {"time", "weather_code", "apparent_temperature_max", "apparent_temperature_min",
                            "precipitation_probability_max", "precipitation_sum", "sunrise", "sunset"})
      filter["daily"][key] = true;
    filter["daily"]["temperature_2m_max"] = true;
    filter["daily"]["temperature_2m_min"] = true;

    String body = http.getString();
    DynamicJsonDocument doc(16384);
    DeserializationError err = deserializeJson(doc, body,
                                               DeserializationOption::Filter(filter));
    if (err)
    {
      Serial.printf("[MagTag] Weather JSON err: %s\n", err.c_str());
    }
    else
    {
      setLastUpdateFromHttpDate(http.header("Date"), doc["utc_offset_seconds"] | 0);
      rtcState.outdoorTempC = doc["current"]["temperature_2m"] | 0.0f;
      // The hourly list starts at the current hour, so the first matches are the
      // next upcoming slots; passed hours roll over to tomorrow automatically.
      for (int i = 0; i < FORECAST_SLOTS; i++)
        rtcState.slots[i] = {-1, 0.0f, 0};
      JsonArray times = doc["hourly"]["time"];
      int found = 0;
      for (size_t i = 0; i < times.size() && found < FORECAST_SLOTS; i++)
      {
        const char *t = times[i] | ""; // "YYYY-MM-DDTHH:MM"
        if (strlen(t) < 13)
          continue;
        int hour = atoi(t + 11);
        for (int wanted : FORECAST_HOURS)
        {
          if (hour != wanted)
            continue;
          rtcState.slots[found].hour = hour;
          rtcState.slots[found].tempC = doc["hourly"]["temperature_2m"][i] | 0.0f;
          rtcState.slots[found].wmoCode = doc["hourly"]["weather_code"][i] | 0;
          found++;
          break;
        }
      }

      const char *dowNames[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
      JsonObject daily = doc["daily"];
      for (int i = 0; i < 5; i++)
      {
        DayForecast &d = rtcState.days[i];
        // Weekday from the forecast's own date, so it is right with a test date too
        struct tm t = {};
        const char *date = daily["time"][i] | "";
        d.dow[0] = '\0';
        if (sscanf(date, "%d-%d-%d", &t.tm_year, &t.tm_mon, &t.tm_mday) == 3)
        {
          t.tm_year -= 1900;
          t.tm_mon -= 1;
          t.tm_hour = 12;
          mktime(&t);
          strcpy(d.dow, dowNames[t.tm_wday]);
        }
        d.tempMax = daily["temperature_2m_max"][i] | 0.0f;
        d.tempMin = daily["temperature_2m_min"][i] | 0.0f;
        d.feelsMax = daily["apparent_temperature_max"][i] | 0.0f;
        d.feelsMin = daily["apparent_temperature_min"][i] | 0.0f;
        d.pop = daily["precipitation_probability_max"][i] | 0;
        d.precipMm = daily["precipitation_sum"][i] | 0.0f;
        d.wmoCode = daily["weather_code"][i] | 0;
      }
      // "YYYY-MM-DDTHH:MM" -> "HH:MM"
      const char *rise = daily["sunrise"][0] | "";
      const char *set = daily["sunset"][0] | "";
      strlcpy(rtcState.sunrise, strlen(rise) >= 16 ? rise + 11 : "--:--", sizeof(rtcState.sunrise));
      strlcpy(rtcState.sunset, strlen(set) >= 16 ? set + 11 : "--:--", sizeof(rtcState.sunset));
      Serial.printf("[MagTag] Weather: OUT=%.1fC", rtcState.outdoorTempC);
      for (const HourForecast &f : rtcState.slots)
        Serial.printf(" %02d:00=%.0fC", f.hour, f.tempC);
      Serial.println();
    }
  }
  http.end();
}

void fetchCalendar()
{
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  struct tm ti;
  char dateBuf[11] = "";
  if (getLocalTime(&ti, 50))
  {
    snprintf(dateBuf, sizeof(dateBuf), "%04d-%02d-%02d", ti.tm_year + 1900, ti.tm_mon + 1, ti.tm_mday);
  }
  String url = String(CALENDAR_URL) + "?cals=" + CALENDAR_IDS;
  if (strlen(TEST_CALENDAR_DATE) > 0)
  {
    url += "&date=";
    url += TEST_CALENDAR_DATE;
  }
  else if (USE_TEST_DATETIME && strlen(dateBuf) == 10)
  {
    url += "&date=";
    url += dateBuf;
  }
  if (strlen(FILTER_LOCATION) > 0)
  {
    url += "&loc=";
    url += FILTER_LOCATION;
  }
  Serial.printf("[MagTag] Active date: %s\n", strlen(dateBuf) ? dateBuf : "unknown");
  Serial.printf("[MagTag] Calendar URL: %s\n", url.c_str());
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, url))
    return;
  int code = http.GET();
  Serial.printf("[MagTag] Calendar HTTP %d\n", code);
  if (code == 200)
  {
    String body = http.getString();
    Serial.printf("[MagTag] Calendar body (%d bytes): %.180s\n", body.length(), body.c_str());
    StaticJsonDocument<8192> doc;
    DeserializationError err = deserializeJson(doc, body);
    if (err)
    {
      Serial.printf("[MagTag] Calendar JSON err: %s\n", err.c_str());
    }
    else
    {
      JsonArray arr = doc.is<JsonArray>() ? doc.as<JsonArray>() : doc["events"].as<JsonArray>();
      rtcState.eventCount = 0;
      for (JsonObject ev : arr)
      {
        if (rtcState.eventCount >= MAX_EVENTS)
          break;
        const char *title = ev["title"] | "";
        const char *loc = ev["location"] | "";
        if (strlen(FILTER_LOCATION) > 0 && strstr(loc, FILTER_LOCATION) == nullptr &&
            strstr(title, FILTER_LOCATION) == nullptr)
        {
          continue;
        }
        CalendarEvent &dst = rtcState.events[rtcState.eventCount++];
        String clean = utf8ToLatin1(String(title));
        if (strlen(FILTER_LOCATION) > 0)
          clean.replace(FILTER_LOCATION, "");
        clean.trim();
        strncpy(dst.title, clean.c_str(), MAX_TITLE_LEN - 1);
        dst.title[MAX_TITLE_LEN - 1] = '\0';
        strncpy(dst.startHHMM, ev["start"] | "00:00", MAX_TIME_LEN - 1);
        strncpy(dst.endHHMM, ev["end"] | "00:00", MAX_TIME_LEN - 1);
        dst.startHHMM[MAX_TIME_LEN - 1] = '\0';
        dst.endHHMM[MAX_TIME_LEN - 1] = '\0';
        dst.startMinOfDay = parseHHMMToMin(dst.startHHMM);
        dst.endMinOfDay = parseHHMMToMin(dst.endHHMM);
        Serial.printf("[MagTag]   -> %s-%s %s\n", dst.startHHMM, dst.endHHMM, dst.title);
      }
    }
  }
  http.end();
}

void fetchGuardianHeadlines()
{
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  const char *url = "https://www.theguardian.com/world/rss";
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, url))
    return;
  if (http.GET() == 200)
  {
    String xml = http.getString();
    rtcState.guardianCount = 0;
    int pos = 0;
    while (rtcState.guardianCount < MAX_HEADLINES)
    {
      int itemStart = xml.indexOf("<item>", pos);
      if (itemStart < 0)
        break;
      int titleStart = xml.indexOf("<title>", itemStart);
      int titleEnd = xml.indexOf("</title>", titleStart);
      if (titleStart < 0 || titleEnd < 0)
        break;
      String t = xml.substring(titleStart + 7, titleEnd);
      t.replace("<![CDATA[", "");
      t.replace("]]>", "");
      t.replace("&amp;", "&");
      t.replace("&apos;", "'");
      t.replace("&#x27;", "'");
      t.replace("&quot;", "\"");
      t.trim();
      t = utf8ToLatin1(t);
      strncpy(rtcState.guardianHeadlines[rtcState.guardianCount++], t.c_str(), MAX_HEADLINE_LEN - 1);
      Serial.printf("[MagTag]   G%d: %s\n", rtcState.guardianCount, t.c_str());
      pos = titleEnd + 8;
    }
  }
  http.end();
}

String stripHtmlTags(const String &in)
{
  String out;
  out.reserve(in.length());
  bool inTag = false;
  for (size_t i = 0; i < in.length(); i++)
  {
    char c = in[i];
    if (c == '<')
    {
      inTag = true;
    }
    else if (c == '>')
    {
      inTag = false;
    }
    else if (!inTag)
    {
      out += c;
    }
  }
  out.replace("&amp;", "&");
  out.replace("&lt;", "<");
  out.replace("&gt;", ">");
  out.replace("&quot;", "\"");
  out.replace("&nbsp;", " ");
  return out;
}

void fetchTextTvHeadlines()
{
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  // Page 104 = Utrikes / news headlines on SVT Text
  String url = "https://api.texttv.nu/api/get/104?app=magtag_calendar";
  if (!http.begin(client, url))
    return;
  int code = http.GET();
  Serial.printf("[MagTag] SVT HTTP %d\n", code);
  if (code == 200)
  {
    String body = http.getString();
    StaticJsonDocument<8192> doc;
    DeserializationError err = deserializeJson(doc, body);
    if (err)
    {
      Serial.printf("[MagTag] SVT JSON err: %s\n", err.c_str());
    }
    else
    {
      String rawHtml = doc[0]["content"][0] | "";
      String content = utf8ToLatin1(stripHtmlTags(rawHtml));
      rtcState.svtCount = 0;
      int pos = 0;
      while (pos < (int)content.length() && rtcState.svtCount < MAX_HEADLINES)
      {
        int nl = content.indexOf('\n', pos);
        if (nl < 0)
          nl = content.length();
        String line = content.substring(pos, nl);
        line.trim();
        // Headlines look like "Some headline..... 131"; other lines are topic
        // titles or navigation. Keep the headline without dots and page number.
        int len = line.length();
        bool isHeadline = len > 12 && isDigit(line[len - 1]) && isDigit(line[len - 2]) &&
                          isDigit(line[len - 3]) && line[len - 4] == ' ' &&
                          !line.startsWith("Inrikes ");
        if (isHeadline)
        {
          line.remove(len - 4);
          while (line.endsWith(".") || line.endsWith(" "))
            line.remove(line.length() - 1);
          strncpy(rtcState.svtHeadlines[rtcState.svtCount++], line.c_str(), MAX_HEADLINE_LEN - 1);
          Serial.printf("[MagTag]   S%d: %s\n", rtcState.svtCount, line.c_str());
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
// Border, title and clock shared by the news and forecast views (6pt font)
void drawViewFrame(const char *title, int titleX = 8)
{
  int w = display.width(), h = display.height();
  display.drawRoundRect(2, 2, w - 4, h - 4, 4, EPD_BLACK);
  display.drawRoundRect(3, 3, w - 6, h - 6, 3, EPD_BLACK);
  display.setFont(&SpecialElite_Regular6pt8b);
  display.setTextSize(1);
  display.setTextWrap(false);
  display.setTextColor(EPD_BLACK);
  display.setCursor(titleX, 13);
  display.print(title);
  struct tm ti;
  if (getLocalTime(&ti, 50))
  {
    display.setCursor(w - 42, 13);
    display.printf("%02d:%02d", ti.tm_hour, ti.tm_min);
  }
  display.drawLine(4, 17, w - 4, 17, EPD_DARK);
}

// Prints as much of the text as fits before the pixel column `right`
void printFitted(const char *text, int right)
{
  String s = text;
  int16_t bx, by;
  uint16_t bw, bh;
  while (s.length() > 0)
  {
    display.getTextBounds(s.c_str(), display.getCursorX(), display.getCursorY(), &bx, &by, &bw, &bh);
    if (bx + (int)bw <= right)
      break;
    s.remove(s.length() - 1);
  }
  display.print(s);
}

void drawMainCalendarView()
{
  display.setRotation(0); // Landscape 296x128 (buttons below the screen)
  display.clearBuffer();

  // Thick (2px) outer borders matching the reference style
  display.drawRoundRect(2, 2, LEFT_PANEL_W - 4, SCREEN_H - 4, 4, EPD_BLACK);
  display.drawRoundRect(3, 3, LEFT_PANEL_W - 6, SCREEN_H - 6, 3, EPD_BLACK);
  display.drawRoundRect(RIGHT_PANEL_X + 2, 2, RIGHT_PANEL_W - 4, SCREEN_H - 4, 4, EPD_BLACK);
  display.drawRoundRect(RIGHT_PANEL_X + 3, 3, RIGHT_PANEL_W - 6, SCREEN_H - 6, 3, EPD_BLACK);

  struct tm ti;
  getLocalTime(&ti, 50);
  int nowMin = ti.tm_hour * 60 + ti.tm_min;

  // Header: date & small clock in left panel
  display.setFont(&SpecialElite_Regular6pt8b);
  display.setTextColor(EPD_BLACK);
  display.setTextSize(1);
  display.setCursor(8, 14);
  display.printf("%04d-%02d-%02d", ti.tm_year + 1900, ti.tm_mon + 1, ti.tm_mday);
  display.setCursor(LEFT_PANEL_W - 42, 14);
  display.printf("%02d:%02d", ti.tm_hour, ti.tm_min);
  display.drawLine(4, 17, LEFT_PANEL_W - 4, 17, EPD_DARK);

  // Find ongoing event (TIMES in BIGGEST font, title smaller underneath)
  int ongoingIdx = -1;
  for (int i = 0; i < rtcState.eventCount; i++)
  {
    if (nowMin >= rtcState.events[i].startMinOfDay && nowMin < rtcState.events[i].endMinOfDay)
    {
      ongoingIdx = i;
      break;
    }
  }

  // Between events the next one takes the big row instead
  int bigIdx = ongoingIdx;
  if (bigIdx < 0)
  {
    for (int i = 0; i < rtcState.eventCount; i++)
    {
      if (rtcState.events[i].startMinOfDay > nowMin &&
          (bigIdx < 0 || rtcState.events[i].startMinOfDay < rtcState.events[bigIdx].startMinOfDay))
        bigIdx = i;
    }
  }

  int y = 38;
  if (bigIdx >= 0)
  {
    CalendarEvent &ev = rtcState.events[bigIdx];
    // 16pt times nearly fill the panel (up to 194 of 199px), so center them
    display.setFont(&SpecialElite_Regular16pt8b);
    display.setTextColor(EPD_BLACK);
    char times[2 * MAX_TIME_LEN];
    snprintf(times, sizeof(times), "%s-%s", ev.startHHMM, ev.endHHMM);
    int16_t bx, by;
    uint16_t bw, bh;
    display.getTextBounds(times, 0, 0, &bx, &by, &bw, &bh);
    y = 41;
    display.setCursor((LEFT_PANEL_W - (int)bw) / 2 - bx, y);
    display.print(times);
    y += 13;

    display.setFont(&SpecialElite_Regular6pt8b);
    display.setTextColor(EPD_DARK);
    display.setCursor(8, y);
    if (ongoingIdx < 0)
      display.print("Next: ");
    printFitted(ev.title, LEFT_PANEL_W - 7);
    y += 6;
    display.drawLine(6, y, LEFT_PANEL_W - 6, y, EPD_LIGHT);
    y += 12;
  }

  // Upcoming events list (smaller 6pt font, up to 6 events)
  display.setFont(&SpecialElite_Regular6pt8b);
  display.setTextColor(EPD_BLACK);
  int drawn = 0;
  for (int i = 0; i < rtcState.eventCount && y < SCREEN_H - 5 && drawn < 6; i++)
  {
    if (i == bigIdx)
      continue;
    if (rtcState.events[i].endMinOfDay <= nowMin)
      continue;
    display.setCursor(8, y);
    display.printf("%s-%s ", rtcState.events[i].startHHMM, rtcState.events[i].endHHMM);
    printFitted(rtcState.events[i].title, LEFT_PANEL_W - 7);
    y += 12;
    drawn++;
  }
  if (drawn == 0 && bigIdx < 0)
  {
    display.setCursor(8, y + 6);
    display.print("No more events today");
  }

  // Right panel: Outdoor / Indoor temps
  int rx = RIGHT_PANEL_X + 5;
  display.setFont(&SpecialElite_Regular6pt8b);
  display.setTextColor(EPD_BLACK);
  const int tempX = rx + 26; // Both values start here, just past the wider "OUT"
  display.setCursor(rx, 13);
  display.print("OUT");
  display.setCursor(tempX, 13);
  display.printf("%.1f\xB0"
                 "C",
                 rtcState.outdoorTempC);
  display.setCursor(rx, 25);
  display.print("IN");
  display.setCursor(tempX, 25);
  display.printf("%.1f\xB0"
                 "C",
                 rtcState.indoorTempC);
  display.drawLine(RIGHT_PANEL_X + 4, 29, SCREEN_W - 4, 29, EPD_DARK);

  // Next upcoming FORECAST_HOUR_1..3 rows with grayscale weather icons
  HourForecast slots[FORECAST_SLOTS];
  memcpy(slots, rtcState.slots, sizeof(slots));
#if SIMULATE_WEATHER_ICONS
  slots[0].wmoCode = 0;  // sunny
  slots[1].wmoCode = 61; // rain
  slots[2].wmoCode = 71; // snow
  slots[2].tempC = -22.0f;
#endif
  for (int i = 0; i < FORECAST_SLOTS; i++)
  {
    if (slots[i].hour < 0)
      continue;
    int ry = 33 + i * 22;
    display.setCursor(rx, ry + 13);
    display.setTextColor(EPD_BLACK);
    display.printf("%02d", slots[i].hour);
    drawWeatherIcon(display, wmoToIconId(slots[i].wmoCode), rx + 23, ry, 20, EPD_BLACK, EPD_DARK, EPD_LIGHT);
    display.setCursor(rx + 45, ry + 13);
    display.printf("%.0f\xB0"
                   "C",
                   slots[i].tempC);
  }

  // Bottom of right panel: Battery voltage ONLY + last update time
  display.drawLine(RIGHT_PANEL_X + 4, 100, SCREEN_W - 4, 100, EPD_DARK);
  display.setCursor(rx, 111);
  display.setTextColor(EPD_BLACK);
  display.printf("BAT %.2fV", rtcState.batteryVoltage);
  display.setCursor(rx, 122);
  display.setTextColor(EPD_DARK);
  display.print("Update:");
  display.setCursor(display.getCursorX() + 2, 122); // Small gap; a whole space won't fit
  display.print(rtcState.lastUpdateHHMM);
  display.setFont(nullptr);

  display.display();
}

// Short enough (max 8 characters) for the landscape forecast
const char *wmoDescription(int wmo)
{
  switch (wmo)
  {
  case 0:
    return "Clear";
  case 1:
    return "Fair";
  case 2:
    return "P.cloudy";
  case 3:
    return "Cloudy";
  case 45:
  case 48:
    return "Fog";
  case 51:
  case 53:
  case 55:
    return "Drizzle";
  case 56:
  case 57:
  case 66:
  case 67:
    return "Icy rain";
  case 61:
    return "Lt rain";
  case 63:
    return "Rain";
  case 65:
    return "Hvy rain";
  case 71:
    return "Lt snow";
  case 73:
  case 77:
    return "Snow";
  case 75:
    return "Hvy snow";
  case 80:
  case 81:
  case 82:
    return "Showers";
  case 85:
  case 86:
    return "Snow shw";
  case 95:
  case 96:
  case 99:
    return "Thunder";
  default:
    return "";
  }
}

// Small filled triangle: up for sunrise, down for sunset
void drawSunArrow(int x, int baseline, bool up)
{
  int top = baseline - 7, bottom = baseline - 1;
  if (up)
    display.fillTriangle(x, bottom, x + 6, bottom, x + 3, top, EPD_BLACK);
  else
    display.fillTriangle(x, top, x + 6, top, x + 3, bottom, EPD_BLACK);
}

// Rotation 0 = landscape (BTN_4), 1 or 3 = portrait (standing on either side).
// Temperatures are "high/low (feels-like high/low)".
void drawForecastView(int rotation)
{
  bool portrait = rotation != 0;
  display.setRotation(rotation);
  display.clearBuffer();
  drawViewFrame(portrait ? "FORECAST" : "5-DAY FORECAST");

  // Landscape columns are packed to the widest text in each, so the description
  // gets all the space that is left.
  enum
  {
    COL_TEMP,
    COL_FEELS,
    COL_POP,
    COL_MM,
    COLS
  };
  char text[5][COLS][18];
  int colX[COLS + 1];
  int16_t bx, by;
  uint16_t bw, bh;
  for (int i = 0; i < 5; i++)
  {
    const DayForecast &d = rtcState.days[i];
    snprintf(text[i][COL_TEMP], 18, "%ld/%ld\xB0", lroundf(d.tempMax), lroundf(d.tempMin));
    snprintf(text[i][COL_FEELS], 18, "(%ld/%ld\xB0)", lroundf(d.feelsMax), lroundf(d.feelsMin));
    snprintf(text[i][COL_POP], 18, "%d%%", d.pop);
    snprintf(text[i][COL_MM], 18, d.precipMm < 9.95f ? "%.1fmm" : "%.0fmm", d.precipMm);
  }
  colX[0] = 55;
  for (int c = 0; c < COLS; c++)
  {
    int widest = 0;
    for (int i = 0; i < 5; i++)
    {
      display.getTextBounds(text[i][c], 0, 0, &bx, &by, &bw, &bh);
      widest = max(widest, (int)bw);
    }
    colX[c + 1] = colX[c] + widest + 7;
  }

  for (int i = 0; i < 5; i++)
  {
    const DayForecast &d = rtcState.days[i];
    WeatherIconId icon = wmoToIconId(d.wmoCode);
    display.setTextColor(EPD_BLACK);

    if (portrait)
    {
      const int tx = 53;
      int y = 18 + i * 49;
      display.setCursor(8, y + 11);
      display.print(d.dow);
      display.setCursor(tx, y + 11);
      display.print(wmoDescription(d.wmoCode));
      // Icons with nothing falling below the cloud sit lower, clear of the weekday
      int iconY = icon <= ICON_CLOUDY ? y + 5 : y + 1;
      drawWeatherIcon(display, icon, 1, iconY, 52, EPD_BLACK, EPD_DARK, EPD_LIGHT);
      display.setCursor(tx, y + 23);
      display.print(text[i][COL_TEMP]);
      display.setCursor(tx, y + 34);
      display.print(text[i][COL_FEELS]);
      display.setCursor(tx, y + 45);
      display.printf("PoP %d%%", d.pop);
      display.drawLine(6, y + 48, 121, y + 48, EPD_LIGHT);
    }
    else
    {
      int y = 19 + i * 18;
      display.setCursor(8, y + 13);
      display.print(d.dow);
      drawWeatherIcon(display, icon, 33, y - 1, 20, EPD_BLACK, EPD_DARK, EPD_LIGHT);
      for (int c = 0; c < COLS; c++)
      {
        display.setCursor(colX[c], y + 13);
        display.print(text[i][c]);
      }
      // Description only if the whole word fits
      const char *desc = wmoDescription(d.wmoCode);
      display.getTextBounds(desc, 0, 0, &bx, &by, &bw, &bh);
      if (colX[COLS] + (int)bw <= SCREEN_W - 6)
      {
        display.setCursor(colX[COLS], y + 13);
        display.print(desc);
      }
    }
  }

  // Footer: today's sunrise and sunset, battery and last update
  int base = portrait ? 276 : 121;
  if (!portrait)
    display.drawLine(4, 110, SCREEN_W - 4, 110, EPD_DARK);
  display.setCursor(8, base);
  display.print("Sun");
  drawSunArrow(34, base, true);
  display.setCursor(43, base);
  display.print(rtcState.sunrise);
  drawSunArrow(81, base, false);
  display.setCursor(90, base);
  display.print(rtcState.sunset);
  display.setTextColor(EPD_DARK);
  display.setCursor(portrait ? 8 : SCREEN_W - 72, portrait ? 288 : base);
  display.printf("Upd: %s", rtcState.lastUpdateHHMM);
  display.setTextColor(EPD_BLACK);
  display.setCursor(portrait ? 84 : 144, portrait ? 288 : base);
  display.printf(portrait ? "%.2fV" : "BAT %.2fV", rtcState.batteryVoltage);
  display.setFont(nullptr);

  display.display();
}

// Splits text into lines of at most maxW pixels at spaces. Returns the number of
// lines used; anything beyond maxLines is dropped and the last line ends in "..".
int wrapText(const char *text, int maxW, String *lines, int maxLines)
{
  int16_t bx, by;
  uint16_t bw, bh;
  int n = 0;
  String rest = text;
  while (rest.length() > 0 && n < maxLines)
  {
    int fit = 0; // Longest run of whole words that fits
    int pos = 0;
    while (pos < (int)rest.length())
    {
      int sp = rest.indexOf(' ', pos);
      if (sp < 0)
        sp = rest.length();
      display.getTextBounds(rest.substring(0, sp).c_str(), 0, 0, &bx, &by, &bw, &bh);
      if ((int)bw > maxW)
        break;
      fit = sp;
      pos = sp + 1;
    }
    if (fit == 0) // One very long word: cut it (about 7 px per character)
      fit = min((int)rest.length(), maxW / 7);
    lines[n++] = rest.substring(0, fit);
    rest = rest.substring(fit);
    rest.trim();
  }
  if (rest.length() > 0 && n > 0)
  {
    String &last = lines[n - 1];
    if (last.length() > 2)
      last.remove(last.length() - 2);
    last += "..";
  }
  return n;
}

// Draws as many headlines as fit, starting at `start`.
// Returns the index of the first headline of the next page (0 after the last page).
int drawNewsView(bool isGuardian, int start)
{
  display.setRotation(0);
  display.clearBuffer();

  if (isGuardian)
  {
    display.setFont(nullptr);
    drawGuardianLogo(display, 7, 4, EPD_BLACK, EPD_WHITE);
  }
  drawViewFrame(isGuardian ? "THE GUARDIAN - WORLD" : "SVT TEXT - NYHETER", isGuardian ? 23 : 8);

  int count = isGuardian ? rtcState.guardianCount : rtcState.svtCount;
  if (start >= count)
    start = 0;
  int y = 29;
  int i = start;
  for (; i < count; i++)
  {
    const char *hl = isGuardian ? rtcState.guardianHeadlines[i] : rtcState.svtHeadlines[i];
    String lines[3];
    int n = wrapText(hl, SCREEN_W - 26, lines, 3);
    if (y + (n - 1) * 11 > 121)
      break;
    display.fillCircle(10, y - 3, 2, EPD_DARK);
    for (int l = 0; l < n; l++)
    {
      display.setCursor(17, y);
      display.print(lines[l]);
      y += 11;
    }
    y += 4;
  }
  if (count == 0)
  {
    display.setCursor(8, 34);
    display.print("No headlines");
  }
  display.setFont(nullptr);

  display.display();
  return i < count ? i : 0;
}

// Draws the view picked with the buttons, or the portrait forecast when the
// MagTag is standing on its side (rotation 1 or 3).
void drawCurrentView(int rotation)
{
  if (rotation != 0)
  {
    drawForecastView(rotation);
    return;
  }
  switch (rtcState.view)
  {
  case VIEW_GUARDIAN:
  case VIEW_SVT:
    rtcState.nextNewsStart = drawNewsView(rtcState.view == VIEW_GUARDIAN, rtcState.newsStart);
    break;
  case VIEW_FORECAST:
    drawForecastView(0);
    break;
  default:
    drawMainCalendarView();
    break;
  }
}

// Switches view; pressing the same news button again shows the next page.
void selectView(int button)
{
  uint8_t view = button - 1;
  rtcState.newsStart = (view == rtcState.view) ? rtcState.nextNewsStart : 0;
  rtcState.nextNewsStart = 0;
  rtcState.view = view;
  Serial.printf("[MagTag] Button %d -> view %d (headline %d)\n", button, view, rtcState.newsStart);
}

// =============================================================================
// Alarm Check (a few minutes before an event starts or ends)
// =============================================================================
void checkAlarm()
{
  struct tm ti;
  if (!getLocalTime(&ti, 50))
    return;
  int nowMin = ti.tm_hour * 60 + ti.tm_min;
  int32_t dayKey = (ti.tm_year * 366 + ti.tm_yday) * 1440;

  // Up to one minute late is fine: a WiFi update can make us miss the exact minute
  auto isDue = [&](int alarmMin)
  {
    return nowMin >= alarmMin && nowMin <= alarmMin + 1 && dayKey + alarmMin > rtcState.lastAlarmKey;
  };

  bool due = false, ending = false;
  int32_t key = 0;
  for (int i = 0; i < rtcState.eventCount; i++)
  {
    int startAlarm = rtcState.events[i].startMinOfDay - ALARM_MINUTES_BEFORE_START;
    int endAlarm = rtcState.events[i].endMinOfDay - ALARM_MINUTES_BEFORE_END;
    if (isDue(startAlarm))
    {
      due = true;
      key = max(key, dayKey + startAlarm);
    }
    if (isDue(endAlarm))
    {
      due = ending = true; // One event ends as the next starts: a single "ending" alarm
      key = max(key, dayKey + endAlarm);
    }
  }
  if (!due)
    return;
  rtcState.lastAlarmKey = key;
  Serial.printf("[MagTag] Alarm: event %s soon\n", ending ? "ends" : "starts");
  playAlarm(ending);
}

void writeAccelRegister(uint8_t reg, uint8_t value)
{
  Wire.beginTransmission(LIS3DH_I2C_ADDR);
  Wire.write(reg);
  Wire.write(value);
  Wire.endTransmission();
}

// Puts the LIS3DH in low-power mode and, if armed, lets it pull ACCEL_INT_PIN low
// once the MagTag has been turned (landscape <-> portrait) for about 0.5 s.
// Same 5 m/s2 limits as detectRotation(). Returns true if the pin can be used to wake.
bool setupTiltWake(bool armed)
{
  writeAccelRegister(LIS3DH_REG_INT1CFG, 0x00); // Off while changing settings
  writeAccelRegister(LIS3DH_REG_TEMPCFG, 0x00); // ADC off
  writeAccelRegister(LIS3DH_REG_CTRL4, 0x80);   // +-2 g, high resolution off
  writeAccelRegister(LIS3DH_REG_CTRL1, 0x2F);   // 10 Hz, low power, X/Y/Z on
  writeAccelRegister(LIS3DH_REG_CTRL2, 0x00);   // No high-pass filter
  writeAccelRegister(LIS3DH_REG_CTRL3, 0x40);   // Motion interrupt 1 on the INT1 pin
  writeAccelRegister(LIS3DH_REG_CTRL5, 0x00);   // Not latched
  writeAccelRegister(LIS3DH_REG_CTRL6, 0x02);   // Active low, like the buttons
  writeAccelRegister(LIS3DH_REG_INT1THS, 32);   // 32 * 16 mg = 0.51 g = 5 m/s2
  writeAccelRegister(LIS3DH_REG_INT1DUR, 5);    // 5 samples at 10 Hz
  if (!armed)
    return false;

  if (shownRotation == 0)
    writeAccelRegister(LIS3DH_REG_INT1CFG, 0x86); // |X| high AND |Y| low: now on its side
  else
    writeAccelRegister(LIS3DH_REG_INT1CFG, 0x09); // |X| low OR |Y| high: no longer on its side

  // Sleeping with the pin already low would wake us again at once
  pinMode(ACCEL_INT_PIN, INPUT);
  delay(5);
  if (digitalRead(ACCEL_INT_PIN) == LOW)
  {
    writeAccelRegister(LIS3DH_REG_INT1CFG, 0x00);
    return false;
  }
  return true;
}

// tiltWakeArmed = false leaves only the buttons and the minute timer
void enterDeepSleepUntilNextMinute(bool tiltWakeArmed)
{
  bool tiltWake = setupTiltWake(tiltWakeArmed);
  struct tm ti;
  int sleepSec = 60;
  if (getLocalTime(&ti, 50))
  {
    sleepSec = 60 - ti.tm_sec;
    if (sleepSec < 5)
      sleepSec += 60;
  }
  esp_sleep_enable_timer_wakeup((uint64_t)sleepSec * 1000000ULL);
  // Wake on any of the 4 buttons, or on the accelerometer (EXT1 low)
  uint64_t btnMask = (1ULL << BTN_1) | (1ULL << BTN_2) | (1ULL << BTN_3) | (1ULL << BTN_4);
  uint64_t wakePins = btnMask | (tiltWake ? (1ULL << ACCEL_INT_PIN) : 0);
  esp_sleep_enable_ext1_wakeup(wakePins, ESP_EXT1_WAKEUP_ANY_LOW);
  // The buttons need their pull-ups during sleep too, or they float and wake us
  esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
  for (uint8_t pin : BUTTON_PINS)
  {
    rtc_gpio_pullup_en((gpio_num_t)pin);
    rtc_gpio_pulldown_dis((gpio_num_t)pin);
  }
  esp_deep_sleep_start();
}

// millis() of the last successful full update (used while staying awake in debug mode)
uint32_t lastFullUpdateMs = 0;

// Connects WiFi, then refreshes time, weather, calendar and news.
void performFullUpdate()
{
  Serial.println("[MagTag] Connecting WiFi...");
  if (connectWiFi())
  {
    Serial.println("[MagTag] WiFi connected. Syncing NTP & fetching data...");
    syncNtpTime();
    fetchWeather();
    Serial.println("[MagTag] Weather done");
    fetchCalendar();
    Serial.printf("[MagTag] Calendar done (%d events)\n", rtcState.eventCount);
    rtcState.newsStart = 0; // New headlines: start from the first page
    fetchGuardianHeadlines();
    Serial.printf("[MagTag] Guardian done (%d headlines)\n", rtcState.guardianCount);
    fetchTextTvHeadlines();
    Serial.printf("[MagTag] SVT Text done (%d headlines)\n", rtcState.svtCount);
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);

    time(&rtcState.lastFullUpdateEpoch);
    lastFullUpdateMs = millis();
    rtcState.valid = true;
    rtcState.updateCount++;
  }
  else
  {
    Serial.println("[MagTag] WiFi FAILED!");
  }
}

// =============================================================================
// Setup & Main Run (single wake cycle)
// =============================================================================
void setup()
{
  Serial.begin(115200);
  // Timer, button and tilt wakes continue where we left off; anything else is a
  // fresh start (power-on, reset or upload).
  esp_sleep_wakeup_cause_t wakeCause = esp_sleep_get_wakeup_cause();
  bool wokeFromSleep = wakeCause == ESP_SLEEP_WAKEUP_TIMER || wakeCause == ESP_SLEEP_WAKEUP_EXT1;
  bool tiltWoke = wakeCause == ESP_SLEEP_WAKEUP_EXT1 &&
                  (esp_sleep_get_ext1_wakeup_status() & (1ULL << ACCEL_INT_PIN));
  setupButtons();
  rtc_gpio_deinit((gpio_num_t)ACCEL_INT_PIN);
  if (!wokeFromSleep)
    delay(1500); // Time to open the serial monitor
  Serial.println("\n[MagTag] Booting...");
  Wire.begin();

  // Disable NeoPixels to save power
  pinMode(NEOPIXEL_POWER_PIN, OUTPUT);
  digitalWrite(NEOPIXEL_POWER_PIN, HIGH);

  // The clock survives deep sleep but the time zone setting does not
  setenv("TZ", TZ_INFO, 1);
  tzset();
  if (!wokeFromSleep)
    applyTestDateTimeIfEnabled();

  Serial.println("[MagTag] Initializing display...");
  display.begin(THINKINK_GRAYSCALE4);

  rtcState.batteryVoltage = readBatteryVoltage();
  Serial.printf("[MagTag] Battery: %.2fV\n", rtcState.batteryVoltage);
  readIndoorSensor();

  time_t nowEpoch;
  time(&nowEpoch);

  bool needFullUpdate = !rtcState.valid ||
                        (nowEpoch - rtcState.lastFullUpdateEpoch) >= (FULL_UPDATE_INTERVAL_MINUTES * 60);

  checkAlarm(); // Before the slow WiFi update, so the alarm is on time
  if (needFullUpdate)
  {
    performFullUpdate();
  }
  else
  {
    Serial.println("[MagTag] Skipping WiFi (dead-reckoning wake)");
  }

  checkAlarm(); // Again: the update takes a while and may have brought new events

  bool tiltWakeArmed = true;
#if FORCE_CALENDAR_MODE
  tiltWakeArmed = false;
  Serial.println("[MagTag] FORCE_CALENDAR_MODE=1. Drawing calendar view...");
  drawMainCalendarView();
#else
  int btn = takePressedButton();
  int previousRotation = shownRotation;
  shownRotation = detectRotation();
  // A tilt wake without a real turn (e.g. leaning right at the limit): ignore the
  // accelerometer until the next minute so it can't keep waking us and drain the battery
  if (tiltWoke && shownRotation == previousRotation)
    tiltWakeArmed = false;
  // Buttons are ignored on its side, where the forecast is always shown
  if (btn > 0 && shownRotation == 0)
    selectView(btn);
  Serial.printf("[MagTag] View=%d Rotation=%d. Drawing...\n", rtcState.view, shownRotation);
  drawCurrentView(shownRotation);
#endif

#if DEBUG_NO_DEEP_SLEEP
  Serial.println("[MagTag] DEBUG_NO_DEEP_SLEEP=1 — staying awake (deep sleep disabled).");
  Serial.flush();
#else
  Serial.println("[MagTag] Done. Entering deep sleep.");
  Serial.flush();
  enterDeepSleepUntilNextMinute(tiltWakeArmed);
#endif
}

void loop()
{
#if DEBUG_NO_DEEP_SLEEP
  bool redraw = false;

#if !FORCE_CALENDAR_MODE
  // Buttons pick the view. On its side the forecast is always shown, so presses
  // are ignored there.
  int btn = takePressedButton();
  if (btn > 0 && shownRotation == 0)
  {
    selectView(btn);
    redraw = true;
  }

  // Turned on its side or back: react once the new position is held for ~0.6 s
  static uint32_t lastTiltMs = 0;
  static int candidate = 0, sameCount = 0;
  if (millis() - lastTiltMs >= 200)
  {
    lastTiltMs = millis();
    int rot = detectRotation();
    sameCount = (rot == candidate) ? sameCount + 1 : 0;
    candidate = rot;
    if (rot != shownRotation && sameCount >= 3)
    {
      Serial.printf("[MagTag] Rotation %d -> %d\n", shownRotation, rot);
      shownRotation = rot;
      redraw = true;
    }
  }
#endif

  static int lastMin = -1;
  struct tm ti;
  if (getLocalTime(&ti, 50))
  {
    if (lastMin == -1)
    {
      lastMin = ti.tm_min;
    }
    else if (ti.tm_min != lastMin)
    {
      lastMin = ti.tm_min;
      Serial.printf("[MagTag] Minute tick: %02d:%02d — redrawing...\n", ti.tm_hour, ti.tm_min);
      rtcState.batteryVoltage = readBatteryVoltage();
      readIndoorSensor();
      checkAlarm();
      // Same cadence as deep-sleep mode; a failed update is retried next minute
      if (!rtcState.valid ||
          millis() - lastFullUpdateMs >= FULL_UPDATE_INTERVAL_MINUTES * 60000UL)
      {
        performFullUpdate();
        checkAlarm();
      }
      redraw = true;
    }
  }

  if (redraw)
  {
#if FORCE_CALENDAR_MODE
    drawMainCalendarView();
#else
    drawCurrentView(shownRotation);
#endif
  }
  delay(20);
#endif
}
