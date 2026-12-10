// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include "Common.h"
#include "IVirtualMachineBackend.h"
#include "SocketChannel.h"
#include "socket.hpp"

namespace VirtualMachineBackendTestHelpers {

constexpr UINT64 c_mib = 1024 * 1024;
constexpr HRESULT c_notSupported = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);

// Tests require elevation, so the test process token is the elevated counterpart of
// GetNonElevatedToken() and stands in for an administrator's DrvFs share.
inline wil::unique_handle GetElevatedTestToken()
{
    wil::unique_handle token;
    THROW_IF_WIN32_BOOL_FALSE(OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &token));
    wil::unique_handle impersonationToken;
    THROW_IF_WIN32_BOOL_FALSE(
        DuplicateTokenEx(token.get(), TOKEN_ALL_ACCESS, nullptr, SecurityImpersonation, TokenImpersonation, &impersonationToken));
    return impersonationToken;
}

inline VmCreateRequest CreateRequest()
{
    VmCreateRequest request;
    THROW_IF_FAILED(CoCreateGuid(&request.Identity.VmId));
    request.Identity.UserToken = wil::shared_handle{GetNonElevatedToken(TokenImpersonation).release()};
    request.Owner = L"WSL tests";
    request.Processor.Count = 2;
    request.Memory.SizeBytes = 512 * c_mib;
    request.Boot.KernelPath = L"C:\\images\\kernel";
    request.Boot.InitrdPath = L"C:\\images\\initrd";
    return request;
}

inline VmCreateRequest CreateRunnableRequest()
{
    auto request = CreateRequest();
    const auto toolsPath = GetInstalledWslToolsPath();
#ifdef WSL_DEV_INSTALL_PATH
    request.Boot.KernelPath = std::filesystem::path{WSL_DEV_INSTALL_PATH} / L"kernel";
#else
    request.Boot.KernelPath = toolsPath / L"kernel";
#endif
    request.Boot.InitrdPath = toolsPath / LXSS_VM_MODE_INITRD_NAME;
    request.Boot.KernelCommandLine = TEXT(WSL_ROOT_INIT_ENV) L"=1 panic=-1";
    return request;
}

inline VmNetworkAdapterRequest CreateNetworkRequest()
{
    VmNetworkAdapterRequest request;
    request.Tag = L"eth0";
    VmUserModeNatNetwork configuration;
    configuration.Configuration.clientIp.value = htonl(0x0a000002);
    constexpr std::array<BYTE, 6> clientMac{0x00, 0x15, 0x5d, 0x01, 0x02, 0x03};
    std::copy(clientMac.begin(), clientMac.end(), std::begin(configuration.Configuration.clientMac.bytes));
    configuration.Configuration.gatewayIp.value = htonl(0x0a000001);
    constexpr std::array<BYTE, 6> gatewayMac{0x52, 0x55, 0x0a, 0x00, 0x00, 0x01};
    std::copy(gatewayMac.begin(), gatewayMac.end(), std::begin(configuration.Configuration.gatewayMac.bytes));
    constexpr std::array<BYTE, 6> gatewayMacIpv6{0x52, 0x55, 0x0a, 0x00, 0x01, 0x02};
    std::copy(gatewayMacIpv6.begin(), gatewayMacIpv6.end(), std::begin(configuration.Configuration.gatewayMacIpv6.bytes));
    configuration.Configuration.netmask.value = htonl(0xffffff00);
    request.Configuration = configuration;
    return request;
}

inline std::pair<wsl::shared::SocketChannel, wil::unique_socket> StartGuest(IVirtualMachineBackend& Backend)
{
    const auto listener = Backend.CreateGuestListener({LX_INIT_UTILITY_VM_INIT_PORT});
    const auto terminationEvent = Backend.GetTerminationEvent();
    Backend.Start();

    // Keep both channels open so mini_init can wait for configuration instead of exiting.
    auto socket = wsl::windows::common::socket::CancellableAccept(listener.Socket.get(), 30 * 1000, terminationEvent.get());
    THROW_HR_IF(E_ABORT, !socket);
    wsl::shared::SocketChannel channel{std::move(*socket), "BackendTest"};
    channel.ReceiveMessage<LX_INIT_GUEST_CAPABILITIES>(nullptr, 30 * 1000);
    auto notifications = wsl::windows::common::socket::CancellableAccept(listener.Socket.get(), 30 * 1000, terminationEvent.get());
    THROW_HR_IF(E_ABORT, !notifications);
    return {std::move(channel), std::move(*notifications)};
}

// Backends attach virtual disks, so disk tests need a real VHDX rather than a plain file.
inline void CreateVhd(const std::filesystem::path& Path)
{
    VIRTUAL_STORAGE_TYPE storageType{};
    storageType.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_VHDX;
    storageType.VendorId = VIRTUAL_STORAGE_TYPE_VENDOR_MICROSOFT;

    CREATE_VIRTUAL_DISK_PARAMETERS parameters{};
    parameters.Version = CREATE_VIRTUAL_DISK_VERSION_2;
    parameters.Version2.BlockSizeInBytes = 1024 * 1024;
    parameters.Version2.MaximumSize = 8 * c_mib;

    wil::unique_hfile vhd;
    THROW_IF_WIN32_ERROR(CreateVirtualDisk(
        &storageType, Path.c_str(), VIRTUAL_DISK_ACCESS_NONE, nullptr, CREATE_VIRTUAL_DISK_FLAG_SUPPORT_COMPRESSED_VOLUMES, 0, &parameters, nullptr, &vhd));
}

// Creates a VHDX in the temp directory and returns a guard that deletes it.
inline auto CreateTempVhd(std::filesystem::path& Path)
{
    GUID id{};
    THROW_IF_FAILED(CoCreateGuid(&id));
    Path = std::filesystem::temp_directory_path() /
           (wsl::shared::string::GuidToString<wchar_t>(id, wsl::shared::string::GuidToStringFlags::None) + L".vhdx");
    CreateVhd(Path);
    return wil::scope_exit([Path] {
        std::error_code error;
        std::filesystem::remove(Path, error);
    });
}

template <typename Callback>
HRESULT OperationResult(Callback&& Operation)
{
    return wil::ResultFromException(std::forward<Callback>(Operation));
}

inline void VerifyBootsAndTerminates(std::unique_ptr<IVirtualMachineBackend> Backend)
{
    auto terminationEvent = Backend->GetTerminationEvent();
    auto crashEvent = Backend->GetCrashEvent();
    VERIFY_IS_FALSE(Backend->GetCrashLogPath().has_value());
    VERIFY_ARE_EQUAL(VmState::Created, Backend->GetState());
    VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), OperationResult([&] { Backend->GetTerminationReason(); }));
    auto guest = StartGuest(*Backend);
    VERIFY_ARE_EQUAL(VmState::Running, Backend->GetState());

    const auto runningResult = WaitForSingleObject(terminationEvent.get(), 100);
    VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_TIMEOUT), runningResult);
    VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_TIMEOUT), WaitForSingleObject(crashEvent.get(), 0));
    if (runningResult == WAIT_TIMEOUT)
    {
        VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_INVALID_STATE), OperationResult([&] { Backend->GetTerminationReason(); }));
        Backend->Terminate();
    }

    VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_OBJECT_0), WaitForSingleObject(terminationEvent.get(), 30 * 1000));
    VERIFY_ARE_EQUAL(static_cast<DWORD>(WAIT_TIMEOUT), WaitForSingleObject(crashEvent.get(), 0));
    VERIFY_ARE_EQUAL(VmState::Stopped, Backend->GetState());
    const auto terminationInformation = Backend->GetTerminationReason();
    VERIFY_ARE_EQUAL(VmTerminationReason::Shutdown, terminationInformation.Reason);
    VERIFY_IS_FALSE(terminationInformation.Details.empty());
    const auto repeatedInformation = Backend->GetTerminationReason();
    VERIFY_ARE_EQUAL(terminationInformation.Reason, repeatedInformation.Reason);
    VERIFY_ARE_EQUAL(terminationInformation.Details, repeatedInformation.Details);
}

} // namespace VirtualMachineBackendTestHelpers
