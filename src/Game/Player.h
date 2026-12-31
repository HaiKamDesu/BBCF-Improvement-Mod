#pragma once
#include "CharData.h"
#include "Scr/ScrStateEntry.h"
#include <vector>
#include "Palette/CharPaletteHandle.h"

class Player
{
public:
	CharData* GetData() const;
	CharPaletteHandle& GetPalHandle();
	// Owned: parse_scr's allocations, freed when SetScrStates replaces them. Assign through
	// SetScrStates only, never directly, or the previous set leaks.
	std::vector<scrState*> states{};


	void SetCharDataPtr(const void* addr);
	void SetScrStates(std::vector<scrState*>);
	bool IsCharDataNullPtr() const;
	// The game's slot holding the CharData pointer, unread (the crash report dump reads
	// it with ReadProcessMemory, which cannot fault).
	const void* CharDataSlot() const { return m_charData; }


private:
	CharData** m_charData;
	CharPaletteHandle m_charPalHandle;
};
