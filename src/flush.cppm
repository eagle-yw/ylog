// 「这条消息触发了 flush」的值类型：同步与异步两条投递路径共用的唯一判定结果。
//
// 它必须落在两个消费方之间：`ylog:logger.base` 产出它，`ylog:async.queue` 消费它。
// 定义在公开基类分区里会让队列反过来 import 整条公开栈（backtrace / formatter / sink /
// clock / message），见卡 #1；所以它单独成叶子，只认识 `Level`。
//
// 触发规则仍然只有 `BasicLogger::flush_request()` 一处，这里只有值的形状。
export module ylog:flush;

import std;

import :level;

namespace ylog {

// 一条消息触发的 flush 请求。级别随请求一起交出，让消费方能判断是哪条消息触发的，
// 而不是只拿到一个 bool；屏障的序号点在入队时由队列补上。
export struct FlushRequest {
    Level level{Level::Off};
};

}  // namespace ylog
