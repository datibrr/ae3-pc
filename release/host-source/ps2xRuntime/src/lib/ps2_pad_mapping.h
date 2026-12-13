#pragma once
// Host keyboard/gamepad state -> PS2 pad record bytes (CLAUDE1, 13.11.2026). Pure mapping without raylib,
// so the host rules are testable on their own. Bytes 2..7 of the 32-byte record: buttons active low
// (low byte, high byte), then RX, RY, LX, LY with 0 = left/up, 128 = centre, 255 = right/down.
#include <cstdint>

namespace ps2x::pad_mapping
{
    enum Button : uint8_t
    {
        Up, Down, Left, Right, Cross, Circle, Square, Triangle,
        L1, R1, L2, R2, Start, Select, L3, R3, ButtonCount
    };

    // PS2 button bits (active low on the bus).
    constexpr uint16_t kButtonMask[ButtonCount] = {
        0x0010u, 0x0040u, 0x0080u, 0x0020u, 0x4000u, 0x2000u, 0x8000u, 0x1000u,
        0x0400u, 0x0800u, 0x0100u, 0x0200u, 0x0008u, 0x0001u, 0x0002u, 0x0004u};

    enum Axis : uint8_t { LeftX, LeftY, RightX, RightY, AxisCount };

    constexpr uint8_t kStickMinimum = 0u, kStickCentre = 0x80u, kStickMaximum = 0xFFu;

    struct HostInput
    {
        bool gamepad = false;                 // a gamepad 0..3 is available this frame
        bool gamepadButton[ButtonCount]{};
        float gamepadAxis[AxisCount]{};       // [-1, 1] as reported by the host
        bool key[ButtonCount]{};
        int8_t keyAxis[AxisCount]{};          // -1, 0 or +1 from opposing key pairs
    };

    // Interior values exactly as before (truncated 128 + x * 127); only the ends follow the keyboard's
    // 0/128/255: -1 -> 0 (was 1), out-of-range clamped, NaN centred. No dead zone: the game applies its own.
    inline uint8_t axisByte(float value)
    {
        if (!(value == value))
            return kStickCentre;
        if (value <= -1.0f)
            return kStickMinimum;
        if (value >= 1.0f)
            return kStickMaximum;
        return static_cast<uint8_t>(128 + value * 127);
    }

    inline uint8_t keyAxisByte(int8_t direction)
    {
        return direction < 0 ? kStickMinimum : direction > 0 ? kStickMaximum : kStickCentre;
    }

    // Keyboard and gamepad act together: buttons are ORed; a held keyboard axis replaces only that axis.
    inline void compose(const HostInput &input, uint8_t *data)
    {
        uint16_t buttons = 0xFFFFu;
        for (uint32_t index = 0; index < ButtonCount; ++index)
            if ((input.gamepad && input.gamepadButton[index]) || input.key[index])
                buttons = static_cast<uint16_t>(buttons & ~kButtonMask[index]);
        uint8_t axes[AxisCount] = {kStickCentre, kStickCentre, kStickCentre, kStickCentre};
        for (uint32_t axis = 0; axis < AxisCount; ++axis)
        {
            if (input.gamepad)
                axes[axis] = axisByte(input.gamepadAxis[axis]);
            if (input.keyAxis[axis] != 0)
                axes[axis] = keyAxisByte(input.keyAxis[axis]);
        }
        data[2] = static_cast<uint8_t>(buttons & 0xFFu);
        data[3] = static_cast<uint8_t>(buttons >> 8);
        data[4] = axes[RightX];
        data[5] = axes[RightY];
        data[6] = axes[LeftX];
        data[7] = axes[LeftY];
    }
}
