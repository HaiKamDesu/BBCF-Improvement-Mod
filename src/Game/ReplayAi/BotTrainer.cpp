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
#include <map>
#include <mutex>
#include <set>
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
	// RTX 50 series cards (Blackwell, sm_120) and newer: torch 2.6's CUDA 12.4 build has no kernels
	// for them (every CUDA call fails: "no kernel image is available", brookie 2026-12-25). The first
	// build that has them is CUDA 12.8, from torch 2.7; 2.7.1 is the closest to the measured 2.6 (its
	// Windows wheel carries CUDA itself, like 2.6's, and needs the 570+ driver every RTX 50 ships with).
	// Only those cards get it: everyone else keeps the build the bots were measured with.
	const char* const kPackagesNewGpu = "numpy torch==2.7.1";
	const char* const kIndexNewGpu = "https://download.pytorch.org/whl/cu128";
	const char* const kNewGpuTag = "+cu128";   // in torch.__version__, so in the marker's Check line
	// Rough download sizes, for the progress bar only.
	constexpr double kBytesGpu = 2700.0 * 1024 * 1024, kBytesNewGpu = 3300.0 * 1024 * 1024, kBytesCpu = 260.0 * 1024 * 1024;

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
	int Run(const std::wstring& commandLine, const std::function<void(const std::string&)>& onLine,
		const std::vector<std::wstring>& extraEnv = {})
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
		for (const std::wstring& add : extraEnv)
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
		const bool newGpu = gpu && NeedsNewGpuBuild();
		const double expected = newGpu ? kBytesNewGpu : gpu ? kBytesGpu : kBytesCpu;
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
		code = Run(Quote(PythonExe()) + L" -m pip install --no-cache-dir --no-warn-script-location --progress-bar raw " +
			utf8_to_utf16(newGpu ? kPackagesNewGpu : kPackages) + L" --index-url " + utf8_to_utf16(newGpu ? kIndexNewGpu : gpu ? kIndexGpu : kIndexCpu), onLine);
		if (code != 0)
		{
			error = code == -2 ? "cancelled" : "the training library could not be installed: " + tail;
			return false;
		}
		Set(0.98f, L("Checking the training tools..."));
		// The library starts, and with the graphics card build, the card really runs it: which card,
		// its compute capability, the generations the build has code for, and a matrix product on it.
		// A card the build cannot drive is said here, once, and every training then runs on the
		// processor without trying it (CardCheck in the marker).
		const std::wstring checkScript = Root() + L"\\toolcheck.py";
		{
			FILE* f = nullptr;
			if (_wfopen_s(&f, checkScript.c_str(), L"wb") != 0 || !f)
			{
				error = "could not write into the training tools' folder";
				return false;
			}
			fputs("import os, numpy, torch\n"
				"print('TOOLS', torch.__version__, torch.cuda.is_available(), flush=True)\n"
				"if torch.version.cuda:\n"
				"    try:\n"
				"        if not torch.cuda.is_available():\n"
				"            raise RuntimeError('no usable NVIDIA graphics card or driver was found')\n"
				"        print('CARD %s | %d.%d | %s' % ((torch.cuda.get_device_name(0),) + torch.cuda.get_device_capability(0) + (' '.join(torch.cuda.get_arch_list()),)), flush=True)\n"
				"        if os.environ.get('BBCF_TRAINER_TEST_GPU_FAIL'):\n"
				"            raise RuntimeError('CUDA error: forced by BBCF_TRAINER_TEST_GPU_FAIL')\n"
				"        a = torch.ones(256, 256, device='cuda')\n"
				"        (a @ a).sum().item(); torch.cuda.synchronize()\n"
				"        print('CARDOK', flush=True)\n"
				"    except Exception as e:\n"
				"        print('CARDFAIL ' + (' '.join(str(e).split(chr(10))[0].split()) or type(e).__name__), flush=True)\n", f);
			fclose(f);
		}
		std::string check, cardCheck;
		code = Run(Quote(PythonExe()) + L" " + Quote(checkScript),
			[&check, &cardCheck](const std::string& line) {
				if (line.compare(0, 5, "TOOLS") == 0)
					check = line;
				else if (line == "CARDOK")
					cardCheck = "ok";
				else if (line.compare(0, 9, "CARDFAIL ") == 0)
					cardCheck = line.substr(9);
				else if (line.compare(0, 5, "CARD ") == 0)
				{
					LOG(1, "[BotTrainer] %s\n", line.c_str());
				}
				else
				{
					LOG(2, "[BotTrainer] %s\n", line.c_str());
				}
			});
		DeleteFileW(checkScript.c_str());
		if (code != 0 || check.empty())
		{
			error = code == -2 ? "cancelled" : "the training library does not start on this PC";
			return false;
		}
		if (gpu && cardCheck.empty())
			cardCheck = "the graphics card check gave no answer";
		LOG(1, "[BotTrainer] installed (%s build): %s%s%s\n", newGpu ? "graphics card, CUDA 12.8" : gpu ? "graphics card" : "processor", check.c_str(),
			gpu ? ", card check: " : "", gpu ? cardCheck.c_str() : "");
		FILE* f = nullptr;
		if (_wfopen_s(&f, Marker().c_str(), L"wb") == 0 && f)
		{
			fprintf(f, "[Trainer]\r\nBuild=%s\r\nCheck=%s\r\n", gpu ? "gpu" : "cpu", check.c_str());
			if (gpu)
				fprintf(f, "CardCheck=%s\r\n", cardCheck.c_str());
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
		std::vector<std::string> tail;   // the output that is not the protocol's, for the error text
		const std::wstring extra = test ? L" --holdout 5 --out " + Quote(bot + L"\\model_test.bin") : std::wstring();
		// A bot with few replays starts from its character's base model when this PC has one
		// (ReplayAI\\Base\\<character>.bin, replayai_pool.py): the trainer decides (--base-below).
		const std::wstring base = L" --base-auto " + Quote(GamePathW(L"BBCF_IM\\ReplayAI\\Base"));
		// Decided before it starts: the processor when the player asked for it after a graphics card
		// error, when the install's card check failed, or when the card is one no build can drive
		// (the graphics card build was installed anyway: tools copied from another PC, or chosen by
		// hand). The script then does not try the card at all (BBCF_TRAIN_ON_CPU).
		std::string processorWhy;
		{
			const CardInfo card = GetCardInfo();
			std::string cardProblem;
			bool gpuBuild;
			{
				std::lock_guard<std::mutex> lock(g_mutex);
				cardProblem = g_status.cardProblem;
				gpuBuild = g_status.gpuBuild;
			}
			if (gpuBuild)
			{
				if (UsesProcessor())
					processorWhy = L("you chose it after a graphics card error");
				else if (!cardProblem.empty())
					processorWhy = L("the graphics card failed the tools' check: ") + cardProblem;
				else if (card.verdict == Card_TooOld || card.verdict == Card_TooNew)
					processorWhy = FormatText(L("%s is not supported by the training tools").c_str(), card.name.c_str());
			}
		}
		std::vector<std::wstring> env;
		if (!processorWhy.empty())
		{
			LOG(1, "[BotTrainer] training on the processor: %s\n", processorWhy.c_str());
			env.push_back(L"BBCF_TRAIN_ON_CPU=1");
			std::lock_guard<std::mutex> lock(g_mutex);
			g_status.processorWhy = processorWhy;
		}
		const int code = Run(Quote(PythonExe()) + L" -u " + Quote(script) + L" " + Quote(bot) + extra + base, [&](const std::string& line) {
			float fraction = 0;
			int used = 0;
			if (sscanf_s(line.c_str(), "PROGRESS %f %n", &fraction, &used) >= 1)
				Set(fraction, line.substr(used));
			else if (line.compare(0, 6, "ERROR ") == 0)
				error = line.substr(6);
			else if (line.compare(0, 5, "DONE ") == 0)
				summary = line.substr(5);
			else if (line.compare(0, 7, "RESUME ") == 0)
			{
				// the script found a save point of this same training (closed or crashed part way)
				int done = 0, epochs = 0;
				if (sscanf_s(line.c_str() + 7, "%d %d", &done, &epochs) == 2)
				{
					LOG(1, "[BotTrainer] resuming training at epoch %d of %d (%d done before it stopped)\n", done + 1, epochs, done);
					std::lock_guard<std::mutex> lock(g_mutex);
					g_status.resumedEpochs = done;
				}
			}
			else if (line.compare(0, 8, "GPUFAIL ") == 0)
			{
				// the script's startup check: the card did not work, it trains on the processor
				LOG(1, "[BotTrainer] graphics card not usable, training on the processor: %s\n", line.c_str() + 8);
				std::lock_guard<std::mutex> lock(g_mutex);
				g_status.gpuFallback = line.substr(8);
			}
			else
			{
				LOG(1, "[BotTrainer] %s\n", line.c_str());
				tail.push_back(line);
				if (tail.size() > 60)
					tail.erase(tail.begin());
			}
		}, env);
		DeleteFileW((bot + L"\\model.bin.tmp").c_str());
		if (code == -2)
			error = "cancelled";
		else if (code != 0 && error.empty())
			error = "the training stopped: " + PythonErrorLine(tail);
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
		g_status.outdated = false;
		if (g_status.installed)
		{
			wchar_t build[16] = {};
			GetPrivateProfileStringW(L"Trainer", L"Build", L"cpu", build, 16, Marker().c_str());
			g_status.gpuBuild = !wcscmp(build, L"gpu");
			g_status.cardProblem.clear();
			if (g_status.gpuBuild)
			{
				// the install's own check of the card ("ok", or the error it hit; tools installed before 9.1 have none)
				wchar_t card[512] = {};
				GetPrivateProfileStringW(L"Trainer", L"CardCheck", L"", card, 512, Marker().c_str());
				if (card[0] && wcscmp(card, L"ok") != 0)
					g_status.cardProblem = utf16_to_utf8(card);
			}
			// A graphics card build from before RTX 50 cards got their own (9.0.1 and older): torch
			// 2.6 + CUDA 12.4 on a card it has no code for. The tools count as not installed, so
			// every way into training (the bot's build, Train, the tools window) offers the download
			// again, saying why; the download replaces them. Asked here, not at install time, so it
			// also catches tools copied over from another PC.
			if (g_status.gpuBuild && NeedsNewGpuBuild())
			{
				wchar_t check[128] = {};
				GetPrivateProfileStringW(L"Trainer", L"Check", L"", check, 128, Marker().c_str());
				if (!wcsstr(check, utf8_to_utf16(kNewGpuTag).c_str()))
				{
					g_status.outdated = true;
					g_status.installed = false;
				}
			}
		}
	}
	return g_status;
}

bool Busy()
{
	std::lock_guard<std::mutex> lock(g_mutex);
	return g_status.phase != Phase_Idle;
}

namespace
{
	struct GpuInfo
	{
		bool nvidia = false;
		bool newGpu = false;   // RTX 50 series (Blackwell) or newer
		// the first NVIDIA adapter DXGI listed: what the card check falls back to without nvidia-smi
		std::string name;
		UINT deviceId = 0;
		std::string driver;    // from its user-mode driver version: 32.0.16.1062 -> "610.62"
	};

	// NVIDIA chips newer than the CUDA 12.4 build knows. NVIDIA numbers its PCI device ids by chip
	// generation: Ada (RTX 40, sm_89) ends at 0x28xx (AD107), Hopper is 0x23xx; Blackwell starts at
	// 0x29xx (B200 0x2901, sm_100) and the RTX 50 series is 0x2Bxx-0x2Fxx (5090 0x2B85, 5080 0x2C02,
	// 5070 0x2F04, 5060 0x2D05, laptops 0x2C58-0x2DB9; sm_120). The name is a second check for an id
	// this table has not seen.
	bool IsNewGpu(UINT deviceId, const wchar_t* name)
	{
		if (deviceId >= 0x2900)
			return true;
		for (const wchar_t* series : { L"RTX 50", L"Blackwell" })
			if (wcsstr(name, series))
				return true;
		return false;
	}

	// Every graphics adapter (DXGI), not only the ones driving a screen: a laptop's NVIDIA
	// card (Optimus) or a desktop with its monitor on the processor's graphics has no display
	// of its own, so EnumDisplayDevices alone said "no NVIDIA card" on PCs where the training
	// then ran on it fine (MorphRed 2026-12-21). dxgi.dll is loaded here, not linked: nothing
	// else of the mod needs it. Asked once; the answer does not change while the game runs.
	const GpuInfo& Gpu()
	{
		static const GpuInfo info = []
		{
			GpuInfo found;
			if (HMODULE dxgi = LoadLibraryW(L"dxgi.dll"))
			{
				using CreateFactory = HRESULT(WINAPI*)(REFIID, void**);
				if (auto create = reinterpret_cast<CreateFactory>(GetProcAddress(dxgi, "CreateDXGIFactory1")))
				{
					IDXGIFactory1* factory = nullptr;
					if (SUCCEEDED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) && factory)
					{
						IDXGIAdapter1* adapter = nullptr;
						for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i)
						{
							DXGI_ADAPTER_DESC1 desc = {};
							if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == 0x10DE)   // NVIDIA's PCI vendor id
							{
								if (!found.nvidia)
								{
									found.name = utf16_to_utf8(desc.Description);
									found.deviceId = desc.DeviceId;
									// The driver's user-mode version (only answered for this interface). Its last
									// five digits are NVIDIA's driver number: 32.0.16.1062 -> 61062 -> 610.62.
									LARGE_INTEGER umd = {};
									if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)))
									{
										const unsigned number = (HIWORD(umd.LowPart) % 10) * 10000 + LOWORD(umd.LowPart);
										char text[16];
										sprintf_s(text, "%u.%02u", number / 100, number % 100);
										found.driver = text;
									}
								}
								found.nvidia = true;
								const bool isNew = IsNewGpu(desc.DeviceId, desc.Description);
								found.newGpu |= isNew;
								LOG(1, "[BotTrainer] NVIDIA adapter: %s (device 0x%04X)%s\n", utf16_to_utf8(desc.Description).c_str(),
									desc.DeviceId, isNew ? ": RTX 50 or newer, CUDA 12.8 build" : "");
							}
							adapter->Release();
						}
						factory->Release();
					}
				}
				FreeLibrary(dxgi);
			}
			DISPLAY_DEVICEW device = { sizeof(device) };
			for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &device, 0); ++i)
				if (wcsstr(device.DeviceString, L"NVIDIA"))
				{
					found.nvidia = true;
					found.newGpu |= IsNewGpu(0, device.DeviceString);
				}
			LOG(1, "[BotTrainer] NVIDIA graphics card: %s\n", found.nvidia ? (found.newGpu ? "found (RTX 50 or newer)" : "found") : "not found");
			return found;
		}();
		return info;
	}
}

bool HasNvidiaCard()
{
	return Gpu().nvidia;
}

bool NeedsNewGpuBuild()
{
	const CardInfo card = GetCardInfo();
	if (card.ccMajor > 0)
		return card.ccMajor >= 10;   // Blackwell: 10.x (B200), 12.x (RTX 50)
	return Gpu().newGpu;
}

namespace
{
	std::mutex g_cardMutex;
	CardInfo g_card;
	std::atomic<bool> g_cardStarted{ false };
	std::atomic<bool> g_useProcessor{ false };

	// The oldest driver for CUDA 12 (12.0's minimum with minor version compatibility on Windows): both
	// torch builds run on it. RTX 50 cards only exist with 570+ drivers.
	constexpr double kMinDriver = 528.33;

	// Runs a short hidden program and keeps its output (nvidia-smi). Not Run(): that one is the
	// trainer's (its job is what Cancel stops) and may be busy with a training.
	bool Capture(const std::wstring& exe, const std::wstring& args, std::string& out, DWORD timeoutMs)
	{
		out.clear();
		if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES)
			return false;
		SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
		HANDLE readEnd = nullptr, writeEnd = nullptr;
		if (!CreatePipe(&readEnd, &writeEnd, &sa, 1 << 16))
			return false;
		SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
		STARTUPINFOEXW si = {};
		si.StartupInfo.cb = sizeof(si);
		si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
		si.StartupInfo.hStdOutput = writeEnd;
		si.StartupInfo.hStdError = writeEnd;
		// only the pipe is inherited (see Run)
		SIZE_T attrSize = 0;
		InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
		std::vector<char> attrBuffer(attrSize);
		LPPROC_THREAD_ATTRIBUTE_LIST attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuffer.data());
		HANDLE inherit[1] = { writeEnd };
		const bool listed = attrSize && InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize)
			&& UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), nullptr, nullptr);
		if (listed)
			si.lpAttributeList = attrs;
		std::wstring line = L"\"" + exe + L"\" " + args;
		std::vector<wchar_t> cmd(line.begin(), line.end());
		cmd.push_back(0);
		PROCESS_INFORMATION pi = {};
		const BOOL started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
			CREATE_NO_WINDOW | (listed ? EXTENDED_STARTUPINFO_PRESENT : 0), nullptr, nullptr, &si.StartupInfo, &pi);
		if (listed)
			DeleteProcThreadAttributeList(attrs);
		CloseHandle(writeEnd);
		if (!started)
		{
			CloseHandle(readEnd);
			return false;
		}
		// nvidia-smi writes a few hundred bytes and exits: read until it closes the pipe, then wait
		char buffer[1024];
		DWORD got = 0;
		const ULONGLONG until = GetTickCount64() + timeoutMs;
		for (;;)
		{
			DWORD avail = 0;
			if (!PeekNamedPipe(readEnd, nullptr, 0, nullptr, &avail, nullptr))
				break;   // closed: it is done
			if (avail)
			{
				if (!ReadFile(readEnd, buffer, (std::min)(avail, (DWORD)sizeof(buffer)), &got, nullptr) || !got)
					break;
				if (out.size() < 16384)
					out.append(buffer, got);
			}
			else if (WaitForSingleObject(pi.hProcess, 20) == WAIT_OBJECT_0)
			{
				while (PeekNamedPipe(readEnd, nullptr, 0, nullptr, &avail, nullptr) && avail &&
					ReadFile(readEnd, buffer, (std::min)(avail, (DWORD)sizeof(buffer)), &got, nullptr) && got)
					out.append(buffer, got);
				break;
			}
			if (GetTickCount64() > until)
			{
				TerminateProcess(pi.hProcess, 1);
				break;
			}
		}
		DWORD code = 1;
		WaitForSingleObject(pi.hProcess, 1000);
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
		CloseHandle(readEnd);
		return code == 0;
	}

	std::string Trim(const std::string& s)
	{
		const size_t a = s.find_first_not_of(" \t\r\n");
		return a == std::string::npos ? std::string() : s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
	}

	// nvidia-smi ships with every NVIDIA driver: System32 since 2019, NVSMI before. The game is a
	// 32-bit process, so System32 is reached through Sysnative.
	bool AskNvidiaSmi(CardInfo& card)
	{
		wchar_t windows[MAX_PATH] = {};
		GetSystemWindowsDirectoryW(windows, MAX_PATH);
		wchar_t programs[MAX_PATH] = {};
		GetEnvironmentVariableW(L"ProgramW6432", programs, MAX_PATH);
		const std::wstring paths[] = { std::wstring(windows) + L"\\Sysnative\\nvidia-smi.exe", std::wstring(windows) + L"\\System32\\nvidia-smi.exe",
			std::wstring(programs[0] ? programs : L"C:\\Program Files") + L"\\NVIDIA Corporation\\NVSMI\\nvidia-smi.exe" };
		for (const std::wstring& exe : paths)
		{
			std::string out;
			bool withCc = true;
			// compute_cap is a query field since the 510 drivers (2022); older ones answer without it
			if (!Capture(exe, L"--query-gpu=name,compute_cap,driver_version --format=csv,noheader,nounits", out, 8000))
			{
				withCc = false;
				if (!Capture(exe, L"--query-gpu=name,driver_version --format=csv,noheader,nounits", out, 8000))
				{
					if (!out.empty())
						LOG(1, "[BotTrainer] nvidia-smi (%s): %s\n", utf16_to_utf8(exe).c_str(), Trim(out).c_str());
					continue;
				}
			}
			// one line per card, in PCI order: the first one is the card CUDA calls device 0 on nearly
			// every PC with one NVIDIA card (the rest are rare enough to say the first one's name)
			const std::string first = Trim(out.substr(0, out.find('\n')));
			std::vector<std::string> fields;
			for (size_t a = 0;;)
			{
				const size_t comma = first.find(',', a);
				fields.push_back(Trim(first.substr(a, comma == std::string::npos ? std::string::npos : comma - a)));
				if (comma == std::string::npos)
					break;
				a = comma + 1;
			}
			if (fields.size() < (withCc ? 3u : 2u) || fields[0].empty())
				continue;
			card.name = fields[0];
			if (withCc)
				sscanf_s(fields[1].c_str(), "%d.%d", &card.ccMajor, &card.ccMinor);
			card.driver = fields[withCc ? 2 : 1];
			LOG(1, "[BotTrainer] nvidia-smi: %s\n", first.c_str());
			return true;
		}
		return false;
	}

	CardVerdict Judge(const CardInfo& card, UINT deviceId, bool newByName)
	{
		if (card.name.empty())
			return Card_None;
		CardVerdict v;
		if (card.ccMajor > 0)
			v = card.ccMajor < 5 ? Card_TooOld : card.ccMajor <= 9 ? Card_Ok : card.ccMajor <= 12 ? Card_OkNew : Card_TooNew;
		// Without the compute capability, from the PCI device id (numbered by chip generation): Maxwell
		// starts at 0x1340 (GM108), everything under it is Kepler or older.
		else if (deviceId && deviceId < 0x1340)
			v = Card_TooOld;
		else if (newByName)
			v = Card_OkNew;
		else
			v = Card_Unknown;
		double driver = 0;
		if ((v == Card_Ok || v == Card_OkNew || v == Card_Unknown) && sscanf_s(card.driver.c_str(), "%lf", &driver) == 1 && driver > 0 && driver < kMinDriver)
			v = Card_DriverOld;
		return v;
	}

	void CheckCard()
	{
		CardInfo card;
		const GpuInfo& gpu = Gpu();
		bool asked = false;
#ifdef BBCF_DEV_TOOLS
		// Dev: BBCF_TRAINER_TEST_CARD="<name>|<compute capability>|<driver>" stands in for this PC's card
		// ("none": no NVIDIA card), for testing what every kind of card is told.
		wchar_t test[256] = {};
		if (GetEnvironmentVariableW(L"BBCF_TRAINER_TEST_CARD", test, 256))
		{
			const std::string t = utf16_to_utf8(test);
			if (t != "none")
			{
				const size_t a = t.find('|'), b = a == std::string::npos ? a : t.find('|', a + 1);
				card.name = t.substr(0, a);
				if (a != std::string::npos)
					sscanf_s(t.c_str() + a + 1, "%d.%d", &card.ccMajor, &card.ccMinor);
				if (b != std::string::npos)
					card.driver = t.substr(b + 1);
			}
			card.verdict = Judge(card, 0, false);
			LOG(1, "[BotTrainer] graphics card (BBCF_TRAINER_TEST_CARD): %s\n", t.c_str());
			asked = true;
		}
#endif
		if (!asked)
		{
			if (gpu.nvidia && !AskNvidiaSmi(card))
			{
				card.name = gpu.name.empty() ? "NVIDIA graphics card" : gpu.name;
				card.driver = gpu.driver;
				LOG(1, "[BotTrainer] nvidia-smi did not answer: judging %s by its device id\n", card.name.c_str());
			}
			if (card.driver.empty())
				card.driver = gpu.driver;
			card.verdict = gpu.nvidia || !card.name.empty() ? Judge(card, gpu.deviceId, gpu.newGpu) : Card_None;
		}
		static const char* const names[] = { "checking", "no NVIDIA card", "trains (CUDA 12.4 build)", "trains (CUDA 12.8 build)",
			"too old for the training tools", "too new for the training tools", "driver too old", "not known (the card is tried)" };
		LOG(1, "[BotTrainer] graphics card: %s, compute capability %d.%d, driver %s: %s\n", card.name.empty() ? "none" : card.name.c_str(),
			card.ccMajor, card.ccMinor, card.driver.empty() ? "?" : card.driver.c_str(), names[card.verdict]);
		std::lock_guard<std::mutex> lock(g_cardMutex);
		g_card = card;
	}
}

CardInfo GetCardInfo()
{
	if (!g_cardStarted.exchange(true))
		std::thread(CheckCard).detach();
	std::lock_guard<std::mutex> lock(g_cardMutex);
	return g_card;
}

bool CardTrains()
{
	const CardVerdict v = GetCardInfo().verdict;
	if (v == Card_Checking)
		return HasNvidiaCard();
	return v == Card_Ok || v == Card_OkNew || v == Card_Unknown;
}

void SetUseProcessor(bool on)
{
	if (g_useProcessor.exchange(on) != on)
		LOG(1, "[BotTrainer] trainings this session: %s\n", on ? "on the processor (asked for)" : "on the graphics card when it trains");
}

bool UsesProcessor()
{
	return g_useProcessor;
}

std::string CardLine(bool& good)
{
	const CardInfo card = GetCardInfo();
	const Status st = GetStatus();
	good = false;
	const std::string name = card.name;
	switch (card.verdict)
	{
	case Card_Checking:
		return L("Graphics card: checking...");
	case Card_None:
		return L("Graphics card: no NVIDIA card found - training uses the processor (slower).");
	case Card_TooOld:
		return FormatText(L("Graphics card: %s - not supported by the training tools, training uses the processor (slower). It is too old for them: they need a GeForce GTX 750, GTX 900 series or newer.").c_str(), name.c_str());
	case Card_TooNew:
		return FormatText(L("Graphics card: %s - not supported by the training tools, training uses the processor (slower). It is newer than they know: tell us on Discord.").c_str(), name.c_str());
	case Card_DriverOld:
		return FormatText(L("Graphics card: %s - its driver (%s) is too old for the training tools. Update it (528.33 or newer) to train on the card; until then training uses the processor (slower).").c_str(),
			name.c_str(), card.driver.c_str());
	default:
		break;
	}
	if (st.installed && !st.gpuBuild)
		return FormatText(L("Graphics card: %s - not used: the processor-only tools are installed.").c_str(), name.c_str());
	if (st.installed && !st.cardProblem.empty())
		return FormatText(L("Graphics card: %s - did not work with the training tools (%s), training uses the processor (slower).").c_str(), name.c_str(), st.cardProblem.c_str());
	if (UsesProcessor())
		return FormatText(L("Graphics card: %s - not used this session: you chose to train on the processor.").c_str(), name.c_str());
	good = true;
	if (card.verdict == Card_Unknown)
		return FormatText(L("Graphics card: %s - used for training (each training checks it first and uses the processor if it does not work).").c_str(), name.c_str());
	return FormatText(L("Graphics card: %s - used for training.").c_str(), name.c_str());
}

std::string CudaAdvice(CudaFailure failure)
{
	switch (failure)
	{
	case Cuda_NoKernel:
		return L("The training tools have no code for this graphics card (it is too old or too new for them). Train on the processor instead: slower, but it always works.");
	case Cuda_OutOfMemory:
		return L("The graphics card ran out of its own memory. Close other programs that use it (browsers, recording, other games) and try again, or train on the processor instead.");
	case Cuda_Driver:
		return L("The graphics card driver is missing or too old for the training tools. Update it (528.33 or newer) and try again, or train on the processor instead.");
	case Cuda_Other:
		return L("The graphics card stopped with an error. Try again; if it happens again, train on the processor instead (slower, but it always works). Updating the graphics card driver can also help.");
	default:
		return std::string();
	}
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
	// Every file of the folder whose name starts with `prefix` (a full path) and ends with `suffix`.
	template <class F> void EachFile(const std::wstring& prefix, const wchar_t* suffix, F f)
	{
		const size_t slash = prefix.find_last_of(L"\\/");
		const std::wstring folder = slash == std::wstring::npos ? std::wstring() : prefix.substr(0, slash + 1);
		WIN32_FIND_DATAW d = {};
		HANDLE h = FindFirstFileW((prefix + L"*" + suffix).c_str(), &d);
		if (h == INVALID_HANDLE_VALUE)
			return;
		std::vector<std::pair<std::wstring, uint64_t>> found;   // (listed first: f may delete them)
		do
			if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
				found.emplace_back(folder + d.cFileName, ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow);
		while (FindNextFileW(h, &d));
		FindClose(h);
		for (const auto& file : found)
			f(file.first, file.second);
	}

	// every <plan>*.picks.bin, with its size (the plan's own, one per hidden copy of the game, and
	// those of what was left of it after a stop: <plan>.r<n>, RoutePlanToPlay)
	template <class F> void EachRouteData(const std::wstring& plan, F f)
	{
		EachFile(plan, L".picks.bin", f);
	}

	const wchar_t* const kRoutePlanNames[] = { L"\\route_s.txt", L"\\route_o.txt", L"\\route_x1.txt", L"\\route_x2.txt" };

	std::wstring RouteResumeFile(const std::wstring& bot) { return bot + L"\\route_resume.ini"; }
	std::wstring RouteResumeFileOf(const std::wstring& plan)
	{
		const size_t slash = plan.find_last_of(L"\\/");
		return RouteResumeFile(slash == std::wstring::npos ? std::wstring() : plan.substr(0, slash));
	}
	std::wstring PlanKey(const std::wstring& plan)
	{
		const size_t slash = plan.find_last_of(L"\\/");
		return L"Done_" + (slash == std::wstring::npos ? plan : plan.substr(slash + 1));
	}

	std::string ReadAll(const std::wstring& path, bool* exists = nullptr)
	{
		std::string out;
		FILE* f = nullptr;
		if (exists)
			*exists = false;
		if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
			return out;
		if (exists)
			*exists = true;
		char buf[65536];
		size_t n;
		while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
			out.append(buf, n);
		fclose(f);
		return out;
	}

	// "<size> <write time>" of a file, "-" when there is none.
	std::wstring FileStamp(const std::wstring& path)
	{
		WIN32_FILE_ATTRIBUTE_DATA a = {};
		if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a))
			return L"-";
		wchar_t buf[64];
		_snwprintf_s(buf, _TRUNCATE, L"%llu %llu", ((unsigned long long)a.nFileSizeHigh << 32) | a.nFileSizeLow,
			((unsigned long long)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime);
		return buf;
	}

	// What route data is made from besides its plans: the network it plays (model_test.bin) and its
	// recordings, the other player's bot that route_o.txt plays against, and this DLL (the exam's own
	// code). Route data from a stopped step is kept only while all of it is the same.
	std::wstring RouteInputs(const std::wstring& bot)
	{
		std::wstring out;
		for (const wchar_t* name : { L"model_test.bin", L"frames.bin" })
			out += std::wstring(name) + L" " + FileStamp(bot + L"\\" + name) + L"; ";
		const std::string o = ReadAll(bot + L"\\route_o.txt");
		const size_t at = o.find("\nopp ");
		unsigned long long oppSteam = 0;
		int oppChar = -1;
		if (at != std::string::npos && sscanf_s(o.c_str() + at + 5, "%llu %d", &oppSteam, &oppChar) == 2)
		{
			const std::wstring opp = BotData::BotFolder(oppSteam, oppChar);
			for (const wchar_t* name : { L"model.bin", L"model_test.bin", L"frames.bin" })
				out += L"opp " + std::wstring(name) + L" " + FileStamp(opp + L"\\" + name) + L"; ";
		}
		HMODULE self = nullptr;
		wchar_t dll[MAX_PATH] = {};
		if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(&RouteInputs), &self) && GetModuleFileNameW(self, dll, MAX_PATH))
			out += L"dll " + FileStamp(dll);
		return out;
	}

	// RoutePlan wrote the plans as route_next_*.txt. The same plans as the bot's route_*.txt, from the
	// same inputs (RouteInputs), with a route step that stopped half way: its route data is kept and the
	// step goes on where it stopped (BotPipeline, RoutePlanToPlay). Anything else: the old plans and all
	// their data go, the new plans take their names, and the step starts from the beginning.
	void AdoptRoutePlans(const std::wstring& bot)
	{
		const std::wstring resume = RouteResumeFile(bot);
		wchar_t stored[2048] = {};
		GetPrivateProfileStringW(L"Routes", L"Inputs", L"", stored, 2048, resume.c_str());
		bool same = stored[0] != 0;
		const char* why = same ? nullptr : "no route step was stopped half way";
		for (const wchar_t* name : kRoutePlanNames)
		{
			const std::wstring plan = bot + name, next = bot + L"\\route_next_" + (name + 7);
			bool hasOld = false, hasNew = false;
			const std::string a = ReadAll(plan, &hasOld), b = ReadAll(next, &hasNew);
			if (same && (hasOld != hasNew || a != b))
			{
				same = false;
				why = "its plans changed (its replays or the plan's settings)";
			}
		}
		const std::wstring inputs = RouteInputs(bot);
		if (same && inputs != stored)
		{
			same = false;
			why = "its network, its recordings, the other bot or the mod changed";
			LOG(1, "[BotTrainer] routes: inputs were \"%s\", now \"%s\"\n", utf16_to_utf8(stored).c_str(), utf16_to_utf8(inputs).c_str());
		}
		if (same)
		{
			for (const wchar_t* name : kRoutePlanNames)
				DeleteFileW((bot + L"\\route_next_" + (name + 7)).c_str());
			LOG(1, "[BotTrainer] routes: same plans and inputs as the route step that stopped: its route data is kept\n");
			return;
		}
		bool hadData = false;
		for (const wchar_t* name : kRoutePlanNames)
		{
			const std::wstring plan = bot + name;
			hadData = hadData || RouteDataWritten(plan);
			DeleteRouteData(plan);
			DeleteFileW(plan.c_str());
			MoveFileW((bot + L"\\route_next_" + (name + 7)).c_str(), plan.c_str());
		}
		DeleteFileW(resume.c_str());
		WritePrivateProfileStringW(L"Routes", L"Inputs", inputs.c_str(), resume.c_str());
		LOG(1, "[BotTrainer] routes: starting from the first plan (%s)%s\n", why, hadData ? ": the old route data is deleted" : "");
	}

	// LoadPlan's lines (16 KB pieces, as it reads them), and which are replay plays: their place
	// in the plan (-1 = not one) and the place they stand for ("@<n>", else the same).
	struct PlanLines
	{
		std::vector<std::string> lines;
		std::vector<int> job, index;
		int jobs = 0;
	};
	bool ReadPlanLines(const std::wstring& path, PlanLines& out)
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f)
			return false;
		static char line[16384];
		bool header = false;
		while (fgets(line, sizeof(line), f))
		{
			out.lines.push_back(line);
			out.job.push_back(-1);
			out.index.push_back(-1);
			char first[512] = {};
			int used = 0;
			if (sscanf_s(line, "%511s%n", first, (unsigned)sizeof(first), &used) != 1)
				continue;
			if (!header)
			{
				header = !strcmp(first, "eval");
				if (!header)
					break;
				continue;
			}
			bool notJob = false;
			for (const char* word : { "seatside", "seat", "opp", "envaxis", "envvar", "set" })
				notJob = notJob || !strcmp(first, word);
			if (notJob)
				continue;
			int index = -1;
			const char* rest = line + used;
			if (first[0] == '@' && first[1])
			{
				index = atoi(first + 1);
				if (sscanf_s(rest, "%511s%n", first, (unsigned)sizeof(first), &used) != 1)
					continue;
				rest += used;
			}
			// a replay play has at least one window (round:frame[:kind])
			bool window = false;
			char token[512];
			while (!window && sscanf_s(rest, "%511s%n", token, (unsigned)sizeof(token), &used) == 1)
			{
				int round = 0, frame = 0;
				window = sscanf_s(token, "%d:%d", &round, &frame) >= 2;
				rest += used;
			}
			if (!window)
				continue;
			out.job.back() = out.jobs;
			out.index.back() = index >= 0 ? index : out.jobs;
			++out.jobs;
		}
		fclose(f);
		return header;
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
	auto erase = [](const std::wstring& path, uint64_t) { DeleteFileW(path.c_str()); };
	EachRouteData(plan, erase);
	EachFile(plan, L".picks.jobs", erase);
	EachFile(plan + L".r", L"", erase);   // what was left of it after a stop, and its logs
	// the exam log of the plan (route data is the branch log only), its commit lines and the progress marker a copy
	// stopped in the middle leaves (BotEval)
	for (const wchar_t* suffix : { L".out.csv", L".commit", L".done" })
		DeleteFileW((plan + suffix).c_str());
}

bool RoutePlanFinished(const std::wstring& plan)
{
	return GetPrivateProfileIntW(L"Routes", PlanKey(plan).c_str(), 0, RouteResumeFileOf(plan).c_str()) != 0;
}

void MarkRoutePlanFinished(const std::wstring& plan)
{
	WritePrivateProfileStringW(L"Routes", PlanKey(plan).c_str(), L"1", RouteResumeFileOf(plan).c_str());
}

std::wstring RoutePlanToPlay(const std::wstring& plan, int& done, int& total)
{
	done = total = 0;
	PlanLines lines;
	if (!ReadPlanLines(plan, lines))
	{
		DeleteRouteData(plan);
		return plan;
	}
	total = lines.jobs;
	// The replays played to their end: every <log>.picks.jobs line ("<job> <bytes>", BotEval::EndReplay)
	// says its branch log was whole up to <bytes>. What a log holds past its last line is a replay
	// cut short: cut off. A log without its list is from before lists were kept: gone.
	std::vector<bool> finished(total, false);
	std::vector<int> place(total, -1);
	std::map<int, int> byIndex;
	for (int i = 0; i < (int)lines.lines.size(); ++i)
		if (lines.job[i] >= 0)
			byIndex[lines.index[i]] = lines.job[i];
	std::set<std::wstring> listed;
	EachFile(plan, L".picks.jobs", [&](const std::wstring& path, uint64_t) {
		const std::wstring data = path.substr(0, path.size() - 5) + L".bin";   // .picks.jobs -> .picks.bin
		std::vector<int> jobs;
		long long bytes = 0;
		FILE* f = nullptr;
		if (_wfopen_s(&f, path.c_str(), L"rb") == 0 && f)
		{
			int job = -1;
			long long at = 0;
			char line[128];
			while (fgets(line, sizeof(line), f))
				if (sscanf_s(line, "%d %lld", &job, &at) == 2 && strchr(line, '\n'))
				{
					jobs.push_back(job);
					bytes = at;
				}
			fclose(f);
		}
		WIN32_FILE_ATTRIBUTE_DATA a = {};
		const long long size = GetFileAttributesExW(data.c_str(), GetFileExInfoStandard, &a)
			? (long long)(((unsigned long long)a.nFileSizeHigh << 32) | a.nFileSizeLow) : -1;
		if (jobs.empty() || size < bytes)
		{
			DeleteFileW(path.c_str());
			DeleteFileW(data.c_str());
			return;
		}
		if (size > bytes)
		{
			HANDLE h = CreateFileW(data.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
			LARGE_INTEGER to;
			to.QuadPart = bytes;
			const bool cut = h != INVALID_HANDLE_VALUE && SetFilePointerEx(h, to, nullptr, FILE_BEGIN) && SetEndOfFile(h);
			if (h != INVALID_HANDLE_VALUE)
				CloseHandle(h);
			if (!cut)
			{
				DeleteFileW(path.c_str());
				DeleteFileW(data.c_str());
				return;
			}
			LOG(1, "[BotTrainer] routes: %lld bytes of a replay cut short dropped from %s\n", size - bytes, utf16_to_utf8(data).c_str());
		}
		listed.insert(data);
		for (int job : jobs)
		{
			const auto it = byIndex.find(job);
			if (it != byIndex.end())
				finished[it->second] = true;
		}
	});
	EachRouteData(plan, [&](const std::wstring& path, uint64_t) {
		if (!listed.count(path))
			DeleteFileW(path.c_str());
	});
	for (bool f : finished)
		done += f ? 1 : 0;
	if (done == 0)
	{
		DeleteRouteData(plan);
		return plan;
	}
	if (done >= total)
		return std::wstring();
	// What is left of it: the same header, the replays not played to their end under their place in
	// the whole plan (the bot's seed and the branch log's job column come from it, so they give what
	// they would have given in one go). <plan>.r<n>: a name its route data is found under (EachRouteData).
	std::wstring rest;
	for (int n = 1; n < 1000 && rest.empty(); ++n)
	{
		wchar_t suffix[16];
		_snwprintf_s(suffix, _TRUNCATE, L".r%03d", n);
		if (GetFileAttributesW((plan + suffix).c_str()) == INVALID_FILE_ATTRIBUTES)
		{
			bool used = false;
			EachFile(plan + suffix, L"", [&](const std::wstring&, uint64_t) { used = true; });
			if (!used)
				rest = plan + suffix;
		}
	}
	FILE* f = nullptr;
	if (rest.empty() || _wfopen_s(&f, rest.c_str(), L"wb") != 0 || !f)
	{
		DeleteRouteData(plan);
		done = 0;
		return plan;
	}
	for (size_t i = 0; i < lines.lines.size(); ++i)
	{
		const int job = lines.job[i];
		if (job >= 0 && finished[job])
			continue;
		const std::string& line = lines.lines[i];
		const size_t first = line.find_first_not_of(" \t");
		if (job >= 0 && (first == std::string::npos || line[first] != '@'))
			fprintf(f, "@%d %s", lines.index[i], line.c_str());
		else
			fputs(line.c_str(), f);
	}
	fclose(f);
	return rest;
}

void FinishRouteData(uint64_t steamId, int character)
{
	const std::wstring bot = BotData::BotFolder(steamId, character);
	for (const wchar_t* name : kRoutePlanNames)
		DeleteRouteData(bot + name);   // the data: large, and only for this training
	DeleteFileW(RouteResumeFile(bot).c_str());
}

std::wstring EdgePlanPath(uint64_t steamId, int character)
{
	return BotData::BotFolder(steamId, character) + L"\\stepedges_plan.txt";
}

std::vector<std::wstring> RoutePlans(uint64_t steamId, int character)
{
	std::vector<std::wstring> plans;
	for (const wchar_t* name : kRoutePlanNames)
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
			std::string error;
			std::vector<std::string> tail;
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
					// The plans are written next to the bot's (route_next_*.txt): the same plans from the
					// same inputs as a route step that stopped keep its route data (AdoptRoutePlans).
					for (const wchar_t* name : kRoutePlanNames)
						DeleteFileW((bot + L"\\route_next_" + (name + 7)).c_str());
					cmd = Quote(PythonExe()) + L" -u " + Quote(Root() + L"\\replayai_routes.py") + L" plan " + Quote(bot) + L" " + Quote(bot + L"\\route_next");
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
				std::wstring held = routes ? L"100" : L"120";
#ifdef BBCF_DEV_TOOLS
				// Dev: BBCF_IM\ReplayAI\routeheld.txt, fewer route data replays (a short route step to test with)
				FILE* hf = nullptr;
				int n = 0;
				if (routes && _wfopen_s(&hf, GamePathW(L"BBCF_IM\\ReplayAI\\routeheld.txt").c_str(), L"rb") == 0 && hf)
				{
					if (fscanf_s(hf, "%d", &n) == 1 && n > 0)
						held = std::to_wstring(n);
					fclose(hf);
				}
#endif
				SetEnvironmentVariableW(L"MAX_HELD", held.c_str());
				const int code = Run(cmd, [&](const std::string& line) {
					LOG(1, routes ? "[BotTrainer] routes: %s\n" : edges ? "[BotTrainer] step edges: %s\n" : "[BotTrainer] scorecard: %s\n", line.c_str());
					tail.push_back(line);
					if (tail.size() > 60)
						tail.erase(tail.begin());
				});
				if (code == -2)
					error = "cancelled";
				else if (code != 0)
					error = "the scorecard step stopped: " + PythonErrorLine(tail);
				else if (job == Job_RoutePlan)
					AdoptRoutePlans(bot);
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
		g_status.gpuFallback.clear();
		g_status.processorWhy.clear();
		g_status.resumedEpochs = 0;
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
		bool useGpu = gpu;
		if (useGpu)
		{
			// The graphics card build only for a card it can drive: the check runs on its own thread
			// and takes a fraction of a second; a card too old or too new for every build gets the
			// processor build (the window already said so), whoever asked for the other one.
			CardInfo card = GetCardInfo();
			for (int i = 0; i < 150 && card.verdict == Card_Checking; ++i)
			{
				Sleep(100);
				card = GetCardInfo();
			}
			if (card.verdict == Card_TooOld || card.verdict == Card_TooNew)
			{
				LOG(1, "[BotTrainer] %s cannot run the graphics card build (compute capability %d.%d): installing the processor build\n",
					card.name.c_str(), card.ccMajor, card.ccMinor);
				useGpu = false;
				std::lock_guard<std::mutex> lock(g_mutex);
				g_status.gpuBuild = false;
			}
		}
		const bool ok = InstallNow(useGpu, error);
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
