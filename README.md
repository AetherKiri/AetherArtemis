# AetherArtemis

AetherArtemis is a standalone C++17 runtime package for the Artemis engine. It provides CMake integration for the Aether host and a portable test target. AetherArtemis is distributed under the GNU General Public License, version 3, the same license as Aether.

## Build

Configure this repository with CMake and the listed vcpkg dependencies. `AETHERARTEMIS_BUILD_TESTS` builds the asset-free runtime tests. To add the runtime to an Aether host, add this repository as a subdirectory and call `aetherartemis_extend_krkr2_runtime(<target> PUBLIC_ROOT <aether-source-root>)` from the KiriKiri runtime integration.

The runtime requires Boost.Locale, cURL, FFmpeg, FreeType, JPEG, OpenAL, PNG, spdlog, Vorbis, and Lua 5.1. Optional BZip2 and Brotli targets are linked when available.

Lua 5.1 is included for its public runtime API. Pluto and Lua components retain their upstream licenses and notices.
