cmake_minimum_required(VERSION 3.19)
project(AetherArtemis LANGUAGES C CXX)

include(CTest)
include(CMakeParseArguments)

option(AETHERARTEMIS_BUILD_TESTS "Build Artemis runtime tests" ${BUILD_TESTING})

if(NOT TARGET aether_emote_bridge)
    add_subdirectory(include)
endif()

set(AETHERARTEMIS_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/src/artemis")
set(AETHERARTEMIS_LUA_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua/src")
set(AETHERARTEMIS_PLUTO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/pluto")
set(AETHERARTEMIS_SYMBOL_PREFIX
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/lua/artemis_lua_symbol_prefix.h")
set(_artemis_lua_sources
    lapi.c lauxlib.c lbaselib.c lcode.c ldblib.c ldebug.c ldo.c ldump.c
    lfunc.c lgc.c linit.c liolib.c llex.c lmathlib.c lmem.c loadlib.c
    lobject.c lopcodes.c loslib.c lparser.c lstate.c lstring.c lstrlib.c
    ltable.c ltablib.c ltm.c lundump.c lvm.c lzio.c)
list(TRANSFORM _artemis_lua_sources PREPEND "${AETHERARTEMIS_LUA_ROOT}/")

set(_aetherartemis_lua_library_type STATIC)
if(IOS)
    set(_aetherartemis_lua_library_type OBJECT)
endif()
add_library(aetherartemis_lua ${_aetherartemis_lua_library_type}
    ${_artemis_lua_sources}
    "${AETHERARTEMIS_PLUTO_ROOT}/pluto.c"
    "${AETHERARTEMIS_PLUTO_ROOT}/pdep.c"
    "${AETHERARTEMIS_PLUTO_ROOT}/lzio.c")
target_include_directories(aetherartemis_lua PUBLIC
    "${AETHERARTEMIS_LUA_ROOT}"
    "${AETHERARTEMIS_PLUTO_ROOT}")
if(MSVC)
    target_compile_options(aetherartemis_lua PRIVATE
        "/FI${AETHERARTEMIS_SYMBOL_PREFIX}")
else()
    target_compile_options(aetherartemis_lua PRIVATE
        -include "${AETHERARTEMIS_SYMBOL_PREFIX}")
endif()
if(UNIX)
    target_compile_definitions(aetherartemis_lua PRIVATE LUA_USE_POSIX)
    target_link_libraries(aetherartemis_lua PUBLIC ${CMAKE_DL_LIBS})
    if(NOT APPLE)
        target_link_libraries(aetherartemis_lua PUBLIC m)
    endif()
endif()
set_target_properties(aetherartemis_lua PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(ANDROID)
    # Lua 5.1 stores string data past the first byte of its trailing member.
    # Android's fortified strchr otherwise treats that byte as the whole string.
    target_compile_options(aetherartemis_lua PRIVATE
        -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)
endif()

function(aetherartemis_extend_krkr2_runtime target_name)
    set(AETHERARTEMIS_SOURCE_ROOT
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/src/artemis")
    cmake_parse_arguments(ARTEMIS "" "PUBLIC_ROOT" "" ${ARGN})
    if(NOT TARGET "${target_name}")
        message(FATAL_ERROR
            "aetherartemis_extend_krkr2_runtime: target '${target_name}' does not exist")
    endif()
    if(NOT ARTEMIS_PUBLIC_ROOT OR
       NOT EXISTS "${ARTEMIS_PUBLIC_ROOT}/abi/include/engine_runtime_provider.h")
        message(FATAL_ERROR
            "aetherartemis_extend_krkr2_runtime requires PUBLIC_ROOT pointing to Aether")
    endif()

    find_package(Boost COMPONENTS locale REQUIRED NO_MODULE)
    find_package(CURL REQUIRED)
    find_package(Freetype REQUIRED)
    find_package(JPEG REQUIRED)
    find_package(OpenAL CONFIG REQUIRED)
    find_package(PNG REQUIRED)
    find_package(spdlog CONFIG REQUIRED)
    find_package(Vorbis CONFIG REQUIRED)
    find_package(FFMPEG REQUIRED)
    find_package(BZip2 QUIET)
    find_package(unofficial-brotli CONFIG QUIET)
    set(_artemis_sources
        "${AETHERARTEMIS_SOURCE_ROOT}/provider/ArtemisRuntimeProvider.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisAudioEngine.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisConfig.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisHttpClient.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisPresentation.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisRenderer.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisTextRenderer.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisVideoEngine.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisRuntime.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisScriptEngine.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisStateCodec.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ImageDecoder.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/script/Expression.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/script/IetParser.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/script/LuaRuntime.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/storage/ArtemisVfs.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/storage/PfArchive.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/storage/Sha1.cpp")
    target_sources("${target_name}" PRIVATE ${_artemis_sources})
    target_compile_features("${target_name}" PRIVATE cxx_std_17)
    target_include_directories("${target_name}" PRIVATE
        "${ARTEMIS_PUBLIC_ROOT}/abi/include"
        "${ARTEMIS_PUBLIC_ROOT}/abi/src"
        "${ARTEMIS_PUBLIC_ROOT}/packages/AetherKrkr/core/visual/godot"
        "${ARTEMIS_PUBLIC_ROOT}/packages/AetherKrkr/core/visual"
        "${AETHERARTEMIS_SOURCE_ROOT}/provider"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime"
        "${AETHERARTEMIS_SOURCE_ROOT}/script"
        "${AETHERARTEMIS_SOURCE_ROOT}/storage")
    target_compile_definitions("${target_name}" PRIVATE
        AETHERARTEMIS_RUNTIME=1)
    target_link_libraries("${target_name}" PRIVATE
        aether_emote_bridge aetherartemis_lua Boost::locale CURL::libcurl Freetype::Freetype
        JPEG::JPEG OpenAL::OpenAL PNG::PNG spdlog::spdlog
        Vorbis::vorbisfile ${FFMPEG_LIBRARIES})
    target_include_directories("${target_name}" PRIVATE ${FFMPEG_INCLUDE_DIRS})
    foreach(_artemis_optional_dependency IN ITEMS BZip2::BZip2)
        if(TARGET ${_artemis_optional_dependency})
            target_link_libraries("${target_name}" PRIVATE
                ${_artemis_optional_dependency})
        endif()
    endforeach()
    if(TARGET unofficial::brotli::brotlidec)
        target_link_libraries("${target_name}" PRIVATE
            unofficial::brotli::brotlidec)
    endif()

    if(TARGET aether_openal_device_follower)
        target_link_libraries("${target_name}" PRIVATE
            aether_openal_device_follower)
    else()
        target_include_directories("${target_name}" PRIVATE
            "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/tests/standalone")
    endif()

    if((IOS OR ANDROID OR APPLE) AND
       EXISTS "${ARTEMIS_PUBLIC_ROOT}/third_party/live2d/CubismNativeFramework/src")
        target_compile_definitions("${target_name}" PRIVATE
            AETHER_ARTEMIS_LIVE2D=1)
    endif()

    if(MSVC)
        set_source_files_properties(
            "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisRenderer.cpp"
            "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisVideoEngine.cpp"
            PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Debug>:/O2>")
    else()
        set_source_files_properties(
            "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisRenderer.cpp"
            "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisVideoEngine.cpp"
            PROPERTIES COMPILE_OPTIONS "$<$<CONFIG:Debug>:-O2>")
    endif()
endfunction()

function(aetherartemis_add_tests)
    set(AETHERARTEMIS_SOURCE_ROOT
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/src/artemis")
    set(_aetherartemis_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}")
    set(_aetherartemis_symbol_prefix
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/third_party/lua/artemis_lua_symbol_prefix.h")
    if(TARGET aetherartemis-runtime-tests)
        return()
    endif()
    if(NOT TARGET aether_openal_device_follower)
        add_subdirectory(
            "${_aetherartemis_root}/tests/standalone"
            "${CMAKE_BINARY_DIR}/packages/AetherArtemis/standalone-openal")
    endif()
    find_package(Catch2 3 CONFIG REQUIRED)
    find_package(Boost COMPONENTS locale REQUIRED NO_MODULE)
    find_package(CURL REQUIRED)
    find_package(Freetype REQUIRED)
    find_package(JPEG REQUIRED)
    find_package(OpenAL CONFIG REQUIRED)
    find_package(PNG REQUIRED)
    find_package(spdlog CONFIG REQUIRED)
    find_package(Vorbis CONFIG REQUIRED)
    find_package(FFMPEG REQUIRED)
    find_package(BZip2 QUIET)
    find_package(unofficial-brotli CONFIG QUIET)
    add_executable(aetherartemis-runtime-tests
        "${_aetherartemis_root}/tests/artemis/PfArchiveTests.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisAudioEngine.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisConfig.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisHttpClient.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisPresentation.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisRenderer.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisTextRenderer.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisVideoEngine.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisRuntime.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisScriptEngine.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ArtemisStateCodec.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime/ImageDecoder.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/script/Expression.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/script/IetParser.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/script/LuaRuntime.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/storage/ArtemisVfs.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/storage/PfArchive.cpp"
        "${AETHERARTEMIS_SOURCE_ROOT}/storage/Sha1.cpp")
    if(MSVC)
        target_compile_options(aetherartemis-runtime-tests PRIVATE
            "/FI${_aetherartemis_symbol_prefix}")
    else()
        target_compile_options(aetherartemis-runtime-tests PRIVATE
            -include "${_aetherartemis_symbol_prefix}")
    endif()
    target_compile_features(aetherartemis-runtime-tests PRIVATE cxx_std_17)
    target_include_directories(aetherartemis-runtime-tests PRIVATE
        "${AETHERARTEMIS_SOURCE_ROOT}/provider"
        "${AETHERARTEMIS_SOURCE_ROOT}/runtime"
        "${AETHERARTEMIS_SOURCE_ROOT}/script"
        "${AETHERARTEMIS_SOURCE_ROOT}/storage")
    target_link_libraries(aetherartemis-runtime-tests PRIVATE
        aether_emote_bridge aetherartemis_lua Catch2::Catch2WithMain
        aether_openal_device_follower Boost::locale CURL::libcurl
        Freetype::Freetype JPEG::JPEG OpenAL::OpenAL PNG::PNG
        spdlog::spdlog Vorbis::vorbisfile ${FFMPEG_LIBRARIES})
    target_include_directories(aetherartemis-runtime-tests PRIVATE
        ${FFMPEG_INCLUDE_DIRS})
    if(TARGET BZip2::BZip2)
        target_link_libraries(aetherartemis-runtime-tests PRIVATE BZip2::BZip2)
    endif()
    if(TARGET unofficial::brotli::brotlidec)
        target_link_libraries(aetherartemis-runtime-tests PRIVATE
            unofficial::brotli::brotlidec)
    endif()
    include(Catch)
    catch_discover_tests(aetherartemis-runtime-tests)
endfunction()

if(AETHERARTEMIS_BUILD_TESTS AND NOT (ANDROID OR IOS OR WEB OR EMSCRIPTEN))
    aetherartemis_add_tests()
endif()
