#include "openvr_driver.h"

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {

void Check(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

//! @brief Serves the OpenVR interfaces used by the packaged driver.
class Runtime final : public vr::IVRDriverContext, public vr::IVRDriverManager, public vr::IVRProperties,
                      public vr::IVRDriverLog, public vr::IVRServerDriverHost {
public:
    static constexpr vr::DriverHandle_t kVrlink = 53;
    static constexpr vr::DriverHandle_t kOtherDriver = 21;
    bool provideHost = true;
    bool neutralEnabled = false;
    bool rejectControllerType = false;
    unsigned renderCalls = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    std::array<vr::TrackedDevicePose_t, 5> poses{};

    void Seed(vr::TrackedDeviceIndex_t index, vr::ETrackedDeviceClass type, vr::DriverHandle_t parent,
        const char* serial, const char* model)
    {
        const auto container = TrackedDeviceToPropertyContainer(index);
        vr::CVRPropertyHelpers props(this);
        props.SetUint64Property(container, vr::Prop_ParentDriver_Uint64, parent);
        props.SetStringProperty(container, vr::Prop_SerialNumber_String, serial);
        props.SetStringProperty(container, vr::Prop_ModelNumber_String, model);
        props.SetInt32Property(container, vr::Prop_DeviceClass_Int32, type);
        props.SetStringProperty(container, vr::Prop_InputProfilePath_String, "{original}/input/old.json");
        poses[index].bDeviceIsConnected = true;
    }

    std::string Get(vr::TrackedDeviceIndex_t index, vr::ETrackedDeviceProperty property)
    {
        return vr::CVRPropertyHelpers(this).GetStringProperty(TrackedDeviceToPropertyContainer(index), property);
    }

    void Set(vr::TrackedDeviceIndex_t index, vr::ETrackedDeviceProperty property, const char* value)
    {
        vr::CVRPropertyHelpers(this).SetStringProperty(TrackedDeviceToPropertyContainer(index), property, value);
    }

    void* GetGenericInterface(const char* name, vr::EVRInitError* error) override
    {
        *error = vr::VRInitError_None;
        if (std::strcmp(name, vr::IVRServerDriverHost_Version) == 0 && provideHost)
            return static_cast<vr::IVRServerDriverHost*>(this);
        if (std::strcmp(name, vr::IVRDriverManager_Version) == 0)
            return static_cast<vr::IVRDriverManager*>(this);
        if (std::strcmp(name, vr::IVRProperties_Version) == 0)
            return static_cast<vr::IVRProperties*>(this);
        if (std::strcmp(name, vr::IVRDriverLog_Version) == 0)
            return static_cast<vr::IVRDriverLog*>(this);
        *error = vr::VRInitError_Init_InterfaceNotFound;
        return nullptr;
    }

    vr::DriverHandle_t GetDriverHandle() override { return 61; }
    uint32_t GetDriverCount() const override { return 1; }
    uint32_t GetDriverName(vr::DriverId_t, char* name, uint32_t size) override
    {
        constexpr char neutral[] = "CustomHeadsetOpenVR";
        if (size >= sizeof(neutral))
            std::memcpy(name, neutral, sizeof(neutral));
        return sizeof(neutral);
    }
    vr::DriverHandle_t GetDriverHandle(const char* name) override
    {
        return std::strcmp(name, "vrlink") == 0 ? kVrlink : vr::k_ulInvalidDriverHandle;
    }
    bool IsEnabled(vr::DriverId_t) const override { return neutralEnabled; }

    vr::PropertyContainerHandle_t TrackedDeviceToPropertyContainer(vr::TrackedDeviceIndex_t index) override
    {
        return index + 100;
    }

    vr::ETrackedPropertyError ReadPropertyBatch(vr::PropertyContainerHandle_t container,
        vr::PropertyRead_t* batch, uint32_t count) override
    {
        auto result = vr::TrackedProp_Success;
        for (uint32_t i = 0; i < count; ++i) {
            auto& entry = batch[i];
            const auto property = properties_.find({container, entry.prop});
            if (property == properties_.end()) {
                entry.eError = vr::TrackedProp_UnknownProperty;
            } else {
                const auto& value = property->second;
                entry.unRequiredBufferSize = static_cast<uint32_t>(value.bytes.size());
                entry.unTag = value.tag;
                entry.eError = vr::TrackedProp_BufferTooSmall;
                if (entry.unBufferSize >= value.bytes.size()) {
                    std::memcpy(entry.pvBuffer, value.bytes.data(), value.bytes.size());
                    entry.eError = vr::TrackedProp_Success;
                }
            }
            if (entry.eError != vr::TrackedProp_Success)
                result = entry.eError;
        }
        return result;
    }

    vr::ETrackedPropertyError WritePropertyBatch(vr::PropertyContainerHandle_t container,
        vr::PropertyWrite_t* batch, uint32_t count) override
    {
        for (uint32_t i = 0; i < count; ++i) {
            auto& entry = batch[i];
            if (rejectControllerType && entry.prop == vr::Prop_ControllerType_String) {
                entry.eError = vr::TrackedProp_PermissionDenied;
                return entry.eError;
            }
            const auto key = std::make_pair(container, entry.prop);
            if (entry.writeType == vr::PropertyWrite_Erase)
                properties_.erase(key);
            else {
                const auto* bytes = static_cast<const char*>(entry.pvBuffer);
                properties_[key] = {entry.unTag, {bytes, bytes + entry.unBufferSize}};
            }
            entry.eError = vr::TrackedProp_Success;
        }
        return vr::TrackedProp_Success;
    }

    const char* GetPropErrorNameFromEnum(vr::ETrackedPropertyError) override { return ""; }
    void Log(const char*) override {}

    bool TrackedDeviceAdded(const char*, vr::ETrackedDeviceClass, vr::ITrackedDeviceServerDriver*) override { return false; }
    void TrackedDevicePoseUpdated(uint32_t, const vr::DriverPose_t&, uint32_t) override {}
    void VsyncEvent(double) override {}
    void VendorSpecificEvent(uint32_t, vr::EVREventType, const vr::VREvent_Data_t&, double) override {}
    bool IsExiting() override { return false; }
    bool PollNextEvent(vr::VREvent_t*, uint32_t) override { return false; }
    void GetRawTrackedDevicePoses(float, vr::TrackedDevicePose_t* output, uint32_t count) override
    {
        for (uint32_t index = 0; index < count && index < poses.size(); ++index)
            output[index] = poses[index];
    }
    void RequestRestart(const char*, const char*, const char*, const char*) override {}
    uint32_t GetFrameTimings(vr::Compositor_FrameTiming*, uint32_t) override { return 0; }
    void SetDisplayEyeToHead(uint32_t, const vr::HmdMatrix34_t&, const vr::HmdMatrix34_t&) override {}
    void SetDisplayProjectionRaw(uint32_t, const vr::HmdRect2_t&, const vr::HmdRect2_t&) override {}
    void SetRecommendedRenderTargetSize(uint32_t device, uint32_t renderWidth, uint32_t renderHeight) override
    {
        Check(device == vr::k_unTrackedDeviceIndex_Hmd, "render override targeted a non-HMD device");
        ++renderCalls;
        width = renderWidth;
        height = renderHeight;
    }

private:
    struct Property {
        vr::PropertyTypeTag_t tag;
        std::vector<char> bytes;
    };
    std::map<std::pair<vr::PropertyContainerHandle_t, vr::ETrackedDeviceProperty>, Property> properties_;
};

void Poll(vr::IServerTrackedDeviceProvider& driver)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(270));
    driver.RunFrame();
}

void WriteSettings(const std::filesystem::path& path, const char* contents)
{
    std::ofstream file(path);
    file << contents;
    Check(file.good(), "failed to prepare isolated settings");
}

} // namespace

int main(int argc, char** argv)
{
    Check(argc == 3, "expected module path and isolated test home");
    const auto config = std::filesystem::path(argv[2]) / ".config/GalaxyXR/CustomHeadset/settings.json";
    std::filesystem::create_directories(config.parent_path());
    Check(setenv("HOME", argv[2], 1) == 0, "failed to isolate the test home");
    WriteSettings(config, "{}");

    auto* module = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    Check(module, module ? "" : dlerror());
    using Factory = void* (*)(const char*, int*);
    auto factory = reinterpret_cast<Factory>(dlsym(module, "HmdDriverFactory"));
    Check(factory != nullptr, "native SteamVR factory export missing");
    int code = vr::VRInitError_None;
    Check(!factory("IServerTrackedDeviceProvider_005", &code)
            && code == vr::VRInitError_Init_InterfaceNotFound,
        "driver accepted the wrong OpenVR provider ABI");
    auto* provider = static_cast<vr::IServerTrackedDeviceProvider*>(
        factory(vr::IServerTrackedDeviceProvider_Version, &code));
    Check(provider && code == vr::VRInitError_None, "driver factory rejected the supported ABI");

    Runtime runtime;
    runtime.provideHost = false;
    Check(provider->Init(&runtime) == vr::VRInitError_Init_InterfaceNotFound, "driver accepted a missing host interface");
    runtime.provideHost = true;
    Check(provider->Init(&runtime) == vr::VRInitError_None, "driver failed to initialize");

    runtime.Seed(0, vr::TrackedDeviceClass_HMD, Runtime::kOtherDriver, "non-vrlink", "xrvst2ue");
    provider->RunFrame();
    Check(runtime.Get(0, vr::Prop_ModelNumber_String) == "xrvst2ue" && runtime.renderCalls == 0,
        "driver changed a headset owned by another driver");

    runtime.Seed(0, vr::TrackedDeviceClass_HMD, Runtime::kVrlink, "quest", "Quest 3");
    runtime.Seed(1, vr::TrackedDeviceClass_Controller, Runtime::kVrlink, "SamsungVST-Controller-Left", "GXR controller");
    Poll(*provider);
    Check(runtime.renderCalls == 0 && runtime.Get(1, vr::Prop_ControllerType_String).empty(),
        "driver changed a non-Galaxy session");

    runtime.Seed(0, vr::TrackedDeviceClass_HMD, Runtime::kVrlink, "galaxy", "xrvst2ue");
    runtime.Seed(2, vr::TrackedDeviceClass_Controller, Runtime::kOtherDriver, "index", "Index");
    runtime.Seed(3, vr::TrackedDeviceClass_Controller, Runtime::kVrlink, "VRLINKQ_Hand_Left", "Hand");
    runtime.Seed(4, vr::TrackedDeviceClass_GenericTracker, Runtime::kOtherDriver, "tundra", "Tracker");
    vr::CVRPropertyHelpers(&runtime).SetInt32Property(runtime.TrackedDeviceToPropertyContainer(1),
        vr::Prop_ControllerRoleHint_Int32, vr::TrackedControllerRole_LeftHand);
    Poll(*provider);
    Check(runtime.Get(0, vr::Prop_ModelNumber_String) == "Galaxy XR", "native HMD identity missing");
    Check(runtime.Get(0, vr::Prop_ManufacturerName_String) == "Samsung", "native manufacturer missing");
    Check(runtime.Get(0, vr::Prop_InputProfilePath_String) == "{GalaxyXRNative}/input/galaxy_xr_hmd_profile.json",
        "native HMD input profile missing");
    Check(runtime.renderCalls == 1 && runtime.width == 3552 && runtime.height == 3840,
        "default render size was not requested");
    Check(runtime.Get(1, vr::Prop_ControllerType_String) == "galaxy_xr_controller"
            && runtime.Get(1, vr::Prop_RenderModelName_String) == "{GalaxyXRNative}/rendermodels/vst_controller_left",
        "native physical controller profile and model missing");
    for (unsigned index : {2u, 3u, 4u})
        Check(runtime.Get(index, vr::Prop_InputProfilePath_String) == "{original}/input/old.json",
            "driver changed a hand, tracker, or Index controller");

    Poll(*provider);
    Check(runtime.renderCalls == 1, "driver kept resetting render size during a connected session");
    runtime.Set(0, vr::Prop_ManufacturerName_String, "New owner value");
    runtime.poses[0].bDeviceIsConnected = false;
    Poll(*provider);
    Check(runtime.Get(0, vr::Prop_ModelNumber_String) == "xrvst2ue"
            && runtime.Get(0, vr::Prop_ManufacturerName_String) == "New owner value"
            && runtime.Get(1, vr::Prop_ControllerType_String).empty(),
        "disconnect did not restore only the driver's own writes");
    runtime.poses[0].bDeviceIsConnected = true;
    Poll(*provider);
    Check(runtime.renderCalls == 2, "driver did not reapply render size on reconnect");
    runtime.Set(0, vr::Prop_ModelNumber_String, "Quest 3");
    Poll(*provider);
    Check(runtime.Get(0, vr::Prop_ModelNumber_String) == "Quest 3"
            && runtime.Get(0, vr::Prop_InputProfilePath_String) == "{original}/input/old.json"
            && runtime.Get(1, vr::Prop_ControllerType_String).empty(),
        "a different model reusing the container inherited overrides");
    provider->Cleanup();

    runtime.rejectControllerType = true;
    runtime.Seed(0, vr::TrackedDeviceClass_HMD, Runtime::kVrlink, "galaxy", "xrvst2ue");
    WriteSettings(config, R"({"galaxyXr":{"nativeResolution":false}})");
    Check(provider->Init(&runtime) == vr::VRInitError_None, "driver failed to restart");
    provider->RunFrame();
    Check(runtime.Get(1, vr::Prop_InputProfilePath_String) == "{original}/input/old.json",
        "a partial input-profile write left the controller with mismatched bindings");
    provider->Cleanup();
    runtime.rejectControllerType = false;

    WriteSettings(config, R"({"galaxyXr":{"nativeIdentity":false,"nativeInputProfile":false,"controllerBypass":true,"renderWidth":3400,"renderHeight":3600}})");
    runtime.Seed(0, vr::TrackedDeviceClass_HMD, Runtime::kVrlink, "galaxy", "xrvst2ue");
    Check(provider->Init(&runtime) == vr::VRInitError_None, "driver failed to reload settings on restart");
    provider->RunFrame();
    Check(runtime.renderCalls == 3 && runtime.width == 3400 && runtime.height == 3600, "custom render size ignored");
    Check(runtime.Get(0, vr::Prop_ModelNumber_String) == "xrvst2ue"
            && runtime.Get(0, vr::Prop_InputProfilePath_String) == "{original}/input/old.json"
            && runtime.Get(1, vr::Prop_ControllerType_String).empty(), "driver ignored the feature switches");
    provider->Cleanup();

    for (const char* settings : {
             R"({"galaxyXr":{"renderWidth":18446744073709551615}})",
             R"({"galaxyXr":{"nativeResolution":false}})",
             R"({"galaxyXr":{"nativeResolution":"invalid"}})",
             R"({"galaxyXr":{"vrlinkExtraKeys":{"overrideRenderWidth":{"i":3200}}}})",
             "invalid JSON"}) {
        WriteSettings(config, settings);
        Check(provider->Init(&runtime) == vr::VRInitError_None, "driver failed to start for a disabled render request");
        provider->RunFrame();
        Check(runtime.renderCalls == 3, "driver ignored an invalid, disabled, or expert override");
        provider->Cleanup();
    }
    WriteSettings(config, "{}");
    runtime.neutralEnabled = true;
    Check(provider->Init(&runtime) == vr::VRInitError_None, "driver failed to start in neutral lockout mode");
    provider->RunFrame();
    Check(runtime.renderCalls == 3 && runtime.Get(0, vr::Prop_ModelNumber_String) == "xrvst2ue",
        "GalaxyXRNative changed devices while the neutral companion was enabled");
    provider->Cleanup();

    Runtime fallbackRuntime;
    Check(provider->Init(&fallbackRuntime) == vr::VRInitError_None, "driver failed to start for missing-model test");
    fallbackRuntime.Seed(0, vr::TrackedDeviceClass_HMD, Runtime::kVrlink, "generic", "");
    fallbackRuntime.Set(0, vr::Prop_DriverVersion_String, "SL,qvlclient;quest3;2.0.25.2532");
    Poll(*provider);
    Check(fallbackRuntime.Get(0, vr::Prop_ModelNumber_String).empty() && fallbackRuntime.renderCalls == 0,
        "generic Steam Link headset was misidentified as Galaxy XR");
    fallbackRuntime.Set(0, vr::Prop_DriverVersion_String, "SL,qvlclient;xrvst2ue;2.0.25.2532");
    Poll(*provider);
    Check(fallbackRuntime.Get(0, vr::Prop_ModelNumber_String) == "Galaxy XR"
            && fallbackRuntime.Get(0, vr::Prop_ManufacturerName_String) == "Samsung"
            && fallbackRuntime.renderCalls == 1,
        "Galaxy XR client with missing HMD model was not identified");
    fallbackRuntime.poses[0].bDeviceIsConnected = false;
    Poll(*provider);
    Check(fallbackRuntime.Get(0, vr::Prop_ModelNumber_String).empty()
            && fallbackRuntime.Get(0, vr::Prop_ManufacturerName_String).empty(),
        "missing-model Galaxy XR identity was not restored on disconnect");
    fallbackRuntime.Seed(0, vr::TrackedDeviceClass_HMD, Runtime::kVrlink, "other", "Quest 3");
    fallbackRuntime.Set(0, vr::Prop_DriverVersion_String, "SL,qvlclient;xrvst2ue;2.0.25.2532");
    Poll(*provider);
    Check(fallbackRuntime.Get(0, vr::Prop_ModelNumber_String) == "Quest 3"
            && fallbackRuntime.renderCalls == 1,
        "conflicting HMD model was overwritten by Galaxy XR identity");
    provider->Cleanup();

    Runtime gameLinkRuntime;
    WriteSettings(config, R"({"galaxyXr":{"nativeInputProfile":false,"gameLinkLayout":true}})");
    gameLinkRuntime.Seed(0, vr::TrackedDeviceClass_HMD, Runtime::kVrlink, "galaxy", "xrvst2ue");
    gameLinkRuntime.Seed(1, vr::TrackedDeviceClass_Controller, Runtime::kVrlink, "SamsungVST-Controller-Left", "Left");
    gameLinkRuntime.Seed(2, vr::TrackedDeviceClass_Controller, Runtime::kVrlink, "VRLINKQ_Hand_Left", "Hand");
    Check(provider->Init(&gameLinkRuntime) == vr::VRInitError_None, "driver failed to start with Game Link bindings");
    provider->RunFrame();
    Check(gameLinkRuntime.Get(1, vr::Prop_ControllerType_String) == "samsung_touch"
            && gameLinkRuntime.Get(1, vr::Prop_InputProfilePath_String)
                == "{GalaxyXRNative}/input/samsung_touch/samsung_touch_profile.json"
            && gameLinkRuntime.Get(0, vr::Prop_InputProfilePath_String) == "{original}/input/old.json"
            && gameLinkRuntime.Get(2, vr::Prop_InputProfilePath_String) == "{original}/input/old.json",
        "Game Link profile was not restricted to physical Galaxy XR controllers");
    Poll(*provider);
    Check(gameLinkRuntime.Get(1, vr::Prop_ControllerType_String) == "samsung_touch"
            && gameLinkRuntime.renderCalls == 1,
        "applying the public identity invalidated a legacy Galaxy XR session");
    provider->Cleanup();
    Check(gameLinkRuntime.Get(1, vr::Prop_ControllerType_String).empty()
            && gameLinkRuntime.Get(1, vr::Prop_InputProfilePath_String) == "{original}/input/old.json",
        "Game Link controller bindings were not restored on cleanup");

    WriteSettings(config, R"({"galaxyXr":{"controllerBypass":true,"gameLinkLayout":true}})");
    Check(provider->Init(&gameLinkRuntime) == vr::VRInitError_None, "driver failed to restart with controller bypass");
    provider->RunFrame();
    Check(gameLinkRuntime.Get(1, vr::Prop_ControllerType_String).empty(),
        "Game Link bindings overrode controller bypass");
    provider->Cleanup();

    Check(dlclose(module) == 0, "driver could not unload");
    std::cout << "Linux OpenVR factory, Galaxy XR admission, native profiles, render size and restoration passed\n";
}
