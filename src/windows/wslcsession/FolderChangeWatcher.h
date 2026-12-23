/*++

Copyright (c) Microsoft. All rights reserved.

Module Name:

    FolderChangeWatcher.h

Abstract:

    Contains the definition of the FolderChangeWatcher class.

--*/

#pragma once

namespace wsl::windows::service::wslc {

// Follows a Windows folder and its subfolders with ReadDirectoryChangesW, and reports what changed in it in batches: paths
// relative to the folder, in UTF-8 with '/' separators. An empty path stands for the folder itself, when changes were lost.
class FolderChangeWatcher
{
public:
    using TOnChanges = std::function<void(const std::vector<std::string>& Paths)>;

    NON_COPYABLE(FolderChangeWatcher);
    NON_MOVABLE(FolderChangeWatcher);

    FolderChangeWatcher(_In_ const std::filesystem::path& Folder, _In_ TOnChanges&& OnChanges);
    ~FolderChangeWatcher();

private:
    void Run();

    wil::unique_hfile m_folder;
    wil::unique_event m_stop{wil::EventOptions::ManualReset};
    TOnChanges m_onChanges;
    std::thread m_thread;
};

} // namespace wsl::windows::service::wslc
