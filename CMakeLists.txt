cmake_minimum_required(VERSION 3.20)

# 007: Nightfire (Xbox), static recompilation for the Switch, macOS and Linux.
#
# Two executables from the disc's two XBEs:
#   nightfire          default.xbe  (gen/main, tools/lift.sh main)
#   nightfire_driving  Driving.xbe  (gen/driving, tools/lift.sh driving)

project(nightfire C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(XBOXRECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/xboxrecomp" CACHE PATH "xboxrecomp toolkit")
set(NF_GEN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/gen" CACHE PATH "Lifted C, one folder per XBE")

add_subdirectory(${XBOXRECOMP_DIR} ${CMAKE_BINARY_DIR}/xboxrecomp)
foreach(t d3d8_gamma d3d8_smoke d3d8_states_smoke d3d8_a8)
    if(TARGET ${t})
        set_target_properties(${t} PROPERTIES EXCLUDE_FROM_ALL TRUE)
    endif()
endforeach()

if(NINTENDO_SWITCH)
    set(NF_PLATFORM_SOURCES src/platform_switch.c src/gl_context_egl.c)
else()
    set(NF_PLATFORM_SOURCES src/platform_posix.c)
endif()
# The GL back end; its context comes from the platform glue (nf_gl_init).
if(APPLE)
    list(APPEND NF_PLATFORM_SOURCES src/gl_context_cgl.c)
    find_library(NF_GL_LIB OpenGL REQUIRED)
elseif(NOT NINTENDO_SWITCH)
    list(APPEND NF_PLATFORM_SOURCES src/gl_context_surfaceless.c)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(EGL REQUIRED IMPORTED_TARGET egl)
    set(NF_GL_LIB PkgConfig::EGL)
endif()

# nightfire_add_exe(<name> <main|driving>)
function(nightfire_add_exe name target)
    set(gen "${NF_GEN_DIR}/${target}")
    if(NOT EXISTS "${gen}/recomp_funcs.h")
        message(FATAL_ERROR "No generated code in ${gen}. Run tools/lift.sh ${target} first.")
    endif()
    file(GLOB gen_sources CONFIGURE_DEPENDS "${gen}/*.c")
    add_executable(${name}
        src/main.c
        src/recomp_manual.c
        src/manual_${target}.c
        src/record.c
        src/nightfire_stubs.c
        src/nv2a_gl_backend.c
        ${NF_PLATFORM_SOURCES}
        ${gen_sources})
    target_include_directories(${name} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${gen}
        ${XBOXRECOMP_DIR}/include
        ${XBOXRECOMP_DIR}/src/kernel
        ${XBOXRECOMP_DIR}/src/d3d)
    target_link_libraries(${name} PRIVATE xboxrecomp)
    if(NF_GL_LIB)
        target_link_libraries(${name} PRIVATE ${NF_GL_LIB})
    endif()
    # The lifted code's `if ((x == 0))` warns thousands of times.
    target_compile_options(${name} PRIVATE -Wno-parentheses-equality
                           -Wno-unused-variable -Wno-unused-label)
    if(target STREQUAL "driving")
        target_compile_definitions(${name} PRIVATE NIGHTFIRE_DRIVING)
        if(NOT APPLE)   # record.c between the title and its sound library
            target_link_options(${name} PRIVATE "LINKER:--wrap=sub_0013CC00"
                                "LINKER:--wrap=sub_0013C740" "LINKER:--wrap=sub_0013C160")
        endif()
    endif()
endfunction()

# The lifted chunks are huge straight-line functions: -O2 keeps GCC's memory
# and time per chunk sane; the code relies on wrapping integer arithmetic and
# on type punning through guest memory.
if(NOT APPLE)
    file(GLOB NF_GEN_SOURCES "${NF_GEN_DIR}/main/*.c" "${NF_GEN_DIR}/driving/*.c")
    set_source_files_properties(${NF_GEN_SOURCES} PROPERTIES
        COMPILE_OPTIONS "-O2;-w;-fno-strict-aliasing;-fwrapv")
endif()

nightfire_add_exe(nightfire main)
nightfire_add_exe(nightfire_driving driving)

# ── Nintendo Switch homebrew (devkitA64 + libnx), switch/build.sh ──
#
# Two NROs from the two images, side by side in sdmc:/switch/nightfire/:
# XLaunchNewImage has hbloader load the other one (src/platform_switch.c).
if(NINTENDO_SWITCH)
    set(NF_SWITCH_ICON "" CACHE FILEPATH "256x256 JPEG icon (libnx default when empty)")
    set(NF_NACP "${CMAKE_CURRENT_BINARY_DIR}/nightfire.nacp")
    nx_generate_nacp(OUTPUT "${NF_NACP}"
        NAME "007 NightFire"
        AUTHOR "Electronic Arts / port"
        VERSION "1.0.0")
    foreach(t nightfire nightfire_driving)
        # switch-sdl2's GL path is EGL on switch-mesa; gl_context_egl.c too.
        target_link_libraries(${t} PRIVATE EGL glapi drm_nouveau nx m)
        target_include_directories(${t} PRIVATE "${DEVKITPRO}/portlibs/switch/include")
        # platform_switch.c: every thread's handle, to pause them on the way
        # out, and SDL's audio thread above the time-sliced priority.
        target_link_options(${t} PRIVATE
            "LINKER:--wrap=pthread_create"
            "LINKER:--wrap=abort"
            "LINKER:--wrap=SDL_SYS_SetThreadPriority")
        if(NF_SWITCH_ICON)
            nx_create_nro(${t} NACP "${NF_NACP}" ICON "${NF_SWITCH_ICON}")
        else()
            nx_create_nro(${t} NACP "${NF_NACP}")
        endif()
    endforeach()
endif()
