#pragma once

#include <nlohmann/json.hpp>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>

namespace gxr {

struct VulkanColorSettings {
    float brightness = 1, saturation = 1, contrast = 1, gamma = 2.2f, vibrance = 0;
    float midpoint = 0.5f;
    uint32_t linearContrast = 0;

    bool Neutral() const
    {
        return brightness == 1 && saturation == 1 && contrast == 1 && gamma == 2.2f && vibrance == 0;
    }
};
static_assert(sizeof(VulkanColorSettings) == 28);

inline std::optional<VulkanColorSettings> ReadSavedVulkanColor(const std::filesystem::path& path)
{
    std::ifstream file(path);
    if (!file) return std::nullopt;
    const auto root = nlohmann::json::parse(file, nullptr, false);
    if (!root.is_object()) return std::nullopt;
    const auto toggle = root.find("linuxImageProcessing");
    if (toggle == root.end() || !toggle->is_object()) return std::nullopt;
    const auto enabled = toggle->find("enabled");
    if (enabled == toggle->end() || !enabled->is_boolean() || !enabled->get<bool>()) return std::nullopt;

    const auto section = root.find("streamFrame");
    VulkanColorSettings result;
    if (section == root.end()) return result;
    if (!section->is_object()) return std::nullopt;
    const auto read = [&](const char* key, float& value, double minimum, double maximum, float scale = 1) {
        const auto item = section->find(key);
        if (item == section->end()) return true;
        if (!item->is_number()) return false;
        const double raw = item->get<double>();
        if (!std::isfinite(raw) || raw < minimum || raw > maximum) return false;
        value = static_cast<float>(raw * scale);
        return true;
    };
    if (!read("brightness", result.brightness, 0.01, 4)
        || !read("saturation", result.saturation, 0, 100, 0.02f)
        || !read("contrast", result.contrast, 0, 100, 0.02f)
        || !read("gamma", result.gamma, 0.5, 10)
        || !read("vibrance", result.vibrance, -100, 100, 0.01f)
        || !read("contrastMidpoint", result.midpoint, 0, 100, 0.01f))
        return std::nullopt;
    const auto linear = section->find("contrastLinear");
    if (linear != section->end()) {
        if (!linear->is_boolean()) return std::nullopt;
        result.linearContrast = linear->get<bool>();
    }
    return result;
}

inline std::optional<VulkanColorSettings> ReadVulkanColorSettings()
{
    // The diagnostic launcher can use a separate set of values for a single run.
    VulkanColorSettings result;
    bool overridden = false;
    const auto read = [&](const char* key, float& value, float minimum, float maximum) {
        const char* raw = std::getenv(key);
        if (!raw) return true;
        overridden = true;
        char* end = nullptr;
        const float parsed = std::strtof(raw, &end);
        if (end == raw || *end || !std::isfinite(parsed) || parsed < minimum || parsed > maximum) return false;
        value = parsed;
        return true;
    };
    if (!read("GXR_VULKAN_COLOR_BRIGHTNESS", result.brightness, 0, 4)
        || !read("GXR_VULKAN_COLOR_SATURATION", result.saturation, 0, 2)
        || !read("GXR_VULKAN_COLOR_CONTRAST", result.contrast, 0, 2)
        || !read("GXR_VULKAN_COLOR_GAMMA", result.gamma, 0.5f, 10)
        || !read("GXR_VULKAN_COLOR_VIBRANCE", result.vibrance, -1, 1))
        return std::nullopt;
    if (overridden) return result;
    if (const char* path = std::getenv("GXR_VULKAN_COLOR_SETTINGS"); path && *path)
        return ReadSavedVulkanColor(path);
    const char* home = std::getenv("HOME");
    if (!home || !*home) return std::nullopt;
    return ReadSavedVulkanColor(std::filesystem::path(home) / ".config/GalaxyXR/CustomHeadset/settings.json");
}

} // namespace gxr
