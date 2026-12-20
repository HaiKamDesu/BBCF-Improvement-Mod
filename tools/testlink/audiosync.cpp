// audiosync: how far apart two copies of the game play the same audio (TestLink tests).
//
// Samples the peak level of two BBCF.exe processes' audio sessions every few milliseconds for
// a while, then finds the shift at which the two level curves line up best (normalised cross
// correlation). Measures what is heard, not what the logs say.
//
//   audiosync.exe <seconds> <skipSeconds> <pathPartA> <pathPartB> [csvOut]
//     pathPartA/B: a piece of each process's exe path ("BBCF_Test\A", "BBCF_Test\B")
//     skipSeconds: leading part left out of the comparison (before both changed song)
//   prints: lag_ms=<B minus A, positive = B later> corr=<0..1> samples=<n>
//
//   audiosync.exe mute <pathPart> [0|1]
//     Mutes (1, default) or unmutes that process's audio session, so a test can run on a PC
//     someone is using without them hearing it. The level meter reads the audio before the
//     session's mute, so measuring still works.
//
// Build (x86 VS prompt): cl /nologo /EHsc /std:c++17 audiosync.cpp ole32.lib winmm.lib
#include <windows.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "psapi.lib")

static DWORD FindPid(const wchar_t* part)
{
	HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	PROCESSENTRY32W e{ sizeof(e) };
	DWORD found = 0;
	for (BOOL ok = Process32FirstW(s, &e); ok; ok = Process32NextW(s, &e))
	{
		if (_wcsicmp(e.szExeFile, L"BBCF.exe") != 0) continue;
		HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, e.th32ProcessID);
		if (!p) continue;
		wchar_t path[MAX_PATH] = {};
		DWORD n = MAX_PATH;
		if (QueryFullProcessImageNameW(p, 0, path, &n) && wcsstr(_wcslwr(path), part)) found = e.th32ProcessID;
		CloseHandle(p);
	}
	CloseHandle(s);
	return found;
}

static IAudioMeterInformation* MeterOf(IAudioSessionManager2* mgr, DWORD pid)
{
	IAudioSessionEnumerator* se = nullptr;
	if (FAILED(mgr->GetSessionEnumerator(&se))) return nullptr;
	int c = 0;
	se->GetCount(&c);
	IAudioMeterInformation* out = nullptr;
	for (int i = 0; i < c && !out; ++i)
	{
		IAudioSessionControl* sc = nullptr;
		se->GetSession(i, &sc);
		IAudioSessionControl2* s2 = nullptr;
		sc->QueryInterface(IID_PPV_ARGS(&s2));
		DWORD p = 0;
		s2->GetProcessId(&p);
		if (p == pid) sc->QueryInterface(IID_PPV_ARGS(&out));
		s2->Release();
		sc->Release();
	}
	se->Release();
	return out;
}

int wmain(int argc, wchar_t** argv)
{
	if (argc >= 3 && _wcsicmp(argv[1], L"mute") == 0)
	{
		std::wstring part = argv[2];
		_wcslwr(&part[0]);
		const BOOL on = argc > 3 ? _wtoi(argv[3]) != 0 : TRUE;
		CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		const DWORD pid = FindPid(part.c_str());
		if (!pid) { printf("error=no process\n"); return 1; }
		IMMDeviceEnumerator* en = nullptr;
		CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
		IMMDevice* dev = nullptr;
		en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
		IAudioSessionManager2* mgr = nullptr;
		dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&mgr);
		IAudioSessionEnumerator* se = nullptr;
		mgr->GetSessionEnumerator(&se);
		int c = 0, done = 0;
		se->GetCount(&c);
		for (int i = 0; i < c; ++i)
		{
			IAudioSessionControl* sc = nullptr;
			se->GetSession(i, &sc);
			IAudioSessionControl2* s2 = nullptr;
			sc->QueryInterface(IID_PPV_ARGS(&s2));
			DWORD p = 0;
			s2->GetProcessId(&p);
			if (p == pid)
			{
				ISimpleAudioVolume* v = nullptr;
				if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&v)))) { v->SetMute(on, nullptr); v->Release(); ++done; }
			}
			s2->Release();
			sc->Release();
		}
		printf("muted=%d sessions=%d\n", (int)on, done);
		return done ? 0 : 1;
	}
	if (argc < 5) { printf("usage: audiosync <seconds> <skipSeconds> <pathPartA> <pathPartB> [csv]\n"); return 2; }
	const double secs = _wtof(argv[1]), skip = _wtof(argv[2]);
	std::wstring a = argv[3], b = argv[4];
	_wcslwr(&a[0]); _wcslwr(&b[0]);
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	const DWORD pa = FindPid(a.c_str()), pb = FindPid(b.c_str());
	if (!pa || !pb) { printf("error=no process (%lu %lu)\n", pa, pb); return 1; }
	IMMDeviceEnumerator* en = nullptr;
	CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
	IMMDevice* dev = nullptr;
	en->GetDefaultAudioEndpoint(eRender, eConsole, &dev);
	IAudioSessionManager2* mgr = nullptr;
	dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&mgr);
	IAudioMeterInformation* ma = MeterOf(mgr, pa);
	IAudioMeterInformation* mb = MeterOf(mgr, pb);
	if (!ma || !mb) { printf("error=no audio session (%d %d)\n", ma != nullptr, mb != nullptr); return 1; }

	timeBeginPeriod(1);
	const double stepMs = 5.0;
	std::vector<float> va, vb;
	LARGE_INTEGER f, t0, t;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&t0);
	for (int i = 0; ; ++i)
	{
		// Paced by the clock, not by Sleep, so the two curves share one time base.
		for (;;)
		{
			QueryPerformanceCounter(&t);
			const double ms = (t.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart;
			if (ms >= i * stepMs) break;
			Sleep(0);
		}
		if (i * stepMs > secs * 1000.0) break;
		float x = 0, y = 0;
		ma->GetPeakValue(&x);
		mb->GetPeakValue(&y);
		va.push_back(x);
		vb.push_back(y);
	}
	timeEndPeriod(1);
	if (argc > 5)
	{
		FILE* csv = _wfopen(argv[5], L"w");
		if (csv)
		{
			fprintf(csv, "ms,a,b\n");
			for (size_t i = 0; i < va.size(); ++i) fprintf(csv, "%.0f,%.4f,%.4f\n", i * stepMs, va[i], vb[i]);
			fclose(csv);
		}
	}
	const size_t from = (size_t)(skip * 1000.0 / stepMs);
	if (va.size() <= from + 200) { printf("error=too short\n"); return 1; }
	// Normalised cross correlation over lags of -1000..+1000 ms.
	const int maxLag = (int)(1000.0 / stepMs);
	double best = -2.0;
	int bestLag = 0;
	for (int lag = -maxLag; lag <= maxLag; ++lag)
	{
		double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
		int n = 0;
		for (size_t i = from; i < va.size(); ++i)
		{
			const long j = (long)i + lag;
			if (j < (long)from || j >= (long)vb.size()) continue;
			const double x = va[i], y = vb[j];
			sa += x; sb += y; saa += x * x; sbb += y * y; sab += x * y;
			++n;
		}
		if (n < 100) continue;
		const double cov = sab / n - (sa / n) * (sb / n);
		const double da = saa / n - (sa / n) * (sa / n), db = sbb / n - (sb / n) * (sb / n);
		if (da <= 1e-9 || db <= 1e-9) continue;
		const double r = cov / std::sqrt(da * db);
		if (r > best) { best = r; bestLag = lag; }
	}
	printf("lag_ms=%+.0f corr=%.3f samples=%zu\n", bestLag * stepMs, best, va.size() - from);
	return 0;
}
