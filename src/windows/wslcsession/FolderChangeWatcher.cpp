/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    FolderChangeWatcher.cpp

Abstract:

    Contains the implementation of the FolderChangeWatcher class.

--*/

#include "precomp.h"
#include "FolderChangeWatcher.h"
#include "wslutil.h"

using wsl::windows::service::wslc::FolderChangeWatcher;

namespace {

// What is watched. Attributes are left out: replaying a change in the guest sets them (see WSLC_REPLAY_CHANGES), so watching
// them would loop.
constexpr DWORD c_notifyFilter =
    FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE;

// How long a burst of changes (an editor's save is several) may take before it is reported.
constexpr ULONGLONG c_settleMs = 100;

// A batch with more paths than this is reported as the folder itself.
constexpr size_t c_maxPaths = 1024;

} // namespace

FolderChangeWatcher::FolderChangeWatcher(_In_ const std::filesystem::path& Folder, _In_ TOnChanges&& OnChanges) :
    m_onChanges(std::move(OnChanges))
{
    m_folder.reset(CreateFileW(
        Folder.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));

    THROW_LAST_ERROR_IF_MSG(!m_folder, "Failed to open '%ls'", Folder.c_str());

    m_thread = std::thread(&FolderChangeWatcher::Run, this);
}

FolderChangeWatcher::~FolderChangeWatcher()
{
    m_stop.SetEvent();
    if (m_thread.joinable())
    {
        m_thread.join();
    }
}

void FolderChangeWatcher::Run()
try
{
    wsl::windows::common::wslutil::SetThreadDescription(L"FolderChangeWatcher");

    // ReadDirectoryChangesW needs a DWORD-aligned buffer, of at most 64 KB for a folder on a network share.
    std::vector<DWORD> buffer(64 * 1024 / sizeof(DWORD));
    wil::unique_event ioEvent{wil::EventOptions::ManualReset};
    OVERLAPPED overlapped{};
    overlapped.hEvent = ioEvent.get();

    bool pending = false;
    auto cancel = wil::scope_exit([&]() {
        if (pending)
        {
            CancelIoEx(m_folder.get(), &overlapped);
            DWORD bytes{};
            GetOverlappedResult(m_folder.get(), &overlapped, &bytes, TRUE);
        }
    });

    auto read = [&]() {
        ioEvent.ResetEvent();
        THROW_IF_WIN32_BOOL_FALSE(ReadDirectoryChangesW(
            m_folder.get(), buffer.data(), static_cast<DWORD>(buffer.size() * sizeof(DWORD)), TRUE, c_notifyFilter, nullptr, &overlapped, nullptr));

        pending = true;
    };

    std::set<std::string> changes;
    std::optional<ULONGLONG> deadline;
    read();

    while (true)
    {
        DWORD timeout = INFINITE;
        if (deadline.has_value())
        {
            const auto now = GetTickCount64();
            timeout = deadline.value() > now ? static_cast<DWORD>(deadline.value() - now) : 0;
        }

        const HANDLE handles[] = {m_stop.get(), ioEvent.get()};
        const auto wait = WaitForMultipleObjects(ARRAYSIZE(handles), handles, false, timeout);
        if (wait == WAIT_OBJECT_0)
        {
            break;
        }

        if (wait == WAIT_TIMEOUT)
        {
            std::vector<std::string> paths{changes.begin(), changes.end()};
            if (paths.size() > c_maxPaths)
            {
                paths = {""};
            }

            changes.clear();
            deadline.reset();
            m_onChanges(paths);
            continue;
        }

        THROW_LAST_ERROR_IF(wait != WAIT_OBJECT_0 + 1);

        pending = false;
        DWORD bytes{};
        if (!GetOverlappedResult(m_folder.get(), &overlapped, &bytes, false))
        {
            // Anything but lost changes means the folder can't be watched any more (it was deleted, say).
            const auto error = GetLastError();
            THROW_WIN32_IF(error, error != ERROR_NOTIFY_ENUM_DIR);
            bytes = 0;
        }

        if (bytes == 0)
        {
            // The buffer overflowed and changes were lost: the folder itself changed.
            changes.emplace();
        }
        else
        {
            const auto* entry = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(buffer.data());
            while (true)
            {
                std::wstring name{entry->FileName, entry->FileNameLength / sizeof(WCHAR)};
                std::ranges::replace(name, L'\\', L'/');
                changes.emplace(wsl::shared::string::WideToMultiByte(name));

                if (entry->NextEntryOffset == 0)
                {
                    break;
                }

                entry = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(reinterpret_cast<const BYTE*>(entry) + entry->NextEntryOffset);
            }
        }

        if (!deadline.has_value())
        {
            deadline = GetTickCount64() + c_settleMs;
        }

        read();
    }
}
CATCH_LOG();
