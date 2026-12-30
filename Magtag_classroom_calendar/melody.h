#pragma once
#include <Arduino.h>
#include <Adafruit_NeoPixel.h>
#include "config.h"

// Beethoven's "Ode to Joy", bars 1-4
#define NOTE_C4 262
#define NOTE_D4 294
#define NOTE_E4 330
#define NOTE_F4 349
#define NOTE_G4 392

// Plays the melody with one lit NeoPixel per note, like a scale: C D E F are
// pixels 1-4 in the alarm color, and G, one step over, is pixel 4 in pink. The
// light stays on between notes and only goes dark to split two equal notes, so it
// never flashes fast (photosensitive epilepsy). Ends with three heavy blinks.
// Blue = an event starts soon, orange = it ends soon. Takes about 8 seconds.
inline void playAlarm(bool ending) {
  const int melody[] = {
    NOTE_E4, NOTE_E4, NOTE_F4, NOTE_G4,  NOTE_G4, NOTE_F4, NOTE_E4, NOTE_D4,
    NOTE_C4, NOTE_C4, NOTE_D4, NOTE_E4,  NOTE_E4, NOTE_D4, NOTE_D4
  };
  const int scale[] = {NOTE_C4, NOTE_D4, NOTE_E4, NOTE_F4, NOTE_G4};
  const float beats[] = {
    1, 1, 1, 1,  1, 1, 1, 1,
    1, 1, 1, 1,  1.5, 0.5, 2
  };
  const int beatMs = 295; // Lower = faster
  const int gapMs = 55;   // Silence between notes
  const int count = sizeof(melody) / sizeof(melody[0]);

  Adafruit_NeoPixel pixels(NEOPIXEL_COUNT, NEOPIXEL_PIN, NEO_GRB + NEO_KHZ800);
  digitalWrite(NEOPIXEL_POWER_PIN, LOW); // Power on (set up as an output in setup())
  pixels.begin();
  pixels.clear();
  pixels.show();

  pinMode(SPEAKER_SHUTDOWN_PIN, OUTPUT);
  digitalWrite(SPEAKER_SHUTDOWN_PIN, HIGH); // Enable MagTag speaker amp
  delay(10);

  const uint32_t color = ending ? Adafruit_NeoPixel::Color(255, 70, 0)
                                : Adafruit_NeoPixel::Color(0, 60, 255);
  const uint32_t overColor = Adafruit_NeoPixel::Color(255, 0, 110);
  pixels.setBrightness(ALARM_LED_BRIGHTNESS);

  for (int i = 0; i < count; i++) {
    const uint32_t noteMs = beats[i] * beatMs;
    int step = 0; // Place in the scale: C = 0 ... G = 4
    while (step < 4 && melody[i] > scale[step]) step++;
    const bool over = step >= NEOPIXEL_COUNT;
    int pixel = over ? NEOPIXEL_COUNT - 1 : step;
    if (ALARM_LEDS_REVERSED) pixel = NEOPIXEL_COUNT - 1 - pixel;

    pixels.clear();
    pixels.setPixelColor(pixel, over ? overColor : color);
    pixels.show();
    tone(SPEAKER_PIN, melody[i], noteMs - gapMs);
    delay(noteMs - gapMs);
    if (i + 1 < count && melody[i + 1] == melody[i]) {
      pixels.clear();
      pixels.show();
    }
    delay(gapMs);
  }
  noTone(SPEAKER_PIN);

  digitalWrite(SPEAKER_SHUTDOWN_PIN, LOW); // Mute/power down amp to save battery

  // Three heavy blinks with all pixels, one per second
  for (int i = 0; i < 3; i++) {
    pixels.clear();
    pixels.show();
    delay(400);
    pixels.fill(color);
    pixels.show();
    delay(600);
  }
  pixels.clear();
  pixels.show();
  digitalWrite(NEOPIXEL_POWER_PIN, HIGH); // Power off to save battery
}
