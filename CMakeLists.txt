cmake_minimum_required(VERSION 3.20)

# 007: Nightfire (Xbox), static recompilation for macOS and the Switch.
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
    set(NF_PLATFORM_SOURCES src/platform_switch.c)
else()
    set(NF_PLATFORM_SOURCES src/platform_posix.c)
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
        src/nightfire_stubs.c
        ${NF_PLATFORM_SOURCES}
        ${gen_sources})
    target_include_directories(${name} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${gen}
        ${XBOXRECOMP_DIR}/include
        ${XBOXRECOMP_DIR}/src/kernel
        ${XBOXRECOMP_DIR}/src/d3d)
    target_link_libraries(${name} PRIVATE xboxrecomp)
    # The lifted code's `if ((x == 0))` warns thousands of times.
    target_compile_options(${name} PRIVATE -Wno-parentheses-equality
                           -Wno-unused-variable -Wno-unused-label)
    if(target STREQUAL "driving")
        target_compile_definitions(${name} PRIVATE NIGHTFIRE_DRIVING)
    endif()
endfunction()

nightfire_add_exe(nightfire main)
nightfire_add_exe(nightfire_driving driving)
