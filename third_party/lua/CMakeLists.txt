set(AETHERARTEMIS_LUA_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/src")
set(AETHERARTEMIS_PLUTO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../pluto")
set(AETHERARTEMIS_SYMBOL_PREFIX
    "${CMAKE_CURRENT_SOURCE_DIR}/artemis_lua_symbol_prefix.h")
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
    "${CMAKE_CURRENT_SOURCE_DIR}"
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
