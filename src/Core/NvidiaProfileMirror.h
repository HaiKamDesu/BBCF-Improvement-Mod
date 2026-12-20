#pragma once

// Versions before 9.0 ran 4 GB mode from a copy of the game, BBCF_IM_4GB.exe, and put it into the
// same NVIDIA driver profile as BBCF.exe. 4 GB mode now sets the flag in BBCF.exe itself
// (LaaExe.h), so only Remove is still used: it takes the old copy's entry out again.
//
// What Sync did:
//
// The driver matches profiles by exe name. NVIDIA's own profile for the game ("BlazBlue
// Centralfiction") only turns on the dedicated GPU for Optimus laptops, which BBCF.exe's
// NvOptimusEnablement export - also in the copy - does anyway; but whatever a player set for the
// game in the NVIDIA Control Panel (frame cap, low latency, vsync, ...) lives in that profile too
// and would not reach a differently named exe. Adding the copy to the profile carries all of it.
//
// Through NVAPI's driver settings calls, which a normal user may make (the settings database is
// writable by everyone). Does nothing without an NVIDIA driver, or when the copy already belongs
// to a profile (a player's own choice). AMD and Intel offer no equivalent.

namespace NvidiaProfileMirror
{
	// Not from DllMain (loads nvapi.dll). Returns a one-line description of what it did, for the log.
	const char* Sync();
	// Uninstall: takes BBCF_IM_4GB.exe back out of the profile, if Sync put it there (an entry
	// with another name is the player's own and stays). Same description, for the log.
	const char* Remove();
}
