#pragma once
/**
 * joystick_device.h - Digital Joystick Peripheral
 *
 * Emulates a standard Atari-compatible digital joystick that plugs into a
 * Control Port (DB-9).  Supports 4 directions + 1 fire button.  This covers
 * all Atari-style digital joysticks (Competition Pro, TAC-2, Quickshot, etc.)
 *
 * The device can be driven by:
 *   - Programmatic API (set_up/down/left/right/fire)
 *   - Host keyboard keys (configurable via JoystickKeyMap)
 *   - SDL GameController (physical gamepad/joystick via USB/BT)
 */

#include "core/peripherals/control_port_device.hpp"

/**
 * Digital joystick device (Atari-compatible).
 *
 * DirectionBit layout matches PortSignals::ControlPortBit:
 *   bit 0 = UP, bit 1 = DOWN, bit 2 = LEFT, bit 3 = RIGHT, bit 6 = FIRE
 */
namespace device::input {
class JoystickDevice : public ControlPortInputDevice {
public:
    JoystickDevice();
    ~JoystickDevice() override = default;

    // --- PeripheralDevice interface ------------------------------------
    const char* get_name() const override { return "Digital Joystick"; }
    const char* get_id() const override   { return "joystick"; }
    void reset() override;
    void tick() override;

    // --- Host Input support --------------------------------------------
    int get_supported_input_type_count() const override { return 2; }
    HostInputType get_supported_input_type(int index) const override {
        if (index == 0) return HostInputType::KEYBOARD;
        if (index == 1) return HostInputType::SDL_GAMEPAD;
        return HostInputType::NONE;
    }
    bool process_sdl_event(const SDL_Event& event) override;

    // --- Keymap preset support -----------------------------------------
    void apply_keymap_preset(int index) override;
    int get_active_keymap_preset() const override;

#ifdef CERMU_HAS_GUI
    void render_device_ui() override;
#endif

    // --- Joystick-specific API -----------------------------------------

    /// Set a direction/button state.  `pressed` = true means the switch is closed (line pulled LOW).
    void set_direction(uint8_t bit_index, bool pressed) { set_signal(bit_index, pressed); }

    /// Convenience setters matching common controller events.
    void set_up(bool pressed)    { set_signal(PortSignals::JOY_UP,    pressed); }
    void set_down(bool pressed)  { set_signal(PortSignals::JOY_DOWN,  pressed); }
    void set_left(bool pressed)  { set_signal(PortSignals::JOY_LEFT,  pressed); }
    void set_right(bool pressed) { set_signal(PortSignals::JOY_RIGHT, pressed); }
    void set_fire(bool pressed) {
        fire_held_ = pressed;
        if (!autofire_enabled_)
            set_signal(PortSignals::JOY_FIRE, pressed);
        // When autofire is active, tick() drives the actual signal
    }

    /// Get raw button state (active-low: 0 = pressed).
    uint32_t get_state() const { return signal_state_; }

    /// Get/set the keyboard mapping (only used when binding type == KEYBOARD).
    const JoystickKeyMap& get_key_map() const { return key_map_; }
    void set_key_map(const JoystickKeyMap& map) { key_map_ = map; }

    /// Auto-fire: when enabled, fire button toggles on/off each
    /// autofire_rate_ frames while the user holds fire.
    bool autofire_enabled() const { return autofire_enabled_; }
    void set_autofire_enabled(bool enabled) { autofire_enabled_ = enabled; }
    int  autofire_rate() const { return autofire_rate_; }
    void set_autofire_rate(int frames_per_toggle) { autofire_rate_ = frames_per_toggle; }

private:
    JoystickKeyMap key_map_;      ///< Keyboard scancode mapping

    // Auto-fire state (toggled per frame via tick())
    bool autofire_enabled_ = false;
    int  autofire_rate_    = 3;   ///< Toggle fire every N frames (lower = faster)
    int  autofire_counter_ = 0;
    bool autofire_phase_   = false; ///< Current on/off phase
    bool fire_held_        = false; ///< True while user is holding fire

    // SDL event handlers for each input type
    bool process_keyboard_event(const SDL_Event& event);
    bool process_gamepad_event(const SDL_Event& event);

    const ControllerKeyMapPreset* get_keymap_presets_table() const override;
    int get_keymap_presets_table_size() const override;
};
} // namespace device::input
