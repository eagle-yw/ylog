export module ylog:registry;

import std;
import :level;
import :formatter;
import :sink;
import :sink.stdout;
import :logger;
import :async;
import :detail.errors;

namespace ylog {

// 全局 logger 注册表。同步 Logger 与异步 AsyncLogger 共用一个命名空间。
//
// 命名规则：
// - 一个名字只能属于一个组件；
// - create() / create_async() 对已占用的名字一律抛（含保留名 default）；
// - default 只能经 default_logger() 获得；
// - get() / get_async() 按类型查找，名字属于另一类时返回空句柄；
// - default 是保留名：从进程开始就属于同步 Logger，与槽位是否已经懒创建无关，
//   create_async("default", …) 无条件抛（见 private 的 DefaultSlot）。
//
// sink 集合在创建期定型：create 收完整的 LoggerConfig，之后只可逐 sink
// 改 pattern。集合为空合法，语义是丢弃。
//
// 所有权：表项由 shared_ptr 持有，create / get 交出共享句柄。drop()/drop_all()
// 只摘除表项；没有其它句柄时析构（含异步排空）发生在 drop() 返回之前，仍有句柄时
// 推迟到最后一个句柄释放。句柄本身因此自带有效期，不存在「裸指针被 drop 悬垂」。
//
// 并发契约：创建/摘除/配置属配置期操作；flush_all() 先取快照再逐个 flush，避免持锁
// 等待异步组件的屏障。
//
// 默认 logger 的保留名：保留在创建之前就生效，槽位本身懒创建——首次 default_logger()
// 才构造，初始 Sink Set 恰好一个 StdoutSink；槽位常驻，不可摘除。这三件事由 private
// 的 DefaultSlot 独家持有，create / create_async / drop / drop_all 都经它判定，
// 不各自写一份字符串比较。
export inline constexpr std::string_view default_logger_name = "default";

export class Registry {
public:
    static auto instance() -> Registry& {
        static Registry registry;
        return registry;
    }

    // 可构造的值：测试用局部 Registry 获得未受全局状态污染的命名表，
    // 时序用例因此不必再单独起一个进程。instance() 与自由函数仍使用全局实例。
    Registry() = default;

    // 创建并注册同步 logger。名字已存在（含保留名 default）时抛。
    auto create(LoggerConfig config) -> std::shared_ptr<Logger> {
        if (DefaultSlot::is_reserved(config.name)) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                std::format("{} 是保留名，只能经 Registry::default_logger() 获得", config.name));
        }
        std::lock_guard lock(mutex_);
        auto name = config.name;
        if (entries_.contains(name)) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                std::format("logger 名称已被占用: {}", name));
        }
        // 先构造再插入：构造失败（如 formatter 分配）时不留下空槽位，与异步创建同一提交顺序。
        auto created = std::make_shared<Logger>(std::move(config));
        entries_.try_emplace(std::move(name)).first->second.synchronous = created;
        return created;
    }

    // 默认 logger：保留名的唯一创建路径，初始 sink 集合就是一个 StdoutSink。
    // 懒创建与常驻都由 DefaultSlot 独家定义。返回引用而不是句柄：槽位常驻且不可摘除，
    // 引用永不悬垂，热路径也不必为每次取用做一次引用计数。
    auto default_logger() -> Logger& {
        std::lock_guard lock(mutex_);
        return DefaultSlot::obtain(entries_);
    }

    // 创建异步组件。保留名 default 与任何已占用的名字都拒绝。
    auto create_async(std::string name, AsyncLoggerConfig config) -> std::shared_ptr<AsyncLogger> {
        // 保留名必须在查表之前拒绝：槽位尚未懒创建时 entries_ 里没有 default，只查
        // 「名字是否已占用」会放行；此后 drop("default") 恒 false、drop_all() 跳过它，
        // 这个异步组件就再也摘不掉、排不空。
        if (DefaultSlot::is_reserved(name)) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                "default 是保留名，只能作为同步 logger 经 default_logger() 获得");
        }
        std::lock_guard lock(mutex_);
        if (entries_.contains(name)) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                std::format("logger 名称已被占用: {}", name));
        }
        config.name = name;
        // 先构造再插入：构造失败时不留下空槽位。
        auto created = std::make_shared<AsyncLogger>(std::move(config));
        entries_.try_emplace(name).first->second.asynchronous = created;
        return created;
    }

    // 按名称查找同步 logger，不存在或名字属于异步组件时返回空句柄。
    // 表带透明哈希，name 直接参与查找，不为一次查表临时构造 std::string。
    auto get(std::string_view name) -> std::shared_ptr<Logger> {
        std::lock_guard lock(mutex_);
        auto it = entries_.find(name);
        return it != entries_.end() ? it->second.synchronous : nullptr;
    }

    // 按名称查找异步组件，不存在或名字属于同步 logger 时返回空句柄。
    auto get_async(std::string_view name) -> std::shared_ptr<AsyncLogger> {
        std::lock_guard lock(mutex_);
        auto it = entries_.find(name);
        return it != entries_.end() ? it->second.asynchronous : nullptr;
    }

    auto contains(std::string_view name) -> bool {
        std::lock_guard lock(mutex_);
        return entries_.contains(name);
    }

    // 摘除并销毁：同步 logger 直接释放，异步组件在最后一个句柄释放后完成排空。
    // 没有任何外部句柄时，析构（含排空）发生在 drop() 返回之前。
    // default 是常驻槽位——default_logger() 缓存了它的引用，摘除会让引用悬垂。
    [[nodiscard("返回值表示是否真的摘除；忽略它会掩盖「名字不存在」或「名字是保留名」")]]
    auto drop(std::string_view name) -> bool {
        if (DefaultSlot::is_reserved(name)) {
            return false;
        }
        auto removed = Entry{};
        {
            std::lock_guard lock(mutex_);
            auto it = entries_.find(name);
            if (it == entries_.end()) {
                return false;
            }
            removed = std::move(it->second);
            entries_.erase(it);
        }
        return true;  // removed 在此释放对条目的引用，析构因此不持注册表锁
    }

    // 摘除其余全部条目，default 除外（它同样不可摘除，理由见 drop）。
    auto drop_all() -> void {
        auto removed = Table{};
        {
            std::lock_guard lock(mutex_);
            auto it = entries_.begin();
            while (it != entries_.end()) {
                if (DefaultSlot::is_reserved(it->first)) {
                    ++it;
                    continue;
                }
                removed.insert(entries_.extract(it++));
            }
        }
        // 局部表在此析构：异步组件逐个排空，期间不持注册表锁。
    }

    // 作用于已存在的条目，不触发 default 槽位的懒创建：没人用过默认 logger 时，这里
    // 不会替它建出来，创建时的级别仍由构造配置决定。
    auto set_level(Level level) -> void {
        std::lock_guard lock(mutex_);
        for (auto& [name, entry] : entries_) {
            entry.apply_level(level);
        }
    }

    // 按名称设置级别，作用于同步或异步组件；名称不存在返回 false。与上一个重载一样
    // 不触发懒创建——保留名已属于同步 Logger，但条目要等 default_logger() 才存在。
    [[nodiscard("返回值表示名称是否存在；忽略它会掩盖拼错的 logger 名")]]
    auto set_level(std::string_view name, Level level) -> bool {
        std::lock_guard lock(mutex_);
        auto it = entries_.find(name);
        if (it == entries_.end()) {
            return false;
        }
        it->second.apply_level(level);
        return true;
    }

    auto flush_all() -> void {
        // 快照持有共享句柄：即使并发 drop，flush 期间对象仍然存活。
        auto loggers = std::vector<std::shared_ptr<Logger>>{};
        auto async_loggers = std::vector<std::shared_ptr<AsyncLogger>>{};
        {
            std::lock_guard lock(mutex_);
            loggers.reserve(entries_.size());
            async_loggers.reserve(entries_.size());
            for (auto& [name, entry] : entries_) {
                if (entry.synchronous) {
                    loggers.push_back(entry.synchronous);
                } else {
                    async_loggers.push_back(entry.asynchronous);
                }
            }
        }
        for (const auto& logger : loggers) {
            logger->flush();
        }
        for (const auto& logger : async_loggers) {
            logger->flush();
        }
    }

    Registry(const Registry&) = delete ("注册表持有全局唯一命名表，不可拷贝");
    auto operator=(const Registry&)
        -> Registry& = delete ("注册表持有全局唯一命名表，不可拷贝赋值");

private:
    // 一个名字对应一个条目，二者恰有一个非空。句柄由表项共享持有。
    struct Entry {
        std::shared_ptr<Logger> synchronous;
        std::shared_ptr<AsyncLogger> asynchronous;

        auto occupied() const -> bool { return synchronous || asynchronous; }

        auto apply_level(Level level) -> void {
            if (synchronous) {
                synchronous->set_level(level);
            } else if (asynchronous) {
                asynchronous->set_level(level);
            }
        }
    };

    // 名字键的透明哈希：查找直接吃 string_view（异构查找），insert / try_emplace 仍用
    // std::string——键要存进表里，本来就少不了一次构造；查找路径则不必为看一眼表分配。
    struct name_hash {
        using is_transparent = void;
        auto operator()(std::string_view text) const noexcept -> std::size_t {
            return std::hash<std::string_view>{}(text);
        }
    };

    using Table = std::unordered_map<std::string, Entry, name_hash, std::equal_to<>>;

    // default 槽位的唯一策略：保留名 + 懒创建 + 常驻，三件事同源。
    // 删掉本类型会让不变量重新散落回创建（create / create_async）与摘除
    // （drop / drop_all）两条路径——这正是它存在的理由。
    struct DefaultSlot {
        // 保留名判定：名字从进程开始就属于同步 Logger，与槽位是否已经构造无关。
        static auto is_reserved(std::string_view name) -> bool {
            return name == default_logger_name;
        }

        // 懒创建：调用方持锁。已存在则返回既有实例；不存在则定型 sink 集合
        // 后插入，不预占空条目。
        static auto obtain(Table& entries) -> Logger& {
            auto it = entries.find(default_logger_name);
            if (it != entries.end()) {
                // 正常路径不可达：create_async 用 is_reserved() 无条件拒绝保留名，槽位只能
                // 由本函数以同步 Logger 填充。保留这条分支，让绕过策略的改动立刻响亮失败，
                // 而不是静默返回空指针。
                if (!it->second.synchronous) {
                    ylog::detail::errors::fail_config<std::invalid_argument>(
                        "default 槽位被非同步组件占用：保留名只能经 Registry::default_logger() "
                        "创建");
                }
                return *it->second.synchronous;
            }
            auto created = std::make_shared<Logger>(
                LoggerConfig{.name = std::string(default_logger_name),
                             .sinks = make_sinks(AnySink{StdoutSink{}, default_pattern})});
            auto& reference = *created;
            entries.try_emplace(std::string(default_logger_name)).first->second.synchronous =
                created;
            return reference;
        }
    };

private:
    Table entries_;
    mutable std::mutex mutex_;
};

}  // namespace ylog
