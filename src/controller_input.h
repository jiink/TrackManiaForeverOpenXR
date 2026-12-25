#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace tmoxr {
// VR controller buttons, independent of the OpenXR interaction profile.
// Triggers are reported as buttons once pulled past a threshold.
enum ControllerButton : uint32_t {
    kButtonA = 0,
    kButtonB,
    kButtonX,
    kButtonY,
    kLeftMenu,
    kLeftTrigger,
    kRightTrigger,
    kLeftGrip,
    kRightGrip,
    kLeftThumbstickPress,
    kRightThumbstickPress,
};

// Latest VR controller state, published by the OpenXR bridge every frame.
struct ControllerState {
    float leftStick[2]{};   // x right, y up, -1..1
    float rightStick[2]{};
    uint32_t buttons = 0;   // bit n = ControllerButton n
    bool connected = false; // false while the session is unfocused or no controller is tracked
    bool race = false;      // true while a challenge is loaded, false in menus

    bool Pressed(ControllerButton button) const { return (buttons >> button) & 1u; }
    // True while any button of a set (bit n = ControllerButton n) is down.
    bool AnyPressed(uint32_t set) const { return (buttons & set) != 0; }
};

enum class ControllerStick { Left, Right };

// Which buttons do what, from [Controllers] in TMFOXR.ini. Each action is a
// set of buttons (bit n = ControllerButton n; 0 = unbound). The defaults are
// the built-in layout, used for any key the ini does not have.
struct ControllerBindings {
    // Races.
    uint32_t accelerate = 1u << kRightTrigger;
    uint32_t brake = 1u << kLeftTrigger;
    uint32_t respawn = 1u << kButtonA;
    uint32_t restart = 1u << kButtonB;
    uint32_t pause = 1u << kLeftMenu;
    uint32_t camera = 1u << kButtonY;
    ControllerStick steer = ControllerStick::Left;
    // Game menus.
    uint32_t menuSelect = 1u << kButtonA;
    uint32_t menuBack = 1u << kButtonB;
    ControllerStick menuNavigate = ControllerStick::Left;
    // Opens and closes the VR settings panel, in races and menus.
    uint32_t vrSettings = 1u << kButtonX;

    bool operator==(const ControllerBindings&) const = default;
};

// "A, RightGrip" -> a button set. Names are case-insensitive and separated by
// commas; an empty text or "None" is no button. False on an unknown name.
bool ParseControllerButtons(std::wstring_view text, uint32_t& buttons);
// "LeftStick" or "RightStick". False otherwise.
bool ParseControllerStick(std::wstring_view text, ControllerStick& stick);
// "A, RightGrip", or "None" for an empty set.
std::string ControllerButtonsName(uint32_t buttons);

// Thread-safe. Logs the layout when it changes, and a warning for any button
// that two actions share in races or in menus.
void SetControllerBindings(const ControllerBindings& bindings);
ControllerBindings GetControllerBindings();

// Thread-safe; returns a neutral, disconnected state before tracking starts.
ControllerState GetControllerState();

// Called by the OpenXR bridge once per frame (and with a neutral state when
// input stops). Also sends the buttons as keyboard keys.
void PublishControllerState(const ControllerState& state);

// Race/menu signal from the D3D9 proxy; decides which mapping applies.
void SetControllerRaceActive(bool race);
bool ControllerRaceActive();

// True while the in-headset settings panel is open: the controllers then
// drive the panel only, and send nothing to the game. Buttons held when this
// changes stay ignored by the game until released.
void SetControllerMenuCaptured(bool captured);

// [Controllers] Enabled in TMFOXR.ini. Disabled controllers read neutral.
void SetVrControllersEnabled(bool enabled);
bool VrControllersEnabled();

// The camera (1-3) a controller button selected since the last call, or 0.
// The proxy cannot see injected DirectInput keys through GetAsyncKeyState.
int ConsumeControllerCameraSelection();

// Wraps dinput8!DirectInput8Create: adds a "VR Controllers" game controller
// after the real ones, so the left stick steers.
void InstallVirtualJoypad();

// Tests only: receive controller keys instead of SendInput, without the
// game-window focus check.
using ControllerKeySender = void (*)(uint16_t virtualKey, bool down);
void SetControllerKeySenderForTesting(ControllerKeySender sender);
} // namespace tmoxr
