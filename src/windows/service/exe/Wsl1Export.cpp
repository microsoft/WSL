// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Wsl1Export.hpp"
#include <archive.h>
#include <archive_entry.h>

namespace {

std::string LinuxName(std::wstring_view Name, bool Modern)
{
    std::wstring decoded;
    decoded.reserve(Name.size());
    for (size_t index = 0; index < Name.size(); ++index)
    {
        auto character = Name[index];
        if (Modern && character >= 0xf000 && character <= 0xf0ff)
        {
            // WslFs maps forbidden NTFS characters into the private-use range.
            // Other private-use characters (including U+F02F) are literal.
            const auto unescaped = static_cast<wchar_t>(character - 0xf000);
            if (unescaped < L' ' || std::wstring_view(L"\"*:<>?\\|").find(unescaped) != std::wstring_view::npos)
            {
                character = unescaped;
            }
        }
        else if (!Modern && character == L'#')
        {
            // LxFs uses '#' followed by four uppercase hexadecimal digits.
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), Name.size() - index <= 4);
            character = 0;
            for (size_t digit = 0; digit < 4; ++digit)
            {
                const auto value = std::wstring_view(L"0123456789ABCDEF").find(Name[++index]);
                THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), value == std::wstring_view::npos);
                character = static_cast<wchar_t>((character << 4) | value);
            }
        }

        decoded.push_back(character);
    }

    THROW_LAST_ERROR_IF(
        WideCharToMultiByte(
            CP_UTF8, WC_ERR_INVALID_CHARS, decoded.data(), gsl::narrow_cast<int>(decoded.size()), nullptr, 0, nullptr, nullptr) == 0);
    return wsl::windows::common::string::WideToMultiByte(std::wstring_view(decoded));
}

std::string ReadSymlink(HANDLE File, ULONG ReparseTag, LONGLONG Size)
{
    std::string target;
    if (ReparseTag != 0)
    {
        struct Header
        {
            ULONG Tag;
            USHORT DataLength;
            USHORT Reserved;
            ULONG Version;
        };
        std::vector<std::byte> buffer(MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
        DWORD returned{};
        THROW_IF_WIN32_BOOL_FALSE(DeviceIoControl(
            File, FSCTL_GET_REPARSE_POINT, nullptr, 0, buffer.data(), static_cast<DWORD>(buffer.size()), &returned, nullptr));
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), returned < sizeof(Header));
        Header header{};
        memcpy(&header, buffer.data(), sizeof(header));
        THROW_HR_IF(
            HRESULT_FROM_WIN32(ERROR_INVALID_DATA),
            header.Tag != IO_REPARSE_TAG_LX_SYMLINK || returned != 8u + header.DataLength || (header.Version != 1 && header.Version != 2));
        if (header.Version == 2)
        {
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), returned - sizeof(Header) >= 4096);
            target.assign(reinterpret_cast<const char*>(buffer.data() + sizeof(Header)), returned - sizeof(Header));
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), target.empty() || target.find('\0') != std::string::npos);
            return target;
        }

        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), returned != sizeof(Header));
    }

    // LxFs and version-one WslFs links store the raw Linux target in file data.
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), Size <= 0 || Size > USHRT_MAX);
    target.resize(static_cast<size_t>(Size));
    DWORD read{};
    THROW_IF_WIN32_BOOL_FALSE(ReadFile(File, target.data(), static_cast<DWORD>(target.size()), &read, nullptr));
    THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), read != target.size() || target.find('\0') != std::string::npos);
    return target;
}

void SetTime(archive_entry* Entry, LARGE_INTEGER Time, void (*Set)(archive_entry*, time_t, long))
{
    constexpr LONGLONG c_epoch = 116444736000000000;
    constexpr LONGLONG c_ticksPerSecond = 10000000;
    auto ticks = Time.QuadPart - c_epoch;
    auto seconds = ticks / c_ticksPerSecond;
    auto remainder = ticks % c_ticksPerSecond;
    if (remainder < 0)
    {
        --seconds;
        remainder += c_ticksPerSecond;
    }

    Set(Entry, seconds, static_cast<long>(remainder * 100));
}

class RootfsExporter
{
public:
    RootfsExporter(bool Modern, const std::function<void(std::span<const std::byte>)>& Write, HANDLE CancelHandle) :
        m_modern(Modern), m_write(Write), m_cancelHandle(CancelHandle), m_archive(archive_write_new())
    {
        THROW_IF_NULL_ALLOC(m_archive);
        CheckArchive(archive_write_set_format_pax(m_archive.get()));
        // Linux names are byte strings, not necessarily valid UTF-8 or representable in the Windows locale.
        CheckArchive(archive_write_set_format_option(m_archive.get(), "pax", "hdrcharset", "BINARY"));
        CheckArchive(archive_write_open(m_archive.get(), this, nullptr, WriteArchive, nullptr));
    }

    NON_COPYABLE(RootfsExporter);
    NON_MOVABLE(RootfsExporter);

    void Run(const std::filesystem::path& Rootfs)
    {
        wil::unique_hfile root(CreateFileW(
            Rootfs.c_str(), FILE_GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        THROW_LAST_ERROR_IF(!root);

        FILE_STAT_INFORMATION info{};
        wsl::windows::common::filesystem::QueryInformationFile(root.get(), info, FileStatInformation);
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_REPARSE_TAG_INVALID), info.ReparseTag != 0);
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_DIRECTORY), WI_IsFlagClear(info.FileAttributes, FILE_ATTRIBUTE_DIRECTORY));

        AddEntry(root.get(), ".");
        std::vector<std::unique_ptr<Directory>> stack;
        stack.push_back(std::make_unique<Directory>(std::move(root), "."));
        while (!stack.empty())
        {
            CheckCancelled();
            auto& current = *stack.back();
            auto child = current.Next();
            if (!child)
            {
                stack.pop_back();
                continue;
            }

            const std::wstring_view ntName(child->Buffer, child->Length / sizeof(wchar_t));
            if (ntName == L"." || ntName == L"..")
            {
                continue;
            }

            const auto name = LinuxName(ntName, m_modern);
            THROW_HR_IF(
                HRESULT_FROM_WIN32(ERROR_INVALID_NAME),
                name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos || name.find('\0') != std::string::npos);
            const auto path = current.Path + "/" + name;
            auto file = wsl::windows::common::filesystem::OpenRelativeFile(
                current.Handle.get(), &*child, FILE_GENERIC_READ, FILE_OPEN, FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT);
            if (AddEntry(file.get(), path))
            {
                stack.push_back(std::make_unique<Directory>(std::move(file), path));
            }
        }

        CheckArchive(archive_write_close(m_archive.get()));
    }

private:
    struct Directory
    {
        wil::unique_hfile Handle;
        std::string Path;
        std::vector<std::byte> Buffer = std::vector<std::byte>(sizeof(FILE_ID_BOTH_DIR_INFORMATION) + MAX_PATH * sizeof(wchar_t));
        bool Restart = true;

        Directory(wil::unique_hfile&& File, std::string Name) : Handle(std::move(File)), Path(std::move(Name))
        {
        }

        std::optional<UNICODE_STRING> Next()
        {
            IO_STATUS_BLOCK io{};
            const auto status = NtQueryDirectoryFile(
                Handle.get(),
                nullptr,
                nullptr,
                nullptr,
                &io,
                Buffer.data(),
                static_cast<ULONG>(Buffer.size()),
                static_cast<FILE_INFORMATION_CLASS>(FileIdBothDirectoryInformation),
                TRUE,
                nullptr,
                Restart);
            if (status == STATUS_NO_MORE_FILES || status == STATUS_NO_SUCH_FILE)
            {
                return {};
            }

            THROW_IF_NTSTATUS_FAILED(status);
            Restart = false;
            constexpr auto c_headerSize = offsetof(FILE_ID_BOTH_DIR_INFORMATION, FileName);
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), io.Information < c_headerSize || io.Information > Buffer.size());
            const auto* entry = reinterpret_cast<const FILE_ID_BOTH_DIR_INFORMATION*>(Buffer.data());
            THROW_HR_IF(
                HRESULT_FROM_WIN32(ERROR_INVALID_DATA),
                entry->FileNameLength > io.Information - c_headerSize || entry->FileNameLength % sizeof(wchar_t) != 0);
            const auto length = static_cast<USHORT>(entry->FileNameLength);
            return UNICODE_STRING{length, length, const_cast<PWSTR>(entry->FileName)};
        }

        NON_COPYABLE(Directory);
        NON_MOVABLE(Directory);
    };

    void CheckCancelled() const
    {
        if (m_cancelHandle != nullptr)
        {
            const auto result = WaitForSingleObject(m_cancelHandle, 0);
            THROW_LAST_ERROR_IF(result == WAIT_FAILED);
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_CANCELLED), result == WAIT_OBJECT_0);
        }
    }

    void CheckArchive(int Result)
    {
        THROW_IF_FAILED(m_writeError);
        THROW_HR_IF_MSG(WSL_E_EXPORT_FAILED, Result != ARCHIVE_OK, "%hs", archive_error_string(m_archive.get()));
    }

    static la_ssize_t WriteArchive(archive*, void* Context, const void* Buffer, size_t Size) noexcept
    {
        auto& self = *static_cast<RootfsExporter*>(Context);
        try
        {
            self.CheckCancelled();
            self.m_write({static_cast<const std::byte*>(Buffer), Size});
            return static_cast<la_ssize_t>(Size);
        }
        catch (...)
        {
            self.m_writeError = wil::ResultFromCaughtException();
            return -1;
        }
    }

    void AddXattrs(HANDLE File, archive_entry* Entry)
    {
        if (!m_modern)
        {
            AddLegacyXattrs(File, Entry);
            return;
        }

        std::vector<std::byte> buffer(65536);
        bool restart = true;
        for (;;)
        {
            IO_STATUS_BLOCK io{};
            const auto status =
                ZwQueryEaFile(File, &io, buffer.data(), static_cast<ULONG>(buffer.size()), FALSE, nullptr, 0, nullptr, restart);
            constexpr NTSTATUS c_noEasOnFile = static_cast<NTSTATUS>(0xC0000052);
            constexpr NTSTATUS c_noMoreEas = static_cast<NTSTATUS>(0x80000012);
            if (status == c_noEasOnFile || status == c_noMoreEas)
            {
                return;
            }

            if (status != STATUS_BUFFER_OVERFLOW)
            {
                THROW_IF_NTSTATUS_FAILED(status);
            }

            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), io.Information == 0 || io.Information > buffer.size());
            auto remaining = std::span(buffer).first(io.Information);
            for (;;)
            {
                constexpr auto c_headerSize = offsetof(FILE_FULL_EA_INFORMATION, EaName);
                THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), remaining.size() < c_headerSize);
                const auto* ea = reinterpret_cast<const FILE_FULL_EA_INFORMATION*>(remaining.data());
                const size_t valueOffset = c_headerSize + ea->EaNameLength + 1;
                THROW_HR_IF(
                    HRESULT_FROM_WIN32(ERROR_INVALID_DATA), valueOffset > remaining.size() || ea->EaValueLength > remaining.size() - valueOffset);
                std::string_view name(ea->EaName, ea->EaNameLength);
                THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), ea->EaName[ea->EaNameLength] != '\0' || name.find('\0') != std::string_view::npos);
                const auto value = remaining.subspan(valueOffset, ea->EaValueLength);
                // DrvFs stores xattrs as LX.<uppercased name>, with an "lxea" value prefix.
                if (name.starts_with("LX.") && value.size() >= 4 && memcmp(value.data(), "lxea", 4) == 0)
                {
                    name.remove_prefix(3);
                    if ((name.starts_with("USER.") && name.size() > 5) || (name.starts_with("SECURITY.") && name.size() > 9) ||
                        (name.starts_with("TRUSTED.") && name.size() > 8))
                    {
                        const auto linuxName = wsl::shared::string::AsciiToLower(name);
                        archive_entry_xattr_add_entry(Entry, linuxName.c_str(), value.data() + 4, value.size() - 4);
                    }
                }

                if (ea->NextEntryOffset == 0)
                {
                    break;
                }

                THROW_HR_IF(
                    HRESULT_FROM_WIN32(ERROR_INVALID_DATA),
                    ea->NextEntryOffset < valueOffset + ea->EaValueLength || ea->NextEntryOffset >= remaining.size() ||
                        ea->NextEntryOffset % alignof(ULONG) != 0);
                remaining = remaining.subspan(ea->NextEntryOffset);
            }

            if (status != STATUS_BUFFER_OVERFLOW)
            {
                return;
            }

            restart = false;
        }
    }

    void AddLegacyXattrs(HANDLE File, archive_entry* Entry)
    {
        // LxFs packs its case-sensitive Linux xattrs into one NTFS EA named LXXATTR.
        std::vector<std::byte> buffer(65536);
        IO_STATUS_BLOCK io{};
        const auto status = wsl::windows::common::filesystem::QuerySingleEaFileNoThrow(
            File, &io, "LXXATTR", buffer.data(), static_cast<ULONG>(buffer.size()));
        constexpr NTSTATUS c_noEasOnFile = static_cast<NTSTATUS>(0xC0000052);
        constexpr NTSTATUS c_nonexistentEaEntry = static_cast<NTSTATUS>(0xC0000051);
        if (status == c_noEasOnFile || status == c_nonexistentEaEntry)
        {
            return;
        }

        THROW_IF_NTSTATUS_FAILED(status);
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), io.Information < sizeof(FILE_FULL_EA_INFORMATION));
        const auto* ea = reinterpret_cast<const FILE_FULL_EA_INFORMATION*>(buffer.data());
        const size_t start = offsetof(FILE_FULL_EA_INFORMATION, EaName) + ea->EaNameLength + 1;
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), start > io.Information || ea->EaValueLength > io.Information - start);
        if (ea->EaValueLength == 0)
        {
            return;
        }

        auto value = std::span(buffer).subspan(start, ea->EaValueLength);
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), value.size() < sizeof(ULONG));
        ULONG version{};
        memcpy(&version, value.data(), sizeof(version));
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), version != 0x00010000);
        value = value.subspan(sizeof(version));
        while (!value.empty())
        {
            // Each entry has a 7-byte header, followed by name bytes (without a NUL) and value bytes.
            constexpr size_t c_headerSize = 7;
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), value.size() < c_headerSize);
            ULONG next{};
            USHORT length{};
            memcpy(&next, value.data(), sizeof(next));
            memcpy(&length, value.data() + sizeof(next), sizeof(length));
            const auto nameLength = std::to_integer<unsigned char>(value[6]);
            const size_t entrySize = sizeof(ULONG) * 2 + nameLength + length;
            THROW_HR_IF(
                HRESULT_FROM_WIN32(ERROR_INVALID_DATA),
                nameLength == 0 || entrySize > value.size() || (next == 0 && entrySize != value.size()) ||
                    (next != 0 && (next < entrySize || next >= value.size())));
            const std::string name(reinterpret_cast<const char*>(value.data() + c_headerSize), nameLength);
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), name.find('\0') != std::string::npos);
            archive_entry_xattr_add_entry(Entry, name.c_str(), value.data() + c_headerSize + nameLength, length);
            if (next == 0)
            {
                return;
            }

            value = value.subspan(next);
        }
    }

    void AddSparseMap(HANDLE File, archive_entry* Entry, LONGLONG Size)
    {
        FILE_ALLOCATED_RANGE_BUFFER query{{}, {}};
        query.Length.QuadPart = Size;
        while (query.Length.QuadPart > 0)
        {
            CheckCancelled();
            std::array<FILE_ALLOCATED_RANGE_BUFFER, 128> ranges{};
            DWORD returned{};
            const auto success =
                DeviceIoControl(File, FSCTL_QUERY_ALLOCATED_RANGES, &query, sizeof(query), ranges.data(), sizeof(ranges), &returned, nullptr);
            const auto error = success ? ERROR_SUCCESS : GetLastError();
            THROW_WIN32_IF(error, error != ERROR_SUCCESS && error != ERROR_MORE_DATA);
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), returned % sizeof(ranges[0]) != 0);
            const auto count = returned / sizeof(ranges[0]);
            for (size_t index = 0; index < count; ++index)
            {
                const auto& range = ranges[index];
                THROW_HR_IF(
                    HRESULT_FROM_WIN32(ERROR_INVALID_DATA),
                    range.FileOffset.QuadPart < query.FileOffset.QuadPart || range.Length.QuadPart <= 0 ||
                        range.FileOffset.QuadPart > Size || range.Length.QuadPart > Size - range.FileOffset.QuadPart);
                archive_entry_sparse_add_entry(Entry, range.FileOffset.QuadPart, range.Length.QuadPart);
                query.FileOffset.QuadPart = range.FileOffset.QuadPart + range.Length.QuadPart;
                query.Length.QuadPart = Size - query.FileOffset.QuadPart;
            }

            if (success)
            {
                break;
            }

            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), count == 0);
        }

        // Preserve completely sparse files and any trailing hole.
        archive_entry_sparse_add_entry(Entry, Size, 0);
    }

    bool AddEntry(HANDLE File, const std::string& Path)
    {
        CheckCancelled();
        using UniqueEntry = wil::unique_any<archive_entry*, decltype(&archive_entry_free), archive_entry_free>;
        UniqueEntry entry(archive_entry_new());
        THROW_IF_NULL_ALLOC(entry);

        FILE_STAT_LX_INFORMATION info{};
        wsl::windows::common::filesystem::QueryInformationFile(File, info, FileStatLxInformation);
        ULONG mode{};
        if (m_modern)
        {
            constexpr ULONG c_required = LX_FILE_METADATA_HAS_UID | LX_FILE_METADATA_HAS_GID | LX_FILE_METADATA_HAS_MODE;
            THROW_HR_IF_MSG(
                HRESULT_FROM_WIN32(ERROR_INVALID_DATA), (info.LxFlags & c_required) != c_required, "Missing Linux metadata: %hs", Path.c_str());
            mode = info.LxMode;
            archive_entry_set_uid(entry.get(), info.LxUid);
            archive_entry_set_gid(entry.get(), info.LxGid);
            archive_entry_set_rdevmajor(entry.get(), info.LxDeviceIdMajor);
            archive_entry_set_rdevminor(entry.get(), info.LxDeviceIdMinor);
            SetTime(entry.get(), info.LastAccessTime, archive_entry_set_atime);
            SetTime(entry.get(), info.LastWriteTime, archive_entry_set_mtime);
            SetTime(entry.get(), info.ChangeTime, archive_entry_set_ctime);
        }
        else
        {
            LX_FILE_ATTRIBUTES_EA metadata{};
            IO_STATUS_BLOCK io{};
            wsl::windows::common::filesystem::QuerySingleEaFile(File, &io, LX_FILE_ATTRIBUTES_NAME, &metadata, sizeof(metadata));
            THROW_HR_IF(
                HRESULT_FROM_WIN32(ERROR_INVALID_DATA),
                io.Information != sizeof(metadata) || metadata.u.EaInformation.EaValueLength != sizeof(metadata.Attributes) ||
                    metadata.Attributes.u.Flags.Version != LX_FILE_ATTRIBUTES_CURRENT_VERSION || metadata.Attributes.u.Flags.Reserved != 0);
            const auto& attributes = metadata.Attributes;
            mode = attributes.Mode;
            archive_entry_set_uid(entry.get(), attributes.Uid);
            archive_entry_set_gid(entry.get(), attributes.Gid);
            archive_entry_set_rdevmajor(entry.get(), attributes.DeviceId.Number.MajorNumber);
            archive_entry_set_rdevminor(entry.get(), attributes.DeviceId.Number.MinorNumber);
            archive_entry_set_atime(entry.get(), attributes.AccessedTimeSeconds, attributes.AccessedTimeNanoSeconds);
            archive_entry_set_mtime(entry.get(), attributes.ModifiedTimeSeconds, attributes.ModifiedTimeNanoSeconds);
            archive_entry_set_ctime(entry.get(), attributes.ChangedTimeSeconds, attributes.ChangedTimeNanoSeconds);
        }

        const auto type = mode & LX_S_IFMT;
        // Like bsdtar, do not archive live Unix-domain sockets.
        if (type == LX_S_IFSOCK)
        {
            return false;
        }

        ULONG expectedTag{};
        switch (type)
        {
        case LX_S_IFREG:
        case LX_S_IFDIR:
            break;
        case LX_S_IFLNK:
            expectedTag = IO_REPARSE_TAG_LX_SYMLINK;
            break;
        case LX_S_IFCHR:
            expectedTag = IO_REPARSE_TAG_LX_CHR;
            break;
        case LX_S_IFBLK:
            expectedTag = IO_REPARSE_TAG_LX_BLK;
            break;
        case LX_S_IFIFO:
            expectedTag = IO_REPARSE_TAG_LX_FIFO;
            break;
        default:
            THROW_HR(HRESULT_FROM_WIN32(ERROR_INVALID_DATA));
        }
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_REPARSE_TAG_INVALID), info.ReparseTag != 0 && info.ReparseTag != expectedTag);
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), (type == LX_S_IFDIR) != WI_IsFlagSet(info.FileAttributes, FILE_ATTRIBUTE_DIRECTORY));
        // Otherwise libarchive's Windows directory normalization strips a literal trailing backslash.
        archive_entry_set_pathname(entry.get(), type == LX_S_IFDIR ? (Path + "/").c_str() : Path.c_str());
        archive_entry_set_mode(entry.get(), gsl::narrow_cast<unsigned short>(mode));
        AddXattrs(File, entry.get());

        bool hardLink = false;
        if (type != LX_S_IFDIR && info.NumberOfLinks > 1)
        {
            const auto [it, inserted] = m_links.emplace(info.FileId.QuadPart, Path);
            if (!inserted)
            {
                archive_entry_set_hardlink(entry.get(), it->second.c_str());
                hardLink = true;
            }
        }

        if (type == LX_S_IFLNK && !hardLink)
        {
            const auto target = ReadSymlink(File, info.ReparseTag, info.EndOfFile.QuadPart);
            archive_entry_set_symlink(entry.get(), target.c_str());
        }

        const auto size = type == LX_S_IFREG && !hardLink ? info.EndOfFile.QuadPart : 0;
        THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), size < 0);
        archive_entry_set_size(entry.get(), size);
        if (size > 0 && WI_IsFlagSet(info.FileAttributes, FILE_ATTRIBUTE_SPARSE_FILE))
        {
            AddSparseMap(File, entry.get(), size);
        }

        CheckArchive(archive_write_header(m_archive.get(), entry.get()));
        LONGLONG remaining = size;
        std::vector<std::byte> buffer(static_cast<size_t>(std::min<LONGLONG>(size, 1024 * 1024)));
        while (remaining > 0)
        {
            CheckCancelled();
            const auto requested = static_cast<DWORD>(std::min<LONGLONG>(remaining, buffer.size()));
            DWORD read{};
            THROW_IF_WIN32_BOOL_FALSE(ReadFile(File, buffer.data(), requested, &read, nullptr));
            THROW_HR_IF(HRESULT_FROM_WIN32(ERROR_HANDLE_EOF), read == 0);
            const auto written = archive_write_data(m_archive.get(), buffer.data(), read);
            THROW_IF_FAILED(m_writeError);
            THROW_HR_IF_MSG(WSL_E_EXPORT_FAILED, written != read, "%hs", archive_error_string(m_archive.get()));
            remaining -= read;
        }

        CheckArchive(archive_write_finish_entry(m_archive.get()));
        return type == LX_S_IFDIR;
    }

    bool m_modern;
    const std::function<void(std::span<const std::byte>)>& m_write;
    HANDLE m_cancelHandle;
    HRESULT m_writeError = S_OK;
    std::map<LONGLONG, std::string> m_links;
    wil::unique_any<archive*, decltype(&archive_write_free), archive_write_free> m_archive;
};

} // namespace

void wsl::windows::service::Wsl1Export::ExportRootfs(
    const std::filesystem::path& Rootfs, ULONG DistroVersion, const std::function<void(std::span<const std::byte>)>& Write, HANDLE CancelHandle)
{
    THROW_HR_IF(E_INVALIDARG, DistroVersion != LXSS_DISTRO_VERSION_LEGACY && DistroVersion != LXSS_DISTRO_VERSION_1 && DistroVersion != LXSS_DISTRO_VERSION_2);
    RootfsExporter exporter(LXSS_DISTRO_USES_WSL_FS(DistroVersion), Write, CancelHandle);
    exporter.Run(Rootfs);
}
