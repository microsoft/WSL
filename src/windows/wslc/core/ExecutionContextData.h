/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ExecutionContextData.h

Abstract:

    Header file for defining execution context data mappings.

--*/
#pragma once
#include "EnumVariantMap.h"
#include "ComposeModel.h"
#include "ContainerModel.h"
#include "ImageModel.h"
#include "NetworkModel.h"
#include "SessionModel.h"
#include "TableData.h"
#include "wslc.h"
#include <wslc_schema.h>

#include <string>

#define DEFINE_DATA_MAPPING(_typeName_, _valueType_) \
    template <> \
    struct DataMapping<Data::_typeName_> \
    { \
        using value_t = _valueType_; \
    };

namespace wsl::windows::wslc::execution {
// Names a piece of data stored in the context by a task step.
// Must start at 0 to enable direct access to variant in Context.
// Max must be last and unused.
enum class Data : size_t
{
    Session,
    ComposeProjects,
    Containers,
    ContainerOptions,
    Images,
    Volumes,
    Networks,
    NetworkEndpointOptions,
    ConfirmWarning,
    ConfirmMessage,
    Table,
    Json,
    ComposeProject,

    Max
};

namespace details {
    template <Data D>
    struct DataMapping
    {
    };

    DEFINE_DATA_MAPPING(Session, wsl::windows::wslc::models::Session);
    DEFINE_DATA_MAPPING(ComposeProjects, std::vector<wsl::windows::wslc::models::ComposeProjectInformation>);
    DEFINE_DATA_MAPPING(Containers, std::vector<wsl::windows::wslc::models::ContainerInformation>);
    DEFINE_DATA_MAPPING(ContainerOptions, wsl::windows::wslc::models::ContainerOptions);
    DEFINE_DATA_MAPPING(Images, std::vector<wsl::windows::wslc::models::ImageInformation>);
    DEFINE_DATA_MAPPING(Volumes, std::vector<wsl::windows::common::wslc_schema::VolumeListEntry>);
    DEFINE_DATA_MAPPING(Networks, std::vector<wsl::windows::common::wslc_schema::NetworkListEntry>);
    DEFINE_DATA_MAPPING(NetworkEndpointOptions, wsl::windows::wslc::models::NetworkEndpointOptions);
    DEFINE_DATA_MAPPING(ConfirmWarning, std::wstring);
    DEFINE_DATA_MAPPING(ConfirmMessage, std::wstring);
    DEFINE_DATA_MAPPING(Table, wsl::windows::cli::table::TableData);
    DEFINE_DATA_MAPPING(Json, std::vector<std::wstring>);
    DEFINE_DATA_MAPPING(ComposeProject, wsl::windows::wslc::models::ComposeProject);
} // namespace details

struct DataMap : wsl::windows::wslc::EnumBasedVariantMap<Data, wsl::windows::wslc::execution::details::DataMapping>
{
};
} // namespace wsl::windows::wslc::execution
