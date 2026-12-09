#ifndef DEEP_SLEEP_RUNTIME_H_
#define DEEP_SLEEP_RUNTIME_H_

#include "esp_err.h"

// notas-voz: deep sleep for the Waveshare ESP32-S3-ePaper-3.97, as CrossPoint does on this
// board. FolloUp itself only had a display sleep and an IMU-gated light sleep; desk vibrations
// kept resetting its 30 min countdown and the lock screen never slept, so a weekend drained
// the battery.
//
// - Locking the screen (BOOT/PWR tap) puts the board into deep sleep as soon as nothing is
//   running (recording, transcription, note, SD write, AP portal...).
// - After CONFIG_FOLLOWUP_DEEP_SLEEP_IDLE_MINUTES without a button press it locks and sleeps.
// - BOOT/PWR wakes it (ext1 on GPIO0); the app boots again from the start.
namespace deep_sleep_runtime {

esp_err_t Start();
// Any hardware button event.
void NotifyActivity();
// Call right before the lock screen is shown: shows the "asleep" hint when the board is going
// to sleep straight away, so the lock screen is drawn once.
void PrepareLock();

}  // namespace deep_sleep_runtime

#endif  // DEEP_SLEEP_RUNTIME_H_
