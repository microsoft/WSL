// Copyright (C) Microsoft Corporation. All rights reserved.

#include "common.h"
#include "util.h"
#include "SocketChannel.h"
#include "securityaudit/ProcessCreationAuditDecoder.h"
#include "securityaudit/ProcessExecutionAuditDecoder.h"
#include "securityaudit/NetworkAuditDecoder.h"
#include "securityaudit/SystemAuditDecoder.h"
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <dirent.h>
#include <fstream>
#include <netpacket/packet.h>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unordered_map>
#include <vector>
#include <linux/types.h>
#include "ebpf_plugin_loader.h"
#include "ebpf_arch_macros.h"

namespace {
constexpr size_t c_containerIdLength = 64;
constexpr size_t c_maxCachedContainers = 4096;

struct AuditContext
{
    wsl::shared::SocketChannel channel;
    std::atomic<bool> failed{};
    uint32_t categories = LxSecurityAuditNone;
    bool includeCommandLine = false;
    bool wslc = false;
    std::unordered_map<uint64_t, std::string> containerIds;
};

bool IsLowerHex64(std::string_view value)
{
    if (value.size() != c_containerIdLength)
    {
        return false;
    }
    for (const char ch : value)
    {
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f')))
        {
            return false;
        }
    }
    return true;
}

std::optional<std::string> ExtractContainerIdFromCgroupPath(std::string_view path)
{
    // Match 64-hex container IDs bounded by '/', '-', '.', or path ends (e.g. /docker/<id> or docker-<id>.scope).
    size_t index = 0;
    while (index < path.size())
    {
        const auto separator = path.find_first_of("/-.", index);
        const auto tokenEnd = separator == std::string_view::npos ? path.size() : separator;
        const auto token = path.substr(index, tokenEnd - index);
        if (IsLowerHex64(token))
        {
            return std::string(token);
        }
        if (separator == std::string_view::npos)
        {
            break;
        }
        index = separator + 1;
    }
    return {};
}

std::optional<std::string> ReadContainerIdFromProcCgroup(uint32_t pid, bool& fileOpened)
{
    fileOpened = false;
    if (pid == 0)
    {
        return {};
    }
    std::ifstream stream(std::format("/proc/{}/cgroup", pid));
    if (!stream.is_open())
    {
        return {};
    }
    fileOpened = true;
    std::string line;
    while (std::getline(stream, line))
    {
        const auto firstColon = line.find(':');
        if (firstColon == std::string::npos)
        {
            continue;
        }
        const auto secondColon = line.find(':', firstColon + 1);
        if (secondColon == std::string::npos)
        {
            continue;
        }
        if (auto id = ExtractContainerIdFromCgroupPath(std::string_view(line).substr(secondColon + 1)))
        {
            return id;
        }
    }
    return {};
}

std::optional<std::string> FindContainerIdByCgroupInode(uint64_t cgroupId)
{
    constexpr const char* c_cgroupDockerDirs[] = {"/proc/1/root/sys/fs/cgroup/docker", "/sys/fs/cgroup/docker"};
    for (const char* baseDir : c_cgroupDockerDirs)
    {
        wil::unique_dir dir{opendir(baseDir)};
        if (!dir)
        {
            continue;
        }
        while (const auto* entry = readdir(dir.get()))
        {
            const std::string_view name{entry->d_name};
            auto candidate = ExtractContainerIdFromCgroupPath(name);
            if (!candidate)
            {
                continue;
            }
            struct stat st{};
            const auto fullPath = std::format("{}/{}", baseDir, name);
            if (stat(fullPath.c_str(), &st) == 0 && static_cast<uint64_t>(st.st_ino) == cgroupId)
            {
                return candidate;
            }
        }
    }
    return {};
}

void PublishWslcContainerIfNeeded(AuditContext& audit, uint64_t cgroupId, uint32_t pid)
{
    if (!audit.wslc || cgroupId == 0)
    {
        return;
    }
    if (audit.containerIds.contains(cgroupId))
    {
        return;
    }

    bool procOpened = false;
    auto containerId = ReadContainerIdFromProcCgroup(pid, procOpened);
    if (!containerId && !procOpened)
    {
        containerId = FindContainerIdByCgroupInode(cgroupId);
    }

    if (audit.containerIds.size() >= c_maxCachedContainers)
    {
        audit.containerIds.clear();
    }

    if (containerId)
    {
        audit.containerIds.emplace(cgroupId, *containerId);
        LX_INIT_AUDIT_CONTAINER_INFO info{};
        info.Header.MessageType = info.Type;
        info.Header.MessageSize = sizeof(info);
        info.CgroupId = cgroupId;
        memcpy(info.ContainerId, containerId->data(), containerId->size());
        audit.channel.SendMessage(info);
    }
    else if (procOpened)
    {
        // Cache confirmed non-container VM cgroups to avoid repeated /proc reads.
        audit.containerIds.emplace(cgroupId, std::string{});
    }
}

bool ShouldForwardOutcome(bool allowSuccess, bool allowFailure, bool hasResult, int64_t result)
{
    if (!allowSuccess && !allowFailure)
    {
        return false;
    }
    if (allowSuccess && allowFailure)
    {
        return true;
    }
    if (!hasResult)
    {
        return false;
    }
    return result >= 0 ? allowSuccess : allowFailure;
}

bool ShouldForwardNetworkAudit(uint32_t categories, const LX_INIT_NETWORK_AUDIT& message)
{
    return ShouldForwardOutcome(
        (categories & LxSecurityAuditNetworkSuccess) != 0,
        (categories & LxSecurityAuditNetworkFailure) != 0,
        (message.Fields & LxNetworkAuditResult) != 0,
        message.Result);
}

bool ShouldForwardSystemAudit(uint32_t categories, const LX_INIT_SYSTEM_AUDIT& message)
{
    const bool hasResult = (message.Fields & LxSystemAuditResult) != 0;
    switch (message.Operation)
    {
    case LX_SYSTEM_AUDIT_OPERATION::InitModule:
    case LX_SYSTEM_AUDIT_OPERATION::FinitModule:
        return ShouldForwardOutcome((categories & LxSecurityAuditKernelModuleSuccess) != 0, false, hasResult, message.Result);
    case LX_SYSTEM_AUDIT_OPERATION::SetUid:
    case LX_SYSTEM_AUDIT_OPERATION::SetGid:
    case LX_SYSTEM_AUDIT_OPERATION::SetResGid:
        return ShouldForwardOutcome((categories & LxSecurityAuditPrivilegeSuccess) != 0, false, hasResult, message.Result);
    case LX_SYSTEM_AUDIT_OPERATION::SetNamespace:
    case LX_SYSTEM_AUDIT_OPERATION::Unshare:
        return ShouldForwardOutcome(
            (categories & LxSecurityAuditNamespaceSuccess) != 0,
            (categories & LxSecurityAuditNamespaceFailure) != 0,
            hasResult,
            message.Result);
    default:
        return false;
    }
}

std::vector<syscall_config> BuildSyscallConfig(uint32_t categories)
{
    std::vector<syscall_config> syscalls;
    if ((categories & LxSecurityAuditProcessExecution) != 0)
    {
        syscalls.push_back({__NR_execve, true});
    }
    if ((categories & LxSecurityAuditProcessCreation) != 0)
    {
        // The SDK's fork selector controls task_newtask for clone/fork/vfork/clone3, excluding CLONE_THREAD.
        syscalls.push_back({__NR_fork, true});
    }
    if ((categories & (LxSecurityAuditNetworkSuccess | LxSecurityAuditNetworkFailure)) != 0)
    {
        const bool requireSuccess = (categories & LxSecurityAuditNetworkFailure) == 0;
        syscalls.push_back({__NR_socket, requireSuccess});
        syscalls.push_back({__NR_connect, requireSuccess});
        syscalls.push_back({__NR_bind, requireSuccess});
        syscalls.push_back({__NR_accept, requireSuccess});
        syscalls.push_back({__NR_accept4, requireSuccess});
    }
    if ((categories & LxSecurityAuditKernelModuleSuccess) != 0)
    {
        syscalls.push_back({__NR_init_module, true});
        syscalls.push_back({__NR_finit_module, true});
    }
    if ((categories & LxSecurityAuditPrivilegeSuccess) != 0)
    {
        syscalls.push_back({__NR_setuid, true});
        syscalls.push_back({__NR_setgid, true});
        syscalls.push_back({__NR_setresgid, true});
    }
    if ((categories & (LxSecurityAuditNamespaceSuccess | LxSecurityAuditNamespaceFailure)) != 0)
    {
        const bool requireSuccess = (categories & LxSecurityAuditNamespaceFailure) == 0;
        syscalls.push_back({__NR_setns, requireSuccess});
        syscalls.push_back({__NR_unshare, requireSuccess});
    }
    return syscalls;
}

// The SDK invokes event callbacks serially on its polling thread.
void ProcessEvent(void* context, int, void* data, unsigned int size)
{
    auto& audit = *static_cast<AuditContext*>(context);
    try
    {
        if (audit.failed)
        {
            return;
        }

        if (!data)
        {
            LOG_ERROR("Discarding security audit event: null data");
            return;
        }

        if (size < sizeof(event_begin_s))
        {
            LOG_ERROR("Discarding security audit event: size {} is smaller than header size {}", size, sizeof(event_begin_s));
            return;
        }

        event_begin_s header{};
        memcpy(&header, data, sizeof(header));
        if (header.code_bytes_start != CODE_BYTES)
        {
            LOG_ERROR("Discarding security audit event: invalid start marker {:#x}", header.code_bytes_start);
            return;
        }

        if (header.version != VERSION)
        {
            LOG_ERROR("Discarding security audit event: version {} does not match {}", header.version, VERSION);
            return;
        }

        if (header.size != size)
        {
            LOG_ERROR("Discarding security audit event: declared size {} does not match received size {}", header.size, size);
            return;
        }

        const auto bytes = gsl::span<const gsl::byte>{static_cast<const gsl::byte*>(data), size};
        // Malformed records are discarded; transport errors must still stop the collector.
        const auto decode = [&](auto decoder, auto... arguments) {
            try
            {
                return decoder(bytes, arguments...);
            }
            catch (const wil::ResultException& error)
            {
                if (error.GetErrorCode() != EINVAL)
                {
                    throw;
                }
                LOG_ERROR("Discarding invalid security audit record of type {}", header.event_type);
                LOG_CAUGHT_EXCEPTION();
                return decltype(decoder(bytes, arguments...)){};
            }
        };

        if (header.event_type == event_type_fork_process)
        {
            if ((audit.categories & LxSecurityAuditProcessCreation) == 0)
            {
                return;
            }
            auto message = decode(wsl::linux::securityaudit::DecodeProcessCreation);
            if (message)
            {
                PublishWslcContainerIfNeeded(audit, message->CgroupId, message->ChildPid != 0 ? message->ChildPid : message->ParentPid);
                audit.channel.SendMessage(*message);
            }
            return;
        }
        if (header.event_type != event_type_exec_process)
        {
            if (auto message = decode(wsl::linux::securityaudit::DecodeNetworkAudit))
            {
                if (ShouldForwardNetworkAudit(audit.categories, *message))
                {
                    PublishWslcContainerIfNeeded(audit, message->CgroupId, message->Pid);
                    audit.channel.SendMessage(*message);
                }
            }
            else if (auto message = decode(wsl::linux::securityaudit::DecodeSystemAudit))
            {
                if (ShouldForwardSystemAudit(audit.categories, *message))
                {
                    PublishWslcContainerIfNeeded(audit, message->CgroupId, message->Pid);
                    audit.channel.SendMessage(*message);
                }
            }
            return;
        }
        if ((audit.categories & LxSecurityAuditProcessExecution) == 0)
        {
            return;
        }
        auto message = decode(wsl::linux::securityaudit::DecodeProcessExecution, audit.includeCommandLine);
        if (message)
        {
            const auto* details = gslhelpers::try_get_struct<LX_INIT_PROCESS_EXECUTED_DETAILS>(message->Span());
            if (details)
            {
                PublishWslcContainerIfNeeded(audit, details->CgroupId, details->Pid);
            }
            audit.channel.SendMessage<LX_INIT_PROCESS_EXECUTED_DETAILS>(message->Span());
        }
    }
    catch (...)
    {
        audit.failed = true;
        LOG_CAUGHT_EXCEPTION();
    }
}

void EventsLost(void*, int, unsigned long long count)
{
    LOG_ERROR("Security audit lost {} events", count);
}

void PollError(void* context, int error)
{
    static_cast<AuditContext*>(context)->failed = true;
    LOG_ERROR("Security audit polling failed: {}", error);
}
} // namespace

int RunSecurityAudit(wil::unique_fd socket, uint32_t categories, bool includeCommandLine, bool wslc)
{
    const auto syscalls = BuildSyscallConfig(categories);
    if (syscalls.empty())
    {
        return 0;
    }

    THROW_LAST_ERROR_IF(signal(SIGPIPE, SIG_IGN) == SIG_ERR);

    // Keep mount changes local to this worker, independent of mini-init and distributions.
    THROW_LAST_ERROR_IF(unshare(CLONE_NEWNS) < 0);
    THROW_LAST_ERROR_IF(mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) < 0);

    AuditContext audit{wsl::shared::SocketChannel{std::move(socket), "SecurityAudit"}};
    audit.categories = categories;
    audit.includeCommandLine = includeCommandLine;
    audit.wslc = wslc;
    if (wslc)
    {
        // WSLC may move the mounts now. Do not hold up the workload for eBPF initialization.
        audit.channel.SendResultMessage<int32_t>(0);
    }

    struct statfs filesystem{};
    THROW_LAST_ERROR_IF(statfs("/sys/kernel/tracing", &filesystem) < 0);
    if (filesystem.f_type != 0x74726163)
    {
        THROW_LAST_ERROR_IF(mount("tracefs", "/sys/kernel/tracing", "tracefs", MS_NOSUID | MS_NODEV | MS_NOEXEC, nullptr) < 0);
    }
    // The packaged eBPF objects require kernel BTF.
    THROW_LAST_ERROR_IF(access("/sys/kernel/btf/vmlinux", R_OK) < 0);

    auto cleanup = wil::scope_exit([&] {
        // Sends remain blocking to tolerate backpressure. Unblock callbacks before the SDK joins its polling thread.
        if (shutdown(audit.channel.Socket(), SHUT_RDWR) < 0 && errno != ENOTCONN)
        {
            LOG_ERROR("Security audit socket shutdown failed: {}", errno);
        }
        const auto result = ebpf_plugin_close();
        if (result != no_error && result != error_not_initialized)
        {
            LOG_ERROR("Security audit shutdown failed: {}", result);
        }
    });

    std::array<char, 8192> error{};
    const auto info = ebpf_plugin_start(
        "/wsl-security-audit",
        PERF_FEATURES_BTF | FEATURE_RINGBUFF | FEATURE_ENRICHMENT_AT_SOURCE | FEATURE_RUNTIME_MAP_FLIGHTING | FEATURE_PID_NS_ID_QUERY,
        FEATURE_SYSCALL_EXTENDED_DATA | FEATURE_CONTAINER_RUNTIME_METADATA | FEATURE_CONNECT_ENDPOINT_ENRICHMENT | FEATURE_ACCEPT_ENDPOINT_ENRICHMENT,
        syscalls.data(),
        static_cast<int>(syscalls.size()),
        nullptr,
        0,
        (8 * 1024 * 1024) / 512,
        nullptr,
        0,
        {},
        error.data(),
        error.size());
    if (info.return_code != no_error || info.hooks_attach_code != no_error)
    {
        LOG_ERROR("eBPF startup failed: {}, hooks {}, {}", info.return_code, info.hooks_attach_code, error.data());
        THROW_ERRNO(EIO);
    }

    const auto result = ebpf_plugin_start_polling(&audit, ProcessEvent, EventsLost, PollError, error.data(), error.size(), 64, 8);
    if (result != no_error)
    {
        LOG_ERROR("eBPF polling startup failed: {}, {}", result, error.data());
        THROW_ERRNO(EIO);
    }

    LOG_INFO("Security audit collecting categories {:#x}; command line enabled: {}", categories, includeCommandLine);

    uint64_t lastBufferDrops = 0;
    const auto logBufferDrops = [&]() {
        ebpf_prog_drop_counters dropCounters{};
        if (ebpf_plugin_get_events_dropped_buffer_count(&dropCounters, error.data(), error.size()) == no_error)
        {
            const auto bufferDrops = dropCounters.drop_reasons[drop_reason_send_fail];
            if (bufferDrops > lastBufferDrops)
            {
                LOG_ERROR("Security audit eBPF ring buffer dropped {} events (total {})", bufferDrops - lastBufferDrops, bufferDrops);
                lastBufferDrops = bufferDrops;
            }
        }
    };

    // Terminal failures stop this collector, not mini-init or the distributions.
    uint64_t pollTicks = 0;
    while (!audit.failed)
    {
        pollfd descriptor{audit.channel.Socket(), POLLIN, 0};
        const auto ready = TEMP_FAILURE_RETRY(poll(&descriptor, 1, 250));
        THROW_LAST_ERROR_IF(ready < 0);
        if (ready != 0)
        {
            break;
        }

        // FEATURE_RINGBUFF does not invoke EventsLost, so poll drop counters periodically.
        if ((++pollTicks % 4) == 0)
        {
            logBufferDrops();
        }
    }

    logBufferDrops();

    return audit.failed ? 1 : 0;
}
