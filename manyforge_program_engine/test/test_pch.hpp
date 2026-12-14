#pragma once

// Precompiled header for the engine's test executables. Every test parses the
// same generated link-schema headers (about 20 MB of preprocessed text) before
// its own few hundred lines; they are parsed once here and shared (CMake
// REUSE_FROM, see CMakeLists.txt). Contains only headers the tests already
// include; no behaviour.

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <manyforge_core/types/error_catalog.generated.hpp>
#include <manyforge_link_schema/encoder.hpp>
#include <manyforge_link_schema/external_text.hpp>
#include <manyforge_link_schema/l1_encode.generated.hpp>
#include <manyforge_link_schema/l2_link_encode.generated.hpp>
#include <manyforge_link_schema/l3_link_encode.generated.hpp>
#include <manyforge_link_schema/link_catalog.generated.hpp>
#include <manyforge_link_schema/schema_json.hpp>
#include <manyforge_private_stream/engine_link.hpp>

#include "json_view.hpp"
#include "manyforge_program_engine/clock.hpp"
#include "manyforge_program_engine/event_loop.hpp"
#include "manyforge_program_engine/leaf.hpp"
#include "manyforge_program_engine/run.hpp"
#include "manyforge_program_engine/run_event.hpp"
#include "manyforge_program_engine/tree.hpp"
#include "manyforge_program_engine/types.hpp"
#include "manyforge_program_engine/wait.hpp"
