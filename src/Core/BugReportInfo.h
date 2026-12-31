#pragma once

#include <string>

// The text files a bug report generates when it is sent (BugReport::BuildAndSend, on its
// worker thread: none of this may run on the render thread). Plain Win32 only, every call
// fails quietly (Wine/Proton included) and returns what it could find. The caller redacts.
namespace BugReportInfo
{
	// WindowsErrorReports.txt: what Windows itself recorded about BBCF in the last `days` days,
	// newest first, at most maxBytes: the Application log's "Application Error" (1000),
	// "Windows Error Reporting" (1001) and "Application Hang" (1002) entries that mention BBCF,
	// and the Report.wer files of BBCF's folders in the WER ReportArchive/ReportQueue (user and
	// machine). Catches the crashes the mod's handler never sees (int 29h fast-fail, a silent
	// exit, a hang the player ended). Its second line is the summary the reader's digest shows.
	std::string WindowsErrors(int days, size_t maxBytes);

	// GameFolder.txt: the game folder (one level) and BBCF_IM's top level: name, size, date,
	// and file version + description for executables and DLLs. Shows d3d9/dinput8 wrappers,
	// ReShade, stale files and wrong versions.
	std::string GameFolderListing(const std::wstring& gameDir);

	// Modules.txt: every module loaded in this process (base, size, version, path).
	std::string LoadedModules();
}
