#pragma once

#include "Config.h"
#include <nlohmann/json.hpp>

namespace gxr {

struct GalaxyXRCoreSettingsIssues {
    bool invalidToggle = false;
    bool invalidRenderWidth = false;
    bool invalidRenderHeight = false;
};

// Apply valid fields to the existing defaults. Callers decide whether invalid
// input disables the feature or leaves its defaults in effect.
inline GalaxyXRCoreSettingsIssues ReadGalaxyXRCoreSettings(
    const nlohmann::json& section, GalaxyXrConfig& config)
{
    GalaxyXRCoreSettingsIssues issues;
    const auto readToggle = [&](const char* key, bool& setting) {
        const auto value = section.find(key);
        if (value == section.end()) return;
        if (value->is_boolean())
            setting = value->get<bool>();
        else
            issues.invalidToggle = true;
    };
    readToggle("nativeIdentity", config.nativeIdentity);
    readToggle("nativeInputProfile", config.nativeInputProfile);
    readToggle("nativeResolution", config.nativeResolution);
    readToggle("controllerBypass", config.controllerBypass);
    readToggle("gameLinkLayout", config.gameLinkLayout);

    const auto readDimension = [&](const char* key, int& setting) {
        const auto value = section.find(key);
        if (value == section.end()) return false;
        if (!value->is_number_integer() || *value < 1 || *value > 16384)
            return true;
        setting = value->get<int>();
        return false;
    };
    issues.invalidRenderWidth = readDimension("renderWidth", config.renderWidth);
    issues.invalidRenderHeight = readDimension("renderHeight", config.renderHeight);
    return issues;
}

} // namespace gxr
