#pragma once

#include <vulkan/vulkan.h>
#include <nlohmann/json.hpp>

#include <cstdio>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unistd.h>

namespace gxr {

class VulkanEncoderStatus {
public:
    explicit VulkanEncoderStatus(const char* path) : path_(path) {}

    void Create(VkVideoSessionKHR session, const VkVideoProfileInfoKHR& profile)
    {
        if (!(profile.videoCodecOperation & kEncodeOperations)) return;
        std::lock_guard lock(mutex_);
        sessions_[session] = {profile.videoCodecOperation, profile.lumaBitDepth, profile.chromaBitDepth};
    }

    void Destroy(VkVideoSessionKHR session)
    {
        std::lock_guard lock(mutex_);
        sessions_.erase(session);
    }

    void Begin(VkCommandBuffer command, const VkVideoBeginCodingInfoKHR& info)
    {
        std::lock_guard lock(mutex_);
        if (auto session = sessions_.find(info.videoSession); session != sessions_.end()) {
            auto& state = commands_[command];
            state.current = session->second;
            ReadRate(state.current, info.pNext);
        }
    }

    void Control(VkCommandBuffer command, const VkVideoCodingControlInfoKHR& info)
    {
        if (!(info.flags & VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR)) return;
        std::lock_guard lock(mutex_);
        if (auto entry = commands_.find(command); entry != commands_.end())
            ReadRate(entry->second.current, info.pNext);
    }

    void Encode(VkCommandBuffer command, VkExtent2D extent)
    {
        std::lock_guard lock(mutex_);
        if (auto entry = commands_.find(command); entry != commands_.end()) {
            entry->second.encoded = entry->second.current;
            entry->second.encoded.width = extent.width;
            entry->second.encoded.height = extent.height;
        }
    }

    void Forget(VkCommandBuffer command)
    {
        std::lock_guard lock(mutex_);
        commands_.erase(command);
    }

    void Submitted(VkCommandBuffer command)
    {
        std::lock_guard lock(mutex_);
        const auto entry = commands_.find(command);
        if (entry == commands_.end()) return;
        const auto& item = entry->second.encoded;
        if (!item.width) return;
        if (published_ && item == lastPublished_) return;
        const nlohmann::json fields{
            {"pid", getpid()}, {"codec", CodecName(item.codec)}, {"luma_bits", Bits(item.luma)},
            {"chroma_bits", Bits(item.chroma)}, {"width", item.width}, {"height", item.height},
            {"rate_mode", item.rateMode}, {"average_bps", item.average}, {"peak_bps", item.peak},
            {"keyframe_budget_bytes", item.keyframeBudget},
        };
        if (WriteSnapshot(fields.dump() + "\n")) {
            lastPublished_ = item;
            published_ = true;
        }
    }

private:
    static constexpr auto kEncodeOperations = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR
        | VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR
#ifdef VK_KHR_video_encode_av1
        | VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR
#endif
        ;

    struct Status {
        VkVideoCodecOperationFlagBitsKHR codec{};
        VkVideoComponentBitDepthFlagsKHR luma{}, chroma{};
        uint32_t width{}, height{}, rateMode{};
        uint64_t average{}, peak{};
        uint32_t keyframeBudget{};
        bool operator==(const Status& other) const
        {
            return std::tie(codec, luma, chroma, width, height, rateMode, average, peak, keyframeBudget)
                == std::tie(other.codec, other.luma, other.chroma, other.width, other.height,
                    other.rateMode, other.average, other.peak, other.keyframeBudget);
        }
    };
    struct Command { Status current{}, encoded{}; };

    static const char* CodecName(VkVideoCodecOperationFlagBitsKHR value)
    {
        switch (value) {
            case VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR: return "H.264";
            case VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR: return "HEVC";
#ifdef VK_KHR_video_encode_av1
            case VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR: return "AV1";
#endif
            default: return "unknown";
        }
    }

    static uint32_t Bits(VkVideoComponentBitDepthFlagsKHR value)
    {
        switch (value) {
            case VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR: return 8;
            case VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR: return 10;
            case VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR: return 12;
            default: return 0;
        }
    }

    static void ReadRate(Status& status, const void* extensions)
    {
        status.rateMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR;
        status.average = status.peak = status.keyframeBudget = 0;
        for (auto* info = static_cast<const VkBaseInStructure*>(extensions); info; info = info->pNext) {
            if (info->sType != VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR) continue;
            const auto& rate = *reinterpret_cast<const VkVideoEncodeRateControlInfoKHR*>(info);
            status.rateMode = rate.rateControlMode;
            if (rate.layerCount != 1 || !rate.pLayers) return;
            const auto& layer = rate.pLayers[0];
            status.average = layer.averageBitrate;
            status.peak = layer.maxBitrate;
            for (auto* ext = static_cast<const VkBaseInStructure*>(layer.pNext); ext; ext = ext->pNext) {
                if (ext->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_RATE_CONTROL_LAYER_INFO_KHR) {
                    const auto& h265 = *reinterpret_cast<const VkVideoEncodeH265RateControlLayerInfoKHR*>(ext);
                    if (h265.useMaxFrameSize) status.keyframeBudget = h265.maxFrameSize.frameISize;
                }
                if (ext->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_RATE_CONTROL_LAYER_INFO_KHR) {
                    const auto& h264 = *reinterpret_cast<const VkVideoEncodeH264RateControlLayerInfoKHR*>(ext);
                    if (h264.useMaxFrameSize) status.keyframeBudget = h264.maxFrameSize.frameISize;
                }
            }
            return;
        }
    }

    bool WriteSnapshot(const std::string& data)
    {
        std::string temporary = path_ + ".XXXXXX";
        const int fd = mkstemp(temporary.data());
        if (fd < 0) return false;
        const bool written = write(fd, data.data(), data.size()) == static_cast<ssize_t>(data.size());
        const bool closed = close(fd) == 0;
        if (written && closed && rename(temporary.c_str(), path_.c_str()) == 0) return true;
        unlink(temporary.c_str());
        return false;
    }

    std::string path_;
    std::mutex mutex_;
    std::unordered_map<VkVideoSessionKHR, Status> sessions_;
    std::unordered_map<VkCommandBuffer, Command> commands_;
    Status lastPublished_{};
    bool published_{};
};

} // namespace gxr
