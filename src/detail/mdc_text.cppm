// MDC 单条字段的文本形态：`key:value`。
//
// 三个消费方共用这一个最短的公共形状：`mdc::get_context()` 的上下文串、`%&` 的逐条
// 渲染、`%+` 的 `[k1:v1 k2:v2] ` 段。分隔符与 padding 的差异留在调用点（`%&` 每条各自
// 参与宽度计算，`%+` 与 get_context 只用单空格连接），这里只拥有「键与值怎么拼」。
//
// 实现分区、不导出任何名字。入参是 string_view 而不是 MdcField：`MdcField` 定义在接口
// 分区 `ylog:mdc`，本分区反向 import 会与 `:mdc` 对本分区的依赖成环。
module ylog:detail.mdc_text;

import std;

namespace ylog::detail {

// 写一条 `key:value`，不写分隔符。
inline auto append_mdc_pair(std::string& dest, std::string_view key, std::string_view value)
    -> void {
    dest.append(key);
    dest.push_back(':');
    dest.append(value);
}

}  // namespace ylog::detail
