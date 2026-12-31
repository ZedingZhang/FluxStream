#include "kernels.h"
#include "policy.h"

#include <cub/device/device_radix_sort.cuh>
#include <cuda_fp16.h>

namespace flux::roi {
namespace {
__global__ void prepare(const unsigned char* bytes, __half* input)
{
    unsigned i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < 960 * 544)
        input[i] = __float2half_rn((float(bytes[i]) - 16.0f) / 219.0f);
}

__global__ void raster(int* indices)
{
    unsigned i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < blocks)
        indices[i] = i;
}

__global__ void select(const float* sorted, const int* order, signed char* map)
{
    unsigned i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i < blocks)
        map[order[i]] = i < budget && sorted[i] >= threshold && sorted[i] <= 1.0f ? delta : 0;
}
} // namespace

cudaError_t normalize(const unsigned char* image, void* input, cudaStream_t stream)
{
    prepare<<<960 * 544 / 256, 256, 0, stream>>>(image, static_cast<__half*>(input));
    return cudaGetLastError();
}

cudaError_t rank(Ranking& r, std::int8_t* output, cudaStream_t stream)
{
    constexpr unsigned groups = (blocks + 255) / 256;
    // CUB's stable sort keeps equal-probability blocks in raster order.
    if (r.scratch) {
        raster<<<groups, 256, 0, stream>>>(r.indices);
        if (auto status = cudaGetLastError(); status != cudaSuccess)
            return status;
    }
    const auto status = cub::DeviceRadixSort::SortPairsDescending(
        r.scratch, r.bytes, r.probability, r.sorted, r.indices, r.order, blocks, 0, 32, stream);
    if (status != cudaSuccess || !r.scratch)
        return status; // Initial storage-size query.
    select<<<groups, 256, 0, stream>>>(r.sorted, r.order, output);
    return cudaGetLastError();
}
} // namespace flux::roi
