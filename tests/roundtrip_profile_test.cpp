#include "roundtrip_profile.hpp"

#include <cmath>

namespace {

bool createFails = false;
bool available = true;
unsigned creates = 0, destroys = 0, reads = 0, resets = 0, writes = 0;
const VkQueryPool fakePool = (VkQueryPool)1;

void check(bool condition, const char* message) {
    if (condition) return;
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
}

VKAPI_ATTR VkResult VKAPI_CALL createPool(VkDevice, const VkQueryPoolCreateInfo* info,
                                         const VkAllocationCallbacks*, VkQueryPool* pool) {
    ++creates;
    check(info->queryType == VK_QUERY_TYPE_TIMESTAMP && info->queryCount == 12,
          "Expected four queries per slot");
    if (createFails) return VK_ERROR_OUT_OF_HOST_MEMORY;
    *pool = fakePool;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL destroyPool(VkDevice, VkQueryPool pool, const VkAllocationCallbacks*) {
    check(pool == fakePool, "Destroy called with wrong pool");
    ++destroys;
}

VKAPI_ATTR VkResult VKAPI_CALL readQueries(VkDevice, VkQueryPool pool, uint32_t first,
                                           uint32_t count, size_t size, void* data,
                                           VkDeviceSize stride, VkQueryResultFlags flags) {
    ++reads;
    check(pool == fakePool && first == 4 && count == 4, "Read the wrong slot");
    check(size == 4 * sizeof(uint64_t) && stride == sizeof(uint64_t), "Wrong result size");
    check(flags == VK_QUERY_RESULT_64_BIT, "Query reads must never wait");
    if (!available) return VK_NOT_READY;
    const uint64_t ticks[] = {250, 5, 6, 8};
    std::memcpy(data, ticks, sizeof(ticks));
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL resetQueries(VkCommandBuffer, VkQueryPool, uint32_t first,
                                        uint32_t count) {
    check(first == 4 && count == 4, "Reset the wrong slot");
    ++resets;
}

VKAPI_ATTR void VKAPI_CALL timestamp(VkCommandBuffer, VkPipelineStageFlagBits stage,
                                     VkQueryPool, uint32_t query) {
    check((writes == 0 && query == 4 && stage == VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT) ||
              (writes == 1 && query == 5 && stage == VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT),
          "Recorded the wrong timestamp");
    ++writes;
}

} // namespace

int main() {
    DeviceContext ctx;
    ctx.vk.CreateQueryPool = createPool;
    ctx.vk.DestroyQueryPool = destroyPool;
    ctx.vk.GetQueryPoolResults = readQueries;
    ctx.vk.CmdResetQueryPool = resetQueries;
    ctx.vk.CmdWriteTimestamp = timestamp;

    roundtrip_profile::Queries<3> queries;
    queries.init(ctx, 4);
    check(creates == 0, "Timestamp pools must not be used on unsupported queues");
    queries.destroy(&ctx);

    ctx.timestampValidBits = 8;
    ctx.timestampPeriod = 2.0f;
    createFails = true;
    queries.init(ctx, 4);
    queries.init(ctx, 4);
    check(creates == 1 && !queries.pool, "Allocation failure must disable query capture");
    queries.destroy(&ctx);
    createFails = false;
    queries.init(ctx, 4);
    queries.begin(ctx, VK_NULL_HANDLE, 1, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
    queries.stamp(ctx, VK_NULL_HANDLE, 1, 1);
    check(resets == 1 && writes == 2, "Query range not recorded");

    roundtrip_profile::Metric first, second, third;
    queries.read(ctx, 1, {&first, &second, &third});
    check(reads == 0, "Unsubmitted slots must not be read");
    queries.submitted(1);
    available = false;
    queries.read(ctx, 1, {&first, &second, &third});
    queries.read(ctx, 1, {&first, &second, &third});
    check(reads == 1 && first.count == 0, "Unavailable results must be skipped");
    available = true;
    queries.submitted(1);
    queries.read(ctx, 1, {&first, &second, &third});
    check(reads == 2 && first.count == 1 && second.count == 1 && third.count == 1 &&
              std::abs(first.sum - 22e-6) < 1e-12 && std::abs(second.sum - 2e-6) < 1e-12 &&
              std::abs(third.sum - 4e-6) < 1e-12,
          "Wrapped GPU timestamps were not converted to milliseconds correctly");
    queries.destroy(&ctx);
    check(destroys == 1 && !queries.pool && !queries.tried, "Query lifetime was not reset");
}
