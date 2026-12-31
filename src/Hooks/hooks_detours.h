#pragma once
#include <Windows.h>

bool placeHooks_detours();

// The two D3D9 factory exports on their own, installed as early as the init thread
// can manage and idempotent. Must run before anything slow, or the game creates its
// device before the hook exists and the overlay never attaches. See the definition
// in hooks_detours.cpp for the measurement.
bool placeD3D9FactoryHooks_detours();

// The D3D9 import-table fallback, decided from D3D9IatFallbackHook. Separate from the
// detours because those go in before settings.ini is read. Call once settings are loaded;
// idempotent.
bool applyD3D9IatFallbackPolicy_detours();
// Lets other copies of the game read the data files this one has open. Idempotent; false until
// the game's import table can be patched.
bool InstallSharedFileReadHook();

// SteamAPI_Init on its own, installed as early as the D3D factory hooks and
// idempotent. Missing this one call leaves every Steam interface pointer null for
// the life of the process, which stops WindowManager::Render before it draws
// anything. See the definition in hooks_detours.cpp for the measurement.
bool placeSteamInitHook_detours();

struct IDirect3DDevice9Ex;
// The game's device when the late attach adopted it (the game never got our wrapper and calls
// d3d9 directly; only EndScene/Present/Reset reach the wrapper), or nullptr on a normal start.
IDirect3DDevice9Ex* LateAttachedGameDevice();

#ifdef BBCF_DEV_TOOLS
// A TestLink copy with SteamFree=1 (SteamApiWrapper/SteamFree.h): from DllMain. False when the
// copy did not opt in, or when the fakes could not all be put in place.
bool placeSteamFreeHooks_detours();
#endif

// automation.flag "nofocus=1": hand the focus back to the user's window while the game boots
void NoFocusArm();
bool TestCopyHidden();
void ArmTestCopyHidden();
void TestCopyHiddenTick();
void NoFocusOnGameWindow(HWND hWnd);
