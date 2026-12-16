// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 参数表单的实现（S4a-I1）

#include "ParamForm.h"

#include "ElaTheme.h"

#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>

#include <cmath>

namespace dva {
namespace ui {
namespace shell {
namespace {

QColor theme_color(ElaThemeType::ThemeColor c)
{
    return eTheme->getThemeColor(eTheme->getThemeMode(), c);
}

QString fmt(double v)
{
    // 用最短可读形式：整数值不带小数点（`1024` 而不是 `1024.000000`）。
    if (std::fabs(v - std::llround(v)) < 1e-9) {
        return QString::number(static_cast<qlonglong>(std::llround(v)));
    }
    return QString::number(v, 'g', 12);
}

} // namespace

ParamForm::ParamForm(QWidget *parent) : QWidget(parent)
{
    layout_ = new QFormLayout(this);
    layout_->setContentsMargins(0, 0, 0, 0);
    layout_->setSpacing(8);
    layout_->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
}

void ParamForm::rebuild(const std::vector<ParamSpec> &specs)
{
    // 清旧控件：`rebuild` 换算子时会重来，残留会让"填了但没用"的字段留在界面上。
    while (QLayoutItem *item = layout_->takeAt(0)) {
        if (QWidget *w = item->widget()) {
            w->deleteLater();
        }
        delete item;
    }
    specs_ = specs;
    data_params_.clear();
    edits_.clear();
    labels_.clear();

    for (const ParamSpec &s : specs_) {
        if (s.type == "f64_vec") {
            // 数据型参数：不是用户填的。但要记住名字——界面上「分析点数」之类的
            // 说明要靠它区分"这是数据"和"这是漏填的参数"。
            data_params_.push_back(s.name);
            continue;
        }
        auto *edit = new QLineEdit(this);
        if (s.has_default) {
            edit->setText(fmt(s.default_value));
        }
        if (s.type == "utf8") {
            edit->setPlaceholderText(QStringLiteral("文本"));
        } else {
            edit->setPlaceholderText(s.required ? QStringLiteral("必填") : QStringLiteral("可选"));
        }
        // 回车/失焦 → 让窗口重算。无按钮窗口靠这条路（旧系统是 nud_*.ValueChanged）。
        connect(edit, &QLineEdit::editingFinished, this, [this]() { emit value_committed(); });
        auto *label = new QLabel(this);
        label->setStyleSheet(QStringLiteral("font-size: 13px; color: %1;")
                                     .arg(theme_color(ElaThemeType::BasicDetailsText).name()));
        label->setText(label_text(s));
        layout_->addRow(label, edit);
        edits_[s.name] = edit;
        labels_[s.name] = label;
    }
}

QString ParamForm::label_text(const ParamSpec &s) const
{
    // 中文标签优先；没登记就退回目录原名（**不猜**，让缺登记一眼可见）。
    QString text =
            s.label.empty() ? QString::fromStdString(s.name) : QString::fromStdString(s.label);
    if (!s.unit.empty()) {
        text += QStringLiteral("（%1）").arg(QString::fromStdString(s.unit));
    }
    if (!s.required) {
        text += QStringLiteral("（可选）");
    }
    return text;
}

QString ParamForm::display_name(const ParamSpec &s) const
{
    return s.label.empty() ? QString::fromStdString(s.name) : QString::fromStdString(s.label);
}

QString ParamForm::field_label(const std::string &name) const
{
    const auto it = labels_.find(name);
    return it != labels_.end() ? it->second->text() : QString();
}

QString ParamForm::field_text(const std::string &name) const
{
    const auto it = edits_.find(name);
    return it != edits_.end() ? it->second->text() : QString();
}

bool ParamForm::values(std::map<std::string, double> *out, QString *error) const
{
    out->clear();
    for (const ParamSpec &s : specs_) {
        if (s.type != "f64") {
            continue; // 文本参数 S4a 的算子没有；`f64_vec` 来自数据
        }
        const auto it = edits_.find(s.name);
        if (it == edits_.end()) {
            continue;
        }
        const QString text = it->second->text().trimmed();
        if (text.isEmpty()) {
            if (s.required) {
                if (error != nullptr) {
                    *error = QStringLiteral("%1 不能为空").arg(display_name(s));
                }
                return false;
            }
            continue; // 可选且留空：交给插件用它自己的默认值
        }
        bool ok = false;
        const double v = text.toDouble(&ok);
        if (!ok) {
            if (error != nullptr) {
                *error = QStringLiteral("%1 不是合法数字").arg(QString::fromStdString(s.name));
            }
            return false;
        }
        if (s.finite && !std::isfinite(v)) {
            if (error != nullptr) {
                *error = QStringLiteral("%1 必须是有限数").arg(QString::fromStdString(s.name));
            }
            return false;
        }
        if (s.has_gt && !(v > s.gt)) {
            if (error != nullptr) {
                *error = QStringLiteral("%1 必须大于 %2")
                                 .arg(QString::fromStdString(s.name), fmt(s.gt));
            }
            return false;
        }
        (*out)[s.name] = v;
    }
    return true;
}

int ParamForm::field_count() const
{
    return static_cast<int>(edits_.size());
}

bool ParamForm::field_enabled(const std::string &name) const
{
    const auto it = edits_.find(name);
    return it != edits_.end() && it->second->isEnabled();
}

void ParamForm::set_value(const std::string &name, double value)
{
    const auto it = edits_.find(name);
    if (it != edits_.end()) {
        it->second->setText(fmt(value));
    }
}

void ParamForm::set_fields_enabled(bool enabled)
{
    for (auto &kv : edits_) {
        kv.second->setEnabled(enabled);
    }
}

} // namespace shell
} // namespace ui
} // namespace dva
