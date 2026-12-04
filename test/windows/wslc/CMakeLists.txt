# WSLC Tests
#
# Shared fixtures and helpers live in ../common/.

file(GLOB_RECURSE WSLC_TEST_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp
)

file(GLOB_RECURSE WSLC_TEST_HEADERS CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/*.h
)

# Add the sources to the parent wsltests target.
# This ensures they're compiled into the main test binary.
target_sources(wsltests PRIVATE
    ${WSLC_TEST_SOURCES}
    ${WSLC_TEST_HEADERS}
)

set(COMPOSE_SAMPLE_FILES
    "${CMAKE_SOURCE_DIR}/doc/samples/compose/README.md"
    "${CMAKE_SOURCE_DIR}/doc/samples/compose/hello/compose.yaml"
    "${CMAKE_SOURCE_DIR}/doc/samples/compose/hello/README.md"
    "${CMAKE_SOURCE_DIR}/doc/samples/compose/network/compose.yaml"
    "${CMAKE_SOURCE_DIR}/doc/samples/compose/network/README.md"
    "${CMAKE_SOURCE_DIR}/doc/samples/compose/web/compose.yaml"
    "${CMAKE_SOURCE_DIR}/doc/samples/compose/web/README.md"
    "${CMAKE_SOURCE_DIR}/doc/samples/compose/web/site/index.html"
)

add_custom_target(compose-samples SOURCES ${COMPOSE_SAMPLE_FILES})
set_target_properties(compose-samples PROPERTIES FOLDER samples)
source_group(TREE "${CMAKE_SOURCE_DIR}/doc/samples/compose" FILES ${COMPOSE_SAMPLE_FILES})

foreach(sample_file IN LISTS COMPOSE_SAMPLE_FILES)
    file(RELATIVE_PATH sample_path "${CMAKE_SOURCE_DIR}/doc/samples/compose" "${sample_file}")
    configure_file("${sample_file}"
        "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/${CMAKE_BUILD_TYPE}/compose-samples/${sample_path}"
        COPYONLY)
endforeach()

# N.B. These sources are compiled into wsltests, which is defined in the parent
# directory. Source file properties are scoped to the directory that sets them,
# so they would be ignored here. The precompiled header comes from the target
# instead, via target_precompile_headers(wsltests REUSE_FROM common).

# Add include directories needed for WSLC tests.
target_include_directories(wsltests PRIVATE
    ${CMAKE_SOURCE_DIR}/test
    ${CMAKE_SOURCE_DIR}/test/windows
    ${CMAKE_SOURCE_DIR}/test/windows/common
    ${CMAKE_SOURCE_DIR}/test/windows/wslc
    ${CMAKE_SOURCE_DIR}/src/windows/wslc/core
    ${CMAKE_SOURCE_DIR}/src/windows/wslc/commands
    ${CMAKE_SOURCE_DIR}/src/windows/wslc/arguments
    ${CMAKE_SOURCE_DIR}/src/windows/wslc/services
    ${CMAKE_SOURCE_DIR}/src/windows/wslc/tasks
)
