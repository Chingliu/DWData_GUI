// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 结果记录页的**明细窗**：库里已有的元数据 + 特征 t/value 序列 + 可选 35 列透视。
//
// 只吃 `IFeatureQuery` 端口与 `ResultRow` 结构，不认识 store / json / 插件。
// 历史行没有 `feature_points` 时，端口会从载荷直读并在状态行标注来源。

#pragma once

#include "ResultView.h"

#include "dva/application/ports/FeatureQuery.h"

#include <QDialog>

#include <QString>

class QLabel;
class QLineEdit;
class QPushButton;
class QStandardItemModel;
class QTableView;
class QTabWidget;

namespace dva {
namespace ui {
namespace shell {

class ResultDetailDialog final : public QDialog
{
public:
    explicit ResultDetailDialog(const ResultRow &row, application::IFeatureQuery *query,
                                QWidget *parent = nullptr);
    ~ResultDetailDialog() override;

    // ---- 测试/探针用的只读观察口（不做 GUI 断言，断言文本）----
    int point_row_count() const;
    QString point_cell_text(int row, int column) const;
    int pivot_column_count() const;
    QString pivot_header_text(int column) const;
    QString pivot_cell_text(int row, int column) const;
    QString status_text() const;
    bool is_from_payload() const;

private:
    QWidget *build_meta_tab();
    QWidget *build_points_tab();
    QWidget *build_outputs_tab();
    QWidget *build_pivot_tab();
    void reload_points();
    void reload_pivot();

    ResultRow row_;
    application::IFeatureQuery *query_ = nullptr;
    QTabWidget *tabs_ = nullptr;
    QLabel *status_ = nullptr;
    QLabel *summary_ = nullptr;
    QLineEdit *t_from_ = nullptr;
    QLineEdit *t_to_ = nullptr;
    QLineEdit *v_from_ = nullptr;
    QLineEdit *v_to_ = nullptr;
    QStandardItemModel *points_model_ = nullptr;
    QStandardItemModel *pivot_model_ = nullptr;
    QTableView *points_view_ = nullptr;
    QTableView *pivot_view_ = nullptr;
    bool from_payload_ = false;
};

} // namespace shell
} // namespace ui
} // namespace dva
