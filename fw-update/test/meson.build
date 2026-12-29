fw_update_test_sources = [
    'fake_dbusutil.cpp',
    '../activation.cpp',
    '../aggregate_update_manager.cpp',
    '../item_update_manager.cpp',
    '../em_config.cpp',
    '../inventory_manager.cpp',
    '../package_parser.cpp',
    '../component_updater.cpp',
    '../device_updater.cpp',
    '../firmware_inventory_manager.cpp',
    '../update_manager.cpp',
    '../update.cpp',
    '../config.cpp',
    '../firmware_inventory.cpp',
    '../package_signature.cpp',
    '../../common/utils.cpp',
    '../../common/test/mocked_utils.hpp',
    '../other_device_update_manager.cpp',
    '../fw_update_utility.cpp',
    '../oem-nvidia/debug_token.cpp',
    '../systemd_interface.cpp',
]

if get_option('oem-nvidia').enabled()
    fw_update_test_sources += [
        '../../oem/nvidia/common/em_device.cpp',
        '../oem-nvidia/reference_manifest.cpp',
    ]
endif

openssl = dependency('openssl', required: true)

# Every test links the same fw-update sources, built with the same flags.
# Compile them once and link them into each test, instead of listing them as
# sources of all ~27 executables: that compiled each file ~27 times and gave
# compile_commands.json one entry per copy, so clang-tidy also checked each
# file ~27 times.
#
# link_whole keeps every object (as when they were sources) and puts them
# after the test's own object on the link line. Some tests rely on that order:
# they include fw-update headers with DBusHandler redefined to a fake, and
# their copies of the inline functions must be the ones the linker keeps.
fw_update_test_cpp_args = [
    # Make coroutine D-Bus awaitables (coGetSubTree / coGetDbusProperty /
    # coGetServiceMap) become trivial no-op stubs in test builds. Without
    # this the awaitables would call into asio and try to drive the bus.
    '-DMOCK_DBUS_ASYNC_UTILS',
    '-DPLDM_FW_UPDATE_ASIO_CONNECTION_PROVIDER=pldm::utils::RecordingAsioConnectionProvider',
]
fw_update_test_include_dirs = ['../../pldmd', 'include']
fw_update_test_deps = [
    gmock,
    gtest,
    libpldm_dep,
    libpldmutils,
    nlohmann_json_dep,
    phosphor_dbus_interfaces,
    phosphor_logging_dep,
    sdbusplus,
    sdeventplus,
    openssl,
]

# test/meson.build builds these sources into pldmd_internal_test with its own
# flags, so it still needs them as sources.
fw_update_test_src = declare_dependency(sources: fw_update_test_sources)

# Internal tests that #include one of the sources themselves must not link
# that source a second time, so those sources get a library each.
fw_update_test_excluded_source = {
    'config_internal_test': '../config.cpp',
    'em_config_internal_test': '../em_config.cpp',
    'activation_test': '../activation.cpp',
    'firmware_inventory_internal_thread_test': '../firmware_inventory.cpp',
    'update_manager_internal_test': '../update_manager.cpp',
}
fw_update_test_optional_sources = fw_update_test_excluded_source.values()

fw_update_test_common_sources = []
foreach src : fw_update_test_sources
    if src not in fw_update_test_optional_sources
        fw_update_test_common_sources += src
    endif
endforeach

fw_update_test_common_lib = static_library(
    'fw_update_test_common',
    fw_update_test_common_sources,
    cpp_args: fw_update_test_cpp_args,
    implicit_include_directories: false,
    include_directories: fw_update_test_include_dirs,
    dependencies: fw_update_test_deps,
    build_by_default: false,
    # Not PIC, as the per-test objects were: -fPIC adds untestable EH branches.
    pic: false,
)

fw_update_test_optional_libs = {}
foreach src : fw_update_test_optional_sources
    fw_update_test_optional_libs += {
        src: static_library(
            'fw_update_test_' + src.underscorify(),
            src,
            cpp_args: fw_update_test_cpp_args,
            implicit_include_directories: false,
            include_directories: fw_update_test_include_dirs,
            dependencies: fw_update_test_deps,
            build_by_default: false,
            pic: false,
        ),
    }
endforeach

tests = [
    'activation_real_update_manager_test',
    'activation_test',
    'command_diagnostics_test',
    'component_updater_test',
    'config_internal_test',
    'config_test',
    'dbusutil_internal_test',
    'debug_token_internal_test',
    'device_updater_firmware_update_test',
    'device_updater_test',
    'em_config_internal_test',
    'error_handling_test',
    'firmware_inventory_internal_thread_test',
    'firmware_inventory_manager_test',
    'firmware_inventory_test',
    'inventory_manager_internal_test',
    'inventory_manager_test',
    'item_update_manager_test',
    'manager_internal_test',
    'other_device_update_manager_test',
    'package_parser_stub_error_test',
    'package_parser_test',
    'package_signature_test',
    'update_and_utility_test',
    'update_manager_downstream_pkg_association_test',
    'update_manager_internal_test',
    'update_manager_pkg_association_test',
    'update_manager_test',
]

if get_option('oem-nvidia').enabled()
    tests += ['em_device_policy_test', 'reference_manifest_test']
endif

foreach t : tests
    excluded = fw_update_test_excluded_source.get(t, '')
    test_link_whole = [fw_update_test_common_lib]
    foreach src, lib : fw_update_test_optional_libs
        if src != excluded
            test_link_whole += lib
        endif
    endforeach

    test_cpp_args = fw_update_test_cpp_args
    test_link_args = []
    if t == 'debug_token_internal_test' or t == 'other_device_update_manager_test'
        test_cpp_args += ['-fno-access-control']
    elif t == 'package_signature_test'
        test_link_args = [
            '-Wl,--wrap=EVP_PKEY_CTX_new',
            '-Wl,--wrap=EVP_PKEY_verify_init',
            '-Wl,--wrap=EVP_PKEY_verify',
            '-Wl,--wrap=EVP_DigestInit_ex',
            '-Wl,--wrap=EVP_DigestUpdate',
            '-Wl,--wrap=EVP_DigestFinal',
        ]
    endif

    test(
        t,
        executable(
            t.underscorify(),
            t + '.cpp',
            cpp_args: test_cpp_args,
            link_args: test_link_args,
            link_whole: test_link_whole,
            implicit_include_directories: false,
            include_directories: fw_update_test_include_dirs,
            dependencies: fw_update_test_deps,
        ),
        is_parallel: t != 'dbusutil_internal_test',
        workdir: meson.current_source_dir(),
        suite: non_valgrind_test_suites,
    )
endforeach
