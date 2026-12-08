#pragma once

#include "dual_devices.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

namespace roundtrip_profile {

using Clock = std::chrono::steady_clock;

inline bool enabled() {
    static const bool on = [] {
        const char* value = std::getenv("EDGESCALE_ROUNDTRIP_PROFILE");
        return value && std::strcmp(value, "1") == 0;
    }();
    return on;
}

inline double elapsedMs(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

struct Metric {
    double sum = 0;
    double max = 0;
    unsigned count = 0;

    void add(double ms) {
        sum += ms;
        if (ms > max) max = ms;
        ++count;
    }

    std::array<char, 48> format() const {
        std::array<char, 48> text{};
        if (count)
            std::snprintf(text.data(), text.size(), "%.3f/%.3f", sum / count, max);
        else
            std::snprintf(text.data(), text.size(), "n/a");
        return text;
    }
};

struct Window {
    Metric download, igpuUpload, upscale, igpuDownload, returnUpload, fenceWait;
    Metric forwardCall, upscaleCall, returnCall;
    unsigned frames = 0;

    void report(bool fused, const char* forward, const char* back) {
        if (++frames != 120) return;
        if (fused) {
            std::fprintf(stderr,
                         "[edgescale] round-trip fused (%s/%s, %u frames): mean/max ms;"
                         " GPU: dgpu-download=%s igpu-upload=%s igpu-upscale=%s igpu-download=%s"
                         " dgpu-return-upload=%s; CPU: fence-waits=%s\n",
                         forward, back, frames, download.format().data(), igpuUpload.format().data(),
                         upscale.format().data(), igpuDownload.format().data(),
                         returnUpload.format().data(), fenceWait.format().data());
        } else {
            std::fprintf(stderr,
                         "[edgescale] round-trip chained (%s/%s, %u frames): mean/max ms;"
                         " CPU call wall time: forward=%s upscale=%s return=%s\n",
                         forward, back, frames, forwardCall.format().data(),
                         upscaleCall.format().data(), returnCall.format().data());
        }
        *this = {};
    }
};

// Each query range belongs to one command/fence slot. Read only after that
// slot's existing fence wait, without VK_QUERY_RESULT_WAIT_BIT.
template <size_t Slots>
struct Queries {
    VkQueryPool pool = VK_NULL_HANDLE;
    uint32_t stride = 0;
    bool tried = false;
    std::array<bool, Slots> pending{};

    void init(const DeviceContext& ctx, uint32_t count) {
        if (tried) return;
        tried = true;
        if (!ctx.timestampValidBits || !ctx.vk.CreateQueryPool || !ctx.vk.DestroyQueryPool ||
            !ctx.vk.CmdResetQueryPool || !ctx.vk.CmdWriteTimestamp || !ctx.vk.GetQueryPoolResults)
            return;
        VkQueryPoolCreateInfo ci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        ci.queryCount = static_cast<uint32_t>(Slots) * count;
        VkQueryPool created = VK_NULL_HANDLE;
        if (ctx.vk.CreateQueryPool(ctx.device, &ci, nullptr, &created) == VK_SUCCESS) {
            pool = created;
            stride = count;
        }
    }

    void read(const DeviceContext& ctx, unsigned slot, std::initializer_list<Metric*> metrics) {
        if (!pool || !pending[slot]) return;
        pending[slot] = false;
        std::array<uint64_t, 4> ticks{};
        if (ctx.vk.GetQueryPoolResults(ctx.device, pool, slot * stride, stride,
                                       sizeof(uint64_t) * stride, ticks.data(), sizeof(uint64_t),
                                       VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
            return;
        const uint64_t mask = ctx.timestampValidBits >= 64
                                  ? UINT64_MAX
                                  : (uint64_t{1} << ctx.timestampValidBits) - 1;
        size_t i = 0;
        for (auto* metric : metrics) {
            const uint64_t delta = (ticks[i + 1] - ticks[i]) & mask;
            metric->add(static_cast<double>(delta) * ctx.timestampPeriod / 1e6);
            ++i;
        }
    }

    void begin(const DeviceContext& ctx, VkCommandBuffer cmd, unsigned slot,
               VkPipelineStageFlagBits stage) const {
        if (!pool) return;
        ctx.vk.CmdResetQueryPool(cmd, pool, slot * stride, stride);
        stamp(ctx, cmd, slot, 0, stage);
    }

    void stamp(const DeviceContext& ctx, VkCommandBuffer cmd, unsigned slot, unsigned index,
               VkPipelineStageFlagBits stage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT) const {
        if (pool) ctx.vk.CmdWriteTimestamp(cmd, stage, pool, slot * stride + index);
    }

    void submitted(unsigned slot) { pending[slot] = pool != VK_NULL_HANDLE; }

    void destroy(const DeviceContext* ctx) {
        if (pool) ctx->vk.DestroyQueryPool(ctx->device, pool, nullptr);
        *this = {};
    }
};

} // namespace roundtrip_profile
