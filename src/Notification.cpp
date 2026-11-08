#include "Notification.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <unordered_map>

#include "Configuration.h"
#include "Logger.h"

namespace Notification {
    static std::unordered_map<std::string, std::string> g_messages;
    static std::filesystem::path g_path;

    static std::string Trim(std::string str) {
        str.erase(str.begin(), std::find_if(str.begin(), str.end(), [](unsigned char ch) { return !std::isspace(ch); }));
        str.erase(std::find_if(str.rbegin(), str.rend(), [](unsigned char ch) { return !std::isspace(ch); }).base(), str.end());
        return str;
    }

    static void CreateDefault() {
        std::ofstream out(g_path);
        if (!out.is_open()) return;

        out << "; Simple Disguise System – notification texts\n";
        out << "; Placeholders: {factions}  {remaining}  {TimeRemaining}\n\n";
        out << "[Notifications]\n";
        out << "DisguiseOn=I'm disguised as [{factions}]\n";
        out << "DisguiseOff=I removed my disguise.\n";
        out << "SuspicionStart=They are on alert for my suspicious behavior.\n";
        out << "SuspicionClear=I think they didn't notice anything.\n";
        out << "Discovered=I've been discovered by them!\n";
        out << "ItemTaken=They saw me take an item. I can only take [{remaining}] more items.\n";
        out << "RemovedArmor=I removed my disguise armor. They may become suspicious soon. [{TimeRemaining}] seconds remaining.\n";
        out << "RequippedArmor=I wore my disguise armor again. I think they did not suspect anything.\n";
        out.close();
        logger::info("Created default notifications INI: {}", g_path.string());
    }

    void Load() {
        g_messages.clear();
        g_path = std::filesystem::path("Data") / "SKSE" / "Plugins" / "SimpleDisguiseSystem_Notifications.ini";

        if (!std::filesystem::exists(g_path)) {
            CreateDefault();
        }

        std::ifstream in(g_path);
        if (!in.is_open()) {
            logger::error("Could not open notifications INI");
            return;
        }

        std::string line;
        std::string section;

        while (std::getline(in, line)) {
            if (!line.empty() && static_cast<unsigned char>(line[0]) == 0xEF) {
                line.erase(0, 3);
            }
            line = Trim(line);
            if (line.empty() || line[0] == ';' || line[0] == '#') continue;

            if (line.front() == '[' && line.back() == ']') {
                section = Trim(line.substr(1, line.size() - 2));
                continue;
            }
            if (section != "Notifications") continue;

            auto eq = line.find('=');
            if (eq == std::string::npos) continue;

            auto key = Trim(line.substr(0, eq));
            auto value = Trim(line.substr(eq + 1));
            g_messages[key] = value;
        }

        logger::info("Loaded {} notification strings", g_messages.size());
    }

    static std::string Lookup(const std::string& key) {
        auto it = g_messages.find(key);
        if (it != g_messages.end() && !it->second.empty()) {
            return it->second;
        }
        return {};
    }

    static void ShowRaw(const std::string& text) {
        if (!Configuration::EnableNotifications) return;
        if (text.empty()) return;

        // Debug.Notification — SE 52050 / AE 52933 (Address Library)
        using func_t = void (*)(const char*, const char*, bool);
        static REL::Relocation<func_t> func{RELOCATION_ID(52050, 52933)};
        func(text.c_str(), nullptr, true);
    }

    void Show(const std::string& key) { ShowRaw(Lookup(key)); }

    void ShowDisguiseOn(const std::vector<std::string>& factionEditorIDs) {
        auto text = Lookup("DisguiseOn");
        if (text.empty()) return;

        std::string joined;
        for (size_t i = 0; i < factionEditorIDs.size(); ++i) {
            if (i > 0) joined += ", ";
            joined += factionEditorIDs[i];
        }

        const std::string token = "{factions}";
        auto pos = text.find(token);
        if (pos != std::string::npos) {
            text.replace(pos, token.size(), joined);
        }
        ShowRaw(text);
    }

    void ShowItemTaken(int remaining) {
        auto text = Lookup("ItemTaken");
        if (text.empty()) return;

        const std::string token = "{remaining}";
        auto pos = text.find(token);
        if (pos != std::string::npos) {
            text.replace(pos, token.size(), std::to_string(remaining));
        }
        ShowRaw(text);
    }

    void ShowRemovedArmor(int timeRemainingSeconds) {
        auto text = Lookup("RemovedArmor");
        if (text.empty()) {
            text = "I removed my disguise armor. They may become suspicious soon. [{TimeRemaining}] seconds remaining.";
        }

        const std::string token = "{TimeRemaining}";
        auto pos = text.find(token);
        if (pos != std::string::npos) {
            text.replace(pos, token.size(), std::to_string(timeRemainingSeconds));
        }
        ShowRaw(text);
    }

    void ShowRequippedArmor() {
        auto text = Lookup("RequippedArmor");
        if (text.empty()) {
            text = "I wore my disguise armor again. I think they did not suspect anything.";
        }
        ShowRaw(text);
    }
}