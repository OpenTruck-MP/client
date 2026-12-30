# Writes the core's hash for the plugin: #define OT_CORE_SHA256 "<hex>". Rewritten only when it changes.
#   cmake -DDLL=<opentruck_core.dll> -DOUT=<header> -P cmake/core_sha.cmake
file(SHA256 "${DLL}" sha)
set(text "#pragma once\n#define OT_CORE_SHA256 \"${sha}\"\n")
if(EXISTS "${OUT}")
  file(READ "${OUT}" old)
endif()
if(NOT old STREQUAL text)
  file(WRITE "${OUT}" "${text}")
endif()
