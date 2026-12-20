#pragma once

bool IsWineOrProton();
bool IsSafeToUseControllerHooks();
bool IsControllerHooksRuntimeAllowed();

// Under Wine/Proton: makes sure this game's prefix loads the mod's dinput8.dll on its own on
// every later start, without a WINEDLLOVERRIDES launch option. Writes the per-app override
// HKCU\Software\Wine\AppDefaults\BBCF.exe\DllOverrides "dinput8" = "native,builtin" (Wine's
// own per-exe mechanism, so no other game in a shared prefix is affected). Proton 11 already
// prefers the game folder's dinput8.dll; Proton 8 and 9 load their builtin one instead unless
// told, so there the launch option is needed for the very first start only. Returns what it did,
// for the log. Does nothing (and returns nullptr) outside Wine.
const char* EnsureWineDinput8Override();
