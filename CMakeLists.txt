cmake_minimum_required(VERSION 3.20)
project(ClassicModeOutfits LANGUAGES CXX ASM_MASM)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "ClassicModeOutfits targets 64-bit Windows (x64) only.")
endif()

add_library(cmo_tr STATIC
    src/tr/level.cpp
    src/tr/outfit_splicer.cpp
    src/tr/outfit_catalog.cpp
)

target_include_directories(cmo_tr PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

if(MSVC)
    target_compile_options(cmo_tr PRIVATE /W4 /permissive- /EHsc)
    set_property(TARGET cmo_tr PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

add_library(hid SHARED
    src/dllmain.cpp
    src/proxy/hid.def
    src/proxy/hid_proxy.asm
    src/proxy/hid_proxy.cpp
    src/core/log.cpp
    src/core/config.cpp
    src/core/version.cpp
    src/hooks/iat_hook.cpp
    src/hooks/file_hooks.cpp
    src/runtime/live_swap.cpp
    src/runtime/hybrid_trm.cpp
    src/runtime/classic_dynamic.cpp
)

target_include_directories(hid PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_compile_definitions(hid PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

if(MSVC)
    target_compile_options(hid PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:/W4 /permissive- /EHsc>
    )
    # Static CRT (/MT) so the mod has zero external MSVC runtime DLL dependencies
    set_property(TARGET hid PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

target_link_libraries(hid PRIVATE
    cmo_tr
    bcrypt
)

# Output directly as hid.dll
set_target_properties(hid PROPERTIES
    OUTPUT_NAME "hid"
    PREFIX ""
)

add_executable(cmo_tool
    src/tools/cmo_tool.cpp
)

target_link_libraries(cmo_tool PRIVATE cmo_tr)

if(MSVC)
    target_compile_options(cmo_tool PRIVATE /W4 /permissive- /EHsc)
    set_property(TARGET cmo_tool PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
