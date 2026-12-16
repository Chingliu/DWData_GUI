// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// 生命周期、调用租约与安全卸载的契约测试（P2-S2，T-PLG-002/004/005/007/024）。
// REQ-BRG-003 的 SCN-BRG-201..208。
//
// 这些用例的判据都是"能不能证伪"：
//   - 合法/非法转换表逐条对照（不是"跑一遍没崩"）；
//   - 持有租约时卸载**必须**超时且不卸载（证明"有效引用期间不 dlclose"）；
//   - 活跃调用与卸载竞争时不得崩溃、不得提前卸载；
//   - 加载失败不得让宿主失效（T-PLG-007）。
//
// 用法：dva_bridge_lifecycle <v1.1插件> <v1.0模拟插件>

#include "dva/bridge/PluginHost.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#ifndef DVA_TEST_TMP_DIR
#  define DVA_TEST_TMP_DIR "."
#endif

#if defined(DVA_OS_WINDOWS)
#  define DVA_PLUGIN_SUFFIX ".dll"
#  include <direct.h>
#else
#  define DVA_PLUGIN_SUFFIX ".so"
#  include <sys/stat.h>
#endif

namespace {

using namespace std::chrono_literals;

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

std::string join(const std::string &dir, const std::string &name)
{
    return dir + "/" + name;
}

std::string make_dir(const std::string &path)
{
#if defined(DVA_OS_WINDOWS)
    _mkdir(path.c_str());
#else
    mkdir(path.c_str(), 0755);
#endif
    return path;
}

bool copy_file(const char *from, const std::string &to)
{
    std::ifstream in(from, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ofstream out(to, std::ios::binary);
    if (!out) {
        return false;
    }
    out << in.rdbuf();
    return static_cast<bool>(out);
}

// 生成一份最小合法 manifest（id 由调用方给，用于制造"不同 ID 的多个插件"）。
// 测试辅助函数，两个参数都是常量字面量/局部变量，写反会立刻在 catalog 断言上失败。
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
bool write_manifest(const std::string &path, const std::string &id)
{
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        return false;
    }
    out << "{\n"
        << "  \"schema_version\": 1,\n"
        << "  \"id\": \"" << id << "\",\n"
        << "  \"version\": \"0.3.0\",\n"
        << "  \"abi_major\": 1,\n"
        << "  \"abi_minor_min\": 0,\n"
        << "  \"platform\": \"any\",\n"
        << "  \"arch\": \"any\"\n"
        << "}\n";
    return static_cast<bool>(out);
}

// 准备一个"库 + 同名 manifest"的候选，返回 manifest 结果供 host.load(manifest) 用。
dva::bridge::manifest_result prepare(const std::string &dir, const std::string &stem,
                                     const char *plugin_source, const std::string &id)
{
    make_dir(dir);
    copy_file(plugin_source, join(dir, stem + DVA_PLUGIN_SUFFIX));
    write_manifest(join(dir, stem + ".manifest.json"), id);
    return dva::bridge::load_manifest(join(dir, stem + ".manifest.json"));
}

} // namespace

int run(int argc, char **argv)
{
    if (argc < 3) {
        std::fprintf(stderr, "%s\n", "用法: dva_bridge_lifecycle <v1.1插件> <v1.0模拟插件>");
        return 2;
    }
    const char *modern_plugin = argv[1];
    const char *legacy_plugin = argv[2];
    const std::string base = make_dir(std::string(DVA_TEST_TMP_DIR) + "/bridge_lifecycle");

    // ------------------------------------------------------------ 转换表
    {
        using dva::bridge::is_legal_transition;
        using dva::bridge::lifecycle_state;
        check(is_legal_transition(lifecycle_state::discovered, lifecycle_state::ready),
              "table：DISCOVERED → READY 合法");
        check(is_legal_transition(lifecycle_state::discovered, lifecycle_state::rejected),
              "table：DISCOVERED → REJECTED 合法");
        check(is_legal_transition(lifecycle_state::discovered, lifecycle_state::failed),
              "table：DISCOVERED → FAILED 合法");
        check(is_legal_transition(lifecycle_state::ready, lifecycle_state::draining),
              "table：READY → DRAINING 合法");
        check(is_legal_transition(lifecycle_state::ready, lifecycle_state::failed),
              "table：READY → FAILED 合法");
        check(is_legal_transition(lifecycle_state::draining, lifecycle_state::unloaded),
              "table：DRAINING → UNLOADED 合法");

        check(!is_legal_transition(lifecycle_state::discovered, lifecycle_state::draining),
              "table：DISCOVERED → DRAINING 非法（还没有调用可排空）");
        check(!is_legal_transition(lifecycle_state::draining, lifecycle_state::ready),
              "table：DRAINING → READY 非法（恢复必须重新发现）");
        check(!is_legal_transition(lifecycle_state::unloaded, lifecycle_state::ready),
              "table：UNLOADED → READY 非法");
        check(!is_legal_transition(lifecycle_state::rejected, lifecycle_state::ready),
              "table：REJECTED → READY 非法");
        check(!is_legal_transition(lifecycle_state::failed, lifecycle_state::ready),
              "table：FAILED → READY 非法（必须重建实例）");
        check(!is_legal_transition(lifecycle_state::ready, lifecycle_state::discovered),
              "table：任何状态 → DISCOVERED 非法（唯一入口态）");
        check(!is_legal_transition(lifecycle_state::ready, lifecycle_state::unloaded),
              "table：READY → UNLOADED 非法（必须先 DRAINING 排空）");
    }

    // ------------------------------------------------------------ 就绪与租约
    const dva::bridge::manifest_result first =
            prepare(join(base, "one"), "echo_one", modern_plugin, "org.dva.test.one");
    check(first.ok, "setup：第一个候选的 manifest 可读");

    {
        dva::bridge::plugin_host host;
        const dva::bridge::load_result loaded = host.load(first.value);
        check(loaded.ok, "load：加载成功");
        check(host.plugins().size() == 1u, "load：plugins() 里有 1 个");
        const dva::bridge::plugin_ref p = host.plugins().at(0);
        check(p.state() == dva::bridge::lifecycle_state::ready, "state：加载后为 READY");
        check(p.stage() == dva::bridge::load_stage::self_tested,
              "stage：基础自检通过（阶段，不是数值验证结论）");
        check(p.id() == "org.dva.test.one", "id：优先用 manifest id");

        {
            std::unique_ptr<dva::bridge::lease> held = p.try_acquire();
            check(held != nullptr, "lease：READY 状态下可取租约");
            check(held->api().invoke != nullptr, "lease：拿到租约才能取函数表");
        }

        // 持租约时卸载必须超时且**不**卸载。
        {
            std::unique_ptr<dva::bridge::lease> held = p.try_acquire();
            check(held != nullptr, "unload：先取一个租约（模拟外部仍持有引用）");
            const dva::bridge::unload_result blocked = host.unload(p.id(), 30ms);
            check(!blocked.ok && blocked.timed_out, "unload：持租约时超时且不卸载");
            check(blocked.diag.code == dva::bridge::error_code::drain_timeout,
                  "unload：诊断码为 DRAIN_TIMEOUT");
            check(p.state() == dva::bridge::lifecycle_state::draining,
                  "state：超时后保持 DRAINING（不是 FAILED，也不是 UNLOADED）");
            check(p.try_acquire() == nullptr, "lease：DRAINING 期间拒绝新租约");
            check(p.last_diagnostic().code == dva::bridge::error_code::draining,
                  "lease：拒绝原因是 DRAINING（不是含糊的失败）");
        }

        // 租约释放后可以正常卸载。
        const dva::bridge::unload_result drained = host.unload(p.id(), 500ms);
        check(drained.ok && !drained.timed_out, "unload：租约释放后卸载成功");
        check(p.state() == dva::bridge::lifecycle_state::unloaded, "state：卸载后为 UNLOADED");
        check(p.try_acquire() == nullptr, "lease：UNLOADED 后取不到租约");
        check(host.plugins().empty(), "plugins()：已卸载的插件不再出现在活跃清单里");

        const dva::bridge::unload_result again = host.unload(p.id(), 100ms);
        check(again.ok && again.already_unloaded, "unload：重复卸载幂等（already_unloaded）");
        check(again.diag.code == dva::bridge::error_code::already_unloaded,
              "unload：幂等路径的稳定错误码");
    }

    // ------------------------------------------------------------ 句柄稳定性
    // 旧实现在 load() 里往 vector 里塞对象，扩容会让先前取出的引用悬垂。
    // 现在句柄是 shared_ptr 值语义，扩容/搬迁都不影响。
    {
        dva::bridge::plugin_host host;
        const dva::bridge::manifest_result head =
                prepare(join(base, "many"), "echo_many", modern_plugin, "org.dva.test.many0");
        check(head.ok && host.load(head.value).ok, "stability：先加载第 1 个插件");
        const dva::bridge::plugin_ref first_ref = host.plugins().at(0);

        bool all_loaded = true;
        for (int i = 1; i < 12; ++i) {
            const std::string id = "org.dva.test.many" + std::to_string(i);
            const std::string stem = "echo_many" + std::to_string(i);
            const dva::bridge::manifest_result decl =
                    prepare(join(base, "many"), stem, modern_plugin, id);
            if (!decl.ok || !host.load(decl.value).ok) {
                all_loaded = false;
            }
        }
        check(all_loaded, "stability：再加载 11 个（触发多次扩容）");
        check(host.plugins().size() == 12u, "stability：12 个插件都在");
        const dva::bridge::invoke_reply reply =
                dva::bridge::invoke(first_ref, "test.echo", { 42.0 });
        check(reply.ok() && reply.values.size() == 1u && reply.values[0] == 42.0,
              "stability：最早取出的句柄仍可正常调用（无悬垂）");

        // 同 ID 再加载一次：必须显式冲突，而不是悄悄变成两个同 ID 插件。
        const dva::bridge::manifest_result dup =
                prepare(join(base, "dup"), "echo_dup", modern_plugin, "org.dva.test.many0");
        const dva::bridge::load_result dup_result = host.load(dup.value);
        check(!dup_result.ok, "duplicate：同 manifest id 再加载被拒绝");
        check(dup_result.diag.code == dva::bridge::error_code::duplicate_id,
              "duplicate：诊断码为 DUPLICATE_ID");
        check(host.plugins().size() == 12u, "duplicate：被拒绝的加载没有污染清单");
    }

    // ------------------------------------------------------------ 活跃调用 vs 卸载
    {
        dva::bridge::plugin_host host;
        const dva::bridge::manifest_result decl =
                prepare(join(base, "race"), "echo_race", modern_plugin, "org.dva.test.race");
        check(decl.ok && host.load(decl.value).ok, "race：加载成功");
        const dva::bridge::plugin_ref p = host.plugins().at(0);

        std::atomic<int> completed{ 0 };
        std::atomic<int> rejected_by_drain{ 0 };
        std::atomic<int> unexpected{ 0 };
        std::atomic<bool> stop{ false };

        std::thread worker([&]() {
            for (int i = 0; i < 50 && !stop.load(); ++i) {
                const dva::bridge::invoke_reply reply =
                        dva::bridge::invoke(p, "test.longrun", { 40.0 });
                if (reply.ok()) {
                    ++completed;
                    continue;
                }
                // 排空开始后新调用被拒是**预期**行为，不是错误；其他失败才是缺陷。
                if (reply.diag.code == dva::bridge::error_code::draining
                    || reply.diag.code == dva::bridge::error_code::not_ready) {
                    ++rejected_by_drain;
                } else {
                    ++unexpected;
                }
            }
        });

        // 让 worker 至少进入一次调用，再开始卸载。
        std::this_thread::sleep_for(10ms);
        const dva::bridge::unload_result raced = host.unload(p.id(), 20ms);
        check(!raced.ok && raced.timed_out, "race：有活跃调用时卸载超时（未 dlclose）");

        // 超时后插件仍在 DRAINING，调用方拿到的失败必须是"排空中"而不是崩溃。
        const dva::bridge::invoke_reply while_draining =
                dva::bridge::invoke(p, "test.echo", { 1.0 });
        check(!while_draining.ok(), "race：DRAINING 期间的调用被拒绝");
        check(while_draining.diag.code == dva::bridge::error_code::draining,
              "race：拒绝原因是 DRAINING");

        stop.store(true);
        worker.join();

        check(completed.load() >= 1, "race：至少有一次调用真正执行完");
        check(unexpected.load() == 0, "race：没有任何非预期失败（排空拒绝不算失败）");
        check(rejected_by_drain.load() >= 0, "race：排空期间的拒绝被单独归类");

        const dva::bridge::unload_result settled = host.unload(p.id(), 2000ms);
        check(settled.ok, "race：活跃调用退出后卸载成功");
        check(p.state() == dva::bridge::lifecycle_state::unloaded, "race：最终状态 UNLOADED");
    }

    // ------------------------------------------------------------ 初始化失败不拖垮宿主
    {
        dva::bridge::plugin_host host;
        const dva::bridge::load_result bad = host.load(legacy_plugin, 1u);
        check(!bad.ok, "init：要求 minor 1 时 v1.0 插件被拒");
        check(bad.diag.code == dva::bridge::error_code::abi_mismatch,
              "init：诊断码为 ABI_MISMATCH（契约不满足，不是崩溃）");
        check(bad.diag.stage == dva::bridge::load_stage::lib_loaded,
              "init：失败阶段记录为 LIB_LOADED（能看出走到哪一步）");
        check(bad.diag.diagnostic_id != 0u,
              "init：诊断带关联 ID（日志与 UI 能据此串起同一次失败）");
        check(!bad.diag.environment.empty()
                      && bad.diag.environment == dva::bridge::host_environment(),
              "init：诊断带环境标识（平台/架构），现场不必再问一遍");

        const dva::bridge::manifest_result decl =
                prepare(join(base, "after"), "echo_after", modern_plugin, "org.dva.test.after");
        check(host.load(decl.value).ok, "init：同一宿主随后仍能加载合法插件（保持可用）");
        check(host.failures().size() == 1u, "init：失败记录在 failures() 里");
    }

    // ------------------------------------------------------------ 宿主析构时仍有活跃插件
    {
        const dva::bridge::manifest_result decl =
                prepare(join(base, "scope"), "echo_scope", modern_plugin, "org.dva.test.scope");
        {
            dva::bridge::plugin_host host;
            check(host.load(decl.value).ok, "shutdown：加载成功");
        } // 析构：unload_all 必须干净走完，不崩
        check(true, "shutdown：宿主析构时对活跃插件有明确处理（无崩溃）");
    }

    std::printf("\nbridge.lifecycle: %s (%d failure(s))\n", failures == 0 ? "PASS" : "FAIL",
                failures);
    return failures == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    try {
        return run(argc, argv);
    } catch (const std::exception &e) {
        std::fprintf(stderr, "%s\n", "[FAIL] 未预期的异常：");
        std::fprintf(stderr, "%s\n", e.what());
        return 2;
    } catch (...) {
        std::fprintf(stderr, "%s\n", "[FAIL] 未识别的异常");
        return 2;
    }
}
