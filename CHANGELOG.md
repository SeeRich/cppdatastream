# Changelog

## 0.3.0 (unreleased)

A redesign around one idea: a graph of stages on plain threads that can be edited while it runs.

- `Pipeline` owns the graph. Stages can be inserted, removed, replaced, connected and disconnected while
  blocks flow.
- Sources and stages are plain types checked by concepts, instead of subclasses. Exceptions end the
  pipeline and are rethrown by `wait()`.
- `Block<T>` is a shared handle with copy-on-write access.
- `Queue` sits between two threads. It can block or drop.
- `snapshot()` shows the graph, counters and queue levels.
- Needs C++20. No third-party headers.
- New examples: live editing, a UDP source with Asio, and FFTs on the GPU.
- Tests with Catch2, also under ThreadSanitizer and AddressSanitizer, and a benchmark.
- The build is CMake with presets, and `just` for shortcuts. The container image has all compilers and tools, in
  pinned versions. Conan and the Makefile are gone, because only the tests and examples have dependencies now,
  and CMake downloads those.

## 0.2.1 (2025-08-19)

- Fixes a compiler warning with GCC.

## 0.2.0 (2025-06-03)

- An example with the `StreamSource` class.

## 0.0.1 (2024-12-10)

- Initial release
