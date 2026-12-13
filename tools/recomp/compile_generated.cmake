cmake_minimum_required(VERSION 3.21)
project(AE3GeneratedCompile LANGUAGES CXX)

if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "This compile probe requires the MSVC x64 toolchain.")
endif()

# Written by compile_generated.py into this new, isolated source directory.
# This is an explicit, sealed file list, not a glob over a changing output.
include("${CMAKE_CURRENT_LIST_DIR}/generated_inputs.cmake")
add_library(ae3_generated OBJECT ${AE3_GENERATED_SOURCES})
target_compile_features(ae3_generated PRIVATE cxx_std_20)
target_include_directories(ae3_generated PRIVATE
    "${AE3_GENERATED_DIR}"
    "${AE3_PS2RECOMP_ROOT}/ps2xRuntime/include"
    "${AE3_PS2RECOMP_ROOT}/ps2xRuntime/src/lib/Kernel"
    "${AE3_PS2RECOMP_ROOT}/ps2xIOP/include"
)
set(runtime_macros "${AE3_PS2RECOMP_ROOT}/ps2xRuntime/include/ps2_runtime_macros.h")
if(AE3_GENERATED_RUNTIME_MACROS)
    set(runtime_macros "${AE3_GENERATED_RUNTIME_MACROS}")
    get_filename_component(runtime_include "${runtime_macros}" DIRECTORY)
    target_include_directories(ae3_generated BEFORE PRIVATE "${runtime_include}")
endif()
target_compile_options(ae3_generated PRIVATE /EHsc /utf-8 /bigobj /fp:strict)

# Keep the strict return and IOP options independent of the EE logger.
target_compile_definitions(ae3_generated PRIVATE
    PS2X_ENABLE_IOP_RPC_TRACE=1
    PS2X_STRICT_RETURN_DIAGNOSTICS=0
)
if(NOT AE3_GENERATED_NO_LOGS)
    target_compile_definitions(ae3_generated PRIVATE
        PS2_RUNTIME_LOGS=1
        AGRESSIVE_LOGS=1
        PS2_FUNCTION_LOG_TRACKER=1
    )
endif()
set_target_properties(ae3_generated PROPERTIES
    CXX_STANDARD_REQUIRED ON
    UNITY_BUILD OFF
    DISABLE_PRECOMPILE_HEADERS ON
    INTERPROCEDURAL_OPTIMIZATION OFF
    MSVC_RUNTIME_LIBRARY MultiThreadedDLL
)

if(AE3_GENERATED_PCH)
    set_property(TARGET ae3_generated PROPERTY DISABLE_PRECOMPILE_HEADERS OFF)
    target_precompile_headers(ae3_generated PRIVATE
        "${AE3_GENERATED_DIR}/ps2_recompiled_functions.h"
        "${runtime_macros}"
    )
endif()

# OBJECT has no link step. No upstream CMake, FetchContent, runtime executable,
# GS/IOP library, or generated game execution is part of this probe.
