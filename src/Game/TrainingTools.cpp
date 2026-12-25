#include "TrainingTools.h"

#include "Core/Automation.h"
#include "Core/Settings.h"
#include "Core/logger.h"
#include "Core/utils.h"

#include <Windows.h>
#include <cstdio>

namespace TrainingTools
{
namespace
{
	bool g_enabled = false;
	bool g_loaded = false;
	std::string g_lastWritten;

	std::wstring StatePath()
	{
		return GamePathW(L"BBCF_IM\\training_state.ini");
	}

	std::string Serialize(const Pairs& pairs)
	{
		std::string out = "[training]\n";
		for (const auto& kv : pairs)
			out += kv.first + "=" + kv.second + "\n";
		return out;
	}

	bool ReadState(Pairs* out, std::string* raw)
	{
		FILE* f = nullptr;
		if (_wfopen_s(&f, StatePath().c_str(), L"rb") != 0 || !f)
			return false;
		char line[512];
		while (fgets(line, sizeof(line), f))
		{
			*raw += line;
			std::string s = line;
			while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
				s.pop_back();
			const size_t eq = s.find('=');
			if (s.empty() || s[0] == '[' || s[0] == ';' || eq == std::string::npos)
				continue;
			out->emplace_back(s.substr(0, eq), s.substr(eq + 1));
		}
		fclose(f);
		return true;
	}

	void WriteState(const std::string& text)
	{
		const std::wstring path = StatePath();
		const std::wstring temp = path + L".tmp";
		FILE* f = nullptr;
		if (_wfopen_s(&f, temp.c_str(), L"wb") != 0 || !f)
			return;
		const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
		fclose(f);
		if (ok && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
			g_lastWritten = text;
		else
			DeleteFileW(temp.c_str());
	}
}

bool Enabled()
{
	// Dev automation (Debug builds) drives the lab directly; its runs set dummy actions up and
	// expect them to fire, so the switch never stands in their way.
	return g_enabled || Automation::Enabled();
}

bool SwitchOn()
{
	return g_enabled;
}

void SetEnabled(bool on)
{
	if (on == g_enabled)
		return;
	g_enabled = on;
	LOG(1, "[TrainingTools] training tools %s\n", on ? "ON" : "off");
	// Only the player's own flips are remembered: TrackGameMode's switch-off on leaving training
	// does not come through here.
	if (Settings::settingsIni.trainingToolsRememberSwitch && Settings::settingsIni.trainingToolsSwitchLastOn != on)
	{
		Settings::settingsIni.trainingToolsSwitchLastOn = on;
		Settings::changeSetting("TrainingToolsSwitchLastOn", on ? "1" : "0");
	}
}

bool RememberSwitch()
{
	return Settings::settingsIni.trainingToolsRememberSwitch;
}

void SetRememberSwitch(bool remember)
{
	if (remember == Settings::settingsIni.trainingToolsRememberSwitch)
		return;
	Settings::settingsIni.trainingToolsRememberSwitch = remember;
	Settings::changeSetting("TrainingToolsRememberSwitch", remember ? "1" : "0");
	// Turned on: what the switch is right now is what the next visit starts with.
	if (remember && Settings::settingsIni.trainingToolsSwitchLastOn != g_enabled)
	{
		Settings::settingsIni.trainingToolsSwitchLastOn = g_enabled;
		Settings::changeSetting("TrainingToolsSwitchLastOn", g_enabled ? "1" : "0");
	}
	LOG(1, "[TrainingTools] remember the switch: %s\n", remember ? "on" : "off");
}

void TrackGameMode(bool inTraining)
{
	static bool wasInTraining = false;
	if (inTraining && !wasInTraining && Settings::settingsIni.trainingToolsRememberSwitch
		&& Settings::settingsIni.trainingToolsSwitchLastOn && !g_enabled)
	{
		// Entering training with the switch remembered on: it starts the way it was left.
		g_enabled = true;
		LOG(1, "[TrainingTools] training tools ON: remembered from last time\n");
	}
	wasInTraining = inTraining;
	if (!inTraining && g_enabled)
	{
		g_enabled = false;
		LOG(1, "[TrainingTools] training tools off: left training mode\n");
	}
}

void Update(const Pairs& current, void (*apply)(const Pairs& saved))
{
	if (!g_loaded)
	{
		g_loaded = true;
		Pairs saved;
		std::string raw;
		if (ReadState(&saved, &raw) && !saved.empty())
		{
			apply(saved);
			g_lastWritten = raw;
			LOG(1, "[TrainingTools] training setup restored (%u values)\n", static_cast<unsigned int>(saved.size()));
		}
		return;   // the next frame compares against what apply produced
	}
	const std::string text = Serialize(current);
	if (text != g_lastWritten)
		WriteState(text);
}
}
