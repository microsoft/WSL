/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    VirtualMachineBackend.cpp

Abstract:

    Provides factory functions for creating and querying virtual machine backends.

--*/

#include "precomp.h"
#include "HcsVirtualMachineBackend.h"
#include "string.hpp"
#include "IVirtualMachineBackend.h"
#include "OpenVmmVirtualMachineBackend.h"

wsl::shared::string::MacAddress VmUserModeNatNetwork::ClientMacAddress() const
{
    wsl::shared::string::MacAddress address{};
    std::copy(std::begin(Configuration.clientMac.bytes), std::end(Configuration.clientMac.bytes), address.begin());
    return address;
}

bool wsl::windows::common::vm::validation::ValidateFeature(VmFeatureRequest Request, PCWSTR Setting, bool Supported)
{
    switch (Request)
    {
    case VmFeatureRequest::Disabled:
        return false;
    case VmFeatureRequest::Preferred:
        return Supported;
    case VmFeatureRequest::Required:
        THROW_HR_IF_MSG(c_notSupported, !Supported, "The backend does not support the required %ls setting", Setting);
        return true;
    }

    THROW_HR(E_INVALIDARG);
}

void IVirtualMachineBackend::RegisterTerminationCallback(TerminationCallback Callback)
{
    if (!Callback)
    {
        return;
    }

    WSL_LOG("VirtualMachineBackendRegisterTerminationCallback");
    GUID vmId{};
    {
        auto lock = m_terminationCallbackLock.lock_exclusive();
        THROW_HR_IF(E_INVALIDARG, m_terminationCallback);
        if (!m_terminated)
        {
            m_terminationCallback = std::move(Callback);
            return;
        }

        vmId = m_terminatedVmId;
    }

    // If the termination callback was registered after the VM has already terminated,
    // invoke it immediately with the terminated VM's ID.
    try
    {
        Callback(vmId);
    }
    CATCH_LOG();
}

void IVirtualMachineBackend::NotifyTerminated(const VmInstanceId& Identity) noexcept
{
    TerminationCallback callback;
    {
        auto lock = m_terminationCallbackLock.lock_exclusive();
        if (m_terminated)
        {
            return;
        }

        m_terminated = true;
        m_terminatedVmId = Identity.VmId;
        callback = std::move(m_terminationCallback);
    }

    if (callback)
    {
        try
        {
            callback(Identity.VmId);
        }
        CATCH_LOG();
    }
}

VmTerminationHandle VmTerminationHandle::Create()
{
    VmTerminationHandle handle;
    handle.m_state = std::make_shared<State>();
    return handle;
}

VmTerminationHandle::operator bool() const noexcept
{
    return m_state != nullptr;
}

bool VmTerminationHandle::IsTerminated() const noexcept
{
    if (!m_state)
    {
        return false;
    }

    auto lock = m_state->Lock.lock_shared();
    return m_state->Terminated;
}

void VmTerminationHandle::ForceTerminate() const
{
    if (!m_state)
    {
        return;
    }

    std::shared_ptr<Target> target;
    {
        auto lock = m_state->Lock.lock_exclusive();
        m_state->Terminated = true;
        target = m_state->AttachedTarget;
    }

    if (target)
    {
        target->ForceTerminate();
    }
}

bool VmTerminationHandle::Attach(std::shared_ptr<Target> Target) const
{
    if (!m_state)
    {
        return true;
    }

    auto lock = m_state->Lock.lock_exclusive();
    if (m_state->Terminated)
    {
        return false;
    }

    m_state->AttachedTarget = std::move(Target);
    return true;
}

void VmTerminationHandle::Detach() const noexcept
{
    if (!m_state)
    {
        return;
    }

    auto lock = m_state->Lock.lock_exclusive();
    m_state->AttachedTarget.reset();
}

VmGuestListener::VmGuestListener(wil::unique_socket ListenerSocket) noexcept : Socket(std::move(ListenerSocket))
{
}

std::unique_ptr<IVirtualMachineBackend> CreateVirtualMachineBackend(BackendKind Kind, const VmCreateRequest& Request)
{
    switch (Kind)
    {
    case BackendKind::OpenVmm:
        return OpenVmmVirtualMachineBackend::Create(Request);

    case BackendKind::Hcs:
        return HcsVirtualMachineBackend::Create(Request);
    }

    THROW_HR(E_INVALIDARG);
}

VmPlatformCapabilities QueryVirtualMachineBackendCapabilities(BackendKind Kind)
{
    switch (Kind)
    {
    case BackendKind::OpenVmm:
        return OpenVmmVirtualMachineBackend::QueryCapabilities();

    case BackendKind::Hcs:
        return HcsVirtualMachineBackend::QueryCapabilities();
    }

    THROW_HR(E_INVALIDARG);
}

VmDiskTransport GetDiskTransport(const VmGuestDiskAddress& Address) noexcept
{
    return std::holds_alternative<VmScsiAddress>(Address) ? VmDiskTransport::Scsi : VmDiskTransport::VirtioBlk;
}

std::uint32_t GetGuestDiskDeviceId(const VmGuestDiskAddress& Address) noexcept
{
    if (const auto* scsi = std::get_if<VmScsiAddress>(&Address))
    {
        return scsi->Lun;
    }

    return std::get<VmVirtioBlkAddress>(Address).Slot;
}

VmGuestDiskAddress MakeGuestDiskAddress(VmDiskTransport Transport, std::uint32_t DeviceId)
{
    switch (Transport)
    {
    case VmDiskTransport::Scsi:
        return VmScsiAddress{0, DeviceId};

    case VmDiskTransport::VirtioBlk:
        return VmVirtioBlkAddress{DeviceId};
    }

    THROW_HR(E_INVALIDARG);
}

void wsl::windows::common::vm::validation::ValidateDiskPlacement(const VmDiskRequest& Request)
{
    if (Request.Placement)
    {
        const auto* scsi = std::get_if<VmScsiAddress>(&Request.Placement->Address);
        THROW_HR_IF(c_notSupported, scsi != nullptr && scsi->Controller != 0);
        THROW_HR_IF(c_notSupported, GetGuestDiskDeviceId(Request.Placement->Address) >= c_maximumDisks);
    }
}

const VmVirtualDiskSource& wsl::windows::common::vm::validation::ValidateDiskRequest(const VmDiskRequest& Request)
{
    const auto* source = std::get_if<VmVirtualDiskSource>(&Request.Source);
    THROW_HR_IF(c_notSupported, source == nullptr);
    ValidateDiskPlacement(Request);

    return *source;
}

const std::wstring& wsl::windows::common::vm::validation::ValidateDiskSource(const VmDiskRequest& Request)
{
    const auto* physicalSource = std::get_if<VmPhysicalDiskSource>(&Request.Source);
    if (physicalSource == nullptr)
    {
        return ValidateDiskRequest(Request).Path.native();
    }

    THROW_HR_IF_MSG(
        E_INVALIDARG,
        physicalSource->DevicePath.empty() || physicalSource->DevicePath.find(L'\0') != std::wstring::npos,
        "A nonempty device path is required");

    ValidateDiskPlacement(Request);

    return physicalSource->DevicePath;
}