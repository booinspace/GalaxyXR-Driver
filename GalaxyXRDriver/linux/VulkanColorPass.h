#pragma once

#include <vulkan/vulkan.h>
#include "VulkanColorSettings.h"
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace gxr {

// Opt-in prototype for the VRLink compute sequence observed on Linux.
// No writes to the YUV image and no new queue or submission.
class VulkanColorPass {
public:
    VulkanColorPass(VkDevice device, PFN_vkGetDeviceProcAddr next, VulkanColorSettings settings)
        : device_(device), next_(next), settings_(settings) {}
    ~VulkanColorPass()
    {
        if (pool_) Fn<PFN_vkDestroyDescriptorPool>("vkDestroyDescriptorPool")(device_, pool_, nullptr);
        if (pipeline_) Fn<PFN_vkDestroyPipeline>("vkDestroyPipeline")(device_, pipeline_, nullptr);
        if (pipelineLayout_) Fn<PFN_vkDestroyPipelineLayout>("vkDestroyPipelineLayout")(device_, pipelineLayout_, nullptr);
        if (setLayout_) Fn<PFN_vkDestroyDescriptorSetLayout>("vkDestroyDescriptorSetLayout")(device_, setLayout_, nullptr);
    }

    void Image(VkImage image, const VkImageCreateInfo& info)
    {
        std::lock_guard lock(mutex_);
        const auto required = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        const bool scratch = info.format == VK_FORMAT_R16G16B16A16_SFLOAT
            && info.imageType == VK_IMAGE_TYPE_2D && info.arrayLayers == 1 && info.mipLevels == 1
            && info.samples == VK_SAMPLE_COUNT_1_BIT && info.sharingMode == VK_SHARING_MODE_EXCLUSIVE
            && (info.usage & required) == required && info.extent.width == 1536 && info.extent.height == 6144;
        ImageKind kind = ImageKind::Other;
        if (scratch) kind = ImageKind::Scratch;
        else if (info.format == VK_FORMAT_R8G8B8A8_SRGB) kind = ImageKind::Srgb;
        else if (info.format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM
                 && (info.usage & VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR))
            kind = ImageKind::Encode;
        if (kind != ImageKind::Other) images_[image] = kind;
    }

    void DestroyImage(VkImage image) { std::lock_guard lock(mutex_); images_.erase(image); }

    void View(VkImageView view, const VkImageViewCreateInfo& info)
    {
        std::lock_guard lock(mutex_);
        const auto image = images_.find(info.image);
        if (image == images_.end() || info.viewType != VK_IMAGE_VIEW_TYPE_2D) return;
        if (image->second == ImageKind::Scratch
            && (info.format != VK_FORMAT_R16G16B16A16_SFLOAT
                || info.subresourceRange.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT
                || info.subresourceRange.baseMipLevel != 0 || info.subresourceRange.baseArrayLayer != 0))
            return;
        views_[view] = {info.image, info.subresourceRange.aspectMask};
    }

    void DestroyView(VkImageView view)
    {
        std::lock_guard lock(mutex_);
        views_.erase(view);
        // A valid Vulkan application destroys a view only after its last
        // submitted use. Never keep a cached descriptor for a recycled handle.
        if (auto set = colorSets_.find(view); set != colorSets_.end()) {
            Fn<PFN_vkFreeDescriptorSets>("vkFreeDescriptorSets")(device_, pool_, 1, &set->second);
            colorSets_.erase(set);
        }
    }

    void Layout(VkPipelineLayout layout, uint32_t sets)
    {
        std::lock_guard lock(mutex_);
        if (sets == 1) layouts_[layout] = true;
    }

    void DestroyLayout(VkPipelineLayout layout) { std::lock_guard lock(mutex_); layouts_.erase(layout); }

    void Begin(VkCommandBuffer command)
    {
        std::lock_guard lock(mutex_);
        if (commands_.size() < 256 || commands_.count(command)) commands_[command] = {};
    }

    void Forget(VkCommandBuffer command) { std::lock_guard lock(mutex_); commands_.erase(command); }

    void BindPipeline(VkCommandBuffer command, VkPipeline pipeline)
    {
        std::lock_guard lock(mutex_);
        if (auto state = commands_.find(command); state != commands_.end())
            state->second.pipeline = pipeline;
    }

    void BindSet(VkCommandBuffer command, VkPipelineLayout layout, uint32_t first,
                 uint32_t count, const VkDescriptorSet* sets, uint32_t offsets)
    {
        std::lock_guard lock(mutex_);
        if (auto state = commands_.find(command); state != commands_.end()) {
            state->second.layout = layout;
            state->second.set = first == 0 && count == 1 && offsets == 0 && layouts_.count(layout)
                ? sets[0] : VK_NULL_HANDLE;
        }
    }

    void WriteSets(uint32_t count, const VkWriteDescriptorSet* writes,
                   uint32_t copyCount, const VkCopyDescriptorSet* copies)
    {
        std::lock_guard lock(mutex_);
        for (uint32_t i = 0; i < count; ++i) {
            const auto& w = writes[i];
            if (w.dstBinding != 4 && w.dstBinding != 12 && w.dstBinding != 13) continue;
            if (sets_.size() >= 8192 && !sets_.count(w.dstSet)) continue;
            auto& set = sets_[w.dstSet];
            VkImageView* item = w.dstBinding == 4 ? &set.source : w.dstBinding == 12 ? &set.luma : &set.chroma;
            const auto type = w.dstBinding == 4 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            const bool matches = w.descriptorCount == 1 && w.dstArrayElement == 0 && w.descriptorType == type
                && w.pImageInfo && (w.dstBinding == 4 || w.pImageInfo[0].imageLayout == VK_IMAGE_LAYOUT_GENERAL);
            *item = matches ? w.pImageInfo[0].imageView : VK_NULL_HANDLE;
            if (w.dstBinding == 4)
                set.sourceLayout = matches ? w.pImageInfo[0].imageLayout : VK_IMAGE_LAYOUT_UNDEFINED;
        }
        for (uint32_t i = 0; i < copyCount; ++i) sets_.erase(copies[i].dstSet);
    }

    void Barrier(VkCommandBuffer command, VkImage image, VkImageLayout before, VkImageLayout after,
                 uint32_t sourceFamily, uint32_t destinationFamily,
                 VkPipelineStageFlags2 sourceStage, VkPipelineStageFlags2 destinationStage,
                 VkAccessFlags2 source, VkAccessFlags2 destination)
    {
        std::lock_guard lock(mutex_);
        const auto state = commands_.find(command);
        if (state == commands_.end() || state->second.composite != image) return;
        auto& candidate = state->second;
        candidate.ready = before == VK_IMAGE_LAYOUT_GENERAL && after == VK_IMAGE_LAYOUT_GENERAL
            && sourceFamily == destinationFamily
            && (sourceStage & (VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT))
            && (destinationStage & (VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT))
            && (source & VK_ACCESS_2_SHADER_WRITE_BIT)
            && (destination & VK_ACCESS_2_SHADER_READ_BIT);
    }

    bool BeforeDispatch(VkCommandBuffer command, uint32_t x, uint32_t y, uint32_t z)
    {
        std::lock_guard lock(mutex_);
        const auto state = commands_.find(command);
        if (state == commands_.end()) return false;
        auto& current = state->second;
        const auto binding = sets_.find(current.set);
        if (binding == sets_.end() || !current.pipeline) return false;
        const auto& set = binding->second;
        const auto source = views_.find(set.source);
        const auto luma = views_.find(set.luma);
        const auto chroma = views_.find(set.chroma);
        if (source == views_.end() || luma == views_.end()) return false;
        if (Kind(source->second.image) == ImageKind::Srgb
            && Kind(luma->second.image) == ImageKind::Scratch && set.sourceLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            current.composite = luma->second.image;
            current.ready = false;
            return false;
        }

        // Confirm the observed first conversion dispatch, including its paired
        // YUV plane views. A general compute workload never runs the pass.
        if (current.processed || !current.ready || current.composite != source->second.image
            || Kind(source->second.image) != ImageKind::Scratch
            || set.sourceLayout != VK_IMAGE_LAYOUT_GENERAL
            || x != 96 || y != 384 || z != 1
            || chroma == views_.end() || chroma->second.image != luma->second.image
            || Kind(luma->second.image) != ImageKind::Encode
            || luma->second.aspect != VK_IMAGE_ASPECT_PLANE_0_BIT
            || chroma->second.aspect != VK_IMAGE_ASPECT_PLANE_1_BIT)
            return false;

        if (!Prepare()) return false;
        auto descriptor = DescriptorFor(set.source);
        if (!descriptor) return false;

        const auto bind = Fn<PFN_vkCmdBindPipeline>("vkCmdBindPipeline");
        const auto bindSets = Fn<PFN_vkCmdBindDescriptorSets>("vkCmdBindDescriptorSets");
        const auto dispatch = Fn<PFN_vkCmdDispatch>("vkCmdDispatch");
        ImageBarrier(command, current.composite, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        bind(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
        bindSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &descriptor, 0, nullptr);
        dispatch(command, 1536 / 8, 6144 / 8, 1);
        ImageBarrier(command, current.composite, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        bind(command, VK_PIPELINE_BIND_POINT_COMPUTE, current.pipeline);
        bindSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, current.layout, 0, 1, &current.set, 0, nullptr);
        current.processed = true;
        return true;
    }

private:
    enum class ImageKind { Other, Scratch, Srgb, Encode };
    struct ImageView { VkImage image; VkImageAspectFlags aspect; };
    struct Bindings { VkImageView source{}, luma{}, chroma{}; VkImageLayout sourceLayout{}; };
    struct Command {
        VkPipeline pipeline{};
        VkPipelineLayout layout{};
        VkDescriptorSet set{};
        VkImage composite{};
        bool ready = false, processed = false;
    };

    template<class T>
    T Fn(const char* name) const { return reinterpret_cast<T>(next_(device_, name)); }

    ImageKind Kind(VkImage image) const
    {
        const auto it = images_.find(image);
        return it == images_.end() ? ImageKind::Other : it->second;
    }

    bool Prepare()
    {
        if (attempted_) return pipeline_ && pool_;
        attempted_ = true;
        const char* shaderPath = std::getenv("GXR_VULKAN_COLOR_SHADER");
        if (!shaderPath || !*shaderPath || settings_.Neutral()) return false;
        std::ifstream file(shaderPath, std::ios::binary | std::ios::ate);
        const auto size = file.tellg();
        if (size <= 0 || size > 1024 * 1024 || size % 4 != 0) return false;
        std::vector<uint32_t> words(static_cast<size_t>(size) / 4);
        file.seekg(0);
        if (!file.read(reinterpret_cast<char*>(words.data()), size)) return false;

        VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
                                             VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo setInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        setInfo.bindingCount = 1;
        setInfo.pBindings = &binding;
        if (Fn<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout")(device_, &setInfo, nullptr, &setLayout_) != VK_SUCCESS)
            return false;
        VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layout.setLayoutCount = 1;
        layout.pSetLayouts = &setLayout_;
        if (Fn<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(device_, &layout, nullptr, &pipelineLayout_) != VK_SUCCESS)
            return false;

        VkShaderModuleCreateInfo shaderInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        shaderInfo.codeSize = static_cast<size_t>(size);
        shaderInfo.pCode = words.data();
        VkShaderModule shader{};
        if (Fn<PFN_vkCreateShaderModule>("vkCreateShaderModule")(device_, &shaderInfo, nullptr, &shader) != VK_SUCCESS)
            return false;
        const VkSpecializationMapEntry entries[]{
            {0, offsetof(VulkanColorSettings, brightness), sizeof(float)},
            {1, offsetof(VulkanColorSettings, saturation), sizeof(float)},
            {2, offsetof(VulkanColorSettings, contrast), sizeof(float)},
            {3, offsetof(VulkanColorSettings, gamma), sizeof(float)},
            {4, offsetof(VulkanColorSettings, vibrance), sizeof(float)},
            {5, offsetof(VulkanColorSettings, midpoint), sizeof(float)},
            {6, offsetof(VulkanColorSettings, linearContrast), sizeof(uint32_t)},
        };
        const VkSpecializationInfo specialization{7, entries, sizeof(settings_), &settings_};
        VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipeline.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        pipeline.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipeline.stage.module = shader;
        pipeline.stage.pName = "main";
        pipeline.stage.pSpecializationInfo = &specialization;
        pipeline.layout = pipelineLayout_;
        const auto result = Fn<PFN_vkCreateComputePipelines>("vkCreateComputePipelines")(
            device_, VK_NULL_HANDLE, 1, &pipeline, nullptr, &pipeline_);
        Fn<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(device_, shader, nullptr);
        if (result != VK_SUCCESS) return false;

        VkDescriptorPoolSize poolSize{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 64};
        VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        pool.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        pool.maxSets = poolSize.descriptorCount;
        pool.poolSizeCount = 1;
        pool.pPoolSizes = &poolSize;
        return Fn<PFN_vkCreateDescriptorPool>("vkCreateDescriptorPool")(device_, &pool, nullptr, &pool_) == VK_SUCCESS;
    }

    VkDescriptorSet DescriptorFor(VkImageView view)
    {
        if (auto set = colorSets_.find(view); set != colorSets_.end()) return set->second;
        VkDescriptorSetAllocateInfo allocate{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        allocate.descriptorPool = pool_;
        allocate.descriptorSetCount = 1;
        allocate.pSetLayouts = &setLayout_;
        VkDescriptorSet set{};
        if (Fn<PFN_vkAllocateDescriptorSets>("vkAllocateDescriptorSets")(device_, &allocate, &set) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        const VkDescriptorImageInfo image{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = set;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        write.pImageInfo = &image;
        Fn<PFN_vkUpdateDescriptorSets>("vkUpdateDescriptorSets")(device_, 1, &write, 0, nullptr);
        colorSets_[view] = set;
        return set;
    }

    void ImageBarrier(VkCommandBuffer command, VkImage image, VkAccessFlags source, VkAccessFlags destination)
    {
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcAccessMask = source;
        barrier.dstAccessMask = destination;
        barrier.oldLayout = barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        Fn<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(command,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &barrier);
    }

    VkDevice device_;
    PFN_vkGetDeviceProcAddr next_;
    VulkanColorSettings settings_;
    std::mutex mutex_;
    std::unordered_map<VkImage, ImageKind> images_;
    std::unordered_map<VkImageView, ImageView> views_;
    std::unordered_map<VkPipelineLayout, bool> layouts_;
    std::unordered_map<VkDescriptorSet, Bindings> sets_;
    std::unordered_map<VkCommandBuffer, Command> commands_;
    std::unordered_map<VkImageView, VkDescriptorSet> colorSets_;
    VkDescriptorSetLayout setLayout_{};
    VkPipelineLayout pipelineLayout_{};
    VkPipeline pipeline_{};
    VkDescriptorPool pool_{};
    bool attempted_ = false;
};

} // namespace gxr
