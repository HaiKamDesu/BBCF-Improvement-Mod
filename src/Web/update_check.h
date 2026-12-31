#pragma once
#include <string>

std::string GetNewVersionNum();
const wchar_t* GetNewVersionReleaseUrl();
void StartAsyncUpdateCheck();
void StartAsyncReplayUpload();
// Whether the replay just recorded may be uploaded: the player's yes (UploadReplayData=1), no
// veto from the opponent this match, not a Ghost Bot recording. On yes, consent describes it.
bool ReplayUploadAllowed(std::string& consent);
