// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include <array>
#include "MirroredNetworkRepair.h"
#include "WslCoreNetworkingSupport.h"

namespace wsl::windows::common::networkrepair {

using wsl::shared::Localization;
using wsl::shared::hns::NetworkFlags;

bool IsRepairTarget(const wsl::shared::hns::HNSNetwork& network)
{
    const auto required = NetworkFlags::EnableNonPersistent | NetworkFlags::EnableFlowSteering;
    return network.Type == L"Mirrored" && network.Name.starts_with(L"FSE Switch (") &&
           network.InterfaceConstraint.InterfaceGuid != GUID{} &&
           (network.Flags == required || network.Flags == (required | NetworkFlags::EnableFirewall));
}

namespace {

struct HostNetworkService
{
    static bool IsTarget(const GUID& id)
    {
        const auto network = wsl::core::networking::OpenNetwork(id);
        return IsRepairTarget(wsl::core::networking::QueryNetworkProperties(network.get()).first);
    }

    static std::vector<GUID> GetTargets()
    {
        auto networks = wsl::core::networking::EnumerateNetworks();
        std::erase_if(networks, [](const GUID& id) { return !IsTarget(id); });
        return networks;
    }

    static bool HasComputeSystems()
    {
        auto operation = hcs::CreateOperation();
        THROW_IF_FAILED(HcsEnumerateComputeSystems(L"{}", operation.get()));
        wil::unique_cotaskmem_string response;
        THROW_IF_FAILED(HcsWaitForOperationResult(operation.get(), 10000, &response));
        THROW_HR_IF(E_UNEXPECTED, !response);
        const auto systems = nlohmann::json::parse(wsl::shared::string::WideToMultiByte(response.get()));
        THROW_HR_IF(E_UNEXPECTED, !systems.is_array());
        return !systems.empty();
    }

    static bool IsIdleTarget(const GUID& id)
    {
        return IsTarget(id) && wsl::core::networking::EnumerateEndpointsByNetworkId(id).empty();
    }

    static void Remove(const GUID& id)
    {
        wil::unique_cotaskmem_string error;
        const auto result = HcnDeleteNetwork(id, &error);
        THROW_IF_FAILED_MSG(result, "HcnDeleteNetwork %ls", error.get());
    }
};

template <typename Host>
HRESULT RunReset(Host& host, _Out_ ULONG& removed) noexcept
try
{
    return RemoveIdleNetworks(host, removed) ? S_OK : HRESULT_FROM_WIN32(ERROR_BUSY);
}
CATCH_RETURN()

#ifndef WSL_OFFICIAL_BUILD
struct SimulatedNetworkHost
{
    const SimulatedNetworkReset& Control;

    static void Pause(HANDLE reached, HANDLE proceed)
    {
        THROW_IF_WIN32_BOOL_FALSE(SetEvent(reached));
        const auto result = WaitForSingleObject(proceed, 30000);
        THROW_LAST_ERROR_IF(result == WAIT_FAILED);
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_TIMEOUT), result != WAIT_OBJECT_0);
    }

    std::array<GUID, 1> GetTargets() const
    {
        Pause(Control.Enumerating, Control.ContinueEnumeration);
        return {};
    }

    static bool HasComputeSystems()
    {
        return false;
    }

    static bool IsIdleTarget(const GUID&)
    {
        return true;
    }

    void Remove(const GUID&) const
    {
        Pause(Control.Removing, Control.ContinueRemoval);
        THROW_HR_IF(E_FAIL, Control.FailRemoval);
    }
};
#endif

}

HRESULT ResetMirroredNetworks(_Out_ ULONG& removed) noexcept
{
    HostNetworkService host;
    return RunReset(host, removed);
}

#ifndef WSL_OFFICIAL_BUILD
HRESULT SimulatedNetworkReset::operator()(_Out_ ULONG& removed) const noexcept
{
    SimulatedNetworkHost host{*this};
    return RunReset(host, removed);
}
#endif

int RepairMirroredNetwork(std::wstring_view options)
{
    const bool apply = helpers::ParseArgument(options) == WSL_REPAIR_NETWORK_OPTION_APPLY;
    if (apply)
    {
        options = helpers::ConsumeArgument(options, WSL_REPAIR_NETWORK_OPTION_APPLY);
        THROW_HR_WITH_USER_ERROR_IF(
            HRESULT_FROM_WIN32(ERROR_CANCELLED), Localization::MessageNetworkRepairConfirmationRequired(), options.empty());
        THROW_HR_IF(WSL_E_INVALID_USAGE, helpers::ParseArgument(options) != WSL_REPAIR_NETWORK_OPTION_ALLOW_DISRUPTION);
        options = helpers::ConsumeArgument(options, WSL_REPAIR_NETWORK_OPTION_ALLOW_DISRUPTION);
    }

    THROW_HR_IF(WSL_E_INVALID_USAGE, !options.empty());
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ELEVATION_REQUIRED), !security::IsTokenElevated(wil::open_current_access_token().get()));

    if (!apply)
    {
        const auto count = HostNetworkService::GetTargets().size();
        wslutil::PrintMessage(Localization::MessageNetworkRepairPreview(count));
        return 0;
    }

    ULONG removed{};
    const auto result = SvcComm{}.ResetMirroredNetworks(removed);
    THROW_HR_WITH_USER_ERROR_IF(
        result, Localization::MessageNetworkRepairBusy(removed), result == HRESULT_FROM_WIN32(ERROR_BUSY));
    if (FAILED(result) && removed != 0)
    {
        try
        {
            wslutil::PrintMessage(Localization::MessageNetworkRepairPartialFailure(removed), stderr);
        }
        CATCH_LOG()
    }

    THROW_IF_FAILED(result);

    if (removed == 0)
    {
        wslutil::PrintMessage(Localization::MessageNetworkRepairEmpty());
    }
    else
    {
        wslutil::PrintMessage(Localization::MessageNetworkRepairRemoved(removed));
    }

    return 0;
}

}
