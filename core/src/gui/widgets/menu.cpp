#include <gui/widgets/menu.h>
#include <core.h>
#include <config.h>
#include <imgui/imgui.h>
#include <imgui/imgui_internal.h>
#include <gui/style.h>
#include <algorithm>
#include <cmath>

static int s_activeTab = 0;
static bool s_tabFirstSync[5] = { true, true, true, true, true };
static std::string s_focusEntryName = "";
static bool s_decoderSoloMode = false;

#include <gui/menus/source.h>

static std::string displayLabelForEntry(const std::string& name) {
    if (name == "VIP RF Workbench") return "RF-Steuerung";
    if (name == "Source") return "Quelle";
    if (name == "Radio") return "Demodulator";
    if (name == "Sinks") return "Audio-Ausgang";
    if (name == "Frequency Manager") return "Frequenzspeicher";
    if (name == "Recorder") return "Aufnahme";
    if (name == "Display") return "Anzeige";
    if (name == "Module Manager") return "Plugin-Steuerzentrale";
    if (name == "Theme") return "Design";
    if (name == "Band Plan") return "Bandplan";
    if (name == "Scripting / Agent Control") return "Agent-Steuerung";
    if (name == "CW Morse Decoder") return "CW Morse-Decoder";
    return name;
}

static int menuTabForEntry(const std::string& name) {
    if (name == "VIP RF Workbench" || name == "Source" || name == "Radio" || name == "Sinks") {
        return 0; // Empfang
    }
    if (name == "DAB+ Decoder" || name == "VOR Receiver" || name == "Meteor Demodulator" ||
        name == "Pager Decoder" || name == "ATV Decoder" || name == "M17 Decoder" ||
        name == "RyFi Decoder" || name == "CW Morse Decoder" || name == "Weather Sat Decoder" ||
        name == "KG SSTV Decoder" || name == "Falcon 9 Decoder") {
        return 1; // Decoder
    }
    if (name == "Frequency Manager" || name == "Scanner" || name == "Recorder" ||
        name == "IQ Exporter" || name == "Scheduler" || name == "Band Plan") {
        return 2; // Suche
    }
    return 3; // System
}

void Menu::focusEntry(std::string name) {
    s_activeTab = menuTabForEntry(name);
    s_focusEntryName = name;
}

int Menu::getActiveTab() {
    return s_activeTab;
}

void Menu::setActiveTab(int tab) {
    s_activeTab = std::clamp(tab, 0, 4);
}

Menu::Menu() {
}

void Menu::registerEntry(std::string name, void (*drawHandler)(void* ctx), void* ctx, ModuleManager::Instance* inst) {
    MenuItem_t item;
    item.drawHandler = drawHandler;
    item.ctx = ctx;
    item.inst = inst;
    items[name] = item;
    if (!isInOrderList(name)) {
        MenuOption_t opt;
        opt.name = name;
        opt.open = true;
        order.push_back(opt);
    }
}

void Menu::removeEntry(std::string name) {
    items.erase(name);
}

bool Menu::draw(bool updateStates) {
    bool changed = false;
    float menuWidth = ImGui::GetContentRegionAvail().x;
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    ImVec2 checkboxOffset = ImVec2(menuWidth - ImGui::GetTextLineHeight() - (6.0f * style::uiScale), - ImGui::GetTextLineHeight() - (10.0f * style::uiScale));

    // Segmented Sidebar Tab Bar (Empfang | Decoder | Suche | System | Alle)
    {
        static const char* TAB_LABELS[5] = { "Empfang", "Decoder", "Suche", "System", "Alle" };
        float gap = ImGui::GetStyle().ItemSpacing.x * 0.6f;
        float totalW = std::max(120.0f, menuWidth);
        float btnW = std::floor((totalW - 4.0f * gap) / 5.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, ImGui::GetStyle().ItemSpacing.y));
        for (int t = 0; t < 5; t++) {
            if (t > 0) { ImGui::SameLine(); }
            bool active = (s_activeTab == t);
            if (active) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.03f, 0.54f, 0.80f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.06f, 0.64f, 0.90f, 1.0f));
            }
            if (ImGui::Button((std::string(TAB_LABELS[t]) + "##_sdrpp_tab_" + std::to_string(t)).c_str(), ImVec2(btnW, 0))) {
                s_activeTab = t;
            }
            if (active) { ImGui::PopStyleColor(2); }
        }
        ImGui::PopStyleVar();
        ImGui::Separator();
    }

    // Compact Decoder Quick-Control Deck on Tab 1 (Decoder)
    if (s_activeTab == 1) {
        struct QuickDec { const char* instName; const char* modName; const char* label; };
        static const QuickDec kDecs[] = {
            { "Radio",              "radio",              "Radio" },
            { "CW Morse Decoder",   "cw_decoder",         "CW Morse" },
            { "DAB+ Decoder",       "dab_decoder",        "DAB+" },
            { "Pager Decoder",      "pager_decoder",      "Pager" },
            { "Meteor Demodulator", "meteor_demodulator", "Meteor" },
            { "M17 Decoder",        "m17_decoder",        "M17" },
            { "VOR Receiver",       "vor_receiver",       "VOR" },
            { "ATV Decoder",        "atv_decoder",        "ATV" }
        };
        ImGui::BeginChild("##_dec_quick_deck", ImVec2(menuWidth, 94.0f * style::uiScale), true, ImGuiWindowFlags_NoScrollbar);
        ImGui::TextColored(ImGui::GetStyleColorVec4(ImGuiCol_CheckMark), "Decoder-Schnellsteuerung");
        ImGui::Checkbox("Allein-Modus (nur 1 aktiv)##_dec_solo", &s_decoderSoloMode);
        float gap = ImGui::GetStyle().ItemSpacing.x;
        float bW = std::floor((menuWidth - 16.0f * style::uiScale - gap * 3.0f) / 4.0f);
        for (int d = 0; d < 8; d++) {
            if (d % 4 != 0) { ImGui::SameLine(); }
            bool loaded = (core::moduleManager.instances.count(kDecs[d].instName) > 0);
            bool active = loaded && core::moduleManager.instances[kDecs[d].instName].instance->isEnabled();
            bool available = loaded || (core::moduleManager.modules.count(kDecs[d].modName) > 0);
            if (!available) { style::beginDisabled(); }
            if (active) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.06f, 0.56f, 0.42f, 0.95f));
            }
            if (ImGui::Button((std::string(kDecs[d].label) + "##_qdec_" + std::to_string(d)).c_str(), ImVec2(std::max(36.0f, bW), 0))) {
                if (!loaded && core::moduleManager.modules.count(kDecs[d].modName) > 0) {
                    if (!core::moduleManager.createInstance(kDecs[d].instName, kDecs[d].modName)) {
                        core::moduleManager.postInit(kDecs[d].instName);
                        loaded = true;
                    }
                }
                if (loaded) {
                    auto* target = core::moduleManager.instances[kDecs[d].instName].instance;
                    bool nextState = !target->isEnabled();
                    if (nextState && s_decoderSoloMode) {
                        for (int k = 0; k < 8; k++) {
                            if (k == d) { continue; }
                            if (core::moduleManager.instances.count(kDecs[k].instName) > 0) {
                                core::moduleManager.instances[kDecs[k].instName].instance->disable();
                            }
                        }
                    }
                    nextState ? target->enable() : target->disable();
                    if (nextState) { s_focusEntryName = kDecs[d].instName; }
                    core::configManager.acquire();
                    json instJson;
                    for (auto& [_n, _i] : core::moduleManager.instances) {
                        instJson[_n]["module"] = _i.module.info->name;
                        instJson[_n]["enabled"] = _i.instance->isEnabled();
                    }
                    core::configManager.conf["moduleInstances"] = instJson;
                    core::configManager.release(true);
                }
            }
            if (active) { ImGui::PopStyleColor(); }
            if (!available) { style::endDisabled(); }
        }
        ImGui::EndChild();
        ImGui::Dummy(ImVec2(0, 3.0f * style::uiScale));
    }

    bool syncOpenState = updateStates || s_tabFirstSync[s_activeTab];

    int displayedCount = 0;
    int rawId = 0;

    ImU32 textColor = ImGui::GetColorU32(ImGuiCol_Text);

    for (MenuOption_t& opt : order) {
        rawId++;
        if (items.find(opt.name) == items.end()) {
            continue;
        }
        if (s_activeTab != 4 && menuTabForEntry(opt.name) != s_activeTab) {
            continue;
        }
        if (s_activeTab == 0 && opt.name == "Radio" && sourcemenu::getSelectedSource() == "WebSDR (Uni Twente)") {
            continue;
        }
        ImGui::Dummy(ImVec2(0.0f, 3.0f * style::uiScale));
        if (opt.name == draggedMenuName) {
            ImGui::BeginTooltip();
            ImGui::Text("%s", draggedMenuName.c_str());
            ImGui::EndTooltip();
            continue;
        }

        // Draw dragged menu item
        if (displayedCount == insertBefore && !draggedMenuName.empty()) {
            if (updateStates) { ImGui::SetNextItemOpen(false); }
            ImVec2 posMin = ImGui::GetCursorScreenPos();
            ImVec2 posMax = ImVec2(posMin.x + menuWidth, posMin.y + ImGui::GetFrameHeight());
            style::beginDisabled();
            ImRect orignalRect = window->WorkRect;
            ImGui::CollapsingHeader((draggedMenuName + "##sdrpp_main_menu_dragging").c_str());
            if (items[draggedOpt.name].inst != NULL) {
                window->WorkRect = orignalRect;
                ImVec2 pos = ImGui::GetCursorPos();
                ImGui::SetCursorPosX(pos.x + checkboxOffset.x);
                ImGui::SetCursorPosY(pos.y + checkboxOffset.y);
                bool enabled = items[draggedOpt.name].inst->isEnabled();
                ImGui::Checkbox(("##_menu_checkbox_" + draggedOpt.name).c_str(), &enabled);
                ImGui::SetCursorPos(pos);
            }
            style::endDisabled();
            window->DrawList->AddRect(posMin, posMax, textColor, 0.0f, 0, style::uiScale);
        }
        displayedCount++;

        MenuItem_t& item = items[opt.name];


        ImRect orginalRect = window->WorkRect;
        if (item.inst != NULL) {
            window->WorkRect = ImRect(orginalRect.Min, ImVec2(orginalRect.Max.x - ImGui::GetTextLineHeight() - (6.0f * style::uiScale), orginalRect.Max.y));
        }

        ImVec2 posMin = ImGui::GetCursorScreenPos();
        ImVec2 posMax = ImVec2(posMin.x + menuWidth, posMin.y + ImGui::GetFrameHeight());

        headerTops[displayedCount - 1] = posMin.y;
        optionIDs[displayedCount - 1] = rawId - 1;

        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsMouseHoveringRect(posMin, posMax)) {
            menuClicked = true;
            clickedMenuName = opt.name;
        }

        bool menuDragged = (menuClicked && ImGui::IsMouseDragging(ImGuiMouseButton_Left) && draggedMenuName.empty() && clickedMenuName == opt.name);
        if (menuDragged && !locked) {
            draggedMenuName = opt.name;
            draggedId = rawId - 1;
            draggedOpt = opt;
            continue;
        }
        else if (menuDragged) {
            ImGui::SetTooltip("Menu Order Locked!");
        }

        // Draw menu header and menu content. There is a lot of boilerplate because the checkbox has to be drawn before the menu, TODO: fix
        if (opt.name == s_focusEntryName) {
            opt.open = true;
            ImGui::SetNextItemOpen(true, ImGuiCond_Always);
            s_focusEntryName.clear();
            changed = true;
        } else if (syncOpenState) {
            ImGui::SetNextItemOpen(opt.open);
        }
        std::string dispLabel = displayLabelForEntry(opt.name);
        bool headerOpen = ImGui::CollapsingHeader((dispLabel + "##sdrpp_main_menu_" + opt.name).c_str());
        if (headerOpen) {
            ImVec2 hdrMin = ImGui::GetItemRectMin();
            ImVec2 hdrMax = ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->AddRectFilled(
                hdrMin,
                ImVec2(hdrMin.x + 3.0f * style::uiScale, hdrMax.y),
                ImGui::GetColorU32(ImGuiCol_CheckMark),
                2.0f * style::uiScale
            );
        }
        if (headerOpen) {
            if (item.inst != NULL) {
                window->WorkRect = orginalRect;
                ImVec2 pos = ImGui::GetCursorPos();
                ImGui::SetCursorPosX(pos.x + checkboxOffset.x);
                ImGui::SetCursorPosY(pos.y + checkboxOffset.y);
                bool enabled = item.inst->isEnabled();
                if (ImGui::Checkbox(("##_menu_checkbox_" + opt.name).c_str(), &enabled)) {
                    enabled ? item.inst->enable() : item.inst->disable();
                    changed = true;
                }
                ImGui::SetCursorPos(pos);
            }

            // Check if the state changed
            if (!opt.open && !syncOpenState) {
                opt.open = true;
                changed = true;
            }

            item.drawHandler(item.ctx);
            ImGui::Spacing();
        }
        else if (item.inst != NULL) {
            window->WorkRect = orginalRect;
            ImVec2 pos = ImGui::GetCursorPos();
            ImGui::SetCursorPosX(pos.x + checkboxOffset.x);
            ImGui::SetCursorPosY(pos.y + checkboxOffset.y);
            bool enabled = item.inst->isEnabled();
            if (ImGui::Checkbox(("##_menu_checkbox_" + opt.name).c_str(), &enabled)) {
                enabled ? item.inst->enable() : item.inst->disable();
                changed = true;
            }
            ImGui::SetCursorPos(pos);

            if (opt.open && !syncOpenState) {
                opt.open = false;
                changed = true;
            }
        }
        else if (opt.open && !syncOpenState) {
            opt.open = false;
            changed = true;
        }
    }

    s_tabFirstSync[s_activeTab] = false;

    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left) && menuClicked) {

        if (!draggedMenuName.empty()) {
            // Move menu
            order.erase(order.begin() + draggedId);

            if (insertBefore == displayedCount) {
                order.push_back(draggedOpt);
            }
            else if (insertBeforeName != "") {
                int beforeId = 0;
                for (int i = 0; i < order.size(); i++) {
                    if (order[i].name == insertBeforeName) {
                        beforeId = i;
                        break;
                    }
                }
                order.insert(order.begin() + beforeId, draggedOpt);
            }
            changed = true;
        }

        menuClicked = false;
        draggedMenuName = "";
        insertBeforeName = "";
        insertBefore = -1;
    }

    // TODO: Figure out why the hell this is needed
    if (insertBefore == displayedCount && !draggedMenuName.empty()) {
        if (updateStates) { ImGui::SetNextItemOpen(false); }
        ImVec2 posMin = ImGui::GetCursorScreenPos();
        ImVec2 posMax = ImVec2(posMin.x + menuWidth, posMin.y + ImGui::GetFrameHeight());
        style::beginDisabled();
        ImRect orignalRect = window->WorkRect;
        ImGui::CollapsingHeader((draggedMenuName + "##sdrpp_main_menu_dragging").c_str());
        if (items[draggedOpt.name].inst != NULL) {
            window->WorkRect = orignalRect;
            ImVec2 pos = ImGui::GetCursorPos();
            ImGui::SetCursorPosX(pos.x + checkboxOffset.x);
            ImGui::SetCursorPosY(pos.y + checkboxOffset.y);
            bool enabled = items[draggedOpt.name].inst->isEnabled();
            ImGui::Checkbox(("##_menu_checkbox_" + draggedOpt.name).c_str(), &enabled);
            ImGui::SetCursorPos(pos);
        }
        style::endDisabled();
        window->DrawList->AddRect(posMin, posMax, textColor, 0.0f, 0, style::uiScale);
    }

    if (!draggedMenuName.empty()) {
        insertBefore = displayedCount;
        ImVec2 mPos = ImGui::GetMousePos();
        for (int i = 0; i < displayedCount; i++) {
            if (headerTops[i] > mPos.y) {
                insertBefore = i;
                insertBeforeName = order[optionIDs[i]].name;
                break;
            }
        }
    }

    return changed;
}

bool Menu::isInOrderList(std::string name) {
    for (MenuOption_t opt : order) {
        if (opt.name == name) {
            return true;
        }
    }
    return false;
}
