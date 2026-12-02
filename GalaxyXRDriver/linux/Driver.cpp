#include "openvr_driver.h"
#include <nlohmann/json.hpp>

#include "../src/Config/Config.h"
#include "../src/Driver/GalaxyLinkEpoch.h"

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

namespace {

constexpr auto kPollInterval = std::chrono::milliseconds(250);
constexpr auto kHmdProfile = "{GalaxyXRNative}/input/galaxy_xr_hmd_profile.json";
constexpr auto kControllerProfile = "{GalaxyXRNative}/input/galaxy_xr_controller_profile.json";
constexpr auto kReadyIcon = "{GalaxyXRNative}/icons/galaxy_xr/headset_galaxy_xr_status_ready.png";
constexpr auto kGalaxyXrClientVersionPrefix = "SL,qvlclient;xrvst2ue;";

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

bool IsGalaxyXrModel(const std::string& model, const std::string& driverVersion)
{
    if (model == gxr::galaxylink::kOriginalModel)
        return true;
    // Recent VRLink sessions report xrvst2ue in the client version but leave
    // the public HMD model unset. The client identity must match exactly at
    // the model boundary; never infer Galaxy XR from a generic Steam Link HMD.
    return (model.empty() || model == "Galaxy XR")
        && driverVersion.rfind(kGalaxyXrClientVersionPrefix, 0) == 0;
}

struct Settings {
    GalaxyXrConfig values;
    bool valid = true;
};

//! @brief Reads the native identity, input and render options from the shared Companion settings.
//!
//! The file is read at startup. Invalid values never trigger a replacement render size.
Settings ReadSettings()
{
    Settings settings;
    const char* home = std::getenv("HOME");
    if (!home || !*home)
        return settings;

    const auto path = std::filesystem::path(home) / ".config/GalaxyXR/CustomHeadset/settings.json";
    std::error_code fileError;
    if (!std::filesystem::exists(path, fileError)) {
        settings.valid = !fileError;
        return settings;
    }

    std::ifstream file(path);
    const auto root = json::parse(file, nullptr, false);
    if (!root.is_object()) {
        settings.valid = false;
        return settings;
    }
    const auto section = root.find("galaxyXr");
    if (section == root.end())
        return settings;
    if (!section->is_object()) {
        settings.valid = false;
        return settings;
    }

    auto& config = settings.values;
    for (const auto& [key, field] : {
             std::pair{"nativeIdentity", &config.nativeIdentity},
             std::pair{"nativeInputProfile", &config.nativeInputProfile},
             std::pair{"nativeResolution", &config.nativeResolution},
             std::pair{"controllerBypass", &config.controllerBypass}}) {
        const auto value = section->find(key);
        if (value == section->end())
            continue;
        if (!value->is_boolean()) {
            settings.valid = false;
            return settings;
        }
        *field = value->get<bool>();
    }

    for (const auto& [key, field] : {
             std::pair{"renderWidth", &config.renderWidth},
             std::pair{"renderHeight", &config.renderHeight}}) {
        const auto value = section->find(key);
        if (value == section->end())
            continue;
        if (value->is_number_integer() && *value >= 1 && *value <= 16384)
            *field = value->get<int>();
        else
            config.nativeResolution = false;
    }

    // shortcut: the OpenVR setter updates both axes together. Leave both to VRLink if
    // the user supplied any expert render dimension, until both live axes can be read.
    const auto extras = section->find("vrlinkExtraKeys");
    if (extras != section->end() && extras->is_object()
        && (extras->contains("renderWidth") || extras->contains("renderHeight")
            || extras->contains("overrideRenderWidth") || extras->contains("overrideRenderHeight")))
        config.nativeResolution = false;
    return settings;
}

struct PropertyChange {
    vr::ETrackedDeviceProperty key{};
    std::optional<std::string> original;
    std::string applied;
};

struct Device {
    vr::PropertyContainerHandle_t container = vr::k_ulInvalidPropertyContainer;
    std::string serial;
    std::array<PropertyChange, 4> changes;
    std::size_t changeCount = 0;
};

//! @brief Applies Galaxy XR properties through the public SteamVR driver interfaces.
//!
//! Admission requires the original Galaxy XR model and VRLink ownership. Controller
//! updates are restricted to physical Galaxy XR controllers in an admitted session.
class Provider final : public vr::IServerTrackedDeviceProvider {
public:
    vr::EVRInitError Init(vr::IVRDriverContext* context) override
    {
        if (!context)
            return vr::VRInitError_Init_InterfaceNotFound;
        host_ = Interface<vr::IVRServerDriverHost>(context, vr::IVRServerDriverHost_Version);
        manager_ = Interface<vr::IVRDriverManager>(context, vr::IVRDriverManager_Version);
        log_ = Interface<vr::IVRDriverLog>(context, vr::IVRDriverLog_Version);
        auto* rawProperties = Interface<vr::IVRProperties>(context, vr::IVRProperties_Version);
        if (!host_ || !manager_ || !rawProperties)
            return vr::VRInitError_Init_InterfaceNotFound;
        properties_.emplace(rawProperties);
        try {
            settings_ = ReadSettings();
        } catch (const std::exception&) {
            settings_.valid = false;
        }
        nextPoll_ = {};
        reportedModel_.clear();
        for (vr::DriverId_t index = 0; index < manager_->GetDriverCount(); ++index) {
            char name[128]{};
            manager_->GetDriverName(index, name, sizeof(name));
            name[sizeof(name) - 1] = '\0';
            if (std::strcmp(name, "CustomHeadsetOpenVR") == 0 && manager_->IsEnabled(index)) {
                settings_.valid = false;
                Log("GalaxyXRNative overrides disabled while CustomHeadsetOpenVR is enabled");
                return vr::VRInitError_None;
            }
        }
        Log(settings_.valid ? "Linux companion loaded; waiting for a Galaxy XR VRLink session"
                            : "Invalid Companion settings; Linux overrides disabled");
        return vr::VRInitError_None;
    }

    void Cleanup() override
    {
        if (properties_) {
            for (auto& device : devices_)
                Restore(device);
        }
        properties_.reset();
        host_ = nullptr;
        manager_ = nullptr;
        log_ = nullptr;
    }

    const char* const* GetInterfaceVersions() override { return vr::k_InterfaceVersions; }
    bool ShouldBlockStandbyMode() override { return false; }
    void EnterStandby() override {}
    void LeaveStandby() override {}

    void RunFrame() override
    {
        const auto now = Clock::now();
        if (!properties_ || !settings_.valid || now < nextPoll_)
            return;
        nextPoll_ = now + kPollInterval;

        const auto vrlink = manager_->GetDriverHandle("vrlink");
        std::array<vr::TrackedDevicePose_t, vr::k_unMaxTrackedDeviceCount> poses{};
        host_->GetRawTrackedDevicePoses(0, poses.data(), static_cast<uint32_t>(poses.size()));

        auto& headset = devices_[vr::k_unTrackedDeviceIndex_Hmd];
        const auto headsetContainer = ConnectedContainer(vr::k_unTrackedDeviceIndex_Hmd,
            poses[vr::k_unTrackedDeviceIndex_Hmd], vrlink);
        const auto headsetSerial = Serial(headsetContainer);
        if (headset.container != headsetContainer || headset.serial != headsetSerial)
            Restore(headset);
        const auto model = headsetSerial.empty() ? std::string()
            : properties_->GetStringProperty(headsetContainer, vr::Prop_ModelNumber_String);
        const auto driverVersion = headsetSerial.empty() ? std::string()
            : properties_->GetStringProperty(headsetContainer, vr::Prop_DriverVersion_String);
        const bool galaxyModel = IsGalaxyXrModel(model, driverVersion);
        if (headset.container != vr::k_ulInvalidPropertyContainer
            && !galaxyModel)
            Restore(headset);

        if (headset.container == vr::k_ulInvalidPropertyContainer
            && !headsetSerial.empty()
            && galaxyModel) {
            headset.container = headsetContainer;
            headset.serial = headsetSerial;
            ApplyHeadset(headset);
        }
        if (headset.container == vr::k_ulInvalidPropertyContainer && reportedModel_ != model) {
            reportedModel_ = model;
            const auto message = "Ignoring VRLink headset model '" + model + "'; client version did not identify xrvst2ue";
            Log(message.c_str());
        }

        for (vr::TrackedDeviceIndex_t index = 1; index < poses.size(); ++index) {
            auto& controller = devices_[index];
            const auto container = headset.container != vr::k_ulInvalidPropertyContainer
                    && !settings_.values.controllerBypass
                ? ConnectedContainer(index, poses[index], vrlink)
                : vr::k_ulInvalidPropertyContainer;
            const auto serial = Serial(container);
            if (controller.container != container || controller.serial != serial)
                Restore(controller);
            if (controller.container == vr::k_ulInvalidPropertyContainer && IsPhysicalController(container, serial)) {
                controller.container = container;
                controller.serial = serial;
                ApplyController(controller);
            }
        }
    }

private:
    template <typename T>
    static T* Interface(vr::IVRDriverContext* context, const char* version)
    {
        vr::EVRInitError error = vr::VRInitError_None;
        auto* object = context->GetGenericInterface(version, &error);
        return error == vr::VRInitError_None ? static_cast<T*>(object) : nullptr;
    }

    void Log(const char* message) const
    {
        if (log_)
            log_->Log(message);
    }

    //! @brief Returns a connected device container only when SteamVR says VRLink owns it.
    //! @param[in] index The SteamVR tracked-device index.
    //! @param[in] pose The current connection state.
    //! @param[in] vrlink The runtime handle of Valve's VRLink driver.
    vr::PropertyContainerHandle_t ConnectedContainer(vr::TrackedDeviceIndex_t index,
        const vr::TrackedDevicePose_t& pose, vr::DriverHandle_t vrlink) const
    {
        if (!pose.bDeviceIsConnected || vrlink == vr::k_ulInvalidDriverHandle)
            return vr::k_ulInvalidPropertyContainer;
        const auto container = properties_->TrackedDeviceToPropertyContainer(index);
        if (container == vr::k_ulInvalidPropertyContainer)
            return container;
        vr::ETrackedPropertyError error;
        const auto parent = properties_->GetUint64Property(container, vr::Prop_ParentDriver_Uint64, &error);
        return error == vr::TrackedProp_Success && parent == vrlink ? container : vr::k_ulInvalidPropertyContainer;
    }

    std::string Serial(vr::PropertyContainerHandle_t container) const
    {
        if (container == vr::k_ulInvalidPropertyContainer)
            return {};
        return properties_->GetStringProperty(container, vr::Prop_SerialNumber_String);
    }

    bool IsPhysicalController(vr::PropertyContainerHandle_t container, const std::string& serial) const
    {
        return container != vr::k_ulInvalidPropertyContainer
            && serial.rfind("SamsungVST-Controller", 0) == 0
            && properties_->GetInt32Property(container, vr::Prop_DeviceClass_Int32) == vr::TrackedDeviceClass_Controller;
    }

    //! @brief Records a property write so a later disconnect can undo only the driver's own change.
    //! @param[in,out] device The admitted SteamVR device and its revert records.
    //! @param[in] key The string property to update.
    //! @param[in] value The requested Galaxy XR property value.
    bool Set(Device& device, vr::ETrackedDeviceProperty key, const char* value)
    {
        if (device.changeCount == device.changes.size())
            return false;
        vr::ETrackedPropertyError error;
        auto original = properties_->GetStringProperty(device.container, key, &error);
        if (error == vr::TrackedProp_Success && original == value)
            return true;
        if (error != vr::TrackedProp_Success && error != vr::TrackedProp_UnknownProperty)
            return false;
        PropertyChange change{key, error == vr::TrackedProp_Success
                ? std::optional<std::string>(std::move(original)) : std::nullopt, value};
        if (properties_->SetStringProperty(device.container, key, value) != vr::TrackedProp_Success) {
            Log("SteamVR rejected a Galaxy XR property update");
            return false;
        }
        device.changes[device.changeCount++] = std::move(change);
        return true;
    }

    void UndoChanges(Device& device, std::size_t first)
    {
        while (device.changeCount > first) {
            const auto& change = device.changes[--device.changeCount];
            if (properties_->GetStringProperty(device.container, change.key) != change.applied)
                continue;
            const auto result = change.original
                ? properties_->SetStringProperty(device.container, change.key, change.original->c_str())
                : properties_->EraseProperty(device.container, change.key);
            if (result != vr::TrackedProp_Success)
                Log("SteamVR rejected restoration of a Galaxy XR property");
        }
    }

    //! @brief Restores properties if the same device still owns the container and the written value matches.
    //! @param[in,out] device The device whose recorded overrides are being released.
    void Restore(Device& device)
    {
        if (device.changeCount && Serial(device.container) == device.serial) {
            const auto vrlink = manager_->GetDriverHandle("vrlink");
            vr::ETrackedPropertyError error;
            const auto parent = properties_->GetUint64Property(device.container, vr::Prop_ParentDriver_Uint64, &error);
            if (vrlink != vr::k_ulInvalidDriverHandle && error == vr::TrackedProp_Success && parent == vrlink)
                UndoChanges(device, 0);
        }
        device = {};
    }

    void ApplyHeadset(Device& device)
    {
        const auto& config = settings_.values;
        Log("Admitted original xrvst2ue headset from VRLink");
        if (config.nativeIdentity) {
            Set(device, vr::Prop_ModelNumber_String, "Galaxy XR");
            Set(device, vr::Prop_ManufacturerName_String, "Samsung");
            Set(device, vr::Prop_NamedIconPathDeviceReady_String, kReadyIcon);
        }
        if (config.nativeInputProfile)
            Set(device, vr::Prop_InputProfilePath_String, kHmdProfile);
        if (config.nativeResolution) {
            host_->SetRecommendedRenderTargetSize(vr::k_unTrackedDeviceIndex_Hmd,
                static_cast<uint32_t>(config.renderWidth), static_cast<uint32_t>(config.renderHeight));
            const auto message = "Requested " + std::to_string(config.renderWidth) + " x "
                + std::to_string(config.renderHeight) + " per eye from SteamVR";
            Log(message.c_str());
        }
    }

    void ApplyController(Device& device)
    {
        const auto role = properties_->GetInt32Property(device.container, vr::Prop_ControllerRoleHint_Int32);
        if (settings_.values.nativeIdentity && role == vr::TrackedControllerRole_LeftHand)
            Set(device, vr::Prop_RenderModelName_String, "{GalaxyXRNative}/rendermodels/vst_controller_left");
        if (settings_.values.nativeIdentity && role == vr::TrackedControllerRole_RightHand)
            Set(device, vr::Prop_RenderModelName_String, "{GalaxyXRNative}/rendermodels/vst_controller_right");
        if (settings_.values.nativeInputProfile) {
            const auto first = device.changeCount;
            if (!Set(device, vr::Prop_InputProfilePath_String, kControllerProfile)
                || !Set(device, vr::Prop_ControllerType_String, "galaxy_xr_controller"))
                UndoChanges(device, first);
        }
    }

    vr::IVRServerDriverHost* host_ = nullptr;
    vr::IVRDriverManager* manager_ = nullptr;
    vr::IVRDriverLog* log_ = nullptr;
    // The OpenVR SDK requires a mutable property helper even for property reads.
    mutable std::optional<vr::CVRPropertyHelpers> properties_;
    Settings settings_;
    std::string reportedModel_;
    Clock::time_point nextPoll_{};
    std::array<Device, vr::k_unMaxTrackedDeviceCount> devices_{};
};

Provider provider;

} // namespace

//! @brief Returns the SteamVR server provider for the exact supported interface version.
//! @param[in] interfaceName The interface requested by vrserver.
//! @param[out] returnCode The OpenVR status if the caller supplied a status pointer.
extern "C" __attribute__((visibility("default"))) void* HmdDriverFactory(const char* interfaceName, int* returnCode)
{
    const bool supported = interfaceName && std::strcmp(interfaceName, vr::IServerTrackedDeviceProvider_Version) == 0;
    if (returnCode)
        *returnCode = supported ? vr::VRInitError_None : vr::VRInitError_Init_InterfaceNotFound;
    return supported ? &provider : nullptr;
}
