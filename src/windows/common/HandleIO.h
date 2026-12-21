// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <concurrent_queue.h>
#include <deque>
#include <list>

#define LX_RELAY_BUFFER_SIZE (65536)

namespace wsl::windows::common::io {

// Returns the current file pointer for disk handles, and a zero offset for every other handle type.
inline LARGE_INTEGER InitializeFileOffset(HANDLE File)
{
    LARGE_INTEGER Offset{};
    if (GetFileType(File) == FILE_TYPE_DISK)
    {
        LOG_IF_WIN32_BOOL_FALSE(SetFilePointerEx(File, {}, &Offset, FILE_CURRENT));
    }

    return Offset;
}

enum class IOHandleStatus
{
    Standby,
    Pending,
    Completed,
    // A persistent handle with no work to do. It stays registered with the MultiHandleWait loop but is not
    // waited on; it returns to Standby once more data is pushed into it.
    Idle
};

struct HandleWrapper
{
    NON_COPYABLE(HandleWrapper)

    HandleWrapper() = default;
    HandleWrapper(HandleWrapper&& other) noexcept;
    HandleWrapper& operator=(HandleWrapper&& other) noexcept;
    HandleWrapper(wil::unique_handle&& handle, std::function<void()>&& OnClose = []() {});
    HandleWrapper(wil::unique_socket&& handle, std::function<void()>&& OnClose = []() {});
    HandleWrapper(wil::shared_handle handle, std::function<void()>&& OnClose = []() {});
    HandleWrapper(wil::shared_socket handle, std::function<void()>&& OnClose = []() {});
    HandleWrapper(wil::unique_event&& handle, std::function<void()>&& OnClose = []() {});
    HandleWrapper(SOCKET handle, std::function<void()>&& OnClose = []() {});
    HandleWrapper(HANDLE handle, std::function<void()>&& OnClose = []() {});
    HandleWrapper(wil::unique_hfile&& handle, std::function<void()>&& OnClose = []() {});
    ~HandleWrapper();

    HANDLE Get() const;
    bool IsValid() const;
    void Reset();

private:
    HANDLE Handle{};
    std::variant<wil::unique_handle, wil::unique_socket, wil::shared_handle, wil::shared_socket> OwnedHandle;
    std::function<void()> OnClose;
};

// A buffer that may either own its underlying storage (constructed from a size, allocating an
// internal std::vector<char>) or borrow it from a caller-provided gsl::span<gsl::byte>.
class BufferWrapper
{
public:
    DEFAULT_MOVABLE(BufferWrapper);
    NON_COPYABLE(BufferWrapper);

    explicit BufferWrapper(size_t size);
    explicit BufferWrapper(gsl::span<gsl::byte> span);

    bool Owned() const noexcept;
    void Resize(size_t size);
    void Append(gsl::span<char> Span);
    void Consume(size_t bytes) noexcept;
    gsl::span<gsl::byte> Span() noexcept;
    size_t Size() const noexcept;

private:
    std::optional<std::vector<char>> m_owned;
    gsl::span<gsl::byte> m_unowned;
};

class OverlappedIOHandle
{
public:
    NON_COPYABLE(OverlappedIOHandle)
    NON_MOVABLE(OverlappedIOHandle)

    OverlappedIOHandle() = default;
    virtual ~OverlappedIOHandle() = default;
    virtual void Schedule() = 0;
    virtual void Collect() = 0;
    virtual HANDLE GetHandle() const = 0;
    IOHandleStatus GetState() const;

protected:
    IOHandleStatus State = IOHandleStatus::Standby;
};

class EventHandle : public OverlappedIOHandle
{
public:
    NON_COPYABLE(EventHandle)
    NON_MOVABLE(EventHandle)

    EventHandle(HandleWrapper&& Handle, std::function<void()>&& OnSignalled = []() {});
    void Schedule() override;
    void Collect() override;
    HANDLE GetHandle() const override;

private:
    HandleWrapper Handle;
    std::function<void()> OnSignalled;
};

// The result of starting or finishing an overlapped read.
struct OverlappedReadResult
{
    // False if the read is pending (Start), or if it must be started again because no data was available (Finish).
    bool Completed = false;
    DWORD BytesRead = 0;
    // The error that the read API reported, or ERROR_SUCCESS.
    DWORD Error = ERROR_SUCCESS;
};

// The API that a read is issued with, which determines the errors that are reported.
enum class ReadApi
{
    ReadFile,
    WSARecv
};

// Reads a handle with an overlapped ReadFile or WSARecv, one read at a time.
class OverlappedHandleRead
{
public:
    NON_COPYABLE(OverlappedHandleRead);
    NON_MOVABLE(OverlappedHandleRead);

    OverlappedHandleRead(HANDLE Handle, ReadApi Api);
    ~OverlappedHandleRead();

    OverlappedReadResult Start(gsl::span<gsl::byte> Buffer, LARGE_INTEGER Offset);
    OverlappedReadResult Finish();
    DWORD Cancel() noexcept;
    HANDLE GetEvent() const noexcept;

private:
    HANDLE m_handle{};
    ReadApi m_api{};
    wil::unique_event m_event{wil::EventOptions::ManualReset};
    OVERLAPPED m_overlapped{};
    bool m_pending = false;
};

// Reads an AF_UNIX socket without leaving a receive pending: it waits for FD_READ or FD_CLOSE, then reads without
// blocking.
//
// N.B. afunix.sys can leave a pending receive incomplete forever when it races with the peer's shutdown. The socket is
//      non-blocking until this is destroyed, so synchronous sends on it can fail with WSAEWOULDBLOCK in the meantime.
class UnixSocketRead
{
public:
    NON_COPYABLE(UnixSocketRead);
    NON_MOVABLE(UnixSocketRead);

    explicit UnixSocketRead(SOCKET Socket);
    ~UnixSocketRead();

    OverlappedReadResult Start(gsl::span<gsl::byte> Buffer, LARGE_INTEGER Offset);
    OverlappedReadResult Finish();
    DWORD Cancel() noexcept;
    HANDLE GetEvent() const noexcept;

private:
    SOCKET m_socket{};
    wil::unique_event m_event{wil::EventOptions::ManualReset};
    bool m_peerClosed = false;
};

// Reads a handle one read at a time. While a read is pending, wait for GetEvent() and then call Finish(). AF_UNIX
// sockets are read with UnixSocketRead, and other handles with OverlappedHandleRead.
class OverlappedRead
{
public:
    NON_COPYABLE(OverlappedRead);
    NON_MOVABLE(OverlappedRead);

    explicit OverlappedRead(HANDLE Handle, ReadApi Api = ReadApi::ReadFile);

    OverlappedReadResult Start(gsl::span<gsl::byte> Buffer, LARGE_INTEGER Offset = {});
    OverlappedReadResult Finish();

    // Cancels a pending read, and returns the number of bytes that it transferred.
    DWORD Cancel() noexcept;

    HANDLE GetEvent() const noexcept;

private:
    using Reader = std::variant<OverlappedHandleRead, UnixSocketRead>;

    static Reader CreateReader(HANDLE Handle, ReadApi Api);

    Reader m_reader;
};
class ReadHandle : public OverlappedIOHandle
{
public:
    NON_COPYABLE(ReadHandle);
    NON_MOVABLE(ReadHandle);

    ReadHandle(HandleWrapper&& MovedHandle, std::function<void(const gsl::span<char>& Buffer)>&& OnRead);
    virtual ~ReadHandle();

    void Schedule() override;
    void Collect() override;
    HANDLE GetHandle() const override;

protected:
    HandleWrapper Handle;

private:
    void OnReadResult(const OverlappedReadResult& Result);

    OverlappedRead Read;
    std::function<void(const gsl::span<char>& Buffer)> OnRead;
    BufferWrapper Buffer{LX_RELAY_BUFFER_SIZE};
    LARGE_INTEGER Offset{};
};

// A ReadHandle for a server named pipe. It waits for a client to connect (ConnectNamedPipe) before
// reading, so it can be scheduled directly with a freshly created server pipe.
class ReadNamedPipe : public ReadHandle
{
public:
    NON_COPYABLE(ReadNamedPipe);
    NON_MOVABLE(ReadNamedPipe);

    ReadNamedPipe(HandleWrapper&& Pipe, std::function<void(const gsl::span<char>& Buffer)>&& OnRead);
    ~ReadNamedPipe();

    void Schedule() override;
    void Collect() override;
    HANDLE GetHandle() const override;

private:
    wil::unique_event m_connectEvent{wil::EventOptions::ManualReset};
    OVERLAPPED m_connectOverlapped{};
    bool m_connected = false;
};

class AcceptHandle : public OverlappedIOHandle
{
public:
    NON_COPYABLE(AcceptHandle)
    NON_MOVABLE(AcceptHandle)

    AcceptHandle(HandleWrapper&& ListenSocket, bool AcceptOnce, std::function<void(wil::unique_socket&&)>&& OnAccepted);
    ~AcceptHandle();

    void Schedule() override;
    void Collect() override;
    HANDLE GetHandle() const override;

private:
    void CreateAcceptSocket();
    void OnComplete();

    HandleWrapper ListenSocket;
    wil::unique_socket AcceptedSocket;
    int AddressFamily{};
    int SocketType{};
    int Protocol{};
    bool AcceptOnce{};
    wil::unique_event Event{wil::EventOptions::ManualReset};
    OVERLAPPED Overlapped{};
    std::function<void(wil::unique_socket&&)> OnAccepted;
    char AcceptBuffer[2 * sizeof(SOCKADDR_STORAGE)];
};

class LineBasedReadHandle : public ReadHandle
{
public:
    NON_COPYABLE(LineBasedReadHandle);
    NON_MOVABLE(LineBasedReadHandle);

    LineBasedReadHandle(HandleWrapper&& Handle, std::function<void(const gsl::span<char>& Buffer)>&& OnLine, bool Crlf);
    ~LineBasedReadHandle();

private:
    void OnRead(const gsl::span<char>& Buffer);

    std::function<void(const gsl::span<char>& Buffer)> OnLine;
    std::string PendingBuffer;
    bool Crlf{};
};

class HTTPChunkParser
{
public:
    NON_COPYABLE(HTTPChunkParser);
    NON_MOVABLE(HTTPChunkParser);

    explicit HTTPChunkParser(std::function<void(const gsl::span<char>& Buffer)>&& OnChunk);
    ~HTTPChunkParser();

    void Parse(const gsl::span<char>& Input);

private:
    std::function<void(const gsl::span<char>& Buffer)> OnChunk;
    std::string PendingBuffer;
    uint64_t PendingChunkSize = 0;
    bool ExpectHeader = true;
};

class HTTPChunkBasedReadHandle : public ReadHandle
{
public:
    NON_COPYABLE(HTTPChunkBasedReadHandle);
    NON_MOVABLE(HTTPChunkBasedReadHandle);

    HTTPChunkBasedReadHandle(HandleWrapper&& Handler, std::function<void(const gsl::span<char>& Buffer)>&& OnChunk);
    ~HTTPChunkBasedReadHandle();

    void OnRead(const gsl::span<char>& Line);

private:
    HTTPChunkParser Parser;
};

class ReadSocketMessageHandle : public OverlappedIOHandle
{
public:
    NON_COPYABLE(ReadSocketMessageHandle);
    NON_MOVABLE(ReadSocketMessageHandle);

    ReadSocketMessageHandle(
        HandleWrapper&& Socket,
        std::vector<gsl::byte>& Buffer,
        std::vector<gsl::byte>& PendingBytes,
        std::function<void(const gsl::span<gsl::byte>& Message)>&& OnMessage);
    ~ReadSocketMessageHandle();

    void Schedule() override;
    void Collect() override;
    HANDLE GetHandle() const override;

private:
    void ScheduleRecv();
    void OnRecvResult(const OverlappedReadResult& Result);
    void ProcessRecvResult(DWORD BytesRead);
    bool ProcessChunk();

    HandleWrapper Socket;
    std::vector<gsl::byte>& Buffer;
    std::vector<gsl::byte>& PendingBytes;
    std::function<void(const gsl::span<gsl::byte>& Message)> OnMessage;
    OverlappedRead Read;
    bool ReadingHeader = true;
    size_t BytesRemaining = sizeof(MESSAGE_HEADER);
    size_t CurrentOffset = 0;
};

class ReadConsoleHandle : public OverlappedIOHandle
{
public:
    NON_COPYABLE(ReadConsoleHandle);
    NON_MOVABLE(ReadConsoleHandle);

    ReadConsoleHandle(
        HandleWrapper&& Console,
        std::function<void(const gsl::span<char>& Buffer)>&& OnRead,
        std::function<void()>&& UpdateTerminalSize = []() {},
        std::vector<wchar_t> DetachSequence = {},
        std::function<void()>&& OnDetach = []() {});

    void Schedule() override;
    void Collect() override;
    HANDLE GetHandle() const override;

private:
    HandleWrapper Console;
    std::function<void(const gsl::span<char>& Buffer)> OnRead;
    std::function<void()> UpdateTerminalSize;
    std::vector<wchar_t> DetachSequence;
    std::function<void()> OnDetach;
    std::deque<wchar_t> CurrentSequence;
};

class WriteHandle : public OverlappedIOHandle
{
public:
    NON_COPYABLE(WriteHandle);
    NON_MOVABLE(WriteHandle);

    WriteHandle(HandleWrapper&& Handle, const std::vector<char>& Source = {}, bool CompleteOnDrained = true);
    WriteHandle(HandleWrapper&& Handle, gsl::span<gsl::byte> Source);
    ~WriteHandle();
    void Schedule() override;
    void Collect() override;
    HANDLE GetHandle() const override;
    void Push(const gsl::span<char>& Buffer);

    // Controls whether the writer completes (and is removed from the loop) or becomes Idle once its buffer drains.
    void SetCompleteOnDrained(bool CompleteOnDrained);

    // Returns the number of bytes that have been queued for writing but not yet written to the handle.
    size_t PendingBytes() const;

private:
    // Returns the state to adopt once the active buffer drains: Completed for one-shot writers, or Idle/Standby
    // for reusable writers depending on whether more data is queued.
    IOHandleStatus DrainedState() const;

    HandleWrapper Handle;
    wil::unique_event Event{wil::EventOptions::ManualReset};
    OVERLAPPED Overlapped{};
    BufferWrapper Buffer;
    LARGE_INTEGER Offset{};
    bool CompleteOnDrained = true;
    std::vector<char> Pending;
};

// A persistent writer for a named pipe that transparently handles the server-side connection lifecycle. Data
// pushed via Push() is written to the pipe by the IO loop. 'Connected' indicates the pipe already has a connected
// peer.
class WriteNamedPipe : public OverlappedIOHandle
{
public:
    NON_COPYABLE(WriteNamedPipe);
    NON_MOVABLE(WriteNamedPipe);

    WriteNamedPipe(HandleWrapper&& Pipe, bool Reconnect, bool Connected);
    ~WriteNamedPipe();
    void Schedule() override;
    void Collect() override;
    HANDLE GetHandle() const override;
    void Push(const gsl::span<char>& Buffer);

    // Returns the number of bytes that have been queued for writing but not yet written to the pipe.
    size_t PendingBytes() const;

private:
    // Drops the current client and arms a fresh connection so the next Schedule() reconnects before writing.
    void Reconnect();

    HandleWrapper Pipe;
    std::optional<WriteHandle> Write;
    wil::unique_event ConnectEvent{wil::EventOptions::ManualReset};
    OVERLAPPED ConnectOverlapped{};
    bool ReconnectOnFailure = false;
    bool NeedConnect = false;
    bool Connecting = false;
};

template <typename TRead = ReadHandle>
class RelayHandle : public OverlappedIOHandle
{
public:
    NON_COPYABLE(RelayHandle);
    NON_MOVABLE(RelayHandle);

    template <typename... TArgs>
    RelayHandle(HandleWrapper&& Input, HandleWrapper&& Output, TArgs&&... InputArgs) :
        Read(
            std::move(Input), [this](const gsl::span<char>& Buffer) { return OnRead(Buffer); }, std::forward<TArgs>(InputArgs)...),
        Write(std::move(Output), {}, false)
    {
    }

    void Schedule() override
    {
        WI_ASSERT(State == IOHandleStatus::Standby);

        // If the Buffer is empty, then we're reading.
        if (PendingBuffer.empty())
        {
            if (Read.GetState() == IOHandleStatus::Completed)
            {
                // If all reading is complete, flush any pending writes before transitioning to Completed.
                Write.SetCompleteOnDrained(true);

                if (Write.PendingBytes() > 0)
                {
                    Write.Schedule();
                    State = Write.GetState();
                }
                else
                {
                    State = IOHandleStatus::Completed;
                }

                return;
            }

            Read.Schedule();

            // If the read is pending, update to 'Pending'
            if (Read.GetState() == IOHandleStatus::Pending)
            {
                State = IOHandleStatus::Pending;
            }
        }
        else
        {
            Write.Push(PendingBuffer);
            PendingBuffer.clear();

            Write.Schedule();

            if (Write.GetState() == IOHandleStatus::Pending)
            {
                // The write is pending, update to 'Pending'
                State = IOHandleStatus::Pending;
            }
        }
    }

    void Collect() override
    {
        WI_ASSERT(State == IOHandleStatus::Pending);

        // Transition back to standby
        State = IOHandleStatus::Standby;

        if (Read.GetState() == IOHandleStatus::Pending)
        {
            Read.Collect();
        }
        else
        {
            WI_ASSERT(Write.GetState() == IOHandleStatus::Pending);
            Write.Collect();
        }
    }

    HANDLE GetHandle() const override
    {
        if (Read.GetState() == IOHandleStatus::Pending)
        {
            return Read.GetHandle();
        }
        else
        {
            WI_ASSERT(Write.GetState() == IOHandleStatus::Pending);
            return Write.GetHandle();
        }
    }

private:
    void OnRead(const gsl::span<char>& Content)
    {
        PendingBuffer.insert(PendingBuffer.end(), Content.begin(), Content.end());
    }

    TRead Read;
    WriteHandle Write;
    std::vector<char> PendingBuffer;
};

class DockerIORelayHandle : public OverlappedIOHandle
{
public:
    NON_COPYABLE(DockerIORelayHandle);
    NON_MOVABLE(DockerIORelayHandle);

    enum class Format
    {
        Raw,
        HttpChunked
    };

    DockerIORelayHandle(HandleWrapper&& Input, HandleWrapper&& Stdout, HandleWrapper&& Stderr, Format ReadFormat);
    void Schedule() override;
    void Collect() override;
    HANDLE GetHandle() const override;

#pragma pack(push, 1)
    struct MultiplexedHeader
    {
        uint8_t Fd;
        char Zeroes[3];
        uint32_t Length;
    };
#pragma pack(pop)

    static_assert(sizeof(MultiplexedHeader) == 8);

private:
    void OnRead(const gsl::span<char>& Buffer);
    void ProcessNextHeader();

    std::unique_ptr<OverlappedIOHandle> Read;
    WriteHandle WriteStdout;
    WriteHandle WriteStderr;
    std::vector<char> PendingBuffer;
    WriteHandle* ActiveHandle = nullptr;
    size_t RemainingBytes = 0;
};
class MultiHandleWait
{
public:
    NON_COPYABLE(MultiHandleWait);

    using OnError = std::function<void()>;

    enum Flags
    {
        None = 0,
        CancelOnCompleted = 1,
        IgnoreErrors = 2,
        NeedNotComplete = 4,
    };

    MultiHandleWait() = default;
    MultiHandleWait(MultiHandleWait&&) noexcept;
    MultiHandleWait& operator=(MultiHandleWait&&) noexcept;

    void AddHandle(std::unique_ptr<OverlappedIOHandle>&& handle, Flags flags = Flags::None, OnError&& onError = []() { throw; });
    bool Run(std::optional<std::chrono::milliseconds> Timeout);
    void Cancel();

private:
    struct Entry
    {
        Flags HandleFlags{};
        std::unique_ptr<OverlappedIOHandle> Handle;
        MultiHandleWait* Self;
        OnError ErrorCallback;
    };

    static void NTAPI WaitCallback(PVOID Context, BOOLEAN TimerOrWaitFired);

    concurrency::concurrent_queue<Entry*> m_signaledHandles;
    wil::unique_event m_handleSignaledEvent{wil::EventOptions::ManualReset};

    // N.B. A std::list is used (rather than a vector) so handles can be added from a callback while Run() is
    // iterating m_handles without invalidating the loop's iterator.
    std::list<std::unique_ptr<Entry>> m_handles;
    bool m_cancel = false;
};

DEFINE_ENUM_FLAG_OPERATORS(MultiHandleWait::Flags);

} // namespace wsl::windows::common::io
