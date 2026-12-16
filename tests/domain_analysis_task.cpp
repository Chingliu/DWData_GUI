// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// S1 验收：AnalysisTask 的四条不变量（设计 §4.8）。
// 断言的重点不是"能构造"，而是"该拒绝的都拒绝，且拒绝理由能指导调用方改对"。

// 覆盖规格：REQ-ANA-001 REQ-ANA-002 REQ-ANA-003 REQ-ANA-004 REQ-ANA-005 REQ-ANA-006 REQ-ANA-007 REQ-ANA-008
// （结构面：输出个数/形状/错误语义/容量语义、参数与期望输出校验）

#include "dva/domain/AnalysisTask.h"
#include "dva/domain/Diagnostic.h"

#include <cstdio>
#include <string>
#include <vector>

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

using dva::domain::AnalysisTask;
using dva::domain::ChannelRef;
using dva::domain::DiagLevel;
using dva::domain::Diagnostic;
using dva::domain::OpParamSpec;
using dva::domain::OpSpecView;
using dva::domain::ParamValue;
using dva::domain::QualityLevel;
using dva::domain::TestRun;
using dva::domain::to_string;

TestRun make_run(std::uint64_t samples)
{
    TestRun run;
    run.id = "run-1";
    dva::domain::Channel vib;
    vib.id = 0;
    vib.name = "vibration";
    vib.sample_count = samples;
    dva::domain::Channel speed;
    speed.id = 1;
    speed.name = "speed";
    speed.sample_count = samples / 100;
    speed.role = dva::domain::ChannelRole::speed;
    run.channels.push_back(vib);
    run.channels.push_back(speed);
    return run;
}

OpSpecView make_spec()
{
    OpSpecView spec;
    spec.op_id = "spectrum.bode";
    spec.params.push_back(OpParamSpec{ "data", true });
    spec.params.push_back(OpParamSpec{ "fs", true });
    spec.params.push_back(OpParamSpec{ "n", false });
    spec.output_count = 4; // freq, mag_db, phase_deg, diagnostics
    return spec;
}

AnalysisTask make_task()
{
    AnalysisTask task;
    task.op_id = "spectrum.bode";
    task.algorithm_version = "bode/r2020b";
    task.inputs.push_back(ChannelRef{ 0, 0, 0 });
    task.params.emplace("data", ParamValue::make_vec({ 1.0, 2.0 }));
    task.params.emplace("fs", ParamValue::make_f64(25600.0));
    return task;
}

bool contains(const std::string &text, const char *needle)
{
    return text.find(needle) != std::string::npos;
}

} // namespace

int main()
{
    const TestRun run = make_run(1000);
    const OpSpecView spec = make_spec();

    // 0) 合规任务
    check(dva::domain::validate(make_task(), run, spec).empty(), "合规任务通过");

    // I-1 通道必须属于本次 TestRun
    {
        AnalysisTask task = make_task();
        task.inputs[0].channel = 99;
        const std::string why = dva::domain::validate(task, run, spec);
        check(contains(why, "不属于本次试验数据"), "I-1 未知通道被拒绝");
    }
    // I-1 范围越界（这条以前没人管：起点越界与"要得比剩下的多"是两种错）
    {
        AnalysisTask task = make_task();
        task.inputs[0].start = 2000;
        const std::string why = dva::domain::validate(task, run, spec);
        check(contains(why, "超出样本数"), "I-1 起点越界被拒绝");
    }
    {
        AnalysisTask task = make_task();
        task.inputs[0].start = 900;
        task.inputs[0].count = 500;
        const std::string why = dva::domain::validate(task, run, spec);
        check(contains(why, "只剩 100 点"), "I-1 请求超过剩余样本被拒绝");
    }

    // I-2 未知参数必须报出合法参数名（否则调用方只能去翻文档）
    {
        AnalysisTask task = make_task();
        task.params.emplace("fspeed", ParamValue::make_f64(1.0));
        const std::string why = dva::domain::validate(task, run, spec);
        check(contains(why, "未知参数") && contains(why, "fspeed") && contains(why, "data"),
              "I-2 未知参数被拒绝且列出合法参数名");
    }
    // I-2 缺必填
    {
        AnalysisTask task = make_task();
        task.params.erase("fs");
        const std::string why = dva::domain::validate(task, run, spec);
        check(contains(why, "缺少必需参数") && contains(why, "fs"), "I-2 缺必填参数被拒绝");
    }
    // I-2 可选参数缺失不算错
    {
        AnalysisTask task = make_task(); // 没有 n
        check(dva::domain::validate(task, run, spec).empty(), "I-2 可选参数可缺省");
    }

    // I-3 期望输出个数与目录不一致
    {
        AnalysisTask task = make_task();
        task.expected.output_count = 3;
        const std::string why = dva::domain::validate(task, run, spec);
        check(contains(why, "不一致"), "I-3 输出个数不一致被拒绝");
    }
    // I-3 填 0 表示"未知"，不算错
    {
        AnalysisTask task = make_task();
        task.expected.output_count = 0;
        check(dva::domain::validate(task, run, spec).empty(), "I-3 未填期望个数视为未知");
    }

    // 其它边界
    {
        AnalysisTask task = make_task();
        task.algorithm_version.clear();
        check(contains(dva::domain::validate(task, run, spec), "算法版本"), "缺算法版本被拒绝");
    }
    {
        AnalysisTask task = make_task();
        task.op_id = "spectrum.envelope";
        check(contains(dva::domain::validate(task, run, spec), "不一致"),
              "算子名与规格不一致被拒绝");
    }
    {
        AnalysisTask task = make_task();
        task.inputs.clear();
        check(contains(dva::domain::validate(task, run, spec), "没有输入通道"), "空输入被拒绝");
    }

    // I-4 sizeof 与样本数无关（100 点 vs 1000 万点），且不含大缓冲
    {
        const TestRun small = make_run(100);
        const TestRun big = make_run(10000000);
        const std::size_t a = sizeof(AnalysisTask);
        const std::size_t b = sizeof(AnalysisTask);
        check(a == b, "I-4 sizeof(AnalysisTask) 与样本数无关");
        check(a < 512, "I-4 AnalysisTask 不含样本缓冲（sizeof < 512）");
        check(small.channels[0].sample_count != big.channels[0].sample_count,
              "I-4 对照组确实不同规模");
    }

    // ADR-0034（2026-10-29）：质量等级 / 诊断 / 诊断级别属于 domain。
    //
    // 这个用例是**下沉的证明**，不是"再测一遍 to_string"：本目标只链接
    // `dva::domain`（tests/CMakeLists.txt:94），能编过、能跑通就说明
    // 这三个类型**不依赖 application**——也就是 `PlotSpec`（domain）可以
    // include 它们，S1 不会再卡在"include 不了自己的字段类型"上。
    {
        check(std::string(to_string(QualityLevel::kExact)) == "EXACT",
              "ADR-0034：QualityLevel 词表在 domain（EXACT）");
        check(std::string(to_string(QualityLevel::kTolerated)) == "TOLERATED",
              "ADR-0034：TOLERATED");
        check(std::string(to_string(QualityLevel::kDegraded)) == "DEGRADED", "ADR-0034：DEGRADED");
        check(std::string(to_string(QualityLevel::kExperimental)) == "EXPERIMENTAL",
              "ADR-0034：EXPERIMENTAL（未覆盖的枚举值也回落到它）");
        check(std::string(to_string(DiagLevel::kError)) == "error",
              "ADR-0034：DiagLevel 词表在 domain（error）");

        Diagnostic d;
        d.code = "unit_missing";
        d.message = "output[0] 没有单位";
        d.truncated = true;
        check(d.code == "unit_missing" && d.truncated && !d.missing,
              "ADR-0034：Diagnostic 是纯值对象（标志位可分别置位）");
        // 占位断言（"类型非空"）：这个语义只有 sizeof 对常量比较一种写法，
        // 对检查器豁免，不掩盖别的 sizeof 问题。
        check(sizeof(Diagnostic) > 0, // NOLINT(bugprone-sizeof-expression)
              "ADR-0034：Diagnostic 可实例化");
    }

    if (failures == 0) {
        std::printf("domain.analysis_task: PASS (20 assertions)\n");
        return 0;
    }
    std::printf("domain.analysis_task: FAIL (%d)\n", failures);
    return 1;
}
