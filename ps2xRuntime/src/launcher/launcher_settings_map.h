// The launcher page <-> the game's settings. The same page (launcher_assets/launcher.html) is the launcher
// (hack_launcher.cpp, reading settings.ini with launcher::Ini) and the in-game menu (ps2_ingame_menu.cpp, reading the game's
// live ps2x::settings). Both hand the page the game's own list of settings (ps2x::settings::definitions(): labels, help,
// choices, defaults) with the current values, and take back "section.key=value" lines, so the two can never disagree.
#pragma once

#include <functional>
#include <map>
#include <string>

namespace launcher
{
    // Reads [section] key, `fallback` when absent.
    using SettingGet = std::function<std::string(const char *section, const char *key, const char *fallback)>;
    using SettingSet = std::function<void(const char *section, const char *key, const std::string &value)>;

    bool truthy(const std::string &value);
    std::string jsonString(const std::string &value);

    // The page's starting values as a JavaScript object literal body: schema:[...],values:{"section.key":"value",...}
    // (no braces around it, so callers add their own fields).
    // The values alone, {"section.key":"value",...}.
    std::string valuesJson(const SettingGet &get);
    std::string pageValues(const SettingGet &get);

    // The page's "section.key=value" lines into the settings; keys that are not settings are ignored.
    void applyPageValues(const std::map<std::string, std::string> &values, const SettingSet &set);
}
