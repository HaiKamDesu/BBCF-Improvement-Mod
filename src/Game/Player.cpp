#include "Player.h"

#include <unordered_set>

void Player::SetCharDataPtr(const void* addr)
{
	m_charData = (CharData**)addr;
}
void Player::SetScrStates(std::vector<scrState*> newStates) {
	// The states are parse_scr's allocations and this Player owns them: replacing the set frees
	// the previous one, which nothing else frees (every character change in training with the
	// dummy's script in use used to leave a whole parsed script behind). Callers holding
	// scrState* into the old set (ScrWindow's registers and burst states, the dummy-action
	// animations) drop them before re-parsing; see ScrWindow::EnsureDummyScriptFresh.
	std::vector<scrState*> old;
	old.swap(states);
	states = std::move(newStates);
	const std::unordered_set<scrState*> kept(states.begin(), states.end());
	for (scrState* state : old)
		if (!kept.count(state))
			delete state;
}
bool Player::IsCharDataNullPtr() const
{
	if (m_charData == 0)
		return true;

	return *m_charData == 0;
}

CharData* Player::GetData() const
{
	return *m_charData;
}

CharPaletteHandle& Player::GetPalHandle()
{
	return m_charPalHandle;
}
