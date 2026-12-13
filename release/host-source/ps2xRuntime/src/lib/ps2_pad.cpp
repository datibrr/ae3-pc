#include "runtime/ps2_pad.h"
#include "ps2_host_backend.h"
#include "ps2_pad_mapping.h"
#include <cstring>
#if defined(_WIN32) && defined(AE3_HOST_GLFW_PAD_PROBE)
#include "host_glfw_pad_probe.h"
#endif

namespace
{
    namespace mapping = ps2x::pad_mapping;
    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr int kMaximumGamepads = 4; // raylib MAX_GAMEPADS

    // First available host gamepad, so a controller re-plugged on another index still works.
    int firstGamepad()
    {
#if defined(_WIN32) && defined(AE3_HOST_GLFW_PAD_PROBE)
        if (ae3::host::probeGamepad != ae3::host::UseLegacyPad)
            return ae3::host::probeGamepad;
#endif
        for (int gamepad = 0; gamepad < kMaximumGamepads; ++gamepad)
            if (IsGamepadAvailable(gamepad))
                return gamepad;
        return -1;
    }
}

// Called on the UI thread after raylib polled input (publishHostInput); the EE side reads the
// published SIO2 snapshot, not raylib.
bool PSPadBackend::readState(int /*port*/, int /*slot*/, uint8_t *data, size_t size)
{
    if (!data || size < 32)
        return false;

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;

    mapping::HostInput input;
    const int gamepad = firstGamepad();
    input.gamepad = gamepad >= 0;
#if defined(_WIN32) && defined(AE3_HOST_GLFW_PAD_PROBE)
    if (const auto *bindings = ae3::host::probeBindings)
    {
        static_assert(mapping::ButtonCount == ae3::host::InputBindings::Buttons &&
                      mapping::AxisCount == ae3::host::InputBindings::Axes);
        constexpr int defaultBinding = ae3::host::InputBindings::Default;
        constexpr int keyboardButtons[][2] = {
            {KEY_UP}, {KEY_DOWN}, {KEY_LEFT}, {KEY_RIGHT},
            {KEY_X, KEY_SPACE}, {KEY_C, KEY_ESCAPE}, {KEY_Z, KEY_KP_0}, {KEY_V, KEY_KP_1},
            {KEY_Q}, {KEY_E}, {KEY_LEFT_SHIFT}, {KEY_RIGHT_SHIFT}, {KEY_ENTER}, {KEY_TAB},
            {KEY_LEFT_CONTROL}, {KEY_RIGHT_CONTROL}};
        constexpr int keyboardAxes[][2] = {{KEY_A, KEY_D}, {KEY_W, KEY_S}, {KEY_J, KEY_L}, {KEY_I, KEY_K}};
        constexpr int gamepadButtons[] = {
            GAMEPAD_BUTTON_LEFT_FACE_UP, GAMEPAD_BUTTON_LEFT_FACE_DOWN,
            GAMEPAD_BUTTON_LEFT_FACE_LEFT, GAMEPAD_BUTTON_LEFT_FACE_RIGHT,
            GAMEPAD_BUTTON_RIGHT_FACE_DOWN, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT,
            GAMEPAD_BUTTON_RIGHT_FACE_LEFT, GAMEPAD_BUTTON_RIGHT_FACE_UP,
            GAMEPAD_BUTTON_LEFT_TRIGGER_1, GAMEPAD_BUTTON_RIGHT_TRIGGER_1,
            GAMEPAD_BUTTON_LEFT_TRIGGER_2, GAMEPAD_BUTTON_RIGHT_TRIGGER_2,
            GAMEPAD_BUTTON_MIDDLE_RIGHT, GAMEPAD_BUTTON_MIDDLE_LEFT,
            GAMEPAD_BUTTON_LEFT_THUMB, GAMEPAD_BUTTON_RIGHT_THUMB};
        constexpr int gamepadAxes[] = {
            GAMEPAD_AXIS_LEFT_X, GAMEPAD_AXIS_LEFT_Y, GAMEPAD_AXIS_RIGHT_X, GAMEPAD_AXIS_RIGHT_Y};

        for (int button = 0; button < mapping::ButtonCount; ++button)
        {
            const int key = bindings->keyboard(button);
            if (key == defaultBinding)
            {
                const auto &defaults = keyboardButtons[button];
                input.key[button] = IsKeyDown(defaults[0]) || (defaults[1] && IsKeyDown(defaults[1]));
            }
            else
                input.key[button] = key != 0 && IsKeyDown(key);
            if (input.gamepad)
            {
                const int configured = bindings->gamepadButton(button);
                const int host = configured == defaultBinding ? gamepadButtons[button] : configured;
                input.gamepadButton[button] = host != 0 && IsGamepadButtonDown(gamepad, host);
            }
        }
        for (int axis = 0; axis < mapping::AxisCount; ++axis)
        {
            const auto held = [&](int direction) {
                const int configured = bindings->keyboard(mapping::ButtonCount + 2 * axis + direction);
                const int key = configured == defaultBinding ? keyboardAxes[axis][direction] : configured;
                return key != 0 && IsKeyDown(key);
            };
            input.keyAxis[axis] = static_cast<int8_t>(static_cast<int>(held(1)) - static_cast<int>(held(0)));
            if (input.gamepad)
            {
                const int configured = bindings->gamepadAxis(axis);
                if (configured == defaultBinding)
                    input.gamepadAxis[axis] = GetGamepadAxisMovement(gamepad, gamepadAxes[axis]);
                else if (configured > 0)
                    input.gamepadAxis[axis] = GetGamepadAxisMovement(gamepad, configured - 1);
                else if (configured < 0)
                    input.gamepadAxis[axis] = -GetGamepadAxisMovement(gamepad, -configured - 1);
            }
        }
        mapping::compose(input, data);
        return true;
    }
#endif
    if (input.gamepad)
    {
        const struct { mapping::Button button; int raylib; } buttons[] = {
            {mapping::Up, GAMEPAD_BUTTON_LEFT_FACE_UP}, {mapping::Down, GAMEPAD_BUTTON_LEFT_FACE_DOWN},
            {mapping::Left, GAMEPAD_BUTTON_LEFT_FACE_LEFT}, {mapping::Right, GAMEPAD_BUTTON_LEFT_FACE_RIGHT},
            {mapping::Cross, GAMEPAD_BUTTON_RIGHT_FACE_DOWN}, {mapping::Circle, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT},
            {mapping::Square, GAMEPAD_BUTTON_RIGHT_FACE_LEFT}, {mapping::Triangle, GAMEPAD_BUTTON_RIGHT_FACE_UP},
            {mapping::L1, GAMEPAD_BUTTON_LEFT_TRIGGER_1}, {mapping::R1, GAMEPAD_BUTTON_RIGHT_TRIGGER_1},
            {mapping::L2, GAMEPAD_BUTTON_LEFT_TRIGGER_2}, {mapping::R2, GAMEPAD_BUTTON_RIGHT_TRIGGER_2},
            {mapping::Start, GAMEPAD_BUTTON_MIDDLE_RIGHT}, {mapping::Select, GAMEPAD_BUTTON_MIDDLE_LEFT},
            {mapping::L3, GAMEPAD_BUTTON_LEFT_THUMB}, {mapping::R3, GAMEPAD_BUTTON_RIGHT_THUMB}};
        for (const auto &entry : buttons)
            input.gamepadButton[entry.button] = IsGamepadButtonDown(gamepad, entry.raylib);
        input.gamepadAxis[mapping::LeftX] = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_LEFT_X);
        input.gamepadAxis[mapping::LeftY] = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_LEFT_Y);
        input.gamepadAxis[mapping::RightX] = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_RIGHT_X);
        input.gamepadAxis[mapping::RightY] = GetGamepadAxisMovement(gamepad, GAMEPAD_AXIS_RIGHT_Y);
    }

    // Keyboard always participates (unchanged key assignment).
    const auto pair = [](int negative, int positive) {
        return static_cast<int8_t>(static_cast<int>(IsKeyDown(positive)) - static_cast<int>(IsKeyDown(negative)));
    };
    input.keyAxis[mapping::LeftX] = pair(KEY_A, KEY_D);
    input.keyAxis[mapping::LeftY] = pair(KEY_W, KEY_S);
    input.keyAxis[mapping::RightX] = pair(KEY_J, KEY_L);
    input.keyAxis[mapping::RightY] = pair(KEY_I, KEY_K);
    input.key[mapping::Up] = IsKeyDown(KEY_UP);
    input.key[mapping::Down] = IsKeyDown(KEY_DOWN);
    input.key[mapping::Left] = IsKeyDown(KEY_LEFT);
    input.key[mapping::Right] = IsKeyDown(KEY_RIGHT);
    input.key[mapping::Cross] = IsKeyDown(KEY_X) || IsKeyDown(KEY_SPACE);
    input.key[mapping::Circle] = IsKeyDown(KEY_C) || IsKeyDown(KEY_ESCAPE);
    input.key[mapping::Square] = IsKeyDown(KEY_Z) || IsKeyDown(KEY_KP_0);
    input.key[mapping::Triangle] = IsKeyDown(KEY_V) || IsKeyDown(KEY_KP_1);
    input.key[mapping::L1] = IsKeyDown(KEY_Q);
    input.key[mapping::R1] = IsKeyDown(KEY_E);
    input.key[mapping::L2] = IsKeyDown(KEY_LEFT_SHIFT);
    input.key[mapping::R2] = IsKeyDown(KEY_RIGHT_SHIFT);
    input.key[mapping::L3] = IsKeyDown(KEY_LEFT_CONTROL);
    input.key[mapping::R3] = IsKeyDown(KEY_RIGHT_CONTROL);
    input.key[mapping::Start] = IsKeyDown(KEY_ENTER);
    input.key[mapping::Select] = IsKeyDown(KEY_TAB);

    mapping::compose(input, data);
    return true;
}
