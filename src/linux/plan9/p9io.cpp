// Copyright (C) Microsoft Corporation. All rights reserved.
#include "precomp.h"
#include <linux/vm_sockets.h>
#include "p9io.h"

#ifndef TEMP_FAILURE_RETRY
#define TEMP_FAILURE_RETRY(expression) \
    (__extension__({ \
        long int __result; \
        do \
            __result = (long int)(expression); \
        while (__result == -1L && errno == EINTR); \
        __result; \
    }))
#endif

namespace p9fs {

EpollWatcher g_Watcher;

class PosixFileIo final : public IFileIo
{
public:
    Task<IoResult> ReadAsync(int fd, std::uint64_t offset, gsl::span<gsl::byte> buffer, CancelToken& token) override;
    Task<IoResult> WriteAsync(int fd, std::uint64_t offset, gsl::span<const gsl::byte> buffer, CancelToken& token) override;

private:
    struct Operation final : public ICancellable
    {
        aiocb ControlBlock;
        IoResult Result;
        std::coroutine_handle<> Coroutine{};
        std::atomic<bool> DoneOrCoroutine{false};

        void Cancel() override
        {
            aio_cancel(ControlBlock.aio_fildes, &ControlBlock);
        }
    };

    struct Awaiter
    {
        Operation& m_Operation;
        CancelToken& m_Token;

        bool await_ready() const
        {
            return m_Operation.DoneOrCoroutine;
        }

        bool await_suspend(std::coroutine_handle<> handle)
        {
            WI_ASSERT(m_Operation.Coroutine == nullptr);

            m_Operation.Coroutine = handle;
            if (m_Operation.DoneOrCoroutine.exchange(true))
            {
                return false;
            }

            return true;
        }

        IoResult await_resume() const
        {
            m_Token.Unregister();
            return m_Operation.Result;
        }
    };

    template <class T>
    static Awaiter Issue(int fd, Operation& operation, CancelToken& token, T&& func)
    {
        if (PreIssue(fd, operation, token))
        {
            IoResult result;
            try
            {
                result = func(operation.ControlBlock);
            }
            catch (...)
            {
                token.Unregister();
                throw;
            }

            PostIssue(operation, token, result);
        }

        return Awaiter{operation, token};
    }

    static void Callback(sigval value);
    static bool PreIssue(int fd, Operation& operation, CancelToken& token);
    static void PostIssue(Operation& operation, CancelToken& token, IoResult result);
};

std::unique_ptr<IFileIo> CreateFileIo()
{
    return std::make_unique<PosixFileIo>();
}

void PosixFileIo::Callback(sigval value)
{
    const auto operation = static_cast<Operation*>(value.sival_ptr);
    auto error = aio_error(&operation->ControlBlock);
    if (error == EINPROGRESS)
    {
        return;
    }
    auto bytesTransferred = aio_return(&operation->ControlBlock);

    operation->Result = {-error, error == 0 ? static_cast<size_t>(bytesTransferred) : 0};
    if (!operation->DoneOrCoroutine.exchange(true))
    {
        return;
    }

    // TODO: Can we use this thread to resume the coroutine?
    g_Scheduler.Schedule(operation->Coroutine);
}

bool PosixFileIo::PreIssue(int fd, Operation& operation, CancelToken& token)
{
    // Register the IO for cancellation.
    operation.ControlBlock = {};
    operation.ControlBlock.aio_fildes = fd;
    operation.ControlBlock.aio_sigevent.sigev_notify = SIGEV_THREAD;
    operation.ControlBlock.aio_sigevent.sigev_notify_function = Callback;
    operation.ControlBlock.aio_sigevent.sigev_value.sival_ptr = &operation;
    if (token.Register(operation))
    {
        return true;
    }

    // The operation has already been cancelled. Don't even issue the IO.
    operation.Result = {-ECANCELED, 0};
    operation.DoneOrCoroutine = true;
    return false;
}

void PosixFileIo::PostIssue(Operation& operation, CancelToken& token, IoResult result)
{
    if (result.Error != 0)
    {
        // The IO completed synchronously.
        operation.Result = result;
        operation.DoneOrCoroutine = true;

        WI_ASSERT(operation.Coroutine == nullptr);
    }
    else if (token.Cancelled())
    {
        // The IO did not complete synchronously, but the operation has been
        // cancelled. Depending on when the cancel occurred, the IO may not have
        // been cancelled, so cancel it now.
        aio_cancel(operation.ControlBlock.aio_fildes, &operation.ControlBlock);
    }
}

Task<IoResult> PosixFileIo::ReadAsync(int fd, std::uint64_t offset, gsl::span<gsl::byte> buffer, CancelToken& token)
{
    Operation operation;
    co_return co_await Issue(fd, operation, token, [&](aiocb& cb) -> IoResult {
        cb.aio_buf = buffer.data();
        cb.aio_nbytes = buffer.size();
        cb.aio_offset = offset;
        if (aio_read(&cb) < 0)
        {
            return {-errno, 0};
        }

        return {};
    });
}

Task<IoResult> PosixFileIo::WriteAsync(int fd, std::uint64_t offset, gsl::span<const gsl::byte> buffer, CancelToken& token)
{
    Operation operation;
    co_return co_await Issue(fd, operation, token, [&](aiocb& cb) -> IoResult {
        cb.aio_buf = (volatile void*)buffer.data();
        cb.aio_nbytes = buffer.size();
        cb.aio_offset = offset;
        if (aio_write(&cb) < 0)
        {
            return {-errno, 0};
        }

        return {};
    });
}

// Register an epoll operation for either an in or an out event.
// Returns true if the operation must suspend to wait for the event, or false if the operation can
// resume immediately.
// N.B. There can be only one operation registered at a time for each event.
bool EpollDispatcher::Register(int event, CoroutineEpollOperation& operation)
{
    std::scoped_lock<std::mutex> lock{m_lock};
    if (event == EPOLLIN)
    {
        FAIL_FAST_IF(m_inOperation != nullptr);
        if (WI_IsFlagSet(m_currentEvents, EPOLLIN))
        {
            WI_ClearFlag(m_currentEvents, EPOLLIN);

            // Since Register is called before the operation is registered for cancellation,
            // it's not possible for this to return false.
            operation.SetResult(0);
            return false;
        }

        m_inOperation = &operation;
    }
    else
    {
        FAIL_FAST_IF(event != EPOLLOUT);
        FAIL_FAST_IF(m_outOperation != nullptr);
        if (WI_IsFlagSet(m_currentEvents, EPOLLOUT))
        {
            WI_ClearFlag(m_currentEvents, EPOLLOUT);
            operation.SetResult(0);
            return false;
        }

        m_outOperation = &operation;
    }

    return true;
}

// Removes the handler for the specified event (EPOLLIN or EPOLLOUT).
void EpollDispatcher::Remove(int event)
{
    std::scoped_lock<std::mutex> lock{m_lock};
    if (event == EPOLLIN)
    {
        m_inOperation = nullptr;
    }
    else
    {
        FAIL_FAST_IF(event != EPOLLOUT);
        m_outOperation = nullptr;
    }
}

// Notifies the dispatcher an event has occurred.
void EpollDispatcher::Notify(int events)
{
    std::scoped_lock<std::mutex> lock{m_lock};

    // Resume the out operation first, since that is responding to an existing message rather than
    // reading the request for a new one.
    if (WI_IsFlagSet(events, EPOLLOUT))
    {
        if (m_outOperation != nullptr)
        {
            m_outOperation->Resume(0);
            m_outOperation = nullptr;
        }
        else
        {
            // If no operation is registered, remember the event occurred for the next time one
            // is registered.
            WI_SetFlag(m_currentEvents, EPOLLOUT);
        }
    }

    if (WI_IsFlagSet(events, EPOLLIN))
    {
        if (m_inOperation != nullptr)
        {
            m_inOperation->Resume(0);
            m_inOperation = nullptr;
        }
        else
        {
            // If no operation is registered, remember the event occurred for the next time one
            // is registered.
            WI_SetFlag(m_currentEvents, EPOLLIN);
        }
    }
}

void EpollWatcher::Run()
{
    FAIL_FAST_IF(m_EpollFileDescriptor >= 0);

    m_EpollFileDescriptor = epoll_create1(EPOLL_CLOEXEC);
    THROW_LAST_ERROR_IF(m_EpollFileDescriptor < 0);

    std::thread(WatchThread, this).detach();
}

uint64_t EpollWatcher::Add(int fd, int events, EpollDispatcher& dispatcher)
{
    std::scoped_lock<std::mutex> lock{m_Lock};

    FAIL_FAST_IF(m_NextRegistrationId == 0);
    const auto registrationId = m_NextRegistrationId++;
    m_Dispatchers.emplace(registrationId, &dispatcher);
    auto cleanup = wil::scope_exit([&]() { m_Dispatchers.erase(registrationId); });

    epoll_event event{};
    event.events = events;
    event.data.u64 = registrationId;
    THROW_LAST_ERROR_IF(epoll_ctl(m_EpollFileDescriptor, EPOLL_CTL_ADD, fd, &event) < 0);

    cleanup.release();
    return registrationId;
}

void EpollWatcher::Remove(int fd, uint64_t registrationId)
{
    std::scoped_lock<std::mutex> lock{m_Lock};
    THROW_LAST_ERROR_IF(epoll_ctl(m_EpollFileDescriptor, EPOLL_CTL_DEL, fd, nullptr) < 0);
    m_Dispatchers.erase(registrationId);
}

void EpollWatcher::WatchThread(EpollWatcher* watcher)
{
    for (;;)
    {
        epoll_event events[10];
        int result = TEMP_FAILURE_RETRY(epoll_wait(watcher->m_EpollFileDescriptor, events, 10, -1));
        THROW_LAST_ERROR_IF(result < 0);

        for (int i = 0; i < result; ++i)
        {
            std::scoped_lock<std::mutex> lock{watcher->m_Lock};
            const auto dispatcher = watcher->m_Dispatchers.find(events[i].data.u64);

            if (dispatcher != watcher->m_Dispatchers.end())
            {
                dispatcher->second->Notify(events[i].events);
            }
        }
    }
}

Task<size_t> RecvAsync(CoroutineEpollIssuer& socket, gsl::span<gsl::byte> buffer, CancelToken& token)
{
    CoroutineEpollOperation operation;
    auto result =
        co_await socket.Issue<ssize_t>(operation, token, EPOLLIN, [&](int fd) { return recv(fd, buffer.data(), buffer.size(), 0); });

    if (result < 0)
    {
        THROW_ERRNO(-result);
    }

    co_return static_cast<size_t>(result);
}

Task<size_t> SendAsync(CoroutineEpollIssuer& socket, gsl::span<const gsl::byte> buffer, CancelToken& token)
{
    CoroutineEpollOperation operation;
    auto result = co_await socket.Issue<ssize_t>(
        operation, token, EPOLLOUT, [&](int fd) { return send(fd, buffer.data(), buffer.size(), 0); });

    if (result < 0)
    {
        THROW_ERRNO(-result);
    }

    co_return static_cast<size_t>(result);
}

Task<int> AcceptAsync(CoroutineEpollIssuer& listen, CancelToken& token)
{
    for (;;)
    {
        THROW_ERRNO_IF(ECANCELED, token.Cancelled());

        sockaddr_storage address{};
        socklen_t addressSize = sizeof(address);
        CoroutineEpollOperation operation;

        auto result = co_await listen.Issue<int>(operation, token, EPOLLIN, [&](int fd) {
            return accept4(fd, reinterpret_cast<sockaddr*>(&address), &addressSize, SOCK_NONBLOCK | SOCK_CLOEXEC);
        });

        if (result < 0)
        {
            THROW_ERRNO(-result);
        }

        wil::unique_fd client{result};

        if (address.ss_family == AF_VSOCK &&
            (addressSize < sizeof(sockaddr_vm) || reinterpret_cast<const sockaddr_vm*>(&address)->svm_cid != VMADDR_CID_HOST))
        {
            Plan9TraceLoggingProvider::LogMessage("Rejected unexpected hvsocket connection.", TRACE_LEVEL_WARNING);

            continue;
        }

        co_return client.release();
    }
}

} // namespace p9fs
