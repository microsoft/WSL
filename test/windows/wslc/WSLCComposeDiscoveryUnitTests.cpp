// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "ComposeLabels.h"
#include "../../../src/windows/wslcsession/ComposeDiscovery.h"

namespace WSLCComposeDiscovery {

using namespace wsl::windows::service::wslc;
namespace docker = wsl::windows::common::docker_schema;
namespace label = wsl::windows::service::wslc::compose::label;

namespace {

    constexpr auto c_project = "discovery";

    ComposeResourceKey Key(ComposeResourceKind kind, std::string name = "service", uint64_t number = 1)
    {
        return {
            .ProjectName = c_project,
            .Kind = kind,
            .LogicalName = std::move(name),
            .ContainerNumber = kind == ComposeResourceKind::Container ? std::optional{number} : std::nullopt,
        };
    }

    docker::InspectContainer Container(std::string id, uint64_t number = 1, std::string status = "created")
    {
        docker::InspectContainer result;
        result.Id = std::move(id);
        result.Name = "/" + result.Id;
        result.Image = "sha256:resolved";
        result.Config.Image = "alpine:latest";
        result.Config.Labels = ComposeResourceIdentity::Labels(Key(ComposeResourceKind::Container, "service", number));
        result.State.Status = std::move(status);
        result.State.Running = result.State.Status == "running";
        return result;
    }

    docker::Network Network(std::string id = "network-id")
    {
        docker::Network result;
        result.Id = std::move(id);
        result.Name = "discovery_default";
        result.Driver = "bridge";
        result.Labels = ComposeResourceIdentity::Labels(Key(ComposeResourceKind::Network, "default"));
        return result;
    }

    docker::Volume Volume(std::string name, std::optional<std::string> project = std::nullopt)
    {
        docker::Volume result;
        result.Name = std::move(name);
        result.Driver = "local";
        if (project)
        {
            result.Labels = ComposeResourceIdentity::Labels(Key(ComposeResourceKind::Volume, "data"));
            result.Labels->at(label::c_project) = *project;
        }
        return result;
    }

    class Reader final : public IComposeResourceReader
    {
    public:
        std::vector<docker::InspectContainer> Containers;
        std::vector<docker::Network> Networks;
        std::vector<docker::Volume> Volumes;
        std::function<void(std::string_view)> BeforeRead;
        unsigned ContainerLists{};

        std::vector<docker::ContainerInfo> ListContainers(std::string_view project) override
        {
            ++ContainerLists;
            Read("list-containers");
            std::vector<docker::ContainerInfo> result;
            for (const auto& container : Containers)
            {
                if (container.Config.Labels && Matches(*container.Config.Labels, project))
                {
                    result.push_back({.Id = container.Id, .Labels = *container.Config.Labels});
                }
            }
            return result;
        }

        std::optional<docker::InspectContainer> InspectContainerByName(const std::string& name) override
        {
            Read("inspect-container");
            for (const auto& container : Containers)
            {
                if (container.Name == name || container.Name == "/" + name)
                {
                    return container;
                }
            }

            return std::nullopt;
        }

        std::optional<docker::InspectContainer> InspectContainer(const std::string& idOrName) override
        {
            Read("inspect-container");
            for (const auto& container : Containers)
            {
                if (container.Id == idOrName || container.Name == idOrName || container.Name == "/" + idOrName)
                {
                    return container;
                }
            }

            std::optional<docker::InspectContainer> match;
            for (const auto& container : Containers)
            {
                if (container.Id.starts_with(idOrName))
                {
                    THROW_HR_IF(E_INVALIDARG, match.has_value());
                    match = container;
                }
            }

            return match;
        }

        std::vector<docker::Network> ListNetworks(std::string_view project) override
        {
            Read("list-networks");
            std::vector<docker::Network> result;
            std::ranges::copy_if(
                Networks, std::back_inserter(result), [&](const auto& network) { return Matches(network.Labels, project); });
            return result;
        }

        std::optional<docker::Network> InspectNetwork(const std::string& idOrName) override
        {
            Read("inspect-network");
            for (const auto& network : Networks)
            {
                if (network.Id == idOrName || network.Name == idOrName)
                {
                    return network;
                }
            }
            return std::nullopt;
        }

        std::vector<docker::Volume> ListVolumes(std::string_view project) override
        {
            Read("list-volumes");
            std::vector<docker::Volume> result;
            std::ranges::copy_if(Volumes, std::back_inserter(result), [&](const auto& volume) {
                return volume.Labels && Matches(*volume.Labels, project);
            });
            return result;
        }

        std::optional<docker::Volume> InspectVolume(const std::string& name) override
        {
            Read("inspect-volume");
            const auto entry = std::ranges::find(Volumes, name, &docker::Volume::Name);
            return entry == Volumes.end() ? std::nullopt : std::optional{*entry};
        }

    private:
        void Read(std::string_view operation)
        {
            if (BeforeRead)
            {
                BeforeRead(operation);
            }
        }

        static bool Matches(const std::map<std::string, std::string>& labels, std::string_view project)
        {
            const auto entry = labels.find(label::c_project);
            return entry != labels.end() && entry->second == project;
        }
    };

    ComposeObservedState Observe(Reader& reader, const ComposeObservationRequest& request = {.ProjectName = c_project})
    {
        return ComposeDiscovery::Observe(reader, request, [] {});
    }

} // namespace

class WSLCComposeDiscoveryUnitTests
{
    WSLC_TEST_CLASS(WSLCComposeDiscoveryUnitTests)

    TEST_METHOD(ResourceIdentityUsesProjectKindLogicalNameAndNumericReplica)
    {
        for (const auto kind : {ComposeResourceKind::Container, ComposeResourceKind::Network, ComposeResourceKind::Volume})
        {
            const auto key = Key(kind);
            const auto labels = ComposeResourceIdentity::Labels(key);
            VERIFY_IS_TRUE(ComposeResourceIdentity::Parse(kind, labels, c_project, "physical-name") == key);
        }

        auto labels = ComposeResourceIdentity::Labels(Key(ComposeResourceKind::Container));
        labels.at(label::c_containerNumber) = "01";
        VERIFY_IS_TRUE(ComposeResourceIdentity::Parse(ComposeResourceKind::Container, labels, c_project, "renamed") == Key(ComposeResourceKind::Container));
        for (const auto number : {"", "0", "-1", "+1", "1x", "18446744073709551616"})
        {
            labels.at(label::c_containerNumber) = number;
            VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), wil::ResultFromException([&] {
                                 ComposeResourceIdentity::Parse(ComposeResourceKind::Container, labels, c_project, "container");
                             }));
        }
    }

    TEST_METHOD(SnapshotRetainsAllRuntimeStatesAndOwnsItsValues)
    {
        Reader reader;
        const std::vector<std::string> states{"created", "running", "paused", "restarting", "exited", "removing", "dead"};
        for (size_t index = 0; index < states.size(); ++index)
        {
            reader.Containers.emplace_back(Container(std::to_string(index), index + 1, states[index]));
        }
        std::ranges::reverse(reader.Containers);
        const auto snapshot = Observe(reader);
        VERIFY_ARE_EQUAL(states.size(), snapshot.Containers.size());
        for (size_t index = 0; index < states.size(); ++index)
        {
            const auto& container = snapshot.Containers[index];
            VERIFY_ARE_EQUAL(states[index], container.State.State.Status);
            VERIFY_ARE_EQUAL(std::string{"alpine:latest"}, container.State.Config.Image);
            VERIFY_ARE_EQUAL(std::string{"sha256:resolved"}, container.State.Image);
            VERIFY_IS_FALSE(container.DeclaredConfigurationHash.has_value());
            VERIFY_IS_FALSE(container.HostConfiguration.has_value());
            VERIFY_IS_TRUE(container.HostEvidence == ComposeHostEvidence::Unavailable);
        }
        reader.Containers.back().Config.Image = "different:latest";
        VERIFY_ARE_EQUAL(std::string{"alpine:latest"}, snapshot.Containers.front().State.Config.Image);
    }

    TEST_METHOD(RecordedHostConfigurationIsEvidenceNotLiveHostHealth)
    {
        Reader reader;
        auto container = Container("container", 1, "exited");
        WSLCContainerMetadata metadata{
            .V1 = WSLCContainerMetadataV1{
                .Flags = WSLCContainerFlagsRm,
                .Ports = {{.HostPort = 41000, .VmPort = 42000, .ContainerPort = 80}},
            }};
        container.Config.Labels->emplace(WSLCContainerMetadataLabel, wsl::shared::ToJson(metadata));
        container.Config.Labels->emplace(label::c_configHash, "declared-hash");
        container.Config.Labels->emplace(label::c_configHashVersion, "future-version");
        reader.Containers.emplace_back(std::move(container));

        const auto snapshot = Observe(reader);
        VERIFY_ARE_EQUAL(size_t{1}, snapshot.Containers.size());
        const auto& resource = snapshot.Containers.front();
        VERIFY_IS_TRUE(resource.HostEvidence == ComposeHostEvidence::Recorded);
        VERIFY_IS_TRUE(resource.HostConfiguration.has_value());
        VERIFY_ARE_EQUAL(WSLCContainerFlagsRm, resource.HostConfiguration->Flags);
        VERIFY_ARE_EQUAL(uint16_t{41000}, resource.HostConfiguration->Ports.at(0).HostPort);
        VERIFY_ARE_EQUAL(uint16_t{42000}, resource.HostConfiguration->Ports.at(0).VmPort);
        VERIFY_ARE_EQUAL(std::string{"future-version"}, resource.DeclaredConfigurationHash->Version);
        VERIFY_ARE_EQUAL(std::string{"declared-hash"}, resource.DeclaredConfigurationHash->Value);
        VERIFY_ARE_EQUAL(std::string{"exited"}, resource.State.State.Status);
    }

    TEST_METHOD(NetworkOnlyProjectsAndReferenceOnlyVolumesRemainDistinct)
    {
        Reader reader;
        reader.Networks.emplace_back(Network());
        reader.Volumes = {Volume("managed", c_project), Volume("ordinary"), Volume("foreign", "other")};
        const auto snapshot = Observe(reader, {.ProjectName = c_project, .ReferencedVolumes = {"ordinary", "foreign", "missing"}});
        VERIFY_IS_TRUE(snapshot.Containers.empty());
        VERIFY_ARE_EQUAL(size_t{1}, snapshot.Networks.size());
        VERIFY_ARE_EQUAL(size_t{4}, snapshot.Volumes.size());
        VERIFY_IS_TRUE(snapshot.Volumes[0].Ownership == ComposeVolumeOwnership::Foreign);
        VERIFY_IS_TRUE(snapshot.Volumes[1].Ownership == ComposeVolumeOwnership::Project);
        VERIFY_IS_TRUE(snapshot.Volumes[2].Ownership == ComposeVolumeOwnership::Missing);
        VERIFY_IS_TRUE(snapshot.Volumes[3].Ownership == ComposeVolumeOwnership::Unmanaged);
        VERIFY_IS_FALSE(snapshot.Volumes[0].Key.has_value());
        VERIFY_IS_TRUE(snapshot.Volumes[1].Key == Key(ComposeResourceKind::Volume, "data"));
        VERIFY_IS_FALSE(snapshot.Volumes[1].Referenced);
        VERIFY_IS_FALSE(snapshot.Volumes[2].State.has_value());
        VERIFY_IS_TRUE(snapshot.Volumes[3].Referenced);
    }

    TEST_METHOD(ObservedVolumeMountsAreReferencesNotOwnership)
    {
        Reader reader;
        reader.Containers.emplace_back(Container("container"));
        reader.Containers.front().Mounts.push_back(
            {.Type = "volume", .Name = "ordinary", .Source = "/var/lib/docker/volumes/ordinary", .Destination = "/data"});
        reader.Volumes.emplace_back(Volume("ordinary"));
        const auto snapshot = Observe(reader);
        VERIFY_ARE_EQUAL(size_t{1}, snapshot.Volumes.size());
        VERIFY_IS_TRUE(snapshot.Volumes[0].Referenced);
        VERIFY_IS_TRUE(snapshot.Volumes[0].Ownership == ComposeVolumeOwnership::Unmanaged);
        VERIFY_IS_FALSE(snapshot.Volumes[0].Key.has_value());
    }

    TEST_METHOD(DesiredNamesRejectForeignMalformedAndUnsupportedOwners)
    {
        for (const auto kind : {ComposeResourceKind::Container, ComposeResourceKind::Network})
        {
            const auto key = Key(kind, kind == ComposeResourceKind::Container ? "service" : "default");
            for (unsigned invalid = 0; invalid < 5; ++invalid)
            {
                auto labels = ComposeResourceIdentity::Labels(key);
                switch (invalid)
                {
                case 0:
                    labels.clear();
                    break;
                case 1:
                    labels.at(label::c_project) = "foreign";
                    break;
                case 2:
                    labels.erase(label::c_metadataVersion);
                    break;
                case 3:
                    labels.at(label::c_metadataVersion) = "2";
                    break;
                case 4:
                    labels.erase(kind == ComposeResourceKind::Container ? label::c_service : label::c_network);
                    break;
                }
                Reader reader;
                auto container = Container("occupied");
                container.Config.Labels = labels;
                reader.Containers.emplace_back(std::move(container));
                auto network = Network();
                network.Name = "occupied";
                network.Labels = labels;
                reader.Networks.emplace_back(std::move(network));
                VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS), wil::ResultFromException([&] {
                                     Observe(reader, {.ProjectName = c_project, .ExpectedResources = {{key, "occupied"}}});
                                 }));
                VERIFY_ARE_EQUAL(size_t{1}, reader.Containers.size());
                VERIFY_ARE_EQUAL(size_t{1}, reader.Networks.size());
            }
        }
    }

    TEST_METHOD(DesiredContainerNamesIgnoreUnrelatedIdAndPrefixMatches)
    {
        const std::string id(64, 'a');
        for (const auto& name : {id, id.substr(0, 12)})
        {
            Reader reader;
            auto container = Container(id);
            container.Name = "/unrelated";
            container.Config.Labels.reset();
            reader.Containers.emplace_back(std::move(container));

            const auto snapshot =
                Observe(reader, {.ProjectName = c_project, .ExpectedResources = {{Key(ComposeResourceKind::Container), name}}});
            VERIFY_IS_TRUE(snapshot.Containers.empty());
        }
    }

    TEST_METHOD(DesiredContainerNamesIgnoreAmbiguousIdPrefixes)
    {
        Reader reader;
        for (const auto& id : {"a" + std::string(63, '1'), "a" + std::string(63, '2')})
        {
            auto container = Container(id);
            container.Config.Labels.reset();
            reader.Containers.emplace_back(std::move(container));
        }

        const auto snapshot =
            Observe(reader, {.ProjectName = c_project, .ExpectedResources = {{Key(ComposeResourceKind::Container), "a"}}});
        VERIFY_IS_TRUE(snapshot.Containers.empty());
    }

    TEST_METHOD(RediscoverImmediatelyAfterTemporaryReplacementCreation)
    {
        Reader reader;
        auto original = Container("0123456789abcdef", 1, "running");
        auto replacement = Container("replacement");
        replacement.Name = "/0123456789ab_discovery-service-1";
        (*replacement.Config.Labels)[label::c_replaces] = original.Id;
        reader.Containers = {replacement, original};
        const auto snapshot = Observe(reader);
        VERIFY_ARE_EQUAL(size_t{2}, snapshot.Containers.size());

        reader.Containers.front().Config.Labels->at(label::c_replaces) = "0123456789abffff";
        VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), wil::ResultFromException([&] { Observe(reader); }));
    }

    TEST_METHOD(DuplicateLogicalKeysRejectDistinctEngineResources)
    {
        for (const auto kind : {ComposeResourceKind::Container, ComposeResourceKind::Network, ComposeResourceKind::Volume})
        {
            Reader reader;
            switch (kind)
            {
            case ComposeResourceKind::Container:
                reader.Containers = {Container("one"), Container("two")};
                reader.Containers.back().Config.Labels->at(label::c_containerNumber) = "01";
                break;
            case ComposeResourceKind::Network:
                reader.Networks = {Network("one"), Network("two")};
                break;
            case ComposeResourceKind::Volume:
                reader.Volumes = {Volume("one", c_project), Volume("two", c_project)};
                break;
            }
            VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), wil::ResultFromException([&] { Observe(reader); }));
        }
    }

    TEST_METHOD(ContainerActionsDoNotReadNetworksOrVolumes)
    {
        for (const auto& [action, scope] : c_composeActionObservations)
        {
            if (scope != ComposeObservationScope::Containers)
            {
                continue;
            }

            Reader reader;
            reader.Containers.emplace_back(Container("container", 1, "running"));
            reader.Containers.front().Mounts.push_back(
                {.Type = "volume", .Name = "ordinary", .Source = "/var/lib/docker/volumes/ordinary", .Destination = "/data"});
            reader.BeforeRead = [](std::string_view operation) {
                THROW_HR_IF(E_ACCESSDENIED, operation != "list-containers" && operation != "inspect-container");
            };

            const auto snapshot = Observe(reader, ComposeObservationRequest::ForAction(action, c_project));
            VERIFY_ARE_EQUAL(size_t{1}, snapshot.Containers.size());
            VERIFY_ARE_EQUAL(std::string{"container"}, snapshot.Containers.front().State.Id);
            VERIFY_IS_TRUE(snapshot.Networks.empty());
            VERIFY_IS_TRUE(snapshot.Volumes.empty());
        }
    }

    TEST_METHOD(CreateAndUpRequireNetworkAndVolumeReads)
    {
        for (const auto& [action, scope] : c_composeActionObservations)
        {
            if (scope != ComposeObservationScope::Project)
            {
                continue;
            }

            for (const auto denied : {"list-networks", "inspect-network", "list-volumes", "inspect-volume"})
            {
                Reader reader;
                reader.Containers.emplace_back(Container("container"));
                reader.Networks.emplace_back(Network());
                reader.Volumes.emplace_back(Volume("managed", c_project));
                reader.BeforeRead = [denied](std::string_view operation) { THROW_HR_IF(E_ACCESSDENIED, operation == denied); };

                VERIFY_ARE_EQUAL(E_ACCESSDENIED, wil::ResultFromException([&] {
                                     Observe(reader, ComposeObservationRequest::ForAction(action, c_project));
                                 }));
            }
        }
    }

    TEST_METHOD(UnsupportedMetadataAndMalformedIdentitiesFailAllObservedActions)
    {
        Reader reader;
        reader.Containers = {Container("supported"), Container("unsupported", 2)};
        reader.Containers.back().Config.Labels->at(label::c_metadataVersion) = "2";
        for (const auto& [action, scope] : c_composeActionObservations)
        {
            VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED), wil::ResultFromException([&] {
                                 Observe(reader, ComposeObservationRequest::ForAction(action, c_project));
                             }));
        }

        reader.Containers.front().Config.Labels->erase(label::c_service);
        for (const auto& [action, scope] : c_composeActionObservations)
        {
            VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), wil::ResultFromException([&] {
                                 Observe(reader, ComposeObservationRequest::ForAction(action, c_project));
                             }));
        }
    }

    TEST_METHOD(MalformedEvidenceAndUnknownRuntimeStatesFailClosed)
    {
        for (unsigned invalid = 0; invalid < 4; ++invalid)
        {
            Reader reader;
            auto container = Container("container");
            switch (invalid)
            {
            case 0:
                container.Config.Labels->emplace(label::c_configHash, "unversioned");
                break;
            case 1:
                container.State.Status = "future-state";
                break;
            case 2:
                container.Image.clear();
                break;
            case 3:
                container.Config.Labels->emplace(WSLCContainerMetadataLabel, R"({"V2":{}})");
                break;
            }
            reader.Containers.emplace_back(std::move(container));
            VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), wil::ResultFromException([&] { Observe(reader); }));
        }
    }

    TEST_METHOD(MalformedHostMetadataIsNotIgnoredOrTruncated)
    {
        std::string embeddedNull = wsl::shared::ToJson(WSLCContainerMetadata{.V1 = WSLCContainerMetadataV1{}});
        embeddedNull.push_back('\0');
        embeddedNull.append("invalid");
        const std::vector<std::pair<std::string, HRESULT>> cases{
            {"invalid", WSL_E_INVALID_JSON}, {embeddedNull, HRESULT_FROM_WIN32(ERROR_INVALID_DATA)}};
        for (const auto& [metadata, expected] : cases)
        {
            Reader reader;
            reader.Containers.emplace_back(Container("container"));
            reader.Containers.front().Config.Labels->emplace(WSLCContainerMetadataLabel, metadata);
            VERIFY_ARE_EQUAL(expected, wil::ResultFromException([&] { Observe(reader); }));
        }
    }

    TEST_METHOD(DisappearingResourcesAreRescannedWithoutPublishingPartialState)
    {
        for (const auto kind : {ComposeResourceKind::Container, ComposeResourceKind::Network, ComposeResourceKind::Volume})
        {
            Reader reader;
            reader.Containers.emplace_back(Container("container"));
            reader.Networks.emplace_back(Network());
            reader.Volumes.emplace_back(Volume("managed", c_project));
            bool removed = false;
            reader.BeforeRead = [&](std::string_view operation) {
                if (removed)
                {
                    return;
                }
                switch (kind)
                {
                case ComposeResourceKind::Container:
                    if (operation == "inspect-container")
                    {
                        reader.Containers.clear();
                        removed = true;
                    }
                    break;
                case ComposeResourceKind::Network:
                    if (operation == "inspect-network")
                    {
                        reader.Networks.clear();
                        removed = true;
                    }
                    break;
                case ComposeResourceKind::Volume:
                    if (operation == "inspect-volume")
                    {
                        reader.Volumes.clear();
                        removed = true;
                    }
                    break;
                }
            };
            const auto snapshot = Observe(reader);
            VERIFY_IS_TRUE(removed);
            VERIFY_ARE_EQUAL(kind == ComposeResourceKind::Container ? size_t{0} : size_t{1}, snapshot.Containers.size());
            VERIFY_ARE_EQUAL(kind == ComposeResourceKind::Network ? size_t{0} : size_t{1}, snapshot.Networks.size());
            VERIFY_ARE_EQUAL(kind == ComposeResourceKind::Volume ? size_t{0} : size_t{1}, snapshot.Volumes.size());
        }
    }

    TEST_METHOD(MembershipChangesTriggerOneBoundedRescan)
    {
        Reader reader;
        reader.Containers.emplace_back(Container("initial"));
        reader.BeforeRead = [&](std::string_view operation) {
            if (operation == "list-containers" && reader.ContainerLists == 2)
            {
                reader.Containers.emplace_back(Container("added", 2));
            }
        };
        const auto snapshot = Observe(reader);
        VERIFY_ARE_EQUAL(size_t{2}, snapshot.Containers.size());
        VERIFY_ARE_EQUAL(4u, reader.ContainerLists);
    }

    TEST_METHOD(ContinuingChurnFailsWithoutAnUnboundedRetry)
    {
        Reader reader;
        reader.Containers.emplace_back(Container("initial"));
        reader.BeforeRead = [&](std::string_view operation) {
            if (operation == "list-containers" && reader.ContainerLists % 2 == 0)
            {
                reader.Containers = {Container(std::to_string(reader.ContainerLists))};
            }
        };
        VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_RETRY), wil::ResultFromException([&] { Observe(reader); }));
        VERIFY_ARE_EQUAL(4u, reader.ContainerLists);
    }

    TEST_METHOD(InspectionErrorsAndCancellationAreNotAbsence)
    {
        Reader reader;
        reader.Containers.emplace_back(Container("container"));
        reader.BeforeRead = [](std::string_view operation) { THROW_HR_IF(E_ACCESSDENIED, operation == "inspect-container"); };
        VERIFY_ARE_EQUAL(E_ACCESSDENIED, wil::ResultFromException([&] { Observe(reader); }));
        VERIFY_ARE_EQUAL(1u, reader.ContainerLists);

        bool cancelled = false;
        reader.BeforeRead = [&](std::string_view operation) { cancelled = cancelled || operation == "inspect-container"; };
        VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_CANCELLED), wil::ResultFromException([&] {
                             ComposeDiscovery::Observe(reader, {.ProjectName = c_project}, [&] {
                                 THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_CANCELLED), cancelled);
                             });
                         }));
    }
};

} // namespace WSLCComposeDiscovery
