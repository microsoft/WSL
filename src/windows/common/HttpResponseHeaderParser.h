// Copyright (C) Microsoft Corporation. All rights reserved.

#pragma once

#include <boost/beast/http.hpp>
#include <string>
#include <string_view>
#include <wil/result.h>

namespace wsl::windows::common {

class HttpResponseHeaderParser
{
public:
    // Returns the number of bytes from this read that belong to the header.
    size_t Consume(std::string_view content)
    {
        if (IsDone())
        {
            return 0;
        }

        const auto pendingSize = m_pending.size();
        if (pendingSize != 0)
        {
            m_pending.append(content);
            content = m_pending;
        }

        // Beast stops at the header boundary by default and leaves incomplete lines unconsumed.
        boost::beast::error_code error;
        const auto consumed = m_parser.put(boost::asio::buffer(content.data(), content.size()), error);
        if (error == boost::beast::http::error::need_more)
        {
            m_pending.assign(content.substr(consumed));
            return content.size() - pendingSize;
        }

        THROW_HR_IF_MSG(E_UNEXPECTED, error, "Error parsing HTTP response: %hs", error.what().c_str());
        m_pending.clear();
        return consumed - pendingSize;
    }

    bool IsDone() const
    {
        return m_parser.is_header_done();
    }

    const auto& Get() const
    {
        return m_parser.get();
    }

private:
    boost::beast::http::response_parser<boost::beast::http::buffer_body> m_parser;
    std::string m_pending;
};

} // namespace wsl::windows::common
