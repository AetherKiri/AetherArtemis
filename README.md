# AetherArtemis

AetherArtemis is a standalone C++17 runtime package for the Artemis engine. It provides CMake integration for the Aether host and a portable test target. AetherArtemis is distributed under the GNU General Public License, version 3, the same license as Aether.

## Build

Configure this repository with CMake and the listed vcpkg dependencies. `AETHERARTEMIS_BUILD_TESTS` builds the asset-free runtime tests. To add the runtime to an Aether host, add this repository as a subdirectory and call `aetherartemis_extend_krkr2_runtime(<target> PUBLIC_ROOT <aether-source-root>)` from the KiriKiri runtime integration.

The host can provide an `aether_krkr2_gpu_bridge` target exposing `engine_gpu_bridge.h` and the native texture callbacks before calling the extension function. Without this target, Artemis uses CPU frame output. The host can use any KiriKiri checkout path.

The runtime requires Boost.Locale, cURL, FFmpeg, FreeType, JPEG, OpenAL, PNG, spdlog, Vorbis, and Lua 5.1. Optional BZip2 and Brotli targets are linked when available.

Lua 5.1 is included for its public runtime API. Pluto and Lua components retain their upstream licenses and notices.

Consumers that need only the E-mote interface can add the `include` directory with CMake and link `aether_emote_bridge` for `<aether/EmoteBridge.h>`. For Lua 5.1 and Pluto, add `third_party/lua` and link `aetherartemis_lua`. Include `aether_lua51.h` in the Lua 5.1 translation units to select the prefixed symbols. The complete package reuses both targets.
