// Copyright (C) Microsoft Corporation. All rights reserved.

#include "common.h"
#include "securityaudit/SystemAudit.h"
#include <arpa/inet.h>
#include <netpacket/packet.h>
#include <sys/syscall.h>
#include <linux/types.h>
#include "event_defs.h"

namespace wsl::linux::securityaudit {
namespace {
    std::optional<LX_SYSTEM_AUDIT_OPERATION> SystemAuditOperation(unsigned long syscall)
    {
        switch (syscall)
        {
        case __NR_init_module:
            return LX_SYSTEM_AUDIT_OPERATION::InitModule;
        case __NR_finit_module:
            return LX_SYSTEM_AUDIT_OPERATION::FinitModule;
        case __NR_setuid:
            return LX_SYSTEM_AUDIT_OPERATION::SetUid;
        case __NR_setgid:
            return LX_SYSTEM_AUDIT_OPERATION::SetGid;
        case __NR_setresgid:
            return LX_SYSTEM_AUDIT_OPERATION::SetResGid;
        case __NR_setns:
            return LX_SYSTEM_AUDIT_OPERATION::SetNamespace;
        case __NR_unshare:
            return LX_SYSTEM_AUDIT_OPERATION::Unshare;
        default:
            return {};
        }
    }

    template <typename T>
    void ValidateSystemAuditRecord(gsl::span<const gsl::byte> data)
    {
        THROW_ERRNO_IF(EINVAL, data.size() != sizeof(T));
        event_end_s trailer{};
        memcpy(&trailer, data.data() + offsetof(T, end), sizeof(trailer));
        THROW_ERRNO_IF(EINVAL, trailer.code_bytes_end != CODE_BYTES);
    }
} // namespace

std::optional<LX_INIT_SYSTEM_AUDIT> DecodeSystemAudit(gsl::span<const gsl::byte> data)
{
    THROW_ERRNO_IF(EINVAL, data.size() < sizeof(event_begin_s));
    event_begin_s header{};
    memcpy(&header, data.data(), sizeof(header));
    if (header.event_type != event_type_regular && header.event_type != event_type_namespace && header.event_type != event_type_container_namespace)
    {
        return {};
    }

    THROW_ERRNO_IF(EINVAL, data.size() < sizeof(header) + sizeof(event_base_s));
    event_base_s base{};
    memcpy(&base, data.data() + sizeof(header), sizeof(base));
    const auto operation = SystemAuditOperation(base.syscall_id);
    if (!operation)
    {
        return {};
    }

    const bool isNamespace = *operation == LX_SYSTEM_AUDIT_OPERATION::SetNamespace || *operation == LX_SYSTEM_AUDIT_OPERATION::Unshare;
    if (header.event_type == event_type_regular)
    {
        ValidateSystemAuditRecord<event_regular_s>(data);
    }
    else
    {
        if (!isNamespace)
        {
            return {};
        }
        if (header.event_type == event_type_namespace)
        {
            ValidateSystemAuditRecord<event_namespace_s>(data);
        }
        else
        {
            ValidateSystemAuditRecord<event_container_namespace_s>(data);
        }
    }

    LX_INIT_SYSTEM_AUDIT message{};
    message.Header.MessageType = message.Type;
    message.Header.MessageSize = sizeof(message);
    message.Operation = *operation;
    message.TimestampNs = base.timestamp_exit_ns != 0 ? base.timestamp_exit_ns : base.timestamp_enter_ns;
    message.CgroupId = base.cgroup_id;
    message.Pid = base.pid;
    message.Tid = base.tid;
    message.Uid = message.Euid = message.Gid = message.Egid = INVALID_CRED;
    message.NewUid = message.NewGid = INVALID_CRED;
    if (!(base.status & STATUS_CRED))
    {
        message.Uid = base.uid;
        message.Gid = base.gid;
        if (base.enriched == 1)
        {
            message.Euid = base.euid;
            message.Egid = base.egid;
        }
    }
    if (base.enriched == 1)
    {
        message.PidNamespace = base.pid_ns_id;
        message.MountNamespace = base.mnt_ns_id;
        message.NetworkNamespace = base.net_ns_id;
    }

    if (header.event_type == event_type_regular)
    {
        event_regular_s event{};
        memcpy(&event, data.data(), sizeof(event));
        if (!(base.status & STATUS_COMM))
        {
            const auto* end = static_cast<const char*>(memchr(event.comm, '\0', sizeof(event.comm)));
            if (end && end != event.comm)
            {
                memcpy(message.Comm, event.comm, static_cast<size_t>(end - event.comm));
                message.Fields |= LxSystemAuditComm;
            }
        }
    }
    else if (header.event_type == event_type_namespace)
    {
        event_namespace_s event{};
        memcpy(&event, data.data(), sizeof(event));
        message.Fields |= LxSystemAuditNamespace;
        message.NamespaceTypes = static_cast<uint32_t>(event.namespace_op.types) & LxSystemAuditNamespaceAll;
        message.OriginMountNamespace = event.mnt_ns_id;
        message.NewCgroupNamespace = event.namespace_op.cgroup.id;
        message.NewIpcNamespace = event.namespace_op.ipc.id;
        message.NewNetNamespace = event.namespace_op.net.id;
        message.NewMountNamespace = event.namespace_op.mnt.id;
        message.NewPidNamespace = event.namespace_op.pid.id;
        message.NewTimeNamespace = event.namespace_op.time.id;
        message.NewUserNamespace = event.namespace_op.user.id;
        message.NewUtsNamespace = event.namespace_op.uts.id;
    }
    else if (header.event_type == event_type_container_namespace)
    {
        event_container_namespace_s event{};
        memcpy(&event, data.data(), sizeof(event));
        message.Fields |= LxSystemAuditNamespace;
        message.NamespaceTypes = static_cast<uint32_t>(event.container_namespace_op.types) & LxSystemAuditNamespaceAll;
        message.NewMountNamespace = event.container_namespace_op.mnt_ns_id;
        message.NewNetNamespace = event.container_namespace_op.net_ns_id;
        message.NewPidNamespace = event.container_namespace_op.pid_ns_id;
    }

    // Unknown or entry-only records must not turn a zero-initialized return code into success.
    const bool hasResult = !(base.status & STATUS_RC) && base.return_code != RETURN_CODE_UNKNOWN && base.timestamp_exit_ns > base.timestamp_enter_ns;
    if (hasResult)
    {
        message.Fields |= LxSystemAuditResult;
        message.Result = base.return_code;
    }
    switch (*operation)
    {
    case LX_SYSTEM_AUDIT_OPERATION::SetUid:
    case LX_SYSTEM_AUDIT_OPERATION::SetGid:
    case LX_SYSTEM_AUDIT_OPERATION::SetResGid:
        // The SDK samples real IDs with bpf_get_current_uid_gid() at syscall exit, not from requested arguments.
        if (hasResult && base.return_code == 0 && base.enriched == 1 && !(base.status & STATUS_CRED))
        {
            if (base.uid != INVALID_CRED)
            {
                message.Fields |= LxSystemAuditUid;
                message.NewUid = base.uid;
            }
            if (base.gid != INVALID_CRED)
            {
                message.Fields |= LxSystemAuditGid;
                message.NewGid = base.gid;
            }
        }
        break;
    default:
        break;
    }
    return message;
}

} // namespace wsl::linux::securityaudit
