// Explicit diagnostic layer with an opt-in GPU color pass.
#include <vulkan/vk_layer.h>
#include "VulkanColorPass.h"
#include "VulkanEncoderStatus.h"

#include <atomic>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <memory>
#include <unordered_map>
#include <sys/stat.h>

namespace {
struct DeviceDispatch {
    VkDevice device;
    PFN_vkGetDeviceProcAddr next;
    std::shared_ptr<gxr::VulkanColorPass> color;
    std::shared_ptr<gxr::VulkanEncoderStatus> encoder;
};

std::mutex dispatchMutex;
std::unordered_map<void*, PFN_vkGetInstanceProcAddr> instances;
std::unordered_map<void*, DeviceDispatch> devices;
std::atomic<unsigned> remaining{12000};
std::atomic<unsigned> geometryRemaining{12000};

const char* EncoderSnapshotPath()
{
    static const char* const path = []() -> const char* {
        const char* output = std::getenv("GXR_VULKAN_ENCODER_STATUS");
        if (!output || !*output) return nullptr;
        FILE* comm = std::fopen("/proc/self/comm", "r");
        if (!comm) return nullptr;
        char name[32]{};
        bool server = std::fgets(name, sizeof(name), comm) && std::strcmp(name, "vrserver\n") == 0;
        std::fclose(comm);
        return server ? output : nullptr;
    }();
    return path;
}

template<class Handle>
void* DispatchKey(Handle handle)
{
    return *reinterpret_cast<void* const*>(handle);
}

template<class Handle>
uintptr_t Id(Handle handle)
{
    return reinterpret_cast<uintptr_t>(handle);
}

template<class Handle>
DeviceDispatch DeviceFor(Handle handle)
{
    std::lock_guard<std::mutex> lock(dispatchMutex);
    return devices.at(DispatchKey(handle));
}

template<class Function>
Function Load(DeviceDispatch dispatch, const char* name)
{
    return reinterpret_cast<Function>(dispatch.next(dispatch.device, name));
}

FILE* TraceOutput()
{
    static FILE* const output = []() -> FILE* {
        const char* target = std::getenv("GXR_VULKAN_TRACE_PROCESS");
        if (target && *target) {
            char name[64]{};
            FILE* file = std::fopen("/proc/self/comm", "r");
            if (!file) return nullptr;
            const bool read = std::fgets(name, sizeof(name), file) != nullptr;
            std::fclose(file);
            name[std::strcspn(name, "\n")] = '\0';
            const bool geometry = std::strcmp(target, "stereo") == 0;
            if (!read || (!geometry && std::strcmp(name, target) != 0)
                || (geometry && std::strcmp(name, "vrserver") != 0 && std::strcmp(name, "vrcompositor") != 0))
                return nullptr;
            if (geometry) {
                const char* directory = std::getenv("GXR_VULKAN_TRACE_DIRECTORY");
                if (!directory || !*directory) return nullptr;
                const auto path = std::filesystem::path(directory) / (std::string(name) + ".log");
                return std::fopen(path.c_str(), "a");
            }
        }
        const char* path = std::getenv("GXR_VULKAN_TRACE_FILE");
        return path && *path ? std::fopen(path, "a") : stderr;
    }();
    return output;
}

template<class... Args>
void TraceWithLimit(std::atomic<unsigned>& limit, const char* format, Args... args)
{
    FILE* output = TraceOutput();
    if (!output) return;
    auto left = limit.load(std::memory_order_relaxed);
    while (left && !limit.compare_exchange_weak(left, left - 1, std::memory_order_relaxed)) {}
    if (!left) return;
    char message[512];
    std::snprintf(message, sizeof(message), format, args...);
    std::fprintf(output, "[GalaxyXR Vulkan trace] %s\n", message);
    std::fflush(output);
}

template<class... Args>
void Trace(const char* format, Args... args)
{
    TraceWithLimit(remaining, format, args...);
}

bool GeometryTraceEnabled()
{
    static const bool enabled = [] {
        const char* target = std::getenv("GXR_VULKAN_TRACE_PROCESS");
        return target && std::strcmp(target, "stereo") == 0 && TraceOutput();
    }();
    return enabled;
}

template<class... Args>
void TraceGeometry(const char* format, Args... args)
{
    if (GeometryTraceEnabled()) TraceWithLimit(geometryRemaining, format, args...);
}

template<class LoaderInfo>
LoaderInfo* LoaderLink(const void* chain, VkStructureType type)
{
    for (auto* info = static_cast<const VkBaseInStructure*>(chain); info; info = info->pNext) {
        if (info->sType != type) continue;
        auto* link = reinterpret_cast<const LoaderInfo*>(info);
        if (link->function == VK_LAYER_LINK_INFO) return const_cast<LoaderInfo*>(link);
    }
    return nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* info,
    const VkAllocationCallbacks* allocator, VkInstance* instance)
{
    auto* link = LoaderLink<VkLayerInstanceCreateInfo>(info->pNext, VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO);
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    const auto next = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    const auto create = reinterpret_cast<PFN_vkCreateInstance>(next(nullptr, "vkCreateInstance"));
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    const auto result = create(info, allocator, instance);
    if (result == VK_SUCCESS) {
        std::lock_guard<std::mutex> lock(dispatchMutex);
        instances[DispatchKey(*instance)] = next;
        Trace("instance=%" PRIxPTR, Id(*instance));
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL DestroyInstance(VkInstance instance, const VkAllocationCallbacks* allocator)
{
    PFN_vkGetInstanceProcAddr next;
    {
        std::lock_guard<std::mutex> lock(dispatchMutex);
        const auto key = DispatchKey(instance);
        next = instances.at(key);
        instances.erase(key);
    }
    reinterpret_cast<PFN_vkDestroyInstance>(next(instance, "vkDestroyInstance"))(instance, allocator);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* info,
    const VkAllocationCallbacks* allocator, VkDevice* device)
{
    auto* link = LoaderLink<VkLayerDeviceCreateInfo>(info->pNext, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO);
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    const auto nextInstance = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    const auto nextDevice = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    const auto create = reinterpret_cast<PFN_vkCreateDevice>(nextInstance(nullptr, "vkCreateDevice"));
    if (!create) return VK_ERROR_INITIALIZATION_FAILED;
    const auto result = create(physical, info, allocator, device);
    if (result == VK_SUCCESS) {
        std::lock_guard<std::mutex> lock(dispatchMutex);
        auto& dispatch = devices[DispatchKey(*device)];
        dispatch = {*device, nextDevice, {}, {}};
        if (const auto output = EncoderSnapshotPath())
            dispatch.encoder = std::make_shared<gxr::VulkanEncoderStatus>(output);
        char name[32]{};
        if (FILE* comm = std::fopen("/proc/self/comm", "r")) {
            const bool read = std::fgets(name, sizeof(name), comm);
            std::fclose(comm);
            if (read && std::strcmp(name, "vrserver\n") == 0 && std::getenv("GXR_VULKAN_COLOR_SHADER")) {
                const auto settings = gxr::ReadVulkanColorSettings();
                if (settings && !settings->Neutral())
                    dispatch.color = std::make_shared<gxr::VulkanColorPass>(*device, nextDevice, *settings);
            }
        }
        for (uint32_t i = 0; i < info->queueCreateInfoCount; ++i)
            Trace("device=%" PRIxPTR " queue-family=%u count=%u", Id(*device),
                info->pQueueCreateInfos[i].queueFamilyIndex, info->pQueueCreateInfos[i].queueCount);
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks* allocator)
{
    auto dispatch = DeviceFor(device);
    {
        std::lock_guard<std::mutex> lock(dispatchMutex);
        devices.erase(DispatchKey(device));
    }
    dispatch.color.reset();
    Load<PFN_vkDestroyDevice>(dispatch, "vkDestroyDevice")(device, allocator);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateImage(VkDevice device, const VkImageCreateInfo* info,
    const VkAllocationCallbacks* allocator, VkImage* image)
{
    const auto dispatch = DeviceFor(device);
    auto next = Load<PFN_vkCreateImage>(dispatch, "vkCreateImage");
    const auto result = next(device, info, allocator, image);
    if (result == VK_SUCCESS && dispatch.color) dispatch.color->Image(*image, *info);
    if (result == VK_SUCCESS)
        Trace("device=%" PRIxPTR " image=%" PRIxPTR " format=%d extent=%ux%u layers=%u usage=%#x sharing=%d",
            Id(device), Id(*image), int(info->format), info->extent.width, info->extent.height,
            info->arrayLayers, info->usage, int(info->sharingMode));
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateImageView(VkDevice device, const VkImageViewCreateInfo* info,
    const VkAllocationCallbacks* allocator, VkImageView* view)
{
    const auto dispatch = DeviceFor(device);
    auto next = Load<PFN_vkCreateImageView>(dispatch, "vkCreateImageView");
    const auto result = next(device, info, allocator, view);
    if (result == VK_SUCCESS && dispatch.color) dispatch.color->View(*view, *info);
    if (result == VK_SUCCESS)
        Trace("device=%" PRIxPTR " view=%" PRIxPTR " image=%" PRIxPTR " format=%d aspect=%#x base-layer=%u layers=%u",
            Id(device), Id(*view), Id(info->image), int(info->format), info->subresourceRange.aspectMask,
            info->subresourceRange.baseArrayLayer, info->subresourceRange.layerCount);
    return result;
}

VKAPI_ATTR void VKAPI_CALL DestroyImage(VkDevice device, VkImage image, const VkAllocationCallbacks* allocator)
{
    const auto dispatch = DeviceFor(device);
    if (dispatch.color) dispatch.color->DestroyImage(image);
    Load<PFN_vkDestroyImage>(dispatch, "vkDestroyImage")(device, image, allocator);
}

VKAPI_ATTR void VKAPI_CALL DestroyImageView(VkDevice device, VkImageView view, const VkAllocationCallbacks* allocator)
{
    const auto dispatch = DeviceFor(device);
    if (dispatch.color) dispatch.color->DestroyView(view);
    Load<PFN_vkDestroyImageView>(dispatch, "vkDestroyImageView")(device, view, allocator);
}

VKAPI_ATTR VkResult VKAPI_CALL AllocateMemory(VkDevice device, const VkMemoryAllocateInfo* info,
    const VkAllocationCallbacks* allocator, VkDeviceMemory* memory)
{
    const auto allocate = Load<PFN_vkAllocateMemory>(DeviceFor(device), "vkAllocateMemory");
    if (!GeometryTraceEnabled()) return allocate(device, info, allocator, memory);
    const VkImportMemoryFdInfoKHR* import = nullptr;
    for (auto* link = static_cast<const VkBaseInStructure*>(info->pNext); link; link = link->pNext)
        if (link->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR)
            import = reinterpret_cast<const VkImportMemoryFdInfoKHR*>(link);
    struct stat metadata{};
    const bool imported = import && fstat(import->fd, &metadata) == 0;
    const auto result = allocate(device, info, allocator, memory);
    if (result == VK_SUCCESS && imported)
        TraceGeometry("device=%" PRIxPTR " import-memory=%" PRIxPTR " handle-type=%#x inode=%ju:%ju",
            Id(device), Id(*memory), unsigned(import->handleType), uintmax_t(metadata.st_dev), uintmax_t(metadata.st_ino));
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL GetMemoryFdKHR(VkDevice device, const VkMemoryGetFdInfoKHR* info, int* fd)
{
    const auto result = Load<PFN_vkGetMemoryFdKHR>(DeviceFor(device), "vkGetMemoryFdKHR")(device, info, fd);
    struct stat metadata{};
    if (GeometryTraceEnabled() && result == VK_SUCCESS && fstat(*fd, &metadata) == 0)
        TraceGeometry("device=%" PRIxPTR " export-memory=%" PRIxPTR " handle-type=%#x inode=%ju:%ju",
            Id(device), Id(info->memory), unsigned(info->handleType), uintmax_t(metadata.st_dev), uintmax_t(metadata.st_ino));
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL BindImageMemory(VkDevice device, VkImage image, VkDeviceMemory memory, VkDeviceSize offset)
{
    const auto result = Load<PFN_vkBindImageMemory>(DeviceFor(device), "vkBindImageMemory")(device, image, memory, offset);
    if (result == VK_SUCCESS)
        TraceGeometry("device=%" PRIxPTR " bind-image=%" PRIxPTR " memory=%" PRIxPTR " offset=%" PRIu64,
            Id(device), Id(image), Id(memory), uint64_t(offset));
    return result;
}

VkResult BindImageMemoryInfo(VkDevice device, uint32_t count, const VkBindImageMemoryInfo* infos, const char* name)
{
    const auto result = Load<PFN_vkBindImageMemory2>(DeviceFor(device), name)(device, count, infos);
    if (result == VK_SUCCESS)
        for (uint32_t i = 0; i < count; ++i)
            TraceGeometry("device=%" PRIxPTR " bind-image=%" PRIxPTR " memory=%" PRIxPTR " offset=%" PRIu64,
                Id(device), Id(infos[i].image), Id(infos[i].memory), uint64_t(infos[i].memoryOffset));
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL BindImageMemory2(VkDevice device, uint32_t count, const VkBindImageMemoryInfo* infos)
{
    return BindImageMemoryInfo(device, count, infos, "vkBindImageMemory2");
}

VKAPI_ATTR VkResult VKAPI_CALL BindImageMemory2KHR(VkDevice device, uint32_t count, const VkBindImageMemoryInfo* infos)
{
    return BindImageMemoryInfo(device, count, infos, "vkBindImageMemory2KHR");
}

VKAPI_ATTR VkResult VKAPI_CALL CreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo* info,
    const VkAllocationCallbacks* allocator, VkFramebuffer* framebuffer)
{
    const auto result = Load<PFN_vkCreateFramebuffer>(DeviceFor(device), "vkCreateFramebuffer")(
        device, info, allocator, framebuffer);
    if (result == VK_SUCCESS && !(info->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT))
        for (uint32_t i = 0; i < info->attachmentCount; ++i)
            TraceGeometry("device=%" PRIxPTR " framebuffer=%" PRIxPTR " attachment=%u view=%" PRIxPTR " extent=%ux%u",
                Id(device), Id(*framebuffer), i, Id(info->pAttachments[i]), info->width, info->height);
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* info,
    const VkAllocationCallbacks* allocator, VkShaderModule* shader)
{
    const auto result = Load<PFN_vkCreateShaderModule>(DeviceFor(device), "vkCreateShaderModule")(
        device, info, allocator, shader);
    if (result == VK_SUCCESS && GeometryTraceEnabled()) {
        uint64_t hash = 14695981039346656037ull;
        const auto* code = reinterpret_cast<const uint8_t*>(info->pCode);
        for (size_t i = 0; i < info->codeSize; ++i) {
            hash ^= code[i];
            hash *= 1099511628211ull;
        }
        TraceGeometry("device=%" PRIxPTR " shader=%" PRIxPTR " size=%zu fnv1a=%" PRIx64,
            Id(device), Id(*shader), info->codeSize, hash);
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateGraphicsPipelines(VkDevice device, VkPipelineCache cache,
    uint32_t count, const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks* allocator,
    VkPipeline* pipelines)
{
    const auto result = Load<PFN_vkCreateGraphicsPipelines>(DeviceFor(device), "vkCreateGraphicsPipelines")(
        device, cache, count, infos, allocator, pipelines);
    if (result == VK_SUCCESS && GeometryTraceEnabled())
        for (uint32_t i = 0; i < count; ++i)
            for (uint32_t stage = 0; stage < infos[i].stageCount; ++stage) {
                const auto& shader = infos[i].pStages[stage];
                TraceGeometry("device=%" PRIxPTR " graphics-created=%" PRIxPTR " layout=%" PRIxPTR
                    " stage=%#x shader=%" PRIxPTR " entry=%s",
                    Id(device), Id(pipelines[i]), Id(infos[i].layout), unsigned(shader.stage),
                    Id(shader.module), shader.pName);
            }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateComputePipelines(VkDevice device, VkPipelineCache cache,
    uint32_t count, const VkComputePipelineCreateInfo* infos, const VkAllocationCallbacks* allocator,
    VkPipeline* pipelines)
{
    const auto result = Load<PFN_vkCreateComputePipelines>(DeviceFor(device), "vkCreateComputePipelines")(
        device, cache, count, infos, allocator, pipelines);
    if (result == VK_SUCCESS)
        for (uint32_t i = 0; i < count; ++i)
            TraceGeometry("device=%" PRIxPTR " compute-created=%" PRIxPTR " layout=%" PRIxPTR
                " shader=%" PRIxPTR " entry=%s", Id(device), Id(pipelines[i]), Id(infos[i].layout),
                Id(infos[i].stage.module), infos[i].stage.pName);
    return result;
}

VKAPI_ATTR void VKAPI_CALL CmdBeginRenderPass(VkCommandBuffer command, const VkRenderPassBeginInfo* info,
    VkSubpassContents contents)
{
    TraceGeometry("command=%" PRIxPTR " render-framebuffer=%" PRIxPTR " offset=%d,%d extent=%ux%u",
        Id(command), Id(info->framebuffer), info->renderArea.offset.x, info->renderArea.offset.y,
        info->renderArea.extent.width, info->renderArea.extent.height);
    Load<PFN_vkCmdBeginRenderPass>(DeviceFor(command), "vkCmdBeginRenderPass")(command, info, contents);
}

VKAPI_ATTR void VKAPI_CALL CmdCopyImage(VkCommandBuffer command, VkImage source, VkImageLayout sourceLayout,
    VkImage target, VkImageLayout targetLayout, uint32_t count, const VkImageCopy* regions)
{
    for (uint32_t i = 0; i < count; ++i)
        TraceGeometry("command=%" PRIxPTR " copy=%" PRIxPTR "->%" PRIxPTR " layers=%u->%u offsets=%d,%d->%d,%d extent=%ux%u",
            Id(command), Id(source), Id(target), regions[i].srcSubresource.baseArrayLayer, regions[i].dstSubresource.baseArrayLayer,
            regions[i].srcOffset.x, regions[i].srcOffset.y, regions[i].dstOffset.x, regions[i].dstOffset.y,
            regions[i].extent.width, regions[i].extent.height);
    Load<PFN_vkCmdCopyImage>(DeviceFor(command), "vkCmdCopyImage")(
        command, source, sourceLayout, target, targetLayout, count, regions);
}

VKAPI_ATTR void VKAPI_CALL CmdBlitImage(VkCommandBuffer command, VkImage source, VkImageLayout sourceLayout,
    VkImage target, VkImageLayout targetLayout, uint32_t count, const VkImageBlit* regions, VkFilter filter)
{
    for (uint32_t i = 0; i < count; ++i)
        TraceGeometry("command=%" PRIxPTR " blit=%" PRIxPTR "->%" PRIxPTR " layers=%u->%u"
            " src=%d,%d:%d,%d dst=%d,%d:%d,%d",
            Id(command), Id(source), Id(target), regions[i].srcSubresource.baseArrayLayer, regions[i].dstSubresource.baseArrayLayer,
            regions[i].srcOffsets[0].x, regions[i].srcOffsets[0].y, regions[i].srcOffsets[1].x, regions[i].srcOffsets[1].y,
            regions[i].dstOffsets[0].x, regions[i].dstOffsets[0].y, regions[i].dstOffsets[1].x, regions[i].dstOffsets[1].y);
    Load<PFN_vkCmdBlitImage>(DeviceFor(command), "vkCmdBlitImage")(
        command, source, sourceLayout, target, targetLayout, count, regions, filter);
}

void BeginRendering(VkCommandBuffer command, const VkRenderingInfo* info, const char* name)
{
    for (uint32_t i = 0; i < info->colorAttachmentCount; ++i)
        TraceGeometry("command=%" PRIxPTR " render-view=%" PRIxPTR " offset=%d,%d extent=%ux%u view-mask=%#x",
            Id(command), Id(info->pColorAttachments[i].imageView), info->renderArea.offset.x, info->renderArea.offset.y,
            info->renderArea.extent.width, info->renderArea.extent.height, info->viewMask);
    Load<PFN_vkCmdBeginRendering>(DeviceFor(command), name)(command, info);
}

VKAPI_ATTR void VKAPI_CALL CmdBeginRendering(VkCommandBuffer command, const VkRenderingInfo* info)
{
    BeginRendering(command, info, "vkCmdBeginRendering");
}

VKAPI_ATTR void VKAPI_CALL CmdBeginRenderingKHR(VkCommandBuffer command, const VkRenderingInfo* info)
{
    BeginRendering(command, info, "vkCmdBeginRenderingKHR");
}

VKAPI_ATTR void VKAPI_CALL CmdPushConstants(VkCommandBuffer command, VkPipelineLayout layout,
    VkShaderStageFlags stages, uint32_t offset, uint32_t size, const void* data)
{
    TraceGeometry("command=%" PRIxPTR " push-layout=%" PRIxPTR " stages=%#x offset=%u size=%u",
        Id(command), Id(layout), stages, offset, size);
    Load<PFN_vkCmdPushConstants>(DeviceFor(command), "vkCmdPushConstants")(command, layout, stages, offset, size, data);
}

VKAPI_ATTR VkResult VKAPI_CALL SetDebugUtilsObjectNameEXT(VkDevice device, const VkDebugUtilsObjectNameInfoEXT* info)
{
    if (info->pObjectName)
        TraceGeometry("device=%" PRIxPTR " object-type=%d object=%" PRIx64 " name=%s",
            Id(device), int(info->objectType), info->objectHandle, info->pObjectName);
    return Load<PFN_vkSetDebugUtilsObjectNameEXT>(DeviceFor(device), "vkSetDebugUtilsObjectNameEXT")(device, info);
}

VKAPI_ATTR void VKAPI_CALL CmdBeginDebugUtilsLabelEXT(VkCommandBuffer command, const VkDebugUtilsLabelEXT* label)
{
    if (label->pLabelName)
        TraceGeometry("command=%" PRIxPTR " begin-label=%s", Id(command), label->pLabelName);
    Load<PFN_vkCmdBeginDebugUtilsLabelEXT>(DeviceFor(command), "vkCmdBeginDebugUtilsLabelEXT")(command, label);
}

VKAPI_ATTR void VKAPI_CALL CmdEndDebugUtilsLabelEXT(VkCommandBuffer command)
{
    TraceGeometry("command=%" PRIxPTR " end-label", Id(command));
    Load<PFN_vkCmdEndDebugUtilsLabelEXT>(DeviceFor(command), "vkCmdEndDebugUtilsLabelEXT")(command);
}

VKAPI_ATTR VkResult VKAPI_CALL CreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo* info,
    const VkAllocationCallbacks* allocator, VkPipelineLayout* layout)
{
    const auto dispatch = DeviceFor(device);
    const auto result = Load<PFN_vkCreatePipelineLayout>(dispatch, "vkCreatePipelineLayout")(
        device, info, allocator, layout);
    if (result == VK_SUCCESS) {
        if (dispatch.color) dispatch.color->Layout(*layout, info->setLayoutCount);
        Trace("device=%" PRIxPTR " pipeline-layout=%" PRIxPTR " descriptor-sets=%u push-ranges=%u",
            Id(device), Id(*layout), info->setLayoutCount, info->pushConstantRangeCount);
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL DestroyPipelineLayout(VkDevice device, VkPipelineLayout layout,
    const VkAllocationCallbacks* allocator)
{
    const auto dispatch = DeviceFor(device);
    if (dispatch.color) dispatch.color->DestroyLayout(layout);
    Load<PFN_vkDestroyPipelineLayout>(dispatch, "vkDestroyPipelineLayout")(device, layout, allocator);
}

VKAPI_ATTR VkResult VKAPI_CALL BeginCommandBuffer(VkCommandBuffer command, const VkCommandBufferBeginInfo* info)
{
    const auto dispatch = DeviceFor(command);
    const auto result = Load<PFN_vkBeginCommandBuffer>(dispatch, "vkBeginCommandBuffer")(command, info);
    if (result == VK_SUCCESS && dispatch.color) dispatch.color->Begin(command);
    if (result == VK_SUCCESS && dispatch.encoder) dispatch.encoder->Forget(command);
    return result;
}

VKAPI_ATTR void VKAPI_CALL FreeCommandBuffers(VkDevice device, VkCommandPool pool, uint32_t count,
    const VkCommandBuffer* commands)
{
    const auto dispatch = DeviceFor(device);
    if (dispatch.color)
        for (uint32_t i = 0; i < count; ++i) dispatch.color->Forget(commands[i]);
    if (dispatch.encoder)
        for (uint32_t i = 0; i < count; ++i) dispatch.encoder->Forget(commands[i]);
    Load<PFN_vkFreeCommandBuffers>(dispatch, "vkFreeCommandBuffers")(device, pool, count, commands);
}

VKAPI_ATTR void VKAPI_CALL CmdBindPipeline(VkCommandBuffer command, VkPipelineBindPoint point, VkPipeline pipeline)
{
    const auto dispatch = DeviceFor(command);
    if (point == VK_PIPELINE_BIND_POINT_COMPUTE) {
        if (dispatch.color) dispatch.color->BindPipeline(command, pipeline);
        Trace("command=%" PRIxPTR " compute-pipeline=%" PRIxPTR, Id(command), Id(pipeline));
    }
    if (point == VK_PIPELINE_BIND_POINT_GRAPHICS)
        TraceGeometry("command=%" PRIxPTR " graphics-pipeline=%" PRIxPTR, Id(command), Id(pipeline));
    Load<PFN_vkCmdBindPipeline>(dispatch, "vkCmdBindPipeline")(command, point, pipeline);
}

VKAPI_ATTR void VKAPI_CALL CmdEncodeVideoKHR(VkCommandBuffer command, const VkVideoEncodeInfoKHR* info)
{
    const auto dispatch = DeviceFor(command);
    const auto& src = info->srcPictureResource;
    if (dispatch.encoder) dispatch.encoder->Encode(command, src.codedExtent);
    Trace("device=%" PRIxPTR " command=%" PRIxPTR " encode-view=%" PRIxPTR " extent=%ux%u layer=%u",
        Id(dispatch.device), Id(command), Id(src.imageViewBinding), src.codedExtent.width,
        src.codedExtent.height, src.baseArrayLayer);
    Load<PFN_vkCmdEncodeVideoKHR>(dispatch, "vkCmdEncodeVideoKHR")(command, info);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateVideoSessionKHR(VkDevice device, const VkVideoSessionCreateInfoKHR* info,
    const VkAllocationCallbacks* allocator, VkVideoSessionKHR* session)
{
    const auto dispatch = DeviceFor(device);
    const auto result = Load<PFN_vkCreateVideoSessionKHR>(dispatch, "vkCreateVideoSessionKHR")(
        device, info, allocator, session);
    if (result == VK_SUCCESS) {
        const auto& profile = *info->pVideoProfile;
        if (dispatch.encoder) dispatch.encoder->Create(*session, profile);
        TraceGeometry("device=%" PRIxPTR " video-session=%" PRIxPTR " codec-operation=%#x luma-depth=%#x"
            " chroma-depth=%#x max-extent=%ux%u picture-format=%d",
            Id(device), Id(*session), unsigned(profile.videoCodecOperation), unsigned(profile.lumaBitDepth),
            unsigned(profile.chromaBitDepth), info->maxCodedExtent.width, info->maxCodedExtent.height, int(info->pictureFormat));
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL DestroyVideoSessionKHR(VkDevice device, VkVideoSessionKHR session,
    const VkAllocationCallbacks* allocator)
{
    const auto dispatch = DeviceFor(device);
    if (dispatch.encoder) dispatch.encoder->Destroy(session);
    Load<PFN_vkDestroyVideoSessionKHR>(dispatch, "vkDestroyVideoSessionKHR")(device, session, allocator);
}

void TraceRateControl(VkCommandBuffer command, const void* extensions)
{
    for (auto* info = static_cast<const VkBaseInStructure*>(extensions); info; info = info->pNext) {
        if (info->sType != VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR) continue;
        const auto& rate = *reinterpret_cast<const VkVideoEncodeRateControlInfoKHR*>(info);
        TraceGeometry("command=%" PRIxPTR " video-rate-mode=%#x layers=%u",
            Id(command), unsigned(rate.rateControlMode), rate.layerCount);
        for (uint32_t i = 0; i < rate.layerCount; ++i)
            TraceGeometry("command=%" PRIxPTR " video-rate-layer=%u average-bps=%" PRIu64 " max-bps=%" PRIu64,
                Id(command), i, uint64_t(rate.pLayers[i].averageBitrate), uint64_t(rate.pLayers[i].maxBitrate));
    }
}

VKAPI_ATTR void VKAPI_CALL CmdBeginVideoCodingKHR(VkCommandBuffer command, const VkVideoBeginCodingInfoKHR* info)
{
    const auto dispatch = DeviceFor(command);
    if (GeometryTraceEnabled()) TraceRateControl(command, info->pNext);
    if (dispatch.encoder) dispatch.encoder->Begin(command, *info);
    Load<PFN_vkCmdBeginVideoCodingKHR>(dispatch, "vkCmdBeginVideoCodingKHR")(command, info);
}

VKAPI_ATTR void VKAPI_CALL CmdControlVideoCodingKHR(VkCommandBuffer command, const VkVideoCodingControlInfoKHR* info)
{
    const auto dispatch = DeviceFor(command);
    if (GeometryTraceEnabled()) TraceRateControl(command, info->pNext);
    if (dispatch.encoder) dispatch.encoder->Control(command, *info);
    Load<PFN_vkCmdControlVideoCodingKHR>(dispatch, "vkCmdControlVideoCodingKHR")(command, info);
}

void TraceBarrier(VkCommandBuffer command, VkImage image, VkImageLayout before,
    VkImageLayout after, uint32_t source, uint32_t destination, uint64_t accessBefore, uint64_t accessAfter)
{
    Trace("command=%" PRIxPTR " barrier-image=%" PRIxPTR " layout=%d->%d family=%u->%u access=%" PRIx64 "->%" PRIx64,
        Id(command), Id(image), int(before), int(after), source, destination, accessBefore, accessAfter);
}

VKAPI_ATTR void VKAPI_CALL CmdPipelineBarrier(VkCommandBuffer command, VkPipelineStageFlags src,
    VkPipelineStageFlags dst, VkDependencyFlags flags,
    uint32_t memoryCount, const VkMemoryBarrier* memory, uint32_t bufferCount, const VkBufferMemoryBarrier* buffers,
    uint32_t imageCount, const VkImageMemoryBarrier* images)
{
    const auto dispatch = DeviceFor(command);
    for (uint32_t i = 0; i < imageCount; ++i) {
        const auto& b = images[i];
        TraceBarrier(command, b.image, b.oldLayout, b.newLayout, b.srcQueueFamilyIndex,
            b.dstQueueFamilyIndex, b.srcAccessMask, b.dstAccessMask);
        if (dispatch.color) dispatch.color->Barrier(command, b.image, b.oldLayout, b.newLayout,
            b.srcQueueFamilyIndex, b.dstQueueFamilyIndex, src, dst, b.srcAccessMask, b.dstAccessMask);
    }
    Load<PFN_vkCmdPipelineBarrier>(dispatch, "vkCmdPipelineBarrier")(
        command, src, dst, flags, memoryCount, memory, bufferCount, buffers, imageCount, images);
}

void PipelineBarrier2(VkCommandBuffer command, const VkDependencyInfo* dependency, const char* name)
{
    const auto dispatch = DeviceFor(command);
    for (uint32_t i = 0; i < dependency->imageMemoryBarrierCount; ++i) {
        const auto& b = dependency->pImageMemoryBarriers[i];
        TraceBarrier(command, b.image, b.oldLayout, b.newLayout, b.srcQueueFamilyIndex,
            b.dstQueueFamilyIndex, b.srcAccessMask, b.dstAccessMask);
        if (dispatch.color) dispatch.color->Barrier(command, b.image, b.oldLayout, b.newLayout,
            b.srcQueueFamilyIndex, b.dstQueueFamilyIndex, b.srcStageMask, b.dstStageMask, b.srcAccessMask, b.dstAccessMask);
    }
    Load<PFN_vkCmdPipelineBarrier2>(dispatch, name)(command, dependency);
}

VKAPI_ATTR void VKAPI_CALL CmdPipelineBarrier2(VkCommandBuffer command, const VkDependencyInfo* info)
{
    PipelineBarrier2(command, info, "vkCmdPipelineBarrier2");
}

VKAPI_ATTR void VKAPI_CALL CmdPipelineBarrier2KHR(VkCommandBuffer command, const VkDependencyInfo* info)
{
    PipelineBarrier2(command, info, "vkCmdPipelineBarrier2KHR");
}

VKAPI_ATTR void VKAPI_CALL UpdateDescriptorSets(VkDevice device, uint32_t count,
    const VkWriteDescriptorSet* writes, uint32_t copyCount, const VkCopyDescriptorSet* copies)
{
    for (uint32_t i = 0; i < count; ++i) {
        const auto& write = writes[i];
        if (GeometryTraceEnabled() && write.pBufferInfo
            && (write.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                || write.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)) {
            for (uint32_t j = 0; j < write.descriptorCount; ++j) {
                const auto& buffer = write.pBufferInfo[j];
                TraceGeometry("device=%" PRIxPTR " set=%" PRIxPTR " uniform=%u array=%u descriptor-type=%d"
                    " buffer=%" PRIxPTR " offset=%" PRIu64 " range=%" PRIu64,
                    Id(device), Id(write.dstSet), write.dstBinding, write.dstArrayElement + j,
                    int(write.descriptorType), Id(buffer.buffer), uint64_t(buffer.offset), uint64_t(buffer.range));
            }
        }
        if (!write.pImageInfo || (write.descriptorType != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
            && write.descriptorType != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
            && write.descriptorType != VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)) continue;
        for (uint32_t j = 0; j < write.descriptorCount; ++j) {
            const auto& image = write.pImageInfo[j];
            Trace("device=%" PRIxPTR " set=%" PRIxPTR " binding=%u array=%u descriptor-type=%d view=%" PRIxPTR " layout=%d",
                Id(device), Id(write.dstSet), write.dstBinding, write.dstArrayElement + j,
                int(write.descriptorType), Id(image.imageView), int(image.imageLayout));
        }
    }
    const auto dispatch = DeviceFor(device);
    if (dispatch.color) dispatch.color->WriteSets(count, writes, copyCount, copies);
    Load<PFN_vkUpdateDescriptorSets>(dispatch, "vkUpdateDescriptorSets")(device, count, writes, copyCount, copies);
}

VKAPI_ATTR void VKAPI_CALL CmdBindDescriptorSets(VkCommandBuffer command, VkPipelineBindPoint point,
    VkPipelineLayout layout, uint32_t first, uint32_t count, const VkDescriptorSet* sets,
    uint32_t offsetCount, const uint32_t* offsets)
{
    if (point == VK_PIPELINE_BIND_POINT_COMPUTE)
        for (uint32_t i = 0; i < count; ++i)
            Trace("command=%" PRIxPTR " compute-set[%u]=%" PRIxPTR, Id(command), first + i, Id(sets[i]));
    if (point == VK_PIPELINE_BIND_POINT_GRAPHICS)
        for (uint32_t i = 0; i < count; ++i)
            TraceGeometry("command=%" PRIxPTR " graphics-set[%u]=%" PRIxPTR, Id(command), first + i, Id(sets[i]));
    if (point == VK_PIPELINE_BIND_POINT_GRAPHICS)
        for (uint32_t i = 0; i < offsetCount; ++i)
            TraceGeometry("command=%" PRIxPTR " dynamic-offset[%u]=%u", Id(command), i, offsets[i]);
    const auto dispatch = DeviceFor(command);
    if (dispatch.color && point == VK_PIPELINE_BIND_POINT_COMPUTE)
        dispatch.color->BindSet(command, layout, first, count, sets, offsetCount);
    Load<PFN_vkCmdBindDescriptorSets>(dispatch, "vkCmdBindDescriptorSets")(
        command, point, layout, first, count, sets, offsetCount, offsets);
}

VKAPI_ATTR void VKAPI_CALL CmdDispatch(VkCommandBuffer command, uint32_t x, uint32_t y, uint32_t z)
{
    Trace("command=%" PRIxPTR " dispatch=%ux%ux%u", Id(command), x, y, z);
    const auto dispatch = DeviceFor(command);
    if (dispatch.color && dispatch.color->BeforeDispatch(command, x, y, z)) {
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true, std::memory_order_relaxed))
            std::fprintf(stderr, "[GalaxyXR] experimental Vulkan color pass recorded before VRLink conversion\n");
    }
    Load<PFN_vkCmdDispatch>(dispatch, "vkCmdDispatch")(command, x, y, z);
}

VKAPI_ATTR void VKAPI_CALL GetDeviceQueue(VkDevice device, uint32_t family,
    uint32_t index, VkQueue* queue)
{
    Load<PFN_vkGetDeviceQueue>(DeviceFor(device), "vkGetDeviceQueue")(device, family, index, queue);
    Trace("device=%" PRIxPTR " queue=%" PRIxPTR " family=%u index=%u", Id(device), Id(*queue), family, index);
}

VKAPI_ATTR void VKAPI_CALL GetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* info, VkQueue* queue)
{
    Load<PFN_vkGetDeviceQueue2>(DeviceFor(device), "vkGetDeviceQueue2")(device, info, queue);
    Trace("device=%" PRIxPTR " queue=%" PRIxPTR " family=%u index=%u",
        Id(device), Id(*queue), info->queueFamilyIndex, info->queueIndex);
}

VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit(VkQueue queue, uint32_t count,
    const VkSubmitInfo* submissions, VkFence fence)
{
    for (uint32_t i = 0; i < count; ++i) {
        const auto& submit = submissions[i];
        Trace("queue=%" PRIxPTR " submit=%u/%u fence=%" PRIxPTR, Id(queue), i + 1, count, Id(fence));
        for (uint32_t j = 0; j < submit.commandBufferCount; ++j)
            Trace("queue=%" PRIxPTR " submit-command=%" PRIxPTR, Id(queue), Id(submit.pCommandBuffers[j]));
        for (uint32_t j = 0; j < submit.waitSemaphoreCount; ++j)
            Trace("queue=%" PRIxPTR " wait-semaphore=%" PRIxPTR, Id(queue), Id(submit.pWaitSemaphores[j]));
        for (uint32_t j = 0; j < submit.signalSemaphoreCount; ++j)
            Trace("queue=%" PRIxPTR " signal-semaphore=%" PRIxPTR, Id(queue), Id(submit.pSignalSemaphores[j]));
    }
    const auto dispatch = DeviceFor(queue);
    const auto result = Load<PFN_vkQueueSubmit>(dispatch, "vkQueueSubmit")(queue, count, submissions, fence);
    if (result == VK_SUCCESS && dispatch.encoder)
        for (uint32_t i = 0; i < count; ++i)
            for (uint32_t j = 0; j < submissions[i].commandBufferCount; ++j)
                dispatch.encoder->Submitted(submissions[i].pCommandBuffers[j]);
    return result;
}

VkResult Submit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* submissions,
    VkFence fence, const char* name)
{
    for (uint32_t i = 0; i < count; ++i) {
        const auto& submit = submissions[i];
        Trace("queue=%" PRIxPTR " submit2=%u/%u fence=%" PRIxPTR, Id(queue), i + 1, count, Id(fence));
        for (uint32_t j = 0; j < submit.commandBufferInfoCount; ++j)
            Trace("queue=%" PRIxPTR " submit-command=%" PRIxPTR, Id(queue), Id(submit.pCommandBufferInfos[j].commandBuffer));
        for (uint32_t j = 0; j < submit.waitSemaphoreInfoCount; ++j) {
            const auto& entry = submit.pWaitSemaphoreInfos[j];
            Trace("queue=%" PRIxPTR " wait-semaphore=%" PRIxPTR " value=%" PRIu64, Id(queue), Id(entry.semaphore), entry.value);
        }
        for (uint32_t j = 0; j < submit.signalSemaphoreInfoCount; ++j) {
            const auto& entry = submit.pSignalSemaphoreInfos[j];
            Trace("queue=%" PRIxPTR " signal-semaphore=%" PRIxPTR " value=%" PRIu64, Id(queue), Id(entry.semaphore), entry.value);
        }
    }
    const auto dispatch = DeviceFor(queue);
    const auto result = Load<PFN_vkQueueSubmit2>(dispatch, name)(queue, count, submissions, fence);
    if (result == VK_SUCCESS && dispatch.encoder)
        for (uint32_t i = 0; i < count; ++i)
            for (uint32_t j = 0; j < submissions[i].commandBufferInfoCount; ++j)
                dispatch.encoder->Submitted(submissions[i].pCommandBufferInfos[j].commandBuffer);
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* info, VkFence fence)
{
    return Submit2(queue, count, info, fence, "vkQueueSubmit2");
}

VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit2KHR(VkQueue queue, uint32_t count, const VkSubmitInfo2* info, VkFence fence)
{
    return Submit2(queue, count, info, fence, "vkQueueSubmit2KHR");
}

PFN_vkVoidFunction DeviceHook(const char* name)
{
#define MATCH(symbol) if (std::strcmp(name, "vk" #symbol) == 0) return reinterpret_cast<PFN_vkVoidFunction>(symbol)
    MATCH(DestroyDevice);
    MATCH(CreateImage);
    MATCH(CreateImageView);
    MATCH(DestroyImage);
    MATCH(DestroyImageView);
    if (GeometryTraceEnabled()) {
        MATCH(AllocateMemory);
        MATCH(GetMemoryFdKHR);
        MATCH(BindImageMemory);
        MATCH(BindImageMemory2);
        MATCH(BindImageMemory2KHR);
        MATCH(CreateFramebuffer);
        MATCH(CreateShaderModule);
        MATCH(CreateGraphicsPipelines);
        MATCH(CreateComputePipelines);
        MATCH(CmdBeginRenderPass);
        MATCH(CmdCopyImage);
        MATCH(CmdBlitImage);
        MATCH(CmdBeginRendering);
        MATCH(CmdBeginRenderingKHR);
        MATCH(CmdPushConstants);
        MATCH(SetDebugUtilsObjectNameEXT);
        MATCH(CmdBeginDebugUtilsLabelEXT);
        MATCH(CmdEndDebugUtilsLabelEXT);
    }
    if (GeometryTraceEnabled() || EncoderSnapshotPath()) {
        MATCH(CreateVideoSessionKHR);
        MATCH(DestroyVideoSessionKHR);
        MATCH(CmdBeginVideoCodingKHR);
        MATCH(CmdControlVideoCodingKHR);
    }
    MATCH(CreatePipelineLayout);
    MATCH(DestroyPipelineLayout);
    MATCH(BeginCommandBuffer);
    MATCH(FreeCommandBuffers);
    MATCH(CmdBindPipeline);
    MATCH(CmdEncodeVideoKHR);
    MATCH(CmdPipelineBarrier);
    MATCH(CmdPipelineBarrier2);
    MATCH(CmdPipelineBarrier2KHR);
    MATCH(UpdateDescriptorSets);
    MATCH(CmdBindDescriptorSets);
    MATCH(CmdDispatch);
    MATCH(GetDeviceQueue);
    MATCH(GetDeviceQueue2);
    MATCH(QueueSubmit);
    MATCH(QueueSubmit2);
    MATCH(QueueSubmit2KHR);
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char* name)
{
    MATCH(GetDeviceProcAddr);
    if (!device) return nullptr;
    const auto next = Load<PFN_vkVoidFunction>(DeviceFor(device), name);
    if (const auto hook = DeviceHook(name); hook && next) return hook;
    return next;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance instance, const char* name)
{
    MATCH(GetInstanceProcAddr);
    MATCH(GetDeviceProcAddr);
    MATCH(CreateInstance);
    if (!instance) return nullptr;
    MATCH(DestroyInstance);
    MATCH(CreateDevice);
    PFN_vkGetInstanceProcAddr next;
    {
        std::lock_guard<std::mutex> lock(dispatchMutex);
        next = instances.at(DispatchKey(instance));
    }
    const auto result = next(instance, name);
    if (const auto hook = DeviceHook(name); hook && result) return hook;
    return result;
#undef MATCH
}
}

extern "C" __attribute__((visibility("default"))) VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* interface)
{
    if (interface->loaderLayerInterfaceVersion < 2) return VK_ERROR_INITIALIZATION_FAILED;
    interface->loaderLayerInterfaceVersion = 2;
    interface->pfnGetInstanceProcAddr = GetInstanceProcAddr;
    interface->pfnGetDeviceProcAddr = GetDeviceProcAddr;
    interface->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}
