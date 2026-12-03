#pragma once

#include "openvr_driver.h"
#include <string_view>

namespace gxr::identity {

inline constexpr char kOriginalModel[] = "xrvst2ue";
inline constexpr char kModel[] = "Galaxy XR";
inline constexpr char kManufacturer[] = "Samsung";
inline constexpr std::string_view kSteamLinkClientPrefix = "SL,qvlclient;xrvst2ue;";

// Windows uses this only to corroborate an independently verified handshake.
inline bool CorroboratesOriginalModel(std::string_view model)
{
    return model.empty() || model == kOriginalModel;
}

// The polling provider can also see the identity it already published.
inline bool MatchesPolledHeadset(std::string_view model, std::string_view driverVersion)
{
    return model == kOriginalModel
        || ((model.empty() || model == kModel)
            && driverVersion.substr(0, kSteamLinkClientPrefix.size()) == kSteamLinkClientPrefix);
}

inline bool HasVrlinkParent(vr::CVRPropertyHelpers& properties,
    vr::PropertyContainerHandle_t container, vr::DriverHandle_t vrlink,
    vr::ETrackedPropertyError* errorOut = nullptr)
{
    auto error = vr::TrackedProp_InvalidContainer;
    uint64_t parent = 0;
    if (container != vr::k_ulInvalidPropertyContainer)
        parent = properties.GetUint64Property(container, vr::Prop_ParentDriver_Uint64, &error);
    if (errorOut)
        *errorOut = error;
    return error == vr::TrackedProp_Success
        && vrlink != vr::k_ulInvalidDriverHandle && parent == vrlink;
}

struct ControllerInputIdentity {
    const char* profilePath;
    const char* controllerType;
};

inline ControllerInputIdentity ControllerInputProfile(bool gameLink)
{
    if (gameLink)
        return {"/input/samsung_touch/samsung_touch_profile.json", "samsung_touch"};
    return {"/input/galaxy_xr_controller_profile.json", "galaxy_xr_controller"};
}

template <typename WriteProperty>
bool ApplyHmdIdentity(WriteProperty write)
{
    const bool model = write(vr::Prop_ModelNumber_String, kModel);
    const bool manufacturer = write(vr::Prop_ManufacturerName_String, kManufacturer);
    return model || manufacturer;
}

} // namespace gxr::identity
