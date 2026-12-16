// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 轴心轨迹通道配对规则的实现。见 OrbitPair.h 的"事实 vs 推断"说明。

#include "OrbitPair.h"

#include <algorithm>

namespace dva {
namespace ui {
namespace shell {
namespace {

const ChannelInfo *find_channel(const std::vector<ChannelInfo> &channels, int id)
{
    for (const ChannelInfo &ch : channels) {
        if (ch.id == id) {
            return &ch;
        }
    }
    return nullptr;
}

QString label_of(const ChannelInfo &ch)
{
    return ch.name.isEmpty() ? QStringLiteral("通道 %1").arg(ch.id + 1) : ch.name;
}

bool same_unit(const QString &a, const QString &b)
{
    return a.compare(b, Qt::CaseInsensitive) == 0;
}

} // namespace

ChannelDirection direction_of(const ChannelInfo &ch)
{
    // 转速/键相是标量序列，不是空间方向。单位来自解析器，比名称可靠，先判。
    if (ch.unit.compare(QStringLiteral("rpm"), Qt::CaseInsensitive) == 0) {
        return ChannelDirection::kSpeed;
    }
    const QString name = ch.name;
    if (name.contains(QStringLiteral("水平")) || name.contains(QStringLiteral("(X)"), Qt::CaseInsensitive)) {
        return ChannelDirection::kRadialX;
    }
    if (name.contains(QStringLiteral("垂直")) || name.contains(QStringLiteral("(Y)"), Qt::CaseInsensitive)) {
        return ChannelDirection::kRadialY;
    }
    if (name.contains(QStringLiteral("轴向")) || name.contains(QStringLiteral("(Z)"), Qt::CaseInsensitive)) {
        return ChannelDirection::kAxial;
    }
    return ChannelDirection::kUnknown;
}

QString channel_option_text(const ChannelInfo &ch)
{
    return QStringLiteral("%1 · %2 · %3 点")
            .arg(label_of(ch), ch.unit.isEmpty() ? QStringLiteral("无量纲") : ch.unit)
            .arg(ch.sample_count);
}

std::vector<int> orbit_x_candidates(const std::vector<ChannelInfo> &channels)
{
    std::vector<int> ids;
    for (const ChannelInfo &ch : channels) {
        if (direction_of(ch) == ChannelDirection::kRadialX && ch.analysable
            && ch.sample_rate_hz > 0.0) {
            ids.push_back(ch.id);
        }
    }
    return ids;
}

std::vector<int> orbit_y_candidates(const std::vector<ChannelInfo> &channels, int x_id)
{
    std::vector<int> ids;
    for (const ChannelInfo &ch : channels) {
        if (direction_of(ch) != ChannelDirection::kRadialY) {
            continue;
        }
        if (evaluate_orbit_pair(channels, x_id, ch.id).ok) {
            ids.push_back(ch.id);
        }
    }
    return ids;
}

PairSuggestion suggest_orbit_pair(const std::vector<ChannelInfo> &channels)
{
    PairSuggestion out;
    const std::vector<int> xs = orbit_x_candidates(channels);
    if (xs.empty()) {
        out.note = QStringLiteral("未识别到水平 X 方向的同步振动通道，无法自动配对。");
        return out;
    }
    for (int x : xs) {
        const std::vector<int> ys = orbit_y_candidates(channels, x);
        if (!ys.empty()) {
            out.x_id = x;
            out.y_id = ys.front();
            out.confidence = PairConfidence::kInferred;
            out.note = QStringLiteral("方向按通道名推断（水平 → X，垂直 → Y），尚非采集配置中的显式声明。");
            return out;
        }
    }
    out.note = QStringLiteral("找到水平通道，但没有与之同单位、同采样率、等长的垂直通道，无法自动配对。");
    return out;
}

PairVerdict evaluate_orbit_pair(const std::vector<ChannelInfo> &channels, int x_id, int y_id)
{
    PairVerdict v;
    const ChannelInfo *x = find_channel(channels, x_id);
    const ChannelInfo *y = find_channel(channels, y_id);
    if (x == nullptr || y == nullptr) {
        v.code = QStringLiteral("pair.missing_channel");
        v.message_zh = QStringLiteral("X 或 Y 选中的通道不在本次数据集里（X=%1，Y=%2）。")
                               .arg(x_id)
                               .arg(y_id);
        return v;
    }
    if (x_id == y_id) {
        v.code = QStringLiteral("pair.same_channel");
        v.message_zh = QStringLiteral("X 与 Y 不能是同一通道「%1」；轴心轨迹需要两路正交信号。")
                               .arg(label_of(*x));
        return v;
    }
    if (!x->analysable || !y->analysable) {
        v.code = QStringLiteral("pair.no_samples");
        v.message_zh = QStringLiteral("「%1」或「%2」没有可用样本，不能参与分析。")
                               .arg(label_of(*x), label_of(*y));
        return v;
    }
    const ChannelDirection dx = direction_of(*x);
    const ChannelDirection dy = direction_of(*y);
    if (dy == ChannelDirection::kSpeed) {
        v.code = QStringLiteral("pair.speed_as_direction");
        v.message_zh = QStringLiteral("Y「%1」是转速通道（%2，%3 点），不是空间方向；"
                                     "X「%4」为 %5 点 / %6。两路必须等长同量纲，请改选一个同步振动通道。")
                               .arg(label_of(*y), y->unit)
                               .arg(y->sample_count)
                               .arg(label_of(*x))
                               .arg(x->sample_count)
                               .arg(x->unit);
        return v;
    }
    if (dx != ChannelDirection::kRadialX || dy != ChannelDirection::kRadialY) {
        v.code = QStringLiteral("pair.not_orthogonal");
        v.message_zh = QStringLiteral("X「%1」/ Y「%2」不是水平 X + 垂直 Y 的正交组合；"
                                     "轴心轨迹只看垂直于轴线的截面，含轴向或方向未知的组合不出图。")
                               .arg(label_of(*x), label_of(*y));
        return v;
    }
    if (x->sample_rate_hz <= 0.0 || y->sample_rate_hz <= 0.0) {
        v.code = QStringLiteral("pair.async");
        v.message_zh = QStringLiteral("「%1」或「%2」是异步通道，没有统一采样率，不能逐点成对。")
                               .arg(label_of(*x), label_of(*y));
        return v;
    }
    if (!same_unit(x->unit, y->unit)) {
        v.code = QStringLiteral("pair.unit_mismatch");
        v.message_zh = QStringLiteral("两路单位不同：X「%1」为 %2，Y「%3」为 %4；轴心轨迹要求同量纲。")
                               .arg(label_of(*x), x->unit, label_of(*y), y->unit);
        return v;
    }
    if (x->sample_rate_hz != y->sample_rate_hz) {
        v.code = QStringLiteral("pair.rate_mismatch");
        v.message_zh = QStringLiteral("两路采样率不同：X %1 Hz，Y %2 Hz；必须来自同一次同步采集。")
                               .arg(x->sample_rate_hz)
                               .arg(y->sample_rate_hz);
        return v;
    }
    if (x->sample_count != y->sample_count) {
        v.code = QStringLiteral("pair.length_mismatch");
        v.message_zh = QStringLiteral("X「%1」%2 点，Y「%3」%4 点；两路必须等长（引擎按 x/y 逐点成对）。")
                               .arg(label_of(*x))
                               .arg(x->sample_count)
                               .arg(label_of(*y))
                               .arg(y->sample_count);
        return v;
    }
    v.ok = true;
    v.code = QStringLiteral("pair.ok");
    return v;
}

} // namespace shell
} // namespace ui
} // namespace dva
