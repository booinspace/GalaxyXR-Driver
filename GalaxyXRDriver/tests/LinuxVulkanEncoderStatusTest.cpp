#include "../linux/VulkanEncoderStatus.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    const std::filesystem::path output(argv[1]);
    std::filesystem::remove(output);
    try {
        gxr::VulkanEncoderStatus writer(argv[1]);
        const auto session = reinterpret_cast<VkVideoSessionKHR>(1);
        const auto command = reinterpret_cast<VkCommandBuffer>(2);
        const auto require = [](bool condition, const char* message) {
            if (!condition) throw std::runtime_error(message);
        };

        VkVideoProfileInfoKHR profile{VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR};
        profile.videoCodecOperation = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
        profile.lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
        profile.chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
        writer.Create(session, profile);
        VkVideoEncodeH265RateControlLayerInfoKHR h265{VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_RATE_CONTROL_LAYER_INFO_KHR};
        h265.useMaxFrameSize = VK_TRUE;
        h265.maxFrameSize.frameISize = 65536;
        VkVideoEncodeRateControlLayerInfoKHR layer{VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_LAYER_INFO_KHR};
        layer.pNext = &h265;
        layer.averageBitrate = 200'000'000;
        layer.maxBitrate = 250'000'000;
        VkVideoEncodeRateControlInfoKHR rate{VK_STRUCTURE_TYPE_VIDEO_ENCODE_RATE_CONTROL_INFO_KHR};
        rate.rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
        rate.layerCount = 1;
        rate.pLayers = &layer;
        VkVideoBeginCodingInfoKHR begin{VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR};
        begin.videoSession = session;
        begin.pNext = &rate;
        writer.Begin(command, begin);
        writer.Submitted(command);
        require(!std::filesystem::exists(output), "Published a session without an encode");
        writer.Encode(command, {1536, 6144});
        require(!std::filesystem::exists(output), "Published before submission");
        writer.Submitted(command);
        const auto read = [&] { std::ifstream file(output); return nlohmann::json::parse(file); };
        const auto encoded = read();
        require(encoded["codec"] == "HEVC" && encoded["luma_bits"] == 10 && encoded["chroma_bits"] == 10,
                "Incorrect codec profile");
        require(encoded["width"] == 1536 && encoded["height"] == 6144, "Incorrect encoded extent");
        require(encoded["average_bps"] == 200'000'000 && encoded["peak_bps"] == 250'000'000
                && encoded["keyframe_budget_bytes"] == 65536, "Incorrect Vulkan rate parameters");

        VkVideoCodingControlInfoKHR control{VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR};
        control.flags = VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR;
        control.pNext = &rate;
        layer.averageBitrate = 180'000'000;
        h265.useMaxFrameSize = VK_FALSE;
        writer.Control(command, control);
        writer.Encode(command, {1536, 6144});
        writer.Submitted(command);
        require(read()["average_bps"] == 180'000'000 && read()["keyframe_budget_bytes"] == 0,
                "Rate update did not replace the previous budget");

        writer.Forget(command);
        writer.Destroy(session);
        writer.Begin(command, begin);
        writer.Encode(command, {1920, 1080});
        writer.Submitted(command);
        require(read()["width"] == 1536, "Destroyed session was published again");
        std::filesystem::remove(output);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
