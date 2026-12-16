// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 本地账号会话（P7-B1/B2）。接口见 `src/ui/shell/UserSession.h`。
//
// ## 种子口令只在这里出现一次
//
// `admin5856` 这个字面量**全仓唯一**（设计 §9.1 明确要求）。store 层只见到
// 已经算好的哈希串，测试里也不抄这个口令——它只在 `ensure_seed()` 里。
//
// ## 节流是进程内的
//
// 连续失败 5 次 → 冷却 60 秒。**不落库**：落库要写 `users` 表，而攻击者能改库
// 就能清掉计数；进程内计数配合"重启才能重试"已经足够挡住手输，也不引入
// "锁死自己的账号"这种支持成本。

#pragma once

#include "UserSession.h"

#include "dva/store/Database.h"

#include <QString>

#include <cstdint>

namespace dva {
namespace app {

class UserSession final : public ui::shell::IUserSession
{
public:
    explicit UserSession(store::Database &system_db);

    /// 空库时插入种子账号（`admin` / `admin5856`，`must_change_password = 1`）。
    ///
    /// 幂等：`COUNT(*) > 0` 时什么都不做。返回 false 时 `error` 是中文原因。
    bool ensure_seed(QString *error);

    bool is_signed_in() const override;
    ui::shell::UserInfo current() const override;
    bool sign_in(const QString &username, const QString &password, QString *error) override;
    void sign_out() override;
    bool change_password(const QString &old_password, const QString &new_password,
                         QString *error) override;
    int failed_attempts() const override;

    /// 冷却中返回剩余秒数，否则 0。
    int lockout_remaining_seconds() const;

    /// 用**刚建/已存在的种子账号**登录（无界面自动化专用，见 `main.cpp` 的
    /// `DVA_TEST_AUTOLOGIN`）。口令字面量只在本类的实现里，不落到调用方。
    ///
    /// 为什么需要它：`dva` 在 UI+SHELL 构建里会弹两个模态框（登录、首登改密），
    /// ctest 下无人可点，`app.minimal_loop` / `app.no_plugins` 只能等到超时。
    /// 这条路径**只走真实的 sign_in()**，不绕过口令校验，也不假装 `must_change_password` 为 false
    /// ——它返回后调用方仍需处理强制改密（自动化下直接结束进程，不碰用户库）。
    bool sign_in_seed(QString *error);

private:
    store::Database &db_;
    ui::shell::UserInfo current_;
    int failed_ = 0;
    std::int64_t locked_until_ms_ = 0;
};

} // namespace app
} // namespace dva
