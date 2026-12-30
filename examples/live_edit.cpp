/// Rewire a running pipeline from the keyboard, the way GNU Radio's GUI does.
///
///     live_edit           type commands; `help` lists them
///     live_edit --demo    plays a scripted session
///
/// A tone generator feeds a level meter in real time. Commands add, adjust, swap and remove filters in
/// between. The meter also checks that no block is lost or reordered by an edit.
///
/// Which filters there are is only known at run time. AnyFilter shows how to put them behind one type.

#include <cppdatastream/cppdatastream.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numbers>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace cds = cppdatastream;
using namespace std::chrono_literals;

constexpr double SampleRate = 48'000;
constexpr auto BlockTime = 10ms;
constexpr std::size_t BlockSize = 480;

struct Audio
{
    std::uint64_t seq{0};
    std::vector<float> samples;
};

/// A sine wave, produced at the speed it would be played.
struct Tone
{
    using Out = Audio;
    double frequency{1000};
    double phase{0};
    std::uint64_t seq{0};
    std::chrono::steady_clock::time_point due{std::chrono::steady_clock::now()};

    cds::Flow produce(cds::Output<Audio>& out)
    {
        std::this_thread::sleep_until(due);
        due += BlockTime;
        Audio audio{seq++, std::vector<float>(BlockSize)};
        for(float& x : audio.samples) {
            phase = std::fmod(phase + frequency / SampleRate, 1.0);
            x = static_cast<float>(std::sin(phase * 2 * std::numbers::pi));
        }
        out.push(std::move(audio));
        return cds::Flow::Continue;
    }
};

/// Something that can go between the tone and the meter. All of them have one knob.
class Filter
{
public:
    Filter() = default;
    Filter(const Filter&) = delete;
    Filter& operator=(const Filter&) = delete;
    virtual ~Filter() = default;
    virtual void apply(std::vector<float>& samples) = 0;
    virtual void set(float value) = 0;
};

/// Multiplies by a factor.
class Gain final : public Filter
{
public:
    void apply(std::vector<float>& samples) override
    {
        for(float& x : samples) x *= _factor;
    }

    void set(float value) override { _factor = value; }

private:
    float _factor{1};
};

/// Limits the amplitude.
class Clip final : public Filter
{
public:
    void apply(std::vector<float>& samples) override
    {
        for(float& x : samples) x = std::clamp(x, -_limit, _limit);
    }

    void set(float value) override { _limit = std::abs(value); }

private:
    float _limit{1};
};

/// A stage that is one of the filters.
struct AnyFilter
{
    using In = Audio;
    using Out = Audio;
    std::unique_ptr<Filter> filter;

    void process(cds::Block<Audio> block, cds::Output<Audio>& out) const
    {
        filter->apply(block.makeMut().samples);
        out.push(std::move(block));
    }
};

/// Keeps the level of the last block, and counts gaps in the sequence numbers.
struct Meter
{
    using In = Audio;
    std::uint64_t blocks{0};
    std::optional<std::uint64_t> next{};
    std::uint64_t gaps{0};
    float rms{0};
    float peak{0};

    void process(cds::Block<Audio> block)
    {
        gaps += next && *next != block->seq;
        next = block->seq + 1;
        ++blocks;
        float power = 0;
        peak = 0;
        for(const float x : block->samples) {
            power += x * x;
            peak = std::max(peak, std::abs(x));
        }
        rms = std::sqrt(power / static_cast<float>(block->samples.size()));
    }
};

constexpr auto Help = R"(  add gain <factor>                 put a filter in front of the meter
  add clip <limit>
  set <filter> <value>              turn its knob
  swap <filter> gain|clip <value>   put another one in its place
  remove <filter>                   take it out
  tone <hertz>                      change the frequency of the source
  tap                               add or remove a second meter behind the source, on a lossy queue
  show                              print the graph and the meter
  quit
)";

class Session
{
public:
    Session()
    {
        _pipeline.connect(_tone, _meter);
        _pipeline.start();
    }

    /// Runs one command. Returns false to quit.
    bool run(const std::string& line)
    {
        std::istringstream words(line);
        std::string command;
        words >> command;
        if(command == "add")
            add(newFilter(words));
        else if(command == "set") {
            const auto& node = find(words)->node;
            _pipeline.with(node, [value = number(words)](AnyFilter& any) { any.filter->set(value); });
        } else if(command == "swap") {
            const auto old = find(words);
            auto next = newFilter(words);
            _pipeline.replace(old->node, next.node);
            *old = std::move(next);
        } else if(command == "remove") {
            const auto filter = find(words);
            _pipeline.remove(filter->node);
            _filters.erase(filter);
        } else if(command == "tone")
            _pipeline.with(_tone, [hertz = number(words)](Tone& tone) { tone.frequency = hertz; });
        else if(command == "tap")
            toggleTap();
        else if(command == "show")
            show();
        else if(command == "quit")
            return false;
        else if(!command.empty())
            std::cout << Help;
        return true;
    }

    /// Ends the pipeline. Returns how many gaps the meter saw.
    std::uint64_t finish()
    {
        _pipeline.stop();
        _pipeline.wait();
        return _pipeline.with(_meter, [](const Meter& meter) { return meter.gaps; });
    }

private:
    struct NamedFilter
    {
        std::string name;
        cds::Node<AnyFilter> node;
    };

    static float number(std::istringstream& words)
    {
        float value = 0;
        if(!(words >> value))
            throw std::invalid_argument("expected a number");
        return value;
    }

    std::vector<NamedFilter>::iterator find(std::istringstream& words)
    {
        std::string name;
        words >> name;
        const auto found =
            std::find_if(_filters.begin(), _filters.end(), [&](const NamedFilter& f) { return f.name == name; });
        if(found == _filters.end())
            throw std::invalid_argument("there is no filter '" + name + "'");
        return found;
    }

    /// Adds a filter to the pipeline, without connecting it yet.
    NamedFilter newFilter(std::istringstream& words)
    {
        std::string kind;
        words >> kind;
        std::unique_ptr<Filter> filter;
        if(kind == "gain")
            filter = std::make_unique<Gain>();
        else if(kind == "clip")
            filter = std::make_unique<Clip>();
        else
            throw std::invalid_argument("no such filter: '" + kind + "'. There are gain and clip.");
        filter->set(number(words));
        auto name = kind + std::to_string(++_added);
        std::cout << "adding " << name << '\n';
        // Work this light does not need a thread.
        const auto node = _pipeline.inlineStage(name, AnyFilter{std::move(filter)});
        return {std::move(name), node};
    }

    void add(NamedFilter filter)
    {
        if(_filters.empty())
            _pipeline.insert(_tone, filter.node, _meter);
        else
            _pipeline.insert(_filters.back().node, filter.node, _meter);
        _filters.push_back(std::move(filter));
    }

    void toggleTap()
    {
        if(_tap) {
            std::cout << "the tap saw " << _pipeline.remove(*_tap).blocks << " blocks\n";
            _tap.reset();
        } else {
            _tap = _pipeline.stage("tap", Meter{});
            _pipeline.connect(_tone, *_tap, cds::Queue::lossy(8));
        }
    }

    void show()
    {
        std::cout << _pipeline.snapshot();
        const auto meter = _pipeline.with(_meter, [](const Meter& m) { return m; });
        std::cout << std::fixed << std::setprecision(3) << "level: rms " << meter.rms << " peak " << meter.peak << ", "
                  << meter.gaps << " gaps\n";
    }

    cds::Pipeline _pipeline;
    cds::SourceNode<Tone> _tone{_pipeline.source("tone", Tone{})};
    /// In the order the blocks pass through them.
    std::vector<NamedFilter> _filters;
    cds::Node<Meter> _meter{_pipeline.stage("meter", Meter{})};
    std::optional<cds::Node<Meter>> _tap;
    int _added{0};
};

int main(int argc, char** argv)
{
    Session session;
    if(argc > 1 && std::string(argv[1]) == "--demo") {
        for(const auto* command : {"show",
                                   "add gain 0.5",
                                   "show",
                                   "add clip 0.25",
                                   "show",
                                   "set gain1 2",
                                   "tap",
                                   "show",
                                   "swap clip2 gain 3",
                                   "show",
                                   "remove gain1",
                                   "tap",
                                   "remove gain3",
                                   "show"}) {
            std::this_thread::sleep_for(100ms);
            std::cout << "> " << command << '\n';
            session.run(command);
        }
    } else {
        std::cout << Help;
        std::string line;
        while(std::cout << "> " << std::flush && std::getline(std::cin, line)) {
            try {
                if(!session.run(line))
                    break;
            } catch(const std::exception& error) {
                std::cout << error.what() << '\n';
            }
        }
    }
    const auto gaps = session.finish();
    std::cout << "done, " << gaps << " gaps\n";
    return gaps == 0 ? 0 : 1;
}
