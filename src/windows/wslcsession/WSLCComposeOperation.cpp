// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "WSLCComposeOperation.h"
#include "WSLCSession.h"

namespace wsl::windows::service::wslc {

WSLCComposeOperation::WSLCComposeOperation(
    WSLCSession& session, const WSLCComposeOperationRequest& request, IComposeProgressCallback* progressCallback, HANDLE cancelEvent) :
    m_session(session),
    m_request(CaptureRequest(request)),
    m_progressCallback(progressCallback),
    m_cancellation(session.m_sessionTerminatingEvent.get(), cancelEvent)
{
}

WSLCComposeOperation::Request WSLCComposeOperation::CaptureRequest(const WSLCComposeOperationRequest& request)
{
    switch (request.Action)
    {
    case WSLCComposeActionStop:
        THROW_HR_IF(E_INVALIDARG, request.ActionOptions.Type != WSLCComposeActionOptionsTypeStop);
        break;
    case WSLCComposeActionKill:
        THROW_HR_IF(E_INVALIDARG, request.ActionOptions.Type != WSLCComposeActionOptionsTypeKill);
        break;
    case WSLCComposeActionValidate:
    case WSLCComposeActionCreate:
    case WSLCComposeActionUp:
    case WSLCComposeActionStart:
    case WSLCComposeActionAttach:
    case WSLCComposeActionRemove:
        THROW_HR_IF(E_INVALIDARG, request.ActionOptions.Type != WSLCComposeActionOptionsTypeNone);
        break;
    default:
        THROW_HR(E_INVALIDARG);
    }

    struct Request result;
    result.Action = request.Action;
    result.ProjectType = request.Project.Type;
    result.ActionOptions = request.ActionOptions;

    switch (request.Project.Type)
    {
    case WSLCComposeProjectTypeDocuments:
    {
        THROW_HR_IF_NULL(E_POINTER, request.Project.Value.Documents);
        const auto& source = *request.Project.Value.Documents;
        THROW_HR_IF_NULL(E_POINTER, source.ProjectDirectory);
        THROW_HR_IF(E_INVALIDARG, source.DocumentCount == 0);
        THROW_HR_IF_NULL(E_POINTER, source.Documents);

        ComposeDocuments documents{
            .ProjectDirectory = source.ProjectDirectory,
        };
        if (source.ExplicitProjectName != nullptr)
        {
            documents.ExplicitProjectName = source.ExplicitProjectName;
        }

        documents.Documents.reserve(source.DocumentCount);
        for (ULONG index = 0; index < source.DocumentCount; ++index)
        {
            const auto& document = source.Documents[index];
            THROW_HR_IF_NULL(E_POINTER, document.SourcePath);
            THROW_HR_IF_NULL(E_POINTER, document.BaseDirectory);
            THROW_HR_IF(E_POINTER, document.ContentSize != 0 && document.Content == nullptr);

            ComposeDocument captured{
                .SourcePath = document.SourcePath,
                .BaseDirectory = document.BaseDirectory,
            };
            const auto* begin = reinterpret_cast<const std::byte*>(document.Content);
            captured.Content.assign(begin, begin + document.ContentSize);
            documents.Documents.emplace_back(std::move(captured));
        }

        THROW_HR_IF(E_POINTER, source.Environment.Count != 0 && source.Environment.Values == nullptr);
        documents.Environment.reserve(source.Environment.Count);
        for (ULONG index = 0; index < source.Environment.Count; ++index)
        {
            THROW_HR_IF_NULL(E_POINTER, source.Environment.Values[index]);
            documents.Environment.emplace_back(source.Environment.Values[index]);
        }

        THROW_HR_IF(E_POINTER, source.EnvironmentFileCount != 0 && source.EnvironmentFiles == nullptr);
        documents.EnvironmentFiles.reserve(source.EnvironmentFileCount);
        for (ULONG index = 0; index < source.EnvironmentFileCount; ++index)
        {
            const auto& file = source.EnvironmentFiles[index];
            THROW_HR_IF_NULL(E_POINTER, file.SourcePath);
            THROW_HR_IF(E_POINTER, file.ContentSize != 0 && file.Content == nullptr);

            ComposeEnvironmentFile captured{.SourcePath = file.SourcePath};
            if (file.ContentSize != 0)
            {
                captured.Content.assign(reinterpret_cast<const char*>(file.Content), file.ContentSize);
            }

            documents.EnvironmentFiles.emplace_back(std::move(captured));
        }

        result.Documents = std::move(documents);
        break;
    }

    case WSLCComposeProjectTypeProjectKey:
        THROW_HR_IF_NULL(E_POINTER, request.Project.Value.ProjectKey);
        result.ProjectKey = request.Project.Value.ProjectKey;
        THROW_HR_IF(E_INVALIDARG, request.Action == WSLCComposeActionValidate || request.Action == WSLCComposeActionCreate || request.Action == WSLCComposeActionUp);
        break;

    default:
        THROW_HR(E_INVALIDARG);
    }

    return result;
}

void WSLCComposeOperation::Execute(WSLCComposeOperationResult& output, const common::ExecutionContext& context)
{
    ComposeExecutionResult executionResult;
    std::string projectKey;
    std::optional<wsl::windows::common::Error> primaryError;
    const HRESULT result = wil::ResultFromException([&]() { executionResult = RunOperation(projectKey, primaryError); });
    // The execution outcome determines cancellation; a request after the final checkpoint can leave successful work.
    const bool cancelled = result == HRESULT_FROM_WIN32(ERROR_CANCELLED);

    wil::unique_cotaskmem_string errorMessage;
    const auto& error = primaryError.has_value() && primaryError->Code == result ? primaryError : context.ReportedError();
    if (FAILED(result) && error.has_value() && error->Code == result && error->Message.has_value())
    {
        // Terminal callbacks can replace thread-local COM error information.
        errorMessage = wil::make_cotaskmem_string(error->Message->c_str());
    }

    if (FAILED(result))
    {
        if (cancelled)
        {
            ReportStatusNoThrow(WSLCComposeStatusCancelled);
        }
        else
        {
            ReportFailureDiagnosticNoThrow(result, errorMessage ? errorMessage.get() : L"");
        }
    }

    WSLCComposeOperationResult completed{};
    completed.Result = result;
    completed.Status = cancelled           ? WSLCComposeOperationStatusCancelled
                       : SUCCEEDED(result) ? WSLCComposeOperationStatusSucceeded
                                           : WSLCComposeOperationStatusFailed;
    THROW_HR_IF(E_UNEXPECTED, strcpy_s(completed.ProjectKey, projectKey.c_str()) != 0);
    if (!executionResult.AffectedContainers.empty())
    {
        completed.AffectedContainersCount = gsl::narrow<ULONG>(executionResult.AffectedContainers.size());
        auto containers = wil::make_unique_cotaskmem<WSLCContainerEntry[]>(completed.AffectedContainersCount);
        std::ranges::copy(executionResult.AffectedContainers, containers.get());
        completed.AffectedContainers = containers.release();
    }

    completed.ErrorMessage = errorMessage.release();
    output = completed;
}

ComposeExecutionResult WSLCComposeOperation::RunOperation(std::string& projectKey, std::optional<wsl::windows::common::Error>& primaryError)
{
    m_cancellation.Check();
    ReportStatus(WSLCComposeStatusValidating);
    m_cancellation.Check();

    std::optional<ComposeSpec> desiredProject;
    switch (m_request.ProjectType)
    {
    case WSLCComposeProjectTypeDocuments:
        desiredProject = ComposeNormalizer::Normalize(*m_request.Documents, {});
        projectKey = desiredProject->ProjectName;
        break;
    case WSLCComposeProjectTypeProjectKey:
        projectKey = ComposeNormalizer::ValidateProjectKey(m_request.ProjectKey);
        break;
    default:
        THROW_HR(E_UNEXPECTED);
    }

    m_cancellation.Check();
    if (m_request.Action == WSLCComposeActionValidate)
    {
        ReportStatusNoThrow(WSLCComposeStatusSucceeded);
        return {};
    }

    ReportStatus(WSLCComposeStatusExecuting);

    ComposeProgressReporter progressReporter;
    if (m_progressCallback)
    {
        progressReporter = [this](std::string_view operation, std::string_view resourceKey, ULONGLONG current, ULONGLONG total, std::string_view unit) {
            ReportProgress(operation, resourceKey, current, total, unit);
        };
    }

    auto result = m_session.m_composeReconciler.Execute(
        m_request.Action, desiredProject, projectKey, m_request.ActionOptions, m_cancellation, progressReporter, primaryError);
    switch (m_request.Action)
    {
    case WSLCComposeActionUp:
        ReportStreams(result, true);
        break;
    case WSLCComposeActionAttach:
        ReportStreams(result, false);
        break;
    case WSLCComposeActionValidate:
    case WSLCComposeActionCreate:
    case WSLCComposeActionStart:
    case WSLCComposeActionStop:
    case WSLCComposeActionRemove:
        break;
    }
    ReportStatusNoThrow(WSLCComposeStatusSucceeded);
    return result;
}

void WSLCComposeOperation::ReportStatus(WSLCComposeStatus status)
{
    if (!m_progressCallback)
    {
        return;
    }

    WSLCComposeProgressEvent event{};
    event.SequenceNumber = ++m_sequenceNumber;
    event.Status = status;

    try
    {
        LOG_IF_FAILED(m_progressCallback->OnProgress(&event));
    }
    CATCH_LOG();
}

void WSLCComposeOperation::ReportStatusNoThrow(WSLCComposeStatus status) noexcept
{
    // Terminal notification ignores returned errors but still waits for the callback to return.
    LOG_IF_FAILED(wil::ResultFromException([&]() { ReportStatus(status); }));
}

void WSLCComposeOperation::ReportFailureDiagnosticNoThrow(HRESULT result, std::wstring_view errorMessage) noexcept
{
    if (!m_progressCallback)
    {
        return;
    }

    LOG_IF_FAILED(wil::ResultFromException([&]() {
        const auto resultCode = std::format("0x{:08X}", static_cast<ULONG>(result));
        const auto message = wsl::shared::string::WideToMultiByte(std::wstring{errorMessage});
        const std::array<LPCSTR, 2> arguments{resultCode.c_str(), message.c_str()};
        WSLCComposeDiagnosticEvent diagnostic{};
        diagnostic.Severity = WSLCComposeDiagnosticSeverityError;
        diagnostic.Code = WSLC_COMPOSE_DIAGNOSTIC_OPERATION_FAILED;
        diagnostic.Arguments = {.Values = arguments.data(), .Count = static_cast<ULONG>(arguments.size())};
        if (m_request.Documents.has_value())
        {
            diagnostic.SourcePath = m_request.Documents->Documents.front().SourcePath.c_str();
        }

        WSLCComposeProgressEvent event{};
        event.SequenceNumber = ++m_sequenceNumber;
        event.Status = WSLCComposeStatusFailed;
        event.Diagnostic = &diagnostic;

        auto callbackRegistration = m_session.RegisterUserCOMCallback();
        try
        {
            LOG_IF_FAILED(m_progressCallback->OnProgress(&event));
        }
        CATCH_LOG();
    }));
}

void WSLCComposeOperation::ReportStreams(const ComposeExecutionResult& result, bool includeLogs)
{
    if (!m_progressCallback)
    {
        return;
    }

    // TODO: Align standalone attach with Docker Compose service selection and its error when no target is running.
    for (size_t index = 0; index < result.AffectedContainers.size(); ++index)
    {
        m_cancellation.Check();
        const auto& entry = result.AffectedContainers[index];
        if (!includeLogs && entry.State != WslcContainerStateRunning)
        {
            continue;
        }

        const auto& container = result.Containers[index];
        wsl::windows::common::wslutil::COMOutputHandle stdinHandle;
        wsl::windows::common::wslutil::COMOutputHandle stdoutHandle;
        wsl::windows::common::wslutil::COMOutputHandle stderrHandle;
        if (includeLogs)
        {
            // Up creates fresh containers, so their complete logs belong to this invocation.
            THROW_IF_FAILED(container->LogsImpl(WSLCLogsFlagsFollow, &stdoutHandle, &stderrHandle, 0, 0, 0));
        }
        else
        {
            const HRESULT attachResult = container->AttachImpl(FALSE, nullptr, &stdinHandle, &stdoutHandle, &stderrHandle);
            if (attachResult == WSLC_E_CONTAINER_NOT_RUNNING)
            {
                continue;
            }
            THROW_IF_FAILED(attachResult);
        }

        WSLCComposeStreams streams{};
        streams.Stdout = stdoutHandle;
        streams.Stderr = stderrHandle;
        auto callbackRegistration = m_session.RegisterUserCOMCallback();
        THROW_IF_FAILED(m_progressCallback->OnStreamsReady(&streams));
    }
}

void WSLCComposeOperation::ReportProgress(std::string_view operation, std::string_view resourceKey, ULONGLONG current, ULONGLONG total, std::string_view unit)
{
    if (!m_progressCallback)
    {
        return;
    }

    const std::string operationValue{operation};
    const std::string resourceKeyValue{resourceKey};
    const std::string unitValue{unit};

    const WSLCComposeResourceProgressEvent progress{
        .Operation = operationValue.c_str(),
        .ResourceKey = resourceKeyValue.c_str(),
        .Current = current,
        .Total = total,
        .Unit = unitValue.c_str(),
    };

    WSLCComposeProgressEvent event{};
    event.SequenceNumber = ++m_sequenceNumber;
    event.Status = WSLCComposeStatusExecuting;
    event.Progress = &progress;

    try
    {
        LOG_IF_FAILED(m_progressCallback->OnProgress(&event));
    }
    CATCH_LOG();
}

} // namespace wsl::windows::service::wslc
