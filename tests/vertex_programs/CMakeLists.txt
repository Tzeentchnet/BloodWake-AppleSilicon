cmake_minimum_required(VERSION 3.20)
project(bw_vertex_programs_test C)

set(XBOXRECOMP_DIR "${CMAKE_CURRENT_LIST_DIR}/../../build/xboxrecomp" CACHE PATH
    "Path to the pinned xboxrecomp checkout")

enable_testing()

# The interpreter is compiled into the test, so that both ways of running a
# program can be called directly. Release matters: it is how the game is built,
# and what decides which multiply-adds are contracted.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()

add_executable(bw_vertex_programs_test test_main.c)
target_include_directories(bw_vertex_programs_test PRIVATE
    "${XBOXRECOMP_DIR}/src/kernel")
if(MSVC)
    target_compile_definitions(bw_vertex_programs_test PRIVATE _CRT_SECURE_NO_WARNINGS)
elseif(NOT WIN32)
    target_link_libraries(bw_vertex_programs_test PRIVATE m)
endif()

foreach(case random single-ops special-values upload-changes refused inputs-named
             output-slots point-size)
    add_test(NAME vertex-programs_${case} COMMAND bw_vertex_programs_test ${case})
endforeach()

# The executor around it. Needs fork, as it reads its settings once.
if(NOT WIN32)
    find_package(Threads REQUIRED)
    add_executable(bw_vertex_programs_executor_test
        test_executor.c
        ../../src/gpu/bw_gpu_audit.c
        ../../src/toolkit_patches/kernel/nv2a_pb_exec.c
        "${XBOXRECOMP_DIR}/src/kernel/nv2a_combiner.c"
        "${XBOXRECOMP_DIR}/src/kernel/nv2a_flip_hold.c")
    target_include_directories(bw_vertex_programs_executor_test PRIVATE
        ../../src/toolkit_patches/kernel
        "${XBOXRECOMP_DIR}/src" "${XBOXRECOMP_DIR}/src/kernel")
    target_link_libraries(bw_vertex_programs_executor_test PRIVATE Threads::Threads m)
    set_target_properties(bw_vertex_programs_executor_test PROPERTIES
        C_STANDARD 11 C_STANDARD_REQUIRED ON)
    add_test(NAME vertex-programs_executor COMMAND bw_vertex_programs_executor_test)
endif()
