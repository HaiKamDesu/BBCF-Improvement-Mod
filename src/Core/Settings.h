#pragma once
#include "D3D9EXWrapper/d3d9.h"

#include <string>
#include <map>

struct settingsIni_t
{
	//X-Macro
#define SETTING(_type, _var, _inistring, _defaultval) \
	_type _var
#include "settings.def"
#undef SETTING
};

struct savedSettings_t
{
	RECT newSourceRect;
	D3DVIEWPORT9 newViewport;
	D3DXVECTOR2 origViewportRes;
	bool isDuelFieldSprite;
	bool isFiltering;

};

class Settings
{
public:
        static settingsIni_t settingsIni;
        static savedSettings_t savedSettings;
        static bool debugLoggingSettingMissing;

        // False until loadSettingsFile has populated settingsIni. The struct is
        // zero-initialised before that, so a zero read from it means "not known yet",
        // not "the user chose zero" - a distinction the logger has to make because it
        // now opens before settings are read.
        static bool settingsFileLoaded;

        // Blocks the calling thread until loadSettingsFile has finished, up to timeoutMs.
        // The D3D9 factory hooks go in before settings.ini is read, so the game can reach
        // CreateDevice while the init thread is still reading it. Returns true if loaded.
        static bool WaitUntilLoaded(DWORD timeoutMs, const char* waiter);

        static void applySettingsIni(D3DPRESENT_PARAMETERS* pPresentationParameters);
        static void applyRuntimeSettings();
        // MenuSize as used (1 small .. 4 very large): the setting, or with it on Automatic (0)
        // the size that suits the resolution the menus are drawn at.
        static int EffectiveMenuSize();
        static bool loadSettingsFile();
        // Writes settings.ini / palettes.ini from the templates in the DLL where they are missing
        // (loadSettingsFile does this too). For DllMain code that has to write a key before the
        // settings load on a new install (LaaExe's 4 GB default).
        static void writeEmbeddedConfigFiles();
        static void initSavedSettings();
        //static void setViewportSize(D3DVIEWPORT9 Viewport);

        static bool WasDebugLoggingSettingMissing();

	static int changeSetting(std::string setting_name, std::string new_value);
private:
	static int readSettingsFilePropertyInt(LPCWSTR key, LPCWSTR defaultVal, LPCWSTR filename);
	static float readSettingsFilePropertyFloat(LPCWSTR key, LPCWSTR defaultVal, LPCWSTR filename);
	static std::string readSettingsFilePropertyString(LPCWSTR key, LPCWSTR defaultVal, LPCWSTR filename);
};

