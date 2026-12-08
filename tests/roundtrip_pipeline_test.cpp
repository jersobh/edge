#include "offload_roundtrip.hpp"

#include <array>
#include <string>

namespace {

struct Fence {
    char stage;
    bool signaled = true;
};

std::string submits;
unsigned waitCalls = 0;
const VkSemaphore appWait = (VkSemaphore)1;

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
}

VkFence handle(Fence& fence) { return (VkFence)&fence; }
Fence& state(VkFence fence) { return *(Fence*)fence; }

VKAPI_ATTR VkResult VKAPI_CALL wait(VkDevice, uint32_t count, const VkFence* fences, VkBool32,
                                     uint64_t) {
    ++waitCalls;
    for (uint32_t i = 0; i < count; ++i) state(fences[i]).signaled = true;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL reset(VkDevice, uint32_t count, const VkFence* fences) {
    for (uint32_t i = 0; i < count; ++i) {
        check(state(fences[i]).signaled, "Reset a fence before its work completed");
        state(fences[i]).signaled = false;
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL submit(VkQueue, uint32_t count, const VkSubmitInfo* info,
                                       VkFence fence) {
    check(count == 1 && !state(fence).signaled, "Unexpected submit");
    const char stage = state(fence).stage;
    check(info->waitSemaphoreCount == (stage == 'A' ? 1u : 0u),
          "App semaphore must be consumed by stage A only");
    if (stage == 'A')
        check(info->pWaitSemaphores[0] == appWait, "Wrong app semaphore");
    submits += stage;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL resetCmd(VkCommandBuffer, VkCommandBufferResetFlags) {
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL beginCmd(VkCommandBuffer, const VkCommandBufferBeginInfo*) {
    return VK_SUCCESS;
}
VKAPI_ATTR VkResult VKAPI_CALL endCmd(VkCommandBuffer) { return VK_SUCCESS; }
VKAPI_ATTR void VKAPI_CALL barrier(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags,
                                  VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t,
                                  const VkBufferMemoryBarrier*, uint32_t,
                                  const VkImageMemoryBarrier*) {}
VKAPI_ATTR void VKAPI_CALL upload(VkCommandBuffer, VkBuffer, VkImage, VkImageLayout, uint32_t,
                                 const VkBufferImageCopy*) {}
VKAPI_ATTR void VKAPI_CALL download(VkCommandBuffer, VkImage, VkImageLayout, VkBuffer, uint32_t,
                                   const VkBufferImageCopy*) {}

void init(DeviceContext& ctx) {
    ctx.vk.loaded = true;
    ctx.vk.WaitForFences = wait;
    ctx.vk.ResetFences = reset;
    ctx.vk.QueueSubmit = submit;
    ctx.vk.ResetCommandBuffer = resetCmd;
    ctx.vk.BeginCommandBuffer = beginCmd;
    ctx.vk.EndCommandBuffer = endCmd;
    ctx.vk.CmdPipelineBarrier = barrier;
    ctx.vk.CmdCopyBufferToImage = upload;
    ctx.vk.CmdCopyImageToBuffer = download;
}

} // namespace

int main() {
    DeviceContext dgpu, igpu;
    init(dgpu);
    init(igpu);
    FrameTransfer fwd, back;
    fwd.srcCtx = back.dstCtx = &dgpu;
    back.srcCtx = fwd.dstCtx = &igpu;
    fwd.backend = back.backend = TransferBackend::SharedHost;
    std::array<Fence, FrameTransfer::kSlots> a{{{'A'}, {'A'}, {'A'}}};
    std::array<Fence, FrameTransfer::kSlots> b{{{'B'}, {'B'}, {'B'}}};
    std::array<Fence, FrameTransfer::kSlots> c{{{'C'}, {'C'}, {'C'}}};
    for (int i = 0; i < FrameTransfer::kSlots; ++i) {
        fwd.slots[i].srcFence = handle(a[i]);
        back.slots[i].srcFence = handle(b[i]);
        back.slots[i].dstFence = handle(c[i]);
    }

    GpuImage source, output;
    const VkPipelineStageFlags waits = VK_PIPELINE_STAGE_TRANSFER_BIT;
    auto record = [](void* user, VkCommandBuffer, const GpuImage&) -> const GpuImage& {
        return *static_cast<GpuImage*>(user);
    };
    for (int run = 0; run < 2; ++run) {
        for (int frame = 0; frame < 60; ++frame) {
            submits.clear();
            waitCalls = 0;
            const auto& result = OffloadRoundTrip::submitCustom(
                fwd, back, record, &output, source, 1, &appWait, &waits);
            const int presented = frame < 3 ? 0 : (frame - 2) % FrameTransfer::kSlots;
            check(&result == &back.slots[presented].dstOptimal, "Presented the wrong frame");
            if (frame == 0) check(submits == "ABC", "Cold start didn't drain the pipeline");
            if (frame >= 3) {
                check(submits == "CAB", "Return copy didn't run before newer work");
                check(waitCalls == 4, "Expected four essential fence waits in steady state");
            }
        }
        fwd.resetPipeline();
        back.resetPipeline();
    }
}
