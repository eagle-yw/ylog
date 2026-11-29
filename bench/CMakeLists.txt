# 基准程序：由 YLOG_BUILD_BENCH 控制，默认不构建。
# 必须在 Release（或 RelWithDebInfo）下跑——gcc16 preset 是 Debug，数字没有意义；
# 见 CMakePresets.json 里的 gcc16-bench。

find_package(Threads REQUIRED)

# 优先用系统包；缺失时拉一份，且不安装、不编它自带的测试。
find_package(benchmark CONFIG QUIET)
if(NOT benchmark_FOUND)
    include(FetchContent)

    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)

    FetchContent_Declare(
        googlebenchmark
        GIT_REPOSITORY https://github.com/google/benchmark.git
        GIT_TAG        v1.9.1
    )

    # 根目录把 -freflection 加成了目录级选项，而 GCC 只在 -std=c++26 下接受它；
    # Google Benchmark 按 C++17 编译，继承这个开关会直接报错。拉取期间摘掉目录
    # 选项，结束后恢复——本目录自己的目标在恢复之后才创建，不受影响。
    get_property(bench_parent_compile_options DIRECTORY PROPERTY COMPILE_OPTIONS)
    set_property(DIRECTORY PROPERTY COMPILE_OPTIONS "")
    FetchContent_MakeAvailable(googlebenchmark)
    set_property(DIRECTORY PROPERTY COMPILE_OPTIONS "${bench_parent_compile_options}")
endif()

# 四个程序共用的支撑模块：计时、结果输出、组件工厂、行数校验。
add_library(bench_support STATIC)

target_sources(bench_support
    PUBLIC FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/support.cppm
)

target_link_libraries(bench_support PUBLIC ylog)

add_executable(bench_throughput throughput.cpp)
target_link_libraries(bench_throughput PRIVATE bench_support)

add_executable(bench_async async_bench.cpp)
target_link_libraries(bench_async PRIVATE bench_support)

add_executable(bench_latency latency_bench.cpp)
target_link_libraries(bench_latency PRIVATE bench_support benchmark::benchmark)

add_executable(bench_formatter formatter_bench.cpp)
target_link_libraries(bench_formatter PRIVATE bench_support benchmark::benchmark)

add_executable(bench_io io_bench.cpp)
target_link_libraries(bench_io PRIVATE bench_support benchmark::benchmark)

# 火焰图采样：进程内 SIGPROF 采样，不依赖 perf / CAP_PERFMON（见 profiler.cppm）。
add_executable(bench_profile profile_bench.cpp)

target_sources(bench_profile
    PRIVATE FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/profiler.cppm
)

target_link_libraries(bench_profile PRIVATE bench_support)

# 帧名来自动态符号表；缺了它火焰图里只剩「模块 + 偏移」。
target_link_options(bench_profile PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-rdynamic>
)

# 可选测试条目，label=profile：常规套件用 `ctest -LE profile` 跳过它们，
# 需要火焰图时用 `ctest -L profile` 一次跑完全部组合。
# 2 种采样时钟 × 2 条工作负载各出一张图；缺省工作负载是异步，同步负载加 --sync。
# 未找到 Python3 则不注册。
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    foreach(workload async sync)
        foreach(clock cpu wall)
            set(test_name flamegraph)
            if(clock STREQUAL "wall")
                string(APPEND test_name "_wall")
            endif()
            if(workload STREQUAL "sync")
                string(APPEND test_name "_sync")
            endif()
            add_test(NAME ${test_name}
                COMMAND ${CMAKE_COMMAND}
                    -DPROFILE_EXECUTABLE=$<TARGET_FILE:bench_profile>
                    -DPYTHON_EXECUTABLE=${Python3_EXECUTABLE}
                    -DRENDERER=${CMAKE_CURRENT_SOURCE_DIR}/flamegraph.py
                    -DOUTPUT_DIR=${CMAKE_CURRENT_BINARY_DIR}/flamegraph
                    -DPROFILE_CLOCK=${clock}
                    -DPROFILE_WORKLOAD=${workload}
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/run_flamegraph.cmake
            )
            set_tests_properties(${test_name} PROPERTIES LABELS profile TIMEOUT 300)
        endforeach()
    endforeach()
else()
    message(STATUS "未找到 Python3，跳过火焰图测试条目")
endif()
