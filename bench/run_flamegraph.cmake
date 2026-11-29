# ctest 驱动：先跑 bench_profile 产出折叠栈，再调用 flamegraph.py 渲染 SVG。
# 参数由 bench/CMakeLists.txt 的 add_test 传入：
#   PROFILE_CLOCK=cpu|wall      选择采样时钟
#   PROFILE_WORKLOAD=async|sync 选择工作负载（缺省 async，兼容旧调用）

foreach(required PROFILE_EXECUTABLE PYTHON_EXECUTABLE RENDERER OUTPUT_DIR)
    if(NOT DEFINED ${required} OR "${${required}}" STREQUAL "")
        message(FATAL_ERROR "run_flamegraph.cmake 缺少参数 ${required}")
    endif()
endforeach()

set(profile_args)

if(DEFINED PROFILE_CLOCK AND PROFILE_CLOCK STREQUAL "wall")
    list(APPEND profile_args --wall)
    set(clock_stem "-wall")
    set(clock_label "墙钟")
    set(clock_note " · 每线程独立采样")
    set(metric "墙钟样本")
else()
    set(clock_stem "")
    set(clock_label "CPU")
    set(clock_note " · 进程级近似，线程根/阻塞帧不可当精确归属")
    set(metric "CPU 样本")
endif()

if(DEFINED PROFILE_WORKLOAD AND PROFILE_WORKLOAD STREQUAL "sync")
    list(APPEND profile_args --sync)
    set(workload_stem "-sync")
    set(workload_label "同步文件路径")
else()
    set(workload_stem "")
    set(workload_label "异步路径")
endif()

set(stem "flamegraph${clock_stem}${workload_stem}")
set(chart_title "Ylog ${clock_label}耗时分布 · ${workload_label}${clock_note}")

file(MAKE_DIRECTORY "${OUTPUT_DIR}")
set(folded "${OUTPUT_DIR}/${stem}.folded")
set(svg "${OUTPUT_DIR}/${stem}.svg")

execute_process(
    COMMAND "${PROFILE_EXECUTABLE}" "${folded}" ${profile_args}
    RESULT_VARIABLE profile_result
)
if(NOT profile_result EQUAL 0)
    message(FATAL_ERROR "bench_profile 退出码 ${profile_result}")
endif()

execute_process(
    COMMAND "${PYTHON_EXECUTABLE}" "${RENDERER}" "${folded}" "${svg}"
            --binary "${PROFILE_EXECUTABLE}"
            --title "${chart_title}"
            --metric "${metric}"
    RESULT_VARIABLE render_result
)
if(NOT render_result EQUAL 0)
    message(FATAL_ERROR "flamegraph.py 退出码 ${render_result}")
endif()

if(NOT EXISTS "${svg}")
    message(FATAL_ERROR "未生成 ${svg}")
endif()

message(STATUS "火焰图: ${svg}")
