// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "ComposeLabels.h"
#include "../../../src/windows/wslcsession/ComposeNormalizer.h"
#include "../../../src/windows/wslcsession/ComposePlanner.h"

namespace WSLCComposePlanner {

using namespace wsl::windows::service::wslc;
using Op = ComposePlanOperation;

namespace {

    ComposeContainerDefinition Service(std::string name)
    {
        return {.ServiceName = name, .Name = "demo-" + name + "-1", .Image = "alpine"};
    }

    ComposeObservedContainer Container(const ComposeContainerDefinition& service, std::string status)
    {
        ComposeObservedContainer result{
            .Key = {"demo", ComposeResourceKind::Container, service.ServiceName, 1},
            .DeclaredConfigurationHash = ComposePlanner::ServiceHash(service),
        };
        result.State.Id = "id-" + service.ServiceName;
        result.State.Name = "/" + service.Name;
        result.State.State.Status = std::move(status);
        result.State.Image = "image-id";
        result.State.NetworkSettings.Networks["demo_default"].NetworkID = "network-id";
        return result;
    }

    ComposeObservedState Snapshot()
    {
        ComposeObservedState result{.ProjectName = "demo"};
        ComposeObservedNetwork network{.Key = {"demo", ComposeResourceKind::Network, "default", std::nullopt}};
        network.State.Name = "demo_default";
        network.State.Id = "network-id";
        network.State.Driver = "bridge";
        result.Networks.push_back(std::move(network));
        return result;
    }

    const std::map<std::string, std::string> c_images{{"alpine", "image-id"}};

} // namespace

class WSLCComposePlannerUnitTests
{
    WSLC_TEST_CLASS(WSLCComposePlannerUnitTests)

    TEST_METHOD(HashMatchesDockerCompose)
    {
        auto service = Service("web");
        // Both expected digests come from `docker compose config --hash=web` with Compose v5.8.1.
        // For `web: {image: alpine}`, Compose omits the generated container name from the hash.
        VERIFY_ARE_EQUAL(
            std::string{"1401a92039735b8870d9d445faadb5d72e9aa67ac7e0da35dfd665f96546bc41"}, ComposePlanner::ServiceHash(service).Value);

        // A declared container_name participates in the hash. Compose sorts environment keys and hashes "0:80" as declared.
        service.Name = "custom";
        service.HasExplicitName = true;
        service.Command = {"echo", "hello"};
        service.Environment = {"B=two", "A=one"};
        service.WorkingDirectory = "/work";
        service.Ports = {{0, 80}};
        service.Volumes = {{.Name = "data", .ContainerPath = "/data", .ReadOnly = true}};
        VERIFY_ARE_EQUAL(
            std::string{"c3a702b736cb0d580346a3cce2b428fe8e428692b0c9da63d5052dcaed479b48"}, ComposePlanner::ServiceHash(service).Value);
    }

    TEST_METHOD(NormalizedCommandHashesDistinguishOmittedAndExplicitEmpty)
    {
        const auto hash = [](std::string_view yaml) {
            const auto bytes = std::as_bytes(std::span{yaml});
            ComposeDocuments documents{.ProjectDirectory = L"demo"};
            documents.Documents.push_back(
                {.SourcePath = L"demo\\compose.yaml",
                 .BaseDirectory = documents.ProjectDirectory,
                 .Content = {bytes.begin(), bytes.end()}});
            const auto project = ComposeNormalizer::Normalize(documents, {});
            return ComposePlanner::ServiceHash(project.Containers.at(0)).Value;
        };

        const std::string omitted = "services: {web: {image: alpine}}\n";
        const std::string empty = "services: {web: {image: alpine, command: []}}\n";
        const std::string omittedHash = "1401a92039735b8870d9d445faadb5d72e9aa67ac7e0da35dfd665f96546bc41";
        const std::string emptyHash = "1b06e6c93ee7e6f14c4f84bae9c34e49d7a81fbccdd6af1e353b4c7dafd911fc";
        VERIFY_ARE_EQUAL(omittedHash, hash(omitted));
        VERIFY_ARE_EQUAL(emptyHash, hash(empty));
        VERIFY_ARE_EQUAL(emptyHash, hash(empty + "---\nservices: {web: {image: alpine}}"));
        VERIFY_ARE_EQUAL(omittedHash, hash(empty + "---\nservices: {web: {command: null}}"));
        VERIFY_ARE_EQUAL(omittedHash, hash(empty + "---\nservices: {web: {command: !reset []}}"));
    }

    TEST_METHOD(MixedProjectPlansOnlyRequiredMutations)
    {
        const ComposeSpec project{
            .Containers = {Service("api"), Service("db"), Service("web"), Service("worker")}, .ProjectName = "demo"};
        auto observed = Snapshot();
        observed.Containers = {
            Container(project.Containers[1], "running"),
            Container(project.Containers[2], "running"),
            Container(project.Containers[3], "exited"),
            Container(Service("old"), "exited")};
        // With the default recreation policy, a missing hash makes even a running db a replacement candidate.
        observed.Containers.front().DeclaredConfigurationHash.reset();
        for (const auto scope : {ComposePlanScope::Create, ComposePlanScope::CreateStart})
        {
            const auto plan = ComposePlanner::Build(scope, project, c_images, observed);
            VERIFY_ARE_EQUAL(size_t{5}, plan.StartPhaseIndex);
            VERIFY_ARE_EQUAL(scope == ComposePlanScope::Create ? size_t{5} : size_t{8}, plan.Nodes.size());
            const auto& nodes = plan.Nodes;
            VERIFY_IS_TRUE(nodes[0].Operation == Op::CreateContainer && nodes[0].Name == "demo-api-1");
            VERIFY_IS_TRUE(nodes[1].Operation == Op::CreateContainer && nodes[1].Name == "id-db_demo-db-1");
            VERIFY_IS_TRUE(
                nodes[2].Operation == Op::StopContainer && std::get<std::string>(nodes[2].Target) == "id-db" &&
                nodes[2].DependsOn == std::vector<size_t>{1});
            VERIFY_IS_TRUE(
                nodes[3].Operation == Op::RemoveContainer && std::get<std::string>(nodes[3].Target) == "id-db" &&
                nodes[3].DependsOn == std::vector<size_t>{2});
            VERIFY_IS_TRUE(
                nodes[4].Operation == Op::RenameContainer && std::get<size_t>(nodes[4].Target) == 1 &&
                nodes[4].DependsOn == std::vector<size_t>{3});
            VERIFY_ARE_EQUAL(size_t{1}, plan.Orphans.size());
            VERIFY_IS_TRUE(plan.Orphans[0] == observed.Containers.back().Key);
            if (scope == ComposePlanScope::CreateStart)
            {
                VERIFY_IS_TRUE(nodes[5].Operation == Op::StartContainer && std::get<size_t>(nodes[5].Target) == 0);
                VERIFY_IS_TRUE(
                    nodes[6].Operation == Op::StartContainer && std::get<size_t>(nodes[6].Target) == 1 &&
                    nodes[6].DependsOn == std::vector<size_t>{4});
                VERIFY_IS_TRUE(nodes[7].Operation == Op::StartContainer && std::get<std::string>(nodes[7].Target) == "id-worker");
            }
        }
    }

    TEST_METHOD(CompatibleHashStillChecksImageAndAttachments)
    {
        auto web = Service("web");
        web.Volumes.push_back({.Name = "data", .ContainerPath = "/data"});
        const ComposeSpec project{.Containers = {web}, .ProjectName = "demo"};
        auto observed = Snapshot();
        observed.Volumes.push_back({.Name = "data", .Ownership = ComposeVolumeOwnership::Unmanaged, .Referenced = true});
        observed.Volumes.front().State.emplace().Name = "data";
        observed.Containers.push_back(Container(web, "running"));
        auto& state = observed.Containers.front().State;
        state.Mounts.push_back({.Type = "volume", .Name = "data"});
        const auto run = [&] { return ComposePlanner::Build(ComposePlanScope::CreateStart, project, c_images, observed); };
        VERIFY_IS_TRUE(run().Nodes.empty());
        const auto verifyReplacement = [&] {
            const auto plan = run();
            VERIFY_ARE_EQUAL(size_t{5}, plan.Nodes.size());
            VERIFY_IS_TRUE(plan.Nodes[0].Operation == Op::CreateContainer && plan.Nodes[3].Operation == Op::RenameContainer);
        };
        // The service hash stays fixed: a changed image ID, stale network ID, or missing named volume each triggers recreation.
        state.Image = "old";
        verifyReplacement();
        state.Image = "image-id";
        state.NetworkSettings.Networks["demo_default"].NetworkID = "old-network";
        verifyReplacement();
        state.NetworkSettings.Networks["demo_default"].NetworkID = "network-id";
        state.Mounts.clear();
        verifyReplacement();
        state.Mounts.push_back({.Type = "volume", .Name = "data"});
        observed.Volumes.front().Ownership = ComposeVolumeOwnership::Missing;
        observed.Volumes.front().State.reset();
        VERIFY_ARE_EQUAL(WSLC_E_VOLUME_NOT_FOUND, wil::ResultFromException([&] { run(); }));
        observed.Containers.clear();
        VERIFY_ARE_EQUAL(WSLC_E_VOLUME_NOT_FOUND, wil::ResultFromException([&] { run(); }));
    }

    TEST_METHOD(DisconnectedContainerReplacedAfterDefaultNetworkDeletion)
    {
        const ComposeSpec project{.Containers = {Service("web")}, .ProjectName = "demo"};
        auto observed = Snapshot();
        observed.Networks.clear();
        observed.Containers.push_back(Container(project.Containers.front(), "running"));
        observed.Containers.front().State.NetworkSettings.Networks.clear();

        const auto plan = ComposePlanner::Build(ComposePlanScope::CreateStart, project, c_images, observed);
        VERIFY_ARE_EQUAL(size_t{6}, plan.Nodes.size());
        VERIFY_IS_TRUE(plan.Nodes[0].Operation == Op::CreateNetwork);
        VERIFY_IS_TRUE(plan.Nodes[1].Operation == Op::CreateContainer && plan.Nodes[1].DependsOn == std::vector<size_t>{0});
        VERIFY_IS_TRUE(plan.Nodes[5].Operation == Op::StartContainer && std::get<size_t>(plan.Nodes[5].Target) == 1);
    }

    TEST_METHOD(InterruptedReplacementReusesMatchingReplicaById)
    {
        const auto web = Service("web");
        const ComposeSpec project{.Containers = {web}, .ProjectName = "demo"};
        auto observed = Snapshot();
        observed.Containers.push_back(Container(web, "created"));
        auto& state = observed.Containers.front().State;
        state.Name = "/0123456789ab_" + web.Name;
        const auto plan = ComposePlanner::Build(ComposePlanScope::CreateStart, project, c_images, observed);
        VERIFY_ARE_EQUAL(size_t{1}, plan.Nodes.size());
        VERIFY_IS_TRUE(plan.Nodes[0].Operation == Op::StartContainer && std::get<std::string>(plan.Nodes[0].Target) == state.Id);
    }

    TEST_METHOD(InterruptedPairSelectsMatchingThenNewestReplica)
    {
        const auto web = Service("web");
        const ComposeSpec project{.Containers = {web}, .ProjectName = "demo"};
        auto observed = Snapshot();
        auto original = Container(web, "running");
        auto replacement = Container(web, "created");
        replacement.State.Id = "new";
        replacement.State.Name = "/" + original.State.Id + "_" + web.Name;
        replacement.State.Config.Labels.emplace()[compose::label::c_replaces] = original.State.Id;
        replacement.Created = original.Created + 1;
        const auto build = [&] {
            observed.Containers = {replacement, original};
            return ComposePlanner::Build(ComposePlanScope::CreateStart, project, c_images, observed);
        };
        replacement.DeclaredConfigurationHash.reset();
        auto plan = build();
        VERIFY_ARE_EQUAL(size_t{2}, plan.Nodes.size());
        VERIFY_IS_TRUE(plan.Nodes[1].Operation == Op::RemoveContainer && std::get<std::string>(plan.Nodes[1].Target) == "new");

        original.DeclaredConfigurationHash.reset();
        plan = build();
        VERIFY_ARE_EQUAL(size_t{7}, plan.Nodes.size());
        VERIFY_ARE_EQUAL(original.State.Id, std::get<std::string>(plan.Nodes[1].Target));
        VERIFY_IS_TRUE(plan.Nodes[2].Operation == Op::CreateContainer && plan.Nodes[2].Name == "new_" + web.Name);

        replacement.DeclaredConfigurationHash = ComposePlanner::ServiceHash(web);
        plan = build();
        VERIFY_ARE_EQUAL(size_t{3}, plan.Nodes.size());
        VERIFY_IS_TRUE(plan.Nodes[2].Operation == Op::StartContainer && std::get<std::string>(plan.Nodes[2].Target) == "new");
    }

    TEST_METHOD(ReplacementPreservesMaximumLengthFinalName)
    {
        auto web = Service("web");
        web.Name.assign(WSLC_MAX_CONTAINER_NAME_LENGTH, 'w');
        web.HasExplicitName = true;
        const ComposeSpec project{.Containers = {web}, .ProjectName = "demo"};
        auto observed = Snapshot();
        observed.Containers.push_back(Container(web, "running"));
        observed.Containers.front().State.Id = "0123456789abcdef";
        observed.Containers.front().DeclaredConfigurationHash.reset();

        const auto plan = ComposePlanner::Build(ComposePlanScope::Create, project, c_images, observed);
        VERIFY_ARE_EQUAL(size_t{4}, plan.Nodes.size());
        const std::string prefix = "0123456789ab_";
        VERIFY_ARE_EQUAL(prefix + web.Name.substr(0, WSLC_MAX_CONTAINER_NAME_LENGTH - prefix.size()), plan.Nodes[0].Name);
        VERIFY_IS_TRUE(plan.Nodes[3].Operation == Op::RenameContainer && plan.Nodes[3].Name == web.Name);
    }

    TEST_METHOD(MissingNetworkPrecedesCreationAndStartOnlyIgnoresDrift)
    {
        const auto web = Service("web");
        ComposeObservedState observed{.ProjectName = "demo"};
        const auto create = ComposePlanner::Build(ComposePlanScope::Create, {.Containers = {web}, .ProjectName = "demo"}, c_images, observed);
        VERIFY_ARE_EQUAL(size_t{2}, create.Nodes.size());
        VERIFY_IS_TRUE(create.Nodes[0].Operation == Op::CreateNetwork);
        VERIFY_IS_TRUE(create.Nodes[1].Operation == Op::CreateContainer && create.Nodes[1].DependsOn == std::vector<size_t>{0});

        observed.Scope = ComposeObservationScope::Containers;
        VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_NOT_FOUND), wil::ResultFromException([&] { ComposePlanner::Start(observed); }));
        observed.Containers = {Container(web, "exited"), Container(Service("worker"), "running")};
        // Compose start uses the existing container ID even when its configuration hash is missing.
        observed.Containers[0].DeclaredConfigurationHash.reset();
        const auto start = ComposePlanner::Start(observed);
        VERIFY_ARE_EQUAL(size_t{1}, start.Nodes.size());
        VERIFY_IS_TRUE(start.Nodes[0].Operation == Op::StartContainer && std::get<std::string>(start.Nodes[0].Target) == "id-web");
    }
};

} // namespace WSLCComposePlanner
