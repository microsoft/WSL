// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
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

    static void ReportPartialFailure(std::size_t removed) noexcept
    {
        try
        {
            wslutil::PrintMessage(Localization::MessageNetworkRepairPartialFailure(removed), stderr);
        }
        CATCH_LOG()
    }
};

}

int RepairMirroredNetwork(bool apply)
{
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_ELEVATION_REQUIRED), !security::IsTokenElevated(wil::open_current_access_token().get()));

    HostNetworkService host;
    const auto result = Repair(host, apply);
    switch (result.Status)
    {
    case Outcome::NothingToDo:
        wslutil::PrintMessage(Localization::MessageNetworkRepairEmpty());
        break;
    case Outcome::Preview:
        wslutil::PrintMessage(Localization::MessageNetworkRepairPreview(result.Count));
        break;
    case Outcome::Busy:
        THROW_HR_WITH_USER_ERROR(HRESULT_FROM_WIN32(ERROR_BUSY), Localization::MessageNetworkRepairBusy(result.Count));
    case Outcome::Removed:
        wslutil::PrintMessage(Localization::MessageNetworkRepairRemoved(result.Count));
        break;
    }

    return 0;
}

}
