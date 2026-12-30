#pragma once

/// Block-based streaming pipelines on plain threads, editable while they run.

#include "block.hpp"
#include "pipeline.hpp"
#include "queue.hpp"
#include "stage.hpp"

/// The version of the library. CMakeLists.txt reads it from here.
#define CPPDATASTREAM_VERSION "0.3.0"
