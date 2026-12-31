#pragma once
#include <string>

std::string DownloadUrl(std::wstring& wUrl);

// Returns number of bytes read
unsigned long DownloadUrlBinary(std::wstring& wUrl, void** outBuffer);


// The mod version as the upload's X-BBCF-IM-Version header sends it ("9.1", no leading v).
std::string RunningUploadVersion();
// Whether an upload answer means "the server is down / unreachable" (no answer, timeout, 429,
// 502-504, 520-524): worth sending again later. Anything else is about the upload itself.
bool IsServerDownUpload(int status);
// One POST of a replay to the upload host, with `version` as X-BBCF-IM-Version. Blocking.
// 0 when the server took it (2xx), else the WinINet error or the HTTP status; httpStatus gets
// the HTTP status, 0 when no answer came back.
int SendReplayUpload(const unsigned char* data, unsigned long size, const std::string& version, int* httpStatus);
// Sends a replay; if the server is down, keeps it in the upload queue (UploadQueue) with its
// version and the consent that allowed it. Blocking: worker threads only.
int UploadReplayBytes(const unsigned char* data, unsigned long size, const std::string& version, const std::string& consent);
// Thread procedure: uploads the replay the game has just recorded. param: a new'd std::string
// describing the consent (owned and freed here).
unsigned long __stdcall UploadReplayBinary(void* param);