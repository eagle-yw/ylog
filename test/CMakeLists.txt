# 模块依赖图检查器的判定逻辑：纯文本处理，不链接 ylog、不抛异常。
# 它必须比下面那个 `if(YLOG_NO_EXCEPTIONS)` 更早出现——那一支会提前 return，把 gtest
# 一侧整个挡掉，而依赖图的契约要在两条构建腿里都成立。
add_library(module_graph_support STATIC)
target_sources(module_graph_support
    PUBLIC FILE_SET CXX_MODULES
    BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
    FILES ${CMAKE_CURRENT_SOURCE_DIR}/module_graph.cppm
)
target_compile_features(module_graph_support PUBLIC cxx_std_26)

# 检查器本体：同样不链接 ylog、不依赖 gtest、不用异常，所以两条构建腿都跑它。
add_executable(module_graph_check module_graph_cli.cpp)
target_link_libraries(module_graph_check PRIVATE module_graph_support)

add_test(NAME module_graph COMMAND module_graph_check ${PROJECT_SOURCE_DIR})

# 无异常构建只跑自检程序：gtest 的 GTEST_HAS_EXCEPTIONS 与本工程的 -fno-exceptions
# 口径不一致，且 unit_test 里有多处 EXPECT_THROW 断言配置期抛异常。
if(YLOG_NO_EXCEPTIONS)
    add_executable(noexc_test noexc_test.cpp)

    target_link_libraries(noexc_test PRIVATE ylog)

    add_test(NAME noexc COMMAND noexc_test)

    # 并发冒烟在 Block 策略下若唤醒丢失会挂住而不是失败，用超时兜底。
    set_tests_properties(noexc PROPERTIES TIMEOUT 60)
    return()
endif()

include(FetchContent)

# 测试依赖只服务本仓库：关掉它们自带的安装规则，否则 cmake --install 会把
# gtest/gmock 一并塞进 ylog 的安装前缀。
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)

FetchContent_Declare(
  googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG        v1.15.2
)
FetchContent_MakeAvailable(googletest)


# 按测试套件拆分：每类能力一个 TU，共享夹具在 test_support 模块里。
add_executable(unit_test
    logger_test.cpp
    formatter_test.cpp
    mdc_test.cpp
    backtrace_test.cpp
    clock_test.cpp
    async_logger_test.cpp
    registry_test.cpp
    config_test.cpp
    sink_test.cpp
    sink_ostream_test.cpp
    sink_color_test.cpp
    sink_file_test.cpp
    sink_rotating_test.cpp
    sink_daily_test.cpp
    sink_callback_test.cpp
    sink_ringbuffer_test.cpp
    module_graph_test.cpp
)

target_sources(unit_test
    PRIVATE FILE_SET CXX_MODULES FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/test_support.cppm
)

target_link_libraries(unit_test
    gtest
    gtest_main
    ylog
    module_graph_support
)

add_test(NAME unit_test COMMAND unit_test)

# 稳态零分配回归：替换全局 operator new 计数。
# 无异常构建在上方已 return()，这里的 bad_alloc 需要异常语义。
add_executable(async_noalloc_test async_noalloc_test.cpp)

target_link_libraries(async_noalloc_test PRIVATE ylog)

add_test(NAME async_noalloc COMMAND async_noalloc_test)
set_tests_properties(async_noalloc PROPERTIES TIMEOUT 60)

# pattern flag oracle 测试：以 spdlog 1.17.0 的实际输出为准绳（research/pattern-flags.md）。
# 系统 spdlog 不足 1.17 时从源码拉取；离线环境可用
# -DFETCHCONTENT_SOURCE_DIR_SPDLOG=/path/to/spdlog-1.17.0 指向本地副本。
find_package(spdlog 1.17 CONFIG QUIET)
if(NOT spdlog_FOUND)
    FetchContent_Declare(
      spdlog
      GIT_REPOSITORY https://github.com/gabime/spdlog.git
      GIT_TAG        v1.17.0
    )
    FetchContent_MakeAvailable(spdlog)
endif()

add_executable(pattern_oracle_test pattern_oracle_test.cpp)

target_link_libraries(pattern_oracle_test PRIVATE
    gtest
    gtest_main
    ylog
    spdlog::spdlog
)

# spdlog 头文件按系统头处理，避免第三方告警影响本工程的 -Werror 口径。
target_include_directories(pattern_oracle_test SYSTEM PRIVATE
    $<TARGET_PROPERTY:spdlog::spdlog,INTERFACE_INCLUDE_DIRECTORIES>
)

add_test(NAME pattern_oracle_test COMMAND pattern_oracle_test)

# 测试变体：主库开启异常时，用同一个自检程序覆盖无异常库。
# 不用 gtest：GTEST_HAS_EXCEPTIONS 的口径须与整库一致，混用会引入 ODR 风险。
if(TARGET ylog_noexc)
    add_executable(noexc_test noexc_test.cpp)

    target_link_libraries(noexc_test PRIVATE ylog_noexc)

    add_test(NAME noexc COMMAND noexc_test)

    # 并发冒烟在 Block 策略下若唤醒丢失会挂住而不是失败，用超时兜底。
    set_tests_properties(noexc PROPERTIES TIMEOUT 60)
endif()
