#pragma once

// Retry / Continue when the network-entry sign-in fails.
//
// Entering network mode signs in to Arc System Works' profile server (outer network task 2,
// Task2_NetworkEntry 0x004AFC90, state 100). When that sign-in fails, vanilla shows
// LOBBY_CannotLogin, sets the TUS latch and goes online signed out: the own profile is never
// downloaded, the D-code stays empty and nothing is saved for the rest of the session. The
// only way to try again was to leave Network mode and enter again.
//
// This asks instead, in the game's own message window: "Couldn't sign in to the profile
// server." with Retry and Continue without saving.
//   - Retry runs task 2's sign-in state again from its first frame (sign-in strategy reset,
//     then user/login), so a success goes on to the profile sync (task 3) exactly as a
//     fresh entry does. It can be picked any number of times; another failure asks again.
//   - Continue (or B) is vanilla: TUS latch set, online without a sign-in, nothing saved.
// Nothing here touches the profile: no download, no default profile, no upload. The latch
// is set as soon as the failure is seen, as vanilla does, so nothing can upload while the
// question is up; the profile sync clears it on a real download.
//
// The text comes from the mod's localization through ModGameText (src/Game/ModGameText.h), a hook on the game's localize lookup
// (Localize_Helper 0x006B2070) answers the mod's own message keys.
namespace SignInRetry
{
	// Called once from placeHooks_bbcf. Leaves the game vanilla if either patch site is not
	// the code this was written against.
	void InstallHooks();
}
