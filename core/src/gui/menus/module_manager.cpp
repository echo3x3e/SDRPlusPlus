#include <gui/menus/module_manager.h>
#include <gui/gui.h>
#include <imgui.h>
#include <core.h>
#include <string.h>
#include <gui/style.h>
#include <gui/dialogs/dialog_box.h>
#include <algorithm>
#include <cmath>

static int s_pluginCatFilter = 0;

static int classifyPluginCategory(const std::string& modType) {
    if (modType.find("_source") != std::string::npos) { return 2; } // Quellen
    if (modType.find("_sink") != std::string::npos) { return 4; }   // Audio
    if (modType == "radio" || modType.find("decoder") != std::string::npos ||
        modType.find("demodulator") != std::string::npos || modType == "vor_receiver") {
        return 1; // Decoder
    }
    return 3; // Werkzeuge
}

static void saveModuleInstancesConfig() {
    core::configManager.acquire();
    json instances;
    for (auto [_name, inst] : core::moduleManager.instances) {
        instances[_name]["module"] = inst.module.info->name;
        instances[_name]["enabled"] = inst.instance->isEnabled();
    }
    core::configManager.conf["moduleInstances"] = instances;
    core::configManager.release(true);
}

namespace module_manager_menu {
    char modName[1024];
    std::vector<std::string> modTypes;
    std::string toBeRemoved;
    std::string modTypesTxt;
    std::string errorMessage;
    int modTypeId;
    bool confirmOpened = false;
    bool errorOpen = false;

    void init() {
        modName[0] = 0;

        modTypes.clear();
        modTypesTxt = "";
        for (auto& [name, mod] : core::moduleManager.modules) {
            modTypes.push_back(name);
            modTypesTxt += name;
            modTypesTxt += '\0';
        }
        modTypeId = 0;
    }

    void draw(void* ctx) {
        bool modified = false;
        float menuWidth = ImGui::GetContentRegionAvail().x;

        // 1. Category Filter Bar (Alle | Decoder | Quellen | Werkzeuge | Audio)
        static const char* CAT_LABELS[5] = { "Alle", "Decoder", "Quellen", "Tools", "Audio" };
        float cGap = ImGui::GetStyle().ItemSpacing.x * 0.5f;
        float cBtnW = std::floor((menuWidth - cGap * 4.0f) / 5.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(cGap, ImGui::GetStyle().ItemSpacing.y));
        for (int c = 0; c < 5; c++) {
            if (c > 0) { ImGui::SameLine(); }
            bool sel = (s_pluginCatFilter == c);
            if (sel) { ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive)); }
            if (ImGui::Button((std::string(CAT_LABELS[c]) + "##_plug_cat_" + std::to_string(c)).c_str(), ImVec2(std::max(32.0f, cBtnW), 0))) {
                s_pluginCatFilter = c;
            }
            if (sel) { ImGui::PopStyleColor(); }
        }
        ImGui::PopStyleVar();

        // 2. Interactive Plugin Control Deck (Toggle ON/OFF + Focus Jump)
        ImGui::BeginChild("##_plug_ctrl_deck", ImVec2(menuWidth, 190.0f * style::uiScale), true);
        int idx = 0;
        for (auto& [name, inst] : core::moduleManager.instances) {
            std::string modType = inst.module.info ? inst.module.info->name : "";
            if (s_pluginCatFilter != 0 && classifyPluginCategory(modType) != s_pluginCatFilter) {
                continue;
            }
            idx++;
            bool en = inst.instance->isEnabled();
            ImGui::TextColored(en ? ImVec4(0.18f, 0.88f, 0.62f, 1.0f) : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled),
                               "%s", en ? "[AN]" : "[--]");
            ImGui::SameLine(40.0f * style::uiScale);
            std::string shortTitle = name + " (" + modType + ")";
            if (shortTitle.size() > 26) { shortTitle = shortTitle.substr(0, 23) + "..."; }
            ImGui::TextUnformatted(shortTitle.c_str());

            float rightStart = menuWidth - 118.0f * style::uiScale;
            if (rightStart > ImGui::GetCursorPosX()) { ImGui::SameLine(rightStart); }
            else { ImGui::SameLine(); }
            if (en) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.06f, 0.52f, 0.38f, 0.95f)); }
            if (ImGui::SmallButton(((en ? "Aktiv" : "Aus") + std::string("##_pl_tog_") + name).c_str())) {
                en ? inst.instance->disable() : inst.instance->enable();
                modified = true;
            }
            if (en) { ImGui::PopStyleColor(); }
            ImGui::SameLine();
            if (ImGui::SmallButton(("Oeffnen##_pl_open_" + name).c_str())) {
                Menu::focusEntry(name);
            }
        }
        if (idx == 0) {
            ImGui::TextDisabled("Keine Plugins in dieser Kategorie");
        }
        ImGui::EndChild();

        // 3. 1-Click Quick-Add for Unloaded Decoder Modules
        struct AvailDec { const char* modName; const char* instName; const char* label; };
        static const AvailDec kQuickLoad[] = {
            { "cw_decoder",         "CW Morse Decoder",   "+ CW Morse" },
            { "dab_decoder",        "DAB+ Decoder",       "+ DAB+" },
            { "pager_decoder",      "Pager Decoder",      "+ Pager" },
            { "m17_decoder",        "M17 Decoder",        "+ M17" },
            { "atv_decoder",        "ATV Decoder",        "+ ATV" },
            { "vor_receiver",       "VOR Receiver",       "+ VOR" },
            { "meteor_demodulator", "Meteor Demodulator", "+ Meteor" },
        };
        int shownQuick = 0;
        for (int k = 0; k < 7; k++) {
            if (core::moduleManager.modules.count(kQuickLoad[k].modName) > 0 &&
                core::moduleManager.instances.count(kQuickLoad[k].instName) == 0) {
                if (shownQuick == 0) {
                    ImGui::TextDisabled("Schnellstart fehlender Decoder:");
                }
                if (shownQuick % 3 != 0) { ImGui::SameLine(); }
                if (ImGui::SmallButton((std::string(kQuickLoad[k].label) + "##_pl_qadd").c_str())) {
                    if (!core::moduleManager.createInstance(kQuickLoad[k].instName, kQuickLoad[k].modName)) {
                        core::moduleManager.postInit(kQuickLoad[k].instName);
                        Menu::focusEntry(kQuickLoad[k].instName);
                        modified = true;
                    }
                }
                shownQuick++;
            }
        }

        // 4. Classic Add/Remove Table inside Collapsible Tree Node
        if (ImGui::TreeNode("Erweitert (Instanzen hinzufuegen / entfernen)##_pl_adv")) {
            // Calculate delete button size and cell size
            ImVec2 cellpad = ImGui::GetStyle().CellPadding;
            float lheight = ImGui::GetTextLineHeight();
            float cellWidth = lheight - (2.0f * cellpad.y);
            float hdiff = cellpad.x - cellpad.y;
            ImVec2 btnSize = ImVec2(lheight, lheight - 1);
            ImVec2 textOff = ImVec2(3.0f * style::uiScale, -5.0f * style::uiScale);

            if (ImGui::BeginTable("Module Manager Table", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY, ImVec2(0, 150.0f * style::uiScale))) {
                ImGui::TableSetupColumn("Name");
                ImGui::TableSetupColumn("Type");
                ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, cellWidth);
                ImGui::TableSetupScrollFreeze(3, 1);
                ImGui::TableHeadersRow();

                for (auto& [name, inst] : core::moduleManager.instances) {
                    ImGui::TableNextRow();

                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(name.c_str());

                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextUnformatted(inst.module.info->name);

                    ImGui::TableSetColumnIndex(2);
                    ImVec2 cpos = ImGui::GetCursorPos();
                    ImGui::SetCursorPos(ImVec2(cpos.x - hdiff, cpos.y + 1));
                    if (ImGui::Button(("##module_mgr_" + name).c_str(), btnSize)) {
                        toBeRemoved = name;
                        confirmOpened = true;
                    }
                    ImGui::SetCursorPos(ImVec2(cpos.x + textOff.x, cpos.y + textOff.y));
                    ImGui::TextUnformatted("_");
                }
                ImGui::EndTable();
            }

            if (ImGui::GenericDialog("module_mgr_confirm_", confirmOpened, GENERIC_DIALOG_BUTTONS_YES_NO, []() {
                    ImGui::Text("Deleting \"%s\". Are you sure?", toBeRemoved.c_str());
                }) == GENERIC_DIALOG_BUTTON_YES) {
                core::moduleManager.deleteInstance(toBeRemoved);
                modified = true;
            }

            ImGui::GenericDialog("module_mgr_error_", errorOpen, GENERIC_DIALOG_BUTTONS_OK, []() {
                ImGui::TextUnformatted(errorMessage.c_str());
            });

            // Add module row
            if (ImGui::BeginTable("Module Manager Add Table", 3)) {
                ImGui::TableSetupColumn("Name");
                ImGui::TableSetupColumn("Type");
                ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, cellWidth + cellpad.x);

                ImGui::TableNextRow();

                ImGui::TableSetColumnIndex(0);
                ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x + cellpad.x);
                ImGui::InputText("##module_mod_name", modName, 1000);

                ImGui::TableSetColumnIndex(1);
                ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x + cellpad.x);
                ImGui::Combo("##module_mgr_type", &modTypeId, modTypesTxt.c_str());

                ImGui::TableSetColumnIndex(2);
                if (strlen(modName) == 0) { style::beginDisabled(); }
                if (ImGui::Button("+##module_mgr_add_btn", ImVec2(btnSize.x, 0))) {
                    if (!core::moduleManager.createInstance(modName, modTypes[modTypeId])) {
                        core::moduleManager.postInit(modName);
                        modified = true;
                    }
                    else {
                        errorMessage = "Could not create new instance of " + modTypes[modTypeId];
                        errorOpen = true;
                    }
                }
                if (strlen(modName) == 0) { style::endDisabled(); }
                ImGui::EndTable();
            }
            ImGui::TreePop();
        }

        if (modified) {
            saveModuleInstancesConfig();
            core::configManager.acquire();
            json _unused = core::configManager.conf["moduleInstances"];
            core::configManager.release(true);
        }
    }
}
