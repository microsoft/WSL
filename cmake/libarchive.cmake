# Copyright (C) Microsoft Corporation. All rights reserved.

function(add_wsl_libarchive)
    # libarchive sources reuse static function names across translation units.
    set(CMAKE_UNITY_BUILD OFF)
    set(BUILD_SHARED_LIBS OFF)
    set(MSVC_USE_STATIC_CRT ON)
    set(POSIX_REGEX_LIB NONE CACHE STRING "libarchive POSIX regular expression provider" FORCE)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

    # Only the uncompressed archive API is needed, not command-line tools or external codecs.
    foreach(feature TAR CPIO CAT UNZIP TEST INSTALL OPENSSL MBEDTLS NETTLE MD LIBB2
                    LZ4 LZO LZMA ZSTD ZLIB BZip2 LIBXML2 BSDXML EXPAT WIN32_XMLLITE
                    PCREPOSIX PCRE2POSIX LIBGCC CNG ICONV ACL)
        set(ENABLE_${feature} OFF)
    endforeach()

    FetchContent_Declare(libarchive
        URL https://github.com/libarchive/libarchive/releases/download/v3.8.11/libarchive-3.8.11.tar.gz
        URL_HASH SHA256=900fe9fc7237c2b04f090f3c3648de8fe597525771f5035016537ce2d667d12b)
    FetchContent_MakeAvailable(libarchive)

    # libarchive's Windows pax writer otherwise turns literal Linux backslashes into separators,
    # including inside symlink targets. This private build only archives already-POSIX paths.
    set(pax_source "${libarchive_SOURCE_DIR}/libarchive/archive_write_set_format_pax.c")
    file(READ "${pax_source}" pax_contents)
    set(windows_conversion "__la_win_entry_in_posix_pathseparator(entry_original)")
    set(posix_copy "archive_entry_clone(entry_original) /* WSL: preserve POSIX names */")
    string(FIND "${pax_contents}" "${windows_conversion}" conversion_offset)
    if(NOT conversion_offset EQUAL -1)
        string(REPLACE "${windows_conversion}" "${posix_copy}" pax_contents "${pax_contents}")
        file(WRITE "${pax_source}" "${pax_contents}")
    else()
        string(FIND "${pax_contents}" "${posix_copy}" patched_offset)
        if(patched_offset EQUAL -1)
            message(FATAL_ERROR "The libarchive POSIX pathname patch no longer matches")
        endif()
    endif()

    target_include_directories(archive_static INTERFACE ${libarchive_SOURCE_DIR}/libarchive)
    target_compile_definitions(archive_static INTERFACE LIBARCHIVE_STATIC)
    set_target_properties(archive_static PROPERTIES FOLDER dependencies)
endfunction()

add_wsl_libarchive()
