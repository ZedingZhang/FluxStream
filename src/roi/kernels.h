#pragma once

#include <cuda_runtime_api.h>
#include <cstdint>

namespace flux::roi {
struct Ranking {
    float* probability;
    float* sorted;
    int* indices;
    int* order;
    void* scratch;
    size_t bytes;
};
cudaError_t normalize(const unsigned char* image, void* input, cudaStream_t stream);
cudaError_t rank(Ranking& buffers, std::int8_t* output, cudaStream_t stream);
} // namespace flux::roi
