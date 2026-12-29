# MagTag Classroom Calendar

An **Adafruit MagTag** (ESP32-S2, 2.9" 296×128 4-level grayscale e-ink) adaptation of [4.2_Eink_calendar](https://github.com/axelmagnus/4.2_Eink_calendar).

## Features

* **Dead-reckoning clock:** Keeps time via the ESP32-S2 RTC across deep sleep and wakes once per minute (without WiFi). NTP is only re-synced on full WiFi updates (controlled by `FULL_UPDATE_INTERVAL_MINUTES` in `config.h`).
* **Classroom calendar view (Landscape):** Ongoing event in the **largest font**, upcoming events below in a smaller font, and a compact clock in the header.
* **Weather & battery panel (Right side):** Live outdoor temperature (**Open-Meteo**), indoor temperature (**SHT41**), **AM / MID / PM** forecast rows with 4-level grayscale icons, **battery voltage only** (no %), and the **last full update timestamp (`UPD HH:MM`)** so you can see at what voltage the MagTag drops out.
* **3-minute pre-end alarm:** Plays the opening beats of Beethoven's *Ode to Joy* on the MagTag's onboard piezo speaker (`melody.h`).
* **Orientation & button modes (LIS3DH accelerometer):**
  * **Landscape:** Calendar + weather/battery panel.
  * **Portrait (vertical) + any button:** 5-day weather forecast.
  * **Upside down:**
    * `BTN_1`: The Guardian World News (top 3 headlines + small logo)
    * `BTN_2`: The Guardian World News (next 3 headlines)
    * `BTN_3`: SVT Text / Swedish news (first 3 headlines via `api.texttv.nu`)
    * `BTN_4`: SVT Text / Swedish news (next 3 headlines)
* **Test Date/Time macro:** Set `USE_TEST_DATETIME 1` in `config.h` to bench-test layout and alarms at any date/time.

## Setup

1. Copy `Magtag_classroom_calendar/secrets.h.example` to `Magtag_classroom_calendar/secrets.h` and fill in your WiFi credentials, Google Apps Script `CALENDAR_URL`, and `GUARDIAN_API_KEY`. (`secrets.h` is git-ignored.)
2. In **Arduino IDE**, select board **Adafruit MagTag 2.9"**.
3. Install libraries via Library Manager:
   * `Adafruit ThinkInk` (and `Adafruit EPD` / `Adafruit GFX`)
   * `Adafruit LIS3DH`
   * `Adafruit SHT4x Library`
   * `ArduinoJson`
4. Open `Magtag_classroom_calendar/Magtag_classroom_calendar.ino`, adjust `config.h` (`FILTER_LOCATION`, `WEATHER_LAT`, `WEATHER_LON`, `FULL_UPDATE_INTERVAL_MINUTES`), and upload.

## Fonts to Convert (Optional)

The sketch compiles immediately with Adafruit GFX's built-in font. To match the **Special Elite** look from `4.2_Eink_calendar` with Swedish characters (`° å ä ö Å Ä Ö`), convert `SpecialElite-Regular.ttf` to 8-bit Latin-1 (`0x20`–`0xFF`) headers using `fontconvert`:

```bash
./fontconvert SpecialElite-Regular.ttf 6  0x20 0xFF > SpecialElite_6pt.h
./fontconvert SpecialElite-Regular.ttf 9  0x20 0xFF > SpecialElite_9pt.h
./fontconvert SpecialElite-Regular.ttf 12 0x20 0xFF > SpecialElite_12pt.h
```

Place the `.h` files inside `Magtag_classroom_calendar/` and uncomment the `#include` lines at the top of the `.ino` file.

## Weather Icons

`icons.h` draws crisp 4-level grayscale weather icons out of the box. To swap in the exact sprites from the [Adafruit MagTag Weather guide](https://learn.adafruit.com/magtag-weather/overview), convert them to 2-bit/4-level arrays and drop them into `drawWeatherIcon()`.
