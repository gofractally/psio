# psio benchmarks — cross-library perf + wire-size harness.
#
# Shape library (shapes.hpp) defines reflected struct types at each
# size tier (Point, NameRecord, FlatRecord, Record, Validator, Order,
# ValidatorList, plus *Bounded variants).  harness.hpp is the timing
# + report utility layer.
#
# Competitor adapters (libcapnp, libflatbuffers, msgpack-c, protobuf,
# sszpp) are optional find_package-gated additions wired into the
# new psio_vs_externals bench (in progress).

# bench_perf_report (legacy): v1 ↔ v3 markdown+CSV report.  shapes.hpp
# was rewritten to drop the V1Foo/V3Foo pairs, which made this
# obsolete.  Kept on disk as reference for the new bench's loop
# structure, but no longer built by default — re-enable manually if
# you need the old comparison columns.
#
# add_executable(psio_bench_perf_report bench_perf_report.cpp)
# target_link_libraries(psio_bench_perf_report PRIVATE psio psio)
# target_include_directories(psio_bench_perf_report PRIVATE
#    ${CMAKE_CURRENT_SOURCE_DIR})
# target_compile_features(psio_bench_perf_report PRIVATE cxx_std_23)

# lz4 — vendored single-source bundle at external/lz4/.  Used by the
# compressed-wire-size cell of the bench to compress encoded buffers
# with the same compressor every consumer of the benchmark would link.
# BSD-2-Clause; LICENSE file shipped alongside the source.
add_library(psio_bench_lz4 STATIC
   ${CMAKE_CURRENT_SOURCE_DIR}/../external/lz4/lz4.c
   ${CMAKE_CURRENT_SOURCE_DIR}/../external/lz4/lz4hc.c)
target_include_directories(psio_bench_lz4 PUBLIC
   ${CMAKE_CURRENT_SOURCE_DIR}/../external/lz4)
# Mirror the bench's release-mode flags so the compressor sees the
# same -O3 the encode/decode hot paths see — fairer head-to-head on
# the lz4 side.
target_compile_options(psio_bench_lz4 PRIVATE -O3 -DNDEBUG)
set_target_properties(psio_bench_lz4 PROPERTIES POSITION_INDEPENDENT_CODE ON)

# Unified head-to-head: psio's wire formats × canonical external libs
# × shapes × ops.  Replaces the v1↔v3 bench_perf_report matrix.  The
# psio side is built unconditionally; competitor adapters land via
# find_package gates (PSIO_HAVE_MSGPACK / PSIO_HAVE_PROTOBUF /
# PSIO_HAVE_CAPNP / PSIO_HAVE_FLATBUF / PSIO_HAVE_SSZPP) in follow-up
# commits.
add_executable(psio_bench_vs_externals bench_psio_vs_externals.cpp)
target_link_libraries(psio_bench_vs_externals PRIVATE psio psio_bench_lz4)
target_include_directories(psio_bench_vs_externals PRIVATE
   ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(psio_bench_vs_externals PRIVATE cxx_std_23)
target_compile_options(psio_bench_vs_externals PRIVATE -O3 -DNDEBUG)
target_compile_definitions(psio_bench_vs_externals PRIVATE
   PSIO_HAVE_LZ4=1)

# zstd — find_package gated; production transports increasingly use
# zstd as the default compressor.  When zstd isn't installed the bench
# silently drops the zstd cells from the compression block.
find_package(zstd QUIET CONFIG)
if(zstd_FOUND)
   # Modern zstd config exports zstd::libzstd_shared / zstd::libzstd_static.
   # Pick whichever exists; prefer shared (system default on macOS/Linux).
   if(TARGET zstd::libzstd_shared)
      target_link_libraries(psio_bench_vs_externals PRIVATE
         zstd::libzstd_shared)
   elseif(TARGET zstd::libzstd_static)
      target_link_libraries(psio_bench_vs_externals PRIVATE
         zstd::libzstd_static)
   else()
      # Older configs expose just `zstd::libzstd`.
      target_link_libraries(psio_bench_vs_externals PRIVATE zstd::libzstd)
   endif()
   target_compile_definitions(psio_bench_vs_externals PRIVATE
      PSIO_HAVE_ZSTD=1)
   message(STATUS
      "psio_bench_vs_externals: zstd found — enabled")
else()
   message(STATUS
      "psio_bench_vs_externals: zstd not found — compression block "
      "will skip zstd cells")
endif()

# Optional canonical-external library adapters.  Each is gated by
# find_package; missing libraries quietly drop their column from the
# output rather than failing the build.

find_package(msgpack-cxx QUIET CONFIG)
if(msgpack-cxx_FOUND)
   target_link_libraries(psio_bench_vs_externals PRIVATE msgpack-cxx)
   target_compile_definitions(psio_bench_vs_externals PRIVATE
      PSIO_HAVE_MSGPACK=1)
   message(STATUS
      "psio_bench_vs_externals: msgpack-cxx found — enabled")
else()
   message(STATUS
      "psio_bench_vs_externals: msgpack-cxx not found — skipping")
endif()

find_package(CapnProto QUIET CONFIG)
if(CapnProto_FOUND)
   #  Manual capnp invocation — capnp_generate_cpp from the cmake
   #  module hardcodes paths in ways the bench tree doesn't fit.
   set(CP_SCHEMA ${CMAKE_CURRENT_SOURCE_DIR}/adapters/bench_schemas.capnp)
   set(CP_GEN_H
      ${CMAKE_CURRENT_BINARY_DIR}/adapters/bench_schemas.capnp.h)
   set(CP_GEN_CC
      ${CMAKE_CURRENT_BINARY_DIR}/adapters/bench_schemas.capnp.c++)
   add_custom_command(
      OUTPUT ${CP_GEN_H} ${CP_GEN_CC}
      COMMAND ${CMAKE_COMMAND} -E make_directory
               ${CMAKE_CURRENT_BINARY_DIR}/adapters
      COMMAND ${CMAKE_COMMAND} -E copy
               ${CP_SCHEMA} ${CMAKE_CURRENT_BINARY_DIR}/adapters/
      COMMAND capnp compile -oc++:${CMAKE_CURRENT_BINARY_DIR}/adapters
               --src-prefix=${CMAKE_CURRENT_BINARY_DIR}/adapters
               ${CMAKE_CURRENT_BINARY_DIR}/adapters/bench_schemas.capnp
      DEPENDS ${CP_SCHEMA}
      COMMENT "capnp compile bench_schemas.capnp")
   target_sources(psio_bench_vs_externals PRIVATE ${CP_GEN_CC})
   target_include_directories(psio_bench_vs_externals PRIVATE
      ${CMAKE_CURRENT_BINARY_DIR}/adapters)
   target_link_libraries(psio_bench_vs_externals PRIVATE
      CapnProto::capnp)
   target_compile_definitions(psio_bench_vs_externals PRIVATE
      PSIO_HAVE_CAPNP=1)
   message(STATUS
      "psio_bench_vs_externals: capnp found — enabled")
else()
   message(STATUS
      "psio_bench_vs_externals: capnp not found — skipping")
endif()

find_package(flatbuffers QUIET CONFIG)
if(flatbuffers_FOUND)
   #  flatc generates one bench_schemas_generated.h next to the
   #  consuming source.  We invoke flatc manually because the cmake
   #  module's `flatbuffers_generate_headers()` macro is finicky.
   set(FB_SCHEMA ${CMAKE_CURRENT_SOURCE_DIR}/adapters/bench_schemas.fbs)
   set(FB_GEN
      ${CMAKE_CURRENT_BINARY_DIR}/adapters/bench_schemas_generated.h)
   add_custom_command(
      OUTPUT ${FB_GEN}
      COMMAND ${CMAKE_COMMAND} -E make_directory
               ${CMAKE_CURRENT_BINARY_DIR}/adapters
      COMMAND flatc --cpp -o ${CMAKE_CURRENT_BINARY_DIR}/adapters
               --gen-name-strings ${FB_SCHEMA}
      DEPENDS ${FB_SCHEMA}
      COMMENT "flatc bench_schemas.fbs")
   add_custom_target(psio_bench_fb_gen DEPENDS ${FB_GEN})
   add_dependencies(psio_bench_vs_externals psio_bench_fb_gen)
   target_include_directories(psio_bench_vs_externals PRIVATE
      ${CMAKE_CURRENT_BINARY_DIR}/adapters)
   target_link_libraries(psio_bench_vs_externals PRIVATE
      flatbuffers::flatbuffers)
   target_compile_definitions(psio_bench_vs_externals PRIVATE
      PSIO_HAVE_FLATBUF=1)
   message(STATUS
      "psio_bench_vs_externals: flatbuffers found — enabled")
else()
   message(STATUS
      "psio_bench_vs_externals: flatbuffers not found — skipping")
endif()

find_package(Protobuf QUIET CONFIG)
if(Protobuf_FOUND)
   #  Modern protobuf provides `protobuf_generate` (per-target) which
   #  attaches generated .pb.cc/.pb.h to the consuming target and
   #  drops them in CMAKE_CURRENT_BINARY_DIR/adapters/.
   protobuf_generate(
      TARGET psio_bench_vs_externals
      LANGUAGE cpp
      IMPORT_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/adapters
      PROTOC_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/adapters
      PROTOS ${CMAKE_CURRENT_SOURCE_DIR}/adapters/bench_schemas.proto)
   target_include_directories(psio_bench_vs_externals PRIVATE
      ${CMAKE_CURRENT_BINARY_DIR}/adapters)
   target_link_libraries(psio_bench_vs_externals PRIVATE
      protobuf::libprotobuf)
   target_compile_definitions(psio_bench_vs_externals PRIVATE
      PSIO_HAVE_PROTOBUF=1)
   message(STATUS
      "psio_bench_vs_externals: libprotobuf found — enabled")
else()
   message(STATUS
      "psio_bench_vs_externals: libprotobuf not found — skipping")
endif()

# Nested-encode baseline — per-format encode timing on balanced
# binary trees of progressively greater depth.  Surfaces the
# fractal O(D × N) recursive-size-walk cost that the protobuf
# stack-cache eliminated; identifies which other formats need
# the same treatment.
add_executable(psio_bench_nested_encode bench_nested_encode.cpp)
target_link_libraries(psio_bench_nested_encode PRIVATE psio)
target_include_directories(psio_bench_nested_encode PRIVATE
   ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(psio_bench_nested_encode PRIVATE cxx_std_23)
target_compile_options(psio_bench_nested_encode PRIVATE -O3 -DNDEBUG)

# The two write modes: what the validated write (encode_F_checked) costs
# over the fast write (to_F), per format and per kind of declaration.
add_executable(psio_bench_write_modes bench_write_modes.cpp)
target_link_libraries(psio_bench_write_modes PRIVATE psio)
target_compile_features(psio_bench_write_modes PRIVATE cxx_std_23)
target_compile_options(psio_bench_write_modes PRIVATE -O3 -DNDEBUG)

# What a pssz view costs per access (a table-row shape: fixed fields and
# three strings; a list of records), safe and trusted: the price of placing
# every member inside the bytes (gofractally/psio#15).
add_executable(psio_bench_view_access bench_view_access.cpp)
target_link_libraries(psio_bench_view_access PRIVATE psio)
target_compile_features(psio_bench_view_access PRIVATE cxx_std_23)
target_compile_options(psio_bench_view_access PRIVATE -O3 -DNDEBUG)

# Varint codec library — leb128, prefix2 (BE + LE), prefix3.
add_executable(psio_bench_varint bench_varint.cpp)
target_link_libraries(psio_bench_varint PRIVATE psio)
target_include_directories(psio_bench_varint PRIVATE
   ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(psio_bench_varint PRIVATE cxx_std_23)
target_compile_options(psio_bench_varint PRIVATE -O3 -DNDEBUG)

# pjson walk: JSON → pjson, plus every reader path on the resulting
# bytes. simdjson DOM / on-demand are included as competitive
# baselines when simdjson is found by the parent.
add_executable(psio_bench_pjson_walk bench_pjson_walk.cpp)
target_link_libraries(psio_bench_pjson_walk PRIVATE psio)
target_include_directories(psio_bench_pjson_walk PRIVATE
   ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(psio_bench_pjson_walk PRIVATE cxx_std_23)
target_compile_options(psio_bench_pjson_walk PRIVATE -O3 -DNDEBUG)

# pjson per-type encode/decode/view-access timing.
add_executable(psio_bench_pjson_types bench_pjson_types.cpp)
target_link_libraries(psio_bench_pjson_types PRIVATE psio)
target_include_directories(psio_bench_pjson_types PRIVATE
   ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(psio_bench_pjson_types PRIVATE cxx_std_23)
target_compile_options(psio_bench_pjson_types PRIVATE -O3 -DNDEBUG)

# pjson matched bench — Appendix-C 5 shapes × 5 ops in 1:1 alignment
# with the Rust criterion bench at `rust/psio/benches/pjson_bench.rs`.
# Cells in this CSV are directly comparable to Rust ns/iter numbers.
add_executable(psio_bench_pjson_matched bench_pjson_matched.cpp)
target_link_libraries(psio_bench_pjson_matched PRIVATE psio)
target_include_directories(psio_bench_pjson_matched PRIVATE
   ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(psio_bench_pjson_matched PRIVATE cxx_std_23)
target_compile_options(psio_bench_pjson_matched PRIVATE -O3 -DNDEBUG)

# psch schema-format perf: encode + view + lookup latency, plus
# size-versus-typical-alternatives.  Inherits the vendored xxhash
# include directory from the `psio` target's PUBLIC interface.
add_executable(psio_bench_psch bench_psch.cpp)
target_link_libraries(psio_bench_psch PRIVATE psio)
target_compile_features(psio_bench_psch PRIVATE cxx_std_23)
target_compile_options(psio_bench_psch PRIVATE -O3 -DNDEBUG)

# schema_flat prototype: size and bytes-to-answer time against the IR as PSSZ.
add_executable(psio_bench_schema_flat bench_schema_flat.cpp)
target_link_libraries(psio_bench_schema_flat PRIVATE psio)
target_compile_features(psio_bench_schema_flat PRIVATE cxx_std_23)
target_compile_options(psio_bench_schema_flat PRIVATE -O3 -DNDEBUG)

# A pql answer to GraphQL JSON: the schema-driven codec against the transcoder
# prepared once per query (pssz_transcode.hpp), on recorded answers.
add_executable(psio_bench_pql_transcode bench_pql_transcode.cpp)
target_link_libraries(psio_bench_pql_transcode PRIVATE psio)
target_compile_features(psio_bench_pql_transcode PRIVATE cxx_std_23)
target_compile_options(psio_bench_pql_transcode PRIVATE -O3 -DNDEBUG)
target_compile_definitions(psio_bench_pql_transcode PRIVATE
   PSIO_PQL_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/../../rust/psio/tests/fixtures"
   PSIO_PQL_CONFORMANCE="${CMAKE_CURRENT_SOURCE_DIR}/../../conformance/pql")

# A pql answer from stored rows: decoded first, against answered from as
# they are (psio::graphql::stored, pql.hpp "Stored rows").
add_executable(psio_bench_pql_views bench_pql_views.cpp)
target_link_libraries(psio_bench_pql_views PRIVATE psio)
target_compile_features(psio_bench_pql_views PRIVATE cxx_std_23)
target_compile_options(psio_bench_pql_views PRIVATE -O2 -DNDEBUG)

# A pql request with its argument values in the query against the same
# query prepared once, its values in the request (docs/pql.md 3).
add_executable(psio_bench_pql_params bench_pql_params.cpp)
target_link_libraries(psio_bench_pql_params PRIVATE psio)
target_compile_features(psio_bench_pql_params PRIVATE cxx_std_23)
target_compile_options(psio_bench_pql_params PRIVATE -O2 -DNDEBUG)

# Typed JSON / I-JSON text: decode per syntax layer (hand-written lexer,
# simdjson on-demand) and encode, on five shapes. The header of the source
# says how the "before" numbers are produced from the previous commit.
add_executable(psio_bench_json_text bench_json_text.cpp)
target_link_libraries(psio_bench_json_text PRIVATE psio)
target_include_directories(psio_bench_json_text PRIVATE
   ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/../tests)
target_compile_features(psio_bench_json_text PRIVATE cxx_std_23)
target_compile_options(psio_bench_json_text PRIVATE -O3 -DNDEBUG)

# psio::graphql against the previous engine (psio1::gql_query) on the same
# data: values and PSSZ views, with and without plan reuse; ns per request
# and allocations. The old engine is built, in its own translation unit, when
# its sources are found (psio1 headers + rapidjson; override the two paths
# below); otherwise the bench reports the new engine alone.
set(PSIO_BENCH_OLD_GRAPHQL_INCLUDE ""
   CACHE PATH "Include root of the previous engine (psio1/graphql.hpp); empty: new engine only")
set(PSIO_BENCH_OLD_GRAPHQL_RAPIDJSON ""
   CACHE PATH "rapidjson include root for the previous engine; empty: new engine only")
if(PSIO_BENCH_OLD_GRAPHQL_INCLUDE AND PSIO_BENCH_OLD_GRAPHQL_RAPIDJSON AND
   EXISTS "${PSIO_BENCH_OLD_GRAPHQL_INCLUDE}/psio1/graphql.hpp" AND
   EXISTS "${PSIO_BENCH_OLD_GRAPHQL_RAPIDJSON}/rapidjson/encodings.h")
   # psio1's float-to-text routine is the one compiled unit the engine needs.
   add_library(psio_bench_graphql_old OBJECT bench_graphql_old.cpp
      ${PSIO_BENCH_OLD_GRAPHQL_INCLUDE}/../src/fpconv.c)
   target_include_directories(psio_bench_graphql_old PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}
      ${PSIO_BENCH_OLD_GRAPHQL_INCLUDE} ${PSIO_BENCH_OLD_GRAPHQL_RAPIDJSON})
   target_link_libraries(psio_bench_graphql_old PRIVATE Boost::headers)
   target_compile_options(psio_bench_graphql_old PRIVATE -w)
   message(STATUS "psio_bench_graphql: old engine found at ${PSIO_BENCH_OLD_GRAPHQL_INCLUDE}")
else()
   add_library(psio_bench_graphql_old OBJECT bench_graphql_no_old.cpp)
   target_include_directories(psio_bench_graphql_old PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
   message(STATUS "psio_bench_graphql: old engine not found; benchmarking the new engine only")
endif()
set_target_properties(psio_bench_graphql_old PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON)
target_compile_options(psio_bench_graphql_old PRIVATE -O3 -DNDEBUG)
add_executable(psio_bench_graphql bench_graphql.cpp $<TARGET_OBJECTS:psio_bench_graphql_old>)
target_link_libraries(psio_bench_graphql PRIVATE psio)
target_include_directories(psio_bench_graphql PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(psio_bench_graphql PRIVATE cxx_std_23)
target_compile_options(psio_bench_graphql PRIVATE -O3 -DNDEBUG)

# View frames head to head: the first-generation library's pointer-based
# view<T, Fmt> (and its Cap'n Proto / FlatBuffers views) against this
# library's span-based view<T, Fmt, Store> and against the official libcapnp
# / flatbuffers readers, on the same shapes and operations. Built only when
# the first generation's include root is given; nothing else depends on it.
#   -DPSIO_BENCH_GEN1_INCLUDE=<psio1 checkout>/cpp/include
set(PSIO_BENCH_GEN1_INCLUDE ""
   CACHE PATH "Include root of the first-generation library (psio1/view.hpp); empty: not built")
if(PSIO_BENCH_GEN1_INCLUDE AND EXISTS "${PSIO_BENCH_GEN1_INCLUDE}/psio1/view.hpp")
   add_executable(psio_bench_view_generations bench_view_generations.cpp)
   target_link_libraries(psio_bench_view_generations PRIVATE psio)
   # After psio's own include directories, and as a system directory: the
   # old headers are read-only and are not held to this tree's warnings.
   target_include_directories(psio_bench_view_generations SYSTEM PRIVATE
      ${PSIO_BENCH_GEN1_INCLUDE})
   target_include_directories(psio_bench_view_generations PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/adapters)
   target_compile_features(psio_bench_view_generations PRIVATE cxx_std_23)
   target_compile_options(psio_bench_view_generations PRIVATE -O3 -DNDEBUG)
   if(CapnProto_FOUND)
      target_sources(psio_bench_view_generations PRIVATE ${CP_GEN_CC})
      target_link_libraries(psio_bench_view_generations PRIVATE CapnProto::capnp)
      target_compile_definitions(psio_bench_view_generations PRIVATE PSIO_HAVE_CAPNP=1)
   endif()
   if(flatbuffers_FOUND)
      add_dependencies(psio_bench_view_generations psio_bench_fb_gen)
      target_link_libraries(psio_bench_view_generations PRIVATE flatbuffers::flatbuffers)
      target_compile_definitions(psio_bench_view_generations PRIVATE PSIO_HAVE_FLATBUF=1)
   endif()
   message(STATUS "psio_bench_view_generations: first generation found — enabled")
endif()
