// 稳态零分配回归（specs/async-hotpath-memory-wake.md NFR-1 / ADR-0015）。
//
// 替换全局 operator new 计数：预热后写入固定长度消息，生产者与工作线程都不应再
// 分配。用自定义 sink 的原子计数等待投递完成，避免 flush() 自身的屏障节点分配
// 混进统计窗口。
//
// 这不是性能基准，只验证「文本缓冲在 staging / 槽位 / 批次之间互换」没有退回
// 每条消息一次分配。

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <new>

import std;
import ylog;

namespace {

std::atomic<std::size_t> allocations{0};
// 记录大块释放，用来确认超过保留上限的文本缓冲真的被收缩（ADR-0015）。
std::atomic<std::size_t> large_frees{0};

auto count_allocation() -> void { allocations.fetch_add(1, std::memory_order_relaxed); }

}  // namespace

// 全局替换：只计数，不改变分配语义。
void* operator new(std::size_t size) {
    count_allocation();
    if (void* pointer = std::malloc(size)) {
        return pointer;
    }
    throw std::bad_alloc{};
}

void* operator new[](std::size_t size) { return ::operator new(size); }

void* operator new(std::size_t size, std::align_val_t alignment) {
    count_allocation();
    // aligned_alloc 要求 size 是 alignment 的整数倍，否则允许返回 nullptr。
    auto align = static_cast<std::size_t>(alignment);
    auto rounded = (size + align - 1) / align * align;
    if (void* pointer = std::aligned_alloc(align, rounded)) {
        return pointer;
    }
    throw std::bad_alloc{};
}

void* operator new[](std::size_t size, std::align_val_t alignment) {
    return ::operator new(size, alignment);
}

void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t size) noexcept {
    if (size > 8192) {
        large_frees.fetch_add(1, std::memory_order_relaxed);
    }
    std::free(pointer);
}
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::align_val_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::align_val_t) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t, std::align_val_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t, std::align_val_t) noexcept {
    std::free(pointer);
}

namespace {

constexpr auto queue_capacity = std::size_t{8192};
constexpr auto messages = std::size_t{20'000};
constexpr auto payload = 123456;  // 固定位数，避免长度变化触发一次扩容

// 只记投递条数；write 接收整行，flush 是空操作。
//
// 另外提供一个可重臂的一次性闸门：把工作线程卡在某次 write 上，生产者因此可以把
// 环形队列填满；放行后队列会按 max_batch 上限出批，于是每个批次条目都被触碰过。
// 状态放在共享对象里，调用方才能重新上膛。
struct CountingSink {
    struct State {
        std::atomic<std::size_t> delivered{0};
        std::atomic<bool> gate_pending{false};
        std::binary_semaphore entered{0};
        std::binary_semaphore release{0};
    };

    std::shared_ptr<State> state;

    auto write(std::string_view) -> void {
        if (state->gate_pending.exchange(false, std::memory_order_relaxed)) {
            state->entered.release();
            state->release.acquire();
        }
        state->delivered.fetch_add(1, std::memory_order_relaxed);
    }
    auto flush() -> void {}
};

// 有界等待：丢消息或唤醒丢失时失败，而不是把测试挂死。
auto wait_delivered(std::atomic<std::size_t>& delivered, std::size_t target) -> bool {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (delivered.load(std::memory_order_relaxed) < target) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        std::this_thread::yield();
    }
    return true;
}

}  // namespace

int main() {
    auto state = std::make_shared<CountingSink::State>();
    auto logger = ylog::AsyncLogger(ylog::AsyncLoggerConfig{
        .name = "noalloc",
        .queue_capacity = queue_capacity,
        .sinks = ylog::make_sinks(ylog::AnySink{CountingSink{state}, "%v"}),
    });

    // 预热分两步，长消息收缩之后要再来一遍：
    // 1) 卡住工作线程把环填满，放行后的排空会按 max_batch 上限出批，保证每个批次
    //    条目都被触碰过——缓冲在 staging / 槽位 / 批次之间互换，每新增一个参与者就
    //    要新增一份容量，这一份容量必须在预热里付掉；
    // 2) 再跑一轮常规流量，把互换漂出来的零容量缓冲填实。
    // 少了 1) 时，某个批次条目首次被触碰取决于当时的批次深度（时序相关），那次扩容
    // 会落进测量窗口，表现为约四成概率误报「稳态出现堆分配」。
    auto warm_up = [&]() -> bool {
        state->gate_pending.store(true, std::memory_order_relaxed);
        for (auto index = std::size_t{0}; index < queue_capacity; ++index) {
            logger.info({}, "Hello logger: msg number {}", payload);
        }
        if (!state->entered.try_acquire_for(std::chrono::seconds{10})) {
            std::fprintf(stderr, "预热超时：工作线程没有进入 write\n");
            // 工作线程可能刚好在超时后进入 write：不释放闸门，stop() 会 join 一个
            // 永久阻塞在 release.acquire() 的线程，失败退化成 ctest 超时。
            state->release.release();
            return false;
        }
        state->release.release();
        for (auto index = std::size_t{0}; index < messages; ++index) {
            logger.info({}, "Hello logger: msg number {}", payload);
        }
        logger.flush();
        return true;
    };

    // 统计一个测量窗口：清空计数，写一轮消息，等工作线程投递完再读。
    // 结果用 SIZE_MAX 表示投递超时（丢消息或唤醒丢失）。
    auto measure = [&]() -> std::size_t {
        state->delivered.store(0, std::memory_order_relaxed);
        allocations.store(0, std::memory_order_relaxed);
        for (auto index = std::size_t{0}; index < messages; ++index) {
            logger.info({}, "Hello logger: msg number {}", payload);
        }
        if (!wait_delivered(state->delivered, messages)) {
            return std::numeric_limits<std::size_t>::max();
        }
        return allocations.load(std::memory_order_relaxed);
    };

    auto check = [&](const char* phase) -> bool {
        auto observed = measure();
        if (observed == std::numeric_limits<std::size_t>::max()) {
            std::fprintf(stderr, "%s：投递超时（丢消息或唤醒丢失）\n", phase);
            return false;
        }
        if (observed != 0) {
            std::fprintf(stderr, "%s：出现堆分配 %zu 次 / %zu 条消息\n", phase, observed, messages);
            return false;
        }
        return true;
    };

    if (!warm_up() || !check("稳态")) {
        logger.stop();
        return 1;
    }

    // 长消息：超过 512 B 的缓冲应在投递后收缩，随后的小消息仍保持零分配。
    auto large = std::string(64 * 1024, 'L');
    large_frees.store(0, std::memory_order_relaxed);
    state->delivered.store(0, std::memory_order_relaxed);
    logger.info({}, "{}", large);
    if (!wait_delivered(state->delivered, 1)) {
        std::fprintf(stderr, "长消息投递超时\n");
        logger.stop();
        return 1;
    }
    // shrink_if_large 在 sink.write 返回之后才执行，而 delivered 在 write 末尾就递增：
    // 直接读 large_frees 会与工作线程的收缩竞争，必须给一个有界等待窗口。
    auto free_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (large_frees.load(std::memory_order_relaxed) == 0 &&
           std::chrono::steady_clock::now() < free_deadline) {
        std::this_thread::yield();
    }
    if (large_frees.load(std::memory_order_relaxed) == 0) {
        std::fprintf(stderr, "超过保留上限的文本缓冲没有被收缩\n");
        logger.stop();
        return 1;
    }

    if (!warm_up() || !check("长消息之后")) {
        logger.stop();
        return 1;
    }

    logger.stop();
    std::printf("稳态零分配：%zu 条消息（含长消息收缩路径）\n", messages);
    return 0;
}
