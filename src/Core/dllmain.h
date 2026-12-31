#pragma once

#include <Windows.h>
#include <dinput.h>

extern HMODULE hOriginalDinput;
typedef HRESULT(WINAPI* DirectInput8Create_t)(HINSTANCE inst_handle, DWORD version, const IID& r_iid, LPVOID* out_wrapper, LPUNKNOWN p_unk);
extern DirectInput8Create_t orig_DirectInput8Create;

// The init thread (BBCF_IM_Start) builds the state the overlay needs - saved settings, the
// language, the PaletteManager - while the game boots on its own thread. The game can reach the
// title screen first (BootInto, skipped logos, a slow BGM replacement check), and the title hook
// then builds the overlay. Waits up to timeoutMs for that state; true once it exists.
bool WaitForModCoreInit(DWORD timeoutMs);
