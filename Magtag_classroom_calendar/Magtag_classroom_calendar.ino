/*
 * MagTag Classroom Calendar & Weather / News Display
 * Adapted from 4.2_Eink_calendar for Adafruit MagTag (ESP32-S2, 2.9" 296x128 4-level grayscale)
 *
 * Features:
 *  - Dead-reckoning clock via ESP32-S2 RTC (NTP resync only on full WiFi fetch)
 *  - Partial refresh every minute for the clock (no WiFi) to save battery
 *  - Full grayscale refresh every FULL_UPDATE_INTERVAL_MINUTES
 *  - Ongoing event in largest font; upcoming events in smaller font
 *  - Outdoor temp (Open-Meteo), indoor temp/humidity (SHT41), next 08/12/16 forecast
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
  int eventCount;
  CalendarEvent events[MAX_EVENTS];
  int lastAlarmEventStart;
  char guardianHeadlines[MAX_HEADLINES][MAX_HEADLINE_LEN];
  int guardianCount;
  char svtHeadlines[MAX_HEADLINES][MAX_HEADLINE_LEN];
  int svtCount;
};

RTC_DATA_ATTR RtcState rtcState;

enum OrientationMode : uint8_t
{
  ORIENT_LANDSCAPE = 0,
  ORIENT_PORTRAIT = 1,
  ORIENT_UPSIDE_DOWN = 2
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

OrientationMode detectOrientation()
{
  if (!lis.begin(LIS3DH_I2C_ADDR))
  {
    return ORIENT_LANDSCAPE;
  }
  lis.setRange(LIS3DH_RANGE_2_G);
  sensors_event_t evt;
  lis.getEvent(&evt);
  float ax = evt.acceleration.x;
  float ay = evt.acceleration.y;
  if (fabsf(ax) > fabsf(ay))
  {
    return ORIENT_PORTRAIT;
  }
  if (ay < -4.0f)
  {
    return ORIENT_UPSIDE_DOWN;
  }
  return ORIENT_LANDSCAPE;
}

int checkPressedButton()
{
  const int pins[] = {BTN_1, BTN_2, BTN_3, BTN_4};
  for (int i = 0; i < 4; i++)
  {
    pinMode(pins[i], INPUT_PULLUP);
    if (digitalRead(pins[i]) == LOW)
    {
      return i + 1;
    }
  }
  return 0;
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
               "&daily=weather_code,temperature_2m_max,temperature_2m_min&forecast_days=5" +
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
    filter["daily"]["weather_code"] = true;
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
      time_t now;
      time(&now);
      struct tm *lt = localtime(&now);
      int todayWday = lt ? lt->tm_wday : 0;

      for (int i = 0; i < 5; i++)
      {
        strncpy(rtcState.days[i].dow, dowNames[(todayWday + i) % 7], 3);
        rtcState.days[i].dow[3] = '\0';
        rtcState.days[i].tempMax = doc["daily"]["temperature_2m_max"][i] | 0.0f;
        rtcState.days[i].tempMin = doc["daily"]["temperature_2m_min"][i] | 0.0f;
        rtcState.days[i].wmoCode = doc["daily"]["weather_code"][i] | 0;
      }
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
        if (line.length() > 12 && !line.startsWith("104") && line.indexOf("SVT Text") < 0)
        {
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
void drawClockText(int x, int y)
{
  struct tm ti;
  if (!getLocalTime(&ti, 50))
    return;
  char buf[6];
  snprintf(buf, sizeof(buf), "%02d:%02d", ti.tm_hour, ti.tm_min);
  display.setTextSize(1);
  display.setTextColor(EPD_BLACK, EPD_WHITE);
  display.setCursor(x, y);
  display.print(buf);
}

void drawMainCalendarView()
{
  display.setRotation(2); // Landscape 296x128 on EAAMFGN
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

  int y = 38;
  if (ongoingIdx >= 0)
  {
    CalendarEvent &ev = rtcState.events[ongoingIdx];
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
    char shortTitle[32];
    strncpy(shortTitle, ev.title, 31);
    shortTitle[31] = '\0';
    display.print(shortTitle);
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
    if (i == ongoingIdx)
      continue;
    if (rtcState.events[i].endMinOfDay <= nowMin)
      continue;
    display.setCursor(8, y);
    display.printf("%s-%s ", rtcState.events[i].startHHMM, rtcState.events[i].endHHMM);
    char t[19];
    strncpy(t, rtcState.events[i].title, 18);
    t[18] = '\0';
    display.print(t);
    y += 12;
    drawn++;
  }
  if (drawn == 0 && ongoingIdx < 0)
  {
    display.setCursor(8, y + 6);
    display.print("No more events today");
  }

  // Right panel: Outdoor / Indoor temps
  int rx = RIGHT_PANEL_X + 5;
  display.setFont(&SpecialElite_Regular6pt8b);
  display.setTextColor(EPD_BLACK);
  display.setCursor(rx, 13);
  display.printf("OUT %.1f\xB0"
                 "C",
                 rtcState.outdoorTempC);
  display.setCursor(rx, 25);
  display.printf("IN  %.1f\xB0"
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
  display.printf("UPD %s", rtcState.lastUpdateHHMM);
  display.setFont(nullptr);

  display.display();
}

void drawVerticalForecastView()
{
  display.setRotation(1); // Portrait 128x296 on EAAMFGN
  display.clearBuffer();

  display.drawRoundRect(2, 2, 124, 292, 4, EPD_BLACK);
  display.setTextSize(1);
  display.setTextColor(EPD_BLACK);
  display.setCursor(10, 8);
  display.print("FORECAST");
  drawClockText(86, 8);
  display.drawLine(4, 20, 124, 20, EPD_DARK);

  for (int i = 0; i < 5; i++)
  {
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
    if (i < 4)
      display.drawLine(8, y + 40, 120, y + 40, EPD_LIGHT);
  }

  display.setCursor(10, 274);
  display.setTextColor(EPD_BLACK);
  display.printf("%.2fV  UPD %s", rtcState.batteryVoltage, rtcState.lastUpdateHHMM);

  display.display();
}

void drawNewsView(bool isGuardian, int pageOffset)
{
  display.setRotation(0); // Upside down landscape 296x128 on EAAMFGN
  display.clearBuffer();

  display.drawRoundRect(2, 2, SCREEN_W - 4, SCREEN_H - 4, 4, EPD_BLACK);
  if (isGuardian)
  {
    drawGuardianLogo(display, 8, 5, EPD_BLACK, EPD_WHITE);
    display.setTextColor(EPD_BLACK);
    display.setTextSize(1);
    display.setCursor(28, 9);
    display.print("THE GUARDIAN - WORLD");
  }
  else
  {
    display.setTextColor(EPD_BLACK);
    display.setTextSize(1);
    display.setCursor(8, 9);
    display.print("SVT TEXT / NYHETER");
  }
  drawClockText(SCREEN_W - 38, 9);
  display.drawLine(4, 24, SCREEN_W - 4, 24, EPD_DARK);

  int count = isGuardian ? rtcState.guardianCount : rtcState.svtCount;
  int y = 30;
  for (int i = pageOffset; i < pageOffset + 3 && i < count; i++)
  {
    const char *hl = isGuardian ? rtcState.guardianHeadlines[i] : rtcState.svtHeadlines[i];
    display.setCursor(8, y);
    display.setTextColor(EPD_BLACK);
    char line1[46], line2[46];
    strncpy(line1, hl, 45);
    line1[45] = '\0';
    display.print(line1);
    if (strlen(hl) > 45)
    {
      strncpy(line2, hl + 45, 45);
      line2[45] = '\0';
      display.setCursor(8, y + 10);
      display.setTextColor(EPD_DARK);
      display.print(line2);
    }
    y += 28;
    if (i < pageOffset + 2)
      display.drawLine(8, y - 4, SCREEN_W - 8, y - 4, EPD_LIGHT);
  }

  display.setCursor(8, SCREEN_H - 12);
  display.setTextColor(EPD_DARK);
  display.printf("%.2fV  UPD %s", rtcState.batteryVoltage, rtcState.lastUpdateHHMM);

  display.display();
}

// =============================================================================
// Alarm Check (3 minutes before ongoing event ends)
// =============================================================================
void checkAlarm()
{
  struct tm ti;
  if (!getLocalTime(&ti, 50))
    return;
  int nowMin = ti.tm_hour * 60 + ti.tm_min;
  for (int i = 0; i < rtcState.eventCount; i++)
  {
    int alarmMin = rtcState.events[i].endMinOfDay - ALARM_MINUTES_BEFORE_END;
    if (nowMin == alarmMin && rtcState.lastAlarmEventStart != rtcState.events[i].startMinOfDay)
    {
      rtcState.lastAlarmEventStart = rtcState.events[i].startMinOfDay;
      playOdeToJoy();
      break;
    }
  }
}

void enterDeepSleepUntilNextMinute()
{
  struct tm ti;
  int sleepSec = 60;
  if (getLocalTime(&ti, 50))
  {
    sleepSec = 60 - ti.tm_sec;
    if (sleepSec < 5)
      sleepSec += 60;
  }
  esp_sleep_enable_timer_wakeup((uint64_t)sleepSec * 1000000ULL);
  // Wake on any of the 4 buttons (EXT1 low)
  uint64_t btnMask = (1ULL << BTN_1) | (1ULL << BTN_2) | (1ULL << BTN_3) | (1ULL << BTN_4);
  esp_sleep_enable_ext1_wakeup(btnMask, ESP_EXT1_WAKEUP_ALL_LOW);
  // esp_deep_sleep_start();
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
  delay(1500);
  Serial.println("\n[MagTag] Booting...");
  Wire.begin();

  // Disable NeoPixels to save power
  pinMode(NEOPIXEL_POWER_PIN, OUTPUT);
  digitalWrite(NEOPIXEL_POWER_PIN, HIGH);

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

  if (needFullUpdate)
  {
    performFullUpdate();
  }
  else
  {
    Serial.println("[MagTag] Skipping WiFi (dead-reckoning wake)");
  }

  checkAlarm();

#if FORCE_CALENDAR_MODE
  Serial.println("[MagTag] FORCE_CALENDAR_MODE=1. Drawing calendar view...");
  drawMainCalendarView();
#else
  OrientationMode orient = detectOrientation();
  int btn = checkPressedButton();
  Serial.printf("[MagTag] Orientation=%d Button=%d. Drawing...\n", (int)orient, btn);

  if (orient == ORIENT_PORTRAIT && btn > 0)
  {
    drawVerticalForecastView();
  }
  else if (orient == ORIENT_UPSIDE_DOWN)
  {
    if (btn == 1)
      drawNewsView(true, 0);
    else if (btn == 2)
      drawNewsView(true, 3);
    else if (btn == 3)
      drawNewsView(false, 0);
    else if (btn == 4)
      drawNewsView(false, 3);
    else
      drawNewsView(true, 0);
  }
  else
  {
    drawMainCalendarView();
  }
#endif

#if DEBUG_NO_DEEP_SLEEP
  Serial.println("[MagTag] DEBUG_NO_DEEP_SLEEP=1 — staying awake (deep sleep disabled).");
  Serial.flush();
#else
  Serial.println("[MagTag] Done. Entering deep sleep.");
  Serial.flush();
  enterDeepSleepUntilNextMinute();
#endif
}

void loop()
{
#if DEBUG_NO_DEEP_SLEEP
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
      drawMainCalendarView();
    }
  }
  delay(1000);
#endif
}
