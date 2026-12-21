// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include "ComposeDiscovery.h"
#include "ComposeSpec.h"
#include <variant>

namespace wsl::windows::service::wslc {

enum class ComposePlanScope
{
    Create,
    CreateStart,
};

enum class ComposePlanOperation
{
    CreateNetwork,
    CreateContainer,
    StopContainer,
    RemoveContainer,
    RenameContainer,
    StartContainer,
};

// A target is absent for fresh creation, an Engine ID for an existing or replaced container,
// or the index of the create node producing a new container.
using ComposePlanTarget = std::variant<std::monostate, std::string, size_t>;

struct ComposePlanNode
{
    ComposePlanOperation Operation;
    ComposeResourceKey Key;
    ComposePlanTarget Target;
    std::string Name;
    std::vector<size_t> DependsOn;
};

struct ComposePlan
{
    // The start phase begins at StartPhaseIndex after the create phase completes.
    std::vector<ComposePlanNode> Nodes;
    size_t StartPhaseIndex{};
    std::vector<ComposeResourceKey> Orphans;
};

struct ComposePlanner
{
    static ComposeConfigurationHash ServiceHash(const ComposeContainerDefinition& service);
    static ComposePlan Build(ComposePlanScope scope, const ComposeSpec& project, const std::map<std::string, std::string>& imageIdsByReference, const ComposeObservedState& observed);
    static ComposePlan Start(const ComposeObservedState& observed);
};

} // namespace wsl::windows::service::wslc
