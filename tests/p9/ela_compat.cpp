// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// ElaWidgetTools 换库特征化测试（ELA-FORK-SWAP-PLAN §4.2）。
//
// 它不重新实现 Ela 的行为，只把 dva 真正依赖的**可观察面**固定成基线：
// 主题令牌、图标枚举值、窗口几何、导航键/两级栈、字体、资源、16 张方法卡截图。
// `--write-baseline <dir>` 生成基线；默认模式逐项比对并输出 ELACOMP 行。

#include "ElaApplication.h"
#include "ElaContentDialog.h"
#if DVA_ELA_HAS_ELADEF
#include "ElaDef.h"
#else
#include "ElaWidgetToolsDef.h"
#endif
#include "ElaText.h"
#include "ElaTheme.h"
#include "ElaWindow.h"
#include "MethodCardWidget.h"

#include <QApplication>
#include <QColor>
#include <QDir>
#include <QFile>
#include <QFont>
#include <QFontDatabase>
#include <QGridLayout>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QMetaEnum>
#include <QPushButton>
#include <QRegularExpression>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QTest>
#include <QVBoxLayout>
#include <QWidget>

#include <cmath>
#include <cstdio>
#include <vector>

using dva::ui::shell::MethodCardWidget;

#ifndef DVA_P9_ELA_BASELINE_DIR
#define DVA_P9_ELA_BASELINE_DIR .
#endif
#define DVA_STR_IMPL_(x) #x
#define DVA_STR_(x) DVA_STR_IMPL_(x)

namespace {

struct CheckState
{
    int failures = 0;
};

void report(CheckState &state, const char *id, bool ok, const QString &detail)
{
    std::printf("ELACOMP %s %s %s\n", id, ok ? "PASS" : "FAIL",
                detail.toUtf8().constData());
    if (!ok) {
        ++state.failures;
    }
}

QString argb(const QColor &c)
{
    return c.name(QColor::HexArgb).toLower();
}

QString theme_key(int mode, const QString &token)
{
    return QStringLiteral("%1:%2").arg(mode == ElaThemeType::Light ? "L" : "D", token);
}

QStringList color_tokens()
{
    const QMetaEnum me = QMetaEnum::fromType<ElaThemeType::ThemeColor>();
    QStringList out;
    for (int i = 0; i < me.keyCount(); ++i) {
        out << QString::fromLatin1(me.key(i));
    }
    return out;
}

QStringList used_icons()
{
    return QStringList{ QStringLiteral("Database"),
                        QStringLiteral("ChartLine"),
                        QStringLiteral("FolderOpen"),
                        QStringLiteral("ListCheck"),
                        QStringLiteral("ChartColumn"),
                        QStringLiteral("GearComplex"),
                        QStringLiteral("SquarePollVertical"),
                        QStringLiteral("MoonStars"),
                        QStringLiteral("Sun"),
                        QStringLiteral("None") };
}

QJsonObject theme_observations()
{
    QJsonObject out;
    const QMetaEnum me = QMetaEnum::fromType<ElaThemeType::ThemeColor>();
    const QStringList tokens = color_tokens();
    for (int mode : { ElaThemeType::Light, ElaThemeType::Dark }) {
        for (const QString &token : tokens) {
            bool ok = false;
            const int value = me.keyToValue(token.toLatin1().constData(), &ok);
            if (!ok) {
                continue;
            }
            const QColor c = eTheme->getThemeColor(
                    static_cast<ElaThemeType::ThemeMode>(mode),
                    static_cast<ElaThemeType::ThemeColor>(value));
            out.insert(theme_key(mode, token), argb(c));
        }
    }
    return out;
}

QJsonObject icon_observations()
{
    QJsonObject out;
    const QMetaEnum me = QMetaEnum::fromType<ElaIconType::IconName>();
    for (const QString &name : used_icons()) {
        bool ok = false;
        const int value = me.keyToValue(name.toLatin1().constData(), &ok);
        out.insert(name, ok ? QStringLiteral("0x%1")
                                      .arg(static_cast<uint>(value), 0, 16)
                                      : QStringLiteral("MISSING"));
    }
    return out;
}

QJsonObject window_observations(CheckState &state)
{
    QJsonObject out;
    ElaWindow w;
    w.setAppBarHeight(62);
    w.setNavigationBarWidth(238);
    w.setIsDefaultClosed(false);
    out.insert("appbar_h", w.getAppBarHeight());
    out.insert("nav_w", w.getNavigationBarWidth());

    QString category_key;
    const auto r_cat = w.addCategoryNode(QStringLiteral("compat"), category_key);
    auto *page = new QWidget();
    const auto r_page = w.addPageNode(QStringLiteral("compat-page"), page);
    const QString key = page->property("ElaPageKey").toString();
    const QRegularExpression uuid(QStringLiteral("^[0-9a-fA-F]{32}$"));
    report(state, "C-nav-key", r_cat == ElaNavigationType::Success
                                       && r_page == ElaNavigationType::Success
                                       && uuid.match(key).hasMatch(),
           QStringLiteral("cat=%1 page=%2 key=%3")
                   .arg(static_cast<int>(r_cat))
                   .arg(static_cast<int>(r_page))
                   .arg(key.left(8)));

    auto *central = new QWidget();
    w.addCentralWidget(central);
    w.resize(900, 600);
    w.show();
    QTest::qWait(200);
    out.insert("central_0_null", w.getCentralWidget(0) == nullptr);
    out.insert("central_1_present", w.getCentralWidget(1) != nullptr);
    w.close();
    return out;
}

QJsonObject misc_observations(CheckState &state)
{
    QJsonObject out;
    auto *text = new ElaText(QStringLiteral("DVA"), 16);
    QFont font = text->font();
    font.setBold(true);
    text->setFont(font);
    out.insert("text_px", text->font().pixelSize());
    out.insert("text_bold", text->font().bold());
    delete text;

    QWidget host;
    ElaContentDialog dlg(&host);
    dlg.setLeftButtonText(QStringLiteral("L"));
    dlg.setMiddleButtonText(QStringLiteral("M"));
    dlg.setRightButtonText(QStringLiteral("R"));
    const auto buttons = dlg.findChildren<QPushButton *>();
    int labelled = 0;
    for (QPushButton *b : buttons) {
        if (b->text() == QLatin1String("L") || b->text() == QLatin1String("M")
            || b->text() == QLatin1String("R")) {
            ++labelled;
        }
    }
    report(state, "C-dialog", labelled == 3,
           QStringLiteral("buttons=%1 labelled=%2").arg(buttons.size()).arg(labelled));
    out.insert("dialog_buttons", buttons.size());

    out.insert("resource_noise", QFile::exists(QStringLiteral(":/include/Image/noise.png")));
    out.insert("resource_font", QFontDatabase().families().contains(QStringLiteral("ElaAwesome")));
#if DVA_ELA_HAS_FOLLOW_SYSTEM
    out.insert("follow_system", eTheme->getIsFollowSystemTheme());
#else
    out.insert("follow_system", false); // 旧版没有该开关，等价于关闭
#endif
    return out;
}

QJsonObject build_baseline(CheckState &state)
{
    QJsonObject root;
    std::printf("ELACOMP step theme\n");
    root.insert("theme", theme_observations());
    std::printf("ELACOMP step icons\n");
    root.insert("icons", icon_observations());
    std::printf("ELACOMP step window\n");
    root.insert("window", window_observations(state));
    std::printf("ELACOMP step misc\n");
    root.insert("misc", misc_observations(state));
    std::printf("ELACOMP step done\n");
    return root;
}

bool compare_group(CheckState &state, const char *id, const QJsonObject &cur,
                   const QJsonObject &base)
{
    QStringList diff;
    for (auto it = cur.constBegin(); it != cur.constEnd(); ++it) {
        if (!base.contains(it.key()) || base.value(it.key()) != it.value()) {
            diff << it.key();
        }
    }
    for (auto it = base.constBegin(); it != base.constEnd(); ++it) {
        if (!cur.contains(it.key())) {
            diff << it.key();
        }
    }
    diff.removeDuplicates();
    report(state, id, diff.isEmpty(),
           diff.isEmpty() ? QStringLiteral("keys=%1").arg(cur.size())
                          : QStringLiteral("diff=%1").arg(diff.join(',')));
    return diff.isEmpty();
}

QImage render_card(int index)
{
    auto *card = new MethodCardWidget(QStringLiteral("Card %1").arg(index + 1, 2, 10, QLatin1Char('0')),
                                      QStringLiteral("compat snapshot %1").arg(index + 1),
                                      QStringLiteral("op.%1").arg(index + 1), nullptr);
    card->setObjectName(QStringLiteral("compatCard%1").arg(index + 1));
    card->setFixedSize(240, 92);
    card->set_selected(index % 3 == 0);
    card->show();
    QApplication::processEvents();
    QImage image = card->grab().toImage();
    delete card;
    return image;
}

bool compare_png(const QImage &cur, const QImage &base, double *l1, double *pct)
{
    if (cur.isNull() || base.isNull() || cur.size() != base.size()) {
        *l1 = 999.0;
        *pct = 100.0;
        return false;
    }
    double sum = 0.0;
    int over = 0;
    const int total = cur.width() * cur.height();
    for (int y = 0; y < cur.height(); ++y) {
        for (int x = 0; x < cur.width(); ++x) {
            const QColor a(cur.pixel(x, y));
            const QColor b(base.pixel(x, y));
            const int dr = qAbs(a.red() - b.red());
            const int dg = qAbs(a.green() - b.green());
            const int db = qAbs(a.blue() - b.blue());
            sum += dr + dg + db;
            if (dr > 24 || dg > 24 || db > 24) {
                ++over;
            }
        }
    }
    *l1 = sum / static_cast<double>(total * 3);
    *pct = 100.0 * over / static_cast<double>(total);
    return *l1 <= 2.0 && *pct <= 1.0;
}

} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    eApp->init();
    eTheme->setThemeMode(ElaThemeType::Light);

    const QStringList args = app.arguments();
    const bool write = args.size() > 1 && args.at(1) == QLatin1String("--write-baseline");
    const QString dir = write && args.size() > 2 ? args.at(2)
                                                 : QString::fromLatin1(DVA_STR_(DVA_P9_ELA_BASELINE_DIR));
    QDir().mkpath(dir);

    CheckState state;
    const QJsonObject current = build_baseline(state);

    if (write) {
        QFile f(dir + QStringLiteral("/observables.json"));
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            std::printf("ELACOMP C-write FAIL cannot open %s\n",
                        qPrintable(f.fileName()));
            return 1;
        }
        f.write(QJsonDocument(current).toJson(QJsonDocument::Indented));
        f.close();
        for (int i = 0; i < 16; ++i) {
            const QString path = dir + QStringLiteral("/method_card_%1.png")
                                               .arg(i + 1, 2, 10, QLatin1Char('0'));
            render_card(i).save(path);
        }
        std::printf("ELA_COMPAT_BASELINE_WRITTEN %s\n", qPrintable(dir));
        return state.failures == 0 ? 0 : 1;
    }

    QFile f(dir + QStringLiteral("/observables.json"));
    if (!f.open(QIODevice::ReadOnly)) {
        std::printf("ELACOMP C-baseline FAIL cannot open %s\n", qPrintable(f.fileName()));
        std::printf("ELA_COMPAT_FAILED\n");
        return 2;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll());
    f.close();
    if (!doc.isObject()) {
        std::printf("ELACOMP C-baseline FAIL invalid JSON\n");
        std::printf("ELA_COMPAT_FAILED\n");
        return 2;
    }
    const QJsonObject base = doc.object();
    compare_group(state, "C-theme", current.value("theme").toObject(), base.value("theme").toObject());
    compare_group(state, "C-icons", current.value("icons").toObject(), base.value("icons").toObject());
    compare_group(state, "C-window", current.value("window").toObject(), base.value("window").toObject());
    compare_group(state, "C-misc", current.value("misc").toObject(), base.value("misc").toObject());

    for (int i = 0; i < 16; ++i) {
        const QString name = QStringLiteral("method_card_%1.png")
                                     .arg(i + 1, 2, 10, QLatin1Char('0'));
        const QImage cur = render_card(i);
        const QImage ref(dir + QLatin1Char('/') + name);
        double l1 = 0.0;
        double pct = 0.0;
        const bool ok = compare_png(cur, ref, &l1, &pct);
        report(state, qPrintable(QStringLiteral("C-shot-%1").arg(i + 1)), ok,
               QStringLiteral("L1=%1 pct=%2").arg(l1, 0, 'f', 3).arg(pct, 0, 'f', 3));
    }

    if (state.failures != 0) {
        std::printf("ELA_COMPAT_FAILED (%d)\n", state.failures);
        return 1;
    }
    std::printf("ELA_COMPAT_OK\n");
    return 0;
}
