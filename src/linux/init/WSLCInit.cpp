/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    WSLCInit.cpp

Abstract:

    Init implementation for WSLC.

--*/

#include "util.h"
#include "drvfs.h"
#include "SocketChannel.h"
#include "message.h"
#include "localhost.h"
#include "common.h"
#include <utmp.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/epoll.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <sys/signalfd.h>
#include <sys/sendfile.h>
#include <sys/statvfs.h>
#include <arpa/inet.h>

#include <pty.h>
#include <mutex>
#include "mountutilcpp.h"
#include <filesystem>
#include <iostream>
#include "JsonUtils.h"
#include "cdi_schema.h"
#include "lxfsshares.h"

extern int InitializeLogging(bool SetStderr, wil::LogFunction* ExceptionCallback) noexcept;

extern std::set<pid_t> ListInitChildProcesses();

extern std::vector<unsigned int> ListScsiDisks();

extern int DetachScsiDisk(unsigned int Lun);

extern std::string GetLunDeviceName(unsigned int Lun);

void ProcessMessages(wsl::shared::SocketChannel& Channel);
int MountInit(const char* Target);

extern int EnableInterface(int Socket, const char* Name);

extern int SetCloseOnExec(int Fd, bool Enable);

int Chroot(const char* Target);

extern int g_LogFd;

extern void WSLCEnableCrashDumpCollection();

struct WSLCState
{
    std::optional<std::filesystem::path> ModulesMountPoint;
};

static WSLCState g_state;

constexpr auto c_kernelModulesVhdMountPoint = "/kernel_modules_vhd";

void WriteWslcCdiSpec()
try
{
    wsl::shared::cdi::DeviceNode dxg{};
    dxg.path = "/dev/dxg";
    dxg.permissions = "rwm";

    wsl::shared::cdi::DeviceNode drmCard{};
    drmCard.path = "/dev/dri/card0";
    drmCard.permissions = "rwm";

    wsl::shared::cdi::DeviceNode drmRender{};
    drmRender.path = "/dev/dri/renderD128";
    drmRender.permissions = "rwm";

    wsl::shared::cdi::Mount libs{};
    libs.hostPath = LXSS_LIB_PATH;
    libs.containerPath = LXSS_LIB_PATH;
    libs.options = {"ro", "rbind"};

    wsl::shared::cdi::Mount drivers{};
    drivers.hostPath = LXSS_GPU_DRIVERS_PATH;
    drivers.containerPath = LXSS_GPU_DRIVERS_PATH;
    drivers.options = {"ro", "rbind"};

    // Mount setup needs createContainer privileges. Image-provided ldconfig must instead run from
    // startContainer, after the container's restrictions are installed.
    wsl::shared::cdi::Hook hook{};
    hook.hookName = "createContainer";
    hook.path = "/" LX_INIT_WSLC_GPU_HOOK;
    hook.args = {LX_INIT_WSLC_GPU_HOOK};

    wsl::shared::cdi::Hook startHook{};
    startHook.hookName = "startContainer";
    startHook.path = LX_INIT_WSLC_GPU_START_HOOK_PATH;
    startHook.args = {LX_INIT_WSLC_GPU_START_HOOK};

    wsl::shared::cdi::Device gpu{};
    gpu.name = "gpu";
    gpu.containerEdits.deviceNodes.push_back(std::move(dxg));
    gpu.containerEdits.deviceNodes.push_back(std::move(drmCard));
    gpu.containerEdits.deviceNodes.push_back(std::move(drmRender));
    gpu.containerEdits.mounts.push_back(std::move(libs));
    gpu.containerEdits.mounts.push_back(std::move(drivers));
    gpu.containerEdits.hooks.push_back(std::move(hook));
    gpu.containerEdits.hooks.push_back(std::move(startHook));

    wsl::shared::cdi::Spec spec{};
    spec.cdiVersion = "0.6.0";
    spec.kind = LX_WSLC_CDI_KIND;
    spec.devices.push_back(std::move(gpu));

    THROW_LAST_ERROR_IF(UtilMkdirPath("/etc/cdi", 0755) < 0);
    THROW_LAST_ERROR_IF(
        WriteToFile("/etc/cdi/microsoft.com-wslc.json", nlohmann::json(spec).dump().c_str(), O_WRONLY | O_CLOEXEC | O_CREAT | O_TRUNC) < 0);
}
CATCH_LOG()

void WriteDockerDaemonConfig()
try
{
    constexpr auto c_daemonConfigPath = "/etc/docker/daemon.json";

    THROW_ERRNO_IF(EEXIST, std::filesystem::exists(c_daemonConfigPath));

    nlohmann::json config = nlohmann::json::object();
    config["features"]["cdi"] = true;

    THROW_LAST_ERROR_IF(UtilMkdirPath("/etc/docker", 0755) < 0);
    THROW_LAST_ERROR_IF(WriteToFile(c_daemonConfigPath, config.dump().c_str(), O_WRONLY | O_CLOEXEC | O_CREAT | O_TRUNC) < 0);
}
CATCH_LOG()

// Container policy may suppress setuid; skip cache generation rather than bypassing that policy.
// Resolve the image's ldconfig only after entering the container's root.
bool ShouldImageLdconfigRebuildCache(uid_t ContainerUid, bool ReadOnlyRoot)
{
    return ContainerUid == 0 && !ReadOnlyRoot && std::filesystem::is_regular_file(LDCONFIG_COMMAND) && access(LDCONFIG_COMMAND, X_OK) == 0;
}

bool IsRootReadOnly()
{
    struct statvfs rootInfo{};
    THROW_LAST_ERROR_IF(statvfs("/", &rootInfo) < 0);
    return (rootInfo.f_flag & ST_RDONLY) != 0;
}

bool HasGpuLibraryDirectory(std::string_view Paths)
{
    // musl separates entries with ':' or '\n'. Compare whole entries, not similarly named directories.
    while (!Paths.empty())
    {
        const auto separator = Paths.find_first_of(":\n");
        const auto directory = Paths.substr(0, separator);
        if (directory == LXSS_LIB_PATH)
        {
            return true;
        }
        if (separator == std::string_view::npos)
        {
            return false;
        }

        Paths.remove_prefix(separator + 1);
    }

    return false;
}

// musl ignores the glibc cache; its loader reads library directories from an architecture-specific .path file.
void ConfigureMuslLibraryPath()
{
    constexpr auto c_defaultMuslLibraryPaths = "/lib\n/usr/local/lib\n/usr/lib\n";
    constexpr auto c_architecture = wsl::shared::Arm64 ? "aarch64" : "x86_64";

    const auto muslLoader = std::format("/lib/ld-musl-{}.so.1", c_architecture);
    if (!std::filesystem::exists(muslLoader))
    {
        return;
    }

    const auto pathFile = std::format("/etc/ld-musl-{}.path", c_architecture);
    const bool pathFileExists = std::filesystem::exists(pathFile);
    wil::unique_fd file{open(pathFile.c_str(), O_WRONLY | O_CLOEXEC | O_CREAT | O_APPEND, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH)};
    THROW_LAST_ERROR_IF(!file);

    std::string pathsToAppend;
    if (pathFileExists)
    {
        const auto existingPaths = UtilReadFileContent(pathFile);

        // Docker can recreate the runtime task on restart; don't append the same directory each time.
        if (HasGpuLibraryDirectory(existingPaths))
        {
            return;
        }

        // O_APPEND doesn't insert a separator; without one, the GPU directory would join the last existing path.
        if (!existingPaths.empty() && existingPaths.back() != '\n' && existingPaths.back() != ':')
        {
            pathsToAppend = "\n";
        }
    }
    else
    {
        // Without a .path file, musl searches its built-in defaults. With one, it uses the file's contents instead.
        // Include the defaults so creating the file for GPU discovery doesn't hide normal system libraries.
        pathsToAppend = c_defaultMuslLibraryPaths;
    }

    pathsToAppend += LXSS_LIB_PATH "\n";
    THROW_LAST_ERROR_IF(UtilWriteStringView(file.get(), pathsToAppend) < 0);
}

[[noreturn]] void ExecImageLdconfig()
{
    // Shell-based ldconfig wrappers otherwise drop the setuid helper's effective root identity.
    THROW_LAST_ERROR_IF(setresuid(0, 0, 0) < 0);

    // Alpine's ldconfig exits with 1 when no folders are given.
    const char* const arguments[] = {LDCONFIG_COMMAND, LXSS_LIB_PATH, nullptr};
    execv(LDCONFIG_COMMAND, const_cast<char* const*>(arguments));
    THROW_LAST_ERROR();
}

// Start hooks cannot unmount a bind-mounted helper. A copy in tmpfs can unlink itself before running image code,
// without leaving a reusable setuid executable in the container's filesystem.
void CopyInitForStartHook(int Init, gid_t ContainerGid)
{
    // Root ownership permits cleanup even without CAP_DAC_OVERRIDE. Group write/search lets the container user
    // remove the helper when no_new_privs prevents elevation.
    constexpr mode_t c_directoryMode = S_IRWXU | S_IWGRP | S_IXGRP;
    constexpr mode_t c_executableMode = S_IRUSR | S_IXUSR;
    THROW_LAST_ERROR_IF(mkdir(LX_INIT_WSLC_GPU_START_HOOK_DIRECTORY, c_directoryMode) < 0 && errno != EEXIST);

    const auto options = std::format("mode={:#o},uid=0,gid={}", c_directoryMode, ContainerGid);
    THROW_LAST_ERROR_IF(mount("tmpfs", LX_INIT_WSLC_GPU_START_HOOK_DIRECTORY, "tmpfs", MS_NODEV, options.c_str()) < 0);

    wil::unique_fd copy{open(LX_INIT_WSLC_GPU_START_HOOK_PATH, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, c_executableMode)};
    THROW_LAST_ERROR_IF(!copy);

    ssize_t bytesCopied{};
    do
    {
        bytesCopied = sendfile(copy.get(), Init, nullptr, 1024 * 1024);
        THROW_LAST_ERROR_IF(bytesCopied < 0);
    } while (bytesCopied > 0);

    // Elevate only this VM-supplied copy so non-root workloads can rebuild the image's cache.
    // Apply the mode after chown, which can clear the setuid bit.
    THROW_LAST_ERROR_IF(fchown(copy.get(), 0, 0) < 0);
    THROW_LAST_ERROR_IF(fchmod(copy.get(), S_ISUID | c_executableMode | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH) < 0);
}

// createContainer hook. Runs as root before the container's restrictions apply, so it must not run image code.
int WslcGpuHookEntry()
try
{
    // OCI runtime hooks receive the container state as JSON on stdin.
    const auto state = nlohmann::json::parse(std::cin);
    const std::filesystem::path bundle = state.at("bundle").get<std::string>();
    THROW_ERRNO_IF(EINVAL, !bundle.is_absolute());

    // Read the OCI spec's root.path from <bundle>/config.json. This is either an absolute path to
    // the overlay-merged rootfs or a path relative to the bundle directory.
    const auto spec = nlohmann::json::parse(UtilReadFileContent((bundle / "config.json").native()));
    std::filesystem::path rootfsPath = spec.at("root").at("path").get<std::string>();
    if (rootfsPath.is_relative())
    {
        rootfsPath = bundle / rootfsPath;
    }

    rootfsPath = std::filesystem::canonical(rootfsPath);
    THROW_ERRNO_IF(EINVAL, rootfsPath == "/");

    // runc applies the container's user after this hook, so read it from the spec.
    const gid_t containerGid = spec.at("process").at("user").at("gid").get<gid_t>();

    // Capture the trusted VM binary before chroot makes /init refer to image-controlled content.
    wil::unique_fd vmInit{open(LX_INIT_PATH, O_RDONLY | O_CLOEXEC)};
    THROW_LAST_ERROR_IF(!vmInit);

    // chroot alone would leave the working directory outside the new root.
    THROW_LAST_ERROR_IF(chdir(rootfsPath.c_str()) < 0);
    THROW_LAST_ERROR_IF(chroot(".") < 0);

    CopyInitForStartHook(vmInit.get(), containerGid);

    THROW_LAST_ERROR_IF(UtilMkdirPath("/etc/ld.so.conf.d", 0755) < 0);
    THROW_LAST_ERROR_IF(WriteToFile("/etc/ld.so.conf.d/ld.wsl.conf", LXSS_LIB_PATH "\n", O_WRONLY | O_CLOEXEC | O_CREAT | O_TRUNC) < 0);
    ConfigureMuslLibraryPath();

    constexpr auto c_binPath = "/usr/bin";
    if (std::filesystem::is_directory(LXSS_LIB_PATH))
    {
        for (const auto& entry : std::filesystem::directory_iterator(LXSS_LIB_PATH))
        {
            const auto fileName = entry.path().filename().string();
            if (fileName.find(".so") != std::string::npos || !entry.is_regular_file())
            {
                continue;
            }

            const auto target = std::format("{}/{}", c_binPath, fileName);
            if (UtilMountFile(entry.path().c_str(), target.c_str()) < 0)
            {
                LOG_ERROR("UtilMountFile({}, {}) failed {}", entry.path().c_str(), target, errno);
            }
        }
    }

    return 0;
}
CATCH_RETURN_ERRNO()

// startContainer hook. Setuid elevates to container root unless prohibited by the container's restrictions.
int WslcGpuStartHookEntry()
try
{
    // Image code must not inherit access to a reusable root helper, so failed cleanup must prevent ldconfig execution.
    THROW_LAST_ERROR_IF(unlink(LX_INIT_WSLC_GPU_START_HOOK_PATH) < 0);

    if (ShouldImageLdconfigRebuildCache(geteuid(), IsRootReadOnly()))
    {
        ExecImageLdconfig();
    }

    return 0;
}
CATCH_RETURN_ERRNO()

void WSLCEnableCrashDumpCollection()
{
    if (symlink("/init", "/" LX_INIT_WSL_CAPTURE_CRASH) < 0 && errno != EEXIST)
    {
        LOG_ERROR("symlink(/init, /" LX_INIT_WSL_CAPTURE_CRASH ") failed {}", errno);
        return;
    }

    // If the first character is a pipe, then the kernel will interpret this path as a command.
    constexpr auto core_pattern = "|/" LX_INIT_WSL_CAPTURE_CRASH " %t %E %p %s";
    WriteToFile("/proc/sys/kernel/core_pattern", core_pattern);
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_GET_DISK& Message, const gsl::span<gsl::byte>& Buffer)
{
    wsl::shared::MessageWriter<WSLC_GET_DISK_RESULT> writer;

    try
    {
        auto deviceName = GetLunDeviceName(Message.ScsiLun);

        writer->Result = 0;
        writer.WriteString("/dev/" + deviceName);
    }
    catch (...)
    {
        writer->Result = wil::ResultFromCaughtException();
    }

    Transaction.Send<WSLC_GET_DISK::TResponse>(writer.Span());
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_LISTDIR& Message, const gsl::span<gsl::byte>& Buffer)
{
    wsl::shared::MessageWriter<WSLC_LISTDIR_RESULT> writer;

    try
    {
        const auto* path = wsl::shared::string::FromMessageBuffer<WSLC_LISTDIR>(Buffer);
        THROW_ERRNO_IF(EINVAL, path == nullptr);

        wil::unique_dir dir{opendir(path)};
        THROW_LAST_ERROR_IF(!dir);

        std::vector<std::string> entries;
        for (dirent64* entry = readdir64(dir.get()); entry != nullptr; entry = readdir64(dir.get()))
        {
            const std::string_view name{entry->d_name};
            if (name == "." || name == "..")
            {
                continue;
            }

            entries.emplace_back(name);
        }

        auto pointers = wsl::shared::string::StringPointersFromArray(entries, false);
        writer.WriteStringArray(writer->EntriesIndex, pointers.data(), pointers.size());
        writer->Result = 0;
    }
    catch (...)
    {
        writer->Result = wil::ResultFromCaughtException();
    }

    Transaction.Send<WSLC_LISTDIR::TResponse>(writer.Span());
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel,
    wsl::shared::Transaction& Transaction,
    const WSLC_GET_GUEST_CAPABILITIES& Message,
    const gsl::span<gsl::byte>& Buffer)
{
    WSLC_GET_GUEST_CAPABILITIES_RESULT response{};
    response.Header.MessageType = WSLC_GET_GUEST_CAPABILITIES_RESULT::Type;
    response.Header.MessageSize = sizeof(response);

    auto pool = UtilReadHvPciSwiotlbPool();
    response.HvPciSwiotlbBase = pool.Base;
    response.HvPciSwiotlbSize = pool.Size;

    Transaction.Send<WSLC_GET_GUEST_CAPABILITIES_RESULT>(response);
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_ACCEPT& Message, const gsl::span<gsl::byte>& Buffer)
{
    sockaddr_vm SocketAddress{};
    wil::unique_fd ListenSocket{UtilListenVsockAnyPort(&SocketAddress, 1, true)};
    THROW_LAST_ERROR_IF(!ListenSocket);

    Transaction.SendResultMessage<uint32_t>(SocketAddress.svm_port);

    wil::unique_fd Socket{
        UtilAcceptVsock(ListenSocket.get(), SocketAddress, SESSION_LEADER_ACCEPT_TIMEOUT_MS, Message.Fd != -1 ? SOCK_CLOEXEC : 0)};
    THROW_LAST_ERROR_IF(!Socket);

    if (Message.Fd != -1)
    {
        THROW_LAST_ERROR_IF(dup2(Socket.get(), Message.Fd) < 0);
    }
    else
    {
        Transaction.SendResultMessage<int32_t>(Socket.get());
        Socket.release();
    }
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_CONNECT& Message, const gsl::span<gsl::byte>& Buffer)
{
    int32_t result = -EINVAL;
    auto sendResult = wil::scope_exit([&]() { Transaction.SendResultMessage(result); });

    auto fd = UtilConnectVsock(Message.HostPort, true);
    if (!fd)
    {
        result = -errno;
    }
    else
    {
        result = fd.release();
    }
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_UNIX_CONNECT& Message, const gsl::span<gsl::byte>& Buffer)
{
    // Make sure to close the channel since no more messages can be processed after this.
    auto closeChannel = wil::scope_exit([&]() { Channel.Close(); });

    int result = -1;
    auto sendResult = wil::scope_exit([&]() { Transaction.SendResultMessage(result); });

    const auto* path = wsl::shared::string::FromSpan(Buffer, Message.PathOffset);
    THROW_ERRNO_IF(EINVAL, path == nullptr);

    wil::unique_fd socket;

    try
    {
        socket = UtilConnectUnix(path);
        result = 0;
    }
    catch (...)
    {
        result = wil::ResultFromCaughtException();
    }

    if (result != 0)
    {
        return;
    }

    sendResult.reset();

    // Relay data between the two sockets.
    pollfd pollDescriptors[2];
    pollDescriptors[0].fd = socket.get();
    pollDescriptors[0].events = POLLIN;
    pollDescriptors[1].fd = Channel.Socket();
    pollDescriptors[1].events = POLLIN;

    std::vector<gsl::byte> relayBuffer;
    while (true)
    {
        auto result = poll(pollDescriptors, COUNT_OF(pollDescriptors), -1);
        THROW_LAST_ERROR_IF(result < 0);

        if (pollDescriptors[0].revents & (POLLIN | POLLHUP | POLLERR))
        {
            auto bytesRead = UtilReadBuffer(pollDescriptors[0].fd, relayBuffer);
            if (bytesRead < 0)
            {
                LOG_ERROR("read failed {}", errno);
                break;
            }
            else if (bytesRead == 0)
            {
                // Unix socket has been closed. Gracefully half-close the
                // hvsocket so the Windows side receives a clean EOF instead
                // of ERROR_BROKEN_PIPE.
                pollDescriptors[0].fd = -1;
                if (shutdown(Channel.Socket(), SHUT_WR) < 0)
                {
                    LOG_ERROR("shutdown({}, SHUT_WR) failed {}", Channel.Socket(), errno);
                }

                break;
            }
            else if (UtilWriteBuffer(Channel.Socket(), relayBuffer.data(), bytesRead) < 0)
            {
                LOG_ERROR("write failed {}", errno);
                break;
            }
        }

        if (pollDescriptors[1].revents & (POLLIN | POLLHUP | POLLERR))
        {
            auto bytesRead = UtilReadBuffer(pollDescriptors[1].fd, relayBuffer);
            if (bytesRead < 0)
            {
                LOG_ERROR("read failed {}", errno);
                break;
            }
            else if (bytesRead == 0)
            {
                // hvsocket has been closed.
                pollDescriptors[1].fd = -1;

                // Shutdown the write side of the socket. This is required so docker knows when stdin is in EOF for instance.
                if (shutdown(socket.get(), SHUT_WR) < 0)
                {
                    LOG_ERROR("shutdown({}, SHUT_WR) failed {}", socket.get(), errno);
                }
            }
            else if (UtilWriteBuffer(socket.get(), relayBuffer.data(), bytesRead) < 0)
            {
                if (errno == ECONNRESET || errno == EPIPE)
                {
                    // The other side of the socket has been closed. This isn't necessarily an error, so stop relaying this direction.
                    pollDescriptors[1].fd = -1;
                    continue;
                }

                LOG_ERROR("write failed {}", errno);
                break;
            }
        }
    }
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_TTY_RELAY& Message, const gsl::span<gsl::byte>&)
{
    THROW_LAST_ERROR_IF(fcntl(Message.TtyMaster, F_SETFL, O_NONBLOCK) < 0);

    wsl::shared::SocketChannel TerminalControlChannel({Message.TtyControl}, "TerminalControl");

    pollfd pollDescriptors[3];

    pollDescriptors[0].fd = Message.Socket;
    pollDescriptors[0].events = POLLIN;
    pollDescriptors[1].fd = Message.TtyMaster;
    pollDescriptors[1].events = POLLIN;
    pollDescriptors[2].fd = Message.TtyControl;
    pollDescriptors[2].events = POLLIN;

    std::vector<gsl::byte> pendingStdin;
    std::vector<gsl::byte> buffer;

    Channel.Close();

    while (true)
    {
        ssize_t bytesWritten = 0;
        auto result = poll(pollDescriptors, COUNT_OF(pollDescriptors), pendingStdin.empty() ? -1 : 100);
        if (!pendingStdin.empty())
        {
            bytesWritten = write(Message.TtyMaster, pendingStdin.data(), pendingStdin.size());
            if (bytesWritten < 0)
            {
                if (errno != EAGAIN && errno != EWOULDBLOCK)
                {
                    LOG_ERROR("delayed stdin write failed {}", errno);
                }
            }
            else
            {
                WI_ASSERT(static_cast<size_t>(bytesWritten) <= pendingStdin.size());

                pendingStdin.erase(pendingStdin.begin(), pendingStdin.begin() + bytesWritten);
            }
        }

        if (result < 0)
        {
            LOG_ERROR("poll failed {}", errno);
            break;
        }

        // Relay stdin.
        if (pollDescriptors[0].revents & (POLLIN | POLLHUP | POLLERR) && pendingStdin.empty())
        {
            auto bytesRead = UtilReadBuffer(pollDescriptors[0].fd, buffer);
            if (bytesRead < 0)
            {
                LOG_ERROR("read failed {}", errno);
                break;
            }
            else if (bytesRead == 0)
            { // Stdin has been closed.
                pollDescriptors[0].fd = -1;

                CLOSE(Message.TtyMaster);
            }
            else
            {
                bytesWritten = write(Message.TtyMaster, buffer.data(), bytesRead);
                if (bytesWritten < 0)
                {
                    //
                    // If writing on stdin's pipe would block, mark the write as pending and continue.
                    // This is required because blocking on the write() could lead to a deadlock if the child process
                    // is blocking trying to write on stderr / stdout while the relay tries to write stdin.
                    //

                    if (errno == EWOULDBLOCK || errno == EAGAIN)
                    {
                        assert(pendingStdin.empty());
                        pendingStdin.assign(buffer.begin(), buffer.begin() + bytesRead);
                    }
                    else
                    {
                        LOG_ERROR("write failed {}", errno);
                        break;
                    }
                }
                else if (bytesWritten < bytesRead)
                {
                    // Partial write — buffer the remaining bytes for the next iteration.
                    pendingStdin.assign(buffer.begin() + bytesWritten, buffer.begin() + bytesRead);
                }
            }
        }

        // Relay stdout & stderr
        if (pollDescriptors[1].revents & (POLLIN | POLLHUP | POLLERR))
        {
            auto bytesRead = UtilReadBuffer(pollDescriptors[1].fd, buffer);
            if (bytesRead <= 0)
            {
                if (bytesRead < 0 && errno != EIO)
                {
                    LOG_ERROR("read failed {} {}", bytesRead, errno);
                }

                // The tty has been closed, stop relaying.
                CLOSE(pollDescriptors[1].fd);
                pollDescriptors[1].fd = -1;
                break;
            }

            bytesWritten = UtilWriteBuffer(Message.Socket, buffer.data(), bytesRead);
            if (bytesWritten < 0)
            {
                LOG_ERROR("write failed {}", errno);
                CLOSE(pollDescriptors[1].fd);
                pollDescriptors[1].fd = -1;
            }
        }

        // Process message from the terminal control channel.
        if (pollDescriptors[2].revents & (POLLIN | POLLHUP | POLLERR))
        {
            auto [ttyMessage, _] = TerminalControlChannel.ReceiveMessageOrClosed<WSLC_TERMINAL_CHANGED>();

            //
            // A zero-byte read means that the control channel has been closed
            // and that the relay process should exit.
            //

            if (ttyMessage == nullptr)
            {
                break;
            }

            winsize terminal{};
            terminal.ws_col = ttyMessage->Columns;
            terminal.ws_row = ttyMessage->Rows;
            if (ioctl(Message.TtyMaster, TIOCSWINSZ, &terminal))
            {
                LOG_ERROR("ioctl({}, TIOCSWINSZ) failed {}", Message.TtyMaster, errno);
            }
        }
    }

    // Shutdown sockets and tty
    UtilSocketShutdown(Message.Socket, SHUT_WR);
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_FORK& Message, const gsl::span<gsl::byte>& Buffer)
{
    sockaddr_vm SocketAddress{};
    wil::unique_fd ListenSocket{UtilListenVsockAnyPort(&SocketAddress, 1, true)};
    THROW_LAST_ERROR_IF(!ListenSocket);

    WSLC_FORK_RESULT Response{};
    Response.Header.MessageSize = sizeof(Response);
    Response.Header.MessageType = WSLC_FORK_RESULT::Type;
    Response.Port = SocketAddress.svm_port;

    std::promise<pid_t> childPid;

    {
        auto childLogic = [ListenSocketFd = ListenSocket.get(), SocketAddress, &Channel, &Message, &childPid]() mutable {
            bool futureSet = false;
            try
            {
                wil::unique_fd ListenSocket;

                // Close parent channel
                if (Message.ForkType == WSLC_FORK::Process || Message.ForkType == WSLC_FORK::Pty)
                {
                    Channel.Close();

                    THROW_LAST_ERROR_IF(UtilClearSignalMask() < 0);
                }

                if (Message.ForkType == WSLC_FORK::Thread)
                {
                    // If this is a thread, detach from the process' fd table.
                    // This prevents other threads from creating child processes that could inherit fds that this thread could create.
                    // N.B. This needs to happen before childPid is signalled to ensure that ListenSocket() is not closed by the parent before getting duplicated in the child's fd table.
                    THROW_LAST_ERROR_IF(unshare(CLONE_FILES) < 0);
                }

                // ListenSocket should only be assigned after this thread is guaranteed to have its own fd table (either via unshare() or a child process).
                ListenSocket.reset(ListenSocketFd);
                childPid.set_value(getpid());
                futureSet = true;

                wil::unique_fd ProcessSocket{UtilAcceptVsock(ListenSocket.get(), SocketAddress, SESSION_LEADER_ACCEPT_TIMEOUT_MS)};
                THROW_LAST_ERROR_IF(!ProcessSocket);

                ListenSocket.reset();

                auto subChannel = wsl::shared::SocketChannel{std::move(ProcessSocket), "ForkedChannel"};
                ProcessMessages(subChannel);
            }
            catch (...)
            {
                LOG_CAUGHT_EXCEPTION();
                if (!futureSet)
                {
                    childPid.set_exception(std::current_exception());
                }
            }
        };

        if (Message.ForkType == WSLC_FORK::Thread)
        {
            std::thread thread{std::move(childLogic)};
            thread.detach();

            Response.Pid = childPid.get_future().get();
        }
        else if (Message.ForkType == WSLC_FORK::Process)
        {
            Response.Pid = UtilCreateChildProcess("CreateChildProcess", std::move(childLogic));
        }
        else if (Message.ForkType == WSLC_FORK::Pty)
        {
            THROW_LAST_ERROR_IF(prctl(PR_SET_CHILD_SUBREAPER, 1) < 0);

            winsize ttySize{};
            ttySize.ws_col = Message.TtyColumns;
            ttySize.ws_row = Message.TtyRows;

            wil::unique_fd ttyMaster;
            auto result = forkpty(ttyMaster.addressof(), nullptr, nullptr, &ttySize);
            THROW_ERRNO_IF(errno, result < 0);

            if (result == 0) // Child
            {
                try
                {
                    childLogic();
                }
                CATCH_LOG();
                exit(0);
            }

            Response.PtyMasterFd = ttyMaster.release();
            Response.Pid = result;
        }
        else
        {
            LOG_ERROR("Unexpected fork type: {}", Message.Type);
            THROW_ERRNO(EINVAL);
        }
    }

    ListenSocket.reset();
    Transaction.Send(Response);
}

template <typename TMessage>
void HandleMountMessage(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const TMessage& Message, const gsl::span<gsl::byte>& Buffer)
{
    WSLC_MOUNT_RESULT response{};
    response.Header.MessageType = WSLC_MOUNT_RESULT::Type;
    response.Header.MessageSize = sizeof(response);

    try
    {
        auto readField = [&](unsigned int index) -> const char* {
            if (index > 0)
            {
                return wsl::shared::string::FromSpan(Buffer, index);
            }

            return "";
        };

        const char* mountOptions = readField(Message.OptionsIndex);
        mountutil::ParsedOptions options{};
        if (Message.OptionsIndex > 0)
        {
            options = mountutil::MountParseFlags(mountOptions);
        }

        const char* source = readField(Message.SourceIndex);
        const char* target = readField(Message.DestinationIndex);

        // Chroot without OverlayFs is not supported — the chroot logic depends on the overlay target path.
        THROW_ERRNO_IF(EINVAL, WI_IsFlagSet(Message.Flags, WSLC_MOUNT::Chroot) && !WI_IsFlagSet(Message.Flags, WSLC_MOUNT::OverlayFs));

        auto type = readField(Message.TypeIndex);
        if constexpr (std::is_same_v<TMessage, WSLC_MOUNT_VIRTIOFS>)
        {
            const char* childName = readField(Message.ChildNameIndex);
            THROW_ERRNO_IF(EINVAL, !wsl::shared::string::IsEqual(type, VIRTIO_FS_TYPE));
            THROW_LAST_ERROR_IF(MountVirtioFsChild(source, childName, target, mountOptions) < 0);
        }
        else
        {
            THROW_LAST_ERROR_IF(UtilMount(source, target, type, options.MountFlags, options.StringOptions.c_str(), c_defaultRetryTimeout) < 0);
        }

        // Workaround for a Linux bug where virtiofs permissions aren't properly propagated when an overlay is mounted on top of a virtiofs share before the permissions have been fetched.
        // TODO: Remove once fixed upstream.
        if (wsl::shared::string::IsEqual(type, VIRTIO_FS_TYPE))
        {
            struct stat targetStat{};
            if (stat(target, &targetStat) < 0)
            {
                LOG_ERROR("stat({}) after virtiofs mount failed {}", target, errno);
            }
        }

        std::optional<std::string> overlayTarget;
        if (WI_IsFlagSet(Message.Flags, WSLC_MOUNT::OverlayFs))
        {
            overlayTarget.emplace(target + std::string("-rw"));
            if (std::filesystem::exists(overlayTarget->c_str()))
            {
                LOG_ERROR("Overlay directory already exists: {}", overlayTarget.value());
                THROW_ERRNO(EEXIST);
            }

            THROW_LAST_ERROR_IF(UtilMountOverlayFs(overlayTarget->c_str(), target));

            if (WI_IsFlagSet(Message.Flags, WSLC_MOUNT::Chroot))
            {
                // If this is a chroot, simply mounts the overlay on top of the "-rw" folder.
                // We'll chroot into it later, so moving the mountpoint isn't needed.
                target = overlayTarget->c_str();

                // Move standard filesystem mounts into the chroot.
                // MS_MOVE moves the entire subtree, so /dev/pts comes with /dev and /sys/fs/cgroup comes with /sys.
                for (const auto* mountPoint : {"/dev", "/proc", "/sys"})
                {
                    auto chrootTarget = std::format("{}{}", target, mountPoint);
                    std::filesystem::create_directories(chrootTarget);

                    THROW_LAST_ERROR_IF(mount(mountPoint, chrootTarget.c_str(), "none", MS_MOVE, nullptr) < 0);
                }

                THROW_LAST_ERROR_IF(MountInit(std::format("{}/init", target).c_str()) < 0); // Required to call /gns later

                // If it exists, mount /etc/resolv.conf
                if (std::filesystem::exists("/etc/resolv.conf"))
                {
                    THROW_LAST_ERROR_IF(UtilMountFile("/etc/resolv.conf", std::format("{}/etc/resolv.conf", target).c_str()) < 0);
                }

                // If the modules were previously mounted, move them to the chroot.
                if (g_state.ModulesMountPoint.has_value())
                {
                    auto chrootTarget = std::format("{}/{}", target, g_state.ModulesMountPoint->native());
                    std::filesystem::create_directories(chrootTarget);

                    THROW_LAST_ERROR_IF(mount(g_state.ModulesMountPoint->c_str(), chrootTarget.c_str(), "none", MS_MOVE, nullptr) < 0);
                }
            }
            else
            {
                // Move the "-rw" mount to its final target.
                THROW_LAST_ERROR_IF(mount(overlayTarget->c_str(), target, "none", MS_MOVE, nullptr) < 0);

                // Clean up the underlying mount point
                THROW_LAST_ERROR_IF(umount((overlayTarget.value() + "/rw").c_str()));

                std::error_code error;
                std::filesystem::remove_all(overlayTarget.value(), error);
                if (error.value() != 0)
                {
                    THROW_ERRNO(error.value());
                }
            }
        }

        if (WI_IsFlagSet(Message.Flags, WSLC_MOUNT::Chroot))
        {
            THROW_LAST_ERROR_IF(Chroot(target) < 0);

            // Recreate the /init symlinks inside the new root.
            THROW_LAST_ERROR_IF(symlink("/init", "/" LX_INIT_WSL_CAPTURE_CRASH) < 0 && errno != EEXIST);
            THROW_LAST_ERROR_IF(symlink("/init", "/" LX_INIT_WSLC_GPU_HOOK) < 0 && errno != EEXIST);

            WriteWslcCdiSpec();
            WriteDockerDaemonConfig();

            // Start the memory reduction thread now that procfs is in its final location.
            static std::once_flag memoryReductionFlag;
            std::call_once(memoryReductionFlag, [] {
                try
                {
                    std::thread([] { RunMemoryReduction(LxMiniInitMemoryReclaimModeDropCache); }).detach();
                }
                CATCH_LOG()
            });
        }

        response.Result = 0;
    }
    catch (...)
    {
        LOG_CAUGHT_EXCEPTION();
        response.Result = wil::ResultFromCaughtException();
    }

    Transaction.Send<WSLC_MOUNT_RESULT>(response);
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_MOUNT& Message, const gsl::span<gsl::byte>& Buffer)
{
    HandleMountMessage(Channel, Transaction, Message, Buffer);
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_MOUNT_VIRTIOFS& Message, const gsl::span<gsl::byte>& Buffer)
{
    HandleMountMessage(Channel, Transaction, Message, Buffer);
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_MOUNT_MODULES& Message, const gsl::span<gsl::byte>& Buffer)
{
    WSLC_MOUNT_RESULT response{};
    response.Header.MessageType = WSLC_MOUNT_RESULT::Type;
    response.Header.MessageSize = sizeof(response);

    try
    {
        assert(!g_state.ModulesMountPoint.has_value());

        utsname unameBuffer{};
        THROW_LAST_ERROR_IF(uname(&unameBuffer) < 0);

        const char* source = wsl::shared::string::FromSpan(Buffer, Message.SourceIndex);
        THROW_LAST_ERROR_IF(UtilMount(source, c_kernelModulesVhdMountPoint, "ext4", MS_RDONLY, nullptr, c_defaultRetryTimeout) < 0);

        auto unmountVhd = wil::scope_exit([&]() {
            if (umount(c_kernelModulesVhdMountPoint) < 0)
            {
                LOG_ERROR("umount({}) failed {}", c_kernelModulesVhdMountPoint, errno);
            }
        });

        g_state.ModulesMountPoint = std::format("/lib/modules/{}", unameBuffer.release);
        const std::string modulesSource = std::format("{}/{}/modules", c_kernelModulesVhdMountPoint, unameBuffer.release);
        THROW_LAST_ERROR_IF(
            UtilMount(modulesSource.c_str(), g_state.ModulesMountPoint->c_str(), nullptr, (MS_BIND | MS_REC), nullptr, c_defaultRetryTimeout) < 0);

        response.Result = 0;
    }
    catch (...)
    {
        LOG_CAUGHT_EXCEPTION();
        response.Result = wil::ResultFromCaughtException();
    }

    Transaction.Send<WSLC_MOUNT_RESULT>(response);
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_EXEC& Message, const gsl::span<gsl::byte>& Buffer)
{
    auto Executable = wsl::shared::string::FromSpan(Buffer, Message.ExecutableIndex);
    auto ArgumentArray = wsl::shared::string::ArrayFromSpan(Buffer, Message.CommandLineIndex);
    auto ArgumentPointers = wsl::shared::string::StringPointersFromArray(ArgumentArray, true);

    auto EnvironmentArray = wsl::shared::string::ArrayFromSpan(Buffer, Message.EnvironmentIndex);
    auto EnvironmentPointers = wsl::shared::string::StringPointersFromArray(EnvironmentArray, true);

    execvpe(Executable, (char* const*)(ArgumentPointers.data()), (char* const*)(EnvironmentPointers.data()));

    // Only reached if exec() fails
    Transaction.SendResultMessage<int32_t>(errno);
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_PORT_RELAY& Message, const gsl::span<gsl::byte>& Buffer)
{
    sockaddr_vm SocketAddress{};
    wil::unique_fd ListenSocket{UtilListenVsockAnyPort(&SocketAddress, 10, false)};
    THROW_LAST_ERROR_IF(!ListenSocket);

    Transaction.SendResultMessage<uint32_t>(SocketAddress.svm_port);
    Channel.Close();
    UtilSetThreadName("PortRelay");

    // If the host end of a relay socket is reset, a write will raise SIGPIPE. Ignore it so
    // the failure surfaces as an EPIPE return value (handled by the relay loop) instead of
    // terminating this forked PortRelay process and tearing down the vsock accept listener.
    THROW_LAST_ERROR_IF(signal(SIGPIPE, SIG_IGN) == SIG_ERR);

    RunLocalHostRelay(SocketAddress, ListenSocket.get());
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_SIGNAL& Message, const gsl::span<gsl::byte>& Buffer)
{
    auto result = kill(Message.Pid, Message.Signal);
    Transaction.SendResultMessage(result < 0 ? errno : 0);
}

void HandleMessageImpl(wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_UNMOUNT&, const gsl::span<gsl::byte>& Buffer)
{
    auto* path = wsl::shared::string::FromMessageBuffer<WSLC_UNMOUNT>(Buffer);
    auto result = umount(path) < 0 ? errno : 0;
    if (result == 0)
    {
        result = rmdir(path) < 0 ? errno : 0;
    }

    Transaction.SendResultMessage<int32_t>(result);
}

// See WSLC_REPLAY_CHANGES. A path that is gone, or is a symlink (which chmod would follow), is replayed on its nearest
// existing directory, so a deletion or a rename is seen too.
void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_REPLAY_CHANGES& Message, const gsl::span<gsl::byte>& Buffer)
{
    int32_t result = 0;

    try
    {
        const auto* mountPoint = wsl::shared::string::FromSpan(Buffer, Message.MountPointIndex);
        const auto paths = wsl::shared::string::ArrayFromSpan(Buffer, Message.PathsIndex);

        wil::unique_fd root{open(mountPoint, O_PATH | O_DIRECTORY | O_CLOEXEC)};
        THROW_LAST_ERROR_IF(!root);

        const std::filesystem::path parent{".."};
        for (const auto& path : paths)
        {
            std::filesystem::path target{path.empty() ? "." : path};

            // Never look outside the mount.
            if (target.is_absolute() || std::find(target.begin(), target.end(), parent) != target.end())
            {
                continue;
            }

            while (true)
            {
                struct stat status{};
                if (fstatat(root.get(), target.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0 && !S_ISLNK(status.st_mode))
                {
                    if (fchmodat(root.get(), target.c_str(), status.st_mode & 07777, 0) < 0)
                    {
                        LOG_ERROR("fchmodat({}/{}) failed {}", mountPoint, target.c_str(), errno);
                    }

                    break;
                }

                if (target == ".")
                {
                    break;
                }

                target = target.has_parent_path() ? target.parent_path() : std::filesystem::path{"."};
            }
        }
    }
    catch (...)
    {
        result = wil::ResultFromCaughtException();
    }

    Transaction.SendResultMessage<int32_t>(result);
}

int WriteFileAtomic(const std::filesystem::path& Path, const gsl::span<gsl::byte>& Content, int Permissions)
{
    // Every step goes through the same directory fd so the staging file and the rename target can't diverge.
    wil::unique_fd directory{open(Path.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
    if (!directory)
    {
        return errno;
    }

    const auto name = Path.filename();
    auto tmpName = name;
    tmpName += ".tmp";

    // Always stage into a freshly created regular file. Opening a leftover FIFO or device would block or have side effects.
    if (unlinkat(directory.get(), tmpName.c_str(), 0) < 0 && errno != ENOENT)
    {
        return errno;
    }

    wil::unique_fd fd{openat(directory.get(), tmpName.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, Permissions)};
    if (!fd)
    {
        return errno;
    }

    auto removeTmp = wil::scope_exit([&]() { unlinkat(directory.get(), tmpName.c_str(), 0); });

    if (UtilWriteBuffer(fd.get(), Content) != static_cast<ssize_t>(Content.size()) || fsync(fd.get()) < 0)
    {
        return errno;
    }

    fd.reset();

    if (renameat(directory.get(), tmpName.c_str(), directory.get(), name.c_str()) < 0)
    {
        return errno;
    }

    removeTmp.release();

    // The rename is only durable once the directory entry is flushed.
    if (fsync(directory.get()) < 0)
    {
        return errno;
    }

    return 0;
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_WRITE_FILE& Message, const gsl::span<gsl::byte>& Buffer)
{
    if (Message.PathIndex >= Buffer.size() || Message.ContentIndex > Buffer.size() ||
        Message.ContentLength > Buffer.size() - Message.ContentIndex)
    {
        Transaction.SendResultMessage<int32_t>(EINVAL);
        return;
    }

    const auto* path = wsl::shared::string::FromSpan(Buffer, Message.PathIndex);
    const auto content = Buffer.subspan(Message.ContentIndex, Message.ContentLength);

    if (WI_IsFlagClear(Message.Flags, WSLCWriteFileFlagsNoCreateParents) && UtilMkdirPath(path, 0755, true) < 0)
    {
        Transaction.SendResultMessage<int32_t>(errno);
        return;
    }

    // Atomic writes always create or replace the target, so OpenFlags does not apply.
    if (WI_IsFlagSet(Message.Flags, WSLCWriteFileFlagsAtomic))
    {
        Transaction.SendResultMessage<int32_t>(WriteFileAtomic(path, content, Message.Permissions));
        return;
    }

    int result = 0;
    wil::unique_fd fd{open(path, Message.OpenFlags, Message.Permissions)};
    if (!fd)
    {
        result = errno;
    }
    else if (UtilWriteBuffer(fd.get(), content) != static_cast<ssize_t>(content.size()))
    {
        result = errno;
    }

    Transaction.SendResultMessage<int32_t>(result);
}

int ReadFileWithLimit(const char* Path, size_t MaxSize, std::string& Content)
{
    // O_NONBLOCK keeps a FIFO from blocking the open so the regular-file check below can reject it.
    wil::unique_fd fd{open(Path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
    if (!fd)
    {
        return errno;
    }

    struct stat status{};
    if (fstat(fd.get(), &status) < 0)
    {
        return errno;
    }

    if (!S_ISREG(status.st_mode))
    {
        return EINVAL;
    }

    if (static_cast<size_t>(status.st_size) > MaxSize)
    {
        return EFBIG;
    }

    // Read one byte past MaxSize so a file that grew after fstat is still rejected.
    Content.resize(MaxSize + 1);
    size_t offset = 0;
    while (offset < Content.size())
    {
        const auto bytesRead = TEMP_FAILURE_RETRY(read(fd.get(), Content.data() + offset, Content.size() - offset));
        if (bytesRead < 0)
        {
            return errno;
        }

        if (bytesRead == 0)
        {
            break;
        }

        offset += bytesRead;
    }

    if (offset > MaxSize)
    {
        return EFBIG;
    }

    Content.resize(offset);
    return 0;
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_READ_FILE& Message, const gsl::span<gsl::byte>& Buffer)
{
    wsl::shared::MessageWriter<WSLC_READ_FILE_RESULT> writer;

    try
    {
        const auto* path = wsl::shared::string::FromSpan(Buffer, Message.PathIndex);

        std::string content;
        writer->Result = ReadFileWithLimit(path, Message.MaxSize, content);
        if (writer->Result == 0)
        {
            auto output = writer.InsertBuffer(writer->ContentIndex, content.size());
            gsl::copy(gsl::as_bytes(gsl::make_span(content)), output);
        }
    }
    catch (...)
    {
        writer->Result = wil::ResultFromCaughtException();
    }

    Transaction.Send<WSLC_READ_FILE::TResponse>(writer.Span());
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_DETACH& Message, const gsl::span<gsl::byte>& Buffer)
{
    sync();

    Transaction.SendResultMessage<int32_t>(DetachScsiDisk(Message.Lun));
}

template <typename TMessage, typename... Args>
void HandleMessage(wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, LX_MESSAGE_TYPE Type, const gsl::span<gsl::byte>& Buffer)
{
    if (TMessage::Type == Type)
    {
        if (Buffer.size() < sizeof(TMessage))
        {
            LOG_ERROR("Received message {}, but size is too small: {}. Expected {}", Type, Buffer.size(), sizeof(TMessage));
            THROW_ERRNO(EINVAL);
        }

        const auto Message = gslhelpers::try_get_struct<TMessage>(Buffer);
        HandleMessageImpl(Channel, Transaction, *Message, Buffer);

        return;
    }
    else
    {
        if constexpr (sizeof...(Args) > 0)
        {
            HandleMessage<Args...>(Channel, Transaction, Type, Buffer);
        }
        else
        {
            LOG_ERROR("Received unknown message type: {}", Type);
            THROW_ERRNO(EINVAL);
        }
    }
}

void HandleMessageImpl(
    wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, const WSLC_WATCH_PROCESSES& Message, const gsl::span<gsl::byte>& Buffer)
{
    // Create a signalfd to watch for SIGCHLD
    sigset_t mask{};
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    THROW_LAST_ERROR_IF(UtilSaveBlockedSignals(mask) < 0);

    wil::unique_fd signalFd = signalfd(-1, &mask, SFD_CLOEXEC);
    THROW_LAST_ERROR_IF(signalFd.get() < 0);

    Transaction.SendResultMessage<uint32_t>(0);

    // Poll for either a received signal or a new message on the channel.
    pollfd polls[2]{};
    polls[0].fd = signalFd.get();
    polls[0].events = POLLIN;
    polls[1].fd = Channel.Socket();
    polls[1].events = POLLIN;

    while (true)
    {
        auto result = poll(polls, COUNT_OF(polls), -1);
        THROW_LAST_ERROR_IF(result < 0);

        // TODO: Check for poll errors
        if (polls[0].revents & POLLIN)
        {
            signalfd_siginfo sigInfo{};
            auto bytes = TEMP_FAILURE_RETRY(read(signalFd.get(), &sigInfo, sizeof(signalfd_siginfo)));

            THROW_LAST_ERROR_IF(bytes < 0);
            if (bytes != sizeof(sigInfo))
            {
                LOG_ERROR("Unexpected read size: {} (expected {})", bytes, sizeof(sigInfo));
                THROW_ERRNO(EINVAL);
            }

            if (sigInfo.ssi_signo != SIGCHLD)
            {
                LOG_ERROR("Received unexpected signal from signalfd: {}", sigInfo.ssi_signo);
                THROW_LAST_ERROR_IF(EINVAL);
            }

            // We received a SIGCHLD. This means that one or more children processes have exited.

            bool exitedProcess = false; // Sanity check

            while (true)
            {
                int status{};
                result = waitpid(-1, &status, WNOHANG);
                if (result < 0 && errno != ECHILD)
                {
                    THROW_LAST_ERROR();
                }

                if (result <= 0)
                {
                    break;
                }

                exitedProcess = true;

                WSLC_PROCESS_EXITED message{};
                message.Pid = result;
                if (WIFSIGNALED(status))
                {
                    message.Signaled = true;
                    message.Code = WTERMSIG(status);
                }
                else if (WIFEXITED(status))
                {
                    message.Code = WEXITSTATUS(status);
                }
                else
                {
                    LOG_ERROR("Received SIGCHLD for process that was neither signaled nor exited. Pid: {}, Status: {}", result, status);
                }

                // Async notification - not a transaction reply
                Channel.SendMessage(message);
            }

            if (!exitedProcess)
            {
                LOG_ERROR("Received SIGCHLD but no children have exited");
            }
        }

        if (polls[1].revents & POLLIN)
        {
            auto [message, _] = Channel.ReceiveMessageOrClosed<MESSAGE_HEADER>();
            if (message == nullptr)
            {
                break;
            }
            else
            {
                LOG_ERROR("Received unexpected message: {}", message->MessageType);
                THROW_ERRNO(EINVAL);
            }
        }
    }
}

void ProcessMessage(wsl::shared::SocketChannel& Channel, wsl::shared::Transaction& Transaction, LX_MESSAGE_TYPE Type, const gsl::span<gsl::byte>& Buffer)
{
    try
    {
        HandleMessage<WSLC_GET_DISK, WSLC_MOUNT, WSLC_MOUNT_VIRTIOFS, WSLC_MOUNT_MODULES, WSLC_EXEC, WSLC_FORK, WSLC_CONNECT, WSLC_SIGNAL, WSLC_TTY_RELAY, WSLC_PORT_RELAY, WSLC_UNMOUNT, WSLC_DETACH, WSLC_ACCEPT, WSLC_WATCH_PROCESSES, WSLC_UNIX_CONNECT, WSLC_GET_GUEST_CAPABILITIES, WSLC_LISTDIR, WSLC_WRITE_FILE, WSLC_READ_FILE, WSLC_REPLAY_CHANGES>(
            Channel, Transaction, Type, Buffer);
    }
    catch (...)
    {
        LOG_CAUGHT_EXCEPTION();

        // TODO: error message
    }
}

void ProcessMessages(wsl::shared::SocketChannel& Channel)
{
    while (Channel.Connected())
    {
        auto transaction = Channel.ReceiveTransaction();
        auto [Message, Range] = transaction.ReceiveOrClosed<MESSAGE_HEADER>();
        if (Message == nullptr)
        {
            break;
        }

        ProcessMessage(Channel, transaction, Message->MessageType, Range);
    }

    LOG_INFO("Process {} exiting", getpid());
}

int WSLCEntryPoint(int Argc, char* Argv[])
{

    //
    // Perform initial mounts.
    //

    if (UtilMount(nullptr, "/dev", "devtmpfs", MS_SHARED, nullptr) < 0)
    {
        return -1;
    }

    if (UtilMount(nullptr, "/proc", "proc", MS_SHARED, nullptr) < 0)
    {
        return -1;
    }

    if (UtilMount(nullptr, "/sys", "sysfs", MS_SHARED, nullptr) < 0)
    {
        return -1;
    }

    if (UtilMount(nullptr, "/dev/pts", "devpts", MS_NOATIME | MS_NOSUID | MS_NOEXEC, "gid=5,mode=620") < 0)
    {
        return -1;
    }

    if (UtilMount(nullptr, "/sys/fs/cgroup", "cgroup2", 0, nullptr) < 0)
    {
        return -1;
    }

    //
    // Open kmesg for logging and ensure that the file descriptor is not set to one of the standard file descriptors.
    //
    // N.B. This is to work around a rare race condition where init is launched without /dev/console set as the controlling terminal.
    //

    InitializeLogging(false);
    if (g_LogFd <= STDERR_FILENO)
    {
        LOG_ERROR("/init was started without /dev/console");
        if (dup2(g_LogFd, 3) < 0)
        {
            LOG_ERROR("dup2 failed {}", errno);
        }

        close(g_LogFd);
        g_LogFd = 3;
    }

    //
    // Increase the soft and hard limit for number of open file descriptors.
    // N.B. the soft limit shouldn't be too high. See https://github.com/microsoft/WSL/issues/12985 .
    //

    rlimit Limit{};
    Limit.rlim_cur = 1024 * 10;
    Limit.rlim_max = 1024 * 1024;
    if (setrlimit(RLIMIT_NOFILE, &Limit) < 0)
    {
        LOG_ERROR("setrlimit(RLIMIT_NOFILE) failed {}", errno);
        return -1;
    }

    Limit.rlim_cur = 0x4000000;
    Limit.rlim_max = 0x4000000;
    if (setrlimit(RLIMIT_MEMLOCK, &Limit) < 0)
    {
        LOG_ERROR("setrlimit(RLIMIT_MEMLOCK) failed {}", errno);
        return -1;
    }

    //
    // Enable dump collection when processes crash.
    //

    WSLCEnableCrashDumpCollection();

    //
    // Enable logging when processes receive fatal signals.
    //

    if (WriteToFile("/proc/sys/kernel/print-fatal-signals", "1\n") < 0)
    {
        return -1;
    }

    //
    // Set the ephemeral port range
    //

    if (WriteToFile(
            "/proc/sys/net/ipv4/ip_local_port_range",
            std::format("{} {}", c_ephemeralPortRange.first, c_ephemeralPortRange.second).c_str()) < 0)
    {
        return -1;
    }

    THROW_LAST_ERROR_IF(UtilSetSignalHandlers(g_SavedSignalActions, false) < 0);

    sigset_t mask{};
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    THROW_LAST_ERROR_IF(UtilSaveBlockedSignals(mask) < 0);

    //
    // Ensure /dev/console is present and set as the controlling terminal.
    // If opening /dev/console times out, stdout and stderr to the logging file descriptor.
    //

    wil::unique_fd ConsoleFd{};

    try
    {

        wsl::shared::retry::RetryWithTimeout<void>(
            [&]() {
                ConsoleFd = open("/dev/console", O_RDWR | O_CLOEXEC);
                THROW_LAST_ERROR_IF(!ConsoleFd);
            },
            c_defaultRetryPeriod,
            c_defaultRetryTimeout);

        THROW_LAST_ERROR_IF(login_tty(ConsoleFd.get()) < 0);
    }
    catch (...)
    {
        if (dup3(g_LogFd, STDOUT_FILENO, O_CLOEXEC) < 0)
        {
            LOG_ERROR("dup2 failed {}", errno);
        }

        if (dup3(g_LogFd, STDERR_FILENO, O_CLOEXEC) < 0)
        {
            LOG_ERROR("dup2 failed {}", errno);
        }
    }

    //
    // Open /dev/null for stdin.
    //

    {
        wil::unique_fd Fd{TEMP_FAILURE_RETRY(open("/dev/null", O_RDONLY))};
        if (!Fd)
        {
            LOG_ERROR("open({}) failed {}", "/dev/null", errno);
            return -1;
        }

        if (Fd.get() == STDIN_FILENO)
        {
            Fd.release();
        }
        else
        {
            if (TEMP_FAILURE_RETRY(dup2(Fd.get(), STDIN_FILENO)) < 0)
            {
                LOG_ERROR("dup2 failed {}", errno);
                return -1;
            }
        }
    }

    //
    // Enable the loopback interface.
    //

    {
        wil::unique_fd Fd{socket(AF_INET, SOCK_DGRAM, IPPROTO_IP)};
        if (!Fd)
        {
            LOG_ERROR("socket failed {}", errno);
            return -1;
        }

        if (EnableInterface(Fd.get(), "lo") < 0)
        {
            return -1;
        }
    }

    //
    // Make sure not to leak std fds to user processes.
    //

    for (int fd : {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO})
    {
        SetCloseOnExec(fd, true);
    }

    //
    // Establish the message channel with the service via hvsocket.
    //

    wsl::shared::SocketChannel channel = {UtilConnectVsock(LX_INIT_UTILITY_VM_INIT_PORT, true), "mini_init"};
    if (channel.Socket() < 0)
    {
        FATAL_ERROR("Failed to connect to host hvsocket");
    }
    try
    {
        ProcessMessages(channel);
    }
    CATCH_LOG();

    LOG_INFO("Init exiting");

    try
    {
        auto children = ListInitChildProcesses();

        while (!children.empty())
        {

            // send SIGKILL to all running processes.
            for (auto pid : children)
            {
                if (kill(pid, SIGKILL) < 0)
                {
                    LOG_ERROR("Failed to send SIGKILL to {}: {}", pid, errno);
                }
            }

            // Wait for processes to actually exit.
            while (!children.empty())
            {
                auto Result = waitpid(-1, nullptr, 0);
                THROW_ERRNO_IF(errno, Result <= 0);
                LOG_INFO("Process {} exited", Result);
                children.erase(Result);
            }

            children = ListInitChildProcesses();
        }
    }
    CATCH_LOG();

    sync();

    try
    {
        for (auto disk : ListScsiDisks())
        {
            if (DetachScsiDisk(disk) < 0)
            {
                LOG_ERROR("Failed to detach disk: {}", disk);
            }
        }
    }
    CATCH_LOG();

    reboot(RB_POWER_OFF);

    return 0;
}
