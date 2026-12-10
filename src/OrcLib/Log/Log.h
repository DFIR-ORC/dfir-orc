//
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Copyright 2020 ANSSI. All Rights Reserved.
//
// Author(s): fabienfl
//

#pragma once

#include <memory>

#include "Logger.h"

//
// Threading contract
//
// - The default logger may be replaced from any thread at any time (SetDefaultLogger). A log call uses the logger
//   that was current when it started: each helper below loads the default logger once and keeps that copy alive
//   until it returns, so a concurrent replacement never destroys a logger under a running call.
// - Logger::Set and Logger::AddToDefaultFacilities are configuration calls: they are made before the logger is
//   published with SetDefaultLogger, or while no other thread logs through it.
// - Sinks serialise themselves; Logger's log counters are atomic.
//

namespace Orc {
namespace Log {

/*!
 * \brief Returns the process-wide default logger, or null when none is set.
 *
 * The result is a copy: it keeps the logger alive for as long as the caller holds it, even if another thread
 * replaces the default logger meanwhile.
 */
std::shared_ptr<Logger> DefaultLogger();

/*!
 * \brief Replaces the process-wide default logger (null disables logging through the helpers below).
 *
 * May be called from any thread at any time. The previous logger is destroyed once the last log call that loaded
 * it returns.
 */
void SetDefaultLogger(std::shared_ptr<Logger> instance);

/*!
 * \brief Returns the default logger's spdlog logger for a facility, or null when there is no default logger or no
 * logger for that facility. The result is a copy that stays valid whatever happens to the default logger later.
 */
SpdlogLogger::Ptr Get(Facility id);

template <typename... Args>
void Trace(fmt::format_string<Args...>&& fmt, Args&&... args)
{
    if (auto instance = DefaultLogger())
    {
        instance->Trace(std::forward<fmt::format_string<Args...>>(fmt), std::forward<Args>(args)...);
    }
}
template <typename... Args>
void Trace(fmt::wformat_string<Args...>&& fmt, Args&&... args)
{
    if (auto instance = DefaultLogger())
    {
        instance->Trace(std::forward<fmt::wformat_string<Args...>>(fmt), std::forward<Args>(args)...);
    }
}

template <typename... Args>
void Debug(fmt::format_string<Args...>&& fmt, Args&&... args)
{
    if (auto instance = DefaultLogger())
    {
        instance->Debug(std::forward<fmt::format_string<Args...>>(fmt), std::forward<Args>(args)...);
    }
}
template <typename... Args>
void Debug(fmt::wformat_string<Args...>&& fmt, Args&&... args)
{
    if (auto instance = DefaultLogger())
    {
        instance->Debug(std::forward<fmt::wformat_string<Args...>>(fmt), std::forward<Args>(args)...);
    }
}

template <typename... Args>
void Info(fmt::format_string<Args...>&& fmt, Args&&... args)
{
    if (auto instance = DefaultLogger())
    {
        instance->Info(std::forward<fmt::format_string<Args...>>(fmt), std::forward<Args>(args)...);
    }
}

template <typename... Args>
void Info(Log::Facility facility, fmt::format_string<Args...>&& fmt, Args&&... args)
{
    if (auto instance = DefaultLogger())
    {
        instance->Info(facility, std::forward<fmt::format_string<Args...>>(fmt), std::forward<Args>(args)...);
    }
}

template <typename... Args>
void Info(fmt::wformat_string<Args...>&& fmt, Args&&... args)
{
    if (auto instance = DefaultLogger())
    {
        instance->Info(std::forward<fmt::wformat_string<Args...>>(fmt), std::forward<Args>(args)...);
    }
}

template <typename... Args>
void Info(Log::Facility facility, fmt::wformat_string<Args...>&& fmt, Args&&... args)
{
    if (auto instance = DefaultLogger())
    {
        instance->Info(facility, std::forward<fmt::wformat_string<Args...>>(fmt), std::forward<Args>(args)...);
    }
}

template <typename... Args>
void Warn(fmt::format_string<Args...>&& fmt, Args&&... args)
{
    if (auto instance = DefaultLogger())
    {
        instance->Warn(std::forward<fmt::format_string<Args...>>(fmt), std::forward<Args>(args)...);
    }
}
template <typename... Args>
void Warn(fmt::wformat_string<Args...>&& fmt, Args&&... args)
{
    if (auto instance = DefaultLogger())
    {
        instance->Warn(std::forward<fmt::wformat_string<Args...>>(fmt), std::forward<Args>(args)...);
    }
}

template <typename... Args>
void Error(fmt::format_string<Args...>&& fmt, Args&&... args)
{
    if (auto instance = DefaultLogger())
    {
        instance->Error(std::forward<fmt::format_string<Args...>>(fmt), std::forward<Args>(args)...);
    }
}

template <typename... Args>
void Error(fmt::wformat_string<Args...>&& fmt, Args&&... args)
{
    if (auto instance = DefaultLogger())
    {
        instance->Error(std::forward<fmt::wformat_string<Args...>>(fmt), std::forward<Args>(args)...);
    }
}

template <typename... Args>
void Critical(fmt::format_string<Args...>&& fmt, Args&&... args)
{
    if (auto instance = DefaultLogger())
    {
        instance->Critical(std::forward<fmt::format_string<Args...>>(fmt), std::forward<Args>(args)...);
    }
}

template <typename... Args>
void Critical(fmt::wformat_string<Args...>&& fmt, Args&&... args)
{
    if (auto instance = DefaultLogger())
    {
        instance->Critical(std::forward<fmt::wformat_string<Args...>>(fmt), std::forward<Args>(args)...);
    }
}

inline void Flush()
{
    if (auto instance = DefaultLogger())
    {
        instance->Flush();
    }
}

}  // namespace Log
}  // namespace Orc
