// Copyright (C) Microsoft Corporation. All rights reserved.

#include "precomp.h"
#include "Common.h"
#include "Wsl1Export.hpp"
#include <archive.h>
#include <archive_entry.h>

namespace Wsl1ExportTests {
namespace {

    using namespace wsl::windows::common;
    using UniqueReader = wil::unique_any<archive*, decltype(&archive_read_free), archive_read_free>;

    wil::unique_hfile Open(const std::filesystem::path& Path)
    {
        wil::unique_hfile handle(CreateFileW(
            Path.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
            nullptr));
        THROW_LAST_ERROR_IF(!handle);
        return handle;
    }

    void SetEa(HANDLE File, std::string_view Name, std::span<const std::byte> Value)
    {
        std::vector<std::byte> buffer(offsetof(FILE_FULL_EA_INFORMATION, EaName) + Name.size() + 1 + Value.size());
        auto* ea = reinterpret_cast<FILE_FULL_EA_INFORMATION*>(buffer.data());
        ea->EaNameLength = static_cast<UCHAR>(Name.size());
        ea->EaValueLength = static_cast<USHORT>(Value.size());
        memcpy(ea->EaName, Name.data(), Name.size());
        if (!Value.empty())
        {
            memcpy(ea->EaName + Name.size() + 1, Value.data(), Value.size());
        }
        IO_STATUS_BLOCK io{};
        THROW_IF_NTSTATUS_FAILED(ZwSetEaFile(File, &io, buffer.data(), static_cast<ULONG>(buffer.size())));
    }

    void SetReparse(HANDLE File, ULONG Tag, std::span<const std::byte> Data)
    {
        std::vector<std::byte> buffer(8 + Data.size());
        const auto length = static_cast<USHORT>(Data.size());
        memcpy(buffer.data(), &Tag, sizeof(Tag));
        memcpy(buffer.data() + 4, &length, sizeof(length));
        if (!Data.empty())
        {
            memcpy(buffer.data() + 8, Data.data(), Data.size());
        }
        DWORD returned{};
        THROW_IF_WIN32_BOOL_FALSE(DeviceIoControl(
            File, FSCTL_SET_REPARSE_POINT, buffer.data(), static_cast<DWORD>(buffer.size()), nullptr, 0, &returned, nullptr));
    }

    void SetSymlink(HANDLE File, ULONG Version, std::string_view Target = {})
    {
        std::vector<std::byte> data(sizeof(Version) + Target.size());
        memcpy(data.data(), &Version, sizeof(Version));
        if (!Target.empty())
        {
            memcpy(data.data() + sizeof(Version), Target.data(), Target.size());
        }
        SetReparse(File, IO_REPARSE_TAG_LX_SYMLINK, data);
    }

    void SetMetadata(HANDLE File, ULONG Version, ULONG Mode)
    {
        IO_STATUS_BLOCK io{};
        if (Version == LXSS_DISTRO_VERSION_2)
        {
            const std::array<ULONG, 3> values{1234, 5678, Mode};
            const std::array<std::string_view, 3> names{"$LXUID", "$LXGID", "$LXMOD"};
            for (size_t index = 0; index < names.size(); ++index)
            {
                SetEa(File, names[index], std::as_bytes(std::span(values).subspan(index, 1)));
            }
        }
        else
        {
            LX_FILE_ATTRIBUTES_EA ea{};
            LX_FILE_ATTRIBUTES_EA_INITIALIZE(&ea);
            ea.Attributes.Mode = Mode;
            ea.Attributes.Uid = 1234;
            ea.Attributes.Gid = 5678;
            ea.Attributes.ModifiedTimeSeconds = 1700000000;
            ea.Attributes.ModifiedTimeNanoSeconds = 123456789;
            THROW_IF_NTSTATUS_FAILED(ZwSetEaFile(File, &io, &ea, sizeof(ea)));
        }
    }

    void SetBinaryXattr(HANDLE File, ULONG Version)
    {
        std::string name = "user.binary";
        std::array<char, 3> bytes{'a', '\0', 'b'};
        if (Version == LXSS_DISTRO_VERSION_2)
        {
            const std::string value("lxeaa\0b", 7);
            SetEa(File, "LX.USER.BINARY", std::as_bytes(std::span(value)));
        }
        else
        {
            // The legacy EA contains a version word and one packed Linux xattr.
            std::vector<std::byte> buffer(4 + 8 + name.size() + bytes.size());
            buffer[2] = std::byte{1};
            buffer[8] = static_cast<std::byte>(bytes.size());
            buffer[10] = static_cast<std::byte>(name.size());
            memcpy(buffer.data() + 11, name.data(), name.size());
            memcpy(buffer.data() + 11 + name.size(), bytes.data(), bytes.size());
            SetEa(File, "LXXATTR", buffer);
        }
    }

    std::vector<std::byte> Export(const std::filesystem::path& Root, ULONG Version)
    {
        std::vector<std::byte> bytes;
        wsl::windows::service::Wsl1Export::ExportRootfs(
            Root, Version, [&](std::span<const std::byte> Data) { bytes.insert(bytes.end(), Data.begin(), Data.end()); });
        return bytes;
    }

    void ValidateRootfs(ULONG Version)
    {
        const filesystem::StagingDirectory root(std::filesystem::temp_directory_path());
        {
            auto handle = Open(root.Path());
            SetMetadata(handle.get(), Version, LX_S_IFDIR | 0755);
        }

        const auto filePath = root.Path() / L"file";
        {
            std::ofstream file(filePath, std::ios::binary);
            file << "payload";
        }
        {
            auto handle = Open(filePath);
            SetMetadata(handle.get(), Version, LX_S_IFREG | 06751);
            SetBinaryXattr(handle.get(), Version);
        }
        VERIFY_WIN32_BOOL_SUCCEEDED(CreateHardLinkW((root.Path() / L"hardlink").c_str(), filePath.c_str(), nullptr));

        const auto linkPath = root.Path() / L"symlink";
        {
            std::ofstream file(linkPath, std::ios::binary);
            if (!LXSS_DISTRO_USES_WSL_FS(Version))
            {
                file << "/missing/tar\\get";
            }
        }
        {
            auto handle = Open(linkPath);
            SetMetadata(handle.get(), Version, LX_S_IFLNK | 0777);
            if (Version == LXSS_DISTRO_VERSION_2)
            {
                SetSymlink(handle.get(), 2, "/missing/tar\\get");
            }
        }

        const auto escapedPath = root.Path() / (Version == LXSS_DISTRO_VERSION_2 ? L"name\uf03awith\uf03fescapes\uf05cbackslash"
                                                                                 : L"name#003Awith#003Fescapes#005Cbackslash");
        std::ofstream(escapedPath).close();
        {
            auto handle = Open(escapedPath);
            SetMetadata(handle.get(), Version, LX_S_IFREG | 0644);
        }

        const auto directoryPath = root.Path() / (Version == LXSS_DISTRO_VERSION_2 ? L"dir#hash" : L"dir#0023hash");
        std::filesystem::create_directory(directoryPath);
        {
            auto handle = Open(directoryPath);
            SetMetadata(handle.get(), Version, LX_S_IFDIR | 0755);
        }
        const auto unicodePath = directoryPath / L"\u00e9-\U0001f600-\uf02f-\uf041";
        std::ofstream(unicodePath).close();
        {
            auto handle = Open(unicodePath);
            SetMetadata(handle.get(), Version, LX_S_IFREG | 0644);
        }

        const auto bytes = Export(root.Path(), Version);
        UniqueReader reader(archive_read_new());
        VERIFY_ARE_EQUAL(ARCHIVE_OK, archive_read_support_format_tar(reader.get()));
        VERIFY_ARE_EQUAL(ARCHIVE_OK, archive_read_open_memory(reader.get(), bytes.data(), bytes.size()));
        archive_entry* entry{};
        size_t files = 0;
        size_t hardlinks = 0;
        bool symlink = false;
        bool escapedName = false;
        bool nestedName = false;
        int result{};
        while ((result = archive_read_next_header(reader.get(), &entry)) == ARCHIVE_OK)
        {
            const std::string path(archive_entry_pathname(entry));
            VERIFY_ARE_EQUAL(1234LL, archive_entry_uid(entry));
            VERIFY_ARE_EQUAL(5678LL, archive_entry_gid(entry));
            if (path == "./file" || path == "./hardlink")
            {
                VERIFY_ARE_EQUAL(06751, static_cast<int>(archive_entry_perm(entry)));
                if (const auto* target = archive_entry_hardlink(entry))
                {
                    VERIFY_IS_TRUE(std::string(target) == "./file" || std::string(target) == "./hardlink");
                    ++hardlinks;
                }
                else
                {
                    std::array<char, 7> data{};
                    VERIFY_ARE_EQUAL(7LL, archive_read_data(reader.get(), data.data(), data.size()));
                    VERIFY_ARE_EQUAL(std::string("payload"), std::string(data.data(), data.size()));
                    ++files;
                    const char* name{};
                    const void* value{};
                    size_t size{};
                    const auto attributes = archive_entry_xattr_reset(entry);
                    VERIFY_IS_TRUE(attributes > 0);
                    for (int index = 0; index < attributes; ++index)
                    {
                        VERIFY_ARE_EQUAL(ARCHIVE_OK, archive_entry_xattr_next(entry, &name, &value, &size));
                        VERIFY_ARE_EQUAL(std::string("user.binary"), std::string(name));
                        VERIFY_ARE_EQUAL(std::string("a\0b", 3), std::string(static_cast<const char*>(value), size));
                    }
                    if (!LXSS_DISTRO_USES_WSL_FS(Version))
                    {
                        VERIFY_ARE_EQUAL(1700000000LL, archive_entry_mtime(entry));
                        VERIFY_ARE_EQUAL(123456789L, archive_entry_mtime_nsec(entry));
                    }
                }
            }
            else if (path == "./symlink")
            {
                VERIFY_ARE_EQUAL(std::string("/missing/tar\\get"), std::string(archive_entry_symlink(entry)));
                symlink = true;
            }
            else if (path == "./name:with?escapes\\backslash")
            {
                escapedName = true;
            }
            else if (path == "./dir#hash/\xc3\xa9-\xf0\x9f\x98\x80-\xef\x80\xaf-\xef\x81\x81")
            {
                nestedName = true;
            }
        }

        VERIFY_ARE_EQUAL(ARCHIVE_EOF, result);
        VERIFY_ARE_EQUAL(size_t{1}, files);
        VERIFY_ARE_EQUAL(size_t{1}, hardlinks);
        VERIFY_IS_TRUE(symlink);
        VERIFY_IS_TRUE(escapedName);
        VERIFY_IS_TRUE(nestedName);
    }

} // namespace

class Wsl1ExportTests
{
    WSL_TEST_CLASS(Wsl1ExportTests)

    TEST_METHOD(ModernMetadataAndLinks)
    {
        ValidateRootfs(LXSS_DISTRO_VERSION_2);
    }

    TEST_METHOD(LegacyMetadataAndLinks)
    {
        ValidateRootfs(LXSS_DISTRO_VERSION_1);
    }

    TEST_METHOD(LegacyRegistrationMetadataAndLinks)
    {
        ValidateRootfs(LXSS_DISTRO_VERSION_LEGACY);
    }

    TEST_METHOD(DirectoryNamesEndingInBackslash)
    {
        for (ULONG version : {LXSS_DISTRO_VERSION_1, LXSS_DISTRO_VERSION_2})
        {
            const filesystem::StagingDirectory root(std::filesystem::temp_directory_path());
            {
                auto handle = Open(root.Path());
                SetMetadata(handle.get(), version, LX_S_IFDIR | 0755);
            }
            const std::wstring suffix = version == LXSS_DISTRO_VERSION_2 ? L"\uf05c" : L"#005C";
            struct Directory
            {
                std::wstring Name;
                std::string ArchiveName;
                ULONG Mode;
                bool Populated;
            };
            const std::array<Directory, 4> directories{{
                {L"empty", "./empty/", 0700, false},
                {L"empty" + suffix, "./empty\\/", 0751, false},
                {L"populated", "./populated/", 0701, true},
                {L"populated" + suffix, "./populated\\/", 0750, true},
            }};
            std::map<std::string, ULONG> expectedModes{{"./", LX_S_IFDIR | 0755}};
            std::map<std::string, std::string> expectedContents;
            for (const auto& directory : directories)
            {
                const auto path = root.Path() / directory.Name;
                std::filesystem::create_directory(path);
                {
                    auto handle = Open(path);
                    SetMetadata(handle.get(), version, LX_S_IFDIR | directory.Mode);
                }
                expectedModes.emplace(directory.ArchiveName, LX_S_IFDIR | directory.Mode);
                if (directory.Populated)
                {
                    const auto child = path / L"child";
                    std::ofstream(child, std::ios::binary) << directory.ArchiveName;
                    auto handle = Open(child);
                    SetMetadata(handle.get(), version, LX_S_IFREG | 0600);
                    expectedModes.emplace(directory.ArchiveName + "child", LX_S_IFREG | 0600);
                    expectedContents.emplace(directory.ArchiveName + "child", directory.ArchiveName);
                }
            }

            const auto bytes = Export(root.Path(), version);
            UniqueReader reader(archive_read_new());
            VERIFY_ARE_EQUAL(ARCHIVE_OK, archive_read_support_format_tar(reader.get()));
            VERIFY_ARE_EQUAL(ARCHIVE_OK, archive_read_open_memory(reader.get(), bytes.data(), bytes.size()));
            archive_entry* entry{};
            int result{};
            while ((result = archive_read_next_header(reader.get(), &entry)) == ARCHIVE_OK)
            {
                const std::string path(archive_entry_pathname(entry));
                VERIFY_ARE_EQUAL(size_t{1}, expectedModes.count(path));
                VERIFY_ARE_EQUAL(expectedModes.at(path), static_cast<ULONG>(archive_entry_mode(entry)));
                expectedModes.erase(path);
                if (archive_entry_filetype(entry) == LX_S_IFREG)
                {
                    const auto& expected = expectedContents.at(path);
                    std::string contents(expected.size(), '\0');
                    VERIFY_ARE_EQUAL(
                        static_cast<la_ssize_t>(contents.size()), archive_read_data(reader.get(), contents.data(), contents.size()));
                    VERIFY_ARE_EQUAL(expected, contents);
                    expectedContents.erase(path);
                }
            }
            VERIFY_ARE_EQUAL(ARCHIVE_EOF, result);
            VERIFY_IS_TRUE(expectedModes.empty());
            VERIFY_IS_TRUE(expectedContents.empty());
        }
    }

    TEST_METHOD(SymlinkVersionsPreserveRawTargets)
    {
        const filesystem::StagingDirectory root(std::filesystem::temp_directory_path());
        {
            auto handle = Open(root.Path());
            SetMetadata(handle.get(), LXSS_DISTRO_VERSION_2, LX_S_IFDIR | 0755);
        }
        const std::string target = "/missing/\\\xff";
        for (ULONG version : {1UL, 2UL})
        {
            const auto path = root.Path() / std::to_wstring(version);
            {
                std::ofstream file(path, std::ios::binary);
                if (version == 1)
                {
                    file << target;
                }
            }
            auto handle = Open(path);
            SetMetadata(handle.get(), LXSS_DISTRO_VERSION_2, LX_S_IFLNK | 0777);
            SetSymlink(handle.get(), version, version == 2 ? std::string_view(target) : std::string_view{});
        }
        const auto bytes = Export(root.Path(), LXSS_DISTRO_VERSION_2);
        UniqueReader reader(archive_read_new());
        VERIFY_ARE_EQUAL(ARCHIVE_OK, archive_read_support_format_tar(reader.get()));
        VERIFY_ARE_EQUAL(ARCHIVE_OK, archive_read_open_memory(reader.get(), bytes.data(), bytes.size()));
        archive_entry* entry{};
        size_t links = 0;
        int result{};
        while ((result = archive_read_next_header(reader.get(), &entry)) == ARCHIVE_OK)
        {
            if (const auto* link = archive_entry_symlink(entry))
            {
                VERIFY_ARE_EQUAL(target, std::string(link));
                ++links;
            }
        }
        VERIFY_ARE_EQUAL(ARCHIVE_EOF, result);
        VERIFY_ARE_EQUAL(size_t{2}, links);
    }

    TEST_METHOD(SpecialFilesAndXattrFiltering)
    {
        const filesystem::StagingDirectory root(std::filesystem::temp_directory_path());
        {
            auto handle = Open(root.Path());
            SetMetadata(handle.get(), LXSS_DISTRO_VERSION_2, LX_S_IFDIR | 0755);
            const std::string empty = "lxea";
            const std::string value = "lxeavalue";
            SetEa(handle.get(), "LX.USER.EMPTY", std::as_bytes(std::span(empty)));
            SetEa(handle.get(), "LX.SECURITY.TEST", std::as_bytes(std::span(value)));
            SetEa(handle.get(), "LX.TRUSTED.TEST", std::as_bytes(std::span(value)));
            SetEa(handle.get(), "LX.USER.BADHEADER", std::as_bytes(std::span(value).subspan(4)));
            SetEa(handle.get(), "LX.SYSTEM.IGNORED", std::as_bytes(std::span(value)));
            SetEa(handle.get(), "OTHER", std::as_bytes(std::span(value)));
        }
        const std::array<ULONG, 4> modes{LX_S_IFCHR, LX_S_IFBLK, LX_S_IFIFO, LX_S_IFSOCK};
        const std::array<ULONG, 4> tags{IO_REPARSE_TAG_LX_CHR, IO_REPARSE_TAG_LX_BLK, IO_REPARSE_TAG_LX_FIFO, IO_REPARSE_TAG_AF_UNIX};
        for (size_t index = 0; index < modes.size(); ++index)
        {
            const auto path = root.Path() / std::to_wstring(index);
            std::ofstream(path).close();
            auto handle = Open(path);
            SetMetadata(handle.get(), LXSS_DISTRO_VERSION_2, modes[index] | 0600);
            const std::array<ULONG, 2> device{8, 257};
            SetEa(handle.get(), "$LXDEV", std::as_bytes(std::span(device)));
            SetReparse(handle.get(), tags[index], {});
        }
        const auto bytes = Export(root.Path(), LXSS_DISTRO_VERSION_2);
        UniqueReader reader(archive_read_new());
        VERIFY_ARE_EQUAL(ARCHIVE_OK, archive_read_support_format_tar(reader.get()));
        VERIFY_ARE_EQUAL(ARCHIVE_OK, archive_read_open_memory(reader.get(), bytes.data(), bytes.size()));
        archive_entry* entry{};
        size_t files = 0;
        int result{};
        while ((result = archive_read_next_header(reader.get(), &entry)) == ARCHIVE_OK)
        {
            if (archive_entry_filetype(entry) == LX_S_IFDIR)
            {
                std::map<std::string, std::string> attributes;
                const char* name{};
                const void* value{};
                size_t size{};
                archive_entry_xattr_reset(entry);
                while (archive_entry_xattr_next(entry, &name, &value, &size) == ARCHIVE_OK)
                {
                    attributes[name] = size == 0 ? std::string{} : std::string(static_cast<const char*>(value), size);
                }
                VERIFY_ARE_EQUAL(size_t{3}, attributes.size());
                VERIFY_ARE_EQUAL(std::string{}, attributes.at("user.empty"));
                VERIFY_ARE_EQUAL(std::string("value"), attributes.at("security.test"));
                VERIFY_ARE_EQUAL(std::string("value"), attributes.at("trusted.test"));
            }
            else
            {
                const auto index = std::stoul(std::string(archive_entry_pathname(entry)).substr(2));
                VERIFY_IS_TRUE(index < 3);
                VERIFY_ARE_EQUAL(modes.at(index), static_cast<ULONG>(archive_entry_filetype(entry)));
                if (index < 2)
                {
                    VERIFY_ARE_EQUAL(8LL, archive_entry_rdevmajor(entry));
                    VERIFY_ARE_EQUAL(257LL, archive_entry_rdevminor(entry));
                }
                ++files;
            }
        }
        VERIFY_ARE_EQUAL(ARCHIVE_EOF, result);
        VERIFY_ARE_EQUAL(size_t{3}, files);
    }

    TEST_METHOD(MalformedEncodingsFailWithoutChangingSource)
    {
        for (const auto* name :
             {L"bad#123", L"bad#00G0", L"bad#0000", L"bad#002Fname", L"bad#D800", L"bad#D801", L"bad#DC00", L"bad#D800#0041"})
        {
            const filesystem::StagingDirectory root(std::filesystem::temp_directory_path());
            {
                auto handle = Open(root.Path());
                SetMetadata(handle.get(), LXSS_DISTRO_VERSION_1, LX_S_IFDIR | 0755);
            }
            const auto path = root.Path() / name;
            std::ofstream(path).close();
            {
                auto handle = Open(path);
                SetMetadata(handle.get(), LXSS_DISTRO_VERSION_1, LX_S_IFREG | 0644);
            }
            const auto result = wil::ResultFromException([&] { Export(root.Path(), LXSS_DISTRO_VERSION_1); });
            VERIFY_IS_TRUE(
                result == HRESULT_FROM_WIN32(ERROR_INVALID_DATA) || result == HRESULT_FROM_WIN32(ERROR_INVALID_NAME) ||
                result == HRESULT_FROM_WIN32(ERROR_NO_UNICODE_TRANSLATION));
            VERIFY_IS_TRUE(std::filesystem::exists(path));
        }
        {
            const filesystem::StagingDirectory root(std::filesystem::temp_directory_path());
            {
                auto handle = Open(root.Path());
                SetMetadata(handle.get(), LXSS_DISTRO_VERSION_1, LX_S_IFDIR | 0755);
                std::array<std::byte, 12> truncated{};
                truncated[2] = std::byte{1};
                truncated[8] = std::byte{0xff};
                truncated[10] = std::byte{1};
                SetEa(handle.get(), "LXXATTR", truncated);
            }
            const auto result = wil::ResultFromException([&] { Export(root.Path(), LXSS_DISTRO_VERSION_1); });
            VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), result);
            VERIFY_IS_TRUE(std::filesystem::is_directory(root.Path()));
        }
        for (ULONG version : {2UL, 3UL})
        {
            const filesystem::StagingDirectory root(std::filesystem::temp_directory_path());
            {
                auto handle = Open(root.Path());
                SetMetadata(handle.get(), LXSS_DISTRO_VERSION_2, LX_S_IFDIR | 0755);
            }
            const auto path = root.Path() / L"badlink";
            std::ofstream(path).close();
            {
                auto handle = Open(path);
                SetMetadata(handle.get(), LXSS_DISTRO_VERSION_2, LX_S_IFLNK | 0777);
                SetSymlink(handle.get(), version, std::string_view("bad\0target", 10));
            }
            const auto result = wil::ResultFromException([&] { Export(root.Path(), LXSS_DISTRO_VERSION_2); });
            VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), result);
            auto handle = Open(path);
            VERIFY_IS_TRUE(!!handle);
        }
    }

    TEST_METHOD(MissingMetadataFailsWithoutChangingSource)
    {
        const filesystem::StagingDirectory root(std::filesystem::temp_directory_path());
        const auto result = wil::ResultFromException([&] { Export(root.Path(), LXSS_DISTRO_VERSION_2); });
        VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_INVALID_DATA), result);
        VERIFY_IS_TRUE(std::filesystem::is_directory(root.Path()));
    }

    TEST_METHOD(SparseFilesRemainSparse)
    {
        const filesystem::StagingDirectory root(std::filesystem::temp_directory_path());
        {
            auto handle = Open(root.Path());
            SetMetadata(handle.get(), LXSS_DISTRO_VERSION_2, LX_S_IFDIR | 0755);
        }
        const auto path = root.Path() / L"sparse";
        std::ofstream(path).close();
        {
            auto handle = Open(path);
            SetMetadata(handle.get(), LXSS_DISTRO_VERSION_2, LX_S_IFREG | 0600);
            DWORD returned{};
            VERIFY_WIN32_BOOL_SUCCEEDED(DeviceIoControl(handle.get(), FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr));
            LARGE_INTEGER size{};
            size.QuadPart = 1024 * 1024;
            VERIFY_WIN32_BOOL_SUCCEEDED(SetFilePointerEx(handle.get(), size, nullptr, FILE_BEGIN));
            VERIFY_WIN32_BOOL_SUCCEEDED(SetEndOfFile(handle.get()));
        }

        const auto bytes = Export(root.Path(), LXSS_DISTRO_VERSION_2);
        VERIFY_IS_TRUE(bytes.size() < 32768);
        UniqueReader reader(archive_read_new());
        VERIFY_ARE_EQUAL(ARCHIVE_OK, archive_read_support_format_tar(reader.get()));
        VERIFY_ARE_EQUAL(ARCHIVE_OK, archive_read_open_memory(reader.get(), bytes.data(), bytes.size()));
        archive_entry* entry{};
        bool found = false;
        int result{};
        while ((result = archive_read_next_header(reader.get(), &entry)) == ARCHIVE_OK)
        {
            if (std::string(archive_entry_pathname(entry)) == "./sparse")
            {
                VERIFY_ARE_EQUAL(1024 * 1024LL, archive_entry_size(entry));
                std::array<char, 128> data{};
                data.fill('x');
                VERIFY_ARE_EQUAL(128LL, archive_read_data(reader.get(), data.data(), data.size()));
                VERIFY_IS_TRUE(std::all_of(data.begin(), data.end(), [](char Value) { return Value == '\0'; }));
                found = true;
            }
        }
        VERIFY_ARE_EQUAL(ARCHIVE_EOF, result);
        VERIFY_IS_TRUE(found);
    }

    TEST_METHOD(CancellationAndOutputFailurePropagate)
    {
        const filesystem::StagingDirectory root(std::filesystem::temp_directory_path());
        {
            auto handle = Open(root.Path());
            SetMetadata(handle.get(), LXSS_DISTRO_VERSION_2, LX_S_IFDIR | 0755);
        }

        wil::unique_event cancelled(wil::EventOptions::ManualReset);
        cancelled.SetEvent();
        const auto cancelledResult = wil::ResultFromException([&] {
            wsl::windows::service::Wsl1Export::ExportRootfs(
                root.Path(), LXSS_DISTRO_VERSION_2, [](auto) { VERIFY_FAIL(L"Unexpected output"); }, cancelled.get());
        });
        VERIFY_ARE_EQUAL(HRESULT_FROM_WIN32(ERROR_CANCELLED), cancelledResult);
        const auto writeResult = wil::ResultFromException([&] {
            wsl::windows::service::Wsl1Export::ExportRootfs(root.Path(), LXSS_DISTRO_VERSION_2, [](auto) { THROW_HR(E_ABORT); });
        });
        VERIFY_ARE_EQUAL(E_ABORT, writeResult);
        VERIFY_IS_TRUE(std::filesystem::is_directory(root.Path()));
    }
};

} // namespace Wsl1ExportTests
