# cppdatastream

Block-based streaming pipelines on plain threads, editable while they run. Header-only C++20.

- **A graph of stages.** Each stage runs on its own OS thread, or inline on the thread of the stage
  before it. There are no coroutines and nothing to configure.
- **Live edits.** Insert, remove, replace, connect or disconnect stages while blocks flow. No block
  is lost, duplicated or reordered.
- **Typed.** Connecting a stage to one that expects other data does not compile.
- **No dependencies** besides the standard library.

[datastream-rs](https://github.com/SeeRich/datastream-rs) is the same library for Rust.

```cpp
#include <cppdatastream/cppdatastream.hpp>

#include <iostream>
#include <vector>

namespace cds = cppdatastream;
using Samples = std::vector<float>;

/// Adds up everything it receives.
struct Sum
{
    using In = Samples;
    double total{0};

    void process(cds::Block<Samples> block)
    {
        for(const float x : *block) total += x;
    }
};

int main()
{
    cds::Pipeline pipeline;

    auto ones = pipeline.source("ones", cds::source<Samples>([n = 0](cds::Output<Samples>& out) mutable {
        out.push(Samples(4096, 1.0F));
        return ++n < 100 ? cds::Flow::Continue : cds::Flow::End;
    }));
    auto twice = pipeline.stage("double", cds::map<Samples>([](cds::Block<Samples> block) {
        for(float& x : block.makeMut()) x *= 2;
        return block;
    }));
    auto sum = pipeline.stage("sum", Sum{});

    pipeline.connect(ones, twice);
    pipeline.connect(twice, sum);
    pipeline.start();
    pipeline.wait();

    std::cout << pipeline.with(sum, [](const Sum& s) { return s.total; }) << '\n';
}
```

## Use it in your project

```cmake
include(FetchContent)
FetchContent_Declare(cppdatastream
  GIT_REPOSITORY https://github.com/SeeRich/cppdatastream.git
  GIT_TAG v0.3.0)
FetchContent_MakeAvailable(cppdatastream)

target_link_libraries(your_target PRIVATE cppdatastream::cppdatastream)
```

It needs CMake 3.25 and a C++20 compiler. CI covers g++ 13, 15 and 16, and clang 18, 21 and 23 (the last also with
libc++) on Linux. Without CMake, add `include/` to the include path and link the thread library.

## Concepts

A **source** is any type with an `Out` type and `Flow produce(Output<Out>&)`, which is called in a
loop. A **stage** has an `In` type and `process(Block<In>, Output<Out>&)`, which is called once per
block. Both push any number of blocks. A stage that only consumes leaves out `Out` and the second
parameter. Two more methods are optional, and take an `Output<Out>&` or nothing: `finish` runs once at the
end, and a stage's `idle` runs when the stream pauses, to push work that is still in flight. For simple
cases there are `source`, `map` and `sink`, which take a lambda.

**`Block<T>`** is a shared handle to the data. Every downstream stage gets the same block, not a
copy. `makeMut()` gives write access: for free if nobody else holds the block, which is always the
case in a chain, and on a copy otherwise. A stage can never change what another one is reading.

**`Pipeline`** owns the graph and its threads.

| method                                      | effect                                                          |
|---------------------------------------------|-----------------------------------------------------------------|
| `source`, `stage`                           | add a node with a thread of its own                             |
| `inlineStage`                               | add a stage that runs on its upstream's thread, without a queue |
| `inlet`                                     | add an entry point that application threads push into           |
| `connect`                                   | send the blocks of one node to another                          |
| `insert`, `replace`, `remove`, `disconnect` | change the graph; `remove` also takes sources and inlets        |
| `with`                                      | access the state of a stage or source between two blocks        |
| `start`, `stop`, `wait`                     | run                                                             |
| `snapshot`                                  | the graph with counters and queue levels, for monitoring        |

**`Queue`** sits on every connection between two threads. `Queue::blocking(n)` makes the upstream wait
when it is full; the default holds 64 blocks. `Queue::lossy(n)` drops blocks instead, so a slow display
cannot hold up the stream:

```cpp
pipeline.connect(source, display, cds::Queue::lossy(8));
```

If a stage throws, the pipeline stops and `wait()` throws a `PipelineError` with the name of the stage
and the original exception. None of the methods of that stage is called again.

### Thread or inline?

A stage on its own thread runs in parallel with the others, which pays off as soon as it does a few
microseconds of work per block. An inline stage costs about 10 ns per block but adds its work to
the thread of its upstream. Make light stages inline and heavy ones threaded. Both kinds can be edited
in the same way, but an inline stage can have only one upstream.

### Editing a running pipeline

```cpp
auto gain = pipeline.stage("gain", Gain{0.5F});
pipeline.insert(source, gain, sink);                       // source -> gain -> sink
pipeline.with(gain, [](Gain& g) { g.factor = 0.25F; });    // turn the knob
Gain old = pipeline.remove(gain);                          // source -> sink, and the stage is yours again
```

An edit pauses only the threads it concerns, at the end of their current blocks. Blocks that are queued
for a removed stage are processed before it goes, and its `finish` pushes what it still holds. The connection
that takes its place is lossy if one of the old ones was. An edit that makes no sense, such as closing a loop,
throws an `EditError` and changes nothing.

All methods are thread-safe, so a GUI or control thread can edit the pipeline. Stage code cannot edit the
pipeline it runs in, because it would wait for itself. It can call `stop` and `snapshot`, and use other
pipelines.

A stage that loses its last upstream waits for a new one. But if the stream of one of its upstreams has
ended by then, it ends too, so connect the new upstream first. A source without connections keeps running
until it is removed.

Handles carry the type of their stage. If the graph comes from a file or a GUI, put the stages behind one
type: a `cds::map` of a `std::function`, or a small wrapper like `AnyFilter` in
[`live_edit`](examples/live_edit.cpp). Names need not be unique. `id()` of a handle tells which node of a
`snapshot` it is.

### Start and end

A pipeline runs once. `wait()` returns when the streams of all sources and inlets have ended and every block
has been processed. An inlet's stream ends when it is finished or destroyed, so do that before you wait.
`stop()` ends all of them. Before `start()`, `wait()` returns at once, and nothing empties the queues, so do not
push more into an inlet than they hold.

## Examples

The [Justfile](Justfile) has a command for everything; `just` lists them. The tools can come from a container,
so that nothing gets installed on your machine:

```sh
just docker-build              # once: an image with g++ 16, clang 23, CMake, Rust and the other tools
just docker-run                # a shell in it
just docker-run just test      # or a single command
```

Without it you need a C++20 compiler. `just setup` puts the other tools into `.venv` with
[uv](https://docs.astral.sh/uv), except cppcheck.

| command                   | shows                                                                   |
|---------------------------|-------------------------------------------------------------------------|
| `just example quickstart` | the pipeline above                                                      |
| `just example live_edit`  | rewiring a running pipeline from the keyboard (`--demo` plays a script) |
| `just example udp_source` | a source that reads from a socket, with Asio                            |
| `just example-gpu`        | FFTs on the GPU, through wgpu                                           |

**Sockets.** A source has its own thread, so it can wait for data itself, by running an `io_context`. It
needs a timeout, so that stops and edits take effect while no data arrives, and it should put many
datagrams into one block. [`udp_source`](examples/udp_source.cpp) does both. It uses standalone Asio,
which is Boost.Asio without the rest of Boost, and speaks the same format as the Rust example of that
name.

**GPUs.** [`gpu_fft`](examples/gpu_fft/main.cpp) uses wgpu, which runs on Vulkan, Metal and DirectX, with the FFT
from [cubek-fft](https://crates.io/crates/cubek-fft), just as the Rust library's example does. wgpu has an API for
C++, but no mature FFT library that uses it from there. So a [small crate](examples/gpu_fft/fft/src/lib.rs) makes
the one from Rust available to C++ through [cxx](https://cxx.rs). CMake builds it, which takes cargo and a minute or two.
The stage keeps several submissions in flight and uses `idle` to push the last results when the stream
pauses. Transfers to and from the GPU take far longer than one FFT, so for a single FFT a CPU is about as
fast. It pays off when more of the processing stays on the GPU.

## Benchmarks

```sh
just bench          # everything, about 40 s
just bench transport
```

Medians on an Intel i9-9900K (8 cores) with Ubuntu 26.04 and g++ 15.2. The rates count each block once, however
many consumers read it.

|                                        |      1 consumer |    4 consumers |    8 consumers |
|----------------------------------------|----------------:|---------------:|---------------:|
| hand over 64-byte blocks, one per call | 13.1 M blocks/s | 3.7 M blocks/s | 2.0 M blocks/s |
| hand over 64-byte blocks, 16 per call  | 34.2 M blocks/s | 9.9 M blocks/s | 5.0 M blocks/s |
| read 4 KiB blocks                      |       34.0 GB/s |      29.2 GB/s |       8.7 GB/s |
| read 64 KiB blocks                     |       40.4 GB/s |      38.5 GB/s |      28.5 GB/s |
| write and read 4 KiB blocks            |        5.5 GB/s |       4.0 GB/s |                |
| write and read 64 KiB blocks           |       16.1 GB/s |      22.9 GB/s |                |

|                                         |                 |
|-----------------------------------------|----------------:|
| one more inline stage                   | 13 ns per block |
| wake a sleeping stage                   |           35 µs |
| edit a running pipeline, inline stage   |          1.8 µs |
| edit a running pipeline, threaded stage |         15.6 µs |

What to take from this:

- Blocks of a few KiB or more make the cost of the library disappear behind the work on the data.
- If blocks have to be tiny, push several per call of `produce`.
- If a source allocates every block, the allocator matters more than the queues, because one thread allocates
  what another one frees. With [mimalloc](https://github.com/microsoft/mimalloc) preloaded, "write and read
  4 KiB" is about three times as fast.

## Development

```sh
just test          # build and test with the default compiler
just test tsan     # with ThreadSanitizer; also: asan, gcc, clang, clang-libcxx
just lint          # clang-tidy and cppcheck
just fmt           # clang-format
just ci            # the checks of CI that work with one compiler
```

The build is plain CMake with presets, which also works without `just`: `cmake --workflow --preset default`. The
library needs nothing but a compiler. What the tests and examples need is downloaded in pinned versions: Catch2 and
Asio ([Dependencies.cmake](cmake/Dependencies.cmake)), Corrosion ([CMakeLists.txt](examples/gpu_fft/CMakeLists.txt))
and wgpu ([Cargo.lock](examples/gpu_fft/fft/Cargo.lock)). The [Dockerfile](docker/Dockerfile) and
[requirements.txt](tools/requirements.txt) pin the compilers and tools.

### How it works

- A threaded stage and the inline stages behind it form a tree that one thread owns. A block passes to an
  inline stage by a virtual call.
- Between threads there is one bounded single-producer, single-consumer queue per connection, so
  connecting and disconnecting never touches anybody else's queue.
- Blocks change threads in groups of up to 16 while a stage is fast, and one by one if it takes more than a
  microsecond per block. A source hands on its blocks after every call of `produce`.
- A thread with nothing to do spins for a few microseconds and then sleeps until it is woken. There are no
  timeouts, so an idle pipeline uses no CPU.
- For an edit, the thread hands its tree to the editing thread at the end of a batch and gets it back
  afterwards. The running path pays one relaxed atomic load for this.
- When an edit moves a stream to another queue, the consumer empties the old one first. That keeps the
  order.
