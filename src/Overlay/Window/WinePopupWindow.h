#pragma once
#include "IWindow.h"
#include "Overlay/WindowContainer/WindowContainer.h"

class WinePopupWindow : public IWindow
{
public:
    void Update() override;
    WinePopupWindow(const std::string& windowTitle, bool windowClosable,
        WindowContainer& windowContainer, ImGuiWindowFlags windowFlags = 0)
        : IWindow(windowTitle, windowClosable, windowFlags), m_pWindowContainer(&windowContainer) {}
    ~WinePopupWindow() override = default;
    // The question and its two answers (selection: 0 keep the controller tools off, 1 force them
    // on), shared with the setup wizard.
    static void DrawBody(int* selection);
    // Saves an answer exactly as the OK button does.
    static void Save(int value);
    // The answer in a few words, for the wizard's summary.
    static const char* AnswerName(int value);

protected:
    void Draw() override;
    WindowContainer* m_pWindowContainer = nullptr;
    int m_selection = 0;
};

