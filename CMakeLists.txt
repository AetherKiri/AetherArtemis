cmake_minimum_required(VERSION 3.19)
project(AetherArtemis LANGUAGES C CXX)

include(CTest)
include(CMakeParseArguments)

option(AETHERARTEMIS_BUILD_TESTS "Build Artemis runtime tests" ${BUILD_TESTING})

if(NOT TARGET aether_emote_bridge)
    add_subdirectory(include)
endif()

if(NOT TARGET aetherartemis_lua)
    add_subdirectory(third_party/lua)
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

    # The host opts in by providing the GPU bridge ABI. A standalone
    # provider can continue returning CPU frames without a bridge.
    if(TARGET aether_krkr2_gpu_bridge)
        target_link_libraries("${target_name}" PRIVATE aether_krkr2_gpu_bridge)
        target_compile_definitions("${target_name}" PRIVATE
            AETHERARTEMIS_GODOT_PRESENTATION=1)
    else()
        target_compile_definitions("${target_name}" PRIVATE
            AETHERARTEMIS_GODOT_PRESENTATION=0)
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
