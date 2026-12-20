#pragma once

// Running BBCF with the large-address-aware bit (4 GB of address space under WOW64 instead of 2).
//
// The game's own code was checked for it (docs/Decompilation/Memory.md). The one thing that
// breaks is D3DX9: unless an effect is created with D3DXFX_LARGEADDRESSAWARE, D3DX uses the top
// bit of an address to tell handles from string names, so once its memory lands above 2 GB every
// D3DXCreateEffect fails with E_OUTOFMEMORY, the game keeps the null effect and the next draw
// crashes (BBCF.exe+0x4972C). The flag's one condition, that no string is passed where a handle is
// expected, holds: the game only ever passes handles it got back from GetParameterBySemantic and
// GetTechniqueByName (FUN_004497B0, FUN_00449AE0).

namespace LargeAddressAware
{
	// Whether the running exe carries IMAGE_FILE_LARGE_ADDRESS_AWARE. This is about the FILE:
	// 4 GB mode (LaaExe) uses it to decide whether BBCF.exe still has to be flagged.
	bool IsProcessLargeAddressAware();

	// Whether this process really has more than 2 GB of address space, whatever the exe header
	// says. Every fix for memory above 2 GB keys off this, not off the flag: Proton runs every
	// 32-bit game large-address-aware by default (WINE_LARGE_ADDRESS_AWARE=1, its "forcelgadd"
	// compat option, on by default in Proton 8, 9 and 11 alike), with BBCF.exe untouched and
	// Microsoft's native d3dx9_43.dll from the DirectX redist, so the D3DX handle problem below is
	// exactly the Windows one. Keying off the flag left those fixes off on Linux.
	bool HasLargeAddressSpace();

	// HasLargeAddressSpace() without the flag in BBCF.exe: the platform (Wine/Proton) gave it.
	bool IsLargeAddressSpaceFromPlatform();

	// From DllMain, before WinMain: on a large-address-aware exe, points BBCF.exe's import of
	// D3DXCreateEffect at a shim that adds D3DXFX_LARGEADDRESSAWARE. Does nothing otherwise, so a
	// stock exe creates its effects exactly as vanilla.
	void InstallD3DXEffectFlag();

	// Once the log is open: what InstallD3DXEffectFlag did.
	void LogStatus();
}
