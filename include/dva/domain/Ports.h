// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 领域层：数据读取端口（P3 详细设计 §3.7）
//
// 为什么是"打开会话 + 分块读"两段式，而不是设计 v1.3 §4.2 原文的一次性
// read() 返回 TestRun：实测样本 176 MiB，一次性接口把"打开文件"变成重操作，
// 而且无法表达"打开后只看通道列表"这个最常见的 UI 动作。
//
// 端口在 domain 而不在 bridge：这样 application 层只看到领域接口，不知道插件
// 存在——"插件可替换"的实际含义就在这里。

#pragma once

#include "dva/domain/SampleView.h"
#include "dva/domain/TestRun.h"

#include <cstdint>
#include <string>
#include <vector>

namespace dva {
namespace domain {

/// 能力探测结果。**不打开样本**，只读头部。
struct ReaderProbe
{
    bool can_open = false;
    std::string format; // "dxd" / "dxz" / "tdms"；空串表示不认识
    std::string sdk_version;
    std::string reason; // 不可打开时的中文原因（可直接上屏）
};

struct OpenOptions
{
    std::uint32_t flags = 0; // 保留，P3 未定义任何位
};

struct OpenResult
{
    bool ok = false;
    std::string error;
    /// 只含元数据与通道描述符，**不含样本**。
    TestRun run;
};

/// 一次分块读取的结果。
///
/// partial 与 buffer_too_small 是两件事（设计 §5.4.2）：
///   partial          —— 读了但没读全（数据已在缓冲里）
///   buffer_too_small —— 没读（缓冲一个字节没动）
/// 混淆这两者会导致"把截断当成功"或"把可用的数据丢掉"。
struct ReadResult
{
    bool ok = false;
    bool partial = false;
    bool buffer_too_small = false;
    bool cancelled = false;
    std::size_t count = 0; // 实际写入的元素数
    std::string error;
};

/// 文件读取端口。实现方是 bridge 的 io_reader_adapter（P3-S2）。
class ITestDataReader
{
public:
    virtual ~ITestDataReader() = default;

    /// 1) 能力探测：只读头部，不解码全部内容。不改变状态。
    virtual ReaderProbe probe(const SourceRef &src, std::string *reason) = 0;

    /// 2) 打开会话：读元数据，**不读样本**。
    virtual OpenResult open(const SourceRef &src, const OpenOptions &opt) = 0;

    /// 3) 枚举通道（值拷贝，与内部表示无关）。
    virtual std::vector<Channel> channels() const = 0;

    /// 4) 分块读样本：调用方给缓冲，返回实际读到的点数。
    ///    实现必须按设计 §5.4.1 的六步顺序执行，不得重排。
    virtual ReadResult read_samples(ChannelId ch, std::uint64_t start, std::uint64_t count,
                                    SampleBuffer *out) = 0;

    /// 5) 关闭会话（幂等）。
    virtual void close() = 0;

    /// 6) 块间取消：只承诺在块边界检查，不承诺块内中断。
    virtual void request_cancel() = 0;
};

} // namespace domain
} // namespace dva
