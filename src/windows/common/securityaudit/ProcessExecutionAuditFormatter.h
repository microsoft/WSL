// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <cstdint>
#include <gsl/gsl>

namespace wsl::windows::common::securityaudit {

class EventSource;
struct AuditAttribution;
struct FormattedAuditEvent;

bool IncludeProcessCommandLine();
// Unmatched namespaces, including VM-root and nested namespaces, omit distribution fields.
FormattedAuditEvent FormatProcessExecution(
    gsl::span<gsl::byte> bytes, bool includeCommandLine, const AuditAttribution* attribution = nullptr);
void ReportProcessExecutionDetails(EventSource& source, uint32_t pid, const FormattedAuditEvent& formatted);

} // namespace wsl::windows::common::securityaudit
