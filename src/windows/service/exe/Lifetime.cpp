/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    Lifetime.cpp

Abstract:

    This file contains function definitions around client lifetime.

--*/

#include "precomp.h"
#include "Lifetime.h"

#define RETRY_TIMER_WINDOW (1000)

static bool IsSameProcess(_In_ HANDLE process1, _In_ HANDLE process2)
{
    const DWORD pid1 = GetProcessId(process1);
    THROW_LAST_ERROR_IF(pid1 == 0);

    const DWORD pid2 = GetProcessId(process2);
    THROW_LAST_ERROR_IF(pid2 == 0);

    return pid1 == pid2;
}

LifetimeManager::LifetimeManager() : m_nextClientKey(0)
{
    m_cleanupWork.reset(CreateThreadpoolWork(s_DrainRetiredCallbacks, this, nullptr));
    THROW_LAST_ERROR_IF(!m_cleanupWork);
}

LifetimeManager::~LifetimeManager()
{
    if (wil::ProcessShutdownInProgress())
    {
        return;
    }

    ClearCallbacks();
}

void LifetimeManager::ClearCallbacks()
{
    wil::unique_threadpool_wait lastCallbackWait;
    {
        std::lock_guard<std::mutex> lock(m_lock);

        // Set m_exiting to make sure no new callbacks can be scheduled.
        m_exiting = true;

        while (!m_callbackList.empty())
        {
            _RetireCallback(m_callbackList.begin());
        }

        lastCallbackWait = std::move(m_lastCallbackWait);
    }

    // Also drain registrations removed before ClearCallbacks(), including callbacks
    // that have not acquired m_lock yet. Do not cancel the cleanup work itself.
    WaitForThreadpoolWorkCallbacks(m_cleanupWork.get(), FALSE);
}

ULONG64 LifetimeManager::GetRegistrationId()
{
    std::lock_guard<std::mutex> lock(m_lock);
    THROW_IF_FAILED(ULong64Add(m_nextClientKey, 1, &m_nextClientKey));

    return m_nextClientKey;
}

bool LifetimeManager::IsAnyProcessRegistered(_In_ ULONG64 ClientKey)
{
    std::lock_guard<std::mutex> lock(m_lock);
    const auto client = _FindClient(ClientKey);
    return client != m_callbackList.end() && client->invocationId == 0;
}

void LifetimeManager::RegisterCallback(_In_ ULONG64 ClientKey, _In_ const std::function<bool(void)>& Callback, _In_opt_ HANDLE ClientProcess, _In_ CallbackTimeout Timeout)
{
    std::lock_guard<std::mutex> lock(m_lock);
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_SHUTDOWN_IN_PROGRESS), m_exiting);
    auto client = _FindClient(ClientKey);
    if (client != m_callbackList.end() && client->clientProcesses.empty() && (ClientProcess || client->invocationId != 0))
    {
        _RetireCallback(client);
        client = m_callbackList.end();
    }

    if (client == m_callbackList.end())
    {
        ClientCallback newClient{};
        newClient.callback = Callback;
        newClient.clientKey = ClientKey;
        newClient.timeout = Timeout;
        newClient.CreateTimer(s_OnTimeout, this);
        m_callbackList.emplace_back(std::move(newClient));
        client = std::prev(m_callbackList.end());
        if (!ARGUMENT_PRESENT(ClientProcess))
        {
            client->SetTimer(Timeout.initialMs);
        }
    }
    else
    {
        client->callback = Callback;
        client->timeout = Timeout;
    }

    WI_ASSERT(client != m_callbackList.end());

    if (ARGUMENT_PRESENT(ClientProcess))
    {
        const auto proc = client->FindProcess(ClientProcess);
        if (proc == client->clientProcesses.end())
        {
            OwnedProcess newProcess{};
            newProcess.process.reset(wsl::windows::common::wslutil::DuplicateHandle(ClientProcess));
            newProcess.InitializeListenForTermination(s_OnClientProcessTerminated, this);
            client->clientProcesses.emplace_back(std::move(newProcess));
            client->clientProcesses.back().ListenForTermination();
        }
    }
}

bool LifetimeManager::RemoveCallback(_In_ ULONG64 ClientKey)
{
    bool callbackFound = false;
    std::lock_guard<std::mutex> lock(m_lock);
    const auto client = _FindClient(ClientKey);
    if (client != m_callbackList.end())
    {
        _RetireCallback(client);
        callbackFound = true;
    }

    return callbackFound;
}

_Requires_lock_held_(m_lock)
void LifetimeManager::_RetireCallback(std::list<ClientCallback>::iterator Client)
{
    Client->CancelTimer();
    for (const auto& process : Client->clientProcesses)
    {
        SetThreadpoolWait(process.terminationWait.get(), nullptr, nullptr);
    }

    m_retiredCallbacks.splice(m_retiredCallbacks.end(), m_callbackList, Client);
    SubmitThreadpoolWork(m_cleanupWork.get());
}

VOID CALLBACK LifetimeManager::s_DrainRetiredCallbacks(_Inout_ PTP_CALLBACK_INSTANCE, _Inout_opt_ PVOID Context, _Inout_ PTP_WORK)
{
    try
    {
        const auto manager = static_cast<LifetimeManager*>(Context);
        std::list<ClientCallback> callbacks;
        {
            std::lock_guard<std::mutex> lock(manager->m_lock);
            callbacks.splice(callbacks.end(), manager->m_retiredCallbacks);
        }

        for (auto& callback : callbacks)
        {
            wil::unique_threadpool_timer timer{callback.timer.release()};
            for (auto& process : callback.clientProcesses)
            {
                wil::unique_threadpool_wait wait{process.terminationWait.release()};
            }
        }
    }
    CATCH_FAIL_FAST()
}

VOID CALLBACK LifetimeManager::s_OnClientProcessTerminated(_Inout_ PTP_CALLBACK_INSTANCE, _Inout_opt_ PVOID Context, _Inout_ PTP_WAIT Wait, _In_ TP_WAIT_RESULT WaitResult)
{
    UNREFERENCED_PARAMETER(WaitResult);
    WI_ASSERT(WaitResult == WAIT_OBJECT_0);

    try
    {
        const auto manager = static_cast<LifetimeManager*>(Context);
        wil::unique_threadpool_wait previousCallbackWait{};

        // Search for a callback with a matching threadpool wait.
        {
            std::list<OwnedProcess>::iterator proc;
            std::unique_lock lock(manager->m_lock);
            const auto client = std::find_if(manager->m_callbackList.begin(), manager->m_callbackList.end(), [&](ClientCallback& c) {
                proc = std::find_if(c.clientProcesses.begin(), c.clientProcesses.end(), [&Wait](const OwnedProcess& p) {
                    return (p.terminationWait.get() == Wait);
                });

                return (proc != c.clientProcesses.end());
            });

            if (client != manager->m_callbackList.end())
            {
                previousCallbackWait.reset(proc->terminationWait.release());
                previousCallbackWait.swap(manager->m_lastCallbackWait);

                // If this is the last client process, execute the callback
                // or queue a timer if a timeout was specified.
                client->clientProcesses.erase(proc);
                if (client->clientProcesses.empty())
                {
                    if (client->timeout.initialMs == 0)
                    {
                        manager->_InvokeCallback(client, lock);
                    }
                    else
                    {
                        client->SetTimer(client->timeout.initialMs);
                    }
                }
            }
        }
    }
    CATCH_LOG()
}

VOID CALLBACK LifetimeManager::s_OnTimeout(_Inout_ PTP_CALLBACK_INSTANCE, _Inout_opt_ PVOID Context, _Inout_ PTP_TIMER Timer)
{
    try
    {
        const auto manager = static_cast<LifetimeManager*>(Context);
        std::unique_lock lock(manager->m_lock);
        const auto client =
            std::find_if(manager->m_callbackList.begin(), manager->m_callbackList.end(), [Timer](const ClientCallback& entry) {
                return Timer == entry.timer.get();
            });
        if (client != manager->m_callbackList.end() && client->clientProcesses.empty() && client->invocationId == 0)
        {
            manager->_InvokeCallback(client, lock);
        }
    }
    CATCH_LOG()
}

_Requires_lock_held_(m_lock)
void LifetimeManager::_InvokeCallback(std::list<ClientCallback>::iterator Client, std::unique_lock<std::mutex>& Lock)
{
    const auto clientKey = Client->clientKey;
    const auto invocationId = ++m_nextInvocationId;
    Client->invocationId = invocationId;
    auto callback = std::move(Client->callback);

    // The callback must run without the lock. A newer registration can come and go before it returns.
    Lock.unlock();
    bool retry = false;
    try
    {
        retry = callback && !callback();
    }
    CATCH_LOG()
    Lock.lock();

    const auto current = _FindClient(clientKey);
    if (current == m_callbackList.end() || current->invocationId != invocationId)
    {
        return;
    }

    if (retry && current->timeout.retryMs != 0)
    {
        current->invocationId = 0;
        current->callback = std::move(callback);
        current->SetTimer(current->timeout.retryMs);
    }
    else
    {
        _RetireCallback(current);
    }
}

_Requires_lock_held_(m_lock)
std::list<LifetimeManager::ClientCallback>::iterator LifetimeManager::_FindClient(_In_ ULONG64 ClientKey)
{
    return std::find_if(m_callbackList.begin(), m_callbackList.end(), [&ClientKey](const ClientCallback& c) {
        return (ClientKey == c.clientKey);
    });
}

LifetimeManager::OwnedProcess::OwnedProcess()
{
}

LifetimeManager::OwnedProcess::~OwnedProcess()
{
}

LifetimeManager::OwnedProcess::OwnedProcess(OwnedProcess&& other) noexcept
{
    *this = std::move(other);
}

void LifetimeManager::OwnedProcess::operator=(OwnedProcess&& source) noexcept
{
    process = std::move(source.process);
    terminationWait = std::move(source.terminationWait);
}

void LifetimeManager::OwnedProcess::InitializeListenForTermination(_In_ PTP_WAIT_CALLBACK Callback, _In_ PVOID Context)
{
    terminationWait.reset(CreateThreadpoolWait(Callback, Context, nullptr));
    THROW_LAST_ERROR_IF(!terminationWait);
}

void LifetimeManager::OwnedProcess::ListenForTermination() const
{
    SetThreadpoolWait(terminationWait.get(), process.get(), nullptr);
}

LifetimeManager::ClientCallback::ClientCallback()
{
}

LifetimeManager::ClientCallback::~ClientCallback()
{
}

LifetimeManager::ClientCallback::ClientCallback(ClientCallback&& other) noexcept
{
    *this = std::move(other);
}

void LifetimeManager::ClientCallback::operator=(ClientCallback&& source) noexcept
{
    timer = std::move(source.timer);
    clientKey = source.clientKey;
    invocationId = source.invocationId;
    callback = std::move(source.callback);
    timeout = source.timeout;
    clientProcesses = std::move(source.clientProcesses);
}

void LifetimeManager::ClientCallback::CancelTimer() const
{
    SetThreadpoolTimer(timer.get(), nullptr, 0, 0);
}

void LifetimeManager::ClientCallback::CreateTimer(_In_ PTP_TIMER_CALLBACK Callback, _In_ PVOID Context)
{
    timer.reset(CreateThreadpoolTimer(Callback, Context, nullptr));
    THROW_LAST_ERROR_IF(!timer);
}

std::list<LifetimeManager::OwnedProcess>::iterator LifetimeManager::ClientCallback::FindProcess(_In_ HANDLE Process)
{
    return std::find_if(clientProcesses.begin(), clientProcesses.end(), [&Process](const OwnedProcess& p) {
        return IsSameProcess(Process, p.process.get());
    });
}

void LifetimeManager::ClientCallback::SetTimer(_In_ DWORD DueTimeMs) const
{
    FILETIME dueTime = wil::filetime::from_int64(static_cast<ULONGLONG>(-1 * wil::filetime_duration::one_millisecond * DueTimeMs));
    SetThreadpoolTimer(timer.get(), &dueTime, 0, RETRY_TIMER_WINDOW);
}
