#include "BotTrainer.h"
#include "BotData.h"

#include "Core/EmbeddedResources.h"
#include "Core/Localization.h"
#include "Core/logger.h"
#include "Core/utils.h"

#include <miniz.h>

#include <Windows.h>
#include <WinInet.h>
#pragma warning(push)
#pragma warning(disable : 4005)   // the old DirectX SDK headers redefine DXGI_ERROR_* from winerror.h
#include <dxgi.h>
#pragma warning(pop)
#include <atomic>
#include <cstdio>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace BotTrainer
{
namespace
{
	// What is fetched, and from where. Python's embeddable build is a plain zip from python.org;
	// pip comes from the Python Packaging Authority's bootstrap script; numpy and torch from
	// PyTorch's own package index (it carries their dependencies too), pinned to the version the
	// training script was measured with.
	const wchar_t* const kPythonUrl = L"https://www.python.org/ftp/python/3.11.9/python-3.11.9-embed-amd64.zip";
	const wchar_t* const kGetPipUrl = L"https://bootstrap.pypa.io/get-pip.py";
	const char* const kPackages = "numpy torch==2.6.0";
	const char* const kIndexGpu = "https://download.pytorch.org/whl/cu124";
	const char* const kIndexCpu = "https://download.pytorch.org/whl/cpu";
	// Rough download sizes, for the progress bar only.
	constexpr double kBytesGpu = 2700.0 * 1024 * 1024, kBytesCpu = 260.0 * 1024 * 1024;

	std::mutex g_mutex;
	Status g_status;
	std::atomic<bool> g_cancel{ false };
	HANDLE g_job = nullptr;          // the running child process's job (guarded by g_mutex)

	std::wstring Root() { return GamePathW(L"BBCF_IM\\ReplayAI\\Trainer"); }
	std::wstring PythonExe() { return Root() + L"\\python\\python.exe"; }
	std::wstring Marker() { return Root() + L"\\installed.ini"; }

	bool FileExists(const std::wstring& path)
	{
		const DWORD a = GetFileAttributesW(path.c_str());
		return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
	}

	void Set(float progress, const std::string& message)
	{
		static int lastLogged = -1;
		if ((int)(progress * 20) != lastLogged)
		{
			lastLogged = (int)(progress * 20);
			LOG(1, "[BotTrainer] %d%% %s\n", (int)(progress * 100), message.c_str());
		}
		std::lock_guard<std::mutex> lock(g_mutex);
		g_status.progress = progress;
		g_status.message = message;
	}

	void DeleteTree(const std::wstring& folder)
	{
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW((folder + L"\\*").c_str(), &fd);
		if (h != INVALID_HANDLE_VALUE)
		{
			do
			{
				if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
					continue;
				const std::wstring path = folder + L"\\" + fd.cFileName;
				if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
					DeleteTree(path);
				else
				{
					if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
						SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
					DeleteFileW(path.c_str());
				}
			} while (FindNextFileW(h, &fd));
			FindClose(h);
		}
		RemoveDirectoryW(folder.c_str());
	}

	void MakeFolders(const std::wstring& path)
	{
		for (size_t i = 3; i <= path.size(); ++i)
			if (i == path.size() || path[i] == L'\\')
				CreateDirectoryW(path.substr(0, i).c_str(), nullptr);
	}

	// Downloads a URL to a file; onBytes(done, total) as it goes (total 0 = unknown).
	bool Download(const wchar_t* url, const std::wstring& path, std::string& error,
		const std::function<void(uint64_t, uint64_t)>& onBytes)
	{
		HINTERNET net = InternetOpenW(L"BBCF-Improvement-Mod", INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
		if (!net)
		{
			error = "no internet connection";
			return false;
		}
		HINTERNET req = InternetOpenUrlW(net, url, nullptr, 0,
			INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_SECURE | INTERNET_FLAG_NO_UI, 0);
		bool ok = false;
		if (!req)
			error = "could not reach " + utf16_to_utf8(url) + " (error " + std::to_string(GetLastError()) + ")";
		else
		{
			DWORD code = 0, size = sizeof(code);
			HttpQueryInfoW(req, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &code, &size, nullptr);
			DWORD total = 0;
			size = sizeof(total);
			HttpQueryInfoW(req, HTTP_QUERY_CONTENT_LENGTH | HTTP_QUERY_FLAG_NUMBER, &total, &size, nullptr);
			FILE* f = nullptr;
			if (code != 200)
				error = utf16_to_utf8(url) + " answered " + std::to_string(code);
			else if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f)
				error = "could not write " + utf16_to_utf8(path);
			else
			{
				std::vector<char> buffer(1 << 16);
				uint64_t done = 0;
				ok = true;
				for (;;)
				{
					DWORD got = 0;
					if (g_cancel || !InternetReadFile(req, buffer.data(), (DWORD)buffer.size(), &got))
					{
						ok = false;
						error = g_cancel ? "cancelled" : "the download broke off";
						break;
					}
					if (got == 0)
						break;
					if (fwrite(buffer.data(), 1, got, f) != got)
					{
						ok = false;
						error = "the disk is full";
						break;
					}
					done += got;
					if (onBytes)
						onBytes(done, total);
				}
				fclose(f);
				if (ok && total && done != total)
				{
					ok = false;
					error = "the download was cut short";
				}
				if (!ok)
					DeleteFileW(path.c_str());
			}
			InternetCloseHandle(req);
		}
		InternetCloseHandle(net);
		return ok;
	}

	bool Unzip(const std::wstring& zipPath, const std::wstring& folder, std::string& error)
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, zipPath.c_str(), L"rb") != 0 || !f)
		{
			error = "could not open the downloaded archive";
			return false;
		}
		fseek(f, 0, SEEK_END);
		const long size = ftell(f);
		fseek(f, 0, SEEK_SET);
		std::vector<unsigned char> data(size > 0 ? (size_t)size : 0);
		const bool read = size > 0 && fread(data.data(), 1, data.size(), f) == data.size();
		fclose(f);
		mz_zip_archive zip = {};
		if (!read || !mz_zip_reader_init_mem(&zip, data.data(), data.size(), 0))
		{
			error = "the downloaded archive is damaged";
			return false;
		}
		bool ok = true;
		const mz_uint count = mz_zip_reader_get_num_files(&zip);
		for (mz_uint i = 0; i < count && ok; ++i)
		{
			mz_zip_archive_file_stat st;
			if (!mz_zip_reader_file_stat(&zip, i, &st))
			{
				ok = false;
				break;
			}
			std::wstring name = utf8_to_utf16(st.m_filename);
			for (wchar_t& c : name)
				if (c == L'/')
					c = L'\\';
			if (name.find(L"..") != std::wstring::npos || name.empty())
				continue;
			const std::wstring out = folder + L"\\" + name;
			if (mz_zip_reader_is_file_a_directory(&zip, i))
			{
				MakeFolders(out);
				continue;
			}
			MakeFolders(out.substr(0, out.find_last_of(L'\\')));
			size_t got = 0;
			void* bytes = mz_zip_reader_extract_to_heap(&zip, i, &got, 0);
			FILE* o = nullptr;
			if (!bytes || _wfopen_s(&o, out.c_str(), L"wb") != 0 || !o)
				ok = false;
			else
			{
				ok = fwrite(bytes, 1, got, o) == got;
				fclose(o);
			}
			mz_free(bytes);
		}
		mz_zip_reader_end(&zip);
		if (!ok)
			error = "could not unpack Python (is the disk full?)";
		return ok;
	}

	// Runs a hidden process and hands its output over line by line. The process is in a job
	// that dies with the game. Returns its exit code, -1 when it could not start, -2 cancelled.
	int Run(const std::wstring& commandLine, const std::function<void(const std::string&)>& onLine)
	{
		SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
		HANDLE readEnd = nullptr, writeEnd = nullptr;
		if (!CreatePipe(&readEnd, &writeEnd, &sa, 1 << 16))
			return -1;
		SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);

		// The child's environment: ours, minus anything that would point Python elsewhere, plus
		// a temp folder of its own (so nothing is left outside the Trainer folder) and no pip cache.
		const std::wstring tmp = Root() + L"\\tmp";
		MakeFolders(tmp);
		std::wstring env;
		if (wchar_t* block = GetEnvironmentStringsW())
		{
			for (const wchar_t* p = block; *p; p += wcslen(p) + 1)
			{
				const std::wstring entry = p;
				static const wchar_t* const drop[] = { L"PYTHONHOME=", L"PYTHONPATH=", L"TMP=", L"TEMP=", L"PIP_", L"PYTHONSTARTUP=", L"BBCF_IM_" };
				bool keep = true;
				for (const wchar_t* d : drop)
					if (_wcsnicmp(entry.c_str(), d, wcslen(d)) == 0)
						keep = false;
				if (keep)
					env.append(entry).push_back(L'\0');
			}
			FreeEnvironmentStringsW(block);
		}
		for (const std::wstring& add : { L"TMP=" + tmp, L"TEMP=" + tmp, std::wstring(L"PIP_NO_CACHE_DIR=1"),
			std::wstring(L"PIP_DISABLE_PIP_VERSION_CHECK=1"), std::wstring(L"PYTHONNOUSERSITE=1"),
			std::wstring(L"PYTHONIOENCODING=utf-8"), std::wstring(L"PYTHONUNBUFFERED=1") })
			env.append(add).push_back(L'\0');
		env.push_back(L'\0');

		STARTUPINFOEXW si = {};
		si.StartupInfo.cb = sizeof(si);
		si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
		si.StartupInfo.hStdOutput = writeEnd;
		si.StartupInfo.hStdError = writeEnd;
		si.StartupInfo.hStdInput = nullptr;
		// The trainer inherits its output pipe and nothing else. With plain inheritance it got
		// every inheritable handle of the game too: the CRT's files are inheritable, and a test
		// log the game had open when the final training started alongside the test stayed
		// locked by the trainer for minutes after the game closed it (the merge then failed).
		SIZE_T attrSize = 0;
		InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
		std::vector<char> attrBuffer(attrSize);
		LPPROC_THREAD_ATTRIBUTE_LIST attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuffer.data());
		HANDLE inherit[1] = { writeEnd };
		const bool listed = attrSize && InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize)
			&& UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr);
		if (listed)
			si.lpAttributeList = attrs;
		else
			LOG(1, "[BotTrainer] handle list unavailable (error %lu): inheriting every handle\n", GetLastError());
		PROCESS_INFORMATION pi = {};
		std::vector<wchar_t> cmd(commandLine.begin(), commandLine.end());
		cmd.push_back(0);
		const std::wstring cwd = Root();
		const BOOL started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
			CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | BELOW_NORMAL_PRIORITY_CLASS | (listed ? EXTENDED_STARTUPINFO_PRESENT : 0),
			(LPVOID)env.data(), cwd.c_str(), &si.StartupInfo, &pi);
		if (listed)
			DeleteProcThreadAttributeList(attrs);
		CloseHandle(writeEnd);
		if (!started)
		{
			LOG(1, "[BotTrainer] could not start: %s (error %lu)\n", utf16_to_utf8(commandLine).c_str(), GetLastError());
			CloseHandle(readEnd);
			return -1;
		}
		HANDLE job = CreateJobObjectW(nullptr, nullptr);
		if (job)
		{
			JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
			limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
			SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
			AssignProcessToJobObject(job, pi.hProcess);
		}
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			g_job = job;
		}
		ResumeThread(pi.hThread);

		std::string line;
		char buffer[4096];
		DWORD got = 0;
		while (ReadFile(readEnd, buffer, sizeof(buffer), &got, nullptr) && got > 0)
			for (DWORD i = 0; i < got; ++i)
			{
				if (buffer[i] == '\n' || buffer[i] == '\r')
				{
					if (!line.empty() && onLine)
						onLine(line);
					line.clear();
				}
				else if (line.size() < 2000)
					line.push_back(buffer[i]);
			}
		if (!line.empty() && onLine)
			onLine(line);
		WaitForSingleObject(pi.hProcess, INFINITE);
		DWORD code = 0;
		GetExitCodeProcess(pi.hProcess, &code);
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			g_job = nullptr;
		}
		if (job)
			CloseHandle(job);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
		CloseHandle(readEnd);
		return g_cancel ? -2 : (int)code;
	}

	std::wstring Quote(const std::wstring& s) { return L"\"" + s + L"\""; }

	void Finish(const std::string& error, bool trainingDone = false)
	{
		DeleteTree(Root() + L"\\tmp");
		std::lock_guard<std::mutex> lock(g_mutex);
		g_status.lastJob = g_status.job;
		g_status.job = Job_None;
		g_status.lastOk = error.empty();
		++g_status.finishedCount;
		g_status.phase = Phase_Idle;
		g_status.progress = 0;
		g_status.error = error;
		g_status.message.clear();
		g_status.lastTrainingDone = trainingDone;
		g_status.installed = FileExists(Marker()) && FileExists(PythonExe());
		if (!error.empty())
			LOG(1, "[BotTrainer] stopped: %s\n", error.c_str());
	}

	bool InstallNow(bool gpu, std::string& error)
	{
		const std::wstring root = Root(), python = root + L"\\python";
		DeleteTree(root);   // a half-finished earlier attempt
		MakeFolders(python);
		const std::wstring zip = root + L"\\python.zip";
		Set(0.0f, L("Downloading Python..."));
		if (!Download(kPythonUrl, zip, error, [](uint64_t done, uint64_t total) {
			if (total)
				Set(0.03f * done / total, L("Downloading Python..."));
		}))
			return false;
		Set(0.03f, L("Unpacking Python..."));
		const bool unzipped = Unzip(zip, python, error);
		DeleteFileW(zip.c_str());
		if (!unzipped)
			return false;
		// The embeddable build ignores installed packages unless its path file says otherwise.
		{
			FILE* f = nullptr;
			if (_wfopen_s(&f, (python + L"\\python311._pth").c_str(), L"wb") != 0 || !f)
			{
				error = "could not set Python up";
				return false;
			}
			fputs("python311.zip\r\n.\r\nLib\\site-packages\r\nimport site\r\n", f);
			fclose(f);
		}
		if (!FileExists(PythonExe()))
		{
			error = "the Python download is not what was expected";
			return false;
		}
		Set(0.04f, L("Setting up the package installer..."));
		const std::wstring getPip = root + L"\\get-pip.py";
		if (!Download(kGetPipUrl, getPip, error, nullptr))
			return false;
		std::string tail;
		auto keepTail = [&tail](const std::string& line) {
			LOG(2, "[BotTrainer] %s\n", line.c_str());
			if (line.compare(0, 8, "Progress") != 0)
				tail = line;
		};
		int code = Run(Quote(PythonExe()) + L" " + Quote(getPip) + L" --no-warn-script-location", keepTail);
		DeleteFileW(getPip.c_str());
		if (code != 0)
		{
			error = code == -2 ? "cancelled" : "the package installer could not be set up: " + tail;
			return false;
		}

		// The library itself. "--progress-bar raw" prints "Progress <bytes> of <bytes>" lines.
		const double expected = gpu ? kBytesGpu : kBytesCpu;
		double finished = 0, current = 0, currentTotal = 0;
		std::string what = "the training library";
		auto onLine = [&](const std::string& line) {
			unsigned long long done = 0, total = 0;
			if (sscanf_s(line.c_str(), "Progress %llu of %llu", &done, &total) == 2)
			{
				if (total != currentTotal && currentTotal > 0)
					finished += currentTotal;
				currentTotal = (double)total;
				current = (double)done;
			}
			else
			{
				LOG(2, "[BotTrainer] %s\n", line.c_str());
				tail = line;
				size_t at = line.find("Downloading ");
				if (at != std::string::npos)
				{
					// "Downloading https://.../torch-2.6.0%2Bcu124-cp311-...whl (2532.3 MB)" or a bare file name
					std::string name = line.substr(at + 12);
					const size_t slash = name.find_last_of('/');
					if (slash != std::string::npos)
						name = name.substr(slash + 1);
					name = name.substr(0, name.find_first_of("-% "));
					if (!name.empty())
						what = name;
				}
				else if (line.find("Installing collected packages") != std::string::npos)
					what.clear();
			}
			// `what` is cut out of pip's own output, so its length is pip's: sized to fit.
			const std::string text = what.empty()
				? L("Installing (this takes a few minutes, the bar stays here)...")
				: FormatText(L("Downloading %s: %.0f of %.0f MB").c_str(), what.c_str(),
					(finished + current) / 1048576.0, (std::max)(expected, finished + currentTotal) / 1048576.0);
			Set((std::min)(0.97f, 0.06f + 0.9f * (float)((finished + current) / (std::max)(expected, finished + currentTotal))), text);
		};
		Set(0.06f, L("Downloading the training library..."));
		code = Run(Quote(PythonExe()) + L" -m pip install --no-warn-script-location --progress-bar raw " +
			utf8_to_utf16(kPackages) + L" --index-url " + utf8_to_utf16(gpu ? kIndexGpu : kIndexCpu), onLine);
		if (code != 0)
		{
			error = code == -2 ? "cancelled" : "the training library could not be installed: " + tail;
			return false;
		}
		Set(0.98f, L("Checking the training tools..."));
		std::string check;
		code = Run(Quote(PythonExe()) + L" -c \"import numpy, torch; print('TOOLS', torch.__version__, torch.cuda.is_available())\"",
			[&check](const std::string& line) {
				if (line.compare(0, 5, "TOOLS") == 0)
					check = line;
				else
					LOG(2, "[BotTrainer] %s\n", line.c_str());
			});
		if (code != 0 || check.empty())
		{
			error = code == -2 ? "cancelled" : "the training library does not start on this PC";
			return false;
		}
		LOG(1, "[BotTrainer] installed (%s build): %s\n", gpu ? "graphics card" : "processor", check.c_str());
		FILE* f = nullptr;
		if (_wfopen_s(&f, Marker().c_str(), L"wb") == 0 && f)
		{
			fprintf(f, "[Trainer]\r\nBuild=%s\r\nCheck=%s\r\n", gpu ? "gpu" : "cpu", check.c_str());
			fclose(f);
		}
		return true;
	}

	// Writes a script carried in the DLL next to Python.
	bool WriteScript(const wchar_t* name, std::string& error)
	{
		std::string source;
		FILE* f = nullptr;
		if (!LoadEmbeddedResource(name, source) || _wfopen_s(&f, (Root() + L"\\" + name).c_str(), L"wb") != 0 || !f)
		{
			error = "a script could not be written into the training tools' folder";
			return false;
		}
		fwrite(source.data(), 1, source.size(), f);
		fclose(f);
		return true;
	}

	bool TrainNow(uint64_t steamId, int character, bool test, std::string& error, std::string& summary)
	{
		const std::wstring script = Root() + L"\\replayai_train.py";
		if (!WriteScript(L"replayai_train.py", error))
			return false;
		const std::wstring bot = BotData::BotFolder(steamId, character);
		Set(0.0f, test ? L("Training the practice brain (on four of every five replays)...") : L("Training the final brain (on every replay)..."));
		std::string tail;
		const std::wstring extra = test ? L" --holdout 5 --out " + Quote(bot + L"\\model_test.bin") : std::wstring();
		// A bot with few replays starts from its character's base model when this PC has one
		// (ReplayAI\\Base\\<character>.bin, replayai_pool.py): the trainer decides (--base-below).
		const std::wstring base = L" --base-auto " + Quote(GamePathW(L"BBCF_IM\\ReplayAI\\Base"));
		const int code = Run(Quote(PythonExe()) + L" -u " + Quote(script) + L" " + Quote(bot) + extra + base, [&](const std::string& line) {
			float fraction = 0;
			int used = 0;
			if (sscanf_s(line.c_str(), "PROGRESS %f %n", &fraction, &used) >= 1)
				Set(fraction, line.substr(used));
			else if (line.compare(0, 6, "ERROR ") == 0)
				error = line.substr(6);
			else if (line.compare(0, 5, "DONE ") == 0)
				summary = line.substr(5);
			else
			{
				LOG(1, "[BotTrainer] %s\n", line.c_str());
				tail = line;
			}
		});
		DeleteFileW((bot + L"\\model.bin.tmp").c_str());
		if (code == -2)
			error = "cancelled";
		else if (code != 0 && error.empty())
			error = "the training stopped: " + tail;
		else if (code == 0 && summary.empty() && error.empty())
			error = "the training ended without a result";
		return error.empty();
	}
}

Status GetStatus()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	if (g_status.phase == Phase_Idle)
	{
		g_status.installed = FileExists(Marker()) && FileExists(PythonExe());
		if (g_status.installed)
		{
			wchar_t build[16] = {};
			GetPrivateProfileStringW(L"Trainer", L"Build", L"cpu", build, 16, Marker().c_str());
			g_status.gpuBuild = !wcscmp(build, L"gpu");
		}
	}
	return g_status;
}

bool Busy()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_status.phase != Phase_Idle;
}

bool HasNvidiaCard()
{
	// Every graphics adapter (DXGI), not only the ones driving a screen: a laptop's NVIDIA
	// card (Optimus) or a desktop with its monitor on the processor's graphics has no display
	// of its own, so EnumDisplayDevices alone said "no NVIDIA card" on PCs where the training
	// then ran on it fine (MorphRed 2026-12-21). dxgi.dll is loaded here, not linked: nothing
	// else of the mod needs it. Asked once; the answer does not change while the game runs.
	static const bool found = []
	{
		bool nvidia = false;
		if (HMODULE dxgi = LoadLibraryW(L"dxgi.dll"))
		{
			using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
			if (auto create = reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1")))
			{
				IDXGIFactory1* factory = nullptr;
				if (SUCCEEDED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) && factory)
				{
					IDXGIAdapter1* adapter = nullptr;
					for (UINT i = 0; !nvidia && SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i)
					{
						DXGI_ADAPTER_DESC1 desc = {};
						if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == 0x10DE)   // NVIDIA's PCI vendor id
							nvidia = true;
						adapter->Release();
					}
					factory->Release();
				}
			}
			FreeLibrary(dxgi);
		}
		DISPLAY_DEVICEW device = { sizeof(device) };
		for (DWORD i = 0; !nvidia && EnumDisplayDevicesW(nullptr, i, &device, 0); ++i)
			if (wcsstr(device.DeviceString, L"NVIDIA"))
				nvidia = true;
		LOG(1, "[BotTrainer] NVIDIA graphics card: %s\n", nvidia ? "found" : "not found");
		return nvidia;
	}();
	return found;
}

uint64_t FreeDiskMb()
{
	ULARGE_INTEGER free = {};
	const std::wstring game = GamePathW(L"BBCF_IM");
	return GetDiskFreeSpaceExW(game.c_str(), &free, nullptr, nullptr) ? free.QuadPart >> 20 : 0;
}

std::wstring PlanPath(uint64_t steamId, int character)
{
	return BotData::BotFolder(steamId, character) + L"\\scorecard_plan.txt";
}

namespace
{
	// every <plan>*.picks.bin, with its size
	template <class F> void EachRouteData(const std::wstring& plan, F f)
	{
		const size_t slash = plan.find_last_of(L"\\/");
		const std::wstring folder = slash == std::wstring::npos ? std::wstring() : plan.substr(0, slash + 1);
		WIN32_FIND_DATAW d = {};
		HANDLE h = FindFirstFileW((plan + L"*.picks.bin").c_str(), &d);
		if (h == INVALID_HANDLE_VALUE)
			return;
		do
			if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
				f(folder + d.cFileName, ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow);
		while (FindNextFileW(h, &d));
		FindClose(h);
	}
}

bool RouteDataWritten(const std::wstring& plan)
{
	uint64_t total = 0;
	EachRouteData(plan, [&](const std::wstring&, uint64_t size) { total += size; });
	return total > 0;
}

void DeleteRouteData(const std::wstring& plan)
{
	std::vector<std::wstring> files;
	EachRouteData(plan, [&](const std::wstring& path, uint64_t) { files.push_back(path); });
	for (const std::wstring& path : files)
		DeleteFileW(path.c_str());
}

std::wstring EdgePlanPath(uint64_t steamId, int character)
{
	return BotData::BotFolder(steamId, character) + L"\\stepedges_plan.txt";
}

std::vector<std::wstring> RoutePlans(uint64_t steamId, int character)
{
	std::vector<std::wstring> plans;
	for (const wchar_t* name : { L"\\route_s.txt", L"\\route_o.txt", L"\\route_x1.txt", L"\\route_x2.txt" })
	{
		const std::wstring path = BotData::BotFolder(steamId, character) + name;
		if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
			plans.push_back(path);
	}
	return plans;
}

namespace
{
	// One of the scorecard's Python steps, on a thread.
	void StartScoring(uint64_t steamId, int character, Job job)
	{
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			if (g_status.phase != Phase_Idle)
				return;
			g_status.phase = Phase_Scoring;
			g_status.job = job;
			g_status.progress = 0;
			g_status.error.clear();
			g_status.message = job == Job_ScorePlan ? L("Choosing the test's moments...") : job == Job_RoutePlan ? L("Choosing the combo moments...")
				: job == Job_RouteTrain ? L("Learning which combo routes work...") : job == Job_EdgePlan ? L("Choosing the hits of its combos...")
				: job == Job_EdgeExport ? L("Working out where its combos still work...") : L("Working out the scorecard...");
			g_status.steamId = steamId;
			g_status.character = character;
		}
		g_cancel = false;
		std::thread([steamId, character, job]() {
			std::string error, tail;
			const bool routes = job == Job_RoutePlan || job == Job_RouteTrain, edges = job == Job_EdgePlan || job == Job_EdgeExport;
			if (WriteScript(L"replayai_eval.py", error) && WriteScript(L"replayai_scorecard.py", error) &&
				(!routes || (WriteScript(L"replayai_routes.py", error) && WriteScript(L"replayai_pickscore.py", error))) &&
				(!edges || WriteScript(L"replayai_stepedges.py", error)))
			{
				const std::wstring bot = BotData::BotFolder(steamId, character), plan = PlanPath(steamId, character);
				std::wstring cmd;
				if (edges)
				{
					const std::wstring edgePlan = EdgePlanPath(steamId, character);
					if (job == Job_EdgePlan)
					{
						for (const wchar_t* ext : { L"", L".keys", L".out.csv" })
							DeleteFileW((edgePlan + ext).c_str());
						cmd = Quote(PythonExe()) + L" -u " + Quote(Root() + L"\\replayai_stepedges.py") + L" plan " + Quote(bot) + L" " + Quote(edgePlan);
					}
					else
						cmd = Quote(PythonExe()) + L" -u " + Quote(Root() + L"\\replayai_stepedges.py") + L" export " + Quote(bot) + L" " + Quote(edgePlan);
				}
				else if (job == Job_RoutePlan)
				{
					// a new set of route data: none of the last one's plans or results stay
					for (const wchar_t* name : { L"\\route_s.txt", L"\\route_o.txt", L"\\route_x1.txt", L"\\route_x2.txt" })
					{
						DeleteRouteData(bot + name);
						DeleteFileW((bot + name).c_str());
					}
					cmd = Quote(PythonExe()) + L" -u " + Quote(Root() + L"\\replayai_routes.py") + L" plan " + Quote(bot) + L" " + Quote(bot + L"\\route");
				}
				else if (job == Job_RouteTrain)
				{
					cmd = Quote(PythonExe()) + L" -u " + Quote(Root() + L"\\replayai_routes.py") + L" train " + Quote(bot);
					for (const std::wstring& p : RoutePlans(steamId, character))
						cmd += L" " + Quote(p);
				}
				else
					cmd = Quote(PythonExe()) + L" -u " + Quote(Root() + L"\\replayai_scorecard.py") +
						(job == Job_ScorePlan ? L" plan " : L" score ") + Quote(bot) + L" " + Quote(plan);
				// at most 120 held-out replays (half of them when the test keeps to half B): a test of a few minutes;
				// the route data: 100, as the route models were always made
				SetEnvironmentVariableW(L"MAX_HELD", routes ? L"100" : L"120");
				const int code = Run(cmd, [&](const std::string& line) {
					LOG(1, routes ? "[BotTrainer] routes: %s\n" : edges ? "[BotTrainer] step edges: %s\n" : "[BotTrainer] scorecard: %s\n", line.c_str());
					tail = line;
				});
				if (code == -2)
					error = "cancelled";
				else if (code != 0)
					error = "the scorecard step stopped: " + tail;
			}
			Finish(error);
		}).detach();
	}
}

void ScorePlan(uint64_t steamId, int character) { StartScoring(steamId, character, Job_ScorePlan); }
void ScoreWrite(uint64_t steamId, int character) { StartScoring(steamId, character, Job_ScoreWrite); }
void RoutePlan(uint64_t steamId, int character) { StartScoring(steamId, character, Job_RoutePlan); }
void RouteTrain(uint64_t steamId, int character) { StartScoring(steamId, character, Job_RouteTrain); }
void EdgePlan(uint64_t steamId, int character) { StartScoring(steamId, character, Job_EdgePlan); }
void EdgeExport(uint64_t steamId, int character) { StartScoring(steamId, character, Job_EdgeExport); }

void Train(uint64_t steamId, int character, bool test)
{
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_status.phase != Phase_Idle)
			return;
		g_status.phase = Phase_Training;
		g_status.job = test ? Job_TrainTest : Job_TrainFull;
		g_status.progress = 0;
		g_status.error.clear();
		g_status.message = L("Starting the training...");
		g_status.steamId = steamId;
		g_status.character = character;
		g_status.lastTrainingDone = false;
	}
	g_cancel = false;
	std::thread([steamId, character, test]() {
		std::string error, summary;
		const bool ok = TrainNow(steamId, character, test, error, summary);
		if (ok)
			LOG(1, "[BotTrainer] %llu_%d%s: %s\n", (unsigned long long)steamId, character, test ? " (test network)" : "", summary.c_str());
		Finish(ok ? "" : error, ok && !test);
	}).detach();
}

void Install(bool gpu, uint64_t thenSteamId, int thenCharacter)
{
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_status.phase != Phase_Idle)
			return;
		g_status.phase = Phase_Installing;
		g_status.progress = 0;
		g_status.error.clear();
		g_status.message = L("Downloading Python...");
		g_status.gpuBuild = gpu;
		g_status.steamId = thenSteamId;
		g_status.character = thenCharacter;
		g_status.lastTrainingDone = false;
	}
	g_cancel = false;
	std::thread([gpu, thenSteamId, thenCharacter]() {
		std::string error;
		const bool ok = InstallNow(gpu, error);
		if (!ok)
			DeleteTree(Root());   // nothing half-installed stays behind
		Finish(ok ? "" : error);
		if (ok && thenSteamId != 0 && !g_cancel)
			Train(thenSteamId, thenCharacter);
	}).detach();
}

void Cancel()
{
	g_cancel = true;
	std::lock_guard<std::mutex> lock(g_mutex);
	if (g_job)
		TerminateJobObject(g_job, 1);
}

void Remove()
{
	{
		std::lock_guard<std::mutex> lock(g_mutex);
		if (g_status.phase != Phase_Idle)
			return;
		g_status.phase = Phase_Removing;
		g_status.message = L("Removing the training tools...");
		g_status.error.clear();
	}
	std::thread([]() {
		DeleteTree(Root());
		Finish("");
	}).detach();
}

bool HasModel(uint64_t steamId, int character)
{
	return FileExists(BotData::BotFolder(steamId, character) + L"\\model.bin");
}
}
