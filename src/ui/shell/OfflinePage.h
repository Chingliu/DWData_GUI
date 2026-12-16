// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 离线分析页（S4a-2）：浏览文件 → **双击方法卡** → 分析窗口里填参数、看结果
//
// 这一版按原型重构（`index.html` 的方法卡区）：
//   * **页面不再有参数卡与"提交分析"按钮**——参数跟着"这次分析"进窗口；
//   * 方法卡分成两组：图谱分析方法（11 项）/ 信号处理方法（5 项），
//     每张卡两行（标题 + 一句说明），3 列网格，单击选中、**双击进入**；
//   * 卡片仍由 `MethodCatalog.h` 的**方法表**驱动（不是写死的控件），
//     `has_backend` 为假的置灰（D-13），**不弹"暂未实现"**（D-10）。

#pragma once

#include "DvaPageBase.h"

#include "MethodCatalog.h"

#include <QString>

#include <map>
#include <string>

class QGridLayout;
class QLabel;
class ElaPushButton;
class ElaComboBox;

namespace dva {
namespace ui {
namespace shell {

class AnalysisCompareDialog;
class DvaPreviewDialog;
class MethodCardWidget;

class OfflinePage final : public DvaPageBase
{
    Q_OBJECT
public:
    /// "浏览文件…"对话框的外部边界（同 `SettingsPage::set_directory_picker` 的
    /// 套路：模态文件对话框在 offscreen 测试里弹不出来，注入脚本化实现替换）。
    /// 默认实现是 `QFileDialog::getOpenFileName`。传 nullptr 恢复默认。
    using FilePicker = QString (*)(QWidget *parent, const QString &caption,
                                   const QString &start_dir);
    static void set_file_picker(FilePicker picker);

    explicit OfflinePage(ShellContext &ctx, QWidget *parent = nullptr);
    ~OfflinePage() override;

    /// 按当前选中的引擎重算每张卡的亮灭（设置页切引擎后调用）。
    ///
    /// 为什么不在保存时跨页通知：那要引入一条全局信号总线，而"切到这一页时按当前
    /// 配置重算一次"已经足够——卡片状态是**派生**的，不是需要维护的独立状态。
    void refresh_backend_state();

    /// 卡片数量（测试断言用：16 张）。
    int card_count() const;
    bool card_enabled(const std::string &op_id) const;
    /// 当前选中的 op（未选为空）。
    const std::string &selected_op() const { return selected_op_; }

    /// 载入文件（"浏览文件…"与测试共用同一条路径）。
    bool load_file(const QString &path);
    /// 选中某张卡（单击路径）。返回是否被选中（无后端的卡不选）。
    bool select_method(const std::string &op_id);
    /// 进入分析窗口（双击路径）。返回窗口是否打开。
    bool open_method(const std::string &op_id);

    /// 单算子分析窗口（未打开过为 nullptr）。`feature.analysis` **不走这里**。
    DvaPreviewDialog *dialog() const { return dialog_; }
    /// 「特征分析与对比」窗口（未打开过为 nullptr）。与源数据页「详情」同类。
    AnalysisCompareDialog *compare_dialog() const { return compare_dialog_; }

protected:
    void showEvent(QShowEvent *event) override;

private:
    void build_group(MethodGroup group, int cols);
    void set_status(const QString &text, bool error = false);

    std::map<std::string, MethodCardWidget *> cards_;
    QLabel *file_label_ = nullptr;
    QLabel *status_label_ = nullptr;
    ElaPushButton *browse_btn_ = nullptr;
    ElaComboBox *test_item_combo_ = nullptr; ///< 试验项目下拉（设计 D-1/D-3）
    DvaPreviewDialog *dialog_ = nullptr;
    /// 「特征分析与对比」卡：与源数据页「详情」同一个窗口类，只在本页复用实例。
    AnalysisCompareDialog *compare_dialog_ = nullptr;
    std::string selected_op_;
    bool has_file_ = false;
    double sample_rate_hz_ = 0.0;
    FileInfo file_info_;
};

} // namespace shell
} // namespace ui
} // namespace dva
