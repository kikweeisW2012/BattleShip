#include "focus.h"

#include "libultraship/bridge/controllerbridge.h"
#include "libultraship/bridge/consolevariablebridge.h"
#include "hooks/Events.h"

namespace ssb64 {

static float sSavedMasterVolume = -1.0f;
/* LUS maps every connected gamepad to every controller port by default, so
 * two game windows on one PC both read the same pad. Block game input for an
 * unfocused window so only the focused window is controllable. The separate
 * block id is not cleared by the backends' own focus handling. */
constexpr uint16_t kFocusInputBlockId = 0x5353;

static void OnWindowFocus(IEvent* raw) {
    auto* ev = reinterpret_cast<WindowFocusEvent*>(raw);

    if (!ev->Focused) {
        ControllerBlockGameInput(kFocusInputBlockId);
        if (sSavedMasterVolume < 0.0f && CVarGetInteger("gSettings.FocusControl.MuteOnFocusLoss", 0)) {
            sSavedMasterVolume = CVarGetFloat("gSettings.Audio.MasterVolume", 1.0f);
            CVarSetFloat("gSettings.Audio.MasterVolume", 0.0f);
        }
    } else {
        ControllerUnblockGameInput(kFocusInputBlockId);
        if (sSavedMasterVolume >= 0.0f) {
            CVarSetFloat("gSettings.Audio.MasterVolume", sSavedMasterVolume);
            sSavedMasterVolume = -1.0f;
        }
    }
}

void RegisterFocusListener() {
    REGISTER_LISTENER(WindowFocusEvent, EVENT_PRIORITY_NORMAL, OnWindowFocus);
}

} // namespace ssb64
