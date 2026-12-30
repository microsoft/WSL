/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    ImageTasks.cpp

Abstract:

    Implementation of image command related execution logic.

--*/
#include "precomp.h"
#include "Argument.h"
#include "ArgumentConvertedTypes.h"
#include "BuildImageCallback.h"
#include "CLIExecutionContext.h"
#include "CommonTasks.h"
#include "ContainerService.h"
#include "ImageModel.h"
#include "ImageService.h"
#include "ImageTasks.h"
#include "ImageProgressCallback.h"
#include "TableData.h"
#include "Task.h"
#include <format>
#include <unordered_map>
#include <wslutil.h>

using namespace wsl::shared;
using namespace wsl::windows::common;
using namespace wsl::windows::common::string;
using namespace wsl::windows::common::timestamp;
using namespace wsl::windows::common::wslutil;
using namespace wsl::windows::wslc::execution;
using namespace wsl::windows::wslc::models;
using namespace wsl::windows::wslc::services;

namespace wsl::windows::wslc::task {

using namespace wsl::windows::wslc::cli;
using namespace wsl::windows::cli::table;

namespace {

    const RegistryAuthFile* GetAuthFile(CLIExecutionContext& context)
    {
        return context.Args.Contains(ArgType::AuthFile) ? &context.Args.GetValue<ArgType::AuthFile>() : nullptr;
    }

    class DECLSPEC_UUID("91EF98A7-99A8-41C2-893C-43CDFB7DB69F") WSLCImageLoadCallback
        : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IImageLoadCallback, IFastRundown>
    {
    public:
        explicit WSLCImageLoadCallback(Terminal& terminal) : m_terminal(terminal)
        {
        }

        HRESULT OnImageLoaded(LPCSTR Reference, EnumReferenceFormat Format) override
        try
        {
            if (Format == EnumReferenceFormatDigest)
            {
                m_terminal.Output(L"{}\n", Localization::WSLCCLI_ImageLoadedId(Reference));
            }
            else if (Format == EnumReferenceFormatTag)
            {
                m_terminal.Output(L"{}\n", Localization::WSLCCLI_ImageLoaded(Reference));
            }
            else
            {
                THROW_HR_MSG(E_UNEXPECTED, "Unexpected reference type: %d, '%hs'", Format, Reference);
            }

            return S_OK;
        }
        CATCH_RETURN();

    private:
        Terminal& m_terminal;
    };

    // Placeholder for values that are unavailable. wslc does not track layer sharing.
    constexpr std::string_view c_imageNotAvailable = "N/A";

    // Builds the representation of an image, shared by the table and json output so the two cannot
    // drift. Every value is emitted as a string, "<none>" is used for missing repository/tag data,
    // and the id is truncated unless --no-trunc is passed, in which case it keeps the algorithm prefix.
    // CreatedSince is the only field that varies with the format: docker renders it in invariant
    // English, so json keeps that while the table is localized.
    ImageOutputInformation ToImageOutput(const ImageInformation& image, bool truncate, FormatType format)
    {
        ImageOutputInformation entry;
        entry.Containers = image.Containers < 0 ? std::string{c_imageNotAvailable} : std::to_string(image.Containers);

        entry.CreatedAt = EpochToLocalDisplayTime(image.Created);
        entry.CreatedSince =
            WideToMultiByte(format == FormatType::Json ? FormatInvariantRelativeTime(image.Created) : FormatRelativeTime(image.Created));
        entry.Digest = image.Digest.empty() ? std::string{c_none} : image.Digest;
        entry.ID = truncate ? TruncateId(image.Id, true) : image.Id;
        entry.Repository = image.Repository.value_or(std::string{c_none});
        entry.SharedSize = c_imageNotAvailable;
        entry.Size = WideToMultiByte(FormatHumanReadableSize(static_cast<uint64_t>(std::max<int64_t>(image.Size, 0))));
        entry.Tag = image.Tag.value_or(std::string{c_none});
        entry.UniqueSize = c_imageNotAvailable;

        return entry;
    }

} // namespace

static bool TryInspectImage(Terminal& terminal, Session& session, const std::string& imageId, std::optional<wslc_schema::InspectImage>& inspectData)
{
    try
    {
        inspectData = ImageService::Inspect(session, imageId);
        return true;
    }
    catch (const wil::ResultException& ex)
    {
        if (ex.GetErrorCode() == WSLC_E_IMAGE_NOT_FOUND)
        {
            terminal.Error(L"{}\n", Localization::MessageWslcImageNotFound(imageId.c_str()));
            return false;
        }

        throw;
    }
}

void BuildImage(CLIExecutionContext& context)
{
    WI_ASSERT(context.Data.Contains(Data::Session));
    WI_ASSERT(context.Args.Contains(ArgType::Path));
    auto& session = context.Data.Get<Data::Session>();
    auto& contextPath = context.Args.GetValue<ArgType::Path>();

    auto tags = context.Args.GetAllValues<ArgType::Tag>();
    auto buildArgs = context.Args.GetAllValues<ArgType::BuildArg>();
    auto labels = context.Args.GetAllValues<ArgType::BuildLabel>();
    auto secrets = context.Args.GetAllValues<ArgType::Secret>();

    std::wstring dockerfilePath;
    if (context.Args.Contains(ArgType::File))
    {
        dockerfilePath = context.Args.GetValue<ArgType::File>();
    }

    std::wstring target;
    if (context.Args.Contains(ArgType::BuildTarget))
    {
        target = context.Args.GetValue<ArgType::BuildTarget>();
    }

    std::optional<services::BuildOutput> output;
    if (context.Args.Contains(ArgType::BuildOutput))
    {
        output = context.Args.GetValue<ArgType::BuildOutput>();
    }

    std::optional<std::wstring> iidFilePath;
    if (context.Args.Contains(ArgType::IidFile))
    {
        iidFilePath = context.Args.GetValue<ArgType::IidFile>();
    }

    WSLCBuildImageFlags flags = WSLCBuildImageFlagsNone;
    WI_SetFlagIf(flags, WSLCBuildImageFlagsVerbose, context.Args.GetValue<ArgType::Verbose>());
    WI_SetFlagIf(flags, WSLCBuildImageFlagsNoCache, context.Args.GetValue<ArgType::NoCache>());
    WI_SetFlagIf(flags, WSLCBuildImageFlagsPull, context.Args.GetValue<ArgType::BuildPull>());

    auto progressMode = context.Args.GetValue<ArgType::Progress>(ProgressMode::Auto);

    // Resolve Auto based on whether progress output (stderr) is an interactive VT console.
    if (progressMode == ProgressMode::Auto)
    {
        progressMode = context.Terminal.IsVTEnabled(Terminal::Level::Info) ? ProgressMode::Tty : ProgressMode::Plain;
    }

    auto cancelEvent = context.CreateCancelEvent();
    BuildImageCallback callback(context.Terminal, cancelEvent, context.Args.GetValue<ArgType::Verbose>(), progressMode);
    services::ImageService::Build(
        session, contextPath, tags, buildArgs, labels, secrets, dockerfilePath, target, output, iidFilePath, flags, &callback, cancelEvent, GetAuthFile(context));
}

void GetImages(CLIExecutionContext& context)
{
    WI_ASSERT(context.Data.Contains(Data::Session));
    auto& session = context.Data.Get<Data::Session>();

    // Filter values are parsed and cached during argument validation.
    auto filters = context.Args.GetAllValues<ArgType::Filter>();

    // The container count is only reported by json output, and gathering it costs an extra query in
    // the service, so it is only requested when it will be shown.
    const bool containerCounts =
        context.Args.GetValue<ArgType::Format>(FormatType::Table) == FormatType::Json && !context.Args.GetValue<ArgType::Quiet>();

    auto images = ImageService::List(
        session, filters, containerCounts, context.Args.GetValue<ArgType::All>(), context.Args.GetValue<ArgType::Digests>());
    context.Data.Add<Data::Images>(std::move(images));
}

void FormatImageOutput(CLIExecutionContext& context)
{
    WI_ASSERT(context.Data.Contains(Data::Images));
    auto& images = context.Data.Get<Data::Images>();

    const auto format = context.Args.GetValue<ArgType::Format>(FormatType::Table);
    const bool trunc = !context.Args.GetValue<ArgType::NoTrunc>();

    if (context.Args.GetValue<ArgType::Quiet>())
    {
        wsl::windows::cli::table::TableData table{Localization::WSLCCLI_TableHeaderImageId()};
        table.ShowHeader = false;
        table.Reserve(images.size());

        for (const auto& image : images)
        {
            table.AddRow({MultiByteToWide(trunc ? TruncateId(image.Id, true) : image.Id)});
        }

        context.Data.Add<Data::Table>(std::move(table));
        return;
    }

    switch (format)
    {
    case FormatType::Json:
    {
        std::vector<std::wstring> json;
        json.reserve(images.size());

        for (const auto& image : images)
        {
            json.push_back(ToJsonW(ToImageOutput(image, trunc, format), c_jsonCompactIndent));
        }

        context.Data.Add<Data::Json>(std::move(json));
        break;
    }
    case FormatType::Table:
    {
        using enum ColumnOverflow;

        constexpr ColumnWidthConfig c_shrink{.Overflow = Shrink};

        // Only IMAGE ID uses fixed width; other columns shrink to fit the console.
        // When --no-trunc is passed, IMAGE ID also shows full length via TruncateId().
        constexpr ColumnWidthConfig c_imageId{.MinWidth = 12, .MaxWidth = 12, .Overflow = Shrink};

        const bool digests = context.Args.GetValue<ArgType::Digests>();

        wsl::windows::cli::table::TableData table;
        table.Truncate(trunc)
            .AddColumn(Localization::WSLCCLI_TableHeaderRepository(), c_shrink)
            .AddColumn(Localization::WSLCCLI_TableHeaderTag(), c_shrink)
            .AddColumnIf(digests, Localization::WSLCCLI_TableHeaderDigest(), c_shrink)
            .AddColumn(Localization::WSLCCLI_TableHeaderImageId(), c_imageId)
            .AddColumn(Localization::WSLCCLI_TableHeaderCreated(), c_shrink)
            .AddColumn(Localization::WSLCCLI_TableHeaderSize(), c_shrink);

        table.Reserve(images.size());

        for (const auto& image : images)
        {
            const auto entry = ToImageOutput(image, trunc, format);

            Row row;
            row.AddCell(MultiByteToWide(entry.Repository))
                .AddCell(MultiByteToWide(entry.Tag))
                .AddCellIf(digests, MultiByteToWide(entry.Digest))
                .AddCell(MultiByteToWide(entry.ID))
                .AddCell(MultiByteToWide(entry.CreatedSince))
                .AddCell(MultiByteToWide(entry.Size));

            table.AddRow(std::move(row));
        }

        context.Data.Add<Data::Table>(std::move(table));
        break;
    }
    default:
        THROW_HR(E_UNEXPECTED);
    }
}

void PullImage(CLIExecutionContext& context)
{
    WI_ASSERT(context.Data.Contains(Data::Session));
    WI_ASSERT(context.Args.Contains(ArgType::ImageId));
    auto& session = context.Data.Get<Data::Session>();
    const auto image = WideToMultiByte(context.Args.GetValue<ArgType::ImageId>());
    const bool quiet = context.Args.GetValue<ArgType::Quiet>();
    const bool allTags = context.Args.GetValue<ArgType::AllTags>();

    const auto reference = ImageReference::Parse(image);

    if (allTags && reference.Format != EnumReferenceFormatNone)
    {
        THROW_HR_WITH_USER_ERROR(E_INVALIDARG, Localization::WSLCCLI_AllTagsWithTagError());
    }

    // Match `docker pull`: for a name-only reference (no tag or digest) the tag defaults to "latest". Unless quiet,
    // the client reports this on stdout before contacting the registry.
    if (!quiet && !allTags && reference.Format == EnumReferenceFormatNone)
    {
        context.Terminal.Output(L"{}\n", Localization::WSLCCLI_PullUsingDefaultTag(L"latest"));
    }

    // Match `docker pull`: in quiet mode, suppress progress output by passing no progress callback. Warnings are
    // unaffected because the warning callback is built internally by ImageService::Pull from the Terminal.
    std::optional<ImageProgressCallback> callback;
    if (!quiet)
    {
        callback.emplace(context.Terminal, Terminal::Level::Output);
    }

    IProgressCallback* progress = callback ? &*callback : nullptr;
    services::ImageService::Pull(context.Terminal, session, image, progress, allTags, GetAuthFile(context));

    const auto resolved = allTags ? reference.Repository.GetCanonical() : reference.GetCanonical();
    context.Terminal.Output(L"{}\n", MultiByteToWide(resolved));
}

void PushImage(CLIExecutionContext& context)
{
    WI_ASSERT(context.Data.Contains(Data::Session));
    WI_ASSERT(context.Args.Contains(ArgType::ImageId));
    auto& session = context.Data.Get<Data::Session>();
    const auto image = WideToMultiByte(context.Args.GetValue<ArgType::ImageId>());
    const bool allTags = context.Args.GetValue<ArgType::AllTags>();
    const bool quiet = context.Args.GetValue<ArgType::Quiet>();

    const auto reference = ImageReference::Parse(image);

    if (allTags && reference.Format != EnumReferenceFormatNone)
    {
        THROW_HR_WITH_USER_ERROR(E_INVALIDARG, Localization::WSLCCLI_AllTagsWithTagError());
    }

    // For a name-only reference the tag defaults to "latest", reported on stdout before contacting the registry.
    // Quiet mode suppresses that notice, and an --all-tags push has no single tag to resolve.
    if (!quiet && !allTags && reference.Format == EnumReferenceFormatNone)
    {
        context.Terminal.Output(L"{}\n", Localization::WSLCCLI_PullUsingDefaultTag(L"latest"));
    }

    // In quiet mode, suppress progress output by passing no progress callback. Warnings are unaffected because the
    // warning callback is built internally by ImageService::Push from the Terminal.
    std::optional<ImageProgressCallback> callback;
    if (!quiet)
    {
        callback.emplace(context.Terminal, Terminal::Level::Output);
    }

    IProgressCallback* progress = callback ? &*callback : nullptr;
    services::ImageService::Push(context.Terminal, session, image, progress, allTags, GetAuthFile(context));

    if (quiet)
    {
        // An --all-tags push names a repository, so the reference printed carries no tag.
        context.Terminal.Output(L"{}\n", MultiByteToWide(allTags ? reference.Repository.GetCanonical() : reference.GetCanonical()));
    }
}

void DeleteImage(CLIExecutionContext& context)
{
    WI_ASSERT(context.Data.Contains(Data::Session));
    auto& session = context.Data.Get<Data::Session>();
    auto imageIds = context.Args.GetAllValues<ArgType::ImageId>();
    bool force = context.Args.GetValue<ArgType::ImageForce>();
    bool noPrune = context.Args.GetValue<ArgType::NoPrune>();
    for (const auto& id : imageIds)
    {
        const auto deleted = services::ImageService::Delete(session, WideToMultiByte(id), force, noPrune);
        for (const auto& entry : deleted)
        {
            context.Terminal.Output(
                L"{}\n",
                entry.Deleted ? Localization::WSLCCLI_ImageDeleteDeleted(entry.Image)
                              : Localization::WSLCCLI_ImageDeleteUntagged(entry.Image));
        }
    }
}

void LoadImage(CLIExecutionContext& context)
{
    WI_ASSERT(context.Data.Contains(Data::Session));
    auto& session = context.Data.Get<Data::Session>();

    if (context.Args.Contains(ArgType::Input))
    {
        auto& input = context.Args.GetValue<ArgType::Input>();
        auto callback = wil::MakeOrThrow<WSLCImageLoadCallback>(context.Terminal);
        services::ImageService::Load(context.Terminal, session, input, callback.Get());
        return;
    }

    // TODO Read from stdin if no input argument is provided.
    THROW_HR_WITH_USER_ERROR(E_INVALIDARG, Localization::WSLCCLI_ImageLoadNoInputError());
}

void ImportImage(CLIExecutionContext& context)
{
    WI_ASSERT(context.Data.Contains(Data::Session));
    WI_ASSERT(context.Args.Contains(ArgType::ImportFile));
    auto& session = context.Data.Get<Data::Session>();

    std::string imageName;
    if (context.Args.Contains(ArgType::ImageId))
    {
        imageName = WideToMultiByte(context.Args.GetValue<ArgType::ImageId>());
    }

    auto& input = context.Args.GetValue<ArgType::ImportFile>();
    auto imageId = services::ImageService::Import(context.Terminal, session, input, imageName);
    if (!imageId.empty())
    {
        bool trunc = !context.Args.GetValue<ArgType::NoTrunc>();
        context.Terminal.Output(L"{}\n", MultiByteToWide(TruncateId(imageId, trunc)));
    }
}

void InspectImages(CLIExecutionContext& context)
{
    WI_ASSERT(context.Data.Contains(Data::Session));
    WI_ASSERT(context.Args.Contains(ArgType::ImageId));
    auto& session = context.Data.Get<Data::Session>();
    auto imageIds = context.Args.GetAllValues<ArgType::ImageId>();

    std::vector<wsl::windows::common::wslc_schema::InspectImage> result;
    for (const auto& id : imageIds)
    {
        std::optional<wslc_schema::InspectImage> inspectData;
        if (TryInspectImage(context.Terminal, session, WideToMultiByte(id), inspectData))
        {
            result.push_back(*inspectData);
        }
        else
        {
            context.ExitCode = 1;
        }
    }

    auto json = ToJson(result, context.Args.GetValue<ArgType::InspectFormat>(c_jsonPrettyPrintIndent));
    context.Terminal.Output(L"{}\n", MultiByteToWide(json));
}

void SaveImage(CLIExecutionContext& context)
{
    WI_ASSERT(context.Data.Contains(Data::Session));
    WI_ASSERT(context.Args.Contains(ArgType::ImageId));
    auto& session = context.Data.Get<Data::Session>();
    auto imageIds = context.Args.GetAllValues<ArgType::ImageId>();

    std::vector<std::string> images;
    images.reserve(imageIds.size());
    for (const auto& id : imageIds)
    {
        images.push_back(WideToMultiByte(id));
    }

    if (context.Args.Contains(ArgType::Output))
    {
        auto& output = context.Args.GetValue<ArgType::Output>();
        services::ImageService::Save(session, images, output, context.CreateCancelEvent());
    }
    else
    {
        auto stdoutHandle = GetStdHandle(STD_OUTPUT_HANDLE);
        if (wsl::windows::common::wslutil::IsConsoleHandle(stdoutHandle))
        {
            THROW_HR_WITH_USER_ERROR(E_INVALIDARG, Localization::WSLCCLI_ImageSaveStdoutIsTerminalError());
        }

        services::ImageService::Save(session, images, stdoutHandle, context.CreateCancelEvent());
    }
}

void TagImage(CLIExecutionContext& context)
{
    WI_ASSERT(context.Data.Contains(Data::Session));
    auto& session = context.Data.Get<Data::Session>();
    auto& source = context.Args.GetValue<ArgType::Source>();
    auto& target = context.Args.GetValue<ArgType::Target>();
    services::ImageService::Tag(session, WideToMultiByte(source), WideToMultiByte(target));
}

void PruneImages(CLIExecutionContext& context)
{
    context.Data.Add<Data::ConfirmWarning>(
        context.Args.GetValue<ArgType::All>() ? Localization::WSLCCLI_ImagePruneAllConfirm() : Localization::WSLCCLI_ImagePruneConfirm());
    context.Data.Add<Data::ConfirmMessage>(Localization::WSLCCLI_PruneConfirmPrompt());
    ConfirmAction(context);

    WI_ASSERT(context.Data.Contains(Data::Session));
    auto& session = context.Data.Get<Data::Session>();

    bool all = context.Args.GetValue<ArgType::All>();

    // Filter values are parsed and cached during argument validation.
    auto filters = context.Args.GetAllValues<ArgType::Filter>();

    auto result = ImageService::Prune(session, all, filters);

    if (!result.UntaggedImages.empty() || !result.DeletedImages.empty())
    {
        context.Terminal.Output(L"{}\n", Localization::WSLCCLI_ImagePruneDeletedHeader());

        for (const auto& image : result.UntaggedImages)
        {
            context.Terminal.Output(L"{}\n", Localization::WSLCCLI_ImagePruneUntagged(image));
        }

        for (const auto& image : result.DeletedImages)
        {
            context.Terminal.Output(L"{}\n", Localization::WSLCCLI_ImagePruneDeleted(image));
        }

        context.Terminal.Output(L"\n");
    }

    context.Terminal.Output(
        L"{}\n", Localization::WSLCCLI_ImagePruneSpaceReclaimedBytes(FormatHumanReadableSize(result.SpaceReclaimed, c_reclaimedSpacePrecision)));
}
} // namespace wsl::windows::wslc::task
