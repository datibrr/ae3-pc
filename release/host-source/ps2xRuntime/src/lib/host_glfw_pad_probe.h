#pragma once

// Host gamepad selection for the visible PC session (CLAUDE2, 03.12.2026).
// raylib c1ab645c marks a slot ready whenever glfwJoystickPresent() is true,
// mapped or not. An unmapped HID in a lower GLFW slot would then win the
// "first available" choice and deliver only neutral state, while the real
// controller is ignored. GLFW reuses the first free slot on connect, so a
// re-plugged controller can land above such a device.
// Policy: only present, GLFW-mapped, raylib-ready slots are eligible. The
// current slot stays preferred while it is eligible, with the remembered GUID
// used to recover a controller on another slot. A single active challenger can
// take over an idle selection. The keyboard still works without a mapped pad.
// Logs are optional diagnostics.
//
// Per UI frame the selector only compares borrowed C strings (GLFW and raylib
// keep them in fixed per-slot arrays). It copies a string only when a slot or
// the selection actually changes, so steady state neither copies nor allocates.

#include <array>
#include <charconv>
#include <stdexcept>
#include <cstring>
#include <optional>
#include <string>
#include <utility>

namespace ae3::host
{
inline constexpr int RaylibPadSlots = 4; // raylib MAX_GAMEPADS
inline constexpr int UseLegacyPad = -2;
inline thread_local int probeGamepad = UseLegacyPad;

class InputBindings
{
public:
    // Wire order follows the pad button and axis enums. -99 retains the default; 0 unbinds.
    static constexpr int Default = -99;
    static constexpr int Buttons = 16, Axes = 4;
    static constexpr int KeyboardCount = Buttons + 2 * Axes;
    static constexpr int Count = KeyboardCount + Buttons + Axes;

    InputBindings() noexcept { m_values.fill(Default); }

    void disableKeyboard() noexcept
    {
        for (int i = 0; i < KeyboardCount; ++i)
            m_values[i] = 0;
    }

    explicit InputBindings(const char *wire)
    {
        const char *end = wire + std::strlen(wire);
        for (int index = 0; index < Count; ++index)
        {
            int value = 0;
            const auto [next, error] = std::from_chars(wire, end, value);
            if (error != std::errc{} || (index + 1 == Count ? next != end : next == end || *next != ','))
                throw std::invalid_argument("Invalid PS2X_HOST_INPUT_BINDINGS");
            if (value != Default &&
                (index < KeyboardCount ? value < 0 || value > 348 || value == 256 || value == 300
                 : index < KeyboardCount + Buttons ? value < 0 || value > 17
                 : value < -4 || value > 4))
                throw std::invalid_argument("Host input binding is outside its supported range");
            m_values[index] = value;
            wire = next;
            if (wire != end)
                ++wire;
        }
    }

    int keyboard(int index) const noexcept { return m_values[index]; }
    int gamepadButton(int index) const noexcept { return m_values[KeyboardCount + index]; }
    int gamepadAxis(int index) const noexcept { return m_values[KeyboardCount + Buttons + index]; }

private:
    std::array<int, Count> m_values{};
};

inline thread_local const InputBindings *probeBindings = nullptr;

class ScopedProbeGamepad
{
public:
    explicit ScopedProbeGamepad(int selected, const InputBindings *bindings = nullptr) noexcept
        : m_previous(std::exchange(probeGamepad, selected)), m_bindings(std::exchange(probeBindings, bindings)) {}
    ~ScopedProbeGamepad()
    {
        probeGamepad = m_previous;
        probeBindings = m_bindings;
    }
    ScopedProbeGamepad(const ScopedProbeGamepad &) = delete;
    ScopedProbeGamepad &operator=(const ScopedProbeGamepad &) = delete;

private:
    int m_previous;
    const InputBindings *m_bindings;
};

// Borrowed view of one slot, valid only during the current sample() call.
struct GlfwPadView
{
    bool present = false;
    bool mapped = false;
    const char *name = ""; // never null
    const char *guid = ""; // never null
};

class GlfwPadProbe
{
public:
    explicit GlfwPadProbe(bool log) noexcept : m_log(log) {}

    // Called once per UI frame after raylib polled input. Returns the slot to
    // read, or -1 for "no usable gamepad".
    template <class ReadPad, class ReadActivity, class ReportFocus, class ReportPad, class ReportSelection>
    int sample(bool focused, ReadPad readPad, ReadActivity isActive, ReportFocus reportFocus, ReportPad reportPad,
               ReportSelection reportSelection)
    {
        if (m_focus != focused)
        {
            m_focus = focused;
            if (m_log)
                reportFocus(focused);
        }

        std::array<GlfwPadView, RaylibPadSlots> pads;
        int first = -1;
        int sticky = -1;
        int current = -1;
        int eligible = 0;
        for (int slot = 0; slot < RaylibPadSlots; ++slot)
        {
            pads[slot] = readPad(slot);
            const GlfwPadView &view = pads[slot];
            LastPad &previous = m_last[slot];
            if (previous.present != view.present || previous.mapped != view.mapped ||
                previous.guid != view.guid || (m_log && previous.name != view.name))
            {
                previous.present = view.present;
                previous.mapped = view.mapped;
                previous.guid = view.guid;
                if (m_log)
                {
                    previous.name = view.name;
                    reportPad(slot, view);
                }
            }
            if (!(view.present && view.mapped))
                continue;
            ++eligible;
            if (first < 0)
                first = slot;
            if (m_selectedGuid == view.guid)
            {
                if (slot == m_selectedSlot)
                    current = slot;
                if (sticky < 0 && !m_selectedGuid.empty())
                    sticky = slot;
            }
        }

        int selected = current >= 0 ? current : (sticky >= 0 ? sticky : first);
        if (focused && eligible > 1 && !isActive(selected))
        {
            int challenger = -1;
            for (int slot = 0; slot < RaylibPadSlots; ++slot)
            {
                if (slot == selected || !pads[slot].present || !pads[slot].mapped || !isActive(slot))
                    continue;
                if (challenger >= 0)
                {
                    challenger = -1;
                    break;
                }
                challenger = slot;
            }
            if (challenger >= 0)
                selected = challenger;
        }
        // Keep the remembered GUID while nothing is eligible, so the same
        // controller wins again after it is unplugged and plugged back in.
        if (selected >= 0 && m_selectedGuid != pads[selected].guid)
            m_selectedGuid = pads[selected].guid;
        if (selected != m_selectedSlot)
        {
            m_selectedSlot = selected;
            if (m_log)
                reportSelection(selected, selected >= 0 ? pads[selected] : GlfwPadView{});
        }
        return selected;
    }

    [[nodiscard]] const std::string &selectedGuid() const noexcept { return m_selectedGuid; }

private:
    struct LastPad
    {
        bool present = false;
        bool mapped = false;
        std::string name;
        std::string guid;
    };

    bool m_log;
    std::optional<bool> m_focus;
    std::array<LastPad, RaylibPadSlots> m_last;
    std::string m_selectedGuid;
    int m_selectedSlot = UseLegacyPad;
};
}
