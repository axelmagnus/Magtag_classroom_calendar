/*
 * MagTag Classroom Calendar & Weather / News Display
 * Adapted from 4.2_Eink_calendar for Adafruit MagTag (ESP32-S2, 2.9" 296x128 4-level grayscale)
 *
 * Features:
 *  - Free-running clock on the ESP32-S2 RTC (NTP resync only on full WiFi fetch)
 *  - Partial refresh every minute for the clock (no WiFi) to save battery
 *  - Full grayscale refresh every FULL_UPDATE_INTERVAL_MINUTES
 *  - Ongoing event (or the next one, between events) in largest font; the rest in smaller font
 *  - Outdoor temp (Open-Meteo), indoor temp/humidity (SHT41), next 08/12/16 forecast
 *  - Battery voltage only (no %) + last full update timestamp
 *  - "Ode to Joy" + NeoPixel alarm 3 minutes before an event starts (blue) and ends (orange)
 *  - Buttons choose the view:
 *      * BTN_1 (D15): Calendar
 *      * BTN_2 (D14): News: SVT Text and The Guardian take turns, press again for more
 *      * BTN_3 (D12): Battery and temperature graphs from Adafruit IO (press again for another time span)
 *      * BTN_4 (D11): 5-day forecast
 *  - Turned on either side (LIS3DH): 5-day forecast in portrait
 */

#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <esp_sntp.h>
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

// Older secrets.h files have no Adafruit IO account
#ifndef IO_KEY
#define IO_USERNAME "xxx"
#define IO_KEY "xxx"
#endif

// Without a Guardian API key the RSS feed is used instead
#ifndef GUARDIAN_API_KEY
#define GUARDIAN_API_KEY "xxx"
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

const int GRAPH_SPANS[] = GRAPH_SPANS_HOURS;
const int GRAPH_SPAN_COUNT = sizeof(GRAPH_SPANS) / sizeof(GRAPH_SPANS[0]);
#define GRAPH_POINTS 240 // One per pixel column
#define GRAPH_NO_DATA INT16_MIN

// GraphData.status: 200 = OK, other positive numbers are HTTP errors
#define GRAPH_NOT_CONFIGURED -100
#define GRAPH_NO_WIFI -101
#define GRAPH_BAD_REPLY -102

struct GraphData
{
  int spanHours; // Time span downloaded, 0 = none
  int status;
  int64_t endEpoch;                  // Right edge, from Adafruit IO, so it is real time even with a test date
  int maxGapMin;                     // Longer gaps between readings are not joined by a line
  int16_t battery[GRAPH_POINTS];     // mV
  int16_t temperature[GRAPH_POINTS]; // 1/100 degrees C
};

// One entry of GUARDIAN_SEARCHES in config.h
struct GuardianSearch
{
  int count;
  const char *query;
};

struct GuardianItem
{
  String published; // "2026-12-31T06:00:44Z", so sorting the text sorts by time
  String title;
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
  bool newsGuardian; // News source on screen: SVT Text or The Guardian
  int newsStart[2];  // First headline of the current page: [0] SVT Text, [1] The Guardian
  int nextNewsStart; // First headline of the next page from the source on screen
  int graphSpan;     // Index in GRAPH_SPANS
  GraphData graph;
};

RTC_DATA_ATTR RtcState rtcState;

// Rotation the screen was last drawn with (0 = landscape, 1/3 = portrait)
RTC_DATA_ATTR int shownRotation = 0;

enum ViewId : uint8_t
{
  VIEW_CALENDAR = 0, // BTN_1 (also the default after power-on)
  VIEW_NEWS = 1,     // BTN_2
  VIEW_GRAPHS = 2,   // BTN_3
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

// Test mode: started by holding D11 at power-on or reset. Kept during deep sleep,
// cleared by the next reset.
RTC_DATA_ATTR bool useTestDateTime = false;

// Sets the clock at a fresh start: the test date, or unset until NTP has answered
// (a soft reset can leave an old test date in the clock).
void setStartDateTime()
{
  struct timeval tv = {};
  if (useTestDateTime)
  {
    struct tm t = {};
    t.tm_year = TEST_YEAR - 1900;
    t.tm_mon = TEST_MONTH - 1;
    t.tm_mday = TEST_DAY;
    t.tm_hour = TEST_HOUR;
    t.tm_min = TEST_MINUTE;
    t.tm_sec = TEST_SECOND;
    t.tm_isdst = -1;
    tv.tv_sec = mktime(&t);
  }
  settimeofday(&tv, nullptr);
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

// A press flashes the NeoPixel above the button. This is a task of its own, so it
// is instant even while the screen refreshes or WiFi is busy.
TaskHandle_t buttonLedTask = nullptr;
SemaphoreHandle_t neoPixelLock = nullptr; // Held while the NeoPixels are in use

void buttonLedLoop(void *)
{
  Adafruit_NeoPixel pixels(NEOPIXEL_COUNT, NEOPIXEL_PIN, NEO_GRB + NEO_KHZ800);
  pixels.begin();
  for (;;)
  {
    uint32_t button = 0;
    xTaskNotifyWait(0, 0, &button, portMAX_DELAY);
    // Skipped during the alarm, which uses the same lights
    if (button < 1 || button > NEOPIXEL_COUNT || xSemaphoreTake(neoPixelLock, 0) != pdTRUE)
      continue;
    int pixel = ALARM_LEDS_REVERSED ? NEOPIXEL_COUNT - button : button - 1;
    digitalWrite(NEOPIXEL_POWER_PIN, LOW); // Power on
    delay(2);
    pixels.clear();
    pixels.setPixelColor(pixel, BUTTON_LED_BRIGHTNESS, BUTTON_LED_BRIGHTNESS, BUTTON_LED_BRIGHTNESS);
    pixels.show();
    delay(150);
    pixels.clear();
    pixels.show();
    digitalWrite(NEOPIXEL_POWER_PIN, HIGH); // Power off to save battery
    xSemaphoreGive(neoPixelLock);
  }
}

void setupButtonLeds()
{
  pinMode(NEOPIXEL_POWER_PIN, OUTPUT);
  digitalWrite(NEOPIXEL_POWER_PIN, HIGH); // Off until needed, to save power
  neoPixelLock = xSemaphoreCreateMutex();
  if (neoPixelLock && BUTTON_LED_BRIGHTNESS > 0)
    xTaskCreate(buttonLedLoop, "buttonLed", 4096, nullptr, 5, &buttonLedTask);
}

// Last pressed button (1-4), set by interrupt so presses made while the screen
// refreshes or WiFi is busy are not lost.
volatile uint8_t pendingButton = 0;
volatile uint32_t lastButtonEdgeMs[4] = {0, 0, 0, 0};

void IRAM_ATTR onButtonEdge(void *arg)
{
  int i = (int)(intptr_t)arg;
  uint32_t now = millis();
  // A press is a falling edge after 50 ms of quiet (debounce)
  bool pressed = digitalRead(BUTTON_PINS[i]) == LOW && now - lastButtonEdgeMs[i] > 50;
  lastButtonEdgeMs[i] = now;
  if (pressed)
  {
    pendingButton = i + 1;
    if (buttonLedTask)
    {
      BaseType_t taskWoken = pdFALSE;
      xTaskNotifyFromISR(buttonLedTask, i + 1, eSetValueWithOverwrite, &taskWoken);
      portYIELD_FROM_ISR(taskWoken);
    }
  }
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
    {
      pendingButton = i + 1;
      if (buttonLedTask)
        xTaskNotify(buttonLedTask, i + 1, eSetValueWithOverwrite);
    }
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

bool indoorSensorOk = false; // Did the last reading work?

String i2cDevices;           // Addresses that answered when the sensor did not

// Frees the I2C bus if a device got stuck halfway through a transfer
void recoverI2C()
{
  Wire.end();
  pinMode(SDA, INPUT_PULLUP);
  pinMode(SCL, OUTPUT_OPEN_DRAIN);
  for (int i = 0; i < 9; i++)
  {
    digitalWrite(SCL, LOW);
    delayMicroseconds(10);
    digitalWrite(SCL, HIGH);
    delayMicroseconds(10);
  }
  Wire.begin();
}

bool readSht41(sensors_event_t &humidity, sensors_event_t &temp)
{
  // Only until it works once: the library crashes if begin() fails after a success
  static bool started = false;
  if (!started)
    started = sht4.begin(&Wire);
  if (!started)
    return false;
  sht4.setPrecision(SHT4X_HIGH_PRECISION);
  return sht4.getEvent(&humidity, &temp);
}

void readIndoorSensor()
{
  sensors_event_t humidity, temp;
  indoorSensorOk = false;
  for (int attempt = 1; attempt <= 3 && !indoorSensorOk; attempt++)
  {
    if (attempt > 1)
    {
      recoverI2C();
      delay(20);
    }
    indoorSensorOk = readSht41(humidity, temp);
  }
  if (indoorSensorOk)
  {
    rtcState.indoorTempC = temp.temperature;
    rtcState.indoorRH = humidity.relative_humidity;
    Serial.printf("[MagTag] Indoor SHT41: %.1fC  %.0f%% RH\n", rtcState.indoorTempC, rtcState.indoorRH);
    return;
  }
  i2cDevices = "";
  for (int address = 0x08; address < 0x78; address++)
  {
    Wire.beginTransmission(address);
    if (Wire.endTransmission() == 0)
      i2cDevices += String(" 0x") + String(address, HEX);
  }
  if (i2cDevices.length() == 0)
    i2cDevices = " none";
  Serial.printf("[MagTag] SHT41 (0x44) not working. I2C devices found:%s\n", i2cDevices.c_str());
}

// "21.3°C", or dashes when the sensor can't be read
String indoorTempText()
{
  return (indoorSensorOk ? String(rtcState.indoorTempC, 1) : String("--")) + "\xB0"
                                                                              "C";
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
  if (useTestDateTime)
    return; // Test time is set once at boot; don't rewind it on every update
  sntp_set_sync_status(SNTP_SYNC_STATUS_RESET);
  configTzTime(TZ_INFO, NTP_SERVER);
  // Wait for a new answer; the clock may already be running on an older one
  for (int i = 0; i < 100; i++)
  {
    if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED)
    {
      Serial.println("[MagTag] NTP time set");
      return;
    }
    delay(100);
  }
  Serial.println("[MagTag] No answer from NTP");
}

// Sets "UPD HH:MM" from the server's own clock, so it is the real time of the
// download even when test mode fakes the device clock.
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
  else if (useTestDateTime && strlen(dateBuf) == 10)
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

void addGuardianHeadline(String t)
{
  t.trim();
  t = utf8ToLatin1(t);
  char *dst = rtcState.guardianHeadlines[rtcState.guardianCount++];
  strncpy(dst, t.c_str(), MAX_HEADLINE_LEN - 1);
  dst[MAX_HEADLINE_LEN - 1] = '\0';
  Serial.printf("[MagTag]   G%d: %s\n", rtcState.guardianCount, dst);
}

// Adds the newest headlines of one search to `items`, newest first.
void fetchGuardianSearch(const GuardianSearch &search, GuardianItem *items, int &count)
{
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  String url = "https://content.guardianapis.com/search?order-by=newest&page-size=" + String(search.count);
  url += "&";
  url += search.query;
  url.replace("|", "%7C");
  url += "&api-key=" GUARDIAN_API_KEY; // Don't print the URL: it holds the key
  if (!http.begin(client, url))
    return;
  int code = http.GET();
  Serial.printf("[MagTag] Guardian API HTTP %d (%s)\n", code, search.query);
  if (code == 200)
  {
    String body = http.getString();
    JsonDocument filter;
    filter["response"]["results"][0]["webTitle"] = true;
    filter["response"]["results"][0]["webPublicationDate"] = true;
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, body, DeserializationOption::Filter(filter));
    if (err)
      Serial.printf("[MagTag] Guardian JSON err: %s\n", err.c_str());
    for (JsonObject r : doc["response"]["results"].as<JsonArray>())
    {
      String title = r["webTitle"] | "";
      String published = r["webPublicationDate"] | "";
      bool skip = title.length() == 0 || count >= MAX_HEADLINES;
      for (int i = 0; i < count && !skip; i++)
        skip = items[i].title == title; // Found by an earlier search too
      if (skip)
        continue;
      int pos = count++;
      for (; pos > 0 && items[pos - 1].published < published; pos--)
        items[pos] = items[pos - 1];
      items[pos].published = published;
      items[pos].title = title;
    }
  }
  http.end();
}

// The Guardian Open Platform API: GUARDIAN_SEARCHES mixed, newest first.
// Returns false (and keeps the old headlines) if there is no key or no answer.
bool fetchGuardianApi()
{
  if (strlen(GUARDIAN_API_KEY) == 0 || strcmp(GUARDIAN_API_KEY, "xxx") == 0)
  {
    Serial.println("[MagTag] No GUARDIAN_API_KEY in secrets.h");
    return false;
  }
  static const GuardianSearch searches[] = {GUARDIAN_SEARCHES};
  GuardianItem items[MAX_HEADLINES];
  int count = 0;
  for (const GuardianSearch &search : searches)
    fetchGuardianSearch(search, items, count);
  if (count == 0)
    return false;
  rtcState.guardianCount = 0;
  for (int i = 0; i < count; i++)
    addGuardianHeadline(items[i].title);
  return true;
}

// Fallback without a key: the RSS feed with news reports from all sections
void fetchGuardianRss()
{
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, "https://www.theguardian.com/tone/news/rss"))
    return;
  int code = http.GET();
  Serial.printf("[MagTag] Guardian RSS HTTP %d\n", code);
  if (code == 200)
  {
    String xml = http.getString();
    int pos = xml.indexOf("<item>");
    if (pos >= 0)
      rtcState.guardianCount = 0;
    while (pos >= 0 && rtcState.guardianCount < MAX_HEADLINES)
    {
      int titleStart = xml.indexOf("<title>", pos);
      if (titleStart < 0)
        break;
      int titleEnd = xml.indexOf("</title>", titleStart);
      if (titleEnd < 0)
        break;
      String t = xml.substring(titleStart + 7, titleEnd);
      t.replace("<![CDATA[", "");
      t.replace("]]>", "");
      t.replace("&apos;", "'");
      t.replace("&#x27;", "'");
      t.replace("&quot;", "\"");
      t.replace("&amp;", "&");
      addGuardianHeadline(t);
      pos = xml.indexOf("<item>", titleEnd);
    }
  }
  http.end();
}

void fetchGuardianHeadlines()
{
  if (!fetchGuardianApi())
    fetchGuardianRss();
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
// Adafruit IO: battery and temperature log
// =============================================================================
bool aioConfigured()
{
  return strlen(IO_KEY) > 0 && strcmp(IO_KEY, "xxx") != 0;
}

// path is what comes after the username. Returns the HTTP code (negative = no connection).
int aioRequest(WiFiClientSecure &client, const char *method, const String &path,
               const String &payload, String *response = nullptr)
{
  HTTPClient http;
  if (!http.begin(client, String("https://io.adafruit.com/api/v2/") + IO_USERNAME + path))
    return -1;
  http.addHeader("X-AIO-Key", IO_KEY);
  http.addHeader("Content-Type", "application/json");
  int code = http.sendRequest(method, payload);
  if (code == 200 && response)
    *response = http.getString();
  else if (code > 0 && code != 200)
    Serial.printf("[MagTag] Adafruit IO says: %.200s\n", http.getString().c_str());
  http.end();
  return code;
}

// What was sent in this update, printed again at the end: the first lines after an
// upload are lost because the serial monitor needs a while to connect
String aioReport;

void aioSend(WiFiClientSecure &client, const char *feed, float value, int decimals)
{
  String path = String("/feeds/") + feed + "/data";
  String payload = String("{\"value\":\"") + String(value, decimals) + "\"}";
  int code = aioRequest(client, "POST", path, payload);
  if (code == 404) // No such feed yet: create it and try again
  {
    // "group.feed" is created as "feed" inside the group
    String name = feed, createPath = "/feeds";
    int dot = name.indexOf('.');
    if (dot > 0)
    {
      createPath += "?group_key=" + name.substring(0, dot);
      name = name.substring(dot + 1);
    }
    code = aioRequest(client, "POST", createPath, "{\"feed\":{\"name\":\"" + name + "\"}}");
    Serial.printf("[MagTag] Adafruit IO: create feed %s -> HTTP %d\n", feed, code);
    code = aioRequest(client, "POST", path, payload);
  }
  const char *result = code == 200                  ? "OK"
                       : code == 401 || code == 403 ? "FAILED: wrong IO_USERNAME or IO_KEY in secrets.h"
                       : code < 0                   ? "FAILED: no connection"
                                                    : "FAILED";
  String line = String("[MagTag] Sent to AIO: ") + feed + " = " + String(value, decimals) +
                " -> " + result + " (HTTP " + code + ")\n";
  Serial.print(line);
  aioReport += line;
}

// WiFi must be connected
void sendToAdafruitIO()
{
  aioReport = "";
  if (!aioConfigured())
  {
    aioReport = "[MagTag] Not sent to AIO: IO_USERNAME / IO_KEY not set in secrets.h\n";
    return;
  }
  WiFiClientSecure client;
  client.setInsecure();
  aioSend(client, AIO_FEED_BATTERY, rtcState.batteryVoltage, 3);
  if (indoorSensorOk)
  {
    aioSend(client, AIO_FEED_TEMPERATURE, rtcState.indoorTempC, 2);
    aioSend(client, AIO_FEED_HUMIDITY, rtcState.indoorRH, 1);
  }
  else
  {
    aioReport += "[MagTag] Not sent to AIO: temperature and humidity (SHT41 at 0x44 not working, I2C devices found:" +
                 i2cDevices + ")\n";
  }
}

// "2026-12-30T20:59:44Z" -> seconds since 1970 (UTC), 0 if unreadable
int64_t parseIsoUtc(const char *iso)
{
  int y, mo, d, h, mi, s;
  if (!iso || sscanf(iso, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6)
    return 0;
  // Days since 1970 (the year is counted from March, so leap days come last)
  if (mo <= 2)
  {
    y--;
    mo += 12;
  }
  int64_t days = 365LL * y + y / 4 - y / 100 + y / 400 + (153 * (mo - 3) + 2) / 5 + d - 1 - 719468;
  return days * 86400 + h * 3600 + mi * 60 + s;
}

// Averages an Adafruit IO chart response into one value per pixel column
// (value * scale, or GRAPH_NO_DATA). Also sets the graph's end time and gap limit.
bool parseGraphSeries(const char *json, int hours, float scale, int16_t *out)
{
  JsonDocument doc;
  if (deserializeJson(doc, json))
    return false;
  int64_t end = parseIsoUtc(doc["parameters"]["end_time"]);
  if (end == 0)
    return false;
  rtcState.graph.endEpoch = end;
  // Draw a line between readings at most this far apart, so real gaps show
  int spacing = max(FULL_UPDATE_INTERVAL_MINUTES, doc["parameters"]["resolution"] | 0);
  rtcState.graph.maxGapMin = 3 * spacing;

  static float sum[GRAPH_POINTS];
  static uint16_t count[GRAPH_POINTS];
  memset(sum, 0, sizeof(sum));
  memset(count, 0, sizeof(count));
  int64_t span = hours * 3600LL;
  for (JsonArray point : doc["data"].as<JsonArray>())
  {
    const char *value = point[1]; // Values are sent as text
    int64_t t = parseIsoUtc(point[0]);
    int64_t i = (t - (end - span)) * GRAPH_POINTS / span;
    if (!value || t < end - span || i >= GRAPH_POINTS)
      continue;
    sum[i] += atof(value);
    count[i]++;
  }
  for (int i = 0; i < GRAPH_POINTS; i++)
    if (count[i] > 0)
      out[i] = (int16_t)constrain(lroundf(sum[i] / count[i] * scale), -32767L, 32767L);
  return true;
}

// Downloads both graphs for the chosen time span
void fetchGraphs(bool connected)
{
  GraphData &g = rtcState.graph;
  g.spanHours = GRAPH_SPANS[rtcState.graphSpan]; // Also set on failure, so we don't retry every minute
  g.status = 200;
  for (int i = 0; i < GRAPH_POINTS; i++)
    g.battery[i] = g.temperature[i] = GRAPH_NO_DATA;
  if (!aioConfigured())
  {
    g.status = GRAPH_NOT_CONFIGURED;
    return;
  }
  if (!connected)
  {
    g.status = GRAPH_NO_WIFI;
    return;
  }
  WiFiClientSecure client;
  client.setInsecure();
  for (bool battery : {true, false})
  {
    const char *feed = battery ? AIO_FEED_BATTERY : AIO_FEED_TEMPERATURE;
    String body;
    int code = aioRequest(client, "GET", String("/feeds/") + feed + "/data/chart?hours=" + String(g.spanHours), "", &body);
    if (code == 200 && !parseGraphSeries(body.c_str(), g.spanHours, battery ? 1000 : 100, battery ? g.battery : g.temperature))
      code = GRAPH_BAD_REPLY;
    Serial.printf("[MagTag] Adafruit IO: %s, %d h -> %d (%d bytes)\n", feed, g.spanHours, code, body.length());
    if (code != 200 && code != 404) // 404 = nothing has been sent yet
      g.status = code;
  }
}

// Connects WiFi only if the chosen graph has not been downloaded since the last full update
void ensureGraphs()
{
  if (rtcState.graph.spanHours == GRAPH_SPANS[rtcState.graphSpan])
    return;
  fetchGraphs(aioConfigured() && connectWiFi());
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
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
  display.print(indoorTempText());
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
  display.printf("BAT %.2f V", rtcState.batteryVoltage);
  display.setCursor(rx, 122);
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
  display.setCursor(portrait ? 8 : SCREEN_W - 72, portrait ? 288 : base);
  display.printf("Upd: %s", rtcState.lastUpdateHHMM);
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
  drawViewFrame(isGuardian ? "THE GUARDIAN" : "SVT TEXT - NYHETER", isGuardian ? 23 : 8);

  int count = isGuardian ? rtcState.guardianCount : rtcState.svtCount;
  if (start >= count)
    start = 0;
  display.setFont(&SpecialElite_Regular9pt8b); // The top row stays 6pt
  const int lineH = 14; // Room for 7 lines
  int y = 31;
  int i = start;
  for (; i < count; i++)
  {
    const char *hl = isGuardian ? rtcState.guardianHeadlines[i] : rtcState.svtHeadlines[i];
    String lines[5];
    int n = wrapText(hl, SCREEN_W - 26, lines, 5);
    if (y + (n - 1) * lineH > 120)
      break;
    display.fillCircle(10, y - 4, 2, EPD_BLACK);
    for (int l = 0; l < n; l++)
    {
      display.setCursor(17, y);
      display.print(lines[l]);
      y += lineH;
    }
    y += 3;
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

#define GRAPH_LINES 5 // Horizontal lines per graph, including top and bottom

// Finds the tightest axis with GRAPH_LINES evenly spaced lines, all on whole numbers,
// that holds lo to hi. Never above limit (hi must not be above it either).
void wholeAxis(float lo, float hi, int limit, int &first, int &step)
{
  int bottom = (int)floorf(lo + 0.01f), top = (int)ceilf(hi - 0.01f); // 0.01: rounding errors
  const int gaps = GRAPH_LINES - 1;
  step = max(1, (top - bottom + gaps - 1) / gaps);
  int spare = step * gaps - (top - bottom);
  first = min(bottom - spare / 2, limit - step * gaps); // Center the curve
}

// Vertical grid lines at round local times; labels only when labelY > 0
void drawTimeGrid(int x0, int top, int bottom, int labelY)
{
  const GraphData &g = rtcState.graph;
  const int hourSteps[] = {1, 2, 3, 6, 12, 24, 48, 72, 120, 168, 240, 336, 720};
  int labelStep = 720, gridStep;
  for (int s : hourSteps)
  {
    if (s * GRAPH_POINTS / g.spanHours >= 34) // Room for a label
    {
      labelStep = s;
      break;
    }
  }
  gridStep = labelStep;
  for (int s : hourSteps)
  {
    if (labelStep % s == 0 && s * GRAPH_POINTS / g.spanHours >= 20)
    {
      gridStep = s;
      break;
    }
  }

  time_t end = (time_t)g.endEpoch;
  struct tm endTm;
  localtime_r(&end, &endTm);
  const char *dayNames[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  int dayStep = max(1, gridStep / 24);
  for (int day = 0; day <= g.spanHours / 24 + 1; day += dayStep)
  {
    for (int hour = 0; hour < 24; hour += min(gridStep, 24))
    {
      // mktime() handles month ends and daylight saving time
      struct tm t = {};
      t.tm_year = endTm.tm_year;
      t.tm_mon = endTm.tm_mon;
      t.tm_mday = endTm.tm_mday - day;
      t.tm_hour = hour;
      t.tm_isdst = -1;
      int64_t age = g.endEpoch - (int64_t)mktime(&t);
      int64_t span = g.spanHours * 3600LL;
      if (age < 0 || age > span)
        continue;
      int x = x0 + GRAPH_POINTS - 1 - (int)(age * (GRAPH_POINTS - 1) / span);
      display.drawFastVLine(x, top, bottom - top, EPD_LIGHT);
      if (labelY <= 0 || (labelStep < 24 ? hour % labelStep : day % (labelStep / 24)) != 0)
        continue;
      char label[8];
      if (hour != 0)
        snprintf(label, sizeof(label), "%02d:00", hour);
      else if (g.spanHours <= 8 * 24)
        strlcpy(label, dayNames[t.tm_wday], sizeof(label));
      else
        snprintf(label, sizeof(label), "%d/%d", t.tm_mday, t.tm_mon + 1);
      display.drawFastVLine(x, bottom, 3, EPD_DARK);
      int16_t bx, by;
      uint16_t bw, bh;
      display.getTextBounds(label, 0, 0, &bx, &by, &bw, &bh);
      int lx = constrain(x - (int)bw / 2, x0 - 6, SCREEN_W - 6 - (int)bw);
      display.setCursor(lx - bx, labelY);
      display.print(label);
    }
  }
}

// Values are points / scale. The axis lines are at multiples of 1 / unit, e.g. unit
// 100 = hundredths, written with the given number of decimals. Values above
// maxValue are drawn as maxValue, and the axis never goes higher.
void drawGraph(const int16_t *points, float scale, int unit, int decimals, float maxValue, int top, int bottom, int labelY)
{
  const int x0 = 40; // Left axis; the plot is GRAPH_POINTS pixels wide
  float lo = 1e9f, hi = -1e9f;
  for (int i = 0; i < GRAPH_POINTS; i++)
  {
    if (points[i] == GRAPH_NO_DATA)
      continue;
    float v = min(points[i] / scale, maxValue);
    lo = min(lo, v);
    hi = max(hi, v);
  }
  bool empty = lo > hi;

  display.setTextColor(EPD_BLACK);
  if (!empty)
    drawTimeGrid(x0, top, bottom, labelY);
  if (!empty)
  {
    int first, step;
    wholeAxis(lo * unit, hi * unit, lroundf(maxValue * unit), first, step);
    lo = (float)first / unit;
    hi = (float)(first + step * (GRAPH_LINES - 1)) / unit;
    display.setFont(nullptr); // Built-in 5x7 font: 6pt digits are too tall for 5 lines
    for (int i = 0; i < GRAPH_LINES; i++)
    {
      int y = bottom - i * (bottom - top) / (GRAPH_LINES - 1);
      display.drawFastHLine(x0, y, GRAPH_POINTS, EPD_LIGHT);
      display.drawFastHLine(x0 - 3, y, 3, EPD_DARK);
      char label[10];
      snprintf(label, sizeof(label), "%.*f", decimals, (float)(first + i * step) / unit);
      display.setCursor(x0 - 4 - 6 * (int)strlen(label), y - 3); // 6 px per character
      display.print(label);
    }
    display.setFont(&SpecialElite_Regular6pt8b);
  }
  display.drawFastVLine(x0, top, bottom - top, EPD_DARK);
  display.drawFastHLine(x0, bottom, GRAPH_POINTS, EPD_DARK);
  if (empty)
  {
    display.setCursor(x0 + 8, (top + bottom) / 2 + 3);
    display.print("No data yet");
    return;
  }

  int maxGap = max(2, rtcState.graph.maxGapMin * GRAPH_POINTS / (rtcState.graph.spanHours * 60) + 1);
  int lastI = -1, lastY = 0;
  for (int i = 0; i < GRAPH_POINTS; i++)
  {
    if (points[i] == GRAPH_NO_DATA)
      continue;
    int y = bottom - lroundf((min(points[i] / scale, maxValue) - lo) / (hi - lo) * (bottom - top));
    bool joined = lastI >= 0 && i - lastI <= maxGap;
    // Two pixels thick, to stand out from the grid
    display.drawLine(x0 + (joined ? lastI : i), joined ? lastY : y, x0 + i, y, EPD_BLACK);
    display.drawLine(x0 + (joined ? lastI : i), (joined ? lastY : y) - 1, x0 + i, y - 1, EPD_BLACK);
    lastI = i;
    lastY = y;
  }
}

// Battery voltage above indoor temperature, from Adafruit IO, on a shared time axis
void drawGraphsView()
{
  const GraphData &g = rtcState.graph;
  display.setRotation(0);
  display.clearBuffer();
  // Top row: current values, time span, clock
  char text[48];
  snprintf(text, sizeof(text), "Battery %.2fV  Indoor %s", rtcState.batteryVoltage, indoorTempText().c_str());
  drawViewFrame(text);
  int hours = GRAPH_SPANS[rtcState.graphSpan];
  display.setCursor(196, 13);
  if (hours > 72 && hours % 24 == 0)
    display.printf("%d days", hours / 24);
  else
    display.printf("%d hours", hours);

  if (g.status != 200)
  {
    display.setCursor(8, 34);
    if (g.status == GRAPH_NOT_CONFIGURED)
      display.print("Set IO_USERNAME and IO_KEY in secrets.h");
    else if (g.status == GRAPH_NO_WIFI)
      display.print("No WiFi");
    else if (g.status == 401 || g.status == 403)
      display.print("Adafruit IO: wrong username or key");
    else
      display.printf("Adafruit IO error %d", g.status);
  }
  else
  {
    drawGraph(g.battery, 1000, 100, 2, GRAPH_BATTERY_MAX_V, 23, 59, 0);
    display.setCursor(42, 70); // Clear of the axis labels
    display.print("Indoor temperature");
    drawGraph(g.temperature, 100, 1, 0, 1000.0f, 74, 110, 122);
  }
  display.setFont(nullptr);
  display.display();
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
  case VIEW_NEWS:
    rtcState.nextNewsStart = drawNewsView(rtcState.newsGuardian, rtcState.newsStart[rtcState.newsGuardian]);
    break;
  case VIEW_GRAPHS:
    ensureGraphs();
    drawGraphsView();
    break;
  case VIEW_FORECAST:
    drawForecastView(0);
    break;
  default:
    drawMainCalendarView();
    break;
  }
}

// Switches view. Pressing the same button again:
//  - News: the other source, so SVT page 1, Guardian page 1, SVT page 2, ...
//  - Graphs: the next time span
void selectView(int button)
{
  uint8_t view = button - 1;
  bool again = view == rtcState.view;
  if (view == VIEW_NEWS)
  {
    if (again)
    {
      rtcState.newsStart[rtcState.newsGuardian] = rtcState.nextNewsStart;
      rtcState.newsGuardian = !rtcState.newsGuardian;
    }
    else
    {
      rtcState.newsStart[0] = rtcState.newsStart[1] = 0;
      rtcState.newsGuardian = false;
    }
  }
  else if (view == VIEW_GRAPHS)
  {
    rtcState.graphSpan = again ? (rtcState.graphSpan + 1) % GRAPH_SPAN_COUNT : 0;
  }
  rtcState.view = view;
  Serial.printf("[MagTag] Button %d -> view %d\n", button, view);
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
  if (neoPixelLock)
    xSemaphoreTake(neoPixelLock, portMAX_DELAY); // Let a button flash finish first
  playAlarm(ending);
  if (neoPixelLock)
    xSemaphoreGive(neoPixelLock);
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

// millis() at the last successful full update (used while staying awake in debug mode)
uint32_t lastFullUpdateMs = 0;

// Connects WiFi, then refreshes time, weather, calendar and news.
void performFullUpdate()
{
  Serial.println("[MagTag] Connecting WiFi...");
  if (connectWiFi())
  {
    Serial.println("[MagTag] WiFi connected. Syncing NTP & fetching data...");
    syncNtpTime();
    // Count from the start of the update, so the next one isn't pushed a minute later
    time(&rtcState.lastFullUpdateEpoch);
    lastFullUpdateMs = millis();
    sendToAdafruitIO();
    fetchWeather();
    Serial.println("[MagTag] Weather done");
    fetchCalendar();
    Serial.printf("[MagTag] Calendar done (%d events)\n", rtcState.eventCount);
    rtcState.newsStart[0] = rtcState.newsStart[1] = 0; // New headlines: start from the first page
    fetchGuardianHeadlines();
    Serial.printf("[MagTag] Guardian done (%d headlines)\n", rtcState.guardianCount);
    fetchTextTvHeadlines();
    Serial.printf("[MagTag] SVT Text done (%d headlines)\n", rtcState.svtCount);
    rtcState.graph.spanHours = 0; // There is a new reading: download again when shown
    if (rtcState.view == VIEW_GRAPHS && shownRotation == 0)
      fetchGraphs(true);
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);

    Serial.print(aioReport);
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
  setupButtonLeds();
  setupButtons(); // Flashes the light at once if a button woke us
  rtc_gpio_deinit((gpio_num_t)ACCEL_INT_PIN);
  if (!wokeFromSleep)
  {
    // D11 held at start, or pressed during this wait, starts test mode
    delay(5); // Let the pull-up settle
    bool held = digitalRead(BTN_4) == LOW;
    if (held && buttonLedTask)
      xTaskNotify(buttonLedTask, 4, eSetValueWithOverwrite);
    delay(1500); // Also time to open the serial monitor
    useTestDateTime = held || pendingButton == 4;
    if (pendingButton == 4)
      pendingButton = 0; // Don't open the forecast as well
  }
  Serial.println("\n[MagTag] Booting...");
  Wire.begin();

  // The clock survives deep sleep but the time zone setting does not
  setenv("TZ", TZ_INFO, 1);
  tzset();
  if (!wokeFromSleep)
  {
    setStartDateTime();
    Serial.println(useTestDateTime ? "[MagTag] D11 pressed at start: using the test date" : "[MagTag] Using the real date");
  }

  Serial.println("[MagTag] Initializing display...");
  display.begin(THINKINK_GRAYSCALE4);

  rtcState.batteryVoltage = readBatteryVoltage();
  Serial.printf("[MagTag] Battery: %.2fV\n", rtcState.batteryVoltage);
  readIndoorSensor();

  time_t nowEpoch;
  time(&nowEpoch);

  bool needFullUpdate = !rtcState.valid ||
                        (nowEpoch - rtcState.lastFullUpdateEpoch) >= (FULL_UPDATE_INTERVAL_MINUTES * 60 - 30);

  checkAlarm(); // Before the slow WiFi update, so the alarm is on time
  if (needFullUpdate)
  {
    performFullUpdate();
  }
  else
  {
    Serial.println("[MagTag] Skipping WiFi (clock-only wake)");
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

#if !DEBUG_NO_DEEP_SLEEP && !FORCE_CALENDAR_MODE
  // Buttons pressed while the screen was refreshing
  while ((btn = takePressedButton()) > 0)
  {
    if (shownRotation != 0)
      continue;
    selectView(btn);
    drawCurrentView(shownRotation);
  }
#endif

#if DEBUG_NO_DEEP_SLEEP
  Serial.println("[MagTag] DEBUG_NO_DEEP_SLEEP=1 — staying awake (deep sleep disabled).");
  Serial.flush();
#else
  Serial.println("[MagTag] Done. Entering deep sleep.");
  Serial.flush();
  if (neoPixelLock)
    xSemaphoreTake(neoPixelLock, portMAX_DELAY); // Let a button flash finish first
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
          millis() - lastFullUpdateMs >= FULL_UPDATE_INTERVAL_MINUTES * 60000UL - 30000UL)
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
