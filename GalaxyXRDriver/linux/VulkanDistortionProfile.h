#pragma once

#include "../src/Distortion/StreamFrameDistortionMath.h"

#include <nlohmann/json.hpp>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <optional>

namespace gxr {

// Read the same portable JSON profile exported by the Companion and camera tools.
inline std::optional<StreamFrameConfig> ReadVulkanDistortionProfile(const std::filesystem::path& path)
{
    std::ifstream file(path);
    if (!file) return std::nullopt;
    const auto root = nlohmann::json::parse(file, nullptr, false);
    if (!root.is_object()) return std::nullopt;
    try {
        if (root.value("type", "") != std::string("streamFrameDistortionProfile")
            || root.value("centersOnly", false))
            return std::nullopt;
        const auto version = root.value("version", 1);
        if (version != 1 && version != 2) return std::nullopt;
        const auto& distortion = root.at("distortion");
        StreamFrameConfig settings;
        settings.k1 = root.value("k1", 0.0);
        settings.k2 = root.value("k2", 0.0);
        settings.centerOffsetXLeft = root.value("centerOffsetXLeft", 0.0);
        settings.centerOffsetXRight = root.value("centerOffsetXRight", 0.0);
        settings.centerOffsetY = root.value("centerOffsetY", 0.0);
        auto& profile = settings.distortion;
        profile.mode = distortion.value("mode", "k1k2");
        if (profile.mode != "k1k2" && profile.mode != "spline") return std::nullopt;
        profile.gain = distortion.value("gain", 1.0);
        profile.perEye = distortion.value("perEye", false);
        profile.perAxis = distortion.value("perAxis", false);
        profile.segments = distortion.value("segments", 1);
        const auto points = [](const nlohmann::json& curve) {
            std::vector<StreamFrameDistortionPoint> result;
            if (const auto knots = curve.find("points"); knots != curve.end()) {
                if (!knots->is_array()) throw std::invalid_argument("Distortion points must be an array");
                for (const auto& knot : *knots)
                    result.push_back({knot.at("r").get<double>(), knot.at("scale").get<double>()});
            }
            return result;
        };
        profile.points = points(distortion);
        if (const auto curves = distortion.find("curves"); curves != distortion.end()) {
            if (!curves->is_object()) return std::nullopt;
            for (const auto& [name, curve] : curves->items())
                profile.curves.emplace(name, StreamFrameCurve{curve.value("k1", 0.0),
                    curve.value("k2", 0.0), points(curve)});
        }
        if (const auto map = distortion.find("map"); map != distortion.end() && !map->is_null()) {
            auto& target = profile.map;
            target.enable = map->value("enable", true);
            target.cols = map->value("cols", 0);
            target.rows = map->value("rows", 0);
            target.left = map->value("left", std::vector<double>{});
            target.right = map->value("right", std::vector<double>{});
        }
        return settings;
    } catch (const nlohmann::json::exception&) {
        return std::nullopt;
    } catch (const std::invalid_argument&) {
        return std::nullopt;
    }
}

// The Vulkan warp reads a bounds-normalized inverse UV grid per eye.
constexpr int kDistortionGridSize = 256;
using DistortionUv = std::array<float, 2>;

inline std::vector<DistortionUv> BakeVulkanDistortionGrid(const StreamFrameConfig& settings,
    double aspect, int eye)
{
    using namespace stream_distortion;
    if ((eye != 0 && eye != 1) || !std::isfinite(aspect) || aspect <= 0) return {};
    const auto& profile = settings.distortion;
    const int segments = EffectiveSegments(settings);
    const int count = segments > 1 ? segments : (profile.perAxis ? 2 : 1);
    struct Curve {
        double k1, k2;
        std::vector<StreamFrameDistortionPoint> knots;
    };
    std::vector<Curve> curves;
    for (int index = 0; index < count; ++index) {
        const auto effective = ResolveCurve(settings,
            profile.perEye ? eye : (segments > 1 ? 0 : -1),
            segments == 1 && profile.perAxis ? index : -1, segments > 1 ? index : -1);
        auto& curve = curves.emplace_back(Curve{effective.k1, effective.k2, *effective.points});
        std::sort(curve.knots.begin(), curve.knots.end(), [](const auto& a, const auto& b) { return a.r < b.r; });
    }
    const auto scale = [&](int row, double radiusSquared) {
        radiusSquared = std::min(radiusSquared, 1.0);
        const auto& curve = curves[row];
        if (profile.mode == "spline") return EvaluateDistortionCurve(curve.knots, std::sqrt(radiusSquared));
        return 1.0 + radiusSquared * (curve.k1 + radiusSquared * curve.k2);
    };
    const auto& map = profile.map;
    std::vector<float> displacement;
    if (map.enable)
        UpsampleDisplacement(eye == 0 ? map.left : map.right, map.cols, map.rows,
            profile.gain, kDistortionGridSize, displacement);
    const double centerX = 0.5 + (eye == 0 ? settings.centerOffsetXLeft : settings.centerOffsetXRight);
    const double centerY = 0.5 + settings.centerOffsetY;
    constexpr double pi = 3.14159265358979323846;
    std::vector<DistortionUv> result(kDistortionGridSize * kDistortionGridSize);
    for (int y = 0; y < kDistortionGridSize; ++y) {
        const double v = double(y) / (kDistortionGridSize - 1);
        const double dy = (v - centerY) * aspect;
        for (int x = 0; x < kDistortionGridSize; ++x) {
            const double u = double(x) / (kDistortionGridSize - 1);
            const double dx = u - centerX;
            const double r2 = dx * dx + dy * dy;
            double radial;
            if (segments > 1) {
                const double row = (std::atan2(dy, dx) / (2 * pi) + 1) * segments - 0.5;
                const int index = int(std::floor(row));
                const double blend = 0.5 - 0.5 * std::cos((row - index) * pi);
                radial = scale(index % segments, r2) * (1 - blend)
                    + scale((index + 1) % segments, r2) * blend;
            } else if (profile.perAxis) {
                const double horizontal = dx * dx / std::max(r2, 1e-9);
                radial = scale(0, r2) * horizontal + scale(1, r2) * (1 - horizontal);
            } else {
                radial = scale(0, r2);
            }
            const double factor = 1.0 + profile.gain * (radial - 1.0);
            const auto index = size_t(y) * kDistortionGridSize + x;
            const double sampleU = centerX + dx * factor + (displacement.empty() ? 0 : displacement[2 * index]);
            const double sampleV = centerY + dy / aspect * factor + (displacement.empty() ? 0 : displacement[2 * index + 1]);
            result[index] = {float(sampleU), float(sampleV)};
            if (!std::isfinite(result[index][0]) || !std::isfinite(result[index][1])) return {};
        }
    }
    return result;
}

} // namespace gxr
