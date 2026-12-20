#pragma once

#include <string>

// Settings > Uninstall. The game has dinput8.dll loaded, so the files can only go once it has
// closed: this extracts the updater embedded in the DLL to %TEMP%, starts it with --uninstall,
// and closes the game. The updater waits for it, clears 4 GB mode's flag in BBCF.exe (LaaExe.h),
// removes the files, what versions before 9.0 made for their 4 GB copy (registry values and,
// with one admin prompt, firewall rules), shows what it did, and deletes its own temp folder.
// See BBCFIMUpdater.cpp, RunUninstall.
namespace ModUninstall
{
	// keepUserData: settings.ini, palettes.ini and BBCF_IM's palettes, music, recordings and
	// save backups stay, so reinstalling picks them up. Otherwise everything the mod made goes.
	// Only returns on failure (the game exits otherwise), with the reason in *error.
	bool UninstallAndExit(bool keepUserData, std::string* error);
}
