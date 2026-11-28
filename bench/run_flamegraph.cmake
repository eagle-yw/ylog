# ctest 驱动：先跑 bench_profile 产出折叠栈，再调用 flamegraph.py 渲染 SVG。
# 参数由 bench/CMakeLists.txt 的 add_test 传入；PROFILE_CLOCK=cpu|wall 选择采样时钟。

foreach(required PROFILE_EXECUTABLE PYTHON_EXECUTABLE RENDERER OUTPUT_DIR)
    if(NOT DEFINED ${required} OR "${${required}}" STREQUAL "")
        message(FATAL_ERROR "run_flamegraph.cmake 缺少参数 ${required}")
    endif()
endforeach()

if(DEFINED PROFILE_CLOCK AND PROFILE_CLOCK STREQUAL "wall")
    set(profile_args --wall)
    set(stem "flamegraph-wall")
    set(chart_title "Ylog 墙钟耗时分布 · 每线程独立采样")
    set(metric "墙钟样本")
else()
    set(profile_args)
    set(stem "flamegraph")
    set(chart_title "Ylog CPU 耗时分布 · 进程级近似，线程根/阻塞帧不可当精确归属")
    set(metric "CPU 样本")
endif()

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
