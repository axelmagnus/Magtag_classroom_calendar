# MagTag Classroom Calendar

An **Adafruit MagTag** (ESP32-S2, 2.9" 296×128 4-level grayscale e-ink) classroom calendar, weather, and news display.

## Features

* **Free-running clock:** The ESP32-S2's internal RTC keeps time across deep sleep, and the MagTag wakes once per minute (without WiFi) to update the screen. The clock is set from the internet (NTP) at every full WiFi update (`FULL_UPDATE_INTERVAL_MINUTES` in `config.h`).
* **Classroom calendar view (Landscape):** Ongoing event in the **largest font** (between events: the next one, marked `Next:`), upcoming events below in a smaller font, and a compact clock in the header.
* **Weather & battery panel (Right side):** Live outdoor temperature (**Open-Meteo**), indoor temperature (**SHT41**, read once a minute; `--°C` means the sensor did not answer), forecast rows for the next upcoming **08 / 12 / 16** (passed hours roll over to tomorrow) with 4-level grayscale icons, **battery voltage only** (no %), and the **last full update timestamp (`UPD HH:MM`)** so you can see at what voltage the MagTag drops out.
* **3-minute alarm before an event starts and ends:** Plays the first 4 bars of Beethoven's *Ode to Joy* on the MagTag's onboard speaker while the 4 NeoPixels follow the notes like a scale (one pixel per note; pink = one step over the top), followed by three heavy blinks: **blue** = starting soon, **orange** = ending soon (`melody.h`). Set the times and brightness in `config.h`.
* **Buttons choose the view** (it stays until another button is pressed). The light above the button flashes once to confirm the press (`BUTTON_LED_BRIGHTNESS` in `config.h`):
  * `BTN_1` (D15): Calendar + weather/battery panel
  * `BTN_2` (D14): News. SVT Text (via `api.texttv.nu`) and The Guardian take turns: each press shows the next page from the other one. The Guardian shows the 5 newest world and 5 newest Europe news reports, sorted by time (`GUARDIAN_SEARCHES` in `config.h`, via its Open Platform API; without an API key, the `tone/news` RSS feed)
  * `BTN_3` (D12): Battery voltage and indoor temperature graphs from **Adafruit IO**: 48 hours first, press again for 24 hours, 7 days and 30 days (`GRAPH_SPANS_HOURS` in `config.h`). The top row shows the current values. The scales fit the readings, with five lines at whole degrees and hundredths of a volt; the battery scale stops at `GRAPH_BATTERY_MAX_V` (4.20 V)
  * `BTN_4` (D11): 5-day forecast: icon, high/low (feels-like high/low), chance of precipitation, precipitation for the day in mm, short description when there is room, today's sunrise/sunset, and battery voltage
* **Turned on either side (LIS3DH accelerometer):** the 5-day forecast in portrait (without the mm amounts). Turning it also wakes it from deep sleep (LIS3DH interrupt on GPIO 9). Turn it back to return to the chosen view.
* **Battery log:** Battery voltage, indoor temperature and humidity are sent to Adafruit IO at every full WiFi update (`FULL_UPDATE_INTERVAL_MINUTES`, 15 minutes). The feeds are `battery`, `temp` and `humidity` in the group `magtag-classroom-calendar`. Create the group on Adafruit IO first; missing feeds are created automatically. What was sent, or why not, is printed to serial at the end of each update.
* **SHT41 power:** The STEMMA QT connector is always powered, also in deep sleep, so the sensor board's power LED drains the battery all the time.
* **Test date/time:** Hold `BTN_4` (D11) while you press and release **RESET**, until its light flashes, to test layout and alarms at the date and time set with `TEST_YEAR` ... `TEST_SECOND` in `config.h`. Press **RESET** again to go back to the real date and time.

## Setup

1. Copy `Magtag_classroom_calendar/secrets.h.example` to `Magtag_classroom_calendar/secrets.h` and fill in your WiFi credentials, Google Apps Script `CALENDAR_URL`, Adafruit IO username and key (`IO_USERNAME`, `IO_KEY`), and a free Guardian API key (`GUARDIAN_API_KEY`, optional, from [open-platform.theguardian.com](https://open-platform.theguardian.com/access/)). (`secrets.h` is git-ignored.)
2. In **Arduino IDE**, select board **Adafruit MagTag 2.9"**.
3. Install libraries via Library Manager:
   * `Adafruit ThinkInk` (and `Adafruit EPD` / `Adafruit GFX`)
   * `Adafruit LIS3DH`
   * `Adafruit SHT4x Library`
   * `Adafruit NeoPixel`
   * `ArduinoJson`
4. Open `Magtag_classroom_calendar/Magtag_classroom_calendar.ino`, adjust `config.h` (`FILTER_LOCATION`, `WEATHER_LAT`, `WEATHER_LON`, `FULL_UPDATE_INTERVAL_MINUTES`), and upload.

## Compile, Upload & Monitor from VS Code (macOS)

The repo has a VS Code task that does everything in one go, so you don't need the Arduino IDE. It runs `flash.sh`, which finds the MagTag's USB port, compiles, uploads and opens the serial monitor.

**You need** [`arduino-cli`](https://arduino.github.io/arduino-cli/) with the ESP32 boards installed, plus the libraries listed under Setup:

```bash
brew install arduino-cli
arduino-cli core update-index
arduino-cli core install esp32:esp32
```

**To use it:**

1. Open the repo folder in VS Code and connect the MagTag by USB.
2. Press **Cmd+Shift+B** (or *Terminal > Run Build Task*). You can also run `./flash.sh` in a terminal.
3. Press **Ctrl+C** in the terminal to close the serial monitor. Running the task again closes it for you.

Every line starts with the time, and the time taken to compile and upload is shown.

**Good to know:**

* **No port found:** the MagTag is probably in deep sleep, where USB is off. Hold **BOOT**, press **RESET**, release **BOOT**, and run the task again. Press **RESET** afterwards if the sketch doesn't start.
* **The monitor closes after a while:** that's deep sleep too. Set `DEBUG_NO_DEEP_SLEEP 1` in `config.h` while testing.
* **`Could not configure port` at the end of an upload:** the USB port closes when the MagTag restarts. If the script then says `Upload OK`, everything was written and verified.

## Fonts

The converted fonts are already in `Magtag_classroom_calendar/fonts/`, so you only need this to add another size or font. The sketch uses [Special Elite](https://fonts.google.com/specimen/Special+Elite) in 6, 9 and 16 pt, with the Swedish characters and `°` (`å ä ö Å Ä Ö`).

Adafruit's `fontconvert` turns a `.ttf` file into a `.h` file. It comes with the Adafruit GFX library, but you have to build it once (macOS):

```bash
brew install freetype
cd ~/Documents/Arduino/libraries/Adafruit_GFX_Library/fontconvert
cc fontconvert.c -I$(brew --prefix freetype)/include/freetype2 -L$(brew --prefix freetype)/lib -lfreetype -o fontconvert
```

Get the font (or use *Get font* on Google Fonts) and convert it, here to 14 pt:

```bash
curl -L -o SpecialElite_Regular.ttf https://github.com/google/fonts/raw/main/apache/specialelite/SpecialElite-Regular.ttf
./fontconvert SpecialElite_Regular.ttf 14 32 255 > SpecialElite_Regular14pt8b.h
```

* `14` is the size. `32 255` are the first and last characters (Latin-1), which includes `å ä ö °`. Write them as ordinary numbers: `0x20 0xFF` gives an empty font.
* The font's name in the code comes from the name of the `.ttf` file, the size and `8b` (8-bit): `SpecialElite_Regular14pt8b`.

Then move the `.h` file to `Magtag_classroom_calendar/fonts/` and use it in the sketch:

```cpp
#include "fonts/SpecialElite_Regular14pt8b.h"
display.setFont(&SpecialElite_Regular14pt8b);
```

Text has to be converted from UTF-8 with `utf8ToLatin1()` before it is printed, otherwise `å ä ö` come out wrong.

## Weather Icons

`icons.h` draws crisp 4-level grayscale weather icons out of the box. To swap in the exact sprites from the [Adafruit MagTag Weather guide](https://learn.adafruit.com/magtag-weather/overview), convert them to 2-bit/4-level arrays and drop them into `drawWeatherIcon()`.
