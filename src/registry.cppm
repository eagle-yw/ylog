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
// - create() / create_async() / adopt() 对已占用的名字一律抛（含保留名 default）；
// - default 只能经 default_logger() 获得，或由调用方经 replace_default_logger() 替换；
// - get() / get_async() 按类型查找，名字属于另一类时返回空句柄；
// - default 是保留名：从进程开始就属于同步 Logger，与槽位是否已经懒创建无关，
//   create / create_async / adopt 带这个名字一律抛（见 private 的 DefaultSlot）。
//
// sink 集合在创建期定型：create 收完整的 LoggerConfig，之后只可逐 sink
// 改 pattern 与级别。集合为空合法，语义是丢弃。
//
// 所有权：表项由 shared_ptr 持有，create / get 交出共享句柄，adopt() 接管的正是调用方
// 手里那份句柄（同一个对象，不复制也不改写）。drop()/drop_all()
// 只回答「表项是否被摘除」，不承诺「对象已析构」——析构与异步排空归最后一个句柄：
// 没有其它句柄时它们发生在 drop() 返回之前，仍有句柄时推迟到那次释放。
// 句柄本身因此自带有效期，不存在「裸指针被 drop 悬垂」。
//
// 控制面：set_level / flush_all / set_pattern 各走一圈 detail::logger_control，
// 两种组件在创建期各绑定一次，Registry 不再为每种操作手写 if/else 与两份列表。
//
// 并发契约：创建/摘除/配置属配置期操作；flush_all() 先取快照再逐个 flush，避免持锁
// 等待异步组件的屏障。
//
// 默认 logger 的保留名：保留在创建之前就生效，槽位本身懒创建——首次 default_logger()
// 才构造，初始 Sink Set 恰好一个 StdoutSink；槽位常驻，不可摘除。这三件事由 private
// 的 DefaultSlot 独家持有，create / create_async / drop / drop_all 都经它判定，
// 不各自写一份字符串比较。
//
// 槽位可替换：replace_default_logger() 把调用方交出的句柄装进槽位，旧句柄原样交回。
// 热路径不为此取锁——槽位当前对象的裸指针缓存在 default_current_ 里，替换时原子更新。
// 引用契约因此改写为：旧对象由调用方持有，替换既不销毁也不改写它，所以替换之前取到的
// 引用在调用方握着旧句柄期间仍然有效。
export inline constexpr std::string_view default_logger_name = "default";

namespace detail {

// 控制面的一条接缝：level / flush / pattern 各一个函数指针，创建期绑定一次。
// 两种组件各实现一次，Registry 因此不再为每种操作写 if/else 与两份列表；
// 第三种组件只需要一个新的绑定函数，不需要改 Registry。
//
// owner_ 用 shared_ptr<void> 保活：flush_all 的快照因此可以离开注册表锁，
// 并发 drop 也不会让已快照的对象在 flush 期间被析构。
class logger_control {
public:
    logger_control() = default;

    template <typename T>
    static auto of(std::shared_ptr<T> handle) -> logger_control {
        auto control = logger_control{};
        control.owner_ = handle;
        control.set_level_ = [](void* object, Level level) {
            static_cast<T*>(object)->set_level(level);
        };
        control.flush_ = [](void* object) { static_cast<T*>(object)->flush(); };
        control.set_pattern_ = [](void* object, std::string_view pattern) {
            static_cast<T*>(object)->set_pattern(pattern);
        };
        return control;
    }

    auto set_level(Level level) const -> void {
        if (set_level_ != nullptr) {
            set_level_(owner_.get(), level);
        }
    }

    auto flush() const -> void {
        if (flush_ != nullptr) {
            flush_(owner_.get());
        }
    }

    auto set_pattern(std::string_view pattern) const -> void {
        if (set_pattern_ != nullptr) {
            set_pattern_(owner_.get(), pattern);
        }
    }

private:
    using set_level_fn = void (*)(void*, Level);
    using flush_fn = void (*)(void*);
    using set_pattern_fn = void (*)(void*, std::string_view);

    std::shared_ptr<void> owner_;
    set_level_fn set_level_{nullptr};
    flush_fn flush_{nullptr};
    set_pattern_fn set_pattern_{nullptr};
};

}  // namespace detail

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
        DefaultSlot::reject_reserved(
            config.name,
            "只能经 Registry::default_logger() 获得，或用 Registry::replace_default_logger() 替换");
        std::lock_guard lock(mutex_);
        auto name = config.name;
        if (entries_.contains(name)) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                std::format("logger 名称已被占用: {}", name));
        }
        // 先构造再插入：构造失败（如 formatter 分配）时不留下空槽位，与异步创建同一提交顺序。
        auto created = std::make_shared<Logger>(std::move(config));
        entries_.try_emplace(std::move(name), Entry::for_sync(created));
        return created;
    }

    // 接管外部已经构造好的同步 logger：按它自己的名字进表，此后 get(name) 交回同一个对象。
    // 只接受同步 Logger——AsyncLogger 与 Logger 没有共同的可转换基类，异步组件因此在
    // 类型层面就被拒绝，不需要额外的运行期判断。
    // 名字是对象的一部分（日志行里带的就是它），所以不另收一个名字参数——键与输出里的名字
    // 不一致，只会让人以为表里有两个组件。
    //
    // 后置条件与 create 同一条：已占用的名字（含保留名 default）与空句柄一律拒绝，且拒绝时
    // 不留任何改动。接管只增加一个持有者：调用方手里那份句柄、表项与 get 交回的句柄共享
    // 同一个对象，不复制也不改写。
    auto adopt(std::shared_ptr<Logger> logger) -> void {
        if (!logger) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                "adopt 需要一个非空句柄：接管的对象必须已经构造");
        }
        // 名字先复制一份再动句柄：视图指着对象内部，和 std::move(logger) 放进同一个实参表
        // 就依赖了未指定的求值顺序。
        auto name = std::string(logger->name());
        DefaultSlot::reject_reserved(
            name,
            "只能经 Registry::default_logger() 获得，或用 Registry::replace_default_logger() 替换");
        std::lock_guard lock(mutex_);
        if (entries_.contains(name)) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                std::format("logger 名称已被占用: {}", name));
        }
        entries_.try_emplace(std::move(name), Entry::for_sync(std::move(logger)));
    }

    // 默认 logger：保留名的唯一创建路径，初始 sink 集合就是一个 StdoutSink。
    // 懒创建与常驻都由 DefaultSlot 独家定义。返回引用而不是句柄：槽位常驻且不可摘除，
    // 热路径也不必为每次取用做一次引用计数。
    //
    // 快路径读 default_current_，不取锁：这个指针只在槽位创建与替换时写入，读到的
    // 永远是槽位此刻持有的那个对象。替换之前取到的引用同样有效：旧对象由
    // retired_defaults_ 保活到 Registry 析构（见 replace_default_logger）。
    auto default_logger() -> Logger& {
        if (auto* current = default_current_.load(std::memory_order_acquire)) {
            return *current;
        }
        std::lock_guard lock(mutex_);
        auto& obtained = DefaultSlot::obtain(entries_);
        default_current_.store(&obtained, std::memory_order_release);
        return obtained;
    }

    // 替换默认槽位：交出的句柄成为新的默认 logger，旧句柄原样交回。替换不销毁也不改写
    // 旧对象；它同时由 Registry 保活到析构，因此替换前取到的引用不会悬垂，调用方手里的
    // 旧句柄仍可继续使用。槽位尚未懒创建时本函数就是安装，此时没有旧句柄，返回空。
    //
    // 空句柄是调用方违约：槽位必须始终指向一个对象，拒绝时不留下任何改动。
    // 这是配置期操作，与 create 一样抛；日志热路径不经过这里。
    auto replace_default_logger(std::shared_ptr<Logger> logger) -> std::shared_ptr<Logger> {
        if (!logger) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                "replace_default_logger 需要一个非空句柄：槽位必须指向一个对象");
        }
        std::lock_guard lock(mutex_);
        return DefaultSlot::replace(entries_, std::move(logger), default_current_,
                                    retired_defaults_);
    }

    // 创建异步组件。保留名 default 与任何已占用的名字都拒绝。
    auto create_async(std::string name, AsyncLoggerConfig config) -> std::shared_ptr<AsyncLogger> {
        // 保留名必须在查表之前拒绝：槽位尚未懒创建时 entries_ 里没有 default，只查
        // 「名字是否已占用」会放行；此后 drop("default") 恒 false、drop_all() 跳过它，
        // 这个异步组件就再也摘不掉、排不空。
        DefaultSlot::reject_reserved(name, "只能作为同步 logger 经 default_logger() 获得");
        std::lock_guard lock(mutex_);
        if (entries_.contains(name)) {
            ylog::detail::errors::fail_config<std::invalid_argument>(
                std::format("logger 名称已被占用: {}", name));
        }
        config.name = name;
        // 先构造再插入：构造失败时不留下空槽位。
        auto created = std::make_shared<AsyncLogger>(std::move(config));
        entries_.try_emplace(name, Entry::for_async(created));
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

    // 摘除表项。后置条件只有一条：返回 true 表示这个条目不再在表里。
    // 析构与异步排空归最后一个句柄——本函数只交出表项那一份 shared_ptr，
    // 外部还有句柄时它只是少了一个持有者，排空因此推迟到那次释放。
    // default 是常驻槽位：default_logger() 交出它的引用，摘除会让引用悬垂。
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
        return true;  // removed 在此释放表项那一份引用；析构因此不持注册表锁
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
        // 局部表在此析构：期间不持注册表锁。注意这只释放表项那一份引用——
        // 调用方仍持有句柄的条目不会在这里析构，也不会在这里排空；
        // 那一次（最后一个句柄释放时）才是它停机的地方。
    }

    // 作用于已存在的条目，不触发 default 槽位的懒创建：没人用过默认 logger 时，这里
    // 不会替它建出来，创建时的级别仍由构造配置决定。
    auto set_level(Level level) -> void {
        std::lock_guard lock(mutex_);
        for (auto& [name, entry] : entries_) {
            entry.control.set_level(level);
        }
    }

    // 为所有已存在的组件设置 pattern（扇出）。与控制面其它操作同口径：
    // 只作用于表里已有的条目，不触发 default 槽位的懒创建。
    auto set_pattern(std::string_view pattern) -> void {
        std::lock_guard lock(mutex_);
        for (auto& [name, entry] : entries_) {
            entry.control.set_pattern(pattern);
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
        it->second.control.set_level(level);
        return true;
    }

    auto flush_all() -> void {
        // 快照持有控制句柄（含 owner 的 shared_ptr）：即使并发 drop，flush 期间对象
        // 仍然存活。两种组件共用一个循环——「谁需要哪种 flush」不再需要分支。
        auto controls = std::vector<detail::logger_control>{};
        {
            std::lock_guard lock(mutex_);
            controls.reserve(entries_.size());
            for (auto& [name, entry] : entries_) {
                controls.push_back(entry.control);
            }
        }
        for (const auto& control : controls) {
            control.flush();
        }
    }

    Registry(const Registry&) = delete ("注册表持有全局唯一命名表，不可拷贝");
    auto operator=(const Registry&)
        -> Registry& = delete ("注册表持有全局唯一命名表，不可拷贝赋值");

private:
    // 一个名字对应一个条目：typed 句柄回答 get / get_async 的类型问题，
    // 控制句柄回答 set_level / flush_all / set_pattern。两者由同一次创建绑定。
    struct Entry {
        std::shared_ptr<Logger> synchronous;
        std::shared_ptr<AsyncLogger> asynchronous;
        detail::logger_control control;

        static auto for_sync(std::shared_ptr<Logger> handle) -> Entry {
            auto entry = Entry{};
            entry.control = detail::logger_control::of(handle);
            entry.synchronous = std::move(handle);
            return entry;
        }

        static auto for_async(std::shared_ptr<AsyncLogger> handle) -> Entry {
            auto entry = Entry{};
            entry.control = detail::logger_control::of(handle);
            entry.asynchronous = std::move(handle);
            return entry;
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

    // default 槽位的唯一策略：保留名 + 懒创建 + 常驻 + 可替换，四件事同源。
    // 删掉本类型会让不变量重新散落回创建（create / create_async）、摘除
    // （drop / drop_all）与替换三条路径——这正是它存在的理由。
    struct DefaultSlot {
        // 保留名判定：名字从进程开始就属于同步 Logger，与槽位是否已经构造无关。
        static auto is_reserved(std::string_view name) -> bool {
            return name == default_logger_name;
        }

        // 三条入口（create / adopt / create_async）共用的拒绝分支：只换 hint，
        // 前缀与异常类型唯一一份，避免三处各写一遍而逐渐漂移。
        static auto reject_reserved(std::string_view name, std::string_view hint) -> void {
            if (is_reserved(name)) {
                ylog::detail::errors::fail_config<std::invalid_argument>(
                    std::format("{} 是保留名，{}", name, hint));
            }
        }

        // 懒创建：调用方持锁。已存在则返回既有实例；不存在则定型 sink 集合
        // 后插入，不预占空条目。
        static auto obtain(Table& entries) -> Logger& {
            auto it = entries.find(default_logger_name);
            if (it != entries.end()) {
                // 正常路径不可达：create_async 用 is_reserved() 无条件拒绝保留名，
                // 槽位只能由本函数或 replace() 以同步 Logger 填充。保留这条分支，让绕过
                // 策略的改动立刻响亮失败，而不是静默返回空指针。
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
            entries.try_emplace(std::string(default_logger_name), Entry::for_sync(created));
            return reference;
        }

        // 替换：调用方持锁。旧句柄交回，新句柄装进槽位，热路径指针随之原子更新。
        // 槽位为空时等价于安装，旧句柄为空。控制句柄随 Entry 一起重绑，set_level /
        // set_pattern / flush_all 因此立刻作用于新对象。
        static auto replace(Table& entries,
                            std::shared_ptr<Logger> logger,
                            std::atomic<Logger*>& current,
                            std::vector<std::shared_ptr<Logger>>& retired)
            -> std::shared_ptr<Logger> {
            auto previous = std::shared_ptr<Logger>{};
            auto it = entries.find(default_logger_name);
            if (it != entries.end()) {
                previous = std::move(it->second.synchronous);
                it->second = Entry::for_sync(std::move(logger));
            } else {
                it = entries
                         .try_emplace(std::string(default_logger_name),
                                      Entry::for_sync(std::move(logger)))
                         .first;
            }
            // 旧对象在这里只交出、不销毁：热路径可能已经取到指向它的裸指针，
            // 由 Registry 保活到进程结束，替换前取得的引用因此永不悬垂。
            if (previous) {
                retired.push_back(previous);
            }
            current.store(it->second.synchronous.get(), std::memory_order_release);
            return previous;
        }
    };

private:
    Table entries_;
    // 热路径的当前默认对象：所有权仍在 entries_ 里，这里只是一份指针缓存。
    // 只在槽位创建与替换时写，读侧无锁。
    std::atomic<Logger*> default_current_{nullptr};
    // 被替换下来的默认 logger：热路径可能仍持有指向它们的裸指针，因此保活到 Registry
    // 析构。替换是配置期低频操作，累积量可忽略；重复替换同一句柄只会多一份引用计数。
    std::vector<std::shared_ptr<Logger>> retired_defaults_;
    mutable std::mutex mutex_;
};

}  // namespace ylog
