#ifndef BUTTON_SERVICE_H_
#define BUTTON_SERVICE_H_

#include <cstdint>

#include "esp_err.h"
#include "sdkconfig.h"

namespace button_service {

enum class ButtonId {
    kAction,    // BOOT / GPIO0: recording control, and the light-sleep wake button.
    kFunction,  // FN / GPIO5: activate, double-click, long-press.
    kUp,
    kDown,
};

enum class ButtonEvent {
    kPressDown,
    kPressUp,
    kPressRepeat,
    kSingleClick,
    kDoubleClick,
    kLongPressStart,
    kLongPressUp,
};

// notas-voz: the same key map as Chroninkle, CrossPoint and Launcher on this board. FN (the rocker
// centre) is the only select/confirm key; a quick BOOT tap is Back; holding BOOT records; a BOOT
// double press locks and unlocks.
inline bool IsSelectButton(ButtonId button)
{
    return button == ButtonId::kFunction;
}

inline bool IsBackButton(ButtonId button)
{
    return button == ButtonId::kAction;
}

struct ButtonEventInfo {
    ButtonId button = ButtonId::kAction;
    ButtonEvent event = ButtonEvent::kPressDown;
    uint32_t pressed_ms = 0;
};

// The app-wide "go back" gesture: a quick BOOT tap. It first leaves an entered control (item
// list, scroll container); with nothing entered it leaves the page (Details to its list, any
// other page to Home). Holding DOWN is no longer Back: that hold scrolls continuously.
inline bool IsBackGesture(const ButtonEventInfo& event)
{
    return event.button == ButtonId::kAction && event.event == ButtonEvent::kSingleClick;
}

using EventHandler = void (*)(const ButtonEventInfo& event, void* context);

esp_err_t Init();
void SetEventHandler(EventHandler handler, void* context);

// Stops / restarts the shared iot_button polling timer.
//
// iot_button drives its state machine from a periodic esp_timer that is created
// without `skip_unhandled_events`. Light sleep snaps the esp_timer clock forward by
// the whole sleep duration, so on wake esp_timer replays one callback per missed
// tick in a tight loop -- thousands of state-machine ticks in microseconds, while
// the wake button is still physically held. That instantly pushes the press past
// the long-press threshold and destroys click classification.
//
// Suspend() before entering light sleep and Resume() after the wake pin has been
// restored: esp_timer_start_periodic re-anchors the alarm to "now", so no ticks are
// ever replayed.
esp_err_t Suspend();
esp_err_t Resume();

#if CONFIG_FOLLOWUP_SERIAL_TEST_HOOKS
// Test builds: plays one gesture through the same path as a hardware press (the app's
// handler, FN's click-on-release included). Blocks the caller for the gesture's length;
// `hold_ms` only applies to kLongPress (at least the key's long-press threshold).
enum class Gesture {
    kClick,
    kDoubleClick,
    kLongPress,
};
esp_err_t InjectGesture(ButtonId button, Gesture gesture, uint32_t hold_ms = 0);
#endif

}  // namespace button_service

#endif  // BUTTON_SERVICE_H_
