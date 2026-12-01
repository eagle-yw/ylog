# 开发规范

本文件只记录判断类规则，供评审阶段执行。机械规则由 `.clang-format` 与 `.clang-tidy` 承担，评审时不再重复讨论。术语以 `GLOSSARY.md` 为准。

## 接缝与模块形状

- 每个公开模块只提供一个接缝；调用方与测试穿过同一个接口。接口包含类型签名之外的约束、错误模式与性能特征。
- `Sink` concept 是 sink 适配器的接缝。新增输出目的地时实现该 concept，不修改 `Logger`。
- `detail` 命名空间内的接缝只供模块自身测试使用，不进入公开接口。
- 公开的诊断接缝是唯一例外，且必须同时在 `GLOSSARY.md` 登记为「诊断接缝」：默认路径不读取、不构成稳定接口。当前名单见 `GLOSSARY.md`。
- 判断一个模块是否值得存在：删除它后复杂度是否扩散到多个调用点。若否，考虑内联。

## 错误模型

- 配置与 `Registry` 初始化路径抛异常，并提供可操作的错误信息。
- 运行期外部输入（环境变量等）不走这条抛错路径：它不是调用方违约，一个拼错的变量不该杀掉宿主程序。这类入口只认能配的——非法项与未知名字跳过、经默认 `ErrorHandler` 限频上报（`load_env_levels` 是当前唯一实例），其余合法项照常生效，并在自己的注释里写明这条例外。
- 日志热路径不抛异常：失败交给可配置的 `err_handler` 回调，内部不变量用 `assert`。
- 提供编译期关闭异常的开关；关闭后以 `assert` 与终止处理失败，不静默丢弃。断言只在前置条件处表达「调用方违约」，`NDEBUG` 下会被编译掉，因此终止必须无条件保留，两者不能互相替代。

## C++26 特性

- 公开接口使用 modules、`std::format` 与 concepts。
- 静态反射只出现在 `ylog:message` 的 `detail` 实现中；公开接口不暴露反射类型。
- 不使用 contracts、execution 等尚未稳定的特性。

## 命名

- 类型与公开枚举值 PascalCase（`Level::Warning`、`OverflowPolicy::Block`）；自由函数、常量、`detail` 内的实现枚举 snake_case（`level_count`、`side::left`）；`detail` 内的实现类型同样可用 snake_case（`owned_text`、`mdc_storage`），公开类型一律 PascalCase；成员函数使用尾置返回类型 `auto f(...) -> T`。
- 模块名 `ylog:<sub>`，内部细节放入 `detail`。
- 保留中文注释；命名与 `GLOSSARY.md` 的术语一致。

## 测试

- 每个行为以 TDD 红-绿切片推进：先写失败测试，再实现。
- 新行为必须有穿过公开接口的测试；`detail` 内部行为可用内部接缝测试。
- `ctest` 必须全绿；行覆盖率门槛 85%，命令与口径见 README「覆盖率」一节。
