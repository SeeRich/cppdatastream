/// FFTs on the GPU as a pipeline stage: signal -> fft -> check.
///
///     gpu_fft
///
/// The source makes blocks of complex samples, each transform holding one tone plus noise. The FFT
/// stage runs them through VkFFT on Vulkan, and the last stage checks that the strongest bin is the
/// one the tone was put in.
///
/// What matters when a stage uses a GPU:
/// - Work goes there in large batches, here one block of 64 transforms per submission.
/// - Several submissions are in flight, so that the GPU computes one while the next is copied. The
///   stage only waits when all slots are taken.
/// - Results therefore come out later than blocks go in. idle() and finish() push what is still in
///   flight, so that nothing gets stuck when the stream pauses or ends.
/// - One thread owns the device, which is what a stage gives you anyway.

#include "gpu_fft.hpp"

#include <cppdatastream/cppdatastream.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <numbers>
#include <random>
#include <string>
#include <vector>

namespace cds = cppdatastream;
using Clock = std::chrono::steady_clock;
using Sample = std::complex<float>;

constexpr GpuFft::Config Config{.size = 4096, .batch = 64, .slots = 3};
constexpr auto Duration = std::chrono::seconds(2);

struct Batch
{
    /// The number of the first transform in this batch.
    std::uint64_t first{0};
    /// `Config.batch` transforms of `Config.size` samples each.
    std::vector<Sample> samples;
};

/// The bin that the tone of a transform is in.
std::size_t toneBin(std::uint64_t transform) { return transform * 37 % Config.size; }

/// Makes tones in noise. The batches are made up front, so that the source is not the bottleneck.
class Signal
{
public:
    using Out = Batch;

    Signal()
    {
        std::mt19937 random(1);
        std::normal_distribution<float> noise(0, 0.5F);
        // As many as it takes for toneBin() to repeat.
        for(std::uint64_t first = 0; first < Config.size; first += Config.batch) {
            Batch batch{first, std::vector<Sample>(Config.size * Config.batch)};
            for(std::size_t i = 0; i < batch.samples.size(); ++i) {
                const auto cycles = toneBin(first + i / Config.size) * (i % Config.size) % Config.size;
                const auto phase = 2 * std::numbers::pi_v<float> * static_cast<float>(cycles) / Config.size;
                batch.samples[i] = std::polar(1.0F, phase) + Sample(noise(random), noise(random));
            }
            _batches.emplace_back(std::move(batch));
        }
    }

    cds::Flow produce(cds::Output<Batch>& out)
    {
        out.push(_batches[_next++ % _batches.size()]);
        return Clock::now() < _end ? cds::Flow::Continue : cds::Flow::End;
    }

private:
    std::vector<cds::Block<Batch>> _batches;
    std::size_t _next{0};
    Clock::time_point _end{Clock::now() + Duration};
};

class Fft
{
public:
    using In = Batch;
    using Out = Batch;

    explicit Fft(GpuFft gpu) : _gpu(std::move(gpu)), _pending(_gpu.config().slots) {}

    void process(cds::Block<Batch> batch, cds::Output<Batch>& out)
    {
        if(_submitted - _collected == _pending.size())
            collect(out);
        const auto slot = _submitted++ % _pending.size();
        std::copy(batch->samples.begin(), batch->samples.end(), _gpu.input(slot).begin());
        _gpu.submit(slot);
        _pending[slot] = batch->first;
    }

    void idle(cds::Output<Batch>& out)
    {
        while(_collected < _submitted) collect(out);
    }

    void finish(cds::Output<Batch>& out) { idle(out); }

private:
    /// Waits for the oldest submission and pushes its result.
    void collect(cds::Output<Batch>& out)
    {
        const auto slot = _collected++ % _pending.size();
        _gpu.wait(slot);
        const auto result = _gpu.output(slot);
        out.push(Batch{_pending[slot], {result.begin(), result.end()}});
    }

    GpuFft _gpu;
    /// The `first` of the batch in each slot.
    std::vector<std::uint64_t> _pending;
    std::size_t _submitted{0};
    std::size_t _collected{0};
};

struct Check
{
    using In = Batch;
    std::uint64_t transforms{0};
    std::uint64_t wrong{0};

    void process(cds::Block<Batch> spectra)
    {
        for(std::size_t i = 0; i < Config.batch; ++i, ++transforms) {
            const auto begin = spectra->samples.begin() + static_cast<std::ptrdiff_t>(i * Config.size);
            const auto peak = std::max_element(
                begin, begin + Config.size, [](Sample a, Sample b) { return std::norm(a) < std::norm(b); });
            wrong += static_cast<std::size_t>(peak - begin) != toneBin(spectra->first + i);
        }
    }
};

int run()
{
    GpuFft gpu(Config);
    std::cout << "running on " << gpu.adapter() << std::endl;

    cds::Pipeline pipeline;
    const auto signal = pipeline.source("signal", Signal{});
    const auto fft = pipeline.stage("fft", Fft(std::move(gpu)));
    const auto check = pipeline.stage("check", Check{});
    pipeline.connect(signal, fft, cds::Queue::blocking(4));
    pipeline.connect(fft, check, cds::Queue::blocking(4));
    const auto start = Clock::now();
    pipeline.start();
    pipeline.wait();
    const auto seconds = std::chrono::duration<double>(Clock::now() - start).count();

    const auto result = pipeline.with(check, [](const Check& c) { return c; });
    std::cout << pipeline.snapshot() << result.transforms << " transforms of " << Config.size << " points, "
              << static_cast<double>(result.transforms * Config.size) / seconds / 1e6 << " Msamples/s, " << result.wrong
              << " wrong\n";
    return result.wrong == 0 && result.transforms > 0 ? 0 : 1;
}

int main()
{
    try {
        return run();
    } catch(const std::exception& error) {
        std::cerr << "error: " << error.what() << '\n';
        return 1;
    }
}
