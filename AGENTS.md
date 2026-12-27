# Rig workflow

Applies to every repo in the camera rig.

1. The main repo checkout ALWAYS remains on the default branch. Never change the
   branch checked out there: no `git checkout`, `git switch`, `git stash` or
   `git clean`. Another agent may be working in that directory.
2. All work happens in a branch worktree:

       git worktree add ../<repo>-<branch> -b <branch>

   Edit, build and commit only in your own worktree.
3. Land work by MERGING YOUR WORKTREE BRANCH INTO THE DEFAULT BRANCH, from the main
   checkout, once the work is complete. That is the landing procedure - it is not a
   breach of rule 1.
4. Never commit directly onto the default branch.

## Project: open-broadcast-receiver

A headless RIST receiver / restreamer (partner to open-broadcast-encoder).

### Repository Structure
- `source/`: Modular source code:
  - `control`: Control API and logic.
  - `fanout`: Signal distribution and decoding.
  - `receive`: RIST ingest.
  - `relay`: Stream relaying.
  - `standby`: Standby and stream switching.
- `test/`: C++ unit tests (`test/source`), integration scripts (`test/harness`), and rig simulations (`test/rig`).
- `cmake/`: CMake modules and configuration.
- `packaging/`: Container image build scripts.

### Build and Test
The project uses CMake with presets in `CMakePresets.json`.

- **Standard Build**:
  - Configure: `cmake --preset ci-ubuntu`
  - Build: `cmake --build build`
  - Test: `ctest --test-dir build`
- **Fast CI/Dev Mode**: Build only pure-logic libraries and unit tests (skips GStreamer/RIST):
  - Configure: `cmake -S . -B build -D OBR_TESTS_ONLY=ON`
  - Build: `cmake --build build`
- **Container/Fixture Workflows (via Makefile)**:
  - `make image`: Build local linux/amd64 image.
  - `make image-push`: Build, pin, and push image to registry.
  - `make fixture`: Create an AV1-in-MPEG-TS test fixture.
  - `make fixture-decode`: Build and run the receiver's decode stage over the fixture.

### Development Guidelines
- **Language**: C++20.
- **Dependencies**: GStreamer (>=1.28), OpenSSL, nlohmann_json, librist.
- **Style**: Follows strict warning levels (Wall, Wextra, Wpedantic) as specified in `CMakePresets.json`.
