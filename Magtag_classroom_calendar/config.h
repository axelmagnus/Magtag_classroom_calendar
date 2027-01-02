#pragma once

// =============================================================================
// MagTag Classroom Calendar — Configuration
// =============================================================================

// Set to 1 while debugging over USB Serial (disables deep sleep).
#define DEBUG_NO_DEEP_SLEEP 0

// Set to 1 to always show the calendar (ignores the buttons and LIS3DH orientation).
#define FORCE_CALENDAR_MODE 0

// WiFi / full data refresh interval (minutes).
// Between full refreshes, the clock runs freely on the ESP32-S2 RTC
// and wakes once per minute (no WiFi) for a partial clock update.
// Battery voltage, indoor temperature and humidity are sent to Adafruit IO at every full refresh.
#define FULL_UPDATE_INTERVAL_MINUTES 15

// Adafruit IO feed keys, written as "group.feed" (or just "feed" without a group).
// A missing feed is created automatically, but the group must already exist.
#define AIO_FEED_BATTERY "magtag-classroom-calendar.battery"
#define AIO_FEED_TEMPERATURE "magtag-classroom-calendar.temp"
#define AIO_FEED_HUMIDITY "magtag-classroom-calendar.humidity"

// Time spans of the graphs in hours: the first is shown first, each new press of
// button 3 shows the next. Add or remove as you like (free accounts keep 30 days).
#define GRAPH_SPANS_HOURS {48, 24, 7 * 24, 30 * 24}

// Top limit of the battery graph (a full battery). Higher readings are drawn at this line.
#define GRAPH_BATTERY_MAX_V 4.20f

// Filter calendar events to a specific room/location (leave "" to disable).
#define FILTER_LOCATION "B413"

// Alarm (Ode to Joy + NeoPixels) this many minutes before an event starts and ends.
#define ALARM_MINUTES_BEFORE_START 3
#define ALARM_MINUTES_BEFORE_END 3

// NeoPixel strength during the alarm (0 = off, 255 = max; very bright up close).
#define ALARM_LED_BRIGHTNESS 255
// Strength of the flash that confirms a button press (0 = no flash).
#define BUTTON_LED_BRIGHTNESS 80
// NeoPixel 0 is at D11 (button 4) and NeoPixel 3 at D15 (button 1), so this must be 1
// for the right light to flash and for low alarm notes to be on the left.
#define ALARM_LEDS_REVERSED 1

// Timezone (POSIX TZ string — Central European Time with DST).
#define TZ_INFO "CET-1CEST,M3.5.0,M10.5.0/3"

// NTP server used only during full WiFi syncs.
#define NTP_SERVER "pool.ntp.org"

// Open-Meteo location (Malmö)
#define CITY_NAME "Malmo"
#define WEATHER_LAT 55.6050
#define WEATHER_LON 13.0038

// Hours shown in the forecast rows (local time, 0-23, all different).
// The next upcoming ones are shown first; passed hours roll over to tomorrow.
#define FORECAST_HOUR_1 9
#define FORECAST_HOUR_2 13
#define FORECAST_HOUR_3 17

// =============================================================================
// Test Date / Time Override (for bench testing without waiting for events)
// =============================================================================
// Hold button 4 (D11) while you press and release RESET to use this date/time.
// It lasts until the next reset or upload; otherwise the real time from NTP is used.
// The update time on the screen is always the real time of the last weather download.
#define TEST_YEAR 2027
#define TEST_MONTH 1
#define TEST_DAY 25
#define TEST_HOUR 9
#define TEST_MINUTE 31
#define TEST_SECOND 0

// Optional: always fetch the calendar for this date, also without D11 (leave "" for today).
#define TEST_CALENDAR_DATE ""

// =============================================================================
// Hardware Pins (Adafruit MagTag — ESP32-S2)
// =============================================================================
// Buttons (active LOW with internal pull-ups)
#define BTN_1 15
#define BTN_2 14
#define BTN_3 12
#define BTN_4 11

// Battery voltage monitor (2:1 resistor divider on MagTag)
#define BATT_MONITOR_PIN 4

// Onboard piezo speaker & shutdown pin (HIGH = enabled)
#define SPEAKER_PIN 17
#define SPEAKER_SHUTDOWN_PIN 16

// Onboard NeoPixels (power pin LOW = enabled)
#define NEOPIXEL_POWER_PIN 21
#define NEOPIXEL_PIN 1
#define NEOPIXEL_COUNT 4

// Accelerometer (LIS3DH I2C)
#define LIS3DH_I2C_ADDR 0x19
#define ACCEL_INT_PIN 9 // LIS3DH INT1, wakes the ESP32-S2 when the MagTag is turned

// SHT41 indoor temp/humidity sensor (I2C)
#define SHT41_I2C_ADDR 0x44

// Screen dimensions (landscape)
#define SCREEN_W 296
#define SCREEN_H 128

// Panel split for main calendar view (right panel 89px)
#define LEFT_PANEL_W 207
#define RIGHT_PANEL_X LEFT_PANEL_W
#define RIGHT_PANEL_W (SCREEN_W - LEFT_PANEL_W)

// Set to 1 to temporarily simulate sunny, rain, snow icons (rows 1-3) & -22C
#define SIMULATE_WEATHER_ICONS 0

// Full grayscale refresh cadence (every N full WiFi updates) to clear ghosting
#define FULL_REFRESH_EVERY_N_UPDATES 1

// Maximum events cached in RTC memory
#define MAX_EVENTS 10
#define MAX_TITLE_LEN 48
#define MAX_TIME_LEN 6

// The Guardian: the newest headlines from each of these searches, mixed and sorted by time.
// {how many, search}. A minus sign leaves a tag out, | means "or".
// Other searches: "section=science|technology&tag=tone/news", "tag=world/sweden"
#define GUARDIAN_SEARCHES                                                             \
  {5, "section=world&tag=tone/news,-tone/minutebyminute,-world/europe-news"}, /* World, not Europe */ \
  {5, "tag=world/europe-news,tone/news,-tone/minutebyminute"} /* Europe */

// Maximum news headlines cached
#define MAX_HEADLINES 10
#define MAX_HEADLINE_LEN 120
