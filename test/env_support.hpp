// 环境变量的设值与恢复：config_test 与 noexc_test 共用同一份平台分支。
//
// 普通头文件而不是模块：noexc_test 以 -fno-exceptions 编译，test_support 模块里有抛异常
// 的夹具，两边无法共用同一个 BMI；环境变量这点平台差异不值得再开一个模块。
#pragma once

#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>

namespace test_env {

inline auto set(std::string_view name, std::string_view value) -> void {
    auto key = std::string(name);
    auto text = std::string(value);
#if defined(_WIN32)
    _putenv_s(key.c_str(), text.c_str());
#else
    ::setenv(key.c_str(), text.c_str(), 1);
#endif
}

inline auto unset(std::string_view name) -> void {
    auto key = std::string(name);
#if defined(_WIN32)
    _putenv_s(key.c_str(), "");
#else
    ::unsetenv(key.c_str());
#endif
}

// 环境变量是进程级状态：守护对象构造时保存原值并清空，析构时原样恢复。用例因此
// 既不依赖执行顺序，也不受开发机上已有变量的影响。
class Guard {
public:
    explicit Guard(std::string_view name) : name_(name) {
        if (auto* value = std::getenv(name_.c_str())) {
            original_ = std::string(value);
        }
        unset(name_);
    }

    Guard(const Guard&) = delete;
    auto operator=(const Guard&) -> Guard& = delete;

    ~Guard() {
        if (original_) {
            test_env::set(name_, *original_);
        } else {
            test_env::unset(name_);
        }
    }

    auto set(std::string_view value) -> void { test_env::set(name_, value); }

private:
    std::string name_;
    std::optional<std::string> original_;
};

}  // namespace test_env
