// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "ComposePlanner.h"
#include "ExecutionContext.h"
#include <bcrypt.h>

namespace wsl::windows::service::wslc {

namespace {

    using Json = nlohmann::ordered_json;

    void ValidateReferencedVolumes(const ComposeContainerDefinition& service, const ComposeObservedState& observed)
    {
        for (const auto& volume : service.Volumes)
        {
            if (volume.HostPath)
            {
                continue;
            }

            const auto entry = std::ranges::find(observed.Volumes, volume.Name, &ComposeObservedVolume::Name);
            THROW_HR_WITH_USER_ERROR_IF(
                WSLC_E_VOLUME_NOT_FOUND,
                wsl::shared::Localization::MessageWslcVolumeNotFound(volume.Name.c_str()),
                entry == observed.Volumes.end() || !entry->State);
        }
    }

    std::string HashJson(const Json& value)
    {
        std::string bytes = value.dump();
        // The digest covers the exact UTF-8 bytes emitted by Go's encoding/json, including these escapes.
        for (const auto& [from, to] :
             {std::pair<std::string_view, std::string_view>{"&", "\\u0026"},
              {"<", "\\u003c"},
              {">", "\\u003e"},
              {"\xe2\x80\xa8", "\\u2028"},
              {"\xe2\x80\xa9", "\\u2029"}})
        {
            size_t pos{};
            while ((pos = bytes.find(from, pos)) != std::string::npos)
            {
                bytes.replace(pos, from.size(), to);
                pos += to.size();
            }
        }

        std::array<UCHAR, 32> digest;
        THROW_IF_NTSTATUS_FAILED(BCryptHash(
            BCRYPT_SHA256_ALG_HANDLE,
            nullptr,
            0,
            reinterpret_cast<PUCHAR>(bytes.data()),
            gsl::narrow<ULONG>(bytes.size()),
            digest.data(),
            static_cast<ULONG>(digest.size())));
        std::string result;
        for (const auto byte : digest)
        {
            std::format_to(std::back_inserter(result), "{:02x}", byte);
        }

        return result;
    }

    bool MustRecreate(
        const ComposeContainerDefinition& service,
        const ComposeObservedContainer& container,
        const std::string& imageId,
        const std::string& networkName,
        const std::optional<std::string_view> networkId)
    {
        // The hash covers the image reference. A tag can resolve to a different Engine image ID.
        const auto expected = ComposePlanner::ServiceHash(service);
        const auto& actual = container.DeclaredConfigurationHash;
        if (!actual || actual->Version != expected.Version || actual->Value != expected.Value || container.State.Image != imageId)
        {
            return true;
        }

        const auto& attachments = container.State.NetworkSettings.Networks;
        if (!networkId || std::ranges::none_of(attachments, [&](const auto& item) {
                return item.second.NetworkID.empty() ? item.first == networkName : item.second.NetworkID == *networkId;
            }))
        {
            return true;
        }

        for (const auto& volume : service.Volumes)
        {
            if (volume.HostPath)
            {
                continue;
            }

            if (std::ranges::none_of(container.State.Mounts, [&](const auto& mount) {
                    return mount.Type == "volume" && mount.Name == volume.Name;
                }))
            {
                return true;
            }
        }

        return false;
    }

} // namespace

// Fingerprints the normalized configuration requested for one service. The planner compares this digest
// with the container's recorded hash to decide whether a configuration change requires recreation.
// A matching hash still requires separate checks of the resolved image and network and volume attachments.
ComposeConfigurationHash ComposePlanner::ServiceHash(const ComposeContainerDefinition& service)
{
    // Docker Compose v5.8.1 pins the root key order in confighash.ServiceHash. ordered_json preserves insertion order.
    // Hash generation: https://github.com/docker/compose/blob/60046ef6022f64924562cb01806aaee0353ea5a1/internal/confighash/hash.go#L181-L199
    // Container label: https://github.com/docker/compose/blob/60046ef6022f64924562cb01806aaee0353ea5a1/pkg/compose/create.go#L335-L339
    Json value;
    // A null command inherits the image command; an explicit empty array clears it.
    value["command"] = service.HasExplicitCommand || !service.Command.empty() ? Json(service.Command) : Json(nullptr);
    // Normalization also fills Name for unnamed containers. Only a declared container_name participates in the hash.
    if (service.HasExplicitName)
    {
        value["container_name"] = service.Name;
    }

    value["entrypoint"] = nullptr;
    if (!service.Environment.empty())
    {
        // Go marshals environment map keys in sorted order regardless of their order in the Compose file.
        std::map<std::string, Json> env;
        for (const auto& entry : service.Environment)
        {
            const auto equals = entry.find('=');
            env[entry.substr(0, equals)] = equals == std::string::npos ? Json(nullptr) : Json(entry.substr(equals + 1));
        }

        value["environment"] = env;
    }

    value["image"] = service.Image;
    value["networks"] = {{"default", nullptr}};
    for (const auto& port : service.Ports)
    {
        value["ports"].push_back(
            {{"mode", "ingress"},
             {"target", port.ContainerPort},
             {"published", std::to_string(port.HostPort)},
             {"protocol", "tcp"}});
    }

    for (const auto& mount : service.Volumes)
    {
        Json volume = {
            {"type", mount.HostPath ? "bind" : "volume"},
            {"source", mount.HostPath ? wsl::shared::string::WideToMultiByte(*mount.HostPath) : mount.Name},
            {"target", mount.ContainerPath}};
        if (mount.ReadOnly)
        {
            volume["read_only"] = true;
        }

        volume[mount.HostPath ? "bind" : "volume"] = Json::object();
        value["volumes"].push_back(std::move(volume));
    }

    if (!service.WorkingDirectory.empty())
    {
        value["working_dir"] = service.WorkingDirectory;
    }

    return {.Version = "1", .Value = HashJson(value)};
}

ComposePlan ComposePlanner::Build(
    ComposePlanScope scope, const ComposeSpec& project, const std::map<std::string, std::string>& imageIdsByReference, const ComposeObservedState& observed)
{
    THROW_HR_IF(E_INVALIDARG, observed.Scope != ComposeObservationScope::Project || observed.ProjectName != project.ProjectName);
    ComposePlan result;
    const ComposeResourceKey networkKey{project.ProjectName, ComposeResourceKind::Network, "default", std::nullopt};
    const auto networkName = project.ProjectName + "_default";
    const auto network = std::ranges::find(observed.Networks, networkKey, &ComposeObservedNetwork::Key);
    std::vector<size_t> infrastructure;
    std::optional<std::string_view> networkId;
    if (network == observed.Networks.end())
    {
        infrastructure.push_back(result.Nodes.size());
        result.Nodes.push_back({ComposePlanOperation::CreateNetwork, networkKey, {}, networkName, {}});
    }
    else
    {
        THROW_HR_IF(
            HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED), network->State.Name != networkName || network->State.Driver != "bridge");
        networkId = network->State.Id;
    }

    std::map<ComposeResourceKey, std::reference_wrapper<const ComposeObservedContainer>> existing;
    std::map<ComposeResourceKey, std::reference_wrapper<const ComposeObservedContainer>> duplicates;
    for (const auto& container : observed.Containers)
    {
        const auto [it, inserted] = existing.emplace(container.Key, std::cref(container));
        if (!inserted)
        {
            const auto& first = it->second.get();
            THROW_HR_IF(
                HRESULT_FROM_WIN32(ERROR_INVALID_DATA),
                (!container.IsReplacementOf(first) && !first.IsReplacementOf(container)) ||
                    !duplicates.emplace(container.Key, std::cref(container)).second);
        }
    }

    std::vector<ComposePlanNode> starts;
    for (const auto& service : project.Containers)
    {
        ValidateReferencedVolumes(service, observed);
        const ComposeResourceKey key{project.ProjectName, ComposeResourceKind::Container, service.ServiceName, 1};
        const auto found = existing.find(key);
        const auto image = imageIdsByReference.find(service.Image);
        THROW_HR_IF(E_INVALIDARG, image == imageIdsByReference.end() || image->second.empty());
        if (const auto second = duplicates.find(key); second != duplicates.end())
        {
            auto excess = second->second;
            auto& survivor = found->second;
            const auto rank = [&](const ComposeObservedContainer& candidate) {
                return std::pair{!MustRecreate(service, candidate, image->second, networkName, networkId), candidate.Created};
            };
            const auto firstRank = rank(survivor.get());
            const auto secondRank = rank(excess.get());
            // Docker ranks matching replicas first, then newest creation time for the same replica number.
            if (secondRank > firstRank || (secondRank == firstRank && excess.get().IsReplacementOf(survivor.get())))
            {
                std::swap(excess, survivor);
            }
            const auto stop = result.Nodes.size();
            result.Nodes.push_back({ComposePlanOperation::StopContainer, key, excess.get().State.Id, {}, {}});
            result.Nodes.push_back({ComposePlanOperation::RemoveContainer, key, excess.get().State.Id, {}, {stop}});
        }
        const auto created = result.Nodes.size();
        size_t ready = created;
        if (found == existing.end())
        {
            result.Nodes.push_back({ComposePlanOperation::CreateContainer, key, {}, service.Name, infrastructure});
        }
        else
        {
            const auto& container = found->second.get();
            existing.erase(found);
            const auto& id = container.State.Id;
            if (!MustRecreate(service, container, image->second, networkName, networkId))
            {
                const auto& status = container.State.State.Status;
                if (status != "running")
                {
                    ComposePlanNode start{ComposePlanOperation::StartContainer, key, id, {}, {}};
                    if (status != "created" && status != "exited" && status != "restarting")
                    {
                        result.Nodes.push_back(std::move(start));
                    }
                    else if (scope == ComposePlanScope::CreateStart)
                    {
                        starts.push_back(std::move(start));
                    }
                }

                continue;
            }

            // The temporary name lets the replacement be created while the existing container still owns the service name.
            const auto prefix = id.substr(0, 12) + "_";
            result.Nodes.push_back(
                {ComposePlanOperation::CreateContainer,
                 key,
                 {},
                 prefix + service.Name.substr(0, WSLC_MAX_CONTAINER_NAME_LENGTH - prefix.size()),
                 infrastructure});
            result.Nodes.push_back({ComposePlanOperation::StopContainer, key, id, {}, {created}});
            result.Nodes.push_back({ComposePlanOperation::RemoveContainer, key, id, {}, {created + 1}});
            ready = result.Nodes.size();
            result.Nodes.push_back({ComposePlanOperation::RenameContainer, key, created, service.Name, {ready - 1}});
        }

        if (scope == ComposePlanScope::CreateStart)
        {
            starts.push_back({ComposePlanOperation::StartContainer, key, created, {}, {ready}});
        }
    }

    for (const auto& [key, container] : existing)
    {
        THROW_HR_IF(
            HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED),
            std::ranges::find(project.Containers, key.LogicalName, &ComposeContainerDefinition::ServiceName) != project.Containers.end());
        result.Orphans.push_back(key);
    }

    result.StartPhaseIndex = result.Nodes.size();
    result.Nodes.insert(result.Nodes.end(), starts.begin(), starts.end());
    return result;
}

ComposePlan ComposePlanner::Start(const ComposeObservedState& observed)
{
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), observed.Containers.empty());
    ComposePlan result;
    for (const auto& container : observed.Containers)
    {
        if (container.State.State.Status != "running")
        {
            result.Nodes.push_back({ComposePlanOperation::StartContainer, container.Key, container.State.Id, {}, {}});
        }
    }

    return result;
}

} // namespace wsl::windows::service::wslc
