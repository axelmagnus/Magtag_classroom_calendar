# MagTag Classroom Calendar

An **Adafruit MagTag** (ESP32-S2, 2.9" 296×128 4-level grayscale e-ink) classroom calendar, weather, and news display.

## Features

* **Dead-reckoning clock:** Keeps time via the ESP32-S2 RTC across deep sleep and wakes once per minute (without WiFi). NTP is only re-synced on full WiFi updates (controlled by `FULL_UPDATE_INTERVAL_MINUTES` in `config.h`).
* **Classroom calendar view (Landscape):** Ongoing event in the **largest font** (between events: the next one, marked `Next:`), upcoming events below in a smaller font, and a compact clock in the header.
* **Weather & battery panel (Right side):** Live outdoor temperature (**Open-Meteo**), indoor temperature (**SHT41**), forecast rows for the next upcoming **08 / 12 / 16** (passed hours roll over to tomorrow) with 4-level grayscale icons, **battery voltage only** (no %), and the **last full update timestamp (`UPD HH:MM`)** so you can see at what voltage the MagTag drops out.
* **3-minute alarm before an event starts and ends:** Plays the first 4 bars of Beethoven's *Ode to Joy* on the MagTag's onboard speaker while the 4 NeoPixels follow the notes like a scale (one pixel per note; pink = one step over the top), followed by three heavy blinks: **blue** = starting soon, **orange** = ending soon (`melody.h`). Set the times and brightness in `config.h`.
* **Buttons choose the view** (it stays until another button is pressed):
  * `BTN_1` (D15): Calendar + weather/battery panel
  * `BTN_2` (D14): The Guardian World News (press again for more headlines)
  * `BTN_3` (D12): SVT Text / Swedish news via `api.texttv.nu` (press again for more headlines)
  * `BTN_4` (D11): 5-day forecast: icon, high/low (feels-like high/low), chance of precipitation, precipitation for the day in mm, short description when there is room, today's sunrise/sunset, and battery voltage
* **Turned on either side (LIS3DH accelerometer):** the 5-day forecast in portrait (without the mm amounts). Turning it also wakes it from deep sleep (LIS3DH interrupt on GPIO 9). Turn it back to return to the chosen view.
* **Test Date/Time macro:** Set `USE_TEST_DATETIME 1` in `config.h` to bench-test layout and alarms at any date/time.

## Setup

1. Copy `Magtag_classroom_calendar/secrets.h.example` to `Magtag_classroom_calendar/secrets.h` and fill in your WiFi credentials and Google Apps Script `CALENDAR_URL`. (`secrets.h` is git-ignored.)
2. In **Arduino IDE**, select board **Adafruit MagTag 2.9"**.
3. Install libraries via Library Manager:
   * `Adafruit ThinkInk` (and `Adafruit EPD` / `Adafruit GFX`)
   * `Adafruit LIS3DH`
   * `Adafruit SHT4x Library`
   * `Adafruit NeoPixel`
   * `ArduinoJson`
4. Open `Magtag_classroom_calendar/Magtag_classroom_calendar.ino`, adjust `config.h` (`FILTER_LOCATION`, `WEATHER_LAT`, `WEATHER_LON`, `FULL_UPDATE_INTERVAL_MINUTES`), and upload.

## Fonts to Convert (Optional)

The sketch compiles immediately with Adafruit GFX's built-in font. To use **Special Elite** with Swedish characters (`° å ä ö Å Ä Ö`), convert `SpecialElite-Regular.ttf` to 8-bit Latin-1 (`0x20`–`0xFF`) headers using `fontconvert`:

```bash
./fontconvert SpecialElite-Regular.ttf 6  0x20 0xFF > SpecialElite_6pt.h
./fontconvert SpecialElite-Regular.ttf 9  0x20 0xFF > SpecialElite_9pt.h
./fontconvert SpecialElite-Regular.ttf 12 0x20 0xFF > SpecialElite_12pt.h
```

Place the `.h` files inside `Magtag_classroom_calendar/` and uncomment the `#include` lines at the top of the `.ino` file.

## Weather Icons

`icons.h` draws crisp 4-level grayscale weather icons out of the box. To swap in the exact sprites from the [Adafruit MagTag Weather guide](https://learn.adafruit.com/magtag-weather/overview), convert them to 2-bit/4-level arrays and drop them into `drawWeatherIcon()`.
