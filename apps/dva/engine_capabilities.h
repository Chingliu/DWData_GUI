// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 引擎能力的**运行期**缓存（T-UI-020）。数据来自 `engine.catalog` 的自报，不是目录的
// `impl` 前缀——理由见设计 §3.2.4：
//   目录的 `impl` 说"这个算子由哪个实现提供"，而"MCR 此刻能不能算"是运行期事实
//   （MCR 装没装、版本对不对、worker 起不起得来）。把运行期事实冻进构建期文件，
//   装错 MCR 时卡片照样亮，点了才失败。
//
// 探测本身**就是一次调用**（`engine.catalog` 会让插件拉起 worker），所以"能不能用"
// 永远是一次可执行的检测，而不是查文件存在——查文件只能证明"目录像 MCR"。

#pragma once

#include "dva/application/ports/EngineFacade.h"

#include <map>
#include <set>
#include <string>

namespace dva {
namespace app {

class EngineCapabilities
{
public:
    struct Info
    {
        bool probed = false; ///< 是否探过（探过才谈得上"可用/不可用"）
        bool ok = false;     ///< 探测是否成功
        std::string error;   ///< 失败原因（引擎给的原文，可直接上屏）
        std::string engine_version;
        std::string mcr_version;
        std::string mcr_root;
        bool mcr_ready = false;
        std::set<std::string> ops; ///< 自报支持的 op_id
    };

    /// 探一次（会触发 worker 启动）。返回是否成功，原因写进 `info()`。
    bool refresh(application::IEngineFacade &facade, const std::string &engine_id);

    bool has(const std::string &engine_id, const std::string &op_id) const;
    const Info *info(const std::string &engine_id) const;

private:
    std::map<std::string, Info> infos_;
};

} // namespace app
} // namespace dva
