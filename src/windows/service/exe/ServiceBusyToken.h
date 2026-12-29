// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <cstddef>
#include <wil/resource.h>
#include "defs.h"

namespace wsl::windows::service {

class ServiceActivity
{
public:
    enum class Access
    {
        Shared,
        Exclusive
    };

    bool TryAcquire(Access access) noexcept
    {
        if (m_exclusive || (access == Access::Exclusive && IsBusy()))
        {
            return false;
        }

        m_exclusive = access == Access::Exclusive;
        ++m_count;
        return true;
    }

    void Release() noexcept
    {
        --m_count;
        m_exclusive = false;
    }

    bool IsBusy() const noexcept
    {
        return m_count != 0;
    }

private:
    std::size_t m_count{};
    bool m_exclusive{};
};

// The lifetime of this token indicates that the service is busy and should not be stopped.
// Must only be used from the wslservice.exe process.
class ServiceBusyToken
{
public:
    NON_COPYABLE(ServiceBusyToken);
    NON_MOVABLE(ServiceBusyToken);

    explicit ServiceBusyToken(ServiceActivity::Access access = ServiceActivity::Access::Shared);
    ~ServiceBusyToken();

    static void Initialize() noexcept;

#ifndef WSL_OFFICIAL_BUILD
    static void SignalOnExitForTest() noexcept;
#endif

private:
    static inline wil::srwlock s_lock;

    _Requires_exclusive_lock_held_(s_lock)
    static void CreateEventIfNeeded();

    _Requires_exclusive_lock_held_(s_lock)
    static void UpdateEventStateForCurrentCount();

    _Guarded_by_(s_lock) static inline ServiceActivity s_activity;

    // When this event is signaled, it means that the service is busy.
    _Guarded_by_(s_lock) static inline wil::unique_event s_busyEvent;
};

} // namespace wsl::windows::service
