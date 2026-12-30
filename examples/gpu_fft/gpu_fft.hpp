#pragma once

#include <complex>
#include <cstddef>
#include <memory>
#include <span>
#include <string>

/// @brief Batched forward complex FFT on the GPU: VkFFT on Vulkan. Knows nothing about pipelines.
///
/// Has `slots` independent buffers, so that several batches can be in flight. For each slot: fill
/// input(), submit(), later wait(), then read output(). To be used by one thread at a time.
class GpuFft
{
public:
    struct Config
    {
        /// Points per transform.
        std::size_t size{4096};
        /// Transforms per submission.
        std::size_t batch{64};
        /// Submissions that may be in flight.
        std::size_t slots{3};
    };

    explicit GpuFft(const Config& config);
    ~GpuFft();
    GpuFft(GpuFft&&) noexcept;
    GpuFft& operator=(GpuFft&&) noexcept;

    [[nodiscard]] const std::string& adapter() const;
    [[nodiscard]] const Config& config() const;

    [[nodiscard]] std::span<std::complex<float>> input(std::size_t slot);
    void submit(std::size_t slot);
    void wait(std::size_t slot);
    [[nodiscard]] std::span<const std::complex<float>> output(std::size_t slot) const;

private:
    struct Impl;
    std::unique_ptr<Impl> _impl;
};
