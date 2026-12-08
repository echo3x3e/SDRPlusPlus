#pragma once
#include <string>

namespace thememenu {
    void init(std::string resDir);
    void applyTheme();
    void selectThemeByName(const std::string& name);
    void drawQuickPickerPopup();
    void draw(void* ctx);
}