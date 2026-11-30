#pragma once
#include <windows.h>

// Lets the game render at a resolution taller than the monitor (e.g. 2448x2448 per eye):
// the real window is shrunk to fit the screen and DXGI stretches the image into it, while
// window-size queries and mouse coordinates are translated so the engine still sees a window
// of the full render size.
bool InstallWindowHooks();

// Called when the game creates/resizes its swap chain with the size it wants to render at.
void FitWindow(HWND hwnd, UINT renderW, UINT renderH);

// VR mode switch (#10), any thread: flat = give the game window the player's flat state
// (flatWindow: borderless full screen on its monitor, or a window filling the work area) and let
// the engine follow it; !flat = restore the VR window (style, position, render size). Applied on
// the window's thread; a failure leaves the window as it was and is logged.
void FlatDisplay(bool flat);
// The switch back to VR is still waiting for the engine to return to the VR render size (3 s at most).
bool FlatDisplayBusy();

// Size the game asked for (0,0 if not active); used to keep ResizeBuffers at render size.
void VirtualSize(HWND hwnd, UINT& w, UINT& h);

// Mouse position in backbuffer pixels when the OS cursor is visible over the game window.
bool CursorInBackbuffer(UINT bbW, UINT bbH, float& x, float& y);

// Keeps the cursor inside the game window while it is focused (clipMouse=1 and 'active': VR on).
void UpdateMouseClip(bool active);

// Controller pointer (any thread). The game window is in front and the game shows the OS cursor
// (not mouse look): a controller may move it and click. cursor false: only the window is in front.
bool PointerUsable(bool cursor = true);
// Moves the OS cursor to (fx, fy) of the game window's client area (fractions, origin top left);
// 'screen' gets where it was put (real screen pixels).
bool PointerMove(float fx, float fy, POINT& screen);
// A mouse button (0 left, 1 right) down or up at the cursor, or a key press (scan code), as input
// from the system (SendInput): the game sees them as from the mouse and keyboard.
bool PointerButton(int button, bool down);  // false: not sent
void PointerKey(WORD scanCode);
// How many times the game itself called SetCursorPos (through the hook; the controller's own moves
// do not count): lets the pointer tell the game warping the cursor from the mouse moving it.
unsigned GameCursorWarps();
