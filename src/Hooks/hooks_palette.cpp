#include "hooks_palette.h"
#include "Palette/CharSelectPalettes.h"
#include "Palette/PaletteSlots.h"

#include "HookManager.h"

#include "Core/interfaces.h"
#include "Core/logger.h"
#include "Core/utils.h"
#include "Game/gamestates.h"
#include "Game/characters.h"
#include "Game/GhidraDefs.h"
#include "Core/Settings.h"
#include "Audio/MusicManager.h"

DWORD GetCharObjPointersJmpBackAddr = 0;
void __declspec(naked)GetCharObjPointers()
{
	static char* addr = nullptr;

	LOG_ASM(2, "GetCharObjPointers\n");

	__asm
	{
		pushad
		add eax, 25E8h
		mov addr, eax
	}

	g_interfaces.player1.SetCharDataPtr(addr);
	addr += 0x4;
	g_interfaces.player2.SetCharDataPtr(addr);

	__asm
	{
		popad
		mov[eax + edi * 4 + 25E8h], esi
		jmp[GetCharObjPointersJmpBackAddr]
	}
}

DWORD ForceBloomOnJmpBackAddr = 0;
int restoredForceBloomOffAddr = 0;
void __declspec(naked)ForceBloomOn()
{
	static CharData* pCharObj = nullptr;
	static CharPaletteHandle* pCharHandle = nullptr;

	LOG_ASM(7, "ForceBloomOn\n");

	__asm
	{
		mov [pCharObj], edi
		pushad
	}

	if (pCharObj == g_interfaces.player1.GetData())
	{
		pCharHandle = &g_interfaces.player1.GetPalHandle();
	}
	else
	{
		pCharHandle = &g_interfaces.player2.GetPalHandle();
	}

	if (pCharHandle->IsCurrentPalWithBloom())
	{
		__asm jmp TURN_BLOOM_ON
	}

	__asm
	{
		popad
		jmp[restoredForceBloomOffAddr]
TURN_BLOOM_ON:
		popad
		jmp[ForceBloomOnJmpBackAddr]
	}
}

DWORD GetIsP1CPUJmpBackAddr = 0;
void __declspec(naked)GetIsP1CPU()
{
	LOG_ASM(2, "GetIsP1CPU\n");

	__asm
	{
		mov[eax + 1688h], edi
		mov g_gameVals.isP1CPU, edi;
		jmp[GetIsP1CPUJmpBackAddr]
	}
}

DWORD GetGameStateCharacterSelectJmpBackAddr = 0;
void __declspec(naked)GetGameStateCharacterSelect()
{
	LOG_ASM(2, "GetGameStateCharacterSelect\n");

	__asm pushad

	// The only point that is both after the match and before the player can pick a new color, so
	// it is where UpdatePalette()'s index toggle gets undone. Doing it on the versus screen
	// instead (where PaletteManager::OnMatchEnd runs) overwrites the pick the player just made.
	if (g_interfaces.pPaletteManager != nullptr)
	{
		g_interfaces.pPaletteManager->OnCharacterSelect(
			g_interfaces.player1.GetPalHandle(),
			g_interfaces.player2.GetPalHandle()
		);
	}

	// The game is about to enter Character Select. Drop the Jukebox's scratch BGM
	// (stop Bank[13], null scratch slot 0x3E) and present the selectable anchor track.
	// Slot 0x3F still holds that anchor, so the game's exit validation sees a
	// selectable track instead of erroring into the red debug screen.
	GetMusicManager().UnloadCustomBgm();
	CharSelectPalettes::OnLeaveCharacterSelect();
	PaletteSlots::OnCharacterSelect();

	__asm popad

	__asm
	{
		mov dword ptr[ebx + 10Ch], 6
		jmp[GetGameStateCharacterSelectJmpBackAddr]
	}
}

// Entry of the game's "enter character select" function - the same one that later does
// `mov [ebx+10Ch],6` above. The Jukebox's BGM footprint has to be gone BEFORE this
// function's own XACT-init / BGM loader runs, so Bank[13] is left EMPTY and the game
// rebuilds it natively. Reloading the anchor through the mod's direct-COM pipeline
// instead re-creates foreign bank state that Character Select's validation rejects
// (red debug screen) even when the presented track id is a valid, selectable one.
DWORD OnEnterCharSelectFuncJmpBackAddr = 0;
void __declspec(naked) OnEnterCharSelectFuncEntry()
{
	LOG_ASM(2, "OnEnterCharSelectFuncEntry\n");

	__asm pushad

	GetMusicManager().ClearBgmForSceneExit();

	__asm
	{
		popad
		// Re-execute the overwritten 9-byte prologue.
		push ebp
		mov ebp, esp
		sub esp, 244h
		jmp[OnEnterCharSelectFuncJmpBackAddr]
	}
}

// Inside PaletteContainerLoad (FUN_005B6310), at the store of the new container into owner+0x830.
// SCENE_CBattle::LoadCharResources calls it once per PlayerResSlot owner (0 = P1, 1 = P2, 2 = shared
// effects) at every battle load, and ECX is that owner here. The slot is computed from it rather
// than from call order, so a load path with a different number of calls can never hand P1's
// storage to P2. The container itself is read live from the owner afterwards (it is empty at this
// point; its palettes are added right after). See docs/Decompilation/Palettes.md.
// Returns the capacity PaletteContainerLoad should give the container: `capacity` (the pal.pac
// entry count), raised for P1/P2 to hold every colour slot when PaletteSlots is extended.
static unsigned OnPaletteContainerLoaded(char* owner, unsigned capacity)
{
	const uintptr_t slots = reinterpret_cast<uintptr_t>(GetBbcfBaseAdress()) +
		ADDR_BattleSceneSingleton + OFFSET_BattleScene_PlayerResSlots;
	const uintptr_t offset = reinterpret_cast<uintptr_t>(owner) - slots;
	if (reinterpret_cast<uintptr_t>(owner) < slots || offset % SIZE_PlayerResSlot != 0)
	{
		LOG(1, "GetPalBaseAddresses: owner %p is not a battle PlayerResSlot, ignored\n", (void*)owner);
		return capacity;
	}

	const uintptr_t slot = offset / SIZE_PlayerResSlot;
	LOG(2, "GetPalBaseAddresses: palette container loading for owner slot %u\n", (unsigned)slot);
	if (slot == 0)
		g_interfaces.player1.GetPalHandle().OnContainerLoaded(owner);
	else if (slot == 1)
		g_interfaces.player2.GetPalHandle().OnContainerLoaded(owner);
	else
		return capacity;

	return PaletteSlots::ContainerCapacity(capacity);
}

DWORD GetPalBaseAddressesJmpBackAddr = 0;
void __declspec(naked) GetPalBaseAddresses()
{
	static char* owner = nullptr;
	static unsigned capacity = 0;

	LOG_ASM(2, "GetPalBaseAddresses\n");

	// The game has already pushed PaletteContainerLoad's capacity argument for the
	// `call FUN_00411FB0` right after the patched store; after pushad it is at [esp+20h].
	__asm
	{
		pushad
		mov owner, ecx
		mov eax, [esp + 20h]
		mov capacity, eax
	}

	capacity = OnPaletteContainerLoaded(owner, capacity);

	__asm
	{
		mov eax, capacity
		mov [esp + 20h], eax
		popad

		mov[ecx + 830h], eax
		jmp[GetPalBaseAddressesJmpBackAddr]
	}
}

// Platinum personality/voice (Sena/Luna) override - LOCAL AUDIO ONLY, fully client-side.
//
// The personality flag lives in the select-struct singleton (base = FUN_0047E860()) at
// slot*0x20 + 0x164C (1 = Sena, 0 = Luna; char index at +0x1648), rolled at char-select by a
// deterministic shared-seed PRNG. The flag ALSO feeds the deterministic BBScript VM, so it is
// synced/checksummed match state: WRITING a value that differs from the opponent desyncs the
// match (confirmed by live test). We therefore NEVER write it.
//
// The flag is read (never written) at two kinds of client-side sites, both reading from this
// same struct. We hook each read and substitute our chosen value IN-REGISTER (never touching
// memory), gated to Platinum only, so nothing synced changes:
//   1. Voice-bank LOAD (routine FUN_00555A20, runs at battle load): reads the personality and
//      uses it to index a .pac filename table, mounting vbtl_pt_<N>.pac / vbtldb_pt_<N>.pac
//      (N=0 -> "a"/Luna cues, N=1 -> "b"/Sena cues; the two personalities ship as SEPARATE
//      banks, only the rolled one is mounted). Slot-0 reads at +0x164C (0x5560D0/621D/640C),
//      slot-1 reads at +0x166C (0x556176/556319/556488). base = select-struct singleton.
//   2. Voice-file PLAY resolvers (FUN_005CFC80 / FUN_005D1440): read the personality to pick
//      the "<base><a/b/c/d>.wav" cue name (0x5CFF57 / 0x5D15E2, `mov eax,[eax+ecx+164Ch]`).
// Both MUST be overridden together: forcing only PLAY would request "b" cues from a bank that
// only mounted "a" -> lookup fails -> silence (this was the earlier bug). Forcing LOAD too
// mounts the "b" bank so the "b" cue resolves. Everything here (mounted XACT banks, voice
// handles) is per-client heap, never part of the GGPO checksum.
// See docs/Research/PlatinumVoiceChoiceInvestigation.md.

// choice enum for a given match slot: 0 = Default (leave the game's RNG pick), 1 = Luna, 2 = Sena.
//
// ONLINE FORCED OFF (2026-08-06): a third-party field report (v8.2, Bug Reports/Desync Detected
// in 8.2) showed a real match desync/hard-disconnect whose only unusual factor was this override
// actually forcing a different personality online (the only session-wide occurrence of that in
// the reporter's DEBUG.txt, directly preceding the match's abnormal ~19s end). No write-based
// mechanism has been found in THIS implementation (in-register substitution only, see block
// comment above) - unlike the OLD select-struct-writing design, which was separately confirmed to
// desync by a live test - so the exact mechanism here is unconfirmed. Given a real report is more
// costly to get wrong than a voice preference is to lose, force vanilla RNG online for everyone
// until this is understood. Revisit once FrameStallWatchdog data or a repro clears/implicates it.
static int PlatinumVoiceChoiceForSlot(int slot)
{
	const bool online = g_interfaces.pRoomManager && g_interfaces.pRoomManager->IsRoomFunctional();
	if (online)
	{
		return 0; // forced vanilla RNG online - see comment above
	}

	return (slot == 0) ? Settings::settingsIni.platinumVoiceChoice : 0; // offline: local player is P1
}

// The personality value each Platinum slot's voice bank was MOUNTED with, latched at load time
// by the LOAD hooks. -1 = never latched. The PLAY hooks echo this instead of re-reading the
// live setting, so changing the setting mid-match cannot make PLAY request a suffix the mounted
// bank lacks (which would go silent). A setting change therefore only takes effect at the next
// match load, when the LOAD hooks re-latch. It is intentionally NOT reset between matches: the
// latch always mirrors whatever bank is currently mounted (it is written at mount-decision
// time), and PLAY only reads it for a Platinum slot after LOAD has run - so a value from a
// prior match is never mis-applied, and never reset out from under an in-flight match. Mid-match
// bank reloading was attempted and abandoned (it crashed); see the investigation doc.
static int g_platLatchedForced[2] = { -1, -1 };

// Shared by every hook. base = select-struct singleton; slot = 0/1; kind = 0 for a voice-bank
// LOAD read (start of match), 1 for a PLAY-resolver read (per voice line). Reads (never writes)
// the char index and the rolled personality, and returns the value the hooked instruction
// should yield: for a Platinum slot, the chosen personality (LOAD, latched) or the latched
// value (PLAY); otherwise the original rolled value so behaviour matches vanilla.
static int BiasPlatinumPersonality(DWORD base, int slot, int kind)
{
	if (!base || (slot != 0 && slot != 1))
		return 0;

	const int* asInts = reinterpret_cast<const int*>(base + (DWORD)slot * 0x20 + 0x1648);
	const int original = asInts[1]; // +0x164C, exactly what the hooked mov reads

	if (asInts[0] != CharIndex_Platinum)
		return original;

	if (kind == 0)
	{
		// LOAD (start-of-match mount): decide + latch which bank to mount for this slot.
		const int choice = PlatinumVoiceChoiceForSlot(slot);
		const int forced = (choice == 0) ? original : ((choice == 2) ? 1 : 0); // 1=Sena(b), 0=Luna(a)
		g_platLatchedForced[slot] = forced;

		const bool online = g_interfaces.pRoomManager && g_interfaces.pRoomManager->IsRoomFunctional();
		const int localSlot = (online && !g_interfaces.pRoomManager->IsThisPlayerSpectator())
			? (int)g_interfaces.pRoomManager->GetThisPlayerMatchPlayerIndex() : -1;
		const int oppSent = (online && g_interfaces.pOnlinePaletteManager)
			? g_interfaces.pOnlinePaletteManager->GetPlayerVoiceChoice((uint16_t)slot) : -1;
		LOG(2, "[PlatVoice] load slot%d orig=%d -> %d choice=%s online=%d localSlot=%d oppSent=%d\n",
			slot, original, forced, (choice == 2) ? "Sena" : (choice == 1) ? "Luna" : "default",
			(int)online, localSlot, oppSent);
		return forced;
	}

	// PLAY: echo whatever the bank was mounted with at load. Never re-read the live setting -
	// that would desync PLAY from the mounted bank on a mid-match toggle and go silent.
	const int play = (g_platLatchedForced[slot] >= 0) ? g_platLatchedForced[slot] : original;

	static int sLastPlayLogged[2] = { -99, -99 };
	if (sLastPlayLogged[slot] != play)
	{
		sLastPlayLogged[slot] = play;
		LOG(2, "[PlatVoice] play slot%d orig=%d -> %d\n", slot, original, play);
	}
	return play;
}

// --- PLAY resolvers: `mov eax,[eax+ecx+164Ch]` (7 bytes). eax = slot<<5, ecx = base.
// Replace the read: put the biased personality in eax for the following suffix switch.
DWORD PlatVoiceResolverAJmpBackAddr = 0;
void __declspec(naked) PlatVoiceResolverAHook()
{
	static DWORD sBase; static DWORD sShift; static int sOut;
	__asm { mov sBase, ecx
		mov sShift, eax
		pushad }
	sOut = BiasPlatinumPersonality(sBase, (int)(sShift >> 5), 1);
	__asm { popad
		mov eax, sOut
		jmp [PlatVoiceResolverAJmpBackAddr] }
}

DWORD PlatVoiceResolverBJmpBackAddr = 0;
void __declspec(naked) PlatVoiceResolverBHook()
{
	static DWORD sBase; static DWORD sShift; static int sOut;
	__asm { mov sBase, ecx
		mov sShift, eax
		pushad }
	sOut = BiasPlatinumPersonality(sBase, (int)(sShift >> 5), 1);
	__asm { popad
		mov eax, sOut
		jmp [PlatVoiceResolverBJmpBackAddr] }
}

// --- LOAD sites: `mov esi,[<base>+imm]` (6 bytes). base = edi (or eax at 0x556488). imm is
// +0x164C for slot 0 / +0x166C for slot 1. Replace the read: put the biased personality in
// esi so the game mounts that personality's bank. The slot is baked into each function.
DWORD PlatVoiceLoadVbtlP1JmpBackAddr = 0;
void __declspec(naked) PlatVoiceLoadVbtlP1Hook() // 0x5560D0 vbtl_pt slot0 (edi)
{
	static DWORD sBase; static int sOut;
	__asm { mov sBase, edi
		pushad }
	sOut = BiasPlatinumPersonality(sBase, 0, 0);
	__asm { popad
		mov esi, sOut
		jmp [PlatVoiceLoadVbtlP1JmpBackAddr] }
}

DWORD PlatVoiceLoadVbtlP2JmpBackAddr = 0;
void __declspec(naked) PlatVoiceLoadVbtlP2Hook() // 0x556176 vbtl_pt slot1 (edi)
{
	static DWORD sBase; static int sOut;
	__asm { mov sBase, edi
		pushad }
	sOut = BiasPlatinumPersonality(sBase, 1, 0);
	__asm { popad
		mov esi, sOut
		jmp [PlatVoiceLoadVbtlP2JmpBackAddr] }
}

DWORD PlatVoiceLoadSubP1JmpBackAddr = 0;
void __declspec(naked) PlatVoiceLoadSubP1Hook() // 0x55621D subvoice slot0 (edi)
{
	static DWORD sBase; static int sOut;
	__asm { mov sBase, edi
		pushad }
	sOut = BiasPlatinumPersonality(sBase, 0, 0);
	__asm { popad
		mov esi, sOut
		jmp [PlatVoiceLoadSubP1JmpBackAddr] }
}

DWORD PlatVoiceLoadSubP2JmpBackAddr = 0;
void __declspec(naked) PlatVoiceLoadSubP2Hook() // 0x556319 subvoice slot1 (edi)
{
	static DWORD sBase; static int sOut;
	__asm { mov sBase, edi
		pushad }
	sOut = BiasPlatinumPersonality(sBase, 1, 0);
	__asm { popad
		mov esi, sOut
		jmp [PlatVoiceLoadSubP2JmpBackAddr] }
}

DWORD PlatVoiceLoadDbP1JmpBackAddr = 0;
void __declspec(naked) PlatVoiceLoadDbP1Hook() // 0x55640C vbtldb slot0 (edi)
{
	static DWORD sBase; static int sOut;
	__asm { mov sBase, edi
		pushad }
	sOut = BiasPlatinumPersonality(sBase, 0, 0);
	__asm { popad
		mov esi, sOut
		jmp [PlatVoiceLoadDbP1JmpBackAddr] }
}

DWORD PlatVoiceLoadDbP2JmpBackAddr = 0;
void __declspec(naked) PlatVoiceLoadDbP2Hook() // 0x556488 vbtldb slot1 (eax)
{
	static DWORD sBase; static int sOut;
	__asm { mov sBase, eax
		pushad }
	sOut = BiasPlatinumPersonality(sBase, 1, 0);
	__asm { popad
		mov esi, sOut
		jmp [PlatVoiceLoadDbP2JmpBackAddr] }
}


// Character select bakes every character's 24 colours once on entry, reading each palette
// straight out of char_<tag>_pal.pac - the ordinary gameplay archive - and copying it into
// its own buffers. This sits on that read and hands the baker a custom palette instead.
//
// The patched instruction is the `call FPAC::GetEntryPtr` whose result is the HPAL entry
// about to be consumed, so replacing EAX replaces the palette. The frame still belongs to
// the bake loop at this point, which is where the character and colour indices come from.
//
// Nothing else branches into the five bytes being replaced - checked across the whole
// image, including as a dword in any jump table - which an interior branch target would
// turn into a 0xC0000409.
DWORD CssDotPaletteFetchJmpBackAddr = 0;
// FPAC::GetEntryPtr, the call this hook replaces and therefore has to make itself.
// Resolved from the module base at hook install: the exe relocates, so the absolute
// address it happens to have in a static analysis is not the one at runtime.
static DWORD g_fpacGetEntryPtr = 0;

void __declspec(naked) CssDotPaletteFetch()
{
	static int charIndex = 0;
	static int colourIndex = 0;
	static const char* sourceEntry = NULL;
	static const char* replacement = NULL;

	__asm
	{
		// The instruction we replaced. ECX and the argument are already set by the game.
		call [g_fpacGetEntryPtr]
		test eax, eax
		jnz haveEntry
		// Past the end of pal.pac: only an extra colour slot (PaletteSlots) gets here. Stand in
		// colour 1's entry (index 0), so the preview is colour 1 unless a palette is assigned,
		// instead of whatever the baker makes of a null entry.
		lea ecx, [ebp - 2ACh]
		push 0
		call [g_fpacGetEntryPtr]
	haveEntry:
		mov sourceEntry, eax

		// Bake-loop locals: character index and colour index for this entry.
		mov eax, [ebp - 2A4h]
		mov charIndex, eax
		mov eax, [ebp - 2A0h]
		mov colourIndex, eax

		pushad
	}

	replacement = CharSelectPalettes::SubstituteEntry(charIndex, colourIndex, sourceEntry);

	__asm
	{
		// popad restores EAX too, so the result has to be put back afterwards.
		popad
		mov eax, replacement
		jmp [CssDotPaletteFetchJmpBackAddr]
	}
}

DWORD GetPaletteIndexPointersJmpBackAddr = 0;
void __declspec(naked) GetPaletteIndexPointers()
{
	static int* pPalIndex = nullptr;

	LOG_ASM(2, "GetPaletteIndexPointers\n");

	__asm
	{
		pushad
		add esi, 8h
		mov pPalIndex, esi
	}

	LOG_ASM(2, "\t- P1 palIndex: 0x%p\n", pPalIndex);
	g_interfaces.player1.GetPalHandle().SetPointerPalIndex(pPalIndex);

	__asm
	{
		add esi, 20h
		mov pPalIndex, esi
	}

	LOG_ASM(2, "\t- P2 palIndex: 0x%p\n", pPalIndex);
	g_interfaces.player2.GetPalHandle().SetPointerPalIndex(pPalIndex);

	__asm
	{
		popad
		lea edi, [edx + 24D8h]
		jmp[GetPaletteIndexPointersJmpBackAddr]
	}
}
// DWORD P1InputJmpBackAddr = 0;
//void __declspec(naked)P1Input()
//{
//	LOG_ASM(2, "P1Input\n");
//	
//	static char* addr = nullptr;
//	static int playerNr = -1;
//	__asm
//	{
//		movzx edi, ax
//		mov[esi], di
//		mov[addr], esi
		
//	}
//	g_gameVals.P1InputJumpBackAdress = P1InputJmpBackAddr;

//	__asm
//	{
//		jmp[P1InputJmpBackAddr]
//	}
	
//}]

bool placeHooks_palette()
{
	GetCharObjPointersJmpBackAddr = HookManager::SetHook("GetCharObjPointers", "\x89\xB4\x00\x00\x00\x00\x00\x8B\x45",
		"xx?????xx", 7, GetCharObjPointers);

	GetPalBaseAddressesJmpBackAddr = HookManager::SetHook("GetPalBaseAddresses", "\x89\x81\x30\x08\x00\x00\x8b\xc8\xe8\x00\x00\x00\x00\x5f",
		"xxxxxxxxx????x", 6, GetPalBaseAddresses);

	GetPaletteIndexPointersJmpBackAddr = HookManager::SetHook("GetPaletteIndexPointers", "\x8d\xba\xd8\x24\x00\x00\xb9\x00\x00\x00\x00",
		"xxxxxxx????", 6, GetPaletteIndexPointers);

	GetGameStateCharacterSelectJmpBackAddr = HookManager::SetHook("GetGameStateCharacterSelect", "\xc7\x83\x0c\x01\x00\x00\x06\x00\x00\x00\xe8",
		"xxxxxxxxxxx", 10, GetGameStateCharacterSelect);

	// Entry of the "enter character select" function (prologue + security cookie +
	// `mov [ebp-0x244],ecx`), so the Jukebox can clear its BGM state before that
	// function's early XACT-init call. Overwrites the 9-byte prologue; the hook
	// re-executes it.
	OnEnterCharSelectFuncJmpBackAddr = HookManager::SetHook("OnEnterCharSelectFuncEntry",
		"\x55\x8b\xec\x81\xec\x44\x02\x00\x00\xa1\x00\x00\x00\x00\x33\xc5\x89\x45\xfc\x53\x56\x57\x89\x8d\xbc\xfd\xff\xff\xe8",
		"xxxxxxxxxx????xxxxxxxxxxxxxxx", 9, OnEnterCharSelectFuncEntry);

	ForceBloomOnJmpBackAddr = HookManager::SetHook("ForceBloomOn", "\x83\xfe\x15\x75", "xxxx", 5, ForceBloomOn, false);
	restoredForceBloomOffAddr = ForceBloomOnJmpBackAddr + HookManager::GetBytesFromAddr("ForceBloomOn", 4, 1);
	HookManager::ActivateHook("ForceBloomOn");

	GetIsP1CPUJmpBackAddr = HookManager::SetHook("GetIsP1CPU", "\x89\xB8\x00\x00\x00\x00\x8B\x83",
		"xx????xx", 6, GetIsP1CPU);

	// Platinum voice LOCAL-audio override: hook both the voice-bank LOAD reads and the
	// voice-file PLAY reads of the personality flag, biasing the value in-register (never
	// writing memory), gated to Platinum. See BiasPlatinumPersonality / block comment above.
	// All addresses are direct (base + RVA). LOAD reads are 6-byte `mov esi,[..+imm]`; PLAY
	// reads are 7-byte `mov eax,[eax+ecx+164Ch]`.
	const DWORD bbcfBase = reinterpret_cast<DWORD>(GetBbcfBaseAdress());
	// PLAY resolvers (FUN_005CFC80 / FUN_005D1440)
	// The `call FPAC::GetEntryPtr` inside the character select palette bake. Patched by
	// address, not signature, so exactly this one 5-byte instruction is replaced and the
	// hook has only that one instruction to replay. Verified against the image: the bytes
	// there are E8 FD 68 E4 FF, the call resolves to 0x00457AD0, and nothing branches into
	// the five bytes (checked as a dword across the whole image).
	g_fpacGetEntryPtr = bbcfBase + ADDR_FpacGetEntryPtr; // the call the hook makes itself
	CssDotPaletteFetchJmpBackAddr    = HookManager::SetHook("CssDotPaletteFetch",   bbcfBase + ADDR_CssDotPaletteEntryFetch, 5, CssDotPaletteFetch);

	PlatVoiceResolverAJmpBackAddr    = HookManager::SetHook("PlatVoiceResolverA",  bbcfBase + 0x001CFF57, 7, PlatVoiceResolverAHook);
	PlatVoiceResolverBJmpBackAddr    = HookManager::SetHook("PlatVoiceResolverB",  bbcfBase + 0x001D15E2, 7, PlatVoiceResolverBHook);
	// LOAD reads (voice-bank mount routine FUN_00555A20): 3 categories x 2 player slots
	PlatVoiceLoadVbtlP1JmpBackAddr   = HookManager::SetHook("PlatVoiceLoadVbtlP1", bbcfBase + 0x001560D0, 6, PlatVoiceLoadVbtlP1Hook);
	PlatVoiceLoadVbtlP2JmpBackAddr   = HookManager::SetHook("PlatVoiceLoadVbtlP2", bbcfBase + 0x00156176, 6, PlatVoiceLoadVbtlP2Hook);
	PlatVoiceLoadSubP1JmpBackAddr    = HookManager::SetHook("PlatVoiceLoadSubP1",  bbcfBase + 0x0015621D, 6, PlatVoiceLoadSubP1Hook);
	PlatVoiceLoadSubP2JmpBackAddr    = HookManager::SetHook("PlatVoiceLoadSubP2",  bbcfBase + 0x00156319, 6, PlatVoiceLoadSubP2Hook);
	PlatVoiceLoadDbP1JmpBackAddr     = HookManager::SetHook("PlatVoiceLoadDbP1",   bbcfBase + 0x0015640C, 6, PlatVoiceLoadDbP1Hook);
	PlatVoiceLoadDbP2JmpBackAddr     = HookManager::SetHook("PlatVoiceLoadDbP2",   bbcfBase + 0x00156488, 6, PlatVoiceLoadDbP2Hook);


//	P1InputJmpBackAddr = HookManager::SetHook("P1Input", "\x0F\xB7\x00\x66\x89\x00\xE9\x00\x00\x00\x00\x53",
//		"xx?xx?x????x", 6, P1Input);

	return true;
}
