// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 Pat Carter

// Unit tests for the transcode rate (DECISIONS §20): a node's rate is the
// portal's declared `bitrate_kbps`, not a figure re-derived from the ingest
// payload counter. The connect bootstrap opens below the declared rate so the
// transit buffer outlasts the RTMP handshake, and the declared rate is applied
// once publish is confirmed. Framework-free; exit 0 = pass. No GStreamer.

#include <cstdio>
#include <cstdlib>

#include "lib/lib.h"

namespace
{
auto expect(bool cond, const char* what) -> void
{
  if (!cond) {
    std::fprintf(stderr, "FAIL: %s\n", what);
    std::exit(1);
  }
}

auto expect_eq(int got, int want, const char* what) -> void
{
  if (got != want) {
    std::fprintf(stderr, "FAIL: %s (got %d, want %d)\n", what, got, want);
    std::exit(1);
  }
}
}  // namespace

auto main() -> int
{
  using policy = transcode_bitrate_policy;

  // The target IS the declared rate. There is no measurement: a node sits on
  // adequate bandwidth, and the operator's figure is the statement about rate.
  expect_eq(derive_transcode_bitrate_kbps(29860), 29860,
            "the target is the declared rate, exactly");
  expect_eq(derive_transcode_bitrate_kbps(5400), 5400,
            "a 5400 kbps destination is encoded at 5400");
  expect_eq(derive_transcode_bitrate_kbps(0), 0,
            "no declared rate leaves the encoder at its own default");
  expect_eq(derive_transcode_bitrate_kbps(-1), 0,
            "a negative declared rate is not a rate");

  // Connect bootstrap: opens below the declared rate, capped at the bootstrap
  // ceiling, so the transit buffer outlasts the handshake.
  expect_eq(derive_transcode_bootstrap_kbps(5400), policy::bootstrap_ceiling_kbps,
            "a declared 5400 opens at the bootstrap ceiling");
  expect_eq(derive_transcode_bootstrap_kbps(1500), 1500,
            "a declared rate below the ceiling is used as-is");
  expect_eq(derive_transcode_bootstrap_kbps(2000), 2000,
            "a declared rate at the ceiling is unchanged");
  expect_eq(derive_transcode_bootstrap_kbps(0), 0,
            "no declared rate leaves the encoder at its own default");
  expect(derive_transcode_bootstrap_kbps(5400)
             < derive_transcode_bitrate_kbps(5400),
         "the bootstrap is strictly below the target it ramps to");

  // Hysteresis: only a material change touches a live encoder.
  expect(!bitrate_change_is_material(5400, 5400),
         "an unchanged target is a no-op");
  expect(!bitrate_change_is_material(5400, 5600),
         "200 kbps is under the material threshold");
  expect(bitrate_change_is_material(5400, 6000),
         "600 kbps is worth re-targeting");
  expect(bitrate_change_is_material(0, 5000),
         "entering a real target is material");
  expect(bitrate_change_is_material(5000, 0),
         "leaving for the default is material");

  std::printf("bitrate_test: all assertions passed\n");
  return 0;
}
