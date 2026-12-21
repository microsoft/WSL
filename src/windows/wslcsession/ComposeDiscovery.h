// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include "WSLCContainerMetadata.h"
#include "docker_schema.h"
#include <array>
#include <compare>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace wsl::windows::service::wslc {

enum class ComposeResourceKind
{
    Container,
    Network,
    Volume,
};

struct ComposeResourceKey
{
    std::string ProjectName;
    ComposeResourceKind Kind{};
    std::string LogicalName;
    std::optional<uint64_t> ContainerNumber;

    auto operator<=>(const ComposeResourceKey&) const = default;
};

struct ComposeResourceIdentity
{
    static bool IsValidProjectName(std::string_view name) noexcept;
    static bool IsValidServiceName(std::string_view name) noexcept;
    static std::optional<std::string> ProjectName(const std::map<std::string, std::string>& labels);
    static ComposeResourceKey Parse(
        ComposeResourceKind kind, const std::map<std::string, std::string>& labels, std::string_view projectName, std::string_view resourceName);
    static std::map<std::string, std::string> Labels(const ComposeResourceKey& key);
};

enum class ComposeObservationScope
{
    Project,
    Containers,
};

struct ComposeActionObservation
{
    WSLCComposeAction Action;
    ComposeObservationScope Scope;
};

inline constexpr std::array c_composeActionObservations{
    ComposeActionObservation{WSLCComposeActionCreate, ComposeObservationScope::Project},
    ComposeActionObservation{WSLCComposeActionUp, ComposeObservationScope::Project},
    ComposeActionObservation{WSLCComposeActionStart, ComposeObservationScope::Containers},
    ComposeActionObservation{WSLCComposeActionAttach, ComposeObservationScope::Containers},
    ComposeActionObservation{WSLCComposeActionStop, ComposeObservationScope::Containers},
    ComposeActionObservation{WSLCComposeActionKill, ComposeObservationScope::Containers},
    ComposeActionObservation{WSLCComposeActionRemove, ComposeObservationScope::Containers},
};

enum class ComposeHostEvidence
{
    Unavailable,
    Recorded,
};

struct ComposeConfigurationHash
{
    std::string Version;
    std::string Value;
};

struct ComposeObservedContainer
{
    ComposeResourceKey Key;
    common::docker_schema::InspectContainer State;
    std::optional<ComposeConfigurationHash> DeclaredConfigurationHash;
    std::optional<WSLCContainerMetadataV1> HostConfiguration;
    // Recorded configuration does not establish live mount, reservation, or relay health.
    ComposeHostEvidence HostEvidence{ComposeHostEvidence::Unavailable};
    int64_t Created{};

    bool IsReplacementOf(const ComposeObservedContainer& other) const;
};

struct ComposeObservedNetwork
{
    ComposeResourceKey Key;
    common::docker_schema::Network State;
};

enum class ComposeVolumeOwnership
{
    Project,
    Foreign,
    Unmanaged,
    Missing,
};

struct ComposeObservedVolume
{
    std::string Name;
    ComposeVolumeOwnership Ownership{ComposeVolumeOwnership::Missing};
    std::optional<ComposeResourceKey> Key;
    std::optional<common::docker_schema::Volume> State;
    bool Referenced{};
};

struct ComposeObservedState
{
    std::string ProjectName;
    ComposeObservationScope Scope{};
    std::vector<ComposeObservedContainer> Containers;
    std::vector<ComposeObservedNetwork> Networks;
    std::vector<ComposeObservedVolume> Volumes;
};

struct ComposeExpectedResource
{
    ComposeResourceKey Key;
    std::string Name;
};

struct ComposeObservationRequest
{
    static ComposeObservationRequest ForAction(WSLCComposeAction action, std::string_view projectName);

    std::string ProjectName;
    ComposeObservationScope Scope{ComposeObservationScope::Project};
    std::vector<ComposeExpectedResource> ExpectedResources;
    std::set<std::string> ReferencedVolumes;
};

class IComposeResourceReader
{
public:
    virtual ~IComposeResourceReader() = default;
    virtual std::vector<common::docker_schema::ContainerInfo> ListContainers(std::string_view projectName) = 0;
    virtual std::optional<common::docker_schema::InspectContainer> InspectContainerByName(const std::string& name) = 0;
    virtual std::optional<common::docker_schema::InspectContainer> InspectContainer(const std::string& idOrName) = 0;
    virtual std::vector<common::docker_schema::Network> ListNetworks(std::string_view projectName) = 0;
    virtual std::optional<common::docker_schema::Network> InspectNetwork(const std::string& idOrName) = 0;
    virtual std::vector<common::docker_schema::Volume> ListVolumes(std::string_view projectName) = 0;
    virtual std::optional<common::docker_schema::Volume> InspectVolume(const std::string& name) = 0;
};

struct ComposeDiscovery
{
    static ComposeObservedState Observe(IComposeResourceReader& reader, const ComposeObservationRequest& request, const std::function<void()>& checkCancelled);
};

} // namespace wsl::windows::service::wslc
