// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// P4-S2：目录 JSON -> 领域视图（bridge::OpCatalog）。
// 用仓库里真实的 ops/catalog.json（路径由 CMake 注入），不是造一份假数据。

#include "dva/bridge/OpCatalog.h"

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

namespace {

int failures = 0;

void check(bool ok, const char *what)
{
    if (!ok) {
        std::printf("[FAIL] %s\n", what);
        ++failures;
        return;
    }
    std::printf("[PASS] %s\n", what);
}

std::string read_file(const char *path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

} // namespace

int main()
{
    const std::string text = read_file(DVA_CATALOG_PATH);
    check(!text.empty(), "能读到 ops/catalog.json");

    dva::bridge::OpCatalog catalog;
    std::string error;
    check(catalog.load(text, &error), "目录加载成功");
    if (!error.empty()) {
        std::printf("     error = %s\n", error.c_str());
    }
    check(catalog.size() == 28, "目录有 28 个 op（25 分析 + 3 元）");

    // 分析算子：参数名与必填性、输出个数（含 _rows/_cols 与 diagnostics）
    const dva::domain::OpSpecView *emd = catalog.find("decomp.emd.all");
    check(emd != nullptr, "能查到 decomp.emd.all");
    if (emd != nullptr) {
        check(emd->params.size() == 3, "emd.all 有 3 个参数");
        check(emd->params[0].name == "data" && emd->params[0].required, "第一个参数 data 必填");
        check(emd->params[2].name == "n" && !emd->params[2].required, "第三个参数 n 可选");
        check(emd->output_count == 11, "emd.all 有 11 个输出（3 矩阵 x 3 + t + diagnostics）");
    }

    // 元 op：没有参数、输出个数固定
    const dva::domain::OpSpecView *meta = catalog.find("engine.catalog");
    check(meta != nullptr && meta->params.empty() && meta->output_count == 1,
          "engine.catalog 无参数、1 个输出");
    check(catalog.find("engine.configure") != nullptr, "engine.configure 在目录里");
    check(catalog.find("no.such.op") == nullptr, "查不到的算子返回 nullptr");

    // G12：输出单位必须能从目录读出来，且顺序与 outputs[] 对齐
    {
        const auto *bode = catalog.output_units("spectrum.bode");
        check(bode != nullptr, "能取到 spectrum.bode 的单位声明");
        if (bode != nullptr) {
            const dva::domain::OpSpecView *spec = catalog.find("spectrum.bode");
            check(spec != nullptr && bode->size() == spec->output_count,
                  "单位声明条数 == output_count（含 diagnostics，错一格就会串位）");
            check(bode->size() == 4 && (*bode)[0].name == "freq" && (*bode)[0].unit == "Hz",
                  "bode/freq = Hz");
            check(bode->size() == 4 && (*bode)[1].unit == "dB" && (*bode)[2].unit == "deg",
                  "bode/mag_db = dB、phase_deg = deg");
            check(bode->size() == 4 && (*bode)[3].name == "diagnostics" && (*bode)[3].unit.empty()
                          && !(*bode)[3].unknown,
                  "diagnostics 补成「声明无量纲」，不是空洞");
        }
        // 无量纲输出：空串 + unknown=false（与"没声明"不是一回事）
        const auto *plan = catalog.output_units("engine.plan");
        check(plan != nullptr && (*plan)[0].unit.empty() && !(*plan)[0].unknown,
              "engine.plan/shape 声明为无量纲");
        // 显式"量纲未定"：unknown=true 且带理由
        const auto *orbit = catalog.output_units("plot.orbit");
        check(orbit != nullptr && (*orbit)[0].unknown && !(*orbit)[0].note.empty(),
              "plot.orbit/xo 显式声明量纲未定，并带理由");
        check(catalog.output_units("no.such.op") == nullptr,
              "查不到的算子 -> 单位声明返回 nullptr");
    }

    // 负向：schema_version 不对、ops 为空、坏 JSON 都要拒绝且给原因
    {
        dva::bridge::OpCatalog bad;
        std::string why;
        check(!bad.load("{\"schema_version\":2,\"ops\":[]}", &why) && !why.empty(),
              "schema_version 不对 -> 拒绝");
    }
    {
        dva::bridge::OpCatalog bad;
        std::string why;
        check(!bad.load("{\"schema_version\":1,\"ops\":[]}", &why) && !why.empty(),
              "ops 为空 -> 拒绝");
    }
    {
        dva::bridge::OpCatalog bad;
        std::string why;
        check(!bad.load("{oops}", &why) && !why.empty(), "坏 JSON -> 拒绝且诊断非空");
    }

    if (failures == 0) {
        std::printf("bridge.op_catalog: PASS\n");
        return 0;
    }
    std::printf("bridge.op_catalog: FAIL (%d)\n", failures);
    return 1;
}
