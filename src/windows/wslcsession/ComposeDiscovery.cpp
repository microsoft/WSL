// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "ComposeDiscovery.h"
#include "ComposeLabels.h"
#include "ExecutionContext.h"
#include <charconv>

using wsl::shared::Localization;

namespace wsl::windows::service::wslc {

namespace {

    using ResourceLabels = std::map<std::string, std::string>;

    bool HasValue(const ResourceLabels& labels, const std::string& key, std::string_view value)
    {
        const auto entry = labels.find(key);
        return entry != labels.end() && entry->second == value;
    }

    bool IsLogicalName(std::string_view name)
    {
        return !name.empty() && name.find('\0') == std::string_view::npos;
    }

    std::optional<ComposeResourceKey> DecodeIdentity(ComposeResourceKind kind, const ResourceLabels& labels, std::string_view projectName)
    {
        if (!ComposeResourceIdentity::IsValidProjectName(projectName) || !HasValue(labels, compose::label::c_project, projectName) ||
            !HasValue(labels, compose::label::c_metadataVersion, compose::label::c_metadataVersionValue))
        {
            return std::nullopt;
        }

        ComposeResourceKey result{.ProjectName = std::string{projectName}, .Kind = kind};
        std::string nameLabel;
        switch (kind)
        {
        case ComposeResourceKind::Container:
        {
            nameLabel = compose::label::c_service;
            const auto number = labels.find(compose::label::c_containerNumber);
            if (number == labels.end())
            {
                return std::nullopt;
            }
            uint64_t value{};
            const auto parsed = std::from_chars(number->second.data(), number->second.data() + number->second.size(), value);
            if (parsed.ec != std::errc{} || parsed.ptr != number->second.data() + number->second.size() || value == 0)
            {
                return std::nullopt;
            }
            result.ContainerNumber = value;
            break;
        }
        case ComposeResourceKind::Network:
            nameLabel = compose::label::c_network;
            break;
        case ComposeResourceKind::Volume:
            nameLabel = compose::label::c_volume;
            break;
        default:
            return std::nullopt;
        }

        const auto name = labels.find(nameLabel);
        if (name == labels.end() || !IsLogicalName(name->second) ||
            (kind == ComposeResourceKind::Container && !ComposeResourceIdentity::IsValidServiceName(name->second)))
        {
            return std::nullopt;
        }
        result.LogicalName = name->second;
        return result;
    }

    void ValidateObservation(bool valid, std::string_view projectName, std::string_view resourceName)
    {
        THROW_HR_WITH_USER_ERROR_IF(
            HRESULT_FROM_WIN32(ERROR_INVALID_DATA),
            Localization::MessageWslcComposeObservationInvalid(std::string{resourceName}, std::string{projectName}),
            !valid);
    }

    void ThrowConflict(const ComposeExpectedResource& expected)
    {
        if (expected.Key.Kind == ComposeResourceKind::Network)
        {
            THROW_HR_WITH_USER_ERROR(
                HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), Localization::MessageWslcComposeNetworkConflict(expected.Name));
        }

        THROW_HR_WITH_USER_ERROR(
            HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), Localization::MessageWslcComposeResourceConflict(expected.Name, expected.Key.ProjectName));
    }

    template <typename T, typename TProjection>
    std::set<std::string> ResourceIds(const std::vector<T>& resources, TProjection projection, std::string_view projectName)
    {
        std::set<std::string> result;
        for (const auto& resource : resources)
        {
            const auto& id = std::invoke(projection, resource);
            ValidateObservation(!id.empty() && result.insert(id).second, projectName, id);
        }
        return result;
    }

    template <typename T>
    void SortResources(std::vector<T>& resources)
    {
        std::ranges::sort(resources, {}, &T::Key);
        const auto duplicate =
            std::ranges::adjacent_find(resources, [](const auto& left, const auto& right) { return left.Key == right.Key; });
        if (duplicate != resources.end())
        {
            THROW_HR_WITH_USER_ERROR(
                HRESULT_FROM_WIN32(ERROR_INVALID_DATA),
                Localization::MessageWslcComposeObservationInvalid(duplicate->Key.LogicalName, duplicate->Key.ProjectName));
        }
    }

    ComposeObservedContainer ObserveContainer(common::docker_schema::InspectContainer state, std::string_view projectName)
    {
        const auto labels = state.Config.Labels.value_or(ResourceLabels{});
        ComposeObservedContainer result{
            .Key = ComposeResourceIdentity::Parse(ComposeResourceKind::Container, labels, projectName, state.Name),
            .State = std::move(state),
        };
        const auto runtimeState = nlohmann::json(result.State.State.Status).get<common::docker_schema::ContainerState>();
        ValidateObservation(
            !result.State.Id.empty() && !result.State.Name.empty() && !result.State.Image.empty() &&
                !result.State.Config.Image.empty() && runtimeState != common::docker_schema::ContainerState::Unknown,
            projectName,
            result.State.Name);

        const auto hash = labels.find(compose::label::c_configHash);
        const auto version = labels.find(compose::label::c_configHashVersion);
        if (hash != labels.end() || version != labels.end())
        {
            ValidateObservation(
                hash != labels.end() && !hash->second.empty() && version != labels.end() && !version->second.empty(),
                projectName,
                result.State.Name);
            result.DeclaredConfigurationHash = ComposeConfigurationHash{.Version = version->second, .Value = hash->second};
        }

        if (const auto metadata = labels.find(WSLCContainerMetadataLabel); metadata != labels.end())
        {
            ValidateObservation(metadata->second.find('\0') == std::string::npos, projectName, result.State.Name);
            const auto parsed = wsl::shared::FromJson<WSLCContainerMetadata>(metadata->second.begin(), metadata->second.end());
            ValidateObservation(parsed.V1.has_value(), projectName, result.State.Name);
            result.HostConfiguration = parsed.V1;
            result.HostEvidence = ComposeHostEvidence::Recorded;
        }
        return result;
    }

    ComposeObservedVolume ObserveVolume(std::string name, std::optional<common::docker_schema::Volume> state, std::string_view projectName, bool referenced)
    {
        ComposeObservedVolume result{
            .Name = std::move(name),
            .Ownership = ComposeVolumeOwnership::Missing,
            .State = std::move(state),
            .Referenced = referenced,
        };
        if (!result.State)
        {
            return result;
        }

        const auto labels = result.State->Labels.value_or(ResourceLabels{});
        const auto project = labels.find(compose::label::c_project);
        if (project == labels.end())
        {
            result.Ownership = ComposeVolumeOwnership::Unmanaged;
        }
        else if (project->second != projectName)
        {
            result.Ownership = ComposeVolumeOwnership::Foreign;
        }
        else
        {
            result.Key = ComposeResourceIdentity::Parse(ComposeResourceKind::Volume, labels, projectName, result.Name);
            result.Ownership = ComposeVolumeOwnership::Project;
        }
        return result;
    }

} // namespace

bool ComposeResourceIdentity::IsValidProjectName(std::string_view name) noexcept
{
    if (name.empty() || name.size() > WSLC_MAX_COMPOSE_PROJECT_NAME_LENGTH ||
        !((name.front() >= 'a' && name.front() <= 'z') || (name.front() >= '0' && name.front() <= '9')))
    {
        return false;
    }

    return std::ranges::all_of(name, [](unsigned char value) {
        return (value >= 'a' && value <= 'z') || (value >= '0' && value <= '9') || value == '-' || value == '_';
    });
}

bool ComposeResourceIdentity::IsValidServiceName(std::string_view name) noexcept
{
    return !name.empty() && std::ranges::all_of(name, [](unsigned char value) {
        return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || (value >= '0' && value <= '9') ||
               value == '.' || value == '_' || value == '-';
    });
}

bool ComposeObservedContainer::IsReplacementOf(const ComposeObservedContainer& other) const
{
    auto name = std::string_view{State.Name};
    if (name.starts_with('/'))
    {
        name.remove_prefix(1);
    }
    return Key == other.Key && State.Id != other.State.Id && !other.State.Id.empty() && State.Config.Labels &&
           HasValue(*State.Config.Labels, compose::label::c_replaces, other.State.Id) &&
           name.starts_with(other.State.Id.substr(0, 12) + "_");
}

std::optional<std::string> ComposeResourceIdentity::ProjectName(const ResourceLabels& labels)
{
    const auto project = labels.find(compose::label::c_project);
    if (project == labels.end() || !IsValidProjectName(project->second) ||
        !HasValue(labels, compose::label::c_metadataVersion, compose::label::c_metadataVersionValue))
    {
        return std::nullopt;
    }
    return project->second;
}

ComposeResourceKey ComposeResourceIdentity::Parse(ComposeResourceKind kind, const ResourceLabels& labels, std::string_view projectName, std::string_view resourceName)
{
    THROW_HR_WITH_USER_ERROR_IF(
        HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED),
        Localization::MessageWslcComposeMetadataUnsupported(std::string{resourceName}, std::string{projectName}),
        !HasValue(labels, compose::label::c_metadataVersion, compose::label::c_metadataVersionValue));
    auto result = DecodeIdentity(kind, labels, projectName);
    ValidateObservation(result.has_value(), projectName, resourceName);
    return std::move(*result);
}

std::map<std::string, std::string> ComposeResourceIdentity::Labels(const ComposeResourceKey& key)
{
    THROW_HR_IF(E_INVALIDARG, !IsValidProjectName(key.ProjectName) || !IsLogicalName(key.LogicalName));
    ResourceLabels result{
        {compose::label::c_project, key.ProjectName},
        {compose::label::c_metadataVersion, compose::label::c_metadataVersionValue},
    };
    switch (key.Kind)
    {
    case ComposeResourceKind::Container:
        THROW_HR_IF(E_INVALIDARG, !IsValidServiceName(key.LogicalName) || !key.ContainerNumber || *key.ContainerNumber == 0);
        result.emplace(compose::label::c_service, key.LogicalName);
        result.emplace(compose::label::c_containerNumber, std::to_string(*key.ContainerNumber));
        break;
    case ComposeResourceKind::Network:
        THROW_HR_IF(E_INVALIDARG, key.ContainerNumber.has_value());
        result.emplace(compose::label::c_network, key.LogicalName);
        break;
    case ComposeResourceKind::Volume:
        THROW_HR_IF(E_INVALIDARG, key.ContainerNumber.has_value());
        result.emplace(compose::label::c_volume, key.LogicalName);
        break;
    default:
        THROW_HR(E_INVALIDARG);
    }
    return result;
}

ComposeObservationRequest ComposeObservationRequest::ForAction(WSLCComposeAction action, std::string_view projectName)
{
    const auto entry = std::ranges::find(c_composeActionObservations, action, &ComposeActionObservation::Action);
    THROW_HR_IF(E_INVALIDARG, entry == c_composeActionObservations.end());
    return {.ProjectName = std::string{projectName}, .Scope = entry->Scope};
}

ComposeObservedState ComposeDiscovery::Observe(
    IComposeResourceReader& reader, const ComposeObservationRequest& request, const std::function<void()>& checkCancelled)
{
    THROW_HR_IF(E_INVALIDARG, !ComposeResourceIdentity::IsValidProjectName(request.ProjectName) || !checkCancelled);
    switch (request.Scope)
    {
    case ComposeObservationScope::Project:
        break;
    case ComposeObservationScope::Containers:
        THROW_HR_IF(E_INVALIDARG, !request.ExpectedResources.empty() || !request.ReferencedVolumes.empty());
        break;
    default:
        THROW_HR(E_INVALIDARG);
    }
    std::set<ComposeResourceKey> expectedKeys;
    std::set<std::pair<ComposeResourceKind, std::string>> expectedNames;
    for (const auto& expected : request.ExpectedResources)
    {
        THROW_HR_IF(
            E_INVALIDARG,
            expected.Key.ProjectName != request.ProjectName || expected.Key.Kind == ComposeResourceKind::Volume ||
                !IsLogicalName(expected.Name) || !expectedKeys.insert(expected.Key).second ||
                !expectedNames.emplace(expected.Key.Kind, expected.Name).second);
        ComposeResourceIdentity::Labels(expected.Key);
    }
    for (const auto& name : request.ReferencedVolumes)
    {
        THROW_HR_IF(E_INVALIDARG, !IsLogicalName(name));
    }

    for (size_t attempt = 0; attempt < 2; ++attempt)
    {
        checkCancelled();
        ComposeObservedState result{.ProjectName = request.ProjectName, .Scope = request.Scope};
        std::set<std::string> expectedContainerIds;
        std::set<std::string> expectedNetworkIds;
        for (const auto& expected : request.ExpectedResources)
        {
            checkCancelled();
            switch (expected.Key.Kind)
            {
            case ComposeResourceKind::Container:
                if (const auto state = reader.InspectContainerByName(expected.Name);
                    state && (state->Name == expected.Name || state->Name == "/" + expected.Name))
                {
                    if (DecodeIdentity(expected.Key.Kind, state->Config.Labels.value_or(ResourceLabels{}), request.ProjectName) !=
                        expected.Key)
                    {
                        ThrowConflict(expected);
                    }

                    expectedContainerIds.insert(state->Id);
                }

                break;
            case ComposeResourceKind::Network:
                if (const auto state = reader.InspectNetwork(expected.Name))
                {
                    if (DecodeIdentity(expected.Key.Kind, state->Labels, request.ProjectName) != expected.Key ||
                        state->Name != expected.Name)
                    {
                        ThrowConflict(expected);
                    }
                    expectedNetworkIds.insert(state->Id);
                }
                break;
            case ComposeResourceKind::Volume:
                THROW_HR(E_INVALIDARG);
            }
        }

        const auto listedContainers = reader.ListContainers(request.ProjectName);
        const auto containerIds = ResourceIds(listedContainers, &common::docker_schema::ContainerInfo::Id, request.ProjectName);
        bool changed = !std::ranges::includes(containerIds, expectedContainerIds);
        for (const auto& entry : listedContainers)
        {
            checkCancelled();
            ValidateObservation(HasValue(entry.Labels, compose::label::c_project, request.ProjectName), request.ProjectName, entry.Id);
            auto state = reader.InspectContainer(entry.Id);
            if (!state)
            {
                changed = true;
                break;
            }
            ValidateObservation(state->Id == entry.Id, request.ProjectName, entry.Id);
            result.Containers.emplace_back(ObserveContainer(std::move(*state), request.ProjectName));
            result.Containers.back().Created = entry.Created;
        }
        if (changed)
        {
            continue;
        }
        std::ranges::sort(result.Containers, {}, &ComposeObservedContainer::Key);
        for (size_t i = 1; i < result.Containers.size(); ++i)
        {
            const auto& left = result.Containers[i - 1];
            const auto& right = result.Containers[i];
            if (left.Key == right.Key)
            {
                ValidateObservation(
                    (i < 2 || result.Containers[i - 2].Key != right.Key) && (left.IsReplacementOf(right) || right.IsReplacementOf(left)),
                    request.ProjectName,
                    right.State.Name);
            }
        }

        std::set<std::string> networkIds;
        std::set<std::string> volumeNames;
        if (request.Scope == ComposeObservationScope::Project)
        {
            checkCancelled();
            const auto listedNetworks = reader.ListNetworks(request.ProjectName);
            networkIds = ResourceIds(listedNetworks, &common::docker_schema::Network::Id, request.ProjectName);
            changed = !std::ranges::includes(networkIds, expectedNetworkIds);
            for (const auto& entry : listedNetworks)
            {
                checkCancelled();
                auto state = reader.InspectNetwork(entry.Id);
                if (!state)
                {
                    changed = true;
                    break;
                }
                ValidateObservation(state->Id == entry.Id && !state->Name.empty(), request.ProjectName, entry.Name);
                const auto key =
                    ComposeResourceIdentity::Parse(ComposeResourceKind::Network, state->Labels, request.ProjectName, state->Name);
                const auto expected = std::ranges::find(request.ExpectedResources, key, &ComposeExpectedResource::Key);
                if (expected != request.ExpectedResources.end() && state->Name != expected->Name)
                {
                    ThrowConflict(*expected);
                }

                result.Networks.push_back({key, std::move(*state)});
            }
            if (changed)
            {
                continue;
            }
            SortResources(result.Networks);

            checkCancelled();
            const auto listedVolumes = reader.ListVolumes(request.ProjectName);
            volumeNames = ResourceIds(listedVolumes, &common::docker_schema::Volume::Name, request.ProjectName);
            auto references = request.ReferencedVolumes;
            for (const auto& container : result.Containers)
            {
                for (const auto& mount : container.State.Mounts)
                {
                    if (mount.Type == "volume" && !mount.Name.empty())
                    {
                        references.insert(mount.Name);
                    }
                }
            }
            auto names = volumeNames;
            names.insert(references.begin(), references.end());
            std::set<ComposeResourceKey> volumeKeys;
            for (const auto& name : names)
            {
                checkCancelled();
                auto state = reader.InspectVolume(name);
                if (!state && volumeNames.contains(name))
                {
                    changed = true;
                    break;
                }
                ValidateObservation(!state || state->Name == name, request.ProjectName, name);
                auto volume = ObserveVolume(name, std::move(state), request.ProjectName, references.contains(name));
                ValidateObservation(!volumeNames.contains(name) || volume.Ownership == ComposeVolumeOwnership::Project, request.ProjectName, name);
                ValidateObservation(!volume.Key || volumeKeys.insert(*volume.Key).second, request.ProjectName, name);
                result.Volumes.emplace_back(std::move(volume));
            }
            if (changed)
            {
                continue;
            }
        }

        checkCancelled();
        changed = changed ||
                  containerIds !=
                      ResourceIds(reader.ListContainers(request.ProjectName), &common::docker_schema::ContainerInfo::Id, request.ProjectName);
        if (request.Scope == ComposeObservationScope::Project)
        {
            checkCancelled();
            changed = changed ||
                      networkIds !=
                          ResourceIds(reader.ListNetworks(request.ProjectName), &common::docker_schema::Network::Id, request.ProjectName);
            checkCancelled();
            changed = changed ||
                      volumeNames !=
                          ResourceIds(reader.ListVolumes(request.ProjectName), &common::docker_schema::Volume::Name, request.ProjectName);
        }
        checkCancelled();
        if (!changed)
        {
            return result;
        }
    }

    THROW_HR_WITH_USER_ERROR(HRESULT_FROM_WIN32(ERROR_RETRY), Localization::MessageWslcComposeObservationChanged(request.ProjectName));
}

} // namespace wsl::windows::service::wslc
