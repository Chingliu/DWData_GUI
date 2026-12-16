// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 轴心轨迹（plot.orbit）的通道配对规则。**纯函数，不碰引擎、不碰目录契约**：
// 目录只声明 x/y 两个 f64_vec，"必须正交、同 run、等长、同量纲"这些约束机器读不到，
// 所以放在界面层显式实现，既能喂给下拉框做候选过滤，也能单测。
//
// ## 事实 vs 推断
// 本轮只做"B 级推断"：方向来自通道名（水平 / 垂直 / 轴向），并交叉核对单位、
// 采样率、点数这些解析器给的**事实**。`PairConfidence::kInferred` 必须原样上屏，
// 不能伪装成采集配置的显式声明。`kExplicit` 留给将来接入采集配置 / 试验项目里的
// 通道方向声明（届时优先于名称推断）；现在没有这个数据源，就如实说没有。
//
// 与 domain 层的关系：没有改 `domain::Channel`，也没有改 io 插件——加一个暂时没有
// 消费者的字段不如把推断边界写清楚。接入显式方向时在这里加一个分支即可，
// UI / 校验 / 提交链路都不用改。

#pragma once

#include "OfflineWorkflow.h"

#include <QString>
#include <vector>

namespace dva {
namespace ui {
namespace shell {

/// 通道的空间方向（与 `domain::ChannelRole` 正交：role 说"是什么量"，方向说"朝哪"）。
enum class ChannelDirection
{
    kUnknown,
    kRadialX, ///< 水平 X
    kRadialY, ///< 垂直 Y
    kAxial,   ///< 轴向 Z
    kSpeed,   ///< 转速/键相等标量序列，不是空间方向
};

enum class PairConfidence
{
    kNone,     ///< 找不到合法对：不预选、不出图
    kInferred, ///< 按名称推断：可预选、可出图，但必须标注"推断"
    kExplicit, ///< 采集配置显式声明（本轮尚无数据源，预留）
};

struct PairSuggestion
{
    int x_id = -1;
    int y_id = -1;
    PairConfidence confidence = PairConfidence::kNone;
    QString note; ///< 上屏说明（推断来源 / 找不到的原因）
};

struct PairVerdict
{
    bool ok = false;
    QString code;        ///< 稳定码，日志/测试用
    QString message_zh;  ///< 可直接上屏：哪一项 + 实际值 + 期望值 + 怎么改
};

ChannelDirection direction_of(const ChannelInfo &ch);
QString channel_option_text(const ChannelInfo &ch);

/// 只列能当 X 的通道（方向、样本、单位、同步性都过一遍）。
std::vector<int> orbit_x_candidates(const std::vector<ChannelInfo> &channels);
/// 只列与给定 X **配对合法**的 Y 候选 —— 错误组合在下拉里不可达。
std::vector<int> orbit_y_candidates(const std::vector<ChannelInfo> &channels, int x_id);

/// 默认配对：找第一对方向为 X/Y 且所有事实一致的组合。找不到返回 kNone + 原因。
PairSuggestion suggest_orbit_pair(const std::vector<ChannelInfo> &channels);

/// 硬错误校验。无论候选来自下拉还是"手动指定"，提交前都必须过这一关。
PairVerdict evaluate_orbit_pair(const std::vector<ChannelInfo> &channels, int x_id, int y_id);

} // namespace shell
} // namespace ui
} // namespace dva
