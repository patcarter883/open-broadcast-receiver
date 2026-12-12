cmake_minimum_required(VERSION 3.28)

project(
    pipeline-lib
    LANGUAGES CXX
)

# ---- Programmatic GStreamer pipeline builder (GStreamer-only, full lane) ----
# Shared by every module that assembles a pipeline: fan-out outputs, the
# decoder, and the standby stage. It is its own library because standby_lib and
# fanout_lib both need it and fanout_lib already depends on standby_lib, so it
# cannot live in either without a cycle.
add_library(pipeline_lib STATIC)

target_sources(pipeline_lib ${warning_guard}
  PUBLIC
    pipeline_builder.h
    pipeline_builder.cpp
)

target_include_directories(pipeline_lib PUBLIC
    ${CMAKE_SOURCE_DIR}/source
)

target_compile_features(pipeline_lib PUBLIC cxx_std_20)

target_link_libraries(pipeline_lib PUBLIC
    PkgConfig::gstreamer
)

target_include_directories(pipeline_lib PUBLIC SYSTEM
    ${GSTREAMER_INCLUDE_DIRS}
)
