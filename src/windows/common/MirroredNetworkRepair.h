// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <algorithm>
#include <cstddef>

namespace wsl::shared::hns {
struct HNSNetwork;
}

namespace wsl::windows::common::networkrepair {

enum class Outcome
{
    NothingToDo,
    Preview,
    Busy,
    Removed
};

struct Result
{
    Outcome Status;
    std::size_t Count;
};

template <typename Host>
Result Repair(Host& host, bool apply)
{
    const auto networks = host.GetTargets();
    if (networks.empty())
    {
        return {Outcome::NothingToDo, 0};
    }

    if (!apply)
    {
        return {Outcome::Preview, networks.size()};
    }

    if (host.HasComputeSystems() || !std::ranges::all_of(networks, [&](const auto& id) { return host.IsIdleTarget(id); }))
    {
        return {Outcome::Busy, 0};
    }

    std::size_t removed = 0;
    try
    {
        for (const auto& id : networks)
        {
            if (host.HasComputeSystems() || !host.IsIdleTarget(id))
            {
                return {Outcome::Busy, removed};
            }

            host.Remove(id);
            ++removed;
        }
    }
    catch (...)
    {
        if (removed != 0)
        {
            host.ReportPartialFailure(removed);
        }
        throw;
    }

    return {Outcome::Removed, removed};
}

bool IsRepairTarget(const wsl::shared::hns::HNSNetwork& network);
int RepairMirroredNetwork(bool apply);

}
