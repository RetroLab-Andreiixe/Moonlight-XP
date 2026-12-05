#include "input_handler.h"
#include "video_renderer.h"
#include "Limelight.h"

#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <windows.h>
#include <xinput.h>

/*
 * Stream input: keyboard, mouse, gamepads and the Tablet PC pen.
 *
 * The interesting part is the pen. Windows XP Tablet PC emits a press-and-hold
 * gesture that becomes a right-click, which would fire on every normal tap and
 * fight our own handling. All system gestures are disabled and the pen is
 * translated into ordinary mouse input instead:
 *
 *   - contact with the screen is a left button down
 *   - lifting after a short, stationary press is a left click
 *   - staying down past PEN_HOLD_MS without moving is a right click
 *   - the mouse resumes as soon as the pen leaves the digitizer range
 *
 * Pen coordinates are sent as absolute positions while mouse movement stays
 * relative, so the two devices never corrupt each other's cursor state.
 */

static HWND g_StreamHwnd = NULL;
static bool g_MouseCaptured = false;
static POINT g_LastCursorPos = {0, 0};
static bool g_SyntheticRecenter = false;
/* Last absolute position sent to the host. Duplicate pen samples are common
   on XP Tablet PC (the driver reports the same in-range position many times)
   and they only add latency to the input queue. */
static short g_LastPenX = -1;
static short g_LastPenY = -1;
static short g_LastPenW = -1;
static short g_LastPenH = -1;
static bool g_KeysDown[256] = {0};
static int g_MouseSensitivity = 100;
static bool g_GamepadsEnabled = true;

#define MI_WP_SIGNATURE 0xFF515700
#define MI_WP_INVERTED  0x80

/* Tablet PC system gestures. Returning these flags prevents the pen tip from
   being turned into a right-click by press-and-hold. */
#define TABLET_DISABLE_PRESSANDHOLD      0x00000001
#define TABLET_DISABLE_PENTAPFEEDBACK    0x00000008
#define TABLET_DISABLE_PENBARRELFEEDBACK 0x00000010
#define TABLET_DISABLE_TOUCHSWITCH       0x00008000
#define TABLET_DISABLE_FLICKS            0x00010000
#define TABLET_DISABLE_SMOOTHSCROLLING   0x00080000
#define TABLET_DISABLE_FLICKFALLBACKKEYS 0x00100000
/* Press-and-hold must stay disabled: Windows' own gesture fires a right-click
   even after a short tap and fights our own tap/hold handling. We implement
   tap vs. hold ourselves in input_handler_tick_pen(). */
#define TABLET_GESTURE_FLAGS (TABLET_DISABLE_PRESSANDHOLD | \
                              TABLET_DISABLE_PENTAPFEEDBACK | \
                              TABLET_DISABLE_PENBARRELFEEDBACK | \
                              TABLET_DISABLE_TOUCHSWITCH | \
                              TABLET_DISABLE_FLICKS | \
                              TABLET_DISABLE_SMOOTHSCROLLING | \
                              TABLET_DISABLE_FLICKFALLBACKKEYS)

static bool g_PenEnabled = true;
static bool g_PenInvert = false;
static bool g_PenActive = false;
static bool g_PenHovering = false;
static bool g_PenCaptured = false;
/* True while the host believes a pen mouse button is held. After a hold
   promotes to a right click the button is already released, so pen-up must
   not send a second release. */
static bool g_PenPressed = false;
/* Pen is translated to plain mouse input. The stylus contact is not a pen
   barrel button: sending LI_PEN_BUTTON_PRIMARY on contact makes Sunshine hold
   the barrel button, which Windows turns into a right click on every tap. */
static int g_PenButton = BUTTON_LEFT;
static short g_PenX = 0;
static short g_PenY = 0;
static int g_PenWidth = 1;
static int g_PenHeight = 1;
static DWORD g_LastPenTick = 0;

/* Our own press-and-hold detection. The system gesture is disabled, so we
   promote a stationary pen-down to the opposite button after this delay. */
#define PEN_HOLD_MS      600
#define PEN_HOLD_MOVE_PX 8
/* Pen samples jitter by a pixel or two while the tip rests on the glass.
   Ignore that jitter when measuring "moved recently", otherwise a held pen
   never turns into a right click. Slow strokes are still detected by the
   cumulative distance from the pen-down point above. */
#define PEN_JITTER_PX    2
static DWORD g_PenDownTick = 0;
static DWORD g_PenLastMoveTick = 0;
static short g_PenDownX = 0;
static short g_PenDownY = 0;
static bool g_PenHoldFired = false;

static LPARAM pen_extra_info(void) {
    return GetMessageExtraInfo();
}

static bool is_pen_message(void) {
    LPARAM extra = pen_extra_info();
    return (extra & 0xFFFFFF00) == MI_WP_SIGNATURE;
}

/* Send an absolute position, clamped to the stream window. A pen that leaves
   the window while captured can report negative or oversized coordinates;
   without clamping those values wrap around and the host draws a long random
   line. Identical samples are skipped to keep the input queue short. */
static void send_absolute_position(int x, int y, int width, int height) {
    if (width <= 0 || height <= 0) return;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= width) x = width - 1;
    if (y >= height) y = height - 1;
    if (x == g_LastPenX && y == g_LastPenY &&
        width == g_LastPenW && height == g_LastPenH) {
        return;
    }
    g_LastPenX = (short)x;
    g_LastPenY = (short)y;
    g_LastPenW = (short)width;
    g_LastPenH = (short)height;
    LiSendMousePositionEvent((short)x, (short)y, (short)width, (short)height);
}

/* Forget the old absolute sample when switching pointing devices, so the
   first sample of the next device is always delivered. */
static void reset_pointer_baseline(void) {
    g_LastPenX = g_LastPenY = -1;
    g_LastPenW = g_LastPenH = -1;
    g_SyntheticRecenter = false;
    if (g_MouseCaptured) {
        POINT p;
        if (GetCursorPos(&p)) g_LastCursorPos = p;
    }
}

static void release_pen_capture(void) {
    if (!g_PenCaptured) return;
    ReleaseCapture();
    g_PenCaptured = false;
    if (g_MouseCaptured && g_StreamHwnd) SetCapture(g_StreamHwnd);
}

/* Called when the pen is lifted away, put down, or replaced by mouse input. */
static void cancel_pen(void) {
    if (!g_PenActive && !g_PenHovering && !g_PenPressed) return;
    if (g_PenPressed) {
        LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, (uint8_t)g_PenButton);
    }
    g_PenActive = false;
    g_PenHovering = false;
    g_PenPressed = false;
    g_PenHoldFired = false;
    release_pen_capture();
    reset_pointer_baseline();
}

static void finish_pen_up(void) {
    if (!g_PenActive && !g_PenPressed) return;
    if (g_PenPressed) {
        LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, (uint8_t)g_PenButton);
    }
    g_PenActive = false;
    g_PenHovering = false;
    g_PenPressed = false;
    g_PenHoldFired = false;
    release_pen_capture();
    reset_pointer_baseline();
}

static bool g_HotkeysEnabled = true;
static int g_QuitHotkey = 'Q';
static int g_QuitMods = HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT | HOTKEY_MOD_SHIFT;
static int g_CaptureHotkey = VK_SCROLL;
static int g_CaptureMods = 0;
static int g_FullscreenHotkey = VK_RETURN;
static int g_FullscreenMods = HOTKEY_MOD_ALT;


void input_handler_set_mouse_sensitivity(int percent) {
    if (percent < 25) percent = 25;
    if (percent > 200) percent = 200;
    g_MouseSensitivity = percent;
}
void input_handler_set_gamepads_enabled(bool enabled) { g_GamepadsEnabled = enabled; }
void input_handler_set_pen_enabled(bool enabled) {
    if (!enabled) cancel_pen();
    g_PenEnabled = enabled;
}

void input_handler_set_pen_invert(bool invert) {
    cancel_pen();
    g_PenInvert = invert;
}

/* Ends stale hover state when the pen is put away without further messages,
   and turns a truly stationary pen-down into a right-click after PEN_HOLD_MS.
   Movement resets the timer, so slow handwriting can never turn into a
   right-click in the middle of a stroke. */
void input_handler_tick_pen(void) {
    if (g_PenActive && g_PenEnabled && !g_PenHoldFired) {
        DWORD now = GetTickCount();
        if (now - g_PenDownTick >= PEN_HOLD_MS &&
            now - g_PenLastMoveTick >= PEN_HOLD_MS) {
            int dx = abs(g_PenX - g_PenDownX);
            int dy = abs(g_PenY - g_PenDownY);
            if (dx <= PEN_HOLD_MOVE_PX && dy <= PEN_HOLD_MOVE_PX) {
                /* End the left press and issue a complete right click. A held
                   right button would turn every following movement into a
                   right-drag. */
                if (g_PenPressed) {
                    LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, (uint8_t)g_PenButton);
                    g_PenPressed = false;
                }
                g_PenButton = (g_PenButton == BUTTON_LEFT) ? BUTTON_RIGHT : BUTTON_LEFT;
                LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, (uint8_t)g_PenButton);
                LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, (uint8_t)g_PenButton);
            }
            g_PenHoldFired = true;
        }
        return;
    }
    if (!g_PenHovering || g_PenActive) return;
    if (g_LastPenTick != 0 && GetTickCount() - g_LastPenTick > 1200) {
        cancel_pen();
    }
}

LRESULT input_handler_tablet_query(void) {
    return TABLET_GESTURE_FLAGS;
}
void input_handler_set_fullscreen_hotkey(int vk, int mods) {
    g_FullscreenHotkey = vk;
    g_FullscreenMods = mods & (HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT |
                               HOTKEY_MOD_SHIFT | HOTKEY_MOD_WIN);
}
void input_handler_set_hotkeys(bool enabled,
                               int quit_vk, int quit_mods,
                               int capture_vk, int capture_mods) {
    g_HotkeysEnabled = enabled;
    g_QuitHotkey = quit_vk > 0 ? quit_vk : 0;
    g_CaptureHotkey = capture_vk > 0 ? capture_vk : 0;
    g_QuitMods = quit_mods & (HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT |
                              HOTKEY_MOD_SHIFT | HOTKEY_MOD_WIN);
    g_CaptureMods = capture_mods & (HOTKEY_MOD_CTRL | HOTKEY_MOD_ALT |
                                    HOTKEY_MOD_SHIFT | HOTKEY_MOD_WIN);
}



static bool modifier_pressed(int vk) {
    return (GetKeyState(vk) & 0x8000) != 0;
}

static bool hotkey_matches(int vk, int mods, int key) {
    if (!g_HotkeysEnabled || vk <= 0) return false;
    if (modifier_pressed(VK_CONTROL) != ((mods & HOTKEY_MOD_CTRL) != 0)) return false;
    if (modifier_pressed(VK_MENU) != ((mods & HOTKEY_MOD_ALT) != 0)) return false;
    if (modifier_pressed(VK_SHIFT) != ((mods & HOTKEY_MOD_SHIFT) != 0)) return false;
    bool winDown = modifier_pressed(VK_LWIN) || modifier_pressed(VK_RWIN);
    if (winDown != ((mods & HOTKEY_MOD_WIN) != 0)) return false;
    return key == vk || key == (int)tolower((unsigned char)vk);
}

typedef DWORD (WINAPI *LPFN_XINPUTGETSTATE)(DWORD dwUserIndex, XINPUT_STATE* pState);
static LPFN_XINPUTGETSTATE pfnXInputGetState = NULL;
static HMODULE g_hXInput = NULL;

void input_handler_init(HWND stream_hwnd) {
    g_StreamHwnd = stream_hwnd;
    memset(g_KeysDown, 0, sizeof(g_KeysDown));
    g_SyntheticRecenter = false;
    g_LastPenX = g_LastPenY = -1;
    g_LastPenW = g_LastPenH = -1;
    g_PenActive = false;
    g_PenHovering = false;
    g_PenHoldFired = false;
    g_PenPressed = false;
    g_PenButton = BUTTON_LEFT;
    g_PenCaptured = false;

    // Load XInput dynamically (supports XP with DirectX End-User Runtimes)
    g_hXInput = LoadLibraryA("xinput1_3.dll");
    if (!g_hXInput) g_hXInput = LoadLibraryA("xinput9_1_0.dll");
    if (!g_hXInput) g_hXInput = LoadLibraryA("xinput1_4.dll");

    if (g_hXInput) {
        pfnXInputGetState = (LPFN_XINPUTGETSTATE)GetProcAddress(g_hXInput, "XInputGetState");
    }
}

void input_handler_release_all_keys(void) {
    cancel_pen();
    for (int k = 0; k < 256; k++) {
        if (g_KeysDown[k]) {
            LiSendKeyboardEvent((short)k, KEY_ACTION_UP, 0);
            g_KeysDown[k] = false;
        }
    }
    LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_LEFT);
    LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_RIGHT);
    LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_MIDDLE);
}

void input_handler_destroy(void) {
    cancel_pen();
    input_handler_set_capture(false);
    input_handler_release_all_keys();
    if (g_hXInput) {
        FreeLibrary(g_hXInput);
        g_hXInput = NULL;
        pfnXInputGetState = NULL;
    }
}

void input_handler_set_capture(bool capture) {
    g_MouseCaptured = capture;
    if (capture && g_StreamHwnd) {
        SetFocus(g_StreamHwnd);
        SetCapture(g_StreamHwnd);
        RECT rc;
        GetClientRect(g_StreamHwnd, &rc);
        MapWindowPoints(g_StreamHwnd, NULL, (LPPOINT)&rc, 2);
        ClipCursor(&rc);
        ShowCursor(FALSE);
        GetCursorPos(&g_LastCursorPos);
        g_LastPenX = g_LastPenY = -1;
        g_LastPenW = g_LastPenH = -1;
        g_SyntheticRecenter = false;
    } else {
        cancel_pen();
        ReleaseCapture();
        ClipCursor(NULL);
        ShowCursor(TRUE);
        input_handler_release_all_keys();
    }
}

bool input_handler_is_captured(void) {
    return g_MouseCaptured;
}

static char get_active_modifiers(void) {
    char mod = 0;
    if (GetKeyState(VK_SHIFT) & 0x8000) mod |= MODIFIER_SHIFT;
    if (GetKeyState(VK_CONTROL) & 0x8000) mod |= MODIFIER_CTRL;
    if (GetKeyState(VK_MENU) & 0x8000) mod |= MODIFIER_ALT;
    if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) mod |= MODIFIER_META;
    return mod;
}

bool input_handler_process_message(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    switch (uMsg) {
    case WM_SETFOCUS:
        SetFocus(hwnd);
        return true;

    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
        {
            SetFocus(hwnd);
            RECT rc;
            GetClientRect(hwnd, &rc);
            int width = rc.right - rc.left;
            int height = rc.bottom - rc.top;
            short x = (short)LOWORD(lParam);
            short y = (short)HIWORD(lParam);
            bool right = (uMsg == WM_RBUTTONDOWN);
            bool pen = is_pen_message() && g_PenEnabled;

            if (pen) {
                g_PenActive = true;
                g_PenHovering = false;
                /* Quick tap uses the base button (default: left). A stationary
                   hold promotes to the opposite button in input_handler_tick_pen(). */
                g_PenButton = (g_PenInvert || right) ? BUTTON_RIGHT : BUTTON_LEFT;
                g_PenHoldFired = right;
                g_PenX = x;
                g_PenY = y;
                g_PenWidth = width;
                g_PenHeight = height;
                g_PenDownX = x;
                g_PenDownY = y;
                g_PenDownTick = GetTickCount();
                g_LastPenTick = g_PenDownTick;
                g_PenLastMoveTick = g_PenDownTick;
                g_SyntheticRecenter = false;
                g_LastPenX = g_LastPenY = -1;
                g_LastPenW = g_LastPenH = -1;
                send_absolute_position(x, y, width, height);
                g_PenPressed = true;
                LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, (uint8_t)g_PenButton);
                /* Keep receiving the matching up even if the pen leaves the
                   window. Do not steal an existing mouse capture: pen-up must
                   not leave the stream window uncaptured. */
                if (!g_MouseCaptured && !g_PenCaptured) {
                    SetCapture(hwnd);
                    g_PenCaptured = true;
                }
                GetCursorPos(&g_LastCursorPos);
                return true;
            }

            /* A pen up may arrive without the pen signature; never leave it stuck. */
            cancel_pen();
            if (!g_MouseCaptured && width > 0 && height > 0) {
                LiSendMousePositionEvent(x, y, (short)width, (short)height);
                input_handler_set_capture(true);
            }
            LiSendMouseButtonEvent(BUTTON_ACTION_PRESS,
                                   right ? BUTTON_RIGHT : BUTTON_LEFT);
        }
        return true;

    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
        {
            bool right = (uMsg == WM_RBUTTONUP);
            if (g_PenActive) {
                finish_pen_up();
                return true;
            }
            /* Pen hover may be left over when the pen is put aside. */
            cancel_pen();
            LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE,
                                   right ? BUTTON_RIGHT : BUTTON_LEFT);
        }
        return true;

    case WM_MBUTTONDOWN:
        cancel_pen();
        SetFocus(hwnd);
        if (!g_MouseCaptured) input_handler_set_capture(true);
        LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_MIDDLE);
        return true;

    case WM_MBUTTONUP:
        cancel_pen();
        LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_MIDDLE);
        return true;

    case WM_XBUTTONDOWN:
        cancel_pen();
        SetFocus(hwnd);
        if (HIWORD(wParam) == XBUTTON1) LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_X1);
        else if (HIWORD(wParam) == XBUTTON2) LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_X2);
        return true;

    case WM_XBUTTONUP:
        cancel_pen();
        if (HIWORD(wParam) == XBUTTON1) LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_X1);
        else if (HIWORD(wParam) == XBUTTON2) LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_X2);
        return true;

    case WM_MOUSEMOVE:
        {
            RECT rc;
            GetClientRect(hwnd, &rc);
            int width = rc.right - rc.left;
            int height = rc.bottom - rc.top;
            short x = (short)LOWORD(lParam);
            short y = (short)HIWORD(lParam);

            /* Our own SetCursorPos() recenter generates one synthetic move at
               the client centre. Ignore that message, but never swallow a real
               pen sample that happens to arrive first. */
            if (g_SyntheticRecenter) {
                g_SyntheticRecenter = false;
                if (width > 0 && height > 0 &&
                    x == (short)(width / 2) && y == (short)(height / 2)) {
                    return true;
                }
            }

            bool penMsg = is_pen_message();
            /* While the tip is down, every movement belongs to the stroke,
               even if XP drops the pen signature on a synthesized message.
               Treating such a message as a relative mouse move is what made
               the host draw a random line across the canvas. */
            bool penLike = g_PenEnabled && (penMsg || g_PenActive);
            if (penLike && width > 0 && height > 0) {
                if (abs(x - g_PenX) > PEN_JITTER_PX ||
                    abs(y - g_PenY) > PEN_JITTER_PX) {
                    g_PenLastMoveTick = GetTickCount();
                }
                g_PenX = x;
                g_PenY = y;
                g_PenWidth = width;
                g_PenHeight = height;
                g_LastPenTick = GetTickCount();

                if (g_PenActive) {
                    g_PenHovering = false;
                    if (!g_PenHoldFired &&
                        (abs(x - g_PenDownX) > PEN_HOLD_MOVE_PX ||
                         abs(y - g_PenDownY) > PEN_HOLD_MOVE_PX)) {
                        /* It's a drag, not a press-and-hold. */
                        g_PenHoldFired = true;
                    }
                    send_absolute_position(x, y, width, height);
                    if (g_MouseCaptured) {
                        POINT pt;
                        if (GetCursorPos(&pt)) g_LastCursorPos = pt;
                    }
                } else if (!g_MouseCaptured) {
                    /* Hover preview only. While the mouse is captured, an
                       in-range pen must not switch the host to absolute mode. */
                    g_PenHovering = true;
                    send_absolute_position(x, y, width, height);
                }
                return true;
            }

            POINT pt;
            if (!GetCursorPos(&pt)) pt.x = pt.y = 0;

            bool wasPen = g_PenActive || g_PenHovering;
            if (wasPen) {
                /* Put the pen away: the next mouse sample establishes a fresh
                   relative baseline instead of using a stale pen position. */
                cancel_pen();
            }

            if (g_MouseCaptured) {
                if (g_SyntheticRecenter) {
                    g_SyntheticRecenter = false;
                    return true;
                }
                if (wasPen) {
                    g_LastCursorPos = pt;
                    return true;
                }

                short dx = (short)(pt.x - g_LastCursorPos.x);
                short dy = (short)(pt.y - g_LastCursorPos.y);
                g_LastCursorPos = pt;

                if (g_MouseSensitivity != 100) {
                    dx = (short)(dx * g_MouseSensitivity / 100);
                    dy = (short)(dy * g_MouseSensitivity / 100);
                }
                if (dx != 0 || dy != 0) {
                    LiSendMouseMoveEvent(dx, dy);
                }

                POINT center = { width / 2, height / 2 };
                ClientToScreen(hwnd, &center);

                // Recenter cursor when drifting from window center
                if (abs(pt.x - center.x) > 50 || abs(pt.y - center.y) > 50) {
                    g_SyntheticRecenter = true;
                    g_LastCursorPos = center;
                    SetCursorPos(center.x, center.y);
                }
            } else {
                g_LastCursorPos = pt;
                if (width > 0 && height > 0) {
                    send_absolute_position(x, y, width, height);
                }
            }
        }
        return true;

    case WM_MOUSEWHEEL:
        {
            cancel_pen();
            short delta = (short)HIWORD(wParam);
            LiSendHighResScrollEvent(delta);
        }
        return true;

    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        {
            // Drop auto-repeated key events (bit 30 of lParam is 1 if key was already down)
            if (lParam & (1 << 30)) {
                return true;
            }

            int key = (int)wParam;

            // Fully configurable local hotkeys (key + modifier combination).
            if (hotkey_matches(g_QuitHotkey, g_QuitMods, key)) {
                g_VideoContext.quit_requested = true;
                PostMessage(hwnd, WM_CLOSE, 0, 0);
                return true;
            }

            if (hotkey_matches(g_CaptureHotkey, g_CaptureMods, key)) {
                input_handler_set_capture(!g_MouseCaptured);
                return true;
            }

            if (hotkey_matches(g_FullscreenHotkey, g_FullscreenMods, key)) {
                PostMessageA(hwnd, WM_COMMAND, 1142, 0);
                return true;
            }

            short vk = (short)(wParam & 0xFF);
            g_KeysDown[vk] = true;

            char mod = get_active_modifiers();
            LiSendKeyboardEvent(vk, KEY_ACTION_DOWN, mod);
        }
        return true;

    case WM_KEYUP:
    case WM_SYSKEYUP:
        {
            short vk = (short)(wParam & 0xFF);
            g_KeysDown[vk] = false;

            char mod = get_active_modifiers();
            LiSendKeyboardEvent(vk, KEY_ACTION_UP, mod);
        }
        return true;

    case WM_KILLFOCUS:
        cancel_pen();
        if (g_MouseCaptured) {
            input_handler_set_capture(false);
        } else {
            input_handler_release_all_keys();
        }
        return true;

    case WM_CAPTURECHANGED:
        /* If Windows steals capture, cancel any active pen contact. */
        if (g_PenActive && (HWND)lParam != hwnd) cancel_pen();
        return false;

    /* Tablet PC gestures are answered by input_handler_tablet_query(). */
    case 0x02CC:
        return true;
    }

    return false;
}

void input_handler_poll_gamepads(void) {
    if (!g_GamepadsEnabled || !pfnXInputGetState) return;

    for (DWORD i = 0; i < 4; i++) {
        XINPUT_STATE state;
        if (pfnXInputGetState(i, &state) == ERROR_SUCCESS) {
            short buttonFlags = 0;
            WORD wButtons = state.Gamepad.wButtons;

            if (wButtons & XINPUT_GAMEPAD_DPAD_UP) buttonFlags |= 0x0001;
            if (wButtons & XINPUT_GAMEPAD_DPAD_DOWN) buttonFlags |= 0x0002;
            if (wButtons & XINPUT_GAMEPAD_DPAD_LEFT) buttonFlags |= 0x0004;
            if (wButtons & XINPUT_GAMEPAD_DPAD_RIGHT) buttonFlags |= 0x0008;
            if (wButtons & XINPUT_GAMEPAD_START) buttonFlags |= 0x0010;
            if (wButtons & XINPUT_GAMEPAD_BACK) buttonFlags |= 0x0020;
            if (wButtons & XINPUT_GAMEPAD_LEFT_THUMB) buttonFlags |= 0x0040;
            if (wButtons & XINPUT_GAMEPAD_RIGHT_THUMB) buttonFlags |= 0x0080;
            if (wButtons & XINPUT_GAMEPAD_LEFT_SHOULDER) buttonFlags |= 0x0100;
            if (wButtons & XINPUT_GAMEPAD_RIGHT_SHOULDER) buttonFlags |= 0x0200;
            if (wButtons & XINPUT_GAMEPAD_A) buttonFlags |= 0x1000;
            if (wButtons & XINPUT_GAMEPAD_B) buttonFlags |= 0x2000;
            if (wButtons & XINPUT_GAMEPAD_X) buttonFlags |= 0x4000;
            if (wButtons & XINPUT_GAMEPAD_Y) buttonFlags |= 0x8000;

            LiSendControllerEvent(
                buttonFlags,
                state.Gamepad.bLeftTrigger,
                state.Gamepad.bRightTrigger,
                state.Gamepad.sThumbLX,
                state.Gamepad.sThumbLY,
                state.Gamepad.sThumbRX,
                state.Gamepad.sThumbRY);
        }
    }
}
