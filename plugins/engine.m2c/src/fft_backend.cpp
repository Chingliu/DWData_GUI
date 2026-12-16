// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Chingliu
//
// FFT 后端选择。见 fft_backend.h 的分层说明。
//
// 覆盖规格：REQ-ANA-008（引擎元算子）

#include "fft_backend.h"

#if DVA_ENGINE_WITH_M2C

#  include "core/core.hpp"
#  include "m2c/m2c.hpp"

#  include <atomic>
#  include <cstdlib>
#  include <cstring>

namespace dva {
namespace engine {

namespace {

// 三层优先级（ADR-0009 决策 2）：宿主配置 > 环境变量 DVA_FFT_BACKEND > 编译期默认。
//
// 为什么环境变量排在编译期默认之前：同一份交付二进制要在不同现场用不同后端
// （例如某台机器 FFTW 有兼容问题），改环境变量不用重编。
//
// 懒解析：第一次真正需要知道后端时才读环境变量。dlopen 时就改进程全局状态太早——
// 宿主可能还没设置好环境，而且"没被问过就先有答案"会让 diagnostics 难以解释。
enum class BackendChoice { kUnset, kPocketfft, kFftw };
std::atomic<int> g_backend_choice{static_cast<int>(BackendChoice::kUnset)};

m2c::detail::FftBackend build_default_backend()
{
#if M2C_FFT_DEFAULT_FFTW
    return m2c::detail::FftBackend::kFftw;
#else
    return m2c::detail::FftBackend::kPocketfft;
#endif
}

m2c::detail::FftBackend choice_to_backend(int choice)
{
    return choice == static_cast<int>(BackendChoice::kFftw) ? m2c::detail::FftBackend::kFftw
                                                            : m2c::detail::FftBackend::kPocketfft;
}

int backend_to_choice(m2c::detail::FftBackend backend)
{
    return static_cast<int>(backend == m2c::detail::FftBackend::kFftw ? BackendChoice::kFftw
                                                                      : BackendChoice::kPocketfft);
}

// 字符串 -> m2c 的后端枚举。定义放在匿名命名空间里、且在 effective_backend_name 之前：
//   1. C++ 不做前向查找，顺序反了调用方看不到它；
//   2. **必须与调用方在同一个命名空间**——只在匿名空间里声明、在 dva::engine 里定义，
//      会变成两个同名同签名的不同函数，两个都可见时调用点直接炸 C2668（2026-10-25 实测）。
// 名字与对外的 parse_backend_name 故意不同：一个吐枚举、一个吐名字，
// 靠重载区分既难读又容易踩上面的坑。
bool parse_backend_enum(std::string_view text, m2c::detail::FftBackend *out)
{
    if (text == "pocketfft") {
        *out = m2c::detail::FftBackend::kPocketfft;
        return true;
    }
    if (text == "fftw") {
        *out = m2c::detail::FftBackend::kFftw;
        return true;
    }
    return false;
}

}  // namespace

const char *effective_backend_name()
{
    const int choice = g_backend_choice.load(std::memory_order_relaxed);
    if (choice != static_cast<int>(BackendChoice::kUnset)) {
        return m2c::detail::fft_backend_name(choice_to_backend(choice));
    }
    m2c::detail::FftBackend from_env = build_default_backend();
    if (const char *env = std::getenv("DVA_FFT_BACKEND"); env != nullptr && env[0] != '\0') {
        m2c::detail::FftBackend parsed = build_default_backend();
        if (parse_backend_enum(env, &parsed)) {
            from_env = parsed;
        }
        // 环境变量写错**不报错**：它是部署侧的便利入口，拼错时静默用默认值，
        // 并由 diagnostics.fft_backend 让实际用的那个可见——报错会让整个分析跑不了，
        // 而"用了默认后端"是完全可接受的降级。
    }
    m2c::detail::set_fft_backend(from_env);
    return m2c::detail::fft_backend_name(from_env);
}

bool parse_backend_name(std::string_view text, const char **out)
{
    m2c::detail::FftBackend parsed = build_default_backend();
    if (!parse_backend_enum(text, &parsed)) {
        return false;
    }
    *out = m2c::detail::fft_backend_name(parsed);
    return true;
}

bool select_backend(std::string_view text, const char **out)
{
    m2c::detail::FftBackend requested = build_default_backend();
    if (!parse_backend_enum(text, &requested)) {
        return false;
    }
    // 幂等由调用方负责语义（配成当前值仍返回 OK）；这里只负责落地。
    g_backend_choice.store(backend_to_choice(requested), std::memory_order_relaxed);
    m2c::detail::set_fft_backend(requested);
    *out = m2c::detail::fft_backend_name(requested);
    return true;
}

}  // namespace dva
}  // namespace engine

#endif  // DVA_ENGINE_WITH_M2C
