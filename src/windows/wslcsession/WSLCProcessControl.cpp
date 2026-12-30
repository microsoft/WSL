/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    WSLCProcessControl.cpp

Abstract:

    Contains the different WSLCProcessControl definitions for process control logic.

--*/

#include "precomp.h"

#include "WSLCProcessControl.h"
#include "WSLCVirtualMachine.h"
#include "WSLCContainer.h"

using wsl::windows::service::wslc::DockerContainerProcessControl;
using wsl::windows::service::wslc::DockerExecProcessControl;
using wsl::windows::service::wslc::VMProcessControl;
using wsl::windows::service::wslc::WSLCProcessControl;

std::pair<WSLCProcessState, int> WSLCProcessControl::GetState() const
{
    if (m_exitEvent.is_signaled())
    {
        WI_ASSERT(m_exitedCode.has_value());
        return {WslcProcessStateExited, m_exitedCode.value()};
    }
    else
    {
        return {WslcProcessStateRunning, -1};
    }
}

const wil::unique_event& WSLCProcessControl::GetExitEvent() const
{
    return m_exitEvent;
}

DockerContainerProcessControl::DockerContainerProcessControl(WSLCContainerImpl& Container, DockerHTTPClient& DockerClient) :
    m_container(&Container), m_client(DockerClient)
{
}

DockerContainerProcessControl::~DockerContainerProcessControl()
{
}

void DockerContainerProcessControl::Signal(int Signal)
{
    std::lock_guard lock{m_lock};
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), m_container == nullptr || m_exitEvent.is_signaled());

    m_client.SignalContainer(m_container->ID(), static_cast<WSLCSignal>(Signal));
}

void DockerContainerProcessControl::ResizeTty(ULONG Rows, ULONG Columns)
{
    std::lock_guard lock{m_lock};
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), m_container == nullptr || m_exitEvent.is_signaled());

    m_client.ResizeContainerTty(m_container->ID(), Rows, Columns);
}

void DockerContainerProcessControl::SetExitCode(int ExitCode)
{
    std::lock_guard lock{m_lock};
    if (!m_exitedCode.has_value())
    {
        m_exitedCode = ExitCode;
    }
}

void DockerContainerProcessControl::SignalExit()
{
    std::lock_guard lock{m_lock};
    if (!m_exitEvent.is_signaled())
    {
        WSL_LOG("ContainerProcessStop");
        WI_ASSERT(m_exitedCode.has_value());
        m_exitEvent.SetEvent();
    }
}

int DockerContainerProcessControl::GetPid() const
{
    return 1;
}

void DockerContainerProcessControl::OnContainerReleased() noexcept
{
    std::lock_guard lock{m_lock};

    WI_ASSERT(m_container != nullptr);
    m_container = nullptr;

    // Signal the exit event to prevent callers from being blocked on it.
    if (!m_exitEvent.is_signaled())
    {
        // If the container already produced a real exit code (recorded by SetExitCode but not yet
        // signaled — e.g. an --rm container whose init-exit signal is deferred to the Destroy
        // event), preserve it. Only synthesize SIGKILL when the container is released without ever
        // having produced an exit code (an abrupt teardown of a still-running container).
        if (!m_exitedCode.has_value())
        {
            m_exitedCode = 128 + WSLCSignalSIGKILL;
        }

        m_exitEvent.SetEvent();
    }
}

DockerExecProcessControl::DockerExecProcessControl(
    WSLCContainerImpl& Container, const std::string& Id, DockerHTTPClient& DockerClient, DockerEventTracker& EventTracker, WSLCVirtualMachine& VirtualMachine) :
    m_container(&Container),
    m_id(Id),
    m_client(DockerClient),
    m_virtualMachine(VirtualMachine),
    m_eventTrackingReference(EventTracker.RegisterExecStateUpdates(
        Container.ID(),
        Id,
        std::bind(&DockerExecProcessControl::OnEvent, this, std::placeholders::_1, std::placeholders::_2, std::placeholders::_3, std::placeholders::_4)))
{
}

int DockerExecProcessControl::GetPid() const
{
    std::lock_guard lock{m_lock};

    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), !m_pid.has_value());

    return m_pid.value();
}

void DockerExecProcessControl::Signal(int Signal)
{
    std::lock_guard lock{m_lock};
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), m_container == nullptr || !m_pid.has_value() || m_exitEvent.is_signaled());

    // N.B. Docker has no API to signal an exec'd process, so signal the pid it reports, which is the one in the VM.
    //      That pid can only be stale between the process's death and docker's exec_die event.
    m_virtualMachine.Signal(m_pid.value(), Signal);
}

void DockerExecProcessControl::ResizeTty(ULONG Rows, ULONG Columns)
{
    std::lock_guard lock{m_lock};
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), m_container == nullptr || m_exitEvent.is_signaled());

    m_client.ResizeExecTty(m_id, Rows, Columns);
}

void DockerExecProcessControl::SetPid(int Pid)
{
    std::lock_guard lock{m_lock};

    // Pid must be a real (forked) process. Docker reports Pid=0 in the brief
    // window between StartExec returning and runc actually forking the user
    // process; treating 0 as a valid PID causes the exec wait to hang forever
    // because Docker never emits exec_die for a process that never spawned
    // (see PR #40550). Callers must filter Pid > 0 themselves.
    WI_ASSERT(Pid > 0);
    WI_ASSERT(!m_pid.has_value());

    m_pid = Pid;
}

void DockerExecProcessControl::SetExitCode(int ExitCode)
{
    std::lock_guard lock{m_lock};

    if (!m_exitedCode.has_value())
    {
        m_exitedCode = ExitCode;
        m_exitEvent.SetEvent();
    }
}

void DockerExecProcessControl::OnEvent(ContainerEvent Event, std::optional<int> ExitCode, const std::map<std::string, std::string>&, std::int64_t)
{
    if (Event == ContainerEvent::ExecDied && !m_exitEvent.is_signaled())
    {
        WI_ASSERT(ExitCode.has_value());

        SetExitCode(ExitCode.value());
    }
}

void DockerExecProcessControl::OnContainerReleased() noexcept
{
    {
        std::lock_guard lock{m_lock};

        WI_ASSERT(m_container != nullptr);
        m_container = nullptr;
    }

    // N.B. The caller might keep a reference to the process even after the container is released.
    // If that happens, make sure that the state tracking can't outlive the session.
    // This is safe to call without the lock because removing the tracking reference is protected by the event tracker lock.

    m_eventTrackingReference.Reset();

    // Signal the exit event to prevent callers being blocked on it.
    if (!m_exitEvent.is_signaled())
    {
        m_exitedCode = 128 + WSLCSignalSIGKILL;
        m_exitEvent.SetEvent();
    }
}

VMProcessControl::VMProcessControl(WSLCVirtualMachine& VirtualMachine, int Pid, wil::unique_socket&& TtyControl, std::weak_ptr<VMProcessRegistry> Registry) :
    m_pid(Pid),
    m_ttyControlChannel(std::move(TtyControl), "TtyControl", {VirtualMachine.TerminatingEvent()}),
    m_vm(&VirtualMachine),
    m_registry(std::move(Registry))
{
}

VMProcessControl::~VMProcessControl()
{
    if (auto registry = m_registry.lock())
    {
        std::lock_guard lock{registry->Mutex};
        std::erase_if(registry->Processes, [](const auto& process) { return process.expired(); });
    }
}

void VMProcessControl::Signal(int Signal)
{
    std::lock_guard lock{m_lock};
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), m_vm == nullptr || m_exitEvent.is_signaled());

    m_vm->Signal(m_pid, Signal);
}

void VMProcessControl::ResizeTty(ULONG Rows, ULONG Columns)
{
    std::lock_guard lock{m_lock};

    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), m_vm == nullptr || m_exitEvent.is_signaled());
    THROW_WIN32_IF(ERROR_INVALID_STATE, !m_ttyControlChannel.Connected());
    THROW_HR_IF(E_INVALIDARG, Rows == 0 || Columns == 0 || Rows > USHORT_MAX || Columns > USHORT_MAX);

    WSLC_TERMINAL_CHANGED message{};
    message.Rows = static_cast<unsigned short>(Rows);
    message.Columns = static_cast<unsigned short>(Columns);
    m_ttyControlChannel.SendMessage(message);
}

void VMProcessControl::OnExited(int Code)
{
    std::lock_guard lock{m_lock};

    if (!m_exitEvent.is_signaled())
    {
        m_exitedCode = Code;
        m_ttyControlChannel.Close();
        m_exitEvent.SetEvent();
    }
}

int VMProcessControl::GetPid() const
{
    return m_pid;
}

void VMProcessControl::OnVmTerminated()
{
    std::lock_guard lock{m_lock};
    m_vm = nullptr;
    m_ttyControlChannel.Close();

    // Make sure that the process is in a terminated state, so users don't think that it might still be running.
    if (!m_exitEvent.is_signaled())
    {
        m_exitedCode = 128 + WSLCSignalSIGKILL;
        m_exitEvent.SetEvent();
    }
}
