/// FFTs on the GPU as a pipeline stage: signal -> fft -> check.
///
///     gpu_fft
///
/// The source makes blocks of complex samples, each transform holding one tone plus noise. The FFT
/// stage runs them through cubek-fft on wgpu, like the example of that name in the Rust library, and the
/// last stage checks that the strongest bin is the one the tone was put in.
///
/// What matters when a stage uses a GPU:
/// - Work goes there in large batches, here one block of 64 transforms per submission.
/// - Several submissions are in flight, so that the GPU computes one while the next is copied. The
///   stage only waits when `InFlight` are pending.
/// - Results therefore come out later than blocks go in. idle() and finish() push what is still in
///   flight, so that nothing gets stuck when the stream pauses or ends.
/// - One thread owns the device, which is what a stage gives you anyway.

#include <fft_bridge/lib.h>
#include <cppdatastream/cppdatastream.hpp>

#include <algorithm>
#include <chrono>
#include <complex>
#include <cstdint>
#include <deque>
#include <iostream>
#include <numbers>
#include <random>
#include <string>
#include <vector>

namespace cds = cppdatastream;
using Clock = std::chrono::steady_clock;

/// Points per transform.
constexpr std::size_t Size = 4096;
/// Transforms per block.
constexpr std::size_t BatchSize = 64;
constexpr std::size_t InFlight = 3;
constexpr auto Duration = std::chrono::seconds(2);

/// `BatchSize` transforms of `Size` samples each. cubek-fft wants real and imaginary parts apart.
struct Batch
{
    /// The number of the first transform in this batch.
    std::uint64_t first{0};
    std::vector<float> re = std::vector<float>(Size * BatchSize);
    std::vector<float> im = std::vector<float>(Size * BatchSize);
};

/// The bin that the tone of a transform is in.
std::size_t toneBin(std::uint64_t transform) { return transform * 37 % Size; }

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
        for(std::uint64_t first = 0; first < Size; first += BatchSize) {
            Batch batch{first};
            for(std::size_t i = 0; i < Size * BatchSize; ++i) {
                const auto cycles = toneBin(first + i / Size) * (i % Size) % Size;
                const auto phase = 2 * std::numbers::pi_v<float> * static_cast<float>(cycles) / Size;
                const auto tone = std::polar(1.0F, phase);
                batch.re[i] = tone.real() + noise(random);
                batch.im[i] = tone.imag() + noise(random);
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

    explicit Fft(rust::Box<gpu::Fft> gpu) : _gpu(std::move(gpu)) {}

    void process(cds::Block<Batch> batch, cds::Output<Batch>& out)
    {
        if(_pending.size() == InFlight)
            collect(out);
        _gpu->submit(slice(batch->re), slice(batch->im));
        _pending.push_back(batch->first);
    }

    void idle(cds::Output<Batch>& out)
    {
        while(!_pending.empty()) collect(out);
    }

    void finish(cds::Output<Batch>& out) { idle(out); }

private:
    static rust::Slice<const float> slice(const std::vector<float>& data) { return {data.data(), data.size()}; }

    /// Waits for the oldest submission and pushes its result.
    void collect(cds::Output<Batch>& out)
    {
        Batch spectra{_pending.front()};
        _pending.pop_front();
        _gpu->collect({spectra.re.data(), spectra.re.size()}, {spectra.im.data(), spectra.im.size()});
        out.push(std::move(spectra));
    }

    rust::Box<gpu::Fft> _gpu;
    /// The `first` of each batch in flight, oldest first.
    std::deque<std::uint64_t> _pending;
};

struct Check
{
    using In = Batch;
    std::uint64_t transforms{0};
    std::uint64_t wrong{0};

    void process(cds::Block<Batch> spectra)
    {
        for(std::size_t i = 0; i < BatchSize; ++i, ++transforms) {
            std::size_t peak = 0;
            float highest = 0;
            for(std::size_t bin = 0; bin < Size; ++bin) {
                const auto re = spectra->re[i * Size + bin];
                const auto im = spectra->im[i * Size + bin];
                const auto power = re * re + im * im;
                if(power > highest) {
                    highest = power;
                    peak = bin;
                }
            }
            wrong += peak != toneBin(spectra->first + i);
        }
    }
};

int run()
{
    auto gpu = gpu::make_fft(Size, BatchSize);
    std::cout << "running on " << std::string(gpu->adapter()) << std::endl;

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
    std::cout << pipeline.snapshot() << result.transforms << " transforms of " << Size << " points, "
              << static_cast<double>(result.transforms * Size) / seconds / 1e6 << " Msamples/s, " << result.wrong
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
