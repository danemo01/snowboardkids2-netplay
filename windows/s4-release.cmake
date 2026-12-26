# Initial cache for a clean Windows S4 configure. Keep the original tree and its hashes intact.
cmake_minimum_required(VERSION 3.20)

function(check_sha256 path expected)
    file(SHA256 "${path}" actual)
    if(NOT actual STREQUAL expected)
        message(FATAL_ERROR "SHA-256 mismatch for ${path}: expected ${expected}, got ${actual}")
    endif()
endfunction()

if(NOT IS_ABSOLUTE "${SK2_SDL_ARCHIVE}")
    message(FATAL_ERROR "Pass -DSK2_SDL_ARCHIVE:FILEPATH=<absolute SDL2-devel-2.30.3-VC.zip path> before -C")
endif()
if(DEFINED ENV{SDL2_VERSION} AND NOT "$ENV{SDL2_VERSION}" STREQUAL "2.30.3")
    message(FATAL_ERROR "S4 requires SDL2_VERSION 2.30.3")
endif()
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
    message(FATAL_ERROR "Use a fresh out-of-source build directory for S4")
endif()

file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/../snap/release-s4.sha256" manifest)
foreach(entry IN LISTS manifest)
    string(SUBSTRING "${entry}" 0 64 expected)
    string(SUBSTRING "${entry}" 66 -1 relative)
    check_sha256("${CMAKE_SOURCE_DIR}/${relative}" "${expected}")
endforeach()

set(dxc_root "${CMAKE_SOURCE_DIR}/lib/rt64/src/contrib/dxc")
check_sha256("${dxc_root}/bin/x64/dxc.exe" 94cf9978834c5d44fd42f3a5ee964e2293a57efa455d05e3a13482c46b714b6f)
check_sha256("${dxc_root}/bin/x64/dxcompiler.dll" 15304a82c8a61db615a83961d8967a5c468ae7ce77b86d8e9b3dec60f7ae2166)
check_sha256("${dxc_root}/bin/x64/dxil.dll" 2c70d034d38b06c6a1161efb9246cce296be248ff52eff6c1b587ce150e5f36d)
check_sha256("${dxc_root}/lib/x64/dxcompiler.lib" 34237369336dd9a08916349449e7f8ee525a1cd17657c1fc40fd52bf8bb960f2)

# Supply FetchContent with the checked SDK, without a second download during configure.
check_sha256("${SK2_SDL_ARCHIVE}" 89999a6f3dc8f5e4fb03aaea6b4ad01747d9a81690f9f9a0674806e750483a38)
set(sdk "${CMAKE_BINARY_DIR}/s4-sdk")
if(EXISTS "${sdk}")
    message(FATAL_ERROR "The S4 SDK directory already exists; configure in a fresh build directory")
endif()
file(ARCHIVE_EXTRACT INPUT "${SK2_SDL_ARCHIVE}" DESTINATION "${sdk}")
set(FETCHCONTENT_SOURCE_DIR_SDL2 "${sdk}/SDL2-2.30.3" CACHE PATH "Verified S4 SDL SDK" FORCE)
set(CMAKE_PROJECT_SnowboardKids2Recompiled_INCLUDE "${CMAKE_CURRENT_LIST_DIR}/../release-version.cmake"
    CACHE FILEPATH "Use the release VERSION for the game and its logs" FORCE)
message(STATUS "S4 source and Windows dependency pins verified")
