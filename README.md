# Ylog

C++26 模块化日志库：`Logger` / `AsyncLogger` / `Registry`，pattern formatter，
stdout / 任意 ostream / 文件 / 大小轮转 / 按日 / 回调 / 环形缓冲 sink，以及丢弃全部输出的
`NullSink`；颜色按 sink 的 `ColorMode` 配置，只上在 pattern 的 `%^`/`%$` 区间上。
术语见 `GLOSSARY.md`。

## 在自己项目里使用

Ylog 以 C++26 模块发布：`cmake --install` 装的是**模块源码**，由消费方在本地编成 BMI。没有可跨机器分发的二进制包——BMI 与编译器、标准库、是否 `-fno-exceptions` 强绑定，换个机器就得重编。

```sh
cmake --preset gcc16
cmake --install out/build/gcc16 --prefix /your/prefix
```

依赖口径是硬约束。缺任何一条，`find_package` 会带着可直接照抄的修复片段失败，而不是让你去猜链接错误：

| 约束 | 要求 |
| --- | --- |
| CMake | **≥ 4.5**（`import std` 的实验 GUID 只在 4.5 的 toolchain 检测里被识别）|
| 编译器 | **GCC ≥ 16.2**；clang 未实现 P2996 静态反射，暂不支持（[#43](https://github.com/eagle-yw/ylog/issues/43)）|
| `import std` | 消费方顶层工程须自己开启，包配置无法代劳 |

最小工程：

```cmake
cmake_minimum_required(VERSION 4.5)

# import std 的实验 GUID 只能由顶层工程设置
set(CMAKE_EXPERIMENTAL_CXX_IMPORT_STD "0e5b6991-d74f-4b3d-a41c-cf096e0b2508")
set(CMAKE_CXX_MODULE_STD ON)

project(app LANGUAGES CXX)

find_package(Ylog 0.1 CONFIG REQUIRED)

add_executable(app main.cpp)
target_link_libraries(app PRIVATE Ylog::ylog)
```

```cpp
// main.cpp
import std;
import ylog;

int main() {
    // 自由函数作用于默认 logger：Registry 中名为 default 的常驻槽位，
    // 它自带一个 StdoutSink。
    ylog::info({}, "no logger object needed");

    // 自己建 logger 时，sink 集合在创建期一次给定，之后只可逐 sink 改 pattern、级别与取时口径。
    auto logger = ylog::Logger(ylog::LoggerConfig{
        .name = "app",
        .sinks = ylog::make_sinks(ylog::AnySink{ylog::StdoutSink{}, "%v"}),
    });
    logger.info({}, "hello, {}", "ylog");
}
```

```sh
cmake -S . -B build -G Ninja -DCMAKE_PREFIX_PATH=/your/prefix
cmake --build build
```

`Ylog::ylog` 的接口属性里带着 `cxx_std_26`、`-freflection`，以及（若库以无异常构建）`YLOG_NO_EXCEPTIONS` 与 `-fno-exceptions`。**不要自行覆盖这些**：`exceptions_enabled` 在模块编译期定型，改了会与 BMI 口径不一致。

只在本仓库内开发时仍可直接 `add_subdirectory`；`Ylog::ylog` 与裸名 `ylog` 指向同一目标。各能力的可运行示例见 `example/`——每项能力一个编译单元，入口清单在 `demo.cppm`。

## 构建要求

工具链版本是硬约束，CI（`.github/workflows/ci.yml`）与本地必须一致：

| 组件 | 版本 | 原因 |
| --- | --- | --- |
| CMake | **4.5+** | `import std` 的实验 GUID 只在 4.5 的 toolchain 检测里被识别，4.4 及以下 configure 直接失败 |
| GCC | **16.2+** | `import std`、静态反射（`-freflection`）、`std::format`；16.0.1 读取聚合模块 BMI 会报 `Bad file data` |
| Ninja | 任意近期版本 | 生成器 |
| clang-format | **23.1.x** | 换行与对齐决策跨小版本会变，版本漂移会让 CI 与本地报不同结果 |

CI 的所有作业都跑在 `archlinux:latest` 容器里，工具链直接来自 Arch 仓库，
与本地 Arch 环境同源。Ubuntu 不作为基础镜像：24.04 的 toolchain PPA 只提供 GCC 16 的
`16-20260315` 快照（16.0.1），它在读取 `export module ylog;` 这类聚合模块的 BMI 时报
`failed to read compiled module: Bad file data`，所有 `import ylog` 的编译单元全部失败。

升级 CMake 时须同步替换 `CMakeLists.txt` 顶部的 `CMAKE_EXPERIMENTAL_CXX_IMPORT_STD` GUID。

## 构建与测试

```sh
cmake --preset gcc16
cmake --build --preset gcc16
ctest --test-dir out/build/gcc16 --output-on-failure
```

无异常变体（产物开关，会以 `-fno-exceptions` 编译 `ylog`）：

```sh
cmake --preset gcc16-noexc
cmake --build --preset gcc16-noexc
ctest --test-dir out/build/gcc16-noexc --output-on-failure
```

异常开启的构建默认还会编一份 `ylog_noexc` 并用同一个自检程序覆盖，
单次 `ctest` 就能同时验证两种模式（`YLOG_BUILD_NOEXC_TESTS=OFF` 可关闭）。

并发契约（队列、回溯的捕获与 dump 等）用 ThreadSanitizer 验证，preset 已带
`-fsanitize=thread -g -O1`：

```sh
cmake --preset gcc16-tsan
cmake --build --preset gcc16-tsan
ctest --test-dir out/build/gcc16-tsan --output-on-failure
```

## 基准测试

`bench/` 是 spdlog 1.17.0 `bench/` 的对应物，默认不构建（`YLOG_BUILD_BENCH=OFF`）。
基准必须在 Release 下跑——`gcc16` preset 是 Debug，数字没有意义，所以单列一个 preset：

```sh
cmake --preset gcc16-bench
cmake --build --preset gcc16-bench --target bench_throughput bench_async bench_latency bench_formatter bench_io bench_profile

./out/build/gcc16-bench/bench/bench_throughput 250000 4
./out/build/gcc16-bench/bench/bench_async 1000000 10 8192 3
./out/build/gcc16-bench/bench/bench_latency full
./out/build/gcc16-bench/bench/bench_formatter all
./out/build/gcc16-bench/bench/bench_io
```

| 程序 | 对应 spdlog | 度量 |
| --- | --- | --- |
| `bench_throughput` | `bench.cpp` | 单/多线程下 null / file / 轮转 / 按日 / 关闭级别的吞吐（条/秒）|
| `bench_latency` | `latency.cpp` | Google Benchmark 量单条日志耗时；`full` 追加文件类与多线程变体 |
| `bench_formatter` | `formatter-bench.cpp` | 单个 pattern flag 与整串 pattern 的格式化耗时 |
| `bench_async` | `async_bench.cpp` | 异步入队吞吐，并校验溢出策略（Block 必须一条不丢）|
| `bench_io` | 无 | 写盘路径分解：`ofstream` / `fwrite` / `write(2)` 原语、`FileSink` 单条写、`Logger` 端到端（`%v` 与默认 pattern 对照）|

Google Benchmark 优先取系统包，缺失时由 FetchContent 拉 v1.9.1。两处刻意差异：
ylog 没有编译期关闭的宏，该场景缺省（回溯有开启态场景，关闭态就是 `null_sink_st`：
它只多一次标志读，两行同量级即「关闭时无可观测开销」）；组件的 sink 集合在创建期定型，
基准因此把待测 sink 直接传进 `LoggerConfig` / `AsyncLoggerConfig`，不存在「先装一个
默认 sink 再换掉」这一步。日志文件落在**当前工作目录**的 `bench_logs/`。

所有场景统一 pattern `"%v"`，行与行相减才是 sink 成本（`bench_io` 里另有默认
pattern 的对照行，差值即格式化成本）。历史上 `bench_throughput` / `bench_latency`
的 null 行用 `%v`、文件行用默认 pattern，两行不可比，会把时间戳格式化的成本
记到写盘账上。

### 火焰图

`bench_profile` 在进程内用 `SIGPROF` + `backtrace` 采样异步日志路径，产出
FlameGraph 的折叠栈；`flamegraph.py` 用标准库把它渲染成自包含 SVG。它不依赖
`perf` 或 `CAP_PERFMON`——受限容器里 `perf event` 常被内核拒绝，这个方案只需
普通用户权限。

两种采样时钟：

- **CPU**（默认）：`ITIMER_PROF` 按进程 CPU 时间计时。精度是 `1/CLK_TCK`（常见
  10ms），信号可能投递给任意未阻塞线程，阻塞帧与线程占比是近似值。回答「CPU 花在哪」。
  图的标题会标注「进程级近似」，`main` / `thread <tid>` 根下混有阻塞与系统调用开销，
  不要当作精确的每线程 CPU 归属引用。
- **墙钟**（`--wall`）：给每个线程各建一个 `CLOCK_MONOTONIC` 定时器
  （1ms，`SIGEV_THREAD_ID` 定向投递），线程被独立采样，阻塞在 `pthread_cond_wait`
  等处的墙钟时间会直接出现。回答「时间花在哪」。启动后新建的线程约 100ms 内由
  扫描线程补上（扫描线程自身不采样），短命线程可能整段错过。

每个样本都带线程根（`main` / `thread <tid>`），火焰图最底层就是线程拆分：CPU
模式按近似 CPU 样本，墙钟模式按真实墙钟样本。默认负载 2000 万条，墙钟模式约
产出 2–3 万个样本，约 2000 样本/秒；长时间采样需要调大 `--capacity`（默认
65536，缓冲满时会在 stderr 明确告警，不再静默丢弃）。

产出的 SVG 在浏览器里打开是可交互的：悬停显示完整函数名与自身/子树耗时，
点击帧下钻缩放，搜索框高亮匹配并用回车定位到最近公共祖先；「返回上级」「重置」
控制视图。纵向按标准火焰图排布——根（外层入口，调用少）贴底，越往里越热的帧越靠上。
图下方的 **Top 自身耗时（flat）** 表格按自身样本排序，直接给出热点函数；顶部有
百分比坐标与网格。以 `<img>` 嵌入或不执行脚本时，退化为静态火焰图（标签按帧宽截断）。

未知地址交给系统 `addr2line` 解析（缺失时保留 `[模块 + 偏移]`）。有独立调试文件时
会按 build-id 自动使用，优先 `/usr/lib/debug/.build-id/`，其次用户缓存
`~/.cache/ylog-flamegraph/debug/<build-id>.debug`；此时中间帧也能直接实名，不再需要
近似。没有调试信息时，只有落在符号 size 区间内、或落在叶子帧且紧邻符号起点的地址
才给实名，后者加 `~` 前缀表示近似，中间帧保留偏移，避免把线程入口误标成别的函数。
缺调试文件时可加 `--fetch-debug`，按 `DEBUGINFOD_URLS`（Arch 默认
`https://debuginfod.archlinux.org`）拉取到用户缓存，无需 root。
`--no-resolve` 可关闭解析，`--palette hot` 切换暖色。

```sh
# 可选 ctest 条目（label=profile）一步到位，CPU 与墙钟各出一张图：
ctest --test-dir out/build/gcc16-bench -L profile --output-on-failure
# → bench/flamegraph/flamegraph.svg        (CPU)
# → bench/flamegraph/flamegraph-wall.svg   (墙钟)

# 或手动跑指定负载与模式（长跑时用 --capacity 调大采样缓冲）：
./out/build/gcc16-bench/bench/bench_profile /tmp/cpu.folded 20000000
./out/build/gcc16-bench/bench/bench_profile /tmp/wall.folded 20000000 --wall --capacity 200000
python3 bench/flamegraph.py /tmp/wall.folded /tmp/wall.svg \
    --binary out/build/gcc16-bench/bench/bench_profile \
    --title "Ylog 墙钟耗时分布" --metric 墙钟样本 --width 1800
```

常规功能测试用 `ctest -LE profile` 跳过这两条采样。采样只覆盖用户态栈，帧名来自
动态符号表（链接时 `-rdynamic`）；`-O3` 下小函数多已内联，火焰图会把它们归并到
外层调用，这是采样剖析的固有口径，不是漏采。

CPU 模式的阻塞帧与线程占比是近似值（进程级时钟 + 任意线程投递）；要看真实的等待
时间用墙钟模式。需要精确的 off-CPU / 内核栈归因时，在允许 `perf_event` 的环境用
`perf record -g` 或 `perf sched` 对照。

本机 `ctest` 跑在工具沙箱里，会预加载 `sbox.so`：约 3% 的样本以及 `__fxstat64` /
`syscall` 帧来自 shim。对外引用数字时请在沙箱外裸机重跑；本次裸机对照中 sbox 帧
归零，`pthread_mutex_lock` 与等待占比与沙箱基本一致（wall 等待 16.8% → 20.8%，
mutex 28.7% → 27.6%），说明主要热点不是 shim 造成的。

## 覆盖率

插桩构建单独一棵树（`gcc16-cov`），只统计 `src/`：

```sh
cmake --preset gcc16-cov
cmake --build --preset gcc16-cov
ctest --test-dir out/build/gcc16-cov --output-on-failure
gcovr --root . --filter 'src/' \
  --gcov-ignore-parse-errors negative_hits.warn \
  --gcov-ignore-errors no_working_dir_found \
  --print-summary out/build/gcc16-cov
```

`gcovr` 不在 Arch 基础包里：`pacman -S gcovr`。CI 的 `coverage` job 跑同一套命令，
行覆盖率低于 **85%** 时失败（当前 87.1%，以 CI 为准：本机会跳过一条无法定位工作目录的
example 记录，本地读数因此略高）。

三个口径要注意：

- **必须合并全部 TU 的计数**——C++ 模块的函数体在导入方 TU 里 codegen，逐 `.gcno` 读会把
  `formatter.cppm` 读成「2 行」。
- 无异常变体不参与统计，否则同一份源码的两份计数会混在一起。
- 上面两个 gcovr 容错开关不能省：GCC 16 在模块 TU 上会写出负计数、以及无法定位工作目录的
  `.gcov.json.gz`（[PR68080](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=68080)），不加就
  整批中止、一行报告都不出。前者降级为告警，后者只跳过那一条记录。

分支覆盖率不设门槛，原因见 `ci.yml` 里的注释。

## 格式与静态检查

```sh
# Arch：clang-format 随 clang 包
sudo pacman -S clang
clang-format -i $(find src example test bench -type f \( -name '*.cppm' -o -name '*.cpp' \))
```

非 Arch 环境用 `python3 -m pip install clang-format==23.1.5`，须与 CI 的小版本一致。

`clang-tidy` 目前跑不起来，也不在 CI 里：clang 23 尚未实现 P2996 静态反射
（`^^T` / `std::meta::*`），`src/message.cppm` 无法解析，而其余编译单元都要拿它的
BMI。配置留在 `.clang-tidy`，等 clang 支持反射后恢复。

clang 侧的缺口（clang-tidy、Clang 构建矩阵）是**主动暂缓**，不是遗漏：
本仓库优先试最新语言特性，不为下游工具链退化实现。解除条件与解锁后的动作记在
[#43](https://github.com/eagle-yw/ylog/issues/43)，clang 落地 P2996 后按那张清单回来处理。
