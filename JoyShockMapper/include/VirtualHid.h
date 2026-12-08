#pragma once
// Windows only. Virtual keyboard and mouse through HIDMaestro (see src/win32/VirtualHid.cpp).
// Everything here quietly returns false when the virtual devices are not ready, so callers fall back to SendInput.
#ifdef _WIN32
#include <cstdint>

// True when the virtual devices are ready and input is being written to them.
bool VirtualHidActive();
// Each returns true if the virtual devices handled the input, false if the caller should use SendInput.
bool VirtualHidMouse(uint16_t vkCode, bool pressed); // mouse buttons and wheel
bool VirtualHidKey(uint16_t vkCode, bool pressed);   // keyboard keys that have a HID equivalent
bool VirtualHidMove(int dx, int dy);                 // relative mouse movement
#endif
