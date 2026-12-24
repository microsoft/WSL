// Copyright (C) Microsoft Corporation. All rights reserved.
#include "precomp.h"
#include <liburing.h>
#include <linux/vm_sockets.h>
#include <utility>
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

class UringFileIo final : public IFileIo
{
public:
    int Initialize()
    {
        const int result = io_uring_queue_init(c_queueDepth, &m_ring, 0);
        if (result < 0)
        {
            return result;
        }

        auto cleanup = wil::scope_exit([&]() { io_uring_queue_exit(&m_ring); });
        const std::unique_ptr<io_uring_probe, decltype(&io_uring_free_probe)> probe{io_uring_get_probe_ring(&m_ring), io_uring_free_probe};
        if (!probe || !io_uring_opcode_supported(probe.get(), IORING_OP_READ) || !io_uring_opcode_supported(probe.get(), IORING_OP_WRITE))
        {
            return -EOPNOTSUPP;
        }

        m_registrationId = g_Watcher.Add(m_ring.ring_fd, EPOLLIN, [this](int) {
            std::lock_guard lock{m_lock};
            DrainCompletions();
        });
        cleanup.release();
        return 0;
    }

    ~UringFileIo() override
    {
        if (m_registrationId != 0)
        {
            g_Watcher.Remove(m_ring.ring_fd, m_registrationId);
            io_uring_queue_exit(&m_ring);
        }
    }

    Task<IoResult> ReadAsync(int fd, std::uint64_t offset, gsl::span<gsl::byte> buffer, CancelToken& token) override
    {
        return Issue(fd, offset, buffer, token, io_uring_prep_read);
    }

    Task<IoResult> WriteAsync(int fd, std::uint64_t offset, gsl::span<const gsl::byte> buffer, CancelToken& token) override
    {
        return Issue(fd, offset, buffer, token, io_uring_prep_write);
    }

private:
    struct Operation final : public ICancellable
    {
        explicit Operation(io_uring& ring) : Ring{ring}
        {
        }

        void Cancel() override
        {
            io_uring_sync_cancel_reg cancel{.addr = reinterpret_cast<uintptr_t>(this), .timeout = {}};
            io_uring_register_sync_cancel(&Ring, &cancel);
        }

        io_uring& Ring;
        AsyncEvent Completed;
        int Result{};
    };

    template <typename Byte, typename Prepare>
    Task<IoResult> Issue(int fd, std::uint64_t offset, gsl::span<Byte> buffer, CancelToken& token, Prepare prepare)
    {
        if (!std::in_range<off_t>(offset) || !std::in_range<unsigned>(buffer.size()))
        {
            co_return IoResult{-EINVAL, 0};
        }

        Operation operation{m_ring};
        {
            std::lock_guard lock{m_lock};
            if (token.Cancelled())
            {
                co_return IoResult{-ECANCELED, 0};
            }

            auto* entry = m_unsubmitted ? m_unsubmitted : io_uring_get_sqe(&m_ring);
            if (!entry)
            {
                co_return IoResult{-EAGAIN, 0};
            }

            prepare(entry, fd, buffer.data(), static_cast<unsigned>(buffer.size()), offset);
            io_uring_sqe_set_data(entry, &operation);

            int submitted;
            do
            {
                submitted = io_uring_submit(&m_ring);
            } while (submitted == -EINTR);

            if (submitted <= 0 && io_uring_sq_ready(&m_ring) != 0)
            {
                *entry = {};
                m_unsubmitted = entry;
                co_return IoResult{submitted < 0 ? submitted : -EIO, 0};
            }

            m_unsubmitted = nullptr;
            DrainCompletions();
        }

        if (!operation.Completed.IsSet())
        {
            if (!token.Register(operation))
            {
                operation.Cancel();
            }

            co_await operation.Completed;
            token.Unregister();
        }

        if (operation.Result < 0)
        {
            co_return IoResult{operation.Result, 0};
        }

        co_return IoResult{0, static_cast<size_t>(operation.Result)};
    }

    void DrainCompletions() noexcept
    {
        io_uring_cqe* completions[c_queueDepth];
        while (const auto count = io_uring_peek_batch_cqe(&m_ring, completions, c_queueDepth))
        {
            for (unsigned index = 0; index < count; ++index)
            {
                const auto* completion = completions[index];
                auto* operation = static_cast<Operation*>(io_uring_cqe_get_data(completion));
                operation->Result = completion->res;
                operation->Completed.Set();
            }

            io_uring_cq_advance(&m_ring, count);
        }
    }

    static constexpr unsigned c_queueDepth = 128;
    io_uring m_ring{};
    uint64_t m_registrationId{};
    std::mutex m_lock;
    io_uring_sqe* m_unsubmitted{};
};

std::unique_ptr<IFileIo> CreateFileIo()
{
    auto fileIo = std::make_unique<UringFileIo>();
    const int result = fileIo->Initialize();
    if (result == -ENOSYS || result == -EPERM || result == -EACCES || result == -EOPNOTSUPP)
    {
        Plan9TraceLoggingProvider::LogMessage("Using POSIX AIO for file I/O.", TRACE_LEVEL_INFORMATION);
        return std::make_unique<PosixFileIo>();
    }

    THROW_ERRNO_IF(-result, result < 0);
    Plan9TraceLoggingProvider::LogMessage("Using io_uring for file I/O.", TRACE_LEVEL_INFORMATION);
    return fileIo;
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

uint64_t EpollWatcher::Add(int fd, int events, std::function<void(int)> notify)
{
    std::scoped_lock<std::mutex> lock{m_Lock};

    FAIL_FAST_IF(m_NextRegistrationId == 0);
    const auto registrationId = m_NextRegistrationId++;
    m_Notifications.emplace(registrationId, std::move(notify));
    auto cleanup = wil::scope_exit([&]() { m_Notifications.erase(registrationId); });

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
    m_Notifications.erase(registrationId);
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
            const auto notify = watcher->m_Notifications.find(events[i].data.u64);

            if (notify != watcher->m_Notifications.end())
            {
                notify->second(events[i].events);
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
