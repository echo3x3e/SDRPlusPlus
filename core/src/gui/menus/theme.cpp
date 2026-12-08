#include <gui/menus/theme.h>
#include <gui/gui.h>
#include <core.h>
#include <gui/style.h>

namespace thememenu {
    int themeId;
    std::vector<std::string> themeNames;
    std::string themeNamesTxt;

    void init(std::string resDir) {
        // TODO: Not hardcode theme directory
        gui::themeManager.loadThemesFromDir(resDir + "/themes/");
        core::configManager.acquire();
        std::string selectedThemeName = core::configManager.conf["theme"];
        core::configManager.release();

        // Select theme by name, if not available, apply Dark theme
        themeNames = gui::themeManager.getThemeNames();
        auto it = std::find(themeNames.begin(), themeNames.end(), selectedThemeName);
        if (it == themeNames.end()) {
            it = std::find(themeNames.begin(), themeNames.end(), "Dark");
            selectedThemeName = "Dark";
        }
        themeId = std::distance(themeNames.begin(), it);
        applyTheme();

        // Apply scaling
        ImGui::GetStyle().ScaleAllSizes(style::uiScale);

        themeNamesTxt = "";
        for (auto name : themeNames) {
            themeNamesTxt += name;
            themeNamesTxt += '\0';
        }
    }

    void applyTheme() {
        gui::themeManager.applyTheme(themeNames[themeId]);
    }

    void selectThemeByName(const std::string& name) {
        auto it = std::find(themeNames.begin(), themeNames.end(), name);
        if (it == themeNames.end()) { return; }
        themeId = (int)std::distance(themeNames.begin(), it);
        applyTheme();
        core::configManager.acquire();
        core::configManager.conf["theme"] = themeNames[themeId];
        core::configManager.release(true);
    }

    static void drawThemeCategoryList(const char* cat, const char* title) {
        ImGui::TextColored(ImVec4(0.45f, 0.80f, 1.0f, 1.0f), "%s", title);
        float w = std::max(210.0f * style::uiScale, ImGui::GetContentRegionAvail().x);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        for (size_t i = 0; i < themeNames.size(); i++) {
            const std::string& tName = themeNames[i];
            if (ThemeManager::getThemeCategory(tName) != cat) { continue; }
            bool active = ((int)i == themeId);
            ImVec4 acc = ThemeManager::getThemeAccent(tName);
            std::string desc = ThemeManager::getThemeDescription(tName);

            ImVec2 pos = ImGui::GetCursorScreenPos();
            if (active) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(acc.x * 0.35f, acc.y * 0.35f, acc.z * 0.35f, 0.95f));
            }
            if (ImGui::Button(("   " + tName + "##_thm_gal_" + tName).c_str(), ImVec2(w, 0))) {
                selectThemeByName(tName);
            }
            if (active) { ImGui::PopStyleColor(); }

            ImVec2 rMin = ImGui::GetItemRectMin();
            ImVec2 rMax = ImGui::GetItemRectMax();
            dl->AddRectFilled(
                ImVec2(rMin.x + 5.0f * style::uiScale, rMin.y + 4.0f * style::uiScale),
                ImVec2(rMin.x + 12.0f * style::uiScale, rMax.y - 4.0f * style::uiScale),
                ImGui::ColorConvertFloat4ToU32(acc),
                2.0f
            );
            if (!desc.empty() && ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s\n%s", tName.c_str(), desc.c_str());
            }
            (void)pos;
        }
    }

    void drawQuickPickerPopup() {
        if (ImGui::BeginPopup("##sdrpp_design_picker")) {
            ImGui::TextUnformatted("Hardware- & Software-Designs");
            ImGui::Separator();
            drawThemeCategoryList("analog", "Analoge Funkgeraete & Messgeraete");
            ImGui::Spacing();
            drawThemeCategoryList("software", "Profi-SDR-Software & Feld");
            ImGui::EndPopup();
        }
    }

    void draw(void* ctx) {
        float menuWidth = ImGui::GetContentRegionAvail().x;
        ImGui::LeftLabel("Design");
        ImGui::SetNextItemWidth(menuWidth - ImGui::GetCursorPosX());
        if (ImGui::Combo("##theme_select_combo", &themeId, themeNamesTxt.c_str())) {
            applyTheme();
            core::configManager.acquire();
            core::configManager.conf["theme"] = themeNames[themeId];
            core::configManager.release(true);
        }
        ImGui::Spacing();
        drawThemeCategoryList("analog", "Analoge Funkgeraete & Labor");
        ImGui::Spacing();
        drawThemeCategoryList("software", "SDR-Software & Outdoor");
    }
}