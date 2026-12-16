// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 参数表单：由目录的 `params[]` **生成**控件（S4a-I1，规格 D2）
//
// 规则（§6.4 的"参数表单由 params 生成"）：
//   * `f64` → 一行"名字 + 输入框"，带目录给的 `default`；
//   * `utf8` → 文本输入；
//   * `f64_vec` → **不生成控件**（那是数据，不是用户填的）；
//   * 校验**只做形态**（finite / gt / 必填）——语义归引擎。
//
// 为什么不写死每个算子的表单：catalog 有 28 个 op，写死必然漂移，
// 且"目录新增算子要改 UI"正是 D-13 要防的。

#pragma once

#include "OfflineWorkflow.h"

#include <QString>
#include <QWidget>

#include <map>
#include <string>
#include <vector>

class QFormLayout;
class QLabel;
class QLineEdit;

namespace dva {
namespace ui {
namespace shell {

class ParamForm : public QWidget
{
    Q_OBJECT
public:
    explicit ParamForm(QWidget *parent = nullptr);

    /// 按声明重建控件（会清掉旧控件）。
    void rebuild(const std::vector<ParamSpec> &specs);

    /// 读回用户填的值（只含 `f64` / `utf8`；`f64_vec` 不在其中）。
    /// 校验失败时返回 false，`error` 给**字段级**中文原因（§6.3 的要求）。
    bool values(std::map<std::string, double> *out, QString *error) const;

    /// 生成了几个控件（测试断言用：`spectrum.bode` 应为 1，只有 `fs`）。
    int field_count() const;

    /// 某字段当前是否可编辑（A7 用它验证"无后端时禁用"）。
    bool field_enabled(const std::string &name) const;

    void set_fields_enabled(bool enabled);

    /// 预填一个字段（不存在则忽略）。用于"采样率来自文件"这类**已知事实**的默认值。
    void set_value(const std::string &name, double value);

    /// 某字段标签的**上屏文本**（含单位与"（可选）"后缀）。测试用它验中文标签。
    QString field_label(const std::string &name) const;

    /// 某字段输入框**当前显示的文字**（空串有两种可能：没这个字段，或用户清空了）。
    QString field_text(const std::string &name) const;

    /// 上一次 `rebuild` 里被跳过的 `f64_vec` 数据参数名（不生成控件，但要能列出来）。
    const std::vector<std::string> &data_params() const { return data_params_; }

signals:
    /// 某个字段被用户"提交"（回车 / 失焦）。
    ///
    /// 无按钮窗口靠它重算——等价于旧系统 `nud_*.ValueChanged` 触发重算。
    /// 只在**用户编辑**时发，`set_value()` 不发（预填不该触发一次分析）。
    void value_committed();

private:
    /// 标签上屏文本：中文标签（单位）（可选）。
    QString label_text(const ParamSpec &s) const;
    /// 错误文案里用的名字：中文标签优先，回退目录原名。
    QString display_name(const ParamSpec &s) const;

    QFormLayout *layout_ = nullptr;
    std::vector<ParamSpec> specs_;
    std::vector<std::string> data_params_;
    std::map<std::string, QLineEdit *> edits_;
    std::map<std::string, QLabel *> labels_;
};

} // namespace shell
} // namespace ui
} // namespace dva
