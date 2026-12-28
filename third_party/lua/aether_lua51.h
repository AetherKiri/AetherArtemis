#pragma once

// Apply the same symbol mappings as the VM only to sources using Lua 5.1.
// A single target may also contain adapters for other Lua ABIs.
#include "artemis_lua_symbol_prefix.h"
#ifdef __cplusplus
extern "C" {
#endif
#include "src/lua.h"
#include "src/lauxlib.h"
#include "src/lualib.h"
#ifdef __cplusplus
}
#endif
