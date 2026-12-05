#ifndef INPUT_HANDLER_H
#define INPUT_HANDLER_H

#include <windows.h>
#include <stdbool.h>

/*
 * Keyboard, mouse, pen and gamepad input for the stream window.
 *
 * The pen is translated to ordinary mouse events so it works in any host
 * application: a short tap is a left click, a stationary press-and-hold is a
 * right click, and the mouse takes over again when the pen leaves the screen.
 */

#ifdef __cplusplus
extern "C" {
#endif

void input_handler_init(HWND stream_hwnd);
void input_handler_destroy(void);

// Feed a stream-window message to the input state machine. Returns true when
// the message was consumed and should not reach DefWindowProc.
bool input_handler_process_message(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam);

// Sample the XInput controllers. Called from the stream loop at a modest rate;
// XInputGetState is cheap but not free.
void input_handler_poll_gamepads(void);

// Grab or release the cursor for relative mouse look. While captured, the
// cursor is clipped to the stream window and hidden.
void input_handler_set_capture(bool capture);
bool input_handler_is_captured(void);

// Preferences from the Settings dialog.
void input_handler_set_mouse_sensitivity(int percent); // 25..200, 100 = normal
void input_handler_set_gamepads_enabled(bool enabled);

// Hotkey modifier bitmask (combine values)
#define HOTKEY_MOD_CTRL  0x01
#define HOTKEY_MOD_ALT   0x02
#define HOTKEY_MOD_SHIFT 0x04
#define HOTKEY_MOD_WIN   0x08

// vk == 0 disables that hotkey; mods is a combination of HOTKEY_MOD_* bits.
void input_handler_set_hotkeys(bool enabled,
                               int quit_vk, int quit_mods,
                               int capture_vk, int capture_mods);
void input_handler_set_fullscreen_hotkey(int vk, int mods);

// Tablet PC pen options. tick_pen() is called once per stream-loop iteration
// to expire hover state and to promote a stationary press into a right click.
void input_handler_set_pen_enabled(bool enabled);
void input_handler_set_pen_invert(bool invert);
void input_handler_tick_pen(void);
LRESULT input_handler_tablet_query(void);

#ifdef __cplusplus
}
#endif

#endif // INPUT_HANDLER_H
