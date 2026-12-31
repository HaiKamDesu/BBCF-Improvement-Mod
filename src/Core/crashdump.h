#pragma once

// Avoid Windows.h min/max macros clobbering std::min/std::max
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <Windows.h>

// Custom exception handler to generate memory dump upon crash
LONG WINAPI UnhandledExFilter(PEXCEPTION_POINTERS ExPtr);
void InstallCrashHandlers();
// 4 GB game only: reserves 16 MB at the top of the address space for dbghelp, released when a
// crash bundle is written, so an out-of-address-space crash still gets its dump. Call from
// DllMain before HighMemoryReserve::OnProcessAttach holds the rest of the upper half.
void ReserveCrashDumpHeadroom();
void WriteCrashBundle(const char* reason, PEXCEPTION_POINTERS ExPtr, bool showDialog = true);

// For fatal conditions that never raise a dispatchable exception, so there is no
// EXCEPTION_POINTERS to hand over: `int 29h` / __fastfail traps straight into the kernel,
// which means no vectored handler, no SEH and no unhandled filter ever run. Captures the
// caller's own register state instead, so the stack walk starts at the abort site and
// shows who called it. See docs/CrashCapture.md.
void WriteCrashBundleForCurrentContext(const char* reason, DWORD pseudoExceptionCode, bool showDialog = false);

// For BBCF's WinMain catch(...) (static 0x0044EDD3), which turns any C++ throw escaping the
// main loop into a silent "exit(-1)". Logs the last C++ throw the vectored handler recorded
// on the calling thread (type, throwing module, stack) plus an address-space summary, then
// writes a bundle and shows the crash dialog. Never throws.
void ReportCxxExceptionSwallowedByGame(const char* where);

// The process's address space in one line ("address space: N MB committed, N MB reserved, N MB free,
// largest free block N MB"), for logs that track memory over a long run.
void DescribeAddressSpaceForLog(char* out, size_t size);
// Every heap of the process holding 16 MB or more of address space: in use, committed, reserved.
void DescribeHeapsForLog(char* out, size_t size);


// Last resort for a crash handler that HANGS rather than faults.
//
// SEH cannot catch a deadlock, and the realistic candidate is real: MiniDumpWriteDump takes
// the loader lock, so a crash caused by heap or loader corruption can wedge the very code
// trying to report it. The process then sits there forever having already suppressed
// Windows' own reporting, which is the one outcome worse than crashing.
//
// Arm before entering a crash path that is known to end in termination. Disarm only where
// the process is expected to carry on afterwards (BBCF's own exception filter continues to
// its Steam minidump), because a watchdog that fires on a process that was going to survive
// would be far worse than the hang it is guarding against.
void ArmCrashWatchdog(const char* reason);
void DisarmCrashWatchdog();