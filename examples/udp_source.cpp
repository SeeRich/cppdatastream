/// A pipeline fed by a UDP socket: receive -> power -> report.
///
///     udp_source                       sends to itself for 3 s
///     udp_source listen 0.0.0.0 9000   waits for a sender
///     udp_source send 127.0.0.1 9000   is that sender
///
/// Each datagram is a little-endian u64 sequence number followed by float samples. The Rust library
/// has the same example with the same format, so the two can talk to each other.
///
/// What matters when a pipeline reads from a socket:
/// - The source waits for data with a timeout, so that stopping and editing keep working while
///   nothing arrives. Its thread runs the io_context, so no other thread is needed.
/// - Many datagrams go into one block. Datagrams are small, and per-block costs add up.
/// - UDP drops data when nobody reads the socket. The source therefore does nothing but receive,
///   and a queue behind it absorbs hiccups of the slower stages.
///
/// This uses standalone Asio. For Boost.Asio, include <boost/asio.hpp> instead and add
/// `namespace asio = boost::asio;`.

#include <cppdatastream/cppdatastream.hpp>

#include <asio.hpp>

#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace cds = cppdatastream;
using asio::ip::udp;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

static_assert(std::endian::native == std::endian::little, "the wire format is little-endian");

constexpr std::size_t SamplesPerDatagram = 256;

struct Datagram
{
    std::uint64_t seq;
    std::array<float, SamplesPerDatagram> samples;
};

/// The samples of a number of datagrams.
struct Samples
{
    std::vector<float> samples;
    /// Datagrams that have not arrived so far, judging by the sequence numbers.
    std::uint64_t lost{0};
};

class UdpSource
{
public:
    using Out = Samples;

    explicit UdpSource(const udp::endpoint& address) : _io(std::make_unique<asio::io_context>()), _socket(*_io, address)
    {
        // Room for bursts. The system may grant less (sysctl net.core.rmem_max on Linux).
        _socket.set_option(asio::socket_base::receive_buffer_size(8 << 20));
        _socket.non_blocking(true);
    }

    udp::endpoint address() const { return _socket.local_endpoint(); }

    cds::Flow produce(cds::Output<Samples>& out)
    {
        Samples block;
        block.samples.reserve(BlockSize);
        const auto deadline = Clock::now() + Timeout;
        while(block.samples.size() < BlockSize && Clock::now() < deadline) {
            std::array<std::byte, sizeof(Datagram) + 1> buffer;  // one more, to notice longer ones
            asio::error_code error;
            const auto size = _socket.receive(asio::buffer(buffer), 0, error);
            if(error == asio::error::would_block) {
                waitForData(deadline);
                continue;
            }
            if(error)
                throw asio::system_error(error);
            if(size != sizeof(Datagram))
                continue;  // not one of ours
            Datagram datagram;
            std::memcpy(&datagram, buffer.data(), sizeof(datagram));
            count(datagram.seq);
            block.samples.insert(block.samples.end(), datagram.samples.begin(), datagram.samples.end());
        }
        if(!block.samples.empty()) {
            block.lost = _lost;
            out.push(std::move(block));
        }
        return cds::Flow::Continue;
    }

private:
    static constexpr std::size_t BlockSize = 32 * SamplesPerDatagram;
    /// A block that is not full by then is sent anyway. Also how long stops and edits may have to wait.
    static constexpr auto Timeout = 50ms;

    void waitForData(Clock::time_point deadline)
    {
        _socket.async_wait(udp::socket::wait_read, [](const asio::error_code&) {});
        _io->restart();
        if(_io->run_one_until(deadline) == 0) {
            _socket.cancel();
            _io->run();
        }
    }

    /// Looks for gaps in the sequence numbers.
    void count(std::uint64_t seq)
    {
        const auto next = _next.value_or(seq);
        if(seq >= next) {
            _lost += seq - next;
            _next = seq + 1;
        } else if(next - seq < 1000) {
            _lost -= _lost > 0 ? 1 : 0;  // late, so it was not lost after all
        } else {
            _next = seq + 1;  // the sender has started again
        }
    }

    std::unique_ptr<asio::io_context> _io;  // behind a pointer, because sources must be movable
    udp::socket _socket;
    /// The sequence number that should come next.
    std::optional<std::uint64_t> _next;
    std::uint64_t _lost{0};
};

struct Power
{
    std::size_t samples;
    std::uint64_t lost;
    double meanSquare;
};

Power measure(const Samples& block)
{
    double sum = 0;
    for(const float x : block.samples) sum += static_cast<double>(x * x);
    return {block.samples.size(), block.lost, sum / static_cast<double>(block.samples.size())};
}

/// Prints a line per second and keeps the totals.
struct Report
{
    using In = Power;
    Clock::time_point since{Clock::now()};
    std::size_t samples{0};
    std::size_t totalSamples{0};
    std::uint64_t lost{0};

    void process(cds::Block<Power> block)
    {
        samples += block->samples;
        totalSamples += block->samples;
        lost = block->lost;
        const auto elapsed = std::chrono::duration<double>(Clock::now() - since).count();
        if(elapsed < 1)
            return;
        const auto rate = static_cast<double>(samples) / elapsed;
        std::cout << std::fixed << std::setprecision(2) << std::setw(7) << rate / 1e6 << " Msamples/s  " << std::setw(6)
                  << rate * 32 / 1e9 << " Gbit/s  power " << std::setprecision(3) << block->meanSquare << "  lost "
                  << lost << std::endl;
        samples = 0;
        since = Clock::now();
    }
};

/// Sends a sine wave until `end`, `rate` datagrams per second. Returns how many it sent.
std::uint64_t send(const udp::endpoint& to, double rate, Clock::time_point end)
{
    asio::io_context io;
    udp::socket socket(io);
    socket.connect(to);
    Datagram datagram{};
    for(std::size_t i = 0; i < SamplesPerDatagram; ++i)
        datagram.samples[i] = std::sin(static_cast<float>(i) / SamplesPerDatagram * 2 * std::numbers::pi_v<float>);
    const auto start = Clock::now();
    for(;; ++datagram.seq) {
        if(Clock::now() >= end)
            return datagram.seq;
        std::this_thread::sleep_until(start + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(
                                                  static_cast<double>(datagram.seq) / rate)));
        asio::error_code error;
        socket.send(asio::buffer(&datagram, sizeof(datagram)), 0, error);
        if(error && error != asio::error::connection_refused)  // nobody listens yet
            throw asio::system_error(error);
    }
}

udp::endpoint parse(const std::string& address, const std::string& port)
{
    asio::error_code error;
    const auto ip = asio::ip::make_address(address, error);
    asio::ip::port_type number{};
    const auto [end, invalid] = std::from_chars(port.data(), port.data() + port.size(), number);
    if(error || invalid != std::errc{} || end != port.data() + port.size())
        throw std::invalid_argument("'" + address + " " + port + "' is not an address and a port like 127.0.0.1 9000");
    return {ip, number};
}

int run(const std::vector<std::string>& args)
{
    const bool demo = args.empty();
    if(!demo && (args.size() != 3 || (args[0] != "listen" && args[0] != "send")))
        throw std::invalid_argument("usage: udp_source [listen <address> <port> | send <address> <port>]");
    const auto address = demo ? udp::endpoint(asio::ip::address_v4::loopback(), 0) : parse(args[1], args[2]);
    if(!demo && args[0] == "send") {
        send(address, 50'000, Clock::time_point::max());
        return 0;
    }

    UdpSource source(address);
    const auto bound = source.address();
    std::cout << "listening on " << bound << std::endl;

    cds::Pipeline pipeline;
    const auto udp = pipeline.source("udp", std::move(source));
    const auto power =
        pipeline.stage("power", cds::map<Samples>([](cds::Block<Samples> block) { return measure(*block); }));
    const auto report = pipeline.inlineStage("report", Report{});
    pipeline.connect(udp, power, cds::Queue::blocking(256));
    pipeline.connect(power, report);
    pipeline.start();

    if(!demo) {
        std::cout << "press Enter to stop" << std::endl;
        std::cin.get();
        pipeline.stop();
        pipeline.wait();
        return 0;
    }
    const auto sent = send(bound, 50'000, Clock::now() + 3s);
    std::this_thread::sleep_for(200ms);  // let the last datagrams arrive
    pipeline.stop();
    pipeline.wait();
    const auto result = pipeline.with(report, [](const Report& r) { return r; });
    std::cout << "sent " << sent << " datagrams, received " << result.totalSamples / SamplesPerDatagram << ", lost "
              << result.lost << '\n';
    return result.totalSamples > 0 ? 0 : 1;
}

int main(int argc, char** argv)
{
    try {
        return run({argv + 1, argv + argc});
    } catch(const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
