# Test-only modules do not use dmdevfs's release package or implement dmfsi.
unset(DMOD_DMR_PATH)
set(DMOD_DIF_IMPLS "")
set(DMOD_MAL_IMPLS "")

# dmdrvi 2.17 adds LoRa and includes the friends-group ioctl.
set(DMDEVFS_TEST_DMDRVI "dmdrvi@>=2.17")
# Since 0.16, the service manager implementation is a separate module.
set(DMDEVFS_TEST_LIBSYSTEMD "libsystemd@>=0.16")

find_program(DMF_GET_EXECUTABLE dmf-get HINTS ${DMOD_TOOLS_BIN_DIR} REQUIRED)
find_program(DMOD_LOADER_EXECUTABLE dmod_loader HINTS ${DMOD_TOOLS_BIN_DIR} REQUIRED)
set(DMDEVFS_TEST_ENV
    "DMOD_DMF_DIR=${DMOD_DMF_DIR}"
    "DMOD_DMFC_DIR=${DMOD_DMF_DIR}"
)

# Test modules load fixtures from this directory. Relative paths also fit the
# stable implementation's limit on configuration file paths. Bound the captured
# output so a runaway scan cannot exhaust CTest's memory before its timeout.
function(dmdevfs_register_test name)
    add_test(NAME ${name}
        COMMAND ${CMAKE_COMMAND} -E env ${DMDEVFS_TEST_ENV}
            bash -o pipefail -c [=["$@" 2>&1 | { head -c 262144; cat >/dev/null; }]=]
            bash "${DMOD_LOADER_EXECUTABLE}" "${DMOD_DMF_DIR}/${name}.dmf"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    )
    set_tests_properties(${name} PROPERTIES FIXTURES_REQUIRED dmdevfs_dependencies TIMEOUT 180)
    set_property(DIRECTORY APPEND PROPERTY DMDEVFS_TEST_MODULES ${name})
endfunction()

# The test modules use these helpers at runtime, so their dependencies are
# installed alongside the test dependencies below.
add_subdirectory(mockdrv)
add_subdirectory(testsvc)

set(DMOD_MODULE_VERSION     ${PROJECT_VERSION})
set(DMOD_AUTHOR_NAME        "Patryk Kubiak")
set(DMOD_STACK_SIZE         2048)
set(DMOD_PRIORITY           0)

# test_dmdevfs - libsystemd node reporting
set(DMOD_MODULE_NAME        test_dmdevfs)
dmod_add_test(${DMOD_MODULE_NAME} ${DMOD_MODULE_VERSION}
    test_dmdevfs.c
)
target_include_directories(${DMOD_MODULE_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/mockdrv
)
target_compile_definitions(${DMOD_MODULE_NAME} PRIVATE
    DMDEVFS_TEST_FIXTURES_DIR="fixtures"
)
dmod_link_modules(${DMOD_MODULE_NAME}
    ${DMDEVFS_TEST_DMDRVI}
    dmini
    dmfsi
    dmhaman
    dmosi
    ${DMDEVFS_TEST_LIBSYSTEMD}
)
dmdevfs_register_test(${DMOD_MODULE_NAME})

# test_dmdevmon - the dmdevmon monitor loop. Compiles the loop's source
# (the unit under test) into the test; the service's main.c, which only
# adds the file API and libsystemd around it, cannot run on the host loader
# (no dmvfs there).
set(DMOD_MODULE_NAME        test_dmdevmon)
dmod_add_test(${DMOD_MODULE_NAME} ${DMOD_MODULE_VERSION}
    test_dmdevmon.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/dmdevmon/src/dmdevmon.c
)
target_include_directories(${DMOD_MODULE_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/mockdrv
    ${CMAKE_CURRENT_SOURCE_DIR}/../services/dmdevmon/src
)
target_compile_definitions(${DMOD_MODULE_NAME} PRIVATE
    DMDEVFS_TEST_FIXTURES_DIR="fixtures"
)
dmod_link_modules(${DMOD_MODULE_NAME}
    dmfsi
    ${DMDEVFS_TEST_DMDRVI}
    dmhaman
    dmosi
)
dmdevfs_register_test(${DMOD_MODULE_NAME})

# test_partitions - partition nodes (MBR/GPT) on the test driver's medium
set(DMOD_MODULE_NAME        test_partitions)
dmod_add_test(${DMOD_MODULE_NAME} ${DMOD_MODULE_VERSION}
    test_partitions.c
)
target_include_directories(${DMOD_MODULE_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/mockdrv
)
target_compile_definitions(${DMOD_MODULE_NAME} PRIVATE
    DMDEVFS_TEST_FIXTURES_DIR="fixtures"
)
dmod_link_modules(${DMOD_MODULE_NAME}
    dmfsi
    ${DMDEVFS_TEST_DMDRVI}
    dmhaman
    dmosi
    ${DMDEVFS_TEST_LIBSYSTEMD}
)
dmdevfs_register_test(${DMOD_MODULE_NAME})

# test_order - configuration order by driver_order (negative, default, positive)
set(DMOD_MODULE_NAME        test_order)
dmod_add_test(${DMOD_MODULE_NAME} ${DMOD_MODULE_VERSION}
    test_order.c
)
target_include_directories(${DMOD_MODULE_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/mockdrv
)
target_compile_definitions(${DMOD_MODULE_NAME} PRIVATE
    DMDEVFS_TEST_FIXTURES_DIR="fixtures"
)
dmod_link_modules(${DMOD_MODULE_NAME}
    dmfsi
    ${DMDEVFS_TEST_DMDRVI}
    dmhaman
    dmosi
    ${DMDEVFS_TEST_LIBSYSTEMD}
)
dmdevfs_register_test(${DMOD_MODULE_NAME})

# test_config_dir - configuration directories of mount points (DMDEVFS_IOCTL_ADD_CONFIG_DIR)
set(DMOD_MODULE_NAME        test_config_dir)
dmod_add_test(${DMOD_MODULE_NAME} ${DMOD_MODULE_VERSION}
    test_config_dir.c
)
target_include_directories(${DMOD_MODULE_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/mockdrv
)
target_compile_definitions(${DMOD_MODULE_NAME} PRIVATE
    DMDEVFS_TEST_FIXTURES_DIR="fixtures"
)
dmod_link_modules(${DMOD_MODULE_NAME}
    dmfsi
    ${DMDEVFS_TEST_DMDRVI}
    dmosi
)
dmdevfs_register_test(${DMOD_MODULE_NAME})

# Mount teardown while asynchronous node probing is in flight.
set(DMOD_MODULE_NAME test_mount_lifetime)
dmod_add_test(${DMOD_MODULE_NAME} ${DMOD_MODULE_VERSION} test_mount_lifetime.c)
target_include_directories(${DMOD_MODULE_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/mockdrv)
dmod_link_modules(${DMOD_MODULE_NAME} dmfsi dmosi)
dmdevfs_register_test(${DMOD_MODULE_NAME})

# Install into the shared DMF directory once, before any loader starts. CTest
# also runs this fixture when selecting an individual test with -R.
get_property(DMDEVFS_TEST_MODULES DIRECTORY PROPERTY DMDEVFS_TEST_MODULES)
add_test(NAME dmdevfs_install_test_dependencies
    COMMAND ${CMAKE_COMMAND} -E env ${DMDEVFS_TEST_ENV}
        bash -ec [=[
            installer=$1
            shift
            for module in "$@"; do
                "$installer" install -d "$DMOD_DMF_DIR/$module.dmd" -y
            done
            "$installer" install 'libsystemd_core@>=0.16' -y
        ]=] bash "${DMF_GET_EXECUTABLE}"
        dmdevfs dmdevfs_mockdrv dmdevfs_testsvc ${DMDEVFS_TEST_MODULES}
)
set_tests_properties(dmdevfs_install_test_dependencies PROPERTIES
    FIXTURES_SETUP dmdevfs_dependencies
    TIMEOUT 300
)
