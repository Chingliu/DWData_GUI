// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// worker 启动器端口（P5-S1-08，对应 P5 详细设计 §A.6、§7.4、F-17）
//
// F-17 要注入的是"MATLAB worker 启动后立刻 abort()"。没有这个端口就只能真的
// 杀进程——CI 上不可复现，本地也难构造。
//
// 端口只描述**进程生命周期**，不含 IPC：IPC 是 `engine.matlab` 插件的事，
// P5 只关心"拉起来 / 还活着吗 / 结束掉"。

#pragma once

#include <string>

namespace dva {
namespace application {

struct IWorkerLauncher
{
    virtual ~IWorkerLauncher() = default;

    /// 拉起 worker。失败时 `err` 必非空（"binary_not_found" / "spawn_failed"）。
    virtual bool launch(std::string *err) = 0;

    /// 进程是否存活。**必须在崩溃后返回 false**——F-17 靠它检测死亡。
    virtual bool alive() const = 0;

    /// 受控终止（§7.4：先请求退出，超时才 kill）。幂等。
    virtual void terminate() = 0;
};

/// 永不启动的 stub：用于"S1 不接 MATLAB"这个前提。
/// 调用 `launch` 返回 false + "not_configured"，避免测试误以为 worker 可用。
class DisabledWorkerLauncher final : public IWorkerLauncher
{
public:
    bool launch(std::string *err) override
    {
        if (err != nullptr) {
            *err = "not_configured";
        }
        return false;
    }
    bool alive() const override { return false; }
    void terminate() override { }
};

/// 可控 stub：`launch` 成功但可以随时"崩"（`simulate_crash()`）。
/// 这是 F-17 与 F-38（关闭 × worker 崩溃）的注入点。
class FakeWorkerLauncher final : public IWorkerLauncher
{
public:
    explicit FakeWorkerLauncher(bool launch_ok = true) : launch_ok_(launch_ok) { }

    bool launch(std::string *err) override
    {
        if (!launch_ok_) {
            if (err != nullptr) {
                *err = "spawn_failed";
            }
            return false;
        }
        alive_ = true;
        ++launch_count_;
        return true;
    }
    bool alive() const override { return alive_; }
    void terminate() override { alive_ = false; }

    void simulate_crash() { alive_ = false; }
    int launch_count() const { return launch_count_; }

private:
    bool launch_ok_ = true;
    bool alive_ = false;
    int launch_count_ = 0;
};

} // namespace application
} // namespace dva
