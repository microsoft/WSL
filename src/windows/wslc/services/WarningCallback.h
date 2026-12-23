// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include "Terminal.h"
#include <wslc.h>
#include <wslutil.h>

namespace wsl::windows::wslc::services {

using namespace wsl::windows::wslc::cli;

// Adapts the service IWarningCallback COM sink onto the CLI Terminal so the CLI, not the
// service, decides how warnings are presented (mirrors ImageProgressCallback).
class DECLSPEC_UUID("A7E3F8B2-4D19-4C6A-9E5B-8F2A1D3C7E90") WarningCallback final
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IWarningCallback, IFastRundown>
{
public:
    explicit WarningCallback(Terminal& terminal) : m_terminal(terminal)
    {
    }

    ~WarningCallback()
    {
        LOG_IF_FAILED(CoDisconnectObject(static_cast<IWarningCallback*>(this), 0));
    }

    HRESULT OnWarning(LPCWSTR Message) override
    {
        try
        {
            WI_ASSERT(Message);
            if (Message != nullptr)
            {
                // Message already carries the "wsl: " prefix and trailing newline from EmitUserWarning;
                // Warn writes it verbatim, adding color only on a VT console.
                m_terminal.Warn(L"{}", Message);
            }

            return S_OK;
        }
        CATCH_RETURN();
    }

private:
    Terminal& m_terminal;
};

} // namespace wsl::windows::wslc::services
