#include <vulkan/vulkan.h>
#include "../linux/VulkanColorPass.h"
#include "../linux/VulkanDistortionProfile.h"
#include <algorithm>
#include <memory>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void Check(VkResult result, const char* operation)
{
    if (result != VK_SUCCESS)
        throw std::runtime_error(std::string(operation) + ": Vulkan error " + std::to_string(result));
}

struct Settings {
    float saturation = 1, contrastMultiplier = 1, contrastOffset = 0;
    float gamma = 2.2f, brightness = 1, vibrance = 0;
    uint32_t applyColor = 1, contrastLinear = 1;
};
static_assert(sizeof(Settings) == 32);
using Pixel = std::array<float, 4>;
constexpr uint32_t kWidth = 9, kHeight = 3, kEyes = 2;
using Pixels = std::array<Pixel, kWidth * kHeight * kEyes>;
using HalfPixels = std::array<std::array<_Float16, 4>, kWidth * kHeight * kEyes>;
static_assert(sizeof(_Float16) == 2);
constexpr VkImageSubresourceRange kRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, kEyes};

class Fixture {
public:
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkBuffer staging{};
    VkDeviceMemory stagingMemory{};
    VkDescriptorSetLayout descriptorLayout{};
    VkPipelineLayout pipelineLayout{};
    VkShaderModule shader{};
    VkPipeline pipeline{};
    VkDescriptorPool descriptorPool{};
    VkDescriptorSet descriptor{};
    VkCommandPool commands{};
    VkQueue queue{};
    VkCommandBuffer command{};
    VkQueryPool timingQueries{};
    uint32_t timestampBits = 0;
    VkExtent2D imageExtent{kWidth, kHeight};
    struct Image { VkImage handle{}; VkImageView view{}; VkDeviceMemory memory{}; };
    Image input, output;
    VkFormat format = VK_FORMAT_R32G32B32A32_SFLOAT;
    bool inPlace = false;
    bool distort = false;
    VkSampler eyeSampler{};
    std::array<VkImageView, kEyes> sourceEyes{}, targetEyes{};
    std::array<VkBuffer, kEyes> grids{};
    std::array<VkDeviceMemory, kEyes> gridMemory{};
    std::array<VkDescriptorSet, kEyes> eyeSets{};
    VkImageView liveInputView{};
    std::unique_ptr<gxr::VulkanColorPass> liveColor;

    ~Fixture()
    {
        if (device) {
            vkDeviceWaitIdle(device);
            vkDestroyCommandPool(device, commands, nullptr);
            vkDestroyQueryPool(device, timingQueries, nullptr);
            if (liveColor) liveColor->DestroyView(liveInputView);
            liveColor.reset();
            vkDestroyImageView(device, liveInputView, nullptr);
            vkDestroyDescriptorPool(device, descriptorPool, nullptr);
            vkDestroyPipeline(device, pipeline, nullptr);
            vkDestroyShaderModule(device, shader, nullptr);
            vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
            vkDestroyDescriptorSetLayout(device, descriptorLayout, nullptr);
            vkDestroySampler(device, eyeSampler, nullptr);
            for (uint32_t eye = 0; eye < kEyes; ++eye) {
                vkDestroyImageView(device, sourceEyes[eye], nullptr);
                vkDestroyImageView(device, targetEyes[eye], nullptr);
                vkDestroyBuffer(device, grids[eye], nullptr);
                vkFreeMemory(device, gridMemory[eye], nullptr);
            }
            for (const auto& image : {input, output}) {
                vkDestroyImageView(device, image.view, nullptr);
                vkDestroyImage(device, image.handle, nullptr);
                vkFreeMemory(device, image.memory, nullptr);
            }
            vkDestroyBuffer(device, staging, nullptr);
            vkFreeMemory(device, stagingMemory, nullptr);
            vkDestroyDevice(device, nullptr);
        }
        if (instance) vkDestroyInstance(instance, nullptr);
    }

    bool Init(const char* path, bool hdrScratchFormat, const StreamFrameConfig* profile = nullptr,
              bool benchmark = false)
    {
        inPlace = hdrScratchFormat;
        distort = profile != nullptr;
        if (inPlace || distort) format = VK_FORMAT_R16G16B16A16_SFLOAT;
        if (benchmark) imageExtent = distort ? VkExtent2D{3552, 3840} : VkExtent2D{1536, 6144};
        VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        const auto result = vkCreateInstance(&instanceInfo, nullptr, &instance);
        if (result == VK_ERROR_INCOMPATIBLE_DRIVER) return false;
        Check(result, "Create instance");
        uint32_t count = 0;
        Check(vkEnumeratePhysicalDevices(instance, &count, nullptr), "Enumerate devices");
        std::vector<VkPhysicalDevice> devices(count);
        Check(vkEnumeratePhysicalDevices(instance, &count, devices.data()), "Read devices");
        uint32_t family = 0;
        for (auto candidate : devices) {
            VkFormatProperties format{};
            vkGetPhysicalDeviceFormatProperties(candidate, this->format, &format);
            VkFormatFeatureFlags required = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
            if (distort) required |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
            if ((format.optimalTilingFeatures & required) != required) continue;
            uint32_t families = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &families, nullptr);
            std::vector<VkQueueFamilyProperties> properties(families);
            vkGetPhysicalDeviceQueueFamilyProperties(candidate, &families, properties.data());
            for (family = 0; family < families; ++family)
                if (properties[family].queueFlags & VK_QUEUE_COMPUTE_BIT
                    && (!benchmark || properties[family].timestampValidBits)) break;
            if (family != families) {
                timestampBits = properties[family].timestampValidBits;
                physical = candidate;
                break;
            }
        }
        if (!physical) return false;
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(physical, &properties);
        std::cout << "Vulkan device: " << properties.deviceName << '\n';
        const float priority = 1;
        VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queueInfo.queueFamilyIndex = family;
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        deviceInfo.queueCreateInfoCount = 1;
        deviceInfo.pQueueCreateInfos = &queueInfo;
        Check(vkCreateDevice(physical, &deviceInfo, nullptr, &device), "Create device");
        vkGetDeviceQueue(device, family, 0, &queue);

        VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        buffer.size = sizeof(Pixels);
        buffer.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        Check(vkCreateBuffer(device, &buffer, nullptr, &staging), "Create staging buffer");
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(device, staging, &requirements);
        stagingMemory = Allocate(requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        Check(vkBindBufferMemory(device, staging, stagingMemory, 0), "Bind staging memory");
        VkImageUsageFlags inputUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (inPlace) inputUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (distort) inputUsage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        CreateImage(input, inputUsage);
        if (!inPlace)
            CreateImage(output, VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        CreatePipeline(path, profile);
        VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pool.queueFamilyIndex = family;
        pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        Check(vkCreateCommandPool(device, &pool, nullptr, &commands), "Create command pool");
        VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocate.commandPool = commands;
        allocate.commandBufferCount = 1;
        Check(vkAllocateCommandBuffers(device, &allocate, &command), "Allocate command buffer");
        return true;
    }

    void EnableVrlinkFixture()
    {
        if (!inPlace) throw std::runtime_error("VRLink fixture requires the half-float image");
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = input.handle;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        Check(vkCreateImageView(device, &view, nullptr, &liveInputView), "Create VRLink scratch view");

        const auto settings = gxr::ReadVulkanColorSettings();
        if (!settings) throw std::runtime_error("Missing VRLink color settings");
        liveColor = std::make_unique<gxr::VulkanColorPass>(device, vkGetDeviceProcAddr, *settings);
        liveColor->Layout(pipelineLayout, 1);
        // Synthetic VRLink metadata feeds the same recognizer used by the layer.
        // Only the real scratch image and view are passed to Vulkan commands.
        VkImageCreateInfo image{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = format;
        image.extent = {1536, 6144, 1};
        image.arrayLayers = image.mipLevels = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        liveColor->Image(input.handle, image);
        liveColor->View(liveInputView, view);
        image.format = VK_FORMAT_R8G8B8A8_SRGB;
        liveColor->Image(SrgbImage(), image);
        view.image = SrgbImage();
        view.format = image.format;
        liveColor->View(SrgbView(), view);
        image.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
        image.usage |= VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR;
        liveColor->Image(EncodeImage(), image);
        view.image = EncodeImage();
        view.format = VK_FORMAT_R8_UNORM;
        view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
        liveColor->View(LumaView(), view);
        view.format = VK_FORMAT_R8G8_UNORM;
        view.subresourceRange.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
        liveColor->View(ChromaView(), view);
        WriteVrlinkSet(CompositeSet(), SrgbView(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       liveInputView, VK_NULL_HANDLE);
        WriteVrlinkSet(descriptor, liveInputView, VK_IMAGE_LAYOUT_GENERAL, LumaView(), ChromaView());
    }

    Pixels Run(const Pixels& original, const Settings& settings)
    {
        void* mapped{};
        Check(vkMapMemory(device, stagingMemory, 0, sizeof(Pixels), 0, &mapped), "Map staging upload");
        if (inPlace || distort) {
            HalfPixels half{};
            for (size_t i = 0; i < half.size(); ++i)
                for (size_t channel = 0; channel < half[i].size(); ++channel)
                    half[i][channel] = static_cast<_Float16>(original[i][channel]);
            std::memcpy(mapped, half.data(), sizeof(half));
        } else {
            std::memcpy(mapped, original.data(), sizeof(Pixels));
        }
        vkUnmapMemory(device, stagingMemory);
        Check(vkResetCommandBuffer(command, 0), "Reset command buffer");
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        Check(vkBeginCommandBuffer(command, &begin), "Begin command buffer");
        Transition(input.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        if (!inPlace)
            Transition(output.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                       VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_WRITE_BIT);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, kEyes};
        copy.imageExtent = {kWidth, kHeight, 1};
        vkCmdCopyBufferToImage(command, staging, input.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        Transition(input.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_ACCESS_SHADER_READ_BIT | (inPlace ? VK_ACCESS_SHADER_WRITE_BIT : 0));
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        if (distort) {
            for (auto eye : eyeSets) {
                vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &eye, 0, nullptr);
                vkCmdDispatch(command, (kWidth + 7) / 8, (kHeight + 7) / 8, 1);
            }
        } else {
            vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &descriptor, 0, nullptr);
            vkCmdPushConstants(command, pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(settings), &settings);
            if (liveColor) RecordVrlinkColor();
            vkCmdDispatch(command, (kWidth + 7) / 8, (kHeight + 7) / 8, kEyes);
        }
        const auto outputImage = inPlace ? input.handle : output.handle;
        Transition(outputImage, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        vkCmdCopyImageToBuffer(command, outputImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging, 1, &copy);
        VkMemoryBarrier readback{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        readback.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        readback.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &readback, 0, nullptr, 0, nullptr);
        Check(vkEndCommandBuffer(command), "End command buffer");
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &command;
        Check(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE), "Submit color pass");
        Check(vkQueueWaitIdle(queue), "Wait for color pass");
        Pixels result{};
        Check(vkMapMemory(device, stagingMemory, 0, sizeof(Pixels), 0, &mapped), "Map staging readback");
        if (inPlace || distort) {
            HalfPixels half{};
            std::memcpy(half.data(), mapped, sizeof(half));
            for (size_t i = 0; i < half.size(); ++i)
                for (size_t channel = 0; channel < half[i].size(); ++channel)
                    result[i][channel] = static_cast<float>(half[i][channel]);
        } else {
            std::memcpy(result.data(), mapped, sizeof(result));
        }
        vkUnmapMemory(device, stagingMemory);
        return result;
    }

    void Benchmark()
    {
        constexpr uint32_t iterations = 48, warmup = 8;
        VkQueryPoolCreateInfo pool{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        pool.queryType = VK_QUERY_TYPE_TIMESTAMP;
        pool.queryCount = iterations * 2;
        Check(vkCreateQueryPool(device, &pool, nullptr, &timingQueries), "Create timestamp pool");
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        Check(vkBeginCommandBuffer(command, &begin), "Begin benchmark");
        vkCmdResetQueryPool(command, timingQueries, 0, pool.queryCount);
        Transition(input.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        const VkClearColorValue clear{{0.38f, 0.54f, 0.31f, 1.0f}};
        vkCmdClearColorImage(command, input.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &kRange);
        Transition(input.handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        if (distort) {
            Transition(output.handle, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, VK_ACCESS_SHADER_WRITE_BIT);
            vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        }
        for (uint32_t i = 0; i < iterations; ++i) {
            vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timingQueries, i * 2);
            if (distort) {
                for (auto eye : eyeSets) {
                    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout, 0, 1, &eye, 0, nullptr);
                    vkCmdDispatch(command, (imageExtent.width + 7) / 8, (imageExtent.height + 7) / 8, 1);
                }
                Transition(output.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            } else {
                RecordVrlinkColor();
            }
            vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timingQueries, i * 2 + 1);
        }
        Check(vkEndCommandBuffer(command), "End benchmark");
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &command;
        Check(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE), "Submit benchmark");
        std::array<uint64_t, iterations * 2> times{};
        Check(vkGetQueryPoolResults(device, timingQueries, 0, pool.queryCount, sizeof(times), times.data(),
            sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT), "Read GPU timestamps");
        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(physical, &properties);
        const uint64_t mask = ~uint64_t{0} >> (64 - timestampBits);
        std::vector<double> milliseconds;
        for (uint32_t i = warmup; i < iterations; ++i) {
            const auto ticks = (times[i * 2 + 1] - times[i * 2]) & mask;
            milliseconds.push_back(ticks * double(properties.limits.timestampPeriod) / 1e6);
        }
        std::sort(milliseconds.begin(), milliseconds.end());
        std::cout << imageExtent.width << "x" << imageExtent.height << (distort ? " per-eye distortion (both eyes)" : " color dispatch")
                  << ", GPU time, median " << milliseconds[milliseconds.size() / 2]
                  << " ms, p95 " << milliseconds[milliseconds.size() * 95 / 100 - 1] << " ms\n";
    }

private:
    static VkImage SrgbImage() { return reinterpret_cast<VkImage>(1); }
    static VkImage EncodeImage() { return reinterpret_cast<VkImage>(2); }
    static VkImageView SrgbView() { return reinterpret_cast<VkImageView>(3); }
    static VkImageView LumaView() { return reinterpret_cast<VkImageView>(4); }
    static VkImageView ChromaView() { return reinterpret_cast<VkImageView>(5); }
    static VkDescriptorSet CompositeSet() { return reinterpret_cast<VkDescriptorSet>(6); }

    void WriteVrlinkSet(VkDescriptorSet set, VkImageView source, VkImageLayout layout,
                        VkImageView luma, VkImageView chroma)
    {
        const VkDescriptorImageInfo images[] = {
            {VK_NULL_HANDLE, source, layout},
            {VK_NULL_HANDLE, luma, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, chroma, VK_IMAGE_LAYOUT_GENERAL},
        };
        constexpr uint32_t bindings[]{4, 12, 13};
        VkWriteDescriptorSet writes[3]{};
        for (uint32_t i = 0; i < 3; ++i) {
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[i].dstSet = set;
            writes[i].dstBinding = bindings[i];
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i].pImageInfo = &images[i];
        }
        liveColor->WriteSets(3, writes, 0, nullptr);
    }

    void RecordVrlinkColor()
    {
        liveColor->Begin(command);
        liveColor->BindPipeline(command, pipeline);
        liveColor->BindSet(command, pipelineLayout, 0, 1, &descriptor, 0);
        if (liveColor->BeforeDispatch(command, 96, 384, 1))
            throw std::runtime_error("Color pass accepted conversion without a composite or barrier");
        const auto composite = CompositeSet();
        liveColor->BindSet(command, pipelineLayout, 0, 1, &composite, 0);
        if (liveColor->BeforeDispatch(command, 192, 192, 1))
            throw std::runtime_error("Color pass ran in the compositing dispatch");
        liveColor->Barrier(command, input.handle, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, 0, 0,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT);
        liveColor->BindSet(command, pipelineLayout, 0, 1, &descriptor, 0);
        if (!liveColor->BeforeDispatch(command, 96, 384, 1))
            throw std::runtime_error("Color pass did not recognize the VRLink conversion sequence");
        if (liveColor->BeforeDispatch(command, 96, 384, 1))
            throw std::runtime_error("Color pass ran twice for one composited frame");
    }

    VkDeviceMemory Allocate(const VkMemoryRequirements& requirements, VkMemoryPropertyFlags flags)
    {
        VkPhysicalDeviceMemoryProperties properties{};
        vkGetPhysicalDeviceMemoryProperties(physical, &properties);
        for (uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
            if (!(requirements.memoryTypeBits & (1u << i))
                || (properties.memoryTypes[i].propertyFlags & flags) != flags) continue;
            VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            info.allocationSize = requirements.size;
            info.memoryTypeIndex = i;
            VkDeviceMemory memory{};
            Check(vkAllocateMemory(device, &info, nullptr, &memory), "Allocate memory");
            return memory;
        }
        throw std::runtime_error("No compatible memory type");
    }

    void CreateImage(Image& image, VkImageUsageFlags usage)
    {
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {imageExtent.width, imageExtent.height, 1};
        info.mipLevels = 1;
        info.arrayLayers = kEyes;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.usage = usage | VK_IMAGE_USAGE_STORAGE_BIT;
        Check(vkCreateImage(device, &info, nullptr, &image.handle), "Create image");
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, image.handle, &requirements);
        image.memory = Allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        Check(vkBindImageMemory(device, image.handle, image.memory, 0), "Bind image memory");
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = image.handle;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        view.format = format;
        view.subresourceRange = kRange;
        Check(vkCreateImageView(device, &view, nullptr, &image.view), "Create image view");
    }

    void CreatePipeline(const char* path, const StreamFrameConfig* profile)
    {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        const auto size = file.tellg();
        if (size <= 0 || size % 4 != 0) throw std::runtime_error("Invalid SPIR-V file");
        std::vector<uint32_t> code(static_cast<size_t>(size) / 4);
        file.seekg(0);
        if (!file.read(reinterpret_cast<char*>(code.data()), size))
            throw std::runtime_error("Cannot read SPIR-V file");
        VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        module.codeSize = static_cast<size_t>(size);
        module.pCode = code.data();
        Check(vkCreateShaderModule(device, &module, nullptr, &shader), "Create shader");
        const VkDescriptorSetLayoutBinding bindings[] = {
            {0, distort ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
             1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        VkDescriptorSetLayoutCreateInfo layout{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        layout.bindingCount = distort ? 3 : 2;
        layout.pBindings = bindings;
        Check(vkCreateDescriptorSetLayout(device, &layout, nullptr, &descriptorLayout), "Create descriptor layout");
        VkPushConstantRange constants{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Settings)};
        VkPipelineLayoutCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pipelineInfo.setLayoutCount = 1;
        pipelineInfo.pSetLayouts = &descriptorLayout;
        pipelineInfo.pushConstantRangeCount = distort ? 0 : 1;
        pipelineInfo.pPushConstantRanges = distort ? nullptr : &constants;
        Check(vkCreatePipelineLayout(device, &pipelineInfo, nullptr, &pipelineLayout), "Create pipeline layout");
        VkComputePipelineCreateInfo compute{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        compute.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        compute.stage.module = shader;
        compute.stage.pName = "main";
        compute.layout = pipelineLayout;
        Check(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &compute, nullptr, &pipeline), "Create compute pipeline");
        if (profile) {
            CreateDistortionDescriptors(*profile);
            return;
        }
        VkDescriptorPoolSize sizeInfo{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2};
        VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool.maxSets = 1;
        pool.poolSizeCount = 1;
        pool.pPoolSizes = &sizeInfo;
        Check(vkCreateDescriptorPool(device, &pool, nullptr, &descriptorPool), "Create descriptor pool");
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool = descriptorPool;
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts = &descriptorLayout;
        Check(vkAllocateDescriptorSets(device, &allocate, &descriptor), "Allocate descriptors");
        const VkDescriptorImageInfo images[] = {
            {VK_NULL_HANDLE, input.view, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, inPlace ? input.view : output.view, VK_IMAGE_LAYOUT_GENERAL}
        };
        VkWriteDescriptorSet writes[2]{};
        for (uint32_t i = 0; i < 2; ++i) {
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[i].dstSet = descriptor;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i].pImageInfo = &images[i];
        }
        vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
    }

    void CreateDistortionDescriptors(const StreamFrameConfig& profile)
    {
        VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sampler.magFilter = sampler.minFilter = VK_FILTER_LINEAR;
        sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        Check(vkCreateSampler(device, &sampler, nullptr, &eyeSampler), "Create per-eye sampler");
        const VkDescriptorPoolSize sizes[]{{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kEyes},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kEyes}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kEyes}};
        VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool.maxSets = kEyes;
        pool.poolSizeCount = std::size(sizes);
        pool.pPoolSizes = sizes;
        Check(vkCreateDescriptorPool(device, &pool, nullptr, &descriptorPool), "Create distortion descriptor pool");
        for (uint32_t eye = 0; eye < kEyes; ++eye) {
            VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            view.viewType = VK_IMAGE_VIEW_TYPE_2D;
            view.format = format;
            view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, eye, 1};
            view.image = input.handle;
            Check(vkCreateImageView(device, &view, nullptr, &sourceEyes[eye]), "Create source eye view");
            view.image = output.handle;
            Check(vkCreateImageView(device, &view, nullptr, &targetEyes[eye]), "Create target eye view");
            const auto grid = gxr::BakeVulkanDistortionGrid(profile, double(imageExtent.height) / imageExtent.width, eye);
            if (grid.empty()) throw std::runtime_error("Could not bake distortion grid");
            VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            buffer.size = grid.size() * sizeof(grid[0]);
            buffer.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
            Check(vkCreateBuffer(device, &buffer, nullptr, &grids[eye]), "Create UV grid buffer");
            VkMemoryRequirements requirements{};
            vkGetBufferMemoryRequirements(device, grids[eye], &requirements);
            gridMemory[eye] = Allocate(requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            Check(vkBindBufferMemory(device, grids[eye], gridMemory[eye], 0), "Bind UV grid");
            void* contents{};
            Check(vkMapMemory(device, gridMemory[eye], 0, buffer.size, 0, &contents), "Map UV grid");
            std::memcpy(contents, grid.data(), buffer.size);
            vkUnmapMemory(device, gridMemory[eye]);
            VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            allocate.descriptorPool = descriptorPool;
            allocate.descriptorSetCount = 1;
            allocate.pSetLayouts = &descriptorLayout;
            Check(vkAllocateDescriptorSets(device, &allocate, &eyeSets[eye]), "Allocate eye descriptors");
            const VkDescriptorImageInfo images[]{{eyeSampler, sourceEyes[eye], VK_IMAGE_LAYOUT_GENERAL},
                {VK_NULL_HANDLE, targetEyes[eye], VK_IMAGE_LAYOUT_GENERAL}};
            const VkDescriptorBufferInfo gridInfo{grids[eye], 0, buffer.size};
            VkWriteDescriptorSet writes[3]{};
            for (uint32_t i = 0; i < std::size(writes); ++i) {
                writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                writes[i].dstSet = eyeSets[eye];
                writes[i].dstBinding = i;
                writes[i].descriptorCount = 1;
                writes[i].descriptorType = sizes[i].type;
            }
            writes[0].pImageInfo = &images[0];
            writes[1].pImageInfo = &images[1];
            writes[2].pBufferInfo = &gridInfo;
            vkUpdateDescriptorSets(device, std::size(writes), writes, 0, nullptr);
        }
    }

    void Transition(VkImage image, VkImageLayout from, VkImageLayout to,
                    VkPipelineStageFlags before, VkPipelineStageFlags after,
                    VkAccessFlags source, VkAccessFlags destination)
    {
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcAccessMask = source;
        barrier.dstAccessMask = destination;
        barrier.oldLayout = from;
        barrier.newLayout = to;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = kRange;
        vkCmdPipelineBarrier(command, before, after, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }
};

void Expect(const Pixels& got, const Pixels& expected, const char* scenario, float tolerance)
{
    for (size_t i = 0; i < got.size(); ++i)
        for (size_t c = 0; c < got[i].size(); ++c)
            if (!(std::abs(got[i][c] - expected[i][c]) < tolerance))
                throw std::runtime_error(std::string(scenario) + ": pixel " + std::to_string(i)
                                         + ", channel " + std::to_string(c));
}

void CheckDistortionCurves()
{
    StreamFrameConfig profile;
    profile.distortion.mode = "spline";
    profile.distortion.perEye = true;
    profile.distortion.perAxis = true;
    profile.distortion.curves["leftHorizontal"].points = {{1, 0.5}, {0, 0.5}};
    profile.distortion.curves["rightHorizontal"].points = {{0, 1.5}, {1, 1.5}};
    profile.distortion.curves["left#0"].points = {{0, 0.6}};
    profile.centerOffsetXLeft = 0.1;
    const double v = 128.0 / (gxr::kDistortionGridSize - 1);
    const auto sample = [&](int eye) {
        const auto grid = gxr::BakeVulkanDistortionGrid(profile, 1.0, eye);
        if (grid.empty()) throw std::runtime_error("Distortion curve grid was empty");
        return grid[128 * gxr::kDistortionGridSize].at(0);
    };
    const auto expected = [&](double center, double horizontal) {
        const double x = -center, y = v - 0.5;
        const double weight = x * x / (x * x + y * y);
        return center + x * (weight * horizontal + (1 - weight));
    };
    if (std::abs(sample(0) - expected(0.6, 0.5)) > 1e-6
        || std::abs(sample(1) - expected(0.5, 1.5)) > 1e-6)
        throw std::runtime_error("Distortion spline lost eye, axis, or center settings");
    profile.distortion.segments = 2;
    if (std::abs(sample(1)) > 1e-6)
        throw std::runtime_error("Missing right-eye angular segments did not use the base curve");
    profile.distortion.gain = 0;
    if (std::abs(sample(0)) > 1e-6)
        throw std::runtime_error("Zero distortion gain did not preserve identity");
}
}

int main(int argc, char** argv)
{
    const bool benchmarkDistortion = argc == 4 && std::string(argv[2]) == "benchmark-distortion";
    const bool testDistortion = benchmarkDistortion || (argc == 4 && std::string(argv[2]) == "distortion");
    const bool benchmark = argc == 5 && std::string(argv[2]) == "benchmark-color";
    if (argc != 2 && argc != 3 && argc != 5 && !testDistortion) return 2;
    const bool half = benchmark || (argc > 2 && std::string(argv[2]) == "rgba16f-in-place");
    if (argc > 2 && !half && !testDistortion) return 2;
    const bool testVrlink = argc == 5;
    const float tolerance = half || testDistortion ? 0.0006f : 0.00002f;
    try {
        std::optional<StreamFrameConfig> distortion;
        if (testDistortion) {
            CheckDistortionCurves();
            distortion = gxr::ReadVulkanDistortionProfile(argv[3]);
            if (!distortion) throw std::runtime_error("Could not read calibration profile");
        }
        Fixture fixture;
        if (!fixture.Init(argv[1], half, distortion ? &*distortion : nullptr, benchmark || benchmarkDistortion)) {
            std::cout << "No Vulkan compute device with the requested storage image format\n";
            return 77;
        }
        Pixels original{};
        for (size_t i = 0; i < original.size(); ++i)
            original[i] = {0.1f + 0.01f * i, 0.5f, i < kWidth * kHeight ? 0.25f : 0.75f, 0.6f};
        if (testDistortion) {
            if (benchmarkDistortion) {
                fixture.Benchmark();
                return 0;
            }
            Pixels expected{};
            for (uint32_t eye = 0; eye < kEyes; ++eye) {
                for (uint32_t y = 0; y < kHeight; ++y) {
                    for (uint32_t x = 0; x < kWidth; ++x) {
                        const uint32_t index = ((eye * kHeight) + y) * kWidth + x;
                        const int offset = eye == 0 ? 1 : -1;
                        const int sample = int(x) + offset;
                        expected[index] = sample < 0 || sample >= int(kWidth)
                            ? Pixel{0, 0, 0, 1} : original[int(index) + offset];
                    }
                }
            }
            Expect(fixture.Run(original, Settings{}), expected, "Independent left and right distortion", tolerance);
            std::cout << "Calibrated eye warp and black borders verified for both eyes\n";
            return 0;
        }
        if (testVrlink) {
            setenv("GXR_VULKAN_COLOR_SHADER", argv[3], 1);
            setenv("GXR_VULKAN_COLOR_SETTINGS", argv[4], 1);
            fixture.EnableVrlinkFixture();
            if (benchmark) {
                fixture.Benchmark();
                return 0;
            }
            auto expected = original;
            for (size_t i = 0; i < kWidth * kHeight; ++i) {
                const auto& pixel = original[i];
                const float gray = 0.299f * pixel[0] + 0.587f * pixel[1] + 0.114f * pixel[2];
                for (size_t channel = 0; channel < 3; ++channel)
                    expected[i][channel] = 0.5f * (0.5f * gray + 0.1f);
            }
            Expect(fixture.Run(original, Settings{}), expected, "VRLink insertion and state restore", tolerance);
            std::cout << "VRLink color pass insertion, output, and original compute state verified\n";
            return 0;
        }
        Expect(fixture.Run(original, Settings{}), original, "Neutral pass", tolerance);
        Settings settings;
        settings.saturation = 0;
        settings.brightness = 0.5f;
        auto expected = original;
        for (auto& pixel : expected) {
            const float gray = 0.5f * (0.299f * pixel[0] + 0.587f * pixel[1] + 0.114f * pixel[2]);
            pixel[0] = pixel[1] = pixel[2] = gray;
        }
        Expect(fixture.Run(original, settings), expected, "Grayscale and brightness", tolerance);
        settings.applyColor = 0;
        expected = original;
        for (auto& pixel : expected)
            for (size_t channel = 0; channel < 3; ++channel) pixel[channel] *= 0.5f;
        Expect(fixture.Run(original, settings), expected, "Color bypass with brightness", tolerance);
        settings = {};
        settings.contrastMultiplier = 0.5f;
        settings.contrastOffset = 0.25f;
        expected = original;
        for (auto& pixel : expected)
            for (size_t channel = 0; channel < 3; ++channel) pixel[channel] = 0.5f * pixel[channel] + 0.25f;
        Expect(fixture.Run(original, settings), expected, "Linear contrast", tolerance);

        // A gamma of 4.4 maps display-encoded 0.25 to 0.5 before decoding.
        constexpr float linearQuarterSrgb = 0.050876088f;
        constexpr float linearHalfSrgb = 0.21404114f;
        original.fill({linearQuarterSrgb, 0.0f, 1.0f, 0.6f});
        expected.fill({linearHalfSrgb, 0.0f, 1.0f, 0.6f});
        settings = {};
        settings.gamma = 4.4f;
        Expect(fixture.Run(original, settings), expected, "sRGB gamma", tolerance);
        std::cout << "Vulkan color pass verified for both eye layers ("
                  << (half ? "RGBA16F in-place" : "RGBA32F separate images") << ")\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
