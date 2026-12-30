set(SOURCES
    ${LIBURING_SRC}/setup.c
    ${LIBURING_SRC}/queue.c
    ${LIBURING_SRC}/register.c
    ${LIBURING_SRC}/syscall.c
    ${LIBURING_SRC}/version.c)

# Generate the headers for WSL's pinned Linux SDK without running liburing's Unix configure script on Windows.
file(CONFIGURE OUTPUT "${liburing_BINARY_DIR}/include/liburing/compat.h" CONTENT [[
#pragma once
#include <linux/blkdev.h>
#include <linux/openat2.h>
#include <linux/time_types.h>
]])

file(CONFIGURE OUTPUT "${liburing_BINARY_DIR}/include/liburing/io_uring_version.h" CONTENT [[
#pragma once
#define IO_URING_VERSION_MAJOR @LIBURING_VERSION_MAJOR@
#define IO_URING_VERSION_MINOR @LIBURING_VERSION_MINOR@
]])

file(GLOB_RECURSE HEADERS "${LIBURING_SRC}/*.h" "${liburing_BINARY_DIR}/include/*.h")
list(APPEND LINUX_CFLAGS -U_POSIX_C_SOURCE -Wno-gnu-pointer-arith -DLIBURING_INTERNAL -D_LARGEFILE_SOURCE -D_FILE_OFFSET_BITS=64)
add_linux_library(liburing "${SOURCES}" "${HEADERS}")
set_target_properties(liburing PROPERTIES FOLDER linux)