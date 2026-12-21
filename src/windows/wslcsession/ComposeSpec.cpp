/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ComposeSpec.cpp

Abstract:

    Parses compose YAML files.

--*/

#include "precomp.h"
#include "ComposeSpec.h"
#include <yaml-cpp/yaml.h>
#include <charconv>
#include <cmath>
#include <regex>

using wsl::shared::Localization;

namespace wsl::windows::service::wslc {

namespace {

    [[noreturn]] void ThrowInvalidComposeFile(std::wstring_view message)
    {
        THROW_HR_WITH_USER_ERROR(E_INVALIDARG, message);
    }

    enum class ComposeMergeMode
    {
        Merge,
        Override,
        Reset,
    };

    ComposeMergeMode GetMergeMode(const YAML::Node& node)
    {
        const auto& tag = node.Tag();
        if (tag == "!reset")
        {
            return ComposeMergeMode::Reset;
        }

        if (tag == "!override")
        {
            return ComposeMergeMode::Override;
        }

        return ComposeMergeMode::Merge;
    }

    bool IsDigit(char value)
    {
        return value >= '0' && value <= '9';
    }

    // Each '_' must sit between two digits.
    bool HasValidDigitSeparators(std::string_view value)
    {
        for (size_t i = 0; i < value.size(); ++i)
        {
            if (value[i] == '_' && (i == 0 || i + 1 == value.size() || !IsDigit(value[i - 1]) || !IsDigit(value[i + 1])))
            {
                return false;
            }
        }

        return true;
    }

    // Integer literal with an optional sign and 0x, 0o, 0b, or leading-0 octal prefix that fits in [-2^63, 2^64).
    bool IsInteger(std::string_view value)
    {
        bool negative = false;
        if (!value.empty() && (value.front() == '+' || value.front() == '-'))
        {
            negative = value.front() == '-';
            value.remove_prefix(1);
        }

        int base = 10;
        if (value.size() >= 3 && value[0] == '0')
        {
            switch (value[1])
            {
            case 'x':
            case 'X':
                base = 16;
                break;
            case 'o':
            case 'O':
                base = 8;
                break;
            case 'b':
            case 'B':
                base = 2;
                break;
            }
        }

        if (base != 10)
        {
            value.remove_prefix(2);
        }
        else if (value.starts_with('0'))
        {
            base = 8;
        }

        uint64_t magnitude{};
        const auto end = value.data() + value.size();
        const auto [next, error] = std::from_chars(value.data(), end, magnitude, base);
        if (error != std::errc{} || next != end)
        {
            return false;
        }

        return !negative || magnitude <= (uint64_t{1} << 63);
    }

    // Overflowing floats resolve to strings; underflowing floats are still floats.
    bool IsFloat(const std::string& value, const std::regex& syntax)
    {
        return std::regex_match(value, syntax) && !std::isinf(std::strtod(value.c_str(), nullptr));
    }

    // Plain scalars that the Compose reference parser (go-yaml v3) resolves to null, boolean, integer, or float.
    bool IsNonStringPlainScalar(std::string_view value)
    {
        static constexpr std::array<std::string_view, 22> c_reserved{
            "~",    "null", "Null", "NULL", "true", "True",  "TRUE",  "false", "False", "FALSE", ".nan",
            ".NaN", ".NAN", ".inf", ".Inf", ".INF", "+.inf", "+.Inf", "+.INF", "-.inf", "-.Inf", "-.INF"};

        if (value.empty() || std::ranges::find(c_reserved, value) != c_reserved.end())
        {
            return true;
        }

        const auto first = value.front();
        if (first == '.')
        {
            if (!HasValidDigitSeparators(value))
            {
                return false;
            }

            static const std::regex c_fraction{R"(\.[0-9]+([eE][-+]?[0-9]+)?)"};
            std::string fraction{value};
            std::erase(fraction, '_');
            return IsFloat(fraction, c_fraction);
        }

        if (first != '+' && first != '-' && !IsDigit(first))
        {
            return false;
        }

        // Separators are discarded without placement checks when the scalar starts with a sign or digit.
        static const std::regex c_float{R"([-+]?(\.[0-9]+|[0-9]+(\.[0-9]*)?)([eE][-+]?[0-9]+)?)"};
        std::string number{value};
        std::erase(number, '_');
        return IsInteger(number) || IsFloat(number, c_float);
    }

    // True for quoted, block, or !!str-tagged scalars, and for plain scalars that do not resolve to another type.
    bool IsStringScalar(const YAML::Node& node)
    {
        if (!node.IsScalar())
        {
            return false;
        }

        const auto& tag = node.Tag();
        if (tag == "!" || tag == "tag:yaml.org,2002:str")
        {
            return true;
        }

        return tag == "?" && !IsNonStringPlainScalar(node.Scalar());
    }

    std::vector<std::string> ParseComposeStringList(
        const std::filesystem::path& path, const std::string& serviceName, const YAML::Node& node, std::string_view property)
    {
        if (!node)
        {
            return {};
        }

        if (node.IsScalar())
        {
            return {node.as<std::string>()};
        }

        if (!node.IsSequence())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeStringOrListExpected(path.wstring(), std::string{property}, serviceName));
        }

        std::vector<std::string> result;
        result.reserve(node.size());
        for (const auto& value : node)
        {
            if (!value.IsScalar())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeStringListExpected(path.wstring(), std::string{property}, serviceName));
            }

            result.emplace_back(value.as<std::string>());
        }

        return result;
    }

    // Entries without a value take the variable's value when it is set, and otherwise stay bare so the variable is unset.
    std::string ResolveEnvironmentEntry(std::string entry, const ComposeVariables& variables)
    {
        if (entry.find('=') != std::string::npos)
        {
            return entry;
        }

        auto value = variables.Find(entry);
        if (!value.has_value())
        {
            return entry;
        }

        return std::format("{}={}", entry, *value);
    }

    std::vector<std::string> ParseComposeEnvironment(
        const std::filesystem::path& path, const std::string& serviceName, const YAML::Node& node, const ComposeVariables& variables)
    {
        if (!node)
        {
            return {};
        }

        if (node.IsSequence())
        {
            auto result = ParseComposeStringList(path, serviceName, node, "environment");
            for (auto& entry : result)
            {
                entry = ResolveEnvironmentEntry(std::move(entry), variables);
            }

            return result;
        }

        if (!node.IsMap())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeEnvironmentMapOrListExpected(path.wstring(), serviceName));
        }

        std::vector<std::string> result;
        result.reserve(node.size());
        for (const auto& entry : node)
        {
            if (!entry.first.IsScalar())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeEnvironmentScalarsExpected(path.wstring(), serviceName));
            }

            // ApplyEnvironment removes variables tagged !reset.
            if (GetMergeMode(entry.second) == ComposeMergeMode::Reset)
            {
                continue;
            }

            if (!entry.second.IsScalar() && !entry.second.IsNull())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeEnvironmentScalarsExpected(path.wstring(), serviceName));
            }

            auto name = entry.first.as<std::string>();
            if (entry.second.IsNull())
            {
                result.emplace_back(ResolveEnvironmentEntry(std::move(name), variables));
                continue;
            }

            result.emplace_back(std::format("{}={}", name, entry.second.as<std::string>()));
        }

        return result;
    }

    ComposeContainerDefinition::Volume ParseComposeVolume(
        const std::filesystem::path& path, const std::filesystem::path& baseDirectory, const std::string& serviceName, const YAML::Node& node)
    {
        if (!node.IsScalar())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeVolumeShortSyntaxExpected(path.wstring(), serviceName));
        }

        auto value = node.as<std::string>();
        bool readOnly = false;
        if (value.ends_with(":ro") || value.ends_with(":rw"))
        {
            readOnly = value.ends_with(":ro");
            value.resize(value.size() - 3);
        }

        // The final colon separates the Linux destination; Windows source paths can contain a drive colon.
        const auto separator = value.rfind(':');
        if (separator == std::string::npos || separator == 0 || separator + 1 == value.size())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeVolumeFormatInvalid(path.wstring(), value, serviceName));
        }

        auto source = value.substr(0, separator);
        auto destination = value.substr(separator + 1);
        if (!destination.starts_with('/'))
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeVolumeDestinationInvalid(path.wstring(), destination, serviceName));
        }

        const std::filesystem::path sourcePath = wsl::shared::string::MultiByteToWide(source);
        const bool bindMount = sourcePath.is_absolute() || source.starts_with('.') || source.find('/') != std::string::npos ||
                               source.find('\\') != std::string::npos;
        if (!bindMount)
        {
            return {
                .Name = std::move(source),
                .ContainerPath = std::move(destination),
                .ReadOnly = readOnly,
            };
        }

        const auto resolvedPath = sourcePath.is_absolute() ? sourcePath : std::filesystem::absolute(baseDirectory / sourcePath);
        return {
            .HostPath = resolvedPath.lexically_normal().wstring(),
            .ContainerPath = std::move(destination),
            .ReadOnly = readOnly,
        };
    }

    ComposeContainerDefinition::Port ParseComposePort(const std::filesystem::path& path, const std::string& serviceName, const YAML::Node& node)
    {
        if (!node.IsScalar())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposePortsShortSyntaxExpected(path.wstring(), serviceName));
        }

        const auto value = node.as<std::string>();
        const auto separator = value.find(':');
        if (separator == std::string::npos || separator == 0 || separator + 1 == value.size() || separator != value.rfind(':'))
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposePortFormatInvalid(path.wstring(), value, serviceName));
        }

        const auto parsePort = [&](std::string_view text, bool allowZero) {
            uint16_t port{};
            const auto result = std::from_chars(text.data(), text.data() + text.size(), port);
            if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || (!allowZero && port == 0))
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposePortNumberInvalid(path.wstring(), value, serviceName));
            }

            return port;
        };

        return {
            .HostPort = parsePort(std::string_view{value}.substr(0, separator), true),
            .ContainerPort = parsePort(std::string_view{value}.substr(separator + 1), false),
        };
    }

    // A service accumulated across documents. ImageSourcePath identifies the document that last assigned the image,
    // or the document that defined the service if none did, so a missing image is reported against it.
    struct ComposeServiceState
    {
        std::filesystem::path ImageSourcePath;
        ComposeContainerDefinition Definition;
    };

    constexpr std::array<std::string_view, 7> c_supportedServiceProperties{
        "container_name", "image", "environment", "working_dir", "command", "volumes", "ports"};

    std::string_view EnvironmentKey(std::string_view entry)
    {
        return entry.substr(0, entry.find('='));
    }

    std::pair<uint16_t, uint16_t> PortKey(const ComposeContainerDefinition::Port& port)
    {
        return {port.HostPort, port.ContainerPort};
    }

    std::vector<ComposeContainerDefinition::Volume> ParseComposeVolumes(
        const std::filesystem::path& path, const std::filesystem::path& baseDirectory, const std::string& serviceName, const YAML::Node& node)
    {
        if (!node.IsSequence())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeVolumesListExpected(path.wstring(), serviceName));
        }

        std::vector<ComposeContainerDefinition::Volume> result;
        result.reserve(node.size());
        for (const auto& volume : node)
        {
            result.emplace_back(ParseComposeVolume(path, baseDirectory, serviceName, volume));
        }

        return result;
    }

    std::vector<ComposeContainerDefinition::Port> ParseComposePorts(const std::filesystem::path& path, const std::string& serviceName, const YAML::Node& node)
    {
        if (!node.IsSequence())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposePortsListExpected(path.wstring(), serviceName));
        }

        std::vector<ComposeContainerDefinition::Port> result;
        result.reserve(node.size());
        for (const auto& port : node)
        {
            result.emplace_back(ParseComposePort(path, serviceName, port));
        }

        return result;
    }

    // Replaces the target value, or clears it when the node is tagged !reset. A null value keeps the current value.
    // Returns true if the target was assigned.
    template <typename T, typename TParse>
    bool ApplyValue(const YAML::Node& node, T& target, TParse&& parse)
    {
        if (!node)
        {
            return false;
        }

        if (GetMergeMode(node) == ComposeMergeMode::Reset)
        {
            target = T{};
            return true;
        }

        if (node.IsNull())
        {
            return false;
        }

        target = parse(node);
        return true;
    }

    // Adds parsed entries to the target list, replacing any existing entry with the same key.
    // A !override tag clears the list first; a !reset tag only clears it. A null value adds no entries.
    template <typename T, typename TParse, typename TKey>
    void ApplyList(const YAML::Node& node, std::vector<T>& target, TParse&& parse, TKey&& key)
    {
        if (!node)
        {
            return;
        }

        const auto mode = GetMergeMode(node);
        if (mode != ComposeMergeMode::Merge)
        {
            target.clear();
        }

        if (mode == ComposeMergeMode::Reset || node.IsNull())
        {
            return;
        }

        for (auto& entry : parse(node))
        {
            const auto existing = std::ranges::find(target, std::invoke(key, entry), key);
            if (existing != target.end())
            {
                *existing = std::move(entry);
                continue;
            }

            target.emplace_back(std::move(entry));
        }
    }

    // Merges environment entries by name and removes variables tagged !reset.
    void ApplyEnvironment(
        const std::filesystem::path& path,
        const std::string& serviceName,
        const YAML::Node& node,
        const ComposeVariables& variables,
        std::vector<std::string>& target)
    {
        ApplyList(
            node,
            target,
            [&](const YAML::Node& environment) { return ParseComposeEnvironment(path, serviceName, environment, variables); },
            [](const std::string& entry) { return EnvironmentKey(entry); });

        if (!node || !node.IsMap() || GetMergeMode(node) == ComposeMergeMode::Reset)
        {
            return;
        }

        for (const auto& entry : node)
        {
            if (GetMergeMode(entry.second) != ComposeMergeMode::Reset)
            {
                continue;
            }

            const auto name = entry.first.as<std::string>();
            std::erase_if(target, [&](const std::string& value) { return EnvironmentKey(value) == name; });
        }
    }

    void ApplyComposeService(
        const std::filesystem::path& path,
        const std::filesystem::path& baseDirectory,
        const std::string& serviceName,
        const YAML::Node& settings,
        const ComposeVariables& variables,
        ComposeServiceState& state)
    {
        auto& definition = state.Definition;
        for (const auto& setting : settings)
        {
            const auto key = setting.first.as<std::string>();
            if (std::ranges::find(c_supportedServiceProperties, key) == c_supportedServiceProperties.end())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposePropertyUnsupported(path.wstring(), key));
            }
        }

        ApplyValue(settings["container_name"], definition.Name, [&](const YAML::Node& node) {
            auto name = node.as<std::string>();
            if (name.empty())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeServiceNameEmpty(path.wstring(), serviceName));
            }

            return name;
        });

        const bool imageAssigned = ApplyValue(settings["image"], definition.Image, [&](const YAML::Node& node) {
            // An empty image is validated after merging, since a later document can still set the image or remove the service.
            if (!node.IsScalar())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeServiceImageRequired(path.wstring(), serviceName));
            }

            return node.as<std::string>();
        });

        if (imageAssigned)
        {
            state.ImageSourcePath = path;
        }

        ApplyValue(settings["working_dir"], definition.WorkingDirectory, [&](const YAML::Node& node) {
            if (!node.IsScalar() || !node.Scalar().starts_with('/'))
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeWorkingDirectoryInvalid(path.wstring(), serviceName));
            }

            return node.as<std::string>();
        });

        // A null command replaces the current one, restoring the image's default command.
        const auto command = settings["command"];
        if (command && command.IsNull())
        {
            definition.Command.clear();
        }

        ApplyValue(command, definition.Command, [&](const YAML::Node& node) {
            if (node.IsScalar())
            {
                // TODO: Implement proper parsing
                return shared::string::Split(node.as<std::string>(), ' ');
            }

            return ParseComposeStringList(path, serviceName, node, "command");
        });

        ApplyEnvironment(path, serviceName, settings["environment"], variables, definition.Environment);

        ApplyList(
            settings["volumes"],
            definition.Volumes,
            [&](const YAML::Node& node) { return ParseComposeVolumes(path, baseDirectory, serviceName, node); },
            &ComposeContainerDefinition::Volume::ContainerPath);

        ApplyList(
            settings["ports"], definition.Ports, [&](const YAML::Node& node) { return ParseComposePorts(path, serviceName, node); }, PortKey);
    }

    // Nodes visited during interpolation, bucketed by source position and compared by identity.
    using VisitedNodes = std::map<int, std::vector<YAML::Node>>;

    bool MarkVisited(VisitedNodes& visited, const YAML::Node& node)
    {
        auto& candidates = visited[node.Mark().pos];
        if (std::ranges::any_of(candidates, [&](const YAML::Node& candidate) { return candidate.is(node); }))
        {
            return false;
        }

        candidates.push_back(node);
        return true;
    }

    // Replaces variable references in every scalar value; keys and tags are left as written.
    // Aliases share storage with their anchor, so each node is interpolated once, which also stops recursion through cyclic aliases.
    void InterpolateNode(YAML::Node node, const ComposeVariables& variables, const std::filesystem::path& path, VisitedNodes& visited)
    {
        if (!MarkVisited(visited, node))
        {
            return;
        }

        switch (node.Type())
        {
        case YAML::NodeType::Scalar:
            if (node.Scalar().find('$') != std::string::npos)
            {
                node = variables.Interpolate(node.Scalar(), path);
            }
            break;
        case YAML::NodeType::Sequence:
            for (auto child : node)
            {
                InterpolateNode(child, variables, path, visited);
            }
            break;
        case YAML::NodeType::Map:
            for (auto entry : node)
            {
                InterpolateNode(entry.second, variables, path, visited);
            }
            break;
        default:
            break;
        }
    }

    void ParseComposeDocument(
        const ComposeSpecDocument& document,
        const YAML::Node& root,
        const ComposeVariables& variables,
        std::vector<ComposeServiceState>& services,
        std::string& declaredProjectName)
    {
        const auto& path = document.SourcePath;

        // A document without content, such as one containing only comments, does not change the project.
        if (root.IsNull())
        {
            return;
        }

        VisitedNodes visited;
        InterpolateNode(root, variables, path, visited);
        if (!root.IsMap())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeMapExpected(path.wstring()));
        }

        for (const auto& property : root)
        {
            if (!property.first.IsScalar())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposePropertyNameInvalid(path.wstring()));
            }

            const auto key = property.first.as<std::string>();
            if (key == "version")
            {
                if (!property.second.IsScalar())
                {
                    ThrowInvalidComposeFile(Localization::MessageWslcComposeVersionScalarExpected(path.wstring()));
                }

                // The version field is informational metadata.
                continue;
            }

            if (key == "name")
            {
                if (!IsStringScalar(property.second))
                {
                    ThrowInvalidComposeFile(Localization::MessageWslcComposeNameStringExpected(path.wstring()));
                }

                declaredProjectName = property.second.Scalar();
                continue;
            }

            if (key != "services")
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposePropertyUnsupported(path.wstring(), key));
            }
        }

        const auto servicesNode = root["services"];
        if (!servicesNode)
        {
            return;
        }

        const auto servicesMode = GetMergeMode(servicesNode);
        if (servicesMode != ComposeMergeMode::Merge)
        {
            services.clear();
        }

        if (servicesMode == ComposeMergeMode::Reset)
        {
            return;
        }

        // A null value keeps the inherited services.
        if (servicesNode.IsNull() && !services.empty())
        {
            return;
        }

        if (!servicesNode.IsMap())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeServicesMapExpected(path.wstring()));
        }

        for (const auto& service : servicesNode)
        {
            if (!service.first.IsScalar())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeServiceMapExpected(path.wstring()));
            }

            const auto serviceName = service.first.as<std::string>();
            const auto mode = GetMergeMode(service.second);
            auto existing = std::ranges::find_if(
                services, [&](const ComposeServiceState& state) { return state.Definition.ServiceName == serviceName; });

            if (mode != ComposeMergeMode::Merge && existing != services.end())
            {
                services.erase(existing);
                existing = services.end();
            }

            if (mode == ComposeMergeMode::Reset)
            {
                continue;
            }

            // A null value keeps the inherited service.
            if (service.second.IsNull() && existing != services.end())
            {
                continue;
            }

            if (!service.second.IsMap())
            {
                ThrowInvalidComposeFile(Localization::MessageWslcComposeServiceMapExpected(path.wstring()));
            }

            if (existing == services.end())
            {
                existing = services.insert(
                    services.end(), ComposeServiceState{.ImageSourcePath = path, .Definition = {.ServiceName = serviceName}});
            }

            ApplyComposeService(path, document.BaseDirectory, serviceName, service.second, variables, *existing);
        }
    }

} // namespace

ComposeSpec ComposeSpec::Parse(const std::vector<ComposeSpecDocument>& documents, const ComposeVariables& variables)
{
    THROW_HR_IF(E_INVALIDARG, documents.empty());

    // Documents merge in order: later documents override scalars, merge environment and volumes by key, and append ports.
    std::vector<ComposeServiceState> services;

    // A later document's top-level name replaces an earlier one.
    std::string declaredProjectName;

    // An empty project is reported against the document that removed the last service, or the first document if none was defined.
    std::filesystem::path emptyServicesSourcePath = documents.front().SourcePath;
    for (const auto& document : documents)
    {
        try
        {
            // YAML documents separated by '---' within one file merge in order, like separate files.
            for (const auto& root : YAML::LoadAll(document.Content))
            {
                const bool hadServices = !services.empty();
                ParseComposeDocument(document, root, variables, services, declaredProjectName);
                if (hadServices && services.empty())
                {
                    emptyServicesSourcePath = document.SourcePath;
                }
            }
        }
        catch (const YAML::Exception& exception)
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeFileInvalid(
                document.SourcePath.wstring(), wsl::shared::string::MultiByteToWide(exception.what())));
        }
    }

    if (services.empty())
    {
        ThrowInvalidComposeFile(Localization::MessageWslcComposeServicesMapExpected(emptyServicesSourcePath.wstring()));
    }

    ComposeSpec spec;
    spec.DeclaredProjectName = std::move(declaredProjectName);
    spec.Containers.reserve(services.size());
    for (auto& service : services)
    {
        if (service.Definition.Image.empty())
        {
            ThrowInvalidComposeFile(Localization::MessageWslcComposeServiceImageRequired(
                service.ImageSourcePath.wstring(), service.Definition.ServiceName));
        }

        spec.Containers.emplace_back(std::move(service.Definition));
    }

    return spec;
}

} // namespace wsl::windows::service::wslc
