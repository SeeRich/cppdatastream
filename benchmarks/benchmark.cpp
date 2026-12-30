/// Measures what the library itself costs. The Rust library has the same benchmark.
///
///     benchmark [--quick] [filter]
///
/// Each line shows the median of several runs and, in brackets, the slowest and the fastest.

#include <cppdatastream/cppdatastream.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

namespace cds = cppdatastream;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Words = std::vector<std::uint64_t>;

struct Config
{
    int rounds{5};
    std::chrono::milliseconds duration{300};
    std::string filter;
};

double seconds(Clock::duration duration) { return std::chrono::duration<double>(duration).count(); }

/// Runs a measurement a few times and prints a line.
void report(const Config& config, const std::string& name, const char* unit, const std::function<double()>& measure)
{
    if(name.find(config.filter) == std::string::npos)
        return;
    std::vector<double> results;
    for(int i = 0; i < config.rounds; ++i) results.push_back(measure());
    std::sort(results.begin(), results.end());
    std::printf("%-44s %9.2f %-9s [%.2f .. %.2f]\n",
                name.c_str(),
                results[results.size() / 2],
                unit,
                results.front(),
                results.back());
    std::fflush(stdout);
}

/// Pushes the same few blocks over and over, so that only the transport costs anything.
struct Resend
{
    using Out = Words;
    std::vector<cds::Block<Words>> blocks;
    int blocksPerCall;
    std::size_t next{0};

    explicit Resend(std::size_t bytes, int perCall = 1) : blocksPerCall(perCall)
    {
        for(int i = 0; i < 64; ++i) blocks.emplace_back(Words(bytes / 8, 1));
    }

    cds::Flow produce(cds::Output<Words>& out)
    {
        for(int i = 0; i < blocksPerCall; ++i) out.push(blocks[next++ % blocks.size()]);
        return cds::Flow::Continue;
    }
};

/// Allocates and fills every block, like a source that reads from a device.
struct Fill
{
    using Out = Words;
    std::size_t bytes{0};
    std::uint64_t next{0};

    cds::Flow produce(cds::Output<Words>& out)
    {
        out.push(Words(bytes / 8, next++));
        return cds::Flow::Continue;
    }
};

struct Forward
{
    using In = Words;
    using Out = Words;

    void process(cds::Block<Words> block, cds::Output<Words>& out) { out.push(std::move(block)); }
};

/// Reads every word of a block, or only its size.
struct Read
{
    using In = Words;
    bool payload{false};
    std::uint64_t sum{0};

    void process(cds::Block<Words> block)
    {
        sum += payload ? std::accumulate(block->begin(), block->end(), std::uint64_t{0}) : block->size();
    }
};

/// Changes every word of a block.
struct Increment
{
    using In = Words;
    using Out = Words;

    void process(cds::Block<Words> block, cds::Output<Words>& out)
    {
        for(auto& word : block.makeMut()) ++word;
        out.push(std::move(block));
    }
};

/// Runs a pipeline for a while and returns how many blocks per second its first node pushed.
double blocksPerSecond(const Config& config, cds::Pipeline& pipeline)
{
    pipeline.start();
    std::this_thread::sleep_for(config.duration / 5);
    const auto start = Clock::now();
    const auto before = pipeline.snapshot().nodes[0].blocksOut;
    std::this_thread::sleep_for(config.duration);
    const auto blocks = pipeline.snapshot().nodes[0].blocksOut - before;
    const auto rate = static_cast<double>(blocks) / seconds(Clock::now() - start);
    pipeline.stop();
    pipeline.wait();
    return rate;
}

/// One source and `consumers` sinks, each on its own thread.
template <typename S>
double fanOut(const Config& config, S source, int consumers, bool payload)
{
    cds::Pipeline pipeline;
    const auto src = pipeline.source("source", std::move(source));
    for(int i = 0; i < consumers; ++i) pipeline.connect(src, pipeline.stage("sink", Read{payload}));
    return blocksPerSecond(config, pipeline);
}

/// A chain of forwarding stages, inline or each on its own thread.
double chain(const Config& config, int length, bool isInline)
{
    cds::Pipeline pipeline;
    const auto src = pipeline.source("source", Resend(64));
    auto previous = pipeline.inlineStage("first", Forward{});
    pipeline.connect(src, previous);
    for(int i = 0; i < length; ++i) {
        const auto next = isInline ? pipeline.inlineStage("stage", Forward{}) : pipeline.stage("stage", Forward{});
        pipeline.connect(previous, next);
        previous = next;
    }
    return blocksPerSecond(config, pipeline);
}

/// The time from pushing a block into an idle pipeline until a stage on another thread has it.
double wakeUpMicroseconds(const Config& config)
{
    cds::Pipeline pipeline;
    auto input = pipeline.inlet<Clock::time_point>("in");
    std::vector<double> delays;
    const auto sink = pipeline.stage("sink", cds::sink<Clock::time_point>([&](cds::Block<Clock::time_point> sent) {
                                         delays.push_back(seconds(Clock::now() - *sent) * 1e6);
                                     }));
    pipeline.connect(input, sink);
    pipeline.start();
    for(auto end = Clock::now() + config.duration; Clock::now() < end;) {
        std::this_thread::sleep_for(500us);
        std::ignore = input.push(Clock::now());
    }
    input.finish();
    pipeline.wait();
    std::nth_element(delays.begin(), delays.begin() + static_cast<std::ptrdiff_t>(delays.size() / 2), delays.end());
    return delays[delays.size() / 2];
}

/// The time to insert a stage into a pipeline running at full speed and remove it again.
double editMicroseconds(const Config& config, bool isInline)
{
    cds::Pipeline pipeline;
    const auto src = pipeline.source("source", Resend(64));
    const auto sink = pipeline.stage("sink", Read{false});
    pipeline.connect(src, sink);
    pipeline.start();
    int edits = 0;
    const auto start = Clock::now();
    while(Clock::now() - start < config.duration) {
        const auto stage = isInline ? pipeline.inlineStage("stage", Forward{}) : pipeline.stage("stage", Forward{});
        pipeline.insert(src, stage, sink);
        pipeline.remove(stage);
        edits += 2;
    }
    return seconds(Clock::now() - start) * 1e6 / edits;
}

int main(int argc, char** argv)
{
    Config config;
    for(const std::string& arg : std::vector<std::string>(argv + 1, argv + argc)) {
        if(arg == "--quick") {
            config.rounds = 1;
            config.duration = 20ms;
        } else {
            config.filter = arg;
        }
    }

    for(const int consumers : {1, 4, 8})
        for(const int perCall : {1, 16})
            report(config,
                   "transport x" + std::to_string(perCall) + ", " + std::to_string(consumers) + " consumers",
                   "Mblock/s",
                   [&] { return fanOut(config, Resend(64, perCall), consumers, false) / 1e6; });
    for(const std::size_t kib : {4U, 64U})
        for(const int consumers : {1, 4, 8})
            report(config,
                   "read " + std::to_string(kib) + " KiB, " + std::to_string(consumers) + " consumers",
                   "GB/s",
                   [&] {
                       return fanOut(config, Resend(kib * 1024), consumers, true) * static_cast<double>(kib) * 1024 /
                              1e9;
                   });
    for(const std::size_t kib : {4U, 64U})
        for(const int consumers : {1, 4})
            report(config,
                   "write and read " + std::to_string(kib) + " KiB, " + std::to_string(consumers) + " consumers",
                   "GB/s",
                   [&] {
                       return fanOut(config, Fill{kib * 1024}, consumers, true) * static_cast<double>(kib) * 1024 / 1e9;
                   });
    for(const std::size_t kib : {4U, 64U})
        report(config, "write, change on another thread " + std::to_string(kib) + " KiB", "GB/s", [&] {
            cds::Pipeline pipeline;
            const auto src = pipeline.source("source", Fill{kib * 1024});
            pipeline.connect(src, pipeline.stage("change", Increment{}));
            return blocksPerSecond(config, pipeline) * static_cast<double>(kib) * 1024 / 1e9;
        });
    report(config, "one more inline stage", "ns", [&] {
        return (1e9 / chain(config, 16, true) - 1e9 / chain(config, 0, true)) / 16;
    });
    report(config, "chain of 4 threaded stages", "Mblock/s", [&] { return chain(config, 4, false) / 1e6; });
    report(config, "wake a sleeping stage", "us", [&] { return wakeUpMicroseconds(config); });
    report(config, "one edit, inline stage", "us", [&] { return editMicroseconds(config, true); });
    report(config, "one edit, threaded stage", "us", [&] { return editMicroseconds(config, false); });
}
