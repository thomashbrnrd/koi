// nxnative: stands in for eden's src/common/logging.h (the emulator's log backend is not vendored). The translator's
// warnings become notes of the translation in progress (tools/nxshader/nxshader.cpp nx_note), debug and trace
// messages are dropped. The enum formatter is eden's, unchanged: the translator formats enum classes in its messages.
#pragma once

#include <algorithm>
#include <string>
#include <type_traits>
#include <fmt/ranges.h>

#include "common/swap.h"

#if FMT_VERSION >= 80100
template <typename T>
struct fmt::formatter<T, std::enable_if_t<std::is_enum_v<T>, char>>
    : formatter<std::underlying_type_t<T>> {
    template <typename FormatContext>
    auto format(const T& value, FormatContext& ctx) const -> decltype(ctx.out()) {
        return fmt::formatter<std::underlying_type_t<T>>::format(
            static_cast<std::underlying_type_t<T>>(value), ctx);
    }
};
#endif

template <typename T, typename U>
struct fmt::formatter<SwapStructT<T, U>> {
    constexpr auto parse(format_parse_context& ctx) {
        return ctx.begin();
    }
    template <typename FormatContext>
    auto format(const SwapStructT<T, U>& reg, FormatContext& ctx) const {
        return fmt::format_to(ctx.out(), "{}", T(reg));
    }
};

namespace Common::Log {
enum class Level : unsigned char { Trace, Debug, Info, Warning, Error, Critical };

void NxNote(Level level, std::string message);  // (tools/nxshader/nxshader.cpp)

template <typename... Args>
void FmtLogMessage(Level level, fmt::format_string<Args...> format, Args&&... args) {
    NxNote(level, fmt::format(format, std::forward<Args>(args)...));
}
} // namespace Common::Log

#define LOG_TRACE(log_class, ...) (void(0))
#define LOG_DEBUG(log_class, ...) (void(0))
#define LOG_INFO(log_class, ...) (void(0))
#define LOG_WARNING(log_class, ...) ::Common::Log::FmtLogMessage(::Common::Log::Level::Warning, __VA_ARGS__)
#define LOG_ERROR(log_class, ...) ::Common::Log::FmtLogMessage(::Common::Log::Level::Error, __VA_ARGS__)
#define LOG_CRITICAL(log_class, ...) ::Common::Log::FmtLogMessage(::Common::Log::Level::Critical, __VA_ARGS__)
