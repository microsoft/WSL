// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <algorithm>
#include <string_view>

namespace wsl::shared::hns {
struct HNSNetwork;
}

namespace wsl::windows::common::networkrepair {

template <typename Host>
bool RemoveIdleNetworks(Host& host, ULONG& removed)
{
    removed = 0;
    const auto networks = host.GetTargets();
    if (networks.empty())
    {
        return true;
    }

    if (host.HasComputeSystems() || !std::ranges::all_of(networks, [&](const auto& id) { return host.IsIdleTarget(id); }))
    {
        return false;
    }

    for (const auto& id : networks)
    {
        if (host.HasComputeSystems() || !host.IsIdleTarget(id))
        {
            return false;
        }

        host.Remove(id);
        ++removed;
    }

    return true;
}

bool IsRepairTarget(const wsl::shared::hns::HNSNetwork& network);
HRESULT ResetMirroredNetworks(_Out_ ULONG& removed) noexcept;
int RepairMirroredNetwork(std::wstring_view options);

#ifndef WSL_OFFICIAL_BUILD
struct SimulatedNetworkReset
{
    HANDLE Enumerating;
    HANDLE ContinueEnumeration;
    HANDLE Removing;
    HANDLE ContinueRemoval;
    bool FailRemoval;

    HRESULT operator()(_Out_ ULONG& removed) const noexcept;
};
#endif

}
