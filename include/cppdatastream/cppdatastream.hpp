#pragma once

/// Block-based streaming pipelines on plain threads, editable while they run.

#include "block.hpp"
#include "pipeline.hpp"
#include "queue.hpp"
#include "stage.hpp"

#include <string>

/// The version of the library. CMakeLists.txt reads it from here.
#define CPPDATASTREAM_VERSION "0.3.0"

namespace cppdatastream {

/// @brief The version of the library, for example "0.3.0".
inline std::string version() { return CPPDATASTREAM_VERSION; }

}  // namespace cppdatastream
