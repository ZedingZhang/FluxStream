#include "backend.h"
#include "shader.h"
#include "kernels.h"

#include <cuda_runtime.h>
#include <cuda_d3d11_interop.h>
#include <NvInferRuntime.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <thread>
#include <vector>

namespace flux::roi {
namespace {

using namespace nvinfer1;

void require(bool ok)
{
    if (!ok)
        throw std::runtime_error("ROI backend unavailable");
}

void cuda_check(cudaError_t result)
{
    if (result != cudaSuccess) {
        std::fprintf(stderr, "ROI CUDA: %s\n", cudaGetErrorString(result));
        require(false);
    }
}

struct Logger final : ILogger {
    void log(Severity level, const char* msg) noexcept override
    {
        if (level <= Severity::kERROR)
            std::fprintf(stderr, "ROI TensorRT: %s\n", msg);
    }
};

Micros timestamp()
{
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

struct Thumbnail {
    ComPtr<ID3D11Texture2D> image;
    ComPtr<ID3D11UnorderedAccessView> target;
    cudaGraphicsResource_t resource = nullptr;

    void init(ID3D11Device* device)
    {
        image = texture(device, 960, 544, DXGI_FORMAT_R8_UNORM, D3D11_BIND_UNORDERED_ACCESS);
        check(device->CreateUnorderedAccessView(image.Get(), nullptr, &target), "roi_thumbnail_target");
        cuda_check(cudaGraphicsD3D11RegisterResource(&resource, image.Get(), cudaGraphicsRegisterFlagsNone));
        cuda_check(cudaGraphicsResourceSetMapFlags(resource, cudaGraphicsMapFlagsReadOnly));
    }

    ~Thumbnail()
    {
        if (resource)
            cudaGraphicsUnregisterResource(resource);
    }
};

struct Inference {
    Logger logger;
    std::unique_ptr<IRuntime> runtime;
    std::unique_ptr<ICudaEngine> engine;
    std::unique_ptr<IExecutionContext> execution;
    cudaStream_t stream{};
    cudaEvent_t begin{}, done{};
    unsigned char* pixels = nullptr;
    void* input = nullptr;
    Ranking ranking{};
    unsigned delay_ms = 0;
    std::int8_t *output = nullptr, *host = nullptr;

    void tensor(const char* name, TensorIOMode mode, DataType type, int h, int w, void* address)
    {
        const auto shape = engine->getTensorShape(name);
        require(shape.nbDims == 4 && shape.d[0] == 1 && shape.d[1] == 1 &&
                shape.d[2] == h && shape.d[3] == w && engine->getTensorDataType(name) == type &&
                engine->getTensorIOMode(name) == mode && engine->getTensorFormat(name) == TensorFormat::kLINEAR &&
                engine->getTensorLocation(name) == TensorLocation::kDEVICE &&
                execution->setTensorAddress(name, address));
    }

    void init(const wchar_t* path)
    {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        const std::streamoff size = file.tellg();
        require(size >= 0 && valid_plan_size(static_cast<std::uintmax_t>(size)));
        std::vector<char> bytes(static_cast<size_t>(size));
        require(bool(file.seekg(0).read(bytes.data(), size)));
        runtime.reset(createInferRuntime(logger));
        require(bool(runtime));
        engine.reset(runtime->deserializeCudaEngine(bytes.data(), bytes.size()));
        require(engine && engine->getNbIOTensors() == 2);
        execution.reset(engine->createExecutionContext());
        require(bool(execution));

        cuda_check(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking));
        cuda_check(cudaEventCreate(&begin));
        cuda_check(cudaEventCreateWithFlags(&done, cudaEventBlockingSync));
        cuda_check(cudaMalloc(&pixels, 960 * 544));
        cuda_check(cudaMalloc(&input, 960 * 544 * 2));
        cuda_check(cudaMalloc(&ranking.probability, blocks * sizeof(float)));
        cuda_check(cudaMalloc(&ranking.sorted, blocks * sizeof(float)));
        cuda_check(cudaMalloc(&ranking.indices, blocks * sizeof(int)));
        cuda_check(cudaMalloc(&ranking.order, blocks * sizeof(int)));
        cuda_check(cudaMalloc(&output, blocks));
        cuda_check(cudaMallocHost(&host, blocks));
        cuda_check(rank(ranking, output, stream));
        cuda_check(cudaMalloc(&ranking.scratch, ranking.bytes));
        tensor("luma", TensorIOMode::kINPUT, DataType::kHALF, 544, 960, input);
        tensor("probability", TensorIOMode::kOUTPUT, DataType::kFLOAT, rows, columns, ranking.probability);

        cuda_check(cudaMemsetAsync(pixels, 16, 960 * 544, stream));
        run(0); // Warm up all kernels before advertising the optional backend.
    }

    void copy(cudaGraphicsResource_t resource, Timing& timing)
    {
        const auto start = timestamp();
        cuda_check(cudaGraphicsMapResources(1, &resource, stream));
        timing.map_us = timestamp() - start;
        cudaArray_t array{};
        auto status = cudaGraphicsSubResourceGetMappedArray(&array, resource, 0, 0);
        if (status == cudaSuccess)
            status = cudaMemcpy2DFromArrayAsync(pixels, 960, array, 0, 0, 960, 544,
                                                cudaMemcpyDeviceToDevice, stream);
        const auto copied = timestamp();
        cuda_check(cudaGraphicsUnmapResources(1, &resource, stream));
        timing.unmap_us = timestamp() - copied;
        cuda_check(status);
    }

    Micros run(unsigned delay)
    {
        cuda_check(cudaEventRecord(begin, stream));
        cuda_check(normalize(pixels, input, stream));
        require(execution->enqueueV3(stream));
        cuda_check(rank(ranking, output, stream));
        // The overload test delays this stream's completion, never the codec.
        if (delay) {
            delay_ms = delay;
            cuda_check(cudaLaunchHostFunc(stream, [](void* p) { Sleep(*static_cast<unsigned*>(p)); }, &delay_ms));
        }
        cuda_check(cudaMemcpyAsync(host, output, blocks, cudaMemcpyDeviceToHost, stream));
        cuda_check(cudaEventRecord(done, stream));
        cuda_check(cudaEventSynchronize(done));
        float ms = 0;
        cuda_check(cudaEventElapsedTime(&ms, begin, done));
        return static_cast<Micros>(ms * 1000);
    }

    ~Inference()
    {
        if (stream)
            cudaStreamSynchronize(stream);
        execution.reset();
        engine.reset();
        runtime.reset();
        if (begin) cudaEventDestroy(begin);
        if (done) cudaEventDestroy(done);
        if (stream) cudaStreamDestroy(stream);
        if (host) cudaFreeHost(host);
        for (void* ptr : {input, static_cast<void*>(pixels), static_cast<void*>(output), ranking.scratch,
                          static_cast<void*>(ranking.probability), static_cast<void*>(ranking.sorted),
                          static_cast<void*>(ranking.indices), static_cast<void*>(ranking.order)})
            if (ptr) cudaFree(ptr);
    }
};

// Exactly one ticket. Release/acquire publishes the thumbnail index to the
// worker and the completed pinned buffer back to the codec queue.
class Worker {
    int ordinal_ = 0;
    Shader shader_;
    ComPtr<ID3D11Texture2D> scratch_;
    ComPtr<ID3D11ShaderResourceView> luma_;
    Thumbnail slots_[2];
    Inference inference_;
    enum State { idle, submitted, complete, failed, stop };
    std::atomic<State> state_{idle};
    std::thread thread_;
    Timing timing_{};
    unsigned delay_ = 0, slot_ = 0;
    Micros start_ = 0;

    void process() noexcept
    {
        try {
            for (;;) {
                auto state = state_.load();
                if (state == stop)
                    return;
                if (state != submitted) {
                    state_.wait(state);
                    continue;
                }
                cuda_check(cudaSetDevice(ordinal_));
                timing_ = {.slot = slot_};
                inference_.copy(slots_[slot_].resource, timing_);
                timing_.gpu_us = inference_.run(delay_);
                timing_.total_us = timestamp() - start_;
                if (!state_.compare_exchange_strong(state, complete))
                    return; // shutdown raced completion
            }
        } catch (...) {
            state_ = failed;
        }
    }

public:
    void init(ID3D11Device* device, const wchar_t* path, const InitTrace* trace)
    {
        unsigned count = 0;
        cuda_check(cudaD3D11GetDevices(&count, &ordinal_, 1, device, cudaD3D11DeviceListAll));
        require(count == 1);
        cuda_check(cudaSetDevice(ordinal_));
        if (trace)
            trace->mapped(device, ordinal_);
        inference_.init(path);
        for (auto& slot : slots_)
            slot.init(device);
        scratch_ = texture(device, width, height, DXGI_FORMAT_NV12, D3D11_BIND_SHADER_RESOURCE);
        D3D11_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R8_UNORM;
        view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipLevels = 1;
        check(device->CreateShaderResourceView(scratch_.Get(), &view, &luma_), "roi_luma_view");
        shader_.init(device, R"(
            Texture2D<float> src : register(t0);
            RWTexture2D<unorm float> dst : register(u0);
            uint y(uint2 p) { return (uint)round(src[p] * 255.0); }
            [numthreads(16,16,1)]
            void main(uint3 id : SV_DispatchThreadID) {
                uint2 p = id.xy * 2;
                uint sum = y(p) + y(p + uint2(1,0)) + y(p + uint2(0,1)) + y(p + 1);
                dst[id.xy] = (id.y >= 540 ? 16 : (sum + 2) / 4) / 255.0;
            })");
        thread_ = std::thread([this] { process(); });
    }

    bool start(ID3D11Texture2D* nv12, unsigned delay)
    {
        if (state_ != idle)
            return false;
        start_ = timestamp();
        slot_ ^= 1;
        delay_ = delay;
        shader_.context->CopyResource(scratch_.Get(), nv12);
        shader_.run(luma_.Get(), slots_[slot_].target.Get(), 60, 34);
        shader_.context->Flush();
        state_ = submitted;
        state_.notify_one();
        return true;
    }

    int poll(std::int8_t* dest, Timing* timing)
    {
        const auto state = state_.load();
        if (state != complete)
            return state == failed ? -1 : 0;
        std::memcpy(dest, inference_.host, blocks);
        *timing = timing_;
        state_ = idle;
        return 1;
    }

    ~Worker()
    {
        if (thread_.joinable()) {
            state_ = stop;
            state_.notify_one();
            thread_.join();
            // The session can be closed on a different thread from init().
            cudaSetDevice(ordinal_);
        }
    }
};

} // namespace

extern "C" __declspec(dllexport) bool flux_ai_open_v2(ID3D11Device* device, const wchar_t* path,
                                                      Backend* out, const InitTrace* trace) noexcept
{
    // Report the original error before releasing the partially built worker.
    std::unique_ptr<Worker> worker;
    try {
        worker = std::make_unique<Worker>();
        worker->init(device, path, trace);
        *out = {
            worker.release(),
            [](void* p, ID3D11Texture2D* image, unsigned ms) noexcept {
                return static_cast<Worker*>(p)->start(image, ms);
            },
            [](void* p, std::int8_t* map, Timing* time) noexcept {
                return static_cast<Worker*>(p)->poll(map, time);
            },
            [](void* p) noexcept { delete static_cast<Worker*>(p); }
        };
        return true;
    } catch (const ShaderError& error) {
        if (trace)
            trace->failure(error.what(), error.hr, device);
        std::fprintf(stderr, "ROI: %s HRESULT 0x%08lX\n", error.what(), static_cast<unsigned long>(error.hr));
        return false;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "ROI: %s\n", error.what());
        return false;
    }
}

extern "C" __declspec(dllexport) bool flux_ai_open_v1(ID3D11Device* device, const wchar_t* path,
                                                      Backend* out) noexcept
{
    return flux_ai_open_v2(device, path, out, nullptr);
}

} // namespace flux::roi
