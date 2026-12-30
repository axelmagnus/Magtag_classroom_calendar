#pragma once
#include <Arduino.h>

// =============================================================================
// Weather & Logo Icons (4-level grayscale helpers)
// =============================================================================
// Adafruit MagTag Weather uses 4-level grayscale BMP icons:
//   https://learn.adafruit.com/magtag-weather/overview
// Grayscale color values for ThinkInk_290_Grayscale4_T5:
//   EPD_BLACK = 0x00, EPD_DARK = 0x01, EPD_LIGHT = 0x02, EPD_WHITE = 0x03
//
// The drawWeatherIcon() helper below renders crisp 4-level grayscale icons
// procedurally so the sketch compiles and looks great out of the box.
// To swap in Adafruit's exact BMP sprites, convert them to 2-bit/4-level
// arrays and replace the corresponding case below.

enum WeatherIconId : uint8_t {
  ICON_SUN = 0,
  ICON_PARTLY_CLOUDY,
  ICON_CLOUDY,
  ICON_RAIN,
  ICON_SNOW,
  ICON_STORM,
  ICON_FOG,
  ICON_UNKNOWN
};

inline WeatherIconId wmoToIconId(int wmo) {
  if (wmo == 0) return ICON_SUN;
  if (wmo == 1 || wmo == 2) return ICON_PARTLY_CLOUDY;
  if (wmo == 3) return ICON_CLOUDY;
  if (wmo == 45 || wmo == 48) return ICON_FOG;
  if ((wmo >= 51 && wmo <= 67) || (wmo >= 80 && wmo <= 82)) return ICON_RAIN;
  if ((wmo >= 71 && wmo <= 77) || (wmo == 85 || wmo == 86)) return ICON_SNOW;
  if (wmo >= 95) return ICON_STORM;
  return ICON_UNKNOWN;
}

template <typename DisplayT>
void drawCloud(DisplayT &d, int cx, int cy, int r, uint16_t fill, uint16_t outline) {
  d.fillCircle(cx - r, cy + r / 4, (r * 3) / 4, fill);
  d.fillCircle(cx, cy - r / 4, r, fill);
  d.fillCircle(cx + r, cy + r / 4, (r * 3) / 4, fill);
  d.fillRect(cx - r, cy + r / 4, r * 2, (r * 3) / 4, fill);

  d.drawCircle(cx - r, cy + r / 4, (r * 3) / 4, outline);
  d.drawCircle(cx, cy - r / 4, r, outline);
  d.drawCircle(cx + r, cy + r / 4, (r * 3) / 4, outline);
  d.drawLine(cx - r, cy + r, cx + r, cy + r, outline);
}

template <typename DisplayT>
void drawWeatherIcon(DisplayT &d, WeatherIconId id, int x, int y, int size,
                     uint16_t cBlack, uint16_t cDark, uint16_t cLight) {
  int cx = x + size / 2;
  int cy = y + size / 2;
  int r = max(3, size / 5);
  // Rain, snow, lightning and fog details are designed for r = 4 and scale with it
  auto k = [r](int v) { return r <= 4 ? v : (v * r) / 4; };
  int thick = r <= 4 ? 1 : 2; // Line thickness of those details

  switch (id) {
    case ICON_SUN:
      d.fillCircle(cx, cy, r, cLight);
      d.drawCircle(cx, cy, r, cBlack);
      for (int i = 0; i < 8; i++) {
        float a = i * 0.785398f;
        int x1 = cx + (int)(cosf(a) * (r + 2));
        int y1 = cy + (int)(sinf(a) * (r + 2));
        int x2 = cx + (int)(cosf(a) * (r + max(3, size / 8)));
        int y2 = cy + (int)(sinf(a) * (r + max(3, size / 8)));
        d.drawLine(x1, y1, x2, y2, cDark);
      }
      break;

    case ICON_PARTLY_CLOUDY:
      d.fillCircle(cx - r / 2, cy - r / 2, r - 1, cLight);
      d.drawCircle(cx - r / 2, cy - r / 2, r - 1, cBlack);
      drawCloud(d, cx + 1, cy + 2, r - 1, cLight, cBlack);
      break;

    case ICON_CLOUDY:
      drawCloud(d, cx - 2, cy - 2, r - 1, cDark, cBlack);
      drawCloud(d, cx + 1, cy + 2, r - 1, cLight, cBlack);
      break;

    case ICON_RAIN:
      drawCloud(d, cx, cy - 2, r - 1, cDark, cBlack);
      for (int i = -1; i <= 1; i++) {
        for (int t = 0; t < thick; t++)
          d.drawLine(cx + k(i * 4) + t, cy + r + 1, cx + k(i * 4 - 1) + t, cy + r + 1 + k(3), cBlack);
      }
      break;

    case ICON_SNOW:
      drawCloud(d, cx, cy - 2, r - 1, cLight, cBlack);
      d.fillCircle(cx - k(4), cy + r + (r <= 4 ? 2 : k(2) - 1), thick, cDark);
      d.fillCircle(cx, cy + r + (r <= 4 ? 4 : k(3) - 1), thick, cDark);
      d.fillCircle(cx + k(4), cy + r + (r <= 4 ? 2 : k(2) - 1), thick, cDark);
      break;

    case ICON_STORM: {
      drawCloud(d, cx, cy - 2, r - 1, cDark, cBlack);
      // Flatter when large so it stays inside the icon
      int mid = r <= 4 ? 3 : k(2), tip = r <= 4 ? 6 : k(4) - 1;
      for (int t = 0; t < thick; t++) {
        d.drawLine(cx + t, cy + r, cx - k(2) + t, cy + r + mid, cBlack);
        d.drawLine(cx - k(2), cy + r + mid + t, cx + k(1), cy + r + mid + t, cBlack);
        d.drawLine(cx + k(1) + t, cy + r + mid, cx - k(1) + t, cy + r + tip, cBlack);
      }
      break;
    }

    case ICON_FOG:
      drawCloud(d, cx, cy - 3, r - 1, cLight, cDark);
      d.drawLine(cx - r, cy + r + 1, cx + r, cy + r + 1, cDark);
      d.drawLine(cx - r + 2, cy + r + 4, cx + r - 2, cy + r + 4, cBlack);
      break;

    default:
      d.drawCircle(cx, cy, r, cDark);
      break;
  }
}

// Compact Guardian "G" badge (13x13 stylized circle, fits the 6pt header)
template <typename DisplayT>
void drawGuardianLogo(DisplayT &d, int x, int y, uint16_t cBlack, uint16_t cWhite) {
  d.fillCircle(x + 6, y + 6, 6, cBlack);
  d.setTextColor(cWhite);
  d.setTextSize(1);
  d.setCursor(x + 4, y + 3);
  d.print("G");
}
