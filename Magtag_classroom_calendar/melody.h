#pragma once
#include <Arduino.h>
#include "config.h"

// Opening beats of Beethoven's "Ode to Joy" (E4 E4 F4 G4 | G4 F4 E4 D4 | C4 C4 D4 E4)
#define NOTE_C4 262
#define NOTE_D4 294
#define NOTE_E4 330
#define NOTE_F4 349
#define NOTE_G4 392

inline void playOdeToJoy() {
  const int melody[] = {
    NOTE_E4, NOTE_E4, NOTE_F4, NOTE_G4,
    NOTE_G4, NOTE_F4, NOTE_E4, NOTE_D4,
    NOTE_C4, NOTE_C4, NOTE_D4, NOTE_E4
  };
  const int durations[] = {
    240, 240, 240, 240,
    240, 240, 240, 240,
    240, 240, 240, 360
  };
  const int count = sizeof(melody) / sizeof(melody[0]);

  pinMode(SPEAKER_SHUTDOWN_PIN, OUTPUT);
  digitalWrite(SPEAKER_SHUTDOWN_PIN, HIGH); // Enable MagTag speaker amp
  delay(10);

  for (int i = 0; i < count; i++) {
    tone(SPEAKER_PIN, melody[i], durations[i]);
    delay(durations[i] + 55);
  }
  noTone(SPEAKER_PIN);

  digitalWrite(SPEAKER_SHUTDOWN_PIN, LOW); // Mute/power down amp to save battery
}
