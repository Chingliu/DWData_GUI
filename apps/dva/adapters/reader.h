// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// `domain::ITestDataReader` 的插件实现（P5-S2-01，对应 §2.5、§10.3、F-05）
//
// ## 为什么这个适配器在 `apps/` 而不是 `src/application/`
//
// `application` 的分层规则（`dependency-rules.json`）只允许 include
// `domain` / `application` / `store` / `std`。而驱动 `io.dxd` 必须 include
// `dva/bridge/PluginHost.h`（租约、实例、`dva_value` 翻译都在那里）。
// 把 bridge 塞进 application 会让"应用层不知道插件存在"这句话当场失效——
// 而那句话正是 P3 把 `ITestDataReader` 放在 `domain` 而不是 `bridge` 的理由
// （`domain/Ports.h` 开头）。
//
// 所以边界划在这里：**application 只看到 `domain::ITestDataReader` 与
// `IReaderFactory`；谁去调插件是 app 层的事**。P5 的 §16.1 第 5 条禁止用
// `#ifdef` 打洞，本文件也不需要在任何地方 `#ifdef`。
//
// ## 一文件一实例，且实例的生命周期 = 文件会话
//
// `IO-DATA-PLANE-CONTRACT.md` §7.1：SDK 的 reader 槽位是**全局**的，只有
// `DWAddReader` 没有删除函数（实测连续 20 次调用后线性增长）。所以：
//   - 一个 `PluginTestDataReader` 绑定一个路径，对应插件的一个 session；
//   - session 在 `open()` 时建立、`close()` 时关闭（契约 §3.1 的
//     `Closed -- io.open --> Open` 允许同一 session 复用，所以这里不销毁实例）；
//   - 插件实例在**本对象的析构**里销毁（RAII）。这就是 §10.3 的 `guard on_exit`：
//     成功、失败、取消三条路径都会走到析构。
//
// ## F-05 的计数点在哪
//
// `opened` 只在 `io.open` **成功**后加一；`closed` 只在真正从 Open 迁移到
// Closed 时加一。`close()` 在已关闭状态下是幂等的（契约 §3.2），重复调用
// **不加** `closed`——否则"关了两次"会被算成"关了两次 = 泄漏 -1"，
// 计数器就再也算不出泄漏。

#pragma once

#include "dva/application/ports/ReaderFactory.h"
#include "dva/bridge/PluginHost.h"
#include "dva/domain/Channel.h"
#include "dva/domain/Ports.h"

#include <memory>
#include <string>
#include <vector>

namespace dva {
namespace app {

/// 经 `io.dxd` 插件读取 `.dxd` / `.dxz` 的 reader。
///
/// 构造即创建插件实例（`create_instance`）；构造失败时对象仍然可构造，
/// 但所有操作返回带原因的失败——**不在构造函数里抛**，因为 `IReaderFactory::create`
/// 的返回类型是 `unique_ptr`，抛异常会让"工厂失败"与"内存不足"无法区分。
class PluginTestDataReader final : public domain::ITestDataReader
{
public:
    PluginTestDataReader(bridge::plugin_ref plugin, std::string path);
    ~PluginTestDataReader() override;

    PluginTestDataReader(const PluginTestDataReader &) = delete;
    PluginTestDataReader &operator=(const PluginTestDataReader &) = delete;

    // ---- domain::ITestDataReader ----------------------------------------
    domain::ReaderProbe probe(const domain::SourceRef &src, std::string *reason) override;
    domain::OpenResult open(const domain::SourceRef &src, const domain::OpenOptions &opt) override;
    std::vector<domain::Channel> channels() const override;
    domain::ReadResult read_samples(domain::ChannelId ch, std::uint64_t start, std::uint64_t count,
                                    domain::SampleBuffer *out) override;
    void close() override;
    void request_cancel() override;

    // ---- 诊断 ------------------------------------------------------------
    /// 构造时插件实例是否创建成功。false 时 `init_error()` 说明原因。
    bool ready() const noexcept { return instance_ok_; }
    const std::string &init_error() const noexcept { return init_error_; }
    /// 本对象当前是否处于 Open（`opened` 计数与它一致）。
    bool is_open() const noexcept { return opened_; }
    /// 文件级采样率（Hz），来自 `io.open` 的 `file[0]`。
    ///
    /// **`io.probe` 不提供它**（probe 只回 format / sdk_version / reason），
    /// 所以 `open` 之前恒为 0——想断言它必须先 open，否则红的原因会是
    /// "问得太早"而不是"数据不对"。
    double file_sample_rate() const noexcept { return file_sample_rate_; }
    double file_duration_s() const noexcept { return file_duration_s_; }
    /// `io.open` 返回的**原生**通道数（含不支持的通道类型）。
    std::uint64_t native_channel_count() const noexcept { return native_channel_count_; }
    /// `io.probe` 报告的格式（"dxd"/"dxz"/空串；空串表示尚未 probe）与 SDK 版本。
    const std::string &format() const noexcept { return format_; }
    const std::string &sdk_version() const noexcept { return sdk_version_; }
    /// 两段式打开（DEV-012）里子进程那一段的结论说明。
    ///
    /// 空串 = 已验证（子进程跑完 probe 且没崩）。非空 = **没验证**或**验证出崩溃**，
    /// 内容是要显示给现场的中文原因。它必须可读：把"没验证"悄悄当成"验证通过"
    /// 正是这个缺陷最容易被掩盖的方式。
    const std::string &rehearsal_note() const noexcept { return rehearsal_note_; }

private:
    /// 把 `dva_channel_desc` 翻译成 `domain::Channel`（字符串立即拷贝，契约 §8）。
    void cache_channels();
    /// 某个会话内通道是否有独立时间戳（决定 `read_samples` 要不要 ts 缓冲）。
    bool channel_has_timestamps(std::size_t index) const;
    /// 两段式打开的第一段（DEV-012）。`target` 是最终要打开的文件。
    ///
    /// 返回 false 表示**不能在进程内继续**（子进程在 probe 里崩了）。此时
    /// `rehearsal_note_` 里有原因，调用方应当把这次操作判为失败而不是重试。
    /// 已在本对象上验证通过过同一个文件时直接返回 true，不重复派生进程。
    bool ensure_rehearsed(const std::string &target);

    bridge::plugin_ref plugin_;
    std::string path_;
    std::unique_ptr<bridge::plugin_instance> instance_;
    bool instance_ok_ = false;
    std::string init_error_;

    bool opened_ = false;
    bool cancel_requested_ = false;

    /// 已经为哪个文件跑过第一段。用路径做键：本对象本来就一文件一实例
    /// （`reader.h` 头注释的"一文件一实例"），所以一个字符串足够，不需要集合。
    std::string rehearsed_for_;
    /// 第一段的结论是"不许在进程内继续"。**失败也要记住**，否则每次 probe
    /// 都会再崩一个子进程。
    bool rehearsal_blocked_ = false;
    std::string rehearsal_note_;

    std::vector<domain::Channel> channels_;
    std::vector<bool> has_ts_;
    std::string format_;
    std::string sdk_version_;
    double file_sample_rate_ = 0.0;
    double file_duration_s_ = 0.0;
    std::uint64_t native_channel_count_ = 0;
};

/// 工厂：持有已加载的 io 插件（`io.dxd` / `io.dvc`），按文件扩展名路由造 reader。
///
/// C6（设计 §10.6）：从"只认 io.dxd"改成**多 io 插件**——`.dvc` 走 `io.dvc`，
/// 其余（`.dxd/.dxz/.d7d`）走 `io.dxd`。两个插件实现同一套 5 op 契约。
class PluginReaderFactory final : public application::IReaderFactory
{
public:
    explicit PluginReaderFactory(bridge::plugin_ref plugin);

    /// 从已加载的宿主里挑出所有 `io.*` 插件（至少要有 dxd 或 dvc）。
    /// 都没有返回 nullptr 并写 `err`（**不抛**）。
    static std::unique_ptr<PluginReaderFactory> from_host(const bridge::plugin_host &host,
                                                          std::string *err);

    std::unique_ptr<domain::ITestDataReader> create(const std::string &path) override;
    bool available(std::string *reason) const override;

    /// 首选插件（`io.dxd` 优先，否则第一个可用的）——保留给只想拿一个引用的调用方。
    bridge::plugin_ref plugin() const;

private:
    /// 按扩展名挑插件：`.dvc` → io.dvc；否则 io.dxd（回落到第一个可用）。
    bridge::plugin_ref pick_for(const std::string &path) const;
    bool any_ready(std::string *reason) const;

    std::vector<bridge::plugin_ref> plugins_;
};

} // namespace app
} // namespace dva
