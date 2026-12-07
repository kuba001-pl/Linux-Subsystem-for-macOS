#pragma once
// The compositor <-> runtime contract speaks Windows codes: InputKeyEvent::vk_code is a
// Windows virtual-key code, InputCallbacks::hit_caption returns a WM_NCHITTEST code and
// on_resize takes a WMSZ_* edge. Windows gets them from <windows.h>; other hosts get the same
// values here, so the runtime's mapping tables work unchanged on both.
#ifdef _WIN32
#include <windows.h>
#else
#include <cstdint>

// WM_NCHITTEST results
constexpr int HTTRANSPARENT = -1;
constexpr int HTCLIENT      = 1;
constexpr int HTCAPTION     = 2;
constexpr int HTMINBUTTON   = 8;
constexpr int HTMAXBUTTON   = 9;
constexpr int HTLEFT        = 10;
constexpr int HTRIGHT       = 11;
constexpr int HTBOTTOM      = 15;
constexpr int HTBOTTOMLEFT  = 16;
constexpr int HTBOTTOMRIGHT = 17;
constexpr int HTCLOSE       = 20;

// WM_SIZING edges
constexpr int WMSZ_LEFT        = 1;
constexpr int WMSZ_RIGHT       = 2;
constexpr int WMSZ_BOTTOM      = 6;
constexpr int WMSZ_BOTTOMLEFT  = 7;
constexpr int WMSZ_BOTTOMRIGHT = 8;

// Virtual-key codes (letters and digits are their ASCII upper-case values)
constexpr uint32_t VK_LBUTTON  = 0x01;
constexpr uint32_t VK_RBUTTON  = 0x02;
constexpr uint32_t VK_MBUTTON  = 0x04;
constexpr uint32_t VK_BACK     = 0x08;
constexpr uint32_t VK_TAB      = 0x09;
constexpr uint32_t VK_RETURN   = 0x0D;
constexpr uint32_t VK_SHIFT    = 0x10;
constexpr uint32_t VK_CONTROL  = 0x11;
constexpr uint32_t VK_MENU     = 0x12;
constexpr uint32_t VK_PAUSE    = 0x13;
constexpr uint32_t VK_CAPITAL  = 0x14;
constexpr uint32_t VK_ESCAPE   = 0x1B;
constexpr uint32_t VK_SPACE    = 0x20;
constexpr uint32_t VK_PRIOR    = 0x21;
constexpr uint32_t VK_NEXT     = 0x22;
constexpr uint32_t VK_END      = 0x23;
constexpr uint32_t VK_HOME     = 0x24;
constexpr uint32_t VK_LEFT     = 0x25;
constexpr uint32_t VK_UP       = 0x26;
constexpr uint32_t VK_RIGHT    = 0x27;
constexpr uint32_t VK_DOWN     = 0x28;
constexpr uint32_t VK_INSERT   = 0x2D;
constexpr uint32_t VK_DELETE   = 0x2E;
constexpr uint32_t VK_LWIN     = 0x5B;
constexpr uint32_t VK_RWIN     = 0x5C;
constexpr uint32_t VK_APPS     = 0x5D;
constexpr uint32_t VK_NUMPAD0  = 0x60;
constexpr uint32_t VK_NUMPAD9  = 0x69;
constexpr uint32_t VK_MULTIPLY = 0x6A;
constexpr uint32_t VK_ADD      = 0x6B;
constexpr uint32_t VK_SUBTRACT = 0x6D;
constexpr uint32_t VK_DECIMAL  = 0x6E;
constexpr uint32_t VK_DIVIDE   = 0x6F;
constexpr uint32_t VK_F1       = 0x70;
constexpr uint32_t VK_F11      = 0x7A;
constexpr uint32_t VK_F12      = 0x7B;
constexpr uint32_t VK_NUMLOCK  = 0x90;
constexpr uint32_t VK_SCROLL   = 0x91;
constexpr uint32_t VK_LSHIFT   = 0xA0;
constexpr uint32_t VK_RSHIFT   = 0xA1;
constexpr uint32_t VK_LCONTROL = 0xA2;
constexpr uint32_t VK_RCONTROL = 0xA3;
constexpr uint32_t VK_LMENU    = 0xA4;
constexpr uint32_t VK_RMENU    = 0xA5;
constexpr uint32_t VK_OEM_1      = 0xBA;   // ;:
constexpr uint32_t VK_OEM_PLUS   = 0xBB;   // =+
constexpr uint32_t VK_OEM_COMMA  = 0xBC;
constexpr uint32_t VK_OEM_MINUS  = 0xBD;
constexpr uint32_t VK_OEM_PERIOD = 0xBE;
constexpr uint32_t VK_OEM_2      = 0xBF;   // /?
constexpr uint32_t VK_OEM_3      = 0xC0;   // `~
constexpr uint32_t VK_OEM_4      = 0xDB;   // [{
constexpr uint32_t VK_OEM_5      = 0xDC;   // \|
constexpr uint32_t VK_OEM_6      = 0xDD;   // ]}
constexpr uint32_t VK_OEM_7      = 0xDE;   // '"
constexpr uint32_t VK_OEM_102    = 0xE2;   // ISO <> key
#endif
