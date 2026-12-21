project(
    'pldm',
    'cpp',
    version: '0.1',
    meson_version: '>=1.1.1',
    default_options: [
        'warning_level=3',
        'default_library=shared',
        'werror=true',
        'cpp_std=c++23',
        'buildtype=debugoptimized',
    ],
)

# Wno-psabi reduces the number of "Note:" messages when cross-compiling some STL
# stuff for ARM. See https://stackoverflow.com/questions/48149323/strange-gcc-warning-when-compiling-qt-project
# Basically, gcc 6 and gcc 7 are not ABI compatible, but since the whole OpenBMC
# project uses the same compiler, we can safely ignmore these info notes.
add_project_arguments('-Wno-psabi', language: 'cpp')

# Disable FORTIFY_SOURCE when compiling with no optimization
if (get_option('optimization') == '0')
    add_project_arguments('-U_FORTIFY_SOURCE', language: 'cpp')
    message('Disabling FORTIFY_SOURCE as optimization is set to 0')
endif

if get_option('use_fuzz').enabled()
    add_global_arguments('-DFUZZ_TEST', language: ['c', 'cpp'])
endif

package_datadir = join_paths(
    get_option('prefix'),
    get_option('datadir'),
    meson.project_name(),
)
package_localstatedir = join_paths(
    get_option('prefix'),
    get_option('localstatedir'),
    meson.project_name(),
)

conf_data = configuration_data()
cpp = meson.get_compiler('cpp')

# Disable subobject-linkage warning for coroutine frames with lambda expressions
# This warning occurs when using lambda expressions with stdexec::then() in coroutines
if cpp.has_argument('-Wno-subobject-linkage')
    add_project_arguments('-Wno-subobject-linkage', language: 'cpp')
endif

# GCC 15 warns about template bodies redeclared with different access in
# third-party headers (Boost ASIO via sdbusplus). Suppress to avoid -Werror.
if cpp.has_argument('-Wno-template-body')
    add_project_arguments('-Wno-template-body', language: 'cpp')
endif

# Enable POSIX poll APIs in libpldm
if cpp.has_header('poll.h')
    conf_data.set('PLDM_HAS_POLL', 1)
endif
conf_data.set_quoted('HOST_JSONS_DIR', join_paths(package_datadir, 'host'))

if get_option('omit-heartbeat').enabled()
    add_project_arguments('-DOMIT_HEARTBEAT', language: 'cpp')
endif

if get_option('fw-update-skip-package-size-check').enabled()
    add_project_arguments('-DSKIP_PACKAGE_SIZE_CHECK', language: ['c', 'cpp'])
endif

if (get_option('pldm-package-verification') == 'authentication')
    add_project_arguments('-DPLDM_PACKAGE_VERIFICATION', language: ['c', 'cpp'])
endif
if get_option('pldm-package-verification-must-be-signed').enabled()
    add_project_arguments(
        '-DPLDM_PACKAGE_VERIFICATION_MUST_BE_SIGNED',
        language: ['c', 'cpp'],
    )
endif
if (get_option('pldm-package-verification') == 'integrity')
    add_project_arguments(
        '-DPLDM_PACKAGE_INTEGRITY_CHECK',
        language: ['c', 'cpp'],
    )
endif

conf_data.set(
    'CALCULATE_DIGEST_CHUNK_SIZE',
    get_option('pldm-package-verification-calculate-digest-chunk-size'),
)
conf_data.set(
    'CALCULATE_DIGEST_TIMER_INTERVAL',
    get_option('pldm-package-verification-timer-interval'),
)

if get_option('pldm-type2').enabled()
    add_project_arguments('-DPLDM_TYPE2', language: ['c', 'cpp'])
endif
if get_option('oem-nvidia').enabled()
    add_project_arguments('-DOEM_NVIDIA', language: ['c', 'cpp'])
endif
if get_option('debug-token').enabled()
    add_project_arguments('-DDEBUG_TOKEN', language: ['c', 'cpp'])
endif
conf_data.set('PLDM_VERBOSITY', get_option('verbosity'))
if get_option('fw-debug').enabled()
    conf_data.set('FWDEBUG', '--fw-debug')
endif
conf_data.set(
    'NUMBER_OF_REQUEST_RETRIES',
    get_option('number-of-request-retries'),
)
conf_data.set(
    'COMPLETE_COMMANDS_TIMEOUT_SECONDS',
    get_option('complete-commands-timeout-seconds'),
)
conf_data.set(
    'NUMBER_OF_COMMAND_ATTEMPTS',
    get_option('number-of-command-attempts'),
)
conf_data.set(
    'INSTANCE_ID_EXPIRATION_INTERVAL',
    get_option('instance-id-expiration-interval'),
)
conf_data.set('RESPONSE_TIME_OUT', get_option('response-time-out'))
conf_data.set(
    'EVENT_MESSAGE_BUFFER_SIZE_MAX',
    get_option('event-message-buffer-size-max'),
)
conf_data.set(
    'FLIGHT_RECORDER_MAX_ENTRIES',
    get_option('flightrecorder-max-entries'),
)
conf_data.set('FIRMWARE_UPDATE_TIME', get_option('firmware-update-time'))
conf_data.set(
    'PROGRESS_UPDATE_INTERVAL',
    get_option('progress-percent-updater-interval'),
)

if get_option('libpldmresponder').allowed()
    conf_data.set_quoted('BIOS_JSONS_DIR', join_paths(package_datadir, 'bios'))
    conf_data.set(
        'SYSTEM_SPECIFIC_BIOS_JSON',
        get_option('system-specific-bios-json').allowed(),
    )
    conf_data.set_quoted(
        'BIOS_TABLES_DIR',
        join_paths(package_localstatedir, 'bios'),
    )
    conf_data.set_quoted('PDR_JSONS_DIR', join_paths(package_datadir, 'pdr'))
    conf_data.set_quoted('FRU_JSONS_DIR', join_paths(package_datadir, 'fru'))
    conf_data.set_quoted(
        'FRU_MASTER_JSON',
        join_paths(package_datadir, 'fru_master.json'),
    )
    conf_data.set_quoted(
        'ENTITY_MAP_JSON',
        join_paths(package_datadir, 'entityMap.json'),
    )

    conf_data.set_quoted(
        'EVENTS_JSONS_DIR',
        join_paths(package_datadir, 'events'),
    )
    add_project_arguments('-DLIBPLDMRESPONDER', language: 'cpp')
endif
conf_data.set('DBUS_TIMEOUT', get_option('dbus-timeout-value'))
if get_option('softoff').allowed()
    conf_data.set(
        'SOFTOFF_TIMEOUT_SECONDS',
        get_option('softoff-timeout-seconds'),
    )
    conf_data.set_quoted(
        'SOFTOFF_CONFIG_JSON',
        join_paths(package_datadir, 'softoff'),
    )
endif
if get_option('oem-ibm').allowed()
    conf_data.set_quoted(
        'FILE_TABLE_JSON',
        join_paths(package_datadir, 'fileTable.json'),
    )
    conf_data.set_quoted(
        'LID_RUNNING_DIR',
        '/var/lib/phosphor-software-manager/hostfw/running',
    )
    conf_data.set_quoted(
        'LID_ALTERNATE_DIR',
        '/var/lib/phosphor-software-manager/hostfw/alternate',
    )
    conf_data.set_quoted(
        'LID_STAGING_DIR',
        '/var/lib/phosphor-software-manager/hostfw/staging',
    )
    conf_data.set_quoted(
        'LID_RUNNING_PATCH_DIR',
        '/usr/local/share/hostfw/running',
    )
    conf_data.set_quoted(
        'LID_ALTERNATE_PATCH_DIR',
        '/usr/local/share/hostfw/alternate',
    )
    add_project_arguments('-DOEM_IBM', language: 'cpp')
endif
conf_data.set('RESPONSE_TIME_OUT', get_option('response-time-out'))
conf_data.set(
    'FLIGHT_RECORDER_MAX_ENTRIES',
    get_option('flightrecorder-max-entries'),
)
conf_data.set_quoted('HOST_EID_PATH', join_paths(package_datadir, 'host_eid'))
conf_data.set('MAXIMUM_TRANSFER_SIZE', get_option('maximum-transfer-size'))

conf_data.set('UPDATE_MODE_IDLE_TIMEOUT', get_option('update-mode-idle-timeout'))
conf_data.set_quoted(
    'FW_UPDATE_CONFIG_JSON',
    join_paths(package_datadir, 'fw_update_config.json'),
)
conf_data.set_quoted(
    'STATIC_EID_TABLE_PATH',
    join_paths(package_datadir, 'static_eid_table.json'),
)
conf_data.set_quoted(
    'PLDM_PACKAGE_VERIFICATION_KEY',
    get_option('pldm-package-verification-key'),
)
conf_data.set('LOCAL_EID_OVER_I2C', get_option('local-eid-over-i2c'))
conf_data.set('LOCAL_EID_OVER_PCIE', get_option('local-eid-over-pcie'))
conf_data.set(
    'STALE_SENSOR_UPPER_LIMITS_POLLING_TIME',
    get_option('stale-sensor-upper-limitms-polling-time'),
)
if get_option('transport-implementation') == 'mctp-demux'
    conf_data.set('PLDM_TRANSPORT_WITH_MCTP_DEMUX', 1)
elif get_option('transport-implementation') == 'af-mctp'
    conf_data.set('PLDM_TRANSPORT_WITH_AF_MCTP', 1)
endif

conf_data.set(
    'DEFAULT_SENSOR_UPDATER_INTERVAL',
    get_option('default-sensor-update-interval'),
)
conf_data.set('SENSOR_POLLING_TIME', get_option('sensor-polling-time'))
conf_data.set('UPDATE_TIMEOUT_SECONDS', get_option('update-timeout-seconds'))
# Firmware update inotify option
if get_option('fw-update-pkg-inotify').allowed()
    conf_data.set('FW_UPDATE_INOTIFY_ENABLED', 1)
endif

if get_option('nvlink-c2c-fabric-object').enabled()
    add_project_arguments('-DNVLINK_C2C_FABRIC_OBJECT', language: ['c', 'cpp'])
endif
conf_data.set(
    'NUMBER_OF_LINKS_PER_PARTITION',
    get_option('number-of-links-per-partition'),
)
if get_option('nvidia-disable-edpp-effecters').enabled()
    conf_data.set('NVIDIA_DISABLE_EDPP_EFFECTERS', 1)
endif

conf_data.set('DEFAULT_RR_REFRESH_LIMIT_IN_MS', get_option('rr-refresh-limit'))
# Firmware update targets JSON path
conf_data.set_quoted(
    'FW_UPDATE_TARGETS_JSON',
    get_option('fw-update-targets-json'),
)

configure_file(output: 'config.h', configuration: conf_data)

add_project_arguments(
    '-include',
    '@0@'.format(meson.current_build_dir() / 'config.h'),
    language: 'cpp',
)

filesystem = import('fs')

phosphor_dbus_interfaces = dependency(
    'phosphor-dbus-interfaces',
    include_type: 'system',
)
sdbusplus = dependency('sdbusplus', include_type: 'system')
sdeventplus = dependency('sdeventplus', include_type: 'system')
stdplus = dependency('stdplus', include_type: 'system')
phosphor_logging_dep = dependency('phosphor-logging', include_type: 'system')

nlohmann_json_dep = dependency('nlohmann_json', include_type: 'system')

nvidia_tal = dependency('nvidia-tal', required: true)

# common/shared_mem_manager.cpp is part of every build and fills the
# producer contract v3 fields of the nvidia-tal record
# (tal::TelemetryData::definition and identity), with NST on or off. An
# older installed nvidia-tal would fail in the middle of the build with an
# unrelated error, so configure stops here with the reason. A subproject
# nvidia-tal is taken at its current head and cannot be probed.
if nvidia_tal.type_name() != 'internal' and not cpp.has_member(
    'tal::TelemetryData',
    'definition',
    prefix: '#include <tal.hpp>',
    dependencies: nvidia_tal,
)
    error(
        'pldm needs a nvidia-tal with the producer contract v3 record (tal::TelemetryData::definition); the installed tal.hpp is older, update nvidia-tal',
    )
endif

# NST streaming is a module of nvidia-tal: pldmd registers each value's
# catalog definition and the CPU power knob with it and publishes the
# module's device read-out as com.nvidia.Telemetry.Nst objects on its own
# tree (needs pldm-type2 and oem-nvidia: the device identity comes from the
# NVIDIA terminus configuration). With -Dnst=enabled the installed
# nvidia-tal must carry the module (nst/definitions.hpp, the loop poster,
# the knob anchor, the device and participant read-out API)
# and phosphor-dbus-interfaces the Telemetry.Nst interfaces, or configure
# fails with the reason; with
# the default auto the registration is on when they do and off otherwise,
# so a CI image or a developer build turns NST on by installing a
# nvidia-tal built with the module. A platform recipe sets the option
# explicitly. libnst is the module's dependency, not pldmd's. The producer
# contract v3 record is not part of this resolution: every build needs it
# (the check above).
nst_opt = get_option('nst')
nst_enabled = false
if nst_opt.allowed()
    nst_missing = ''
    if not get_option('pldm-type2').enabled()
        nst_missing = 'needs -Dpldm-type2=enabled'
    elif not get_option('oem-nvidia').enabled()
        nst_missing = 'needs -Doem-nvidia=enabled'
    elif not cpp.has_header('nst/definitions.hpp', dependencies: nvidia_tal)
        nst_missing = 'the installed nvidia-tal was built without the NST module (nst/definitions.hpp)'
    elif not cpp.has_header('tal_poster.hpp', dependencies: nvidia_tal)
        nst_missing = 'the installed nvidia-tal does not install tal_poster.hpp (loop poster)'
    elif not cpp.has_member(
        'tal::nst::KnobMeta',
        'anchorPath',
        prefix: '#include <tal.hpp>',
        dependencies: nvidia_tal,
    )
        nst_missing = 'the installed nvidia-tal has no knob anchor (tal::nst::KnobMeta::anchorPath); tal.hpp is older'
    elif not cpp.has_member(
        'tal::nst::DeviceReadout',
        'deviceUuidv8',
        prefix: '#include <tal.hpp>',
        dependencies: nvidia_tal,
    )
        nst_missing = 'the installed nvidia-tal has no device read-out API (tal::nst::DeviceReadout, TelemetryAggregator::onNstDeviceChanged); tal.hpp is older'
    elif not cpp.has_member(
        'tal::nst::ParticipantReadout',
        'connected',
        prefix: '#include <tal.hpp>',
        dependencies: nvidia_tal,
    )
        nst_missing = 'the installed nvidia-tal has no participant read-out API (tal::nst::ParticipantReadout, TelemetryAggregator::onNstParticipantChanged); tal.hpp is older'
    elif not cpp.compiles(
        '''
        #include <nst/definitions.hpp>
        const tal::nst::Definition* rows[] = {
            &tal::nst::cpu::frequency,
            &tal::nst::cpu::cpu_rail_voltage,
            &tal::nst::cpu::soc_rail_voltage,
            &tal::nst::cpu::compute_overtemp,
            &tal::nst::cpu::system_overtemp,
            &tal::nst::cpu::edpp_enforced,
        };
        ''',
        name: 'nvidia-tal catalog has the CPU frequency, rail voltage, over-temperature and EDPp rows',
        dependencies: nvidia_tal,
    )
        nst_missing = 'the catalog of the installed nvidia-tal is older than revision 2026.12.21a (no cpu rows frequency, cpu_rail_voltage, soc_rail_voltage, compute_overtemp, system_overtemp, edpp_enforced)'
    elif not cpp.has_header(
        'com/nvidia/Telemetry/Nst/Device/server.hpp',
        dependencies: phosphor_dbus_interfaces,
    )
        nst_missing = 'the installed phosphor-dbus-interfaces has no com.nvidia.Telemetry.Nst.Device'
    elif not cpp.has_header(
        'com/nvidia/Telemetry/Nst/Participant/server.hpp',
        dependencies: phosphor_dbus_interfaces,
    )
        nst_missing = 'the installed phosphor-dbus-interfaces has no com.nvidia.Telemetry.Nst.Participant'
    endif
    if nst_missing == ''
        nst_enabled = true
        add_project_arguments('-DENABLE_NST', language: ['c', 'cpp'])
    elif nst_opt.enabled()
        error('-Dnst=enabled: ' + nst_missing)
    else
        message('NST streaming off: ' + nst_missing)
    endif
endif

if cpp.has_header('CLI/CLI.hpp')
    CLI11_dep = declare_dependency()
else
    CLI11_dep = dependency('CLI11', include_type: 'system')
endif

if get_option('tests').allowed()
    add_project_arguments('-DPLDM_PACKAGE_VERIFICATION', language: ['c', 'cpp'])
    gtest = dependency(
        'gtest',
        main: true,
        disabler: true,
        required: false,
        include_type: 'system',
    )
    gmock = dependency(
        'gmock',
        disabler: true,
        required: false,
        include_type: 'system',
    )
    if not gtest.found() or not gmock.found()
        gtest_proj = import('cmake').subproject('googletest', required: false)
        if gtest_proj.found()
            gtest = declare_dependency(
                dependencies: [
                    dependency('threads'),
                    gtest_proj.dependency('gtest', include_type: 'system'),
                    gtest_proj.dependency('gtest_main', include_type: 'system'),
                ],
            )
            gmock = gtest_proj.dependency('gmock', include_type: 'system')
        else
            assert(
                not get_option('tests').allowed(),
                'Googletest is required if tests are enabled',
            )
        endif
    endif
endif

libpldm_dep = dependency(
    'libpldm',
    fallback: ['libpldm', 'libpldm_dep'],
    include_type: 'system',
)

openssl = dependency('openssl', required: true)

if get_option('oem-ampere').allowed()
    add_project_arguments('-DOEM_AMPERE', language: 'cpp')
endif

if get_option('oem-meta').allowed()
    add_project_arguments('-DOEM_META', language: 'cpp')
endif

if get_option('oem-nvidia').allowed()
    add_project_arguments('-DOEM_NVIDIA', language: 'cpp')
endif

libpldmutils_headers = ['.']
libpldmutils = library(
    'pldmutils',
    'common/transport.cpp',
    'common/mctp_error_handling.cpp',
    'common/utils.cpp',
    'fw-update/config.cpp',
    version: meson.project_version(),
    dependencies: [
        libpldm_dep,
        phosphor_dbus_interfaces,
        phosphor_logging_dep,
        nlohmann_json_dep,
        sdbusplus,
        sdeventplus,
    ],
    install: true,
    include_directories: include_directories(libpldmutils_headers),
)

libpldmutils = declare_dependency(
    include_directories: include_directories(libpldmutils_headers),
    link_with: libpldmutils,
)

# Provide aliases used by subdirectory meson.build files
nlohmann_json = nlohmann_json_dep
phosphor_logging = phosphor_logging_dep

dynamic_linker = []

deps = [
    CLI11_dep,
    libpldm_dep,
    libpldmutils,
    nlohmann_json_dep,
    sdbusplus,
    sdeventplus,
    phosphor_dbus_interfaces,
    phosphor_logging_dep,
    openssl,
    nvidia_tal,
]

if get_option('tests').enabled()
    non_valgrind_test_suites = ['no-valgrind']
    add_test_setup('valgrind', exclude_suites: non_valgrind_test_suites)
endif

oem_files = []
if get_option('oem-ampere').allowed()
    subdir('oem/ampere')
endif

if get_option('oem-meta').allowed()
    subdir('oem/meta')
endif

if get_option('libpldmresponder').allowed()
    subdir('libpldmresponder')
    deps += [libpldmresponder_dep]
endif

source_files = [
    'pldmd/pldmd.cpp',
    'common/transport.cpp',
    'common/mctp_error_handling.cpp',
    'common/shared_mem_manager.cpp',
    'fw-update/activation.cpp',
    'fw-update/aggregate_update_manager.cpp',
    'fw-update/item_update_manager.cpp',
    'fw-update/em_config.cpp',
    'fw-update/inventory_manager.cpp',
    'fw-update/firmware_inventory_manager.cpp',
    'fw-update/package_parser.cpp',
    'fw-update/component_updater.cpp',
    'fw-update/device_updater.cpp',
    'fw-update/systemd_interface.cpp',
    'fw-update/update.cpp',
    'fw-update/update_manager.cpp',
    'fw-update/other_device_update_manager.cpp',
    'fw-update/config.cpp',
    'fw-update/firmware_inventory.cpp',
    'fw-update/package_signature.cpp',
    'fw-update/fw_update_utility.cpp',
    oem_files,
    'requester/mctp_endpoint_discovery.cpp',
]

if get_option('fw-update-pkg-inotify').allowed()
    source_files += ['fw-update/watch.cpp']
endif

# fw-update reads the EM devices too, so this is not under pldm-type2
if get_option('oem-nvidia').enabled()
    source_files += ['oem/nvidia/common/em_device.cpp']
endif

if get_option('pldm-type2').enabled()
    source_files += [
        'platform-mc/terminus_manager.cpp',
        'platform-mc/terminus.cpp',
        'platform-mc/platform_manager.cpp',
        'platform-mc/sensor_manager.cpp',
        'platform-mc/numeric_sensor.cpp',
        'platform-mc/numeric_effecter.cpp',
        'platform-mc/state_sensor.cpp',
        'platform-mc/event_manager.cpp',
        'platform-mc/oem_events.cpp',
        'platform-mc/state_set.cpp',
        'platform-mc/state_effecter.cpp',
        'platform-mc/state_set.cpp',
        'platform-mc/smbios_mdr.cpp',
        'platform-mc/dbus_to_terminus_effecters.cpp',
        'pldmd/dbus_impl_pdr.cpp',
    ]

    if get_option('oem-nvidia').enabled()
        source_files += [
            'oem/nvidia/platform-mc/oem_nvidia.cpp',
            'oem/nvidia/platform-mc/derived_sensor/switchBandwidthSensor.cpp',
            'oem/nvidia/platform-mc/entity_tree.cpp',
            'oem/nvidia/platform-mc/inventory_manager.cpp',
            'oem/nvidia/platform-mc/pcie_port_info.cpp',
        ]
    endif

    if nst_enabled
        source_files += [
            'platform-mc/nst_rule.cpp',
            'platform-mc/nst_readout.cpp',
            'platform-mc/nst_participant.cpp',
        ]
    endif

endif

if get_option('debug-token').enabled()
    source_files += ['fw-update/oem-nvidia/debug_token.cpp']
endif

executable(
    'pldmd',
    sources: source_files,
    implicit_include_directories: false,
    dependencies: deps,
    install: true,
    install_dir: get_option('bindir'),
    cpp_args: ['-fno-lto'],
)

if get_option('mockup-responder').enabled()
    subdir('mockup-responder')
endif

if get_option('systemd').allowed()
    systemd_system_unit_dir = dependency('systemd').get_variable(
        'systemd_system_unit_dir',
    )
    filesystem.copyfile(
        'pldmd/service_files/pldmd.service',
        'pldmd.service',
        install: true,
        install_dir: systemd_system_unit_dir,
    )

    if get_option('oem-ibm').allowed()
        subdir('oem/ibm/service_files')
    endif

    configure_file(
        input: 'pldmd/verbosity/verbosity',
        output: 'pldm_verbosity',
        configuration: conf_data,
        install: true,
        install_dir: join_paths(get_option('sysconfdir'), 'default'),
    )
endif

subdir('pldmtool')
subdir('configurations')

if get_option('utilities').allowed()
    subdir('utilities')
endif

if get_option('softoff').allowed()
    subdir('softoff')
endif

if get_option('tests').enabled()
    subdir('common/test')
    subdir('fw-update/test')
    subdir('requester/test')
    if get_option('libpldmresponder').enabled()
        subdir('host-bmc/test')
    endif
    if get_option('oem-nvidia').enabled()
        subdir('oem/nvidia/common/test')
    endif
    if get_option('pldm-type2').enabled()
        subdir('platform-mc/test')
        if get_option('oem-nvidia').enabled()
            subdir('oem/nvidia/platform-mc/test')
        endif
    endif
    subdir('pldmtool/test')
    subdir('test')
    if get_option('mockup-responder').enabled()
        subdir('mockup-responder/test')
    endif
endif
