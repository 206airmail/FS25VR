#pragma once
#include <windows.h>

// Lets the game render at a resolution taller than the monitor (e.g. 2448x2448 per eye):
// the real window is shrunk to fit the screen and DXGI stretches the image into it, while
// window-size queries and mouse coordinates are translated so the engine still sees a window
// of the full render size.
bool InstallWindowHooks();

// Called when the game creates/resizes its swap chain with the size it wants to render at.
void FitWindow(HWND hwnd, UINT renderW, UINT renderH);

// DllMain: makes the engine create its window in windowed mode whatever the player's fullscreenMode
// (the only mode in which it follows the window's size), without changing the player's settings:
// a thread patches the one config read in the window creation once the DRM wrapper has decrypted the
// code (logged "display: windowed start: ..."; too late or not found: the game's own mode stays and
// the window states below leave the window alone). Only with fitWindow=1.
void ForceWindowedStart();

// VR mode switch (#10), any thread, called every frame: flat = the player's flat state (flatDisplay:
// the game's own display settings from game.xml, i.e. its resolution, borderless for full screen; or
// borderless / a window filling the work area); !flat = the VR state (a window at the headset's size,
// SetVrSize, shrunk into the work area with the fit translation when larger). The engine follows the
// window. Applied on the window's thread; a failure leaves the window as it was and is logged.
void FlatDisplay(bool flat);
// The headset's size for the game window (any thread): applied at once while VR is wanted, else at
// the next switch to VR. Repeats of the same size are no-ops.
void SetVrSize(UINT w, UINT h);
// The switch to VR is still waiting for the engine to come to the VR size (3 s at most).
bool FlatDisplayBusy();
// The size the game's menus and HUD are laid out for: its first swap chain's (false: none yet).
bool UiSize(UINT& w, UINT& h);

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
