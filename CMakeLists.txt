# Save Sync: copies Ratchet & Clank's memory card to a NAS (SMB) or a folder when the game saves and
# when it quits, and offers the NAS copy at the title screen when it is newer (README.md).
#
#   python3 tools/fetch_sdk.py                     # the SDK sdk.lock pins, into .sdk/
#   cmake -S . -B build -G Ninja
#   cmake --build build && ctest --test-dir build
#   python3 .sdk/openrac-mod-sdk-*/tools/package_mod.py build/package/save_sync
cmake_minimum_required(VERSION 3.20)
project(save_sync LANGUAGES C CXX)

# The SDK: the release sdk.lock pins (tools/fetch_sdk.py puts it in .sdk/); OPENRAC_SDK=<dir> (an
# unpacked SDK, or sdk/ in a checkout of OpenRAC) or OpenRACMod_DIR=<dir>/cmake for another.
if(NOT OpenRACMod_DIR)
  if(DEFINED OPENRAC_SDK)
    set(OpenRACMod_DIR "${OPENRAC_SDK}/cmake")
  elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/sdk.lock")
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/sdk.lock" lock)
    string(JSON sdk_version GET "${lock}" version)
    set(OpenRACMod_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.sdk/openrac-mod-sdk-${sdk_version}/cmake")
    if(NOT EXISTS "${OpenRACMod_DIR}/OpenRACModConfig.cmake")
      message(FATAL_ERROR "No OpenRAC mod SDK ${sdk_version}: run python3 tools/fetch_sdk.py first "
                          "(or pass -DOPENRAC_SDK=<an unpacked SDK>)")
    endif()
  endif()
endif()
find_package(OpenRACMod 1.11 REQUIRED)

# libsmb2 (LGPL-2.1-or-later), the SMB2/3 client, built into the mod as a static library. Pinned to
# one commit; SAVE_SYNC_LIBSMB2_DIR=<a checkout> builds from a local copy instead (offline builds).
set(SAVE_SYNC_LIBSMB2_COMMIT 3284118c1d94a09cbb87b2457e88dfca27c4fde5)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
foreach(off ENABLE_EXAMPLES ENABLE_UTILS ENABLE_LIBKRB5 ENABLE_GSSAPI ENABLE_LIBDCERPC ENABLE_LIBQUIC
            ENABLE_RDMA ENABLE_OPENSSL)
  set(${off} OFF CACHE BOOL "" FORCE)
endforeach()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
include(FetchContent)
if(SAVE_SYNC_LIBSMB2_DIR)
  FetchContent_Declare(libsmb2 SOURCE_DIR "${SAVE_SYNC_LIBSMB2_DIR}")
else()
  FetchContent_Declare(libsmb2
    GIT_REPOSITORY https://github.com/sahlberg/libsmb2.git
    GIT_TAG ${SAVE_SYNC_LIBSMB2_COMMIT})
endif()
FetchContent_MakeAvailable(libsmb2)
# libsmb2's own warnings are not this mod's to fix.
if(MSVC)
  target_compile_options(smb2 PRIVATE /w)
else()
  target_compile_options(smb2 PRIVATE -w)
endif()

# The sync itself, with no game in it: the mod and the test both link it.
add_library(save_sync_core STATIC
  src/sync_core.cpp
  src/folder_store.cpp
  src/smb_store.cpp)
target_include_directories(save_sync_core PUBLIC src)
target_link_libraries(save_sync_core PUBLIC OpenRAC::mod PRIVATE smb2)
set_target_properties(save_sync_core PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF
                                                CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
if(WIN32)
  target_link_libraries(save_sync_core PRIVATE ws2_32)
endif()

openrac_add_mod(save_sync MANIFEST openrac-mod.json SOURCES src/save_sync.cpp)
target_link_libraries(save_sync PRIVATE save_sync_core)
find_package(Threads REQUIRED)
target_link_libraries(save_sync PRIVATE Threads::Threads)

# libsmb2's licence is LICENSE.libsmb2-LGPL-2.1.txt at the top of this repository (a copy of its
# LICENCE-LGPL-2.1.txt): openrac_add_mod packs every LICENSE* beside the manifest. It is kept in the
# repository, not copied from the checkout, so .gitattributes gives it the same bytes on every
# platform (a Windows checkout of libsmb2 has CRLF line ends, and the platforms' archives must agree).

# Tests: the sync on folders in a temporary directory (no game, no network).
if(NOT CMAKE_CROSSCOMPILING)
  enable_testing()
  add_executable(sync_core_test tests/sync_core_test.cpp)
  target_link_libraries(sync_core_test PRIVATE save_sync_core)
  set_target_properties(sync_core_test PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
  add_test(NAME sync_core COMMAND sync_core_test)
endif()
