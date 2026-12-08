#pragma once
#include <string>

namespace sourcemenu {
    void init();
    void draw(void* ctx);
    std::string getSelectedSource();
    void selectSourceByName(const std::string& name);
}