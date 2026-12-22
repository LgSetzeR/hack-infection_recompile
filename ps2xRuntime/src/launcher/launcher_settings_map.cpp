// See launcher_settings_map.h.
#include "launcher_settings_map.h"

#include "runtime/ps2_settings.h"

#include <sstream>

namespace launcher
{
    bool truthy(const std::string &v)
    {
        return v == "true" || v == "1" || v == "on" || v == "yes";
    }

    std::string jsonString(const std::string &v)
    {
        std::string out = "\"";
        for (char c : v)
        {
            if (c == '"' || c == '\\')
                out += '\\';
            if (c == '\n')
                out += "\\n";
            else if (static_cast<unsigned char>(c) >= 0x20)
                out += c;
        }
        return out + "\"";
    }

    namespace
    {
        const char *kindName(ps2x::settings::Kind kind)
        {
            using ps2x::settings::Kind;
            switch (kind)
            {
            case Kind::Bool: return "bool";
            case Kind::Choice: return "choice";
            case Kind::Number: return "number";
            case Kind::Path: return "path";
            case Kind::Keys: return "keys";
            }
            return "text";
        }

        std::string list(const std::vector<std::string> &items)
        {
            std::string out = "[";
            for (size_t i = 0; i < items.size(); ++i)
                out += (i ? "," : "") + jsonString(items[i]);
            return out + "]";
        }
    }

    std::string pageValues(const SettingGet &get)
    {
        std::ostringstream js;
        js << "schema:[";
        bool first = true;
        for (const ps2x::settings::Definition &d : ps2x::settings::definitions())
        {
            js << (first ? "" : ",") << "{id:" << jsonString(std::string(d.section) + "." + d.key)
               << ",label:" << jsonString(d.label) << ",help:" << jsonString(d.help ? d.help : "")
               << ",kind:\"" << kindName(d.kind) << "\",def:" << jsonString(d.defaultValue ? d.defaultValue : "")
               << ",choices:" << list(d.choices) << ",labels:" << list(d.choiceLabels) << ",min:" << d.minimum
               << ",max:" << d.maximum << ",auto:" << (d.autoLabel ? jsonString(d.autoLabel) : std::string("null"))
               << ",live:" << (d.live ? "true" : "false") << ",available:[";
            for (size_t i = 0; i < d.choiceAvailable.size(); ++i)
                js << (i ? "," : "") << (d.choiceAvailable[i] ? "true" : "false");
            js << "]}";
            first = false;
        }
        js << "],values:" << valuesJson(get);
        return js.str();
    }

    std::string valuesJson(const SettingGet &get)
    {
        std::ostringstream js;
        js << "{";
        bool first = true;
        for (const ps2x::settings::Definition &d : ps2x::settings::definitions())
        {
            js << (first ? "" : ",") << jsonString(std::string(d.section) + "." + d.key) << ":"
               << jsonString(get(d.section, d.key, d.defaultValue ? d.defaultValue : ""));
            first = false;
        }
        js << "}";
        return js.str();
    }

    void applyPageValues(const std::map<std::string, std::string> &values, const SettingSet &set)
    {
        for (const ps2x::settings::Definition &d : ps2x::settings::definitions())
        {
            const auto found = values.find(std::string(d.section) + "." + d.key);
            if (found != values.end())
                set(d.section, d.key, found->second);
        }
    }
}
