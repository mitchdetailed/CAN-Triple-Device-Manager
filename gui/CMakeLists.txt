cmake_minimum_required(VERSION 3.21)
# RC is in the language list for resources/app.rc alone — the Windows resource
# script that gives the executable its icon and its VERSIONINFO block. Without
# it CMake never enables windres and a .rc in a target's sources is treated as
# an unknown file type and silently ignored, which is a quieter failure than it
# sounds: the build succeeds and the exe comes out with no icon, exactly as
# before. See resources/app.rc and the compile definitions below the executable.
#
# It does make CONFIGURING require a resource compiler, so a non-Windows host
# now fails here rather than further down. That is the honest position: the
# `if(WIN32)` guards further down only ever protected the packaging targets, and
# an application built around windeployqt, the MinGW runtime DLLs and an Inno
# Setup script has never been buildable anywhere else.
#
# VERSION is the SINGLE source of the application's version number. It becomes
# -DCT_APP_VERSION (src/main.cpp hands it straight to
# QCoreApplication::setApplicationVersion), CT_VER_MAJOR/MINOR/PATCH for the
# VERSIONINFO block in resources/app.rc, and /DMyAppVersion for the Inno Setup
# script — whose own "0.1.0" is a standalone-compile fallback the CMake target
# always overrides, not a second place to maintain. A release changes the number
# HERE and nowhere else.
#
# 1.0.0 — the first release. The numbers that came before it (0.1.0 through
# 2.4.0, tracking and sometimes diverging from the firmware's 2.x) were
# development-only: nothing was ever shipped under them, so the whole project
# was reset to 1.0.0 in one move, firmware and Manager together, rather than
# carrying a pre-release history no user ever saw into the numbering forever.
# Comments in the sources still narrate that history by its old numbers —
# they describe real internal transitions and rewriting them would falsify
# the record — but every number a USER can meet starts at 1.0.0.
#
# The two versions are allowed to diverge again after this point (a host-only
# fix should not send people re-flashing units for nothing); what may never
# happen is the app naming a version older than the work inside it.
#
# NOT part of this reset, deliberately: the internal format epochs. The
# config store, the .ct3 schema, the wire protocol and FW_BOOTLOADER_VERSION
# all kept their own numbering — that last one is a flash-map GENERATION,
# not a version (see fw_image.h), and winding it back would tell bootloaders
# this image uses the old memory map. Compatibility gates keep counting;
# only the product number starts over.
#
# Their values are deliberately NOT restated here. This block twice named
# epochs that had since moved on — it claimed store v7 and schema 15 long
# after they were 11 and 19 — and a stale number in a comment that reads as
# authoritative is worse than no number at all, because it gets believed
# instead of checked. Each counter is declared in exactly one place, and
# that place is the only answer worth trusting:
#
#   config store    FLASH_STORE_VERSION     firmware  flash_store.h
#                   EXPECTED_STORE_VERSION  gui       wire_structs.h
#   .ct3 schema     kConfigSchemaVersion    gui       configuration.cpp
#   wire protocol   PROTOCOL_VERSION        firmware  protocol.h
#   flash-map gen   FW_BOOTLOADER_VERSION   firmware  fw_image.h
#
# The two store constants are a firmware value and the GUI's mirror of it;
# they must agree, and test_firmware_link asserts exactly that.
project(CANTripleDeviceManager VERSION 1.3.0 LANGUAGES C CXX RC)

# ---------------------------------------------------------------------------
# windres cannot live in a path with a space in it
#
# GNU windres does not preprocess a .rc itself — it shells out to the gcc that
# sits beside it, and it builds that command from its OWN program path via a
# relative prefix. The command it composes is not quoted, so a windres found at
# "C:/Program Files/mingw64/bin/windres.exe" runs
#
#     C:\Program Files\mingw64\bin\gcc.exe -E -xc -DRC_INVOKED ...
#
# and the shell answers `'C:\Program' is not recognized`, after which windres
# reports "preprocessing failed" and the build dies on app.rc.obj. Verified
# with binutils 2.39; the toolchain in PATH on the usual build machine is
# exactly that one.
#
# Nothing on the CMake side can quote the inner command — windres assembles it
# long after our arguments are parsed. What does work is giving windres a path
# with no space in it, because the prefix it derives is then space-free too.
# Windows keeps 8.3 aliases for precisely this ("C:\PROGRA~1\..."), so ask cmd
# for one and use that as the RC compiler. Output is byte-identical.
#
# --preprocessor= is deliberately NOT the fix here. Since binutils 2.36 that
# option takes the program alone, so overriding it means re-supplying
# `-E -xc -DRC_INVOKED` through --preprocessor-arg as well — version-dependent,
# and a silent breakage the day those defaults change. Passing only
# --preprocessor=gcc makes windres invoke gcc with no -E at all, which tries to
# LINK the .rc; that is the "file format not recognized" dead end.
# ---------------------------------------------------------------------------
if(WIN32 AND CMAKE_RC_COMPILER MATCHES " ")
    file(TO_NATIVE_PATH "${CMAKE_RC_COMPILER}" _rc_native)
    execute_process(
        COMMAND cmd /c for %I in ("${_rc_native}") do @echo %~sI
        OUTPUT_VARIABLE _rc_short
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(_rc_short AND NOT _rc_short MATCHES " " AND EXISTS "${_rc_short}")
        message(STATUS "windres path contains a space; using 8.3 alias ${_rc_short}")
        set(CMAKE_RC_COMPILER "${_rc_short}")
    else()
        # 8.3 alias generation is off on this volume (fsutil 8dot3name), so
        # there is no space-free spelling of the same file to fall back on.
        message(WARNING
            "windres is at '${CMAKE_RC_COMPILER}', whose path contains a space, and "
            "no 8.3 alias is available. windres will fail to preprocess "
            "resources/app.rc. Either install the toolchain in a path with no "
            "spaces, or configure with -DCMAKE_RC_COMPILER=<space-free windres>.")
    endif()
endif()

# The same unquoted-command defect, second half: windres copies each -I it is
# given straight into the gcc command line without quoting it, so an include
# directory containing a space is torn into fragments and preprocessing fails
# with something like `cc1.exe: fatal error: Projects/CAN: No such file or
# directory` — the tail of the split path, read as a filename. CMake hands a
# target's INCLUDE_DIRECTORIES to the RC compiler by default, which here means
# the Qt headers and the AUTOMOC include dir — the latter inside this very
# source tree. That one bites whenever the checkout sits under a path with a
# SPACE in it (say "C:/Users/you/My Projects/CAN Triple GUI/…"), which this
# project cannot control: it is wherever the user cloned it.
#
# So drop <INCLUDES> from the RC rule. Nothing is lost: resources/app.rc is the
# only .rc in the project and its single #include is <windows.h>, which gcc
# finds on its own system include path, while the icon is resolved by windres
# relative to the .rc's own directory rather than through any -I. The defines
# still come through, which is what the version block actually needs.
#
# Must be set before the target is created — the rule is baked in at that point.
set(CMAKE_RC_COMPILE_OBJECT
    "<CMAKE_RC_COMPILER> <DEFINES> <FLAGS> -O coff <SOURCE> <OBJECT>")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

# ---------------------------------------------------------------------------
# Lua 5.4.8, vendored verbatim in third_party/lua (see README-VENDORED.md there
# for provenance and the upgrade drill). MIT licensed; the notice ships in
# installer/THIRD-PARTY-NOTICES.txt.
#
# Only onelua.c is compiled: it is upstream's own single-translation-unit
# amalgamation and #includes the other .c files, which is why they are present
# but not listed. MAKE_LIB selects the library build (no standalone
# interpreter, no luac).
#
# Used twice: as the user-facing scripting engine (Tools > Lua Console) and,
# later, as the parser front end that compiles device scripts to bytecode —
# firmware repo, docs/SCRIPTING-PLAN.md.
# ---------------------------------------------------------------------------
add_library(ct_lua STATIC third_party/lua/onelua.c)
target_compile_definitions(ct_lua PRIVATE MAKE_LIB)
target_include_directories(ct_lua PUBLIC third_party/lua)

# Network is here for QPasswordDigestor (PBKDF2-HMAC-SHA256) alone — see
# src/model/config_lock.* (the sealed-payload primitives), src/model/access_keys.*
# (the 4-byte access keys and the file verifiers, both PBKDF2) and
# src/model/secure_file.* (the .ct3s key wrap, which builds on both). It saves
# vendoring a key-derivation function, which is not code worth hand-rolling.
# Nothing in the app opens a socket.
find_package(Qt6 REQUIRED COMPONENTS Widgets SerialPort PrintSupport Network Help)

# The application compiles a handful of C files straight out of the firmware
# tree — the device's own image validator (fw_image.c) and the script VM
# (script_vm.c / script_exec.c / script_cycles.c / engine_math.c) — so that the
# configurator runs the DEVICE's code rather than a re-implementation of it.
# The firmware is deliberately NOT vendored under gui/ (it is its own project);
# FIRMWARE_DIR resolves where it actually is, in this order:
#
#   1. ./firmware      — a junction/symlink or a direct checkout inside gui/,
#                        the historical split-repo layout
#   2. ../firmware     — the published monorepo layout, where gui/ and
#                        firmware/ sit side by side and a fresh clone of
#                        https://github.com/mitchdetailed/CAN-Triple-Device-Manager
#                        builds with no extra step at all
#
# Resolved ONCE, here, and failed early with instructions — the alternative was
# CMake aborting deep in qt_add_executable with a bare "Cannot find source
# file", telling a newcomer nothing about what to do.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/firmware/include/fw_image.h")
    set(FIRMWARE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/firmware")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../firmware/include/fw_image.h")
    get_filename_component(FIRMWARE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../firmware" ABSOLUTE)
else()
    message(FATAL_ERROR
        "The firmware sources are missing. This application embeds the device's "
        "own image validator and script VM, so the firmware tree must be present "
        "as ./firmware or ../firmware before it can build.\n"
        "A full clone of https://github.com/mitchdetailed/CAN-Triple-Device-Manager has "
        "both directories side by side and builds as-is; if you are working from "
        "a partial checkout, put the firmware tree beside gui/ or link it in:\n"
        "  (Windows)  mklink /J firmware ..\\\\firmware\n"
        "  (Unix)     ln -s ../firmware firmware\n"
        "See README.md > Build.")
endif()
message(STATUS "Firmware sources: ${FIRMWARE_DIR}")

# Full tree or PUBLIC checkout? The public repository carries no firmware
# source at all — the files the app compiles into itself travel as the
# prebuilt ct_device_core library (see its target below), and include/ +
# VERSION are the interface. The engine, wire-protocol core, flash store and
# bootloader sources exist only in the private tree, so the two tests that
# compile them exist only where the full tree does. Everything a user needs —
# the app, its tools, and every other test — builds from a public checkout.
if(EXISTS "${FIRMWARE_DIR}/src/engine_core.c")
    set(FIRMWARE_FULL TRUE)
else()
    set(FIRMWARE_FULL FALSE)
    message(STATUS "Firmware tree is the contract subset — device-core tests skipped")
endif()

# The firmware's own version, for naming the .ctf the deploy target stages
# into Firmware/. Read from the same VERSION file the firmware build stamps
# its images from, so the file in the install cannot claim a version the
# image inside it does not carry. CONFIGURE_DEPENDS-style tracking: listing
# the file as a configure dependency makes editing it re-run CMake, without
# which a version bump would deploy under the old name until someone
# reconfigured by hand.
file(READ "${FIRMWARE_DIR}/VERSION" FW_VERSION)
string(STRIP "${FW_VERSION}" FW_VERSION)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${FIRMWARE_DIR}/VERSION")
message(STATUS "Firmware version: ${FW_VERSION}")

# THE DEVICE-CORE LIBRARY — the five firmware files the application compiles
# into itself (the image validator and the script VM family), as ONE target
# every consumer links instead of fifteen targets each listing the .c files.
# Two lives: in the private tree it builds from source right here; in the
# public tree the same target name is the PREBUILT libct_device_core.a the
# publish pipeline stages into firmware/lib — which is what lets these
# implementations stay closed while a public clone still builds as-is. The
# Manager's own source is MIT; these objects are proprietary firmware code
# distributed in binary form, and the split between the two is exactly this
# target's boundary.
if(EXISTS "${FIRMWARE_DIR}/src/fw_image.c")
    add_library(ct_device_core STATIC
        ${FIRMWARE_DIR}/src/fw_image.c
        ${FIRMWARE_DIR}/src/script_vm.c
        ${FIRMWARE_DIR}/src/script_exec.c
        ${FIRMWARE_DIR}/src/script_cycles.c
        ${FIRMWARE_DIR}/src/engine_math.c
        # The device script's frame buffers (bytecode version 2): the CAN
        # Triple 2.0's own file, compiled here against the 1.x tree's headers,
        # whose host build hands it the frame opcodes (script_vm.h,
        # SCRIPT_FRAMES). So the Manager's verifier and simulator run what the
        # 2.0 runs; a 1.x unit runs version 1 and never sees it.
        ${FIRMWARE_DIR}/v2/src/script_frames.c
        # The sealed install tunnel: the Builder seals with the same code the
        # device opens with, so the two cannot drift. sha256.c is what seal.c
        # is built from.
        ${FIRMWARE_DIR}/src/seal.c
        ${FIRMWARE_DIR}/src/sha256.c
    )
    target_include_directories(ct_device_core PUBLIC ${FIRMWARE_DIR}/include)
else()
    if(NOT EXISTS "${FIRMWARE_DIR}/lib/libct_device_core.a")
        message(FATAL_ERROR
            "Neither the device-core sources nor the prebuilt library are "
            "present. A public checkout needs firmware/lib/libct_device_core.a "
            "(shipped in the repository); the private tree needs the firmware "
            "sources beside gui/. See README.md > Build.")
    endif()
    add_library(ct_device_core STATIC IMPORTED GLOBAL)
    set_target_properties(ct_device_core PROPERTIES
        IMPORTED_LOCATION "${FIRMWARE_DIR}/lib/libct_device_core.a"
        INTERFACE_INCLUDE_DIRECTORIES "${FIRMWARE_DIR}/include")
endif()

qt_add_executable(CANTripleDeviceManager WIN32
    src/main.cpp
    src/protocol/asc_log.cpp
    src/protocol/can_log_export.cpp
    src/protocol/asc_log.h
    src/protocol/can_log_export.h
    src/protocol/cobs.cpp
    src/protocol/cobs.h
    src/protocol/config_transfer.cpp
    src/protocol/config_transfer.h
    src/protocol/sealed_install.cpp
    src/protocol/sealed_install.h
    src/model/sealed_stream.cpp
    src/model/sealed_stream.h
    src/model/package_builder.cpp
    src/model/package_builder.h
    src/protocol/crc16.h
    src/protocol/device_link.cpp
    src/protocol/device_link.h
    src/protocol/access_state.cpp
    src/protocol/access_state.h
    src/protocol/device_session.cpp
    src/protocol/device_session.h
    src/protocol/usb_adapter.cpp
    src/protocol/usb_adapter.h
    src/protocol/capacity.cpp
    src/protocol/hardware.cpp
    src/protocol/capacity.h
    src/protocol/hardware.h
    src/protocol/framer.cpp
    src/protocol/framer.h
    src/protocol/firmware_image.cpp
    src/protocol/firmware_image.h
    src/protocol/firmware_update.cpp
    src/protocol/firmware_update.h
    # The DEVICE's own image validator and script VM ride in via the
    # ct_device_core library (linked below). Not a convenience: it makes a
    # .ctf the update dialog accepts one the bootloader will also accept,
    # because it is the same function over the same CRC32 rather than a C++
    # reimplementation that agrees by inspection. See the note in
    # wire_structs.h explaining why FwImageHeader is NOT mirrored there the
    # way every other wire structure is.
    src/protocol/wire_structs.h
    src/scripting/lua_sandbox.cpp
    src/scripting/lua_sandbox.h
    src/scripting/config_bindings.cpp
    src/scripting/config_bindings.h
    src/scripting/script_runner.cpp
    src/scripting/script_runner.h
    src/scripting/script_compiler.cpp
    src/scripting/script_compiler.h
    src/scripting/script_disassembler.cpp
    src/scripting/script_disassembler.h
    src/scripting/script_simulator.cpp
    src/scripting/script_simulator.h
    # (The VM family — script_vm/script_exec/script_cycles/engine_math — also
    # comes in through ct_device_core: the editor's simulator has to be the
    # unit's VM, not a second implementation that agrees by inspection. Note
    # that engine_core.c and flash_store.c are deliberately NOT in that
    # library — the split in script_exec.c's includes is what keeps them out.)
    src/ui/lua_console_dialog.cpp
    src/ui/lua_console_dialog.h
    src/ui/script_editor_dialog.cpp
    src/ui/script_editor_dialog.h
    src/model/access_keys.cpp
    src/model/access_keys.h
    src/model/channel.h
    src/model/channel_catalog.cpp
    src/model/channel_catalog.h
    src/model/channel_list.cpp
    src/model/channel_list.h
    src/model/comms_template.cpp
    src/model/comms_template.h
    src/model/comms_types.h
    src/model/config_lock.cpp
    src/model/config_lock.h
    src/model/config_report.cpp
    src/model/config_report.h
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/configuration.h
    src/model/frame_layout.cpp
    src/model/frame_layout.h
    src/model/dbc_import.cpp
    src/model/dbc_import.h
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/model/device_mapper.h
    src/model/secure_file.cpp
    src/model/secure_file.h
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/config_file.h
    src/model/user_paths.h
    src/model/validation.cpp
    src/model/obd_answers.cpp
    src/model/validation.h
    src/model/unit_target.cpp
    src/model/unit_target.h
    src/model/target_features.cpp
    src/model/target_features.h
    src/model/bundled_firmware.cpp
    src/model/bundled_firmware.h
    src/ui/access_passwords_dialog.cpp
    src/ui/access_passwords_dialog.h
    src/ui/add_channel_dialog.cpp
    src/ui/add_channel_dialog.h
    src/ui/bit_layout_table.cpp
    src/ui/bit_layout_table.h
    src/ui/can_viewer_dialog.cpp
    src/ui/can_viewer_dialog.h
    src/ui/channel_editor_dialog.cpp
    src/ui/channel_editor_dialog.h
    src/ui/check_channels_dialog.cpp
    src/ui/check_channels_dialog.h
    src/ui/communications_dialog.cpp
    src/ui/obd_answers_dialog.cpp
    src/model/dbc_export.cpp
    src/ui/communications_dialog.h
    src/ui/conditions_dialog.cpp
    src/ui/conditions_dialog.h
    src/ui/config_summary_dialog.cpp
    src/ui/config_summary_dialog.h
    src/ui/constants_dialog.cpp
    src/ui/constants_dialog.h
    src/ui/tables_dialog.cpp
    src/ui/tables_dialog.h
    src/ui/axis_setup_dialog.cpp
    src/ui/axis_setup_dialog.h
    src/ui/numeric_grid.cpp
    src/ui/numeric_grid.h
    src/ui/color_item_delegate.h
    src/ui/trimmed_spin_box.h
    src/ui/wheel_guard.h
    src/ui/field_widths.h
    src/ui/input_audit.h
    src/ui/window_memory.h
    src/ui/counters_dialog.cpp
    src/ui/counters_dialog.h
    src/ui/import_dbc_dialog.cpp
    src/ui/import_dbc_dialog.h
    src/ui/timers_dialog.cpp
    src/ui/timers_dialog.h
    src/ui/integrators_dialog.cpp
    src/ui/integrators_dialog.h
    src/ui/pid_controllers_dialog.cpp
    src/ui/pid_controllers_dialog.h
    src/ui/connection_settings_dialog.cpp
    src/ui/connection_settings_dialog.h
    src/ui/options_dialog.cpp
    src/ui/options_dialog.h
    src/ui/target_firmware_dialog.cpp
    src/ui/target_firmware_dialog.h
    src/ui/edit_channel_dialog.cpp
    src/ui/edit_channel_dialog.h
    src/ui/firmware_update_dialog.cpp
    src/ui/firmware_update_dialog.h
    src/ui/firmware_license_dialog.cpp
    src/ui/firmware_license_dialog.h
    src/ui/led_brightness_dialog.cpp
    src/ui/led_brightness_dialog.h
    src/ui/usb_mode_dialog.cpp
    src/ui/usb_mode_dialog.h
    # Tools → Theme: the palettes and the switch. The colours with a meaning
    # are inline in theme.h, so the dialogs' test programs need nothing more.
    src/ui/theme.cpp
    src/ui/theme.h
    src/ui/secure_builder_dialog.cpp
    src/ui/secure_builder_dialog.h
    src/ui/help_window.cpp
    src/ui/help_window.h
    src/ui/main_window.cpp
    src/ui/event_log_dialog.cpp
    src/ui/main_window.h
    src/ui/math_dialog.cpp
    src/ui/math_dialog.h
    src/ui/monitor_channel_select_dialog.cpp
    src/ui/monitor_channel_select_dialog.h
    src/ui/monitor_channels_dialog.cpp
    src/ui/live_plot_dialog.cpp
    src/model/plot_history.cpp
    src/ui/monitor_channels_dialog.h
    src/ui/section_editor_dialog.cpp
    src/ui/section_editor_dialog.h
    src/ui/select_channel_dialog.cpp
    src/ui/select_channel_dialog.h
    # The Windows resource script: the icon Explorer, Task Manager and
    # Add/Remove Programs draw on the executable, plus its VS_VERSION_INFO
    # block. Compiled by windres, which only runs because RC is in the
    # project() language list at the top of this file. It is listed here rather
    # than configured into the build tree because the ICON line inside it names
    # ../Icons/icons/app.ico relative to the .rc's own directory, which is how
    # windres resolves it — a generated copy elsewhere would not find the file.
    resources/app.rc
)

# The application icon as a Qt resource. This is the RUNTIME icon and a wholly
# separate mechanism from the .rc above: src/main.cpp builds a QIcon from the
# PNGs in here and hands it to QApplication::setWindowIcon(), which is what the
# title bar, the taskbar button, Alt-Tab and every dialog draw. The .rc's icon
# is what the shell draws on the file. Same artwork, two consumers, neither able
# to stand in for the other.
#
# First argument a variable rather than the target on purpose: that is the
# signature of qt_add_resources that takes an existing .qrc file. The target
# form builds a resource out of a FILES list instead and would not read
# resources/app.qrc at all.
qt_add_resources(APP_RESOURCES resources/app.qrc)
target_sources(CANTripleDeviceManager PRIVATE ${APP_RESOURCES})

# windres reads the .ico named inside app.rc, but that dependency is invisible
# to the build system: to CMake the .rc is one source file with no inputs. Edit
# the artwork and nothing rebuilds, while the installer re-reads the same .ico
# on every run — so Setup.exe would ship one icon and the program it installs
# another. Naming the .ico explicitly keeps the two honest.
set_property(SOURCE resources/app.rc APPEND PROPERTY
    OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/Icons/icons/app.ico")

target_link_libraries(CANTripleDeviceManager PRIVATE
    Qt6::Widgets Qt6::SerialPort Qt6::PrintSupport Qt6::Network Qt6::Help
    ct_lua ct_device_core)

# For fw_image.h — the flash map, the image header and the validation rule the
# bootloader, the application and this program all share. firmware/ is a
# directory junction to the firmware tree, so this is the same header the
# device is built against, not a copy.
target_include_directories(CANTripleDeviceManager PRIVATE ${FIRMWARE_DIR}/include)

# The version the program reports about itself — src/main.cpp feeds this to
# QCoreApplication::setApplicationVersion(), so About, the window title and
# anything else reading applicationVersion() all trace back here. It is the same
# PROJECT_VERSION the `installer` target passes to the .iss as /DMyAppVersion,
# which is the whole point: the number is edited in the project() call at the
# top of this file and nowhere else, so the Setup, Apps & Features and the
# running program cannot disagree about which release this is.
#
# CT_VER_MAJOR/MINOR/PATCH are that same number a second time, split into bare
# integers, because resources/app.rc cannot use the string: a VS_VERSION_INFO
# block's FILEVERSION field is four comma-separated numbers, not text. CMake
# passes a target's compile definitions to windres as well as to the C++
# compiler, so one call feeds both and the .rc hardcodes nothing — which is the
# point, since a version resource that disagreed with the About box would be
# worse than no version resource at all. The .rc supplies its own 0.0.0 fallback
# for a build that somehow loses these, the same way src/main.cpp does.
target_compile_definitions(CANTripleDeviceManager PRIVATE
    CT_APP_VERSION="${PROJECT_VERSION}"
    CT_VER_MAJOR=${PROJECT_VERSION_MAJOR}
    CT_VER_MINOR=${PROJECT_VERSION_MINOR}
    CT_VER_PATCH=${PROJECT_VERSION_PATCH})

# ---------------------------------------------------------------------------
# Offline help (Help > Contents…, F1): help/cantriple.qhp lists the manual's
# HTML pages; qhelpgenerator compiles them into cantriple.qch and registers
# that into the cantriple.qhc collection the in-app viewer opens.
#
# The whole help/ tree is staged into the build directory first and
# qhelpgenerator runs on the staged copy, because it writes its outputs next
# to the project file it reads — run in the source tree it would strand
# generated binaries there. Staging also keeps the .qhcp's relative
# references (cantriple.qhp beside it, pages/ below it) valid without any
# path surgery.
# ---------------------------------------------------------------------------
get_filename_component(_qt_tools_bin "${Qt6_DIR}/../../../bin" ABSOLUTE)
find_program(QHELPGENERATOR_EXE qhelpgenerator HINTS "${_qt_tools_bin}")
if(NOT QHELPGENERATOR_EXE)
    message(FATAL_ERROR "qhelpgenerator not found (looked in ${_qt_tools_bin} and PATH). "
                        "It ships with Qt's Help module and is required to build the manual; "
                        "set QHELPGENERATOR_EXE if it lives elsewhere.")
endif()

set(HELP_SRC_DIR "${CMAKE_SOURCE_DIR}/help")
set(HELP_BIN_DIR "${CMAKE_BINARY_DIR}/help")

# Every page the .qhp lists, so touching any one of them rebuilds the help.
set(HELP_PAGES
    help.css
    index.html
    getting-started.html
    can-triple-2.html
    files.html
    troubleshooting.html
    communications.html
    channels.html
    dbc-import.html
    relays.html
    gateway.html
    math-channels.html
    conditions.html
    constants.html
    tables.html
    counters.html
    timers.html
    integrators.html
    pid.html
    device-scripts.html
    engine.html
    monitor.html
    scripting.html
    datatypes.html
    online.html
    firmware-update.html
    licensing.html
    validation-report.html
    license.html
)
set(HELP_PAGE_PATHS "")
foreach(_page ${HELP_PAGES})
    list(APPEND HELP_PAGE_PATHS "${HELP_SRC_DIR}/pages/${_page}")
endforeach()

# The copy-beside-the-exe step rides the generation command, NOT a POST_BUILD
# hook on the executable: HelpWindow reads the pair next to the binary, and a
# doc-only edit must refresh those copies even though the executable never
# relinks.
add_custom_command(
    OUTPUT "${HELP_BIN_DIR}/cantriple.qch" "${HELP_BIN_DIR}/cantriple.qhc"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${HELP_SRC_DIR}" "${HELP_BIN_DIR}"
    COMMAND "${QHELPGENERATOR_EXE}" "${HELP_BIN_DIR}/cantriple.qhcp"
            -o "${HELP_BIN_DIR}/cantriple.qhc"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${HELP_BIN_DIR}/cantriple.qch" "${HELP_BIN_DIR}/cantriple.qhc"
            "$<TARGET_FILE_DIR:CANTripleDeviceManager>"
    DEPENDS "${HELP_SRC_DIR}/cantriple.qhp" "${HELP_SRC_DIR}/cantriple.qhcp"
            ${HELP_PAGE_PATHS}
    COMMENT "Generating Qt Help (cantriple.qch / cantriple.qhc)"
    VERBATIM
)
add_custom_target(help_docs ALL
    DEPENDS "${HELP_BIN_DIR}/cantriple.qch" "${HELP_BIN_DIR}/cantriple.qhc")
add_dependencies(CANTripleDeviceManager help_docs)

# Console self-test: protocol framing, extraction mapping, JSON round-trips.
qt_add_executable(test_roundtrip
    test/test_roundtrip.cpp
    src/protocol/asc_log.cpp
    src/protocol/can_log_export.cpp
    src/model/sealed_stream.cpp
    src/protocol/cobs.cpp
    src/protocol/framer.cpp
    src/protocol/device_link.cpp
    # For the plan-classification seam: the test builds REAL Send/Get plans and
    # asks the guard whether every read step is classified — the check that has
    # been missed by hand six times now runs in every test pass.
    src/protocol/config_transfer.cpp
    src/protocol/access_state.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
    src/model/unit_target.cpp
    # THE DEVICE'S SCRIPT VERIFIER, here because device_mapper.cpp needs it and
    # not because this test asks for it. A Get now KEEPS the compiled script
    # image a device returns, and mapFromDevice validates it with the firmware's
    # own script_verify() before storing anything — the same argument fw_image.c
    # carries in the update path: the answer to "would the unit accept these
    # bytes?" should be the UNIT'S answer, not a host reimplementation of the
    # format. So every target that links the mapper links ct_device_core (which
    # carries script_vm) too. It is self-contained C with no engine
    # dependencies, which is what makes that cheap rather than a creeping
    # dependency.
)
target_include_directories(test_roundtrip PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_roundtrip PRIVATE Qt6::Core Qt6::SerialPort Qt6::Network
    ct_device_core)

# Integration test: GUI protocol stack against the REAL firmware core in
# firmware/ (engine/serial/flash/identity modules compiled for the host).
# Full-tree only: the engine and protocol core it compiles are not part of the
# public source release (see the FIRMWARE_FULL note at the resolver).
#
# fleet_identity.c is in the list because serial_proto.c answers CMD_READ_FLEET_ID
# out of it — without it the link fails on fleet_identity() rather than on
# anything the test is about. Note it is compiled here with NO -DCT_* flags, so
# the test always faces an UNPROVISIONED unit: the identity is a build input, and
# the honest way to exercise a provisioned one would be to rebuild the firmware,
# not to poke a value in over the wire (there is no command that can).
if(FIRMWARE_FULL)
qt_add_executable(test_firmware_link
    test/test_firmware_link.cpp
    test/fake_device_link.h
    src/model/package_builder.cpp       # the Builder, end to end (testBuilderPackageEndToEnd)
    src/scripting/script_compiler.cpp   # mapWithScript, which the Builder maps with
    src/protocol/config_transfer.cpp
    src/protocol/firmware_update.cpp
    src/protocol/sealed_install.cpp
    src/model/sealed_stream.cpp
    src/protocol/firmware_image.cpp
    src/protocol/access_state.cpp
    src/protocol/cobs.cpp
    src/protocol/framer.cpp
    src/protocol/device_session.cpp
    src/protocol/capacity.cpp
    src/protocol/hardware.cpp
    src/protocol/device_link.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
    ${FIRMWARE_DIR}/src/engine_core.c
    # The MathOp evaluator, split out of engine_core.c so the script VM can link
    # without the engine. engine_core.c calls into it too, so it travels with it.
    ${FIRMWARE_DIR}/src/engine_math.c
    ${FIRMWARE_DIR}/src/serial_proto.c
    # CMD_GET_HARDWARE's reply is built here, from facts the glue reads.
    ${FIRMWARE_DIR}/src/hw_identity.c
    ${FIRMWARE_DIR}/src/flash_store.c
    # The licence store, so serial_proto.c has something to link against and
    # so the record round-trips through the REAL device code in the tests.
    ${FIRMWARE_DIR}/src/license_store.c
    ${FIRMWARE_DIR}/src/sha256.c
    ${FIRMWARE_DIR}/src/cobs.c
    ${FIRMWARE_DIR}/src/seal.c
    # The firmware-update path, compiled for the host so its state machine is
    # exercised off-hardware. fw_host_stub.c supplies the RAM model those
    # modules read through FW_FLASH_PTR, a NOR-accurate erase/program driver,
    # and the g_fw_header symbol the status report reads.
    ${FIRMWARE_DIR}/src/fw_update.c
    ${FIRMWARE_DIR}/src/bcb.c
    ${FIRMWARE_DIR}/src/fw_image.c
    # The script VM: engine_core.c calls into it from engine_tick and
    # engine_load_config, so the firmware-link test needs it to link at all —
    # which also means this test now exercises the engine WITH scripting
    # present, exactly as the device runs.
    ${FIRMWARE_DIR}/src/script_exec.c
    ${FIRMWARE_DIR}/src/script_cycles.c
    ${FIRMWARE_DIR}/src/script_vm.c
    # Built for the host, the VM above runs version 2 (script_vm.h,
    # SCRIPT_FRAMES), whose frame buffers are the 2.0's file.
    ${FIRMWARE_DIR}/v2/src/script_frames.c
    # The main loop's load arithmetic (firmware 1.0.13). Hardware hands it a
    # cycle count; here the test does, which is the only way its sums get run
    # against numbers whose answer is known.
    ${FIRMWARE_DIR}/src/loop_meter.c
    # Which bytes of the host link's circular DMA buffer are new. The handler
    # that uses it is HAL code; this is the arithmetic it got wrong for years,
    # pulled out so a simulated buffer can be run against it here.
    ${FIRMWARE_DIR}/src/serial_rx.c
    test/fw_host_stub.c
)
target_include_directories(test_firmware_link PRIVATE ${FIRMWARE_DIR}/include)
# SerialPort comes in with device_session -> device_link. The test never opens a
# port; it only needs the wire-format parsers, which live on the same side of
# the wall as the transport.
target_link_libraries(test_firmware_link PRIVATE Qt6::Core Qt6::Network Qt6::SerialPort
    ct_lua) # script_compiler.cpp, for the Builder

# Unit test: the retained-value (PRESERVE) 2-page flash ring, exercised against
# RAM pages. Pure firmware logic — no Qt needed. Full-tree only, like
# test_firmware_link above: preserve_store.c is engine internals.
add_executable(test_preserve
    test/test_preserve.cpp
    ${FIRMWARE_DIR}/src/preserve_store.c
)
target_include_directories(test_preserve PRIVATE ${FIRMWARE_DIR}/include)
endif() # FIRMWARE_FULL

# Unit test: the script VM verifier and cost model, exhaustively. Pure firmware
# logic (script_vm.c has no engine deps) — no Qt. This guards the safety
# foundation the whole scripting feature rests on; every rejection reason has a
# case, so a verifier that stopped rejecting one would fail here.
add_executable(test_script_vm
    test/test_script_vm.cpp
)
target_include_directories(test_script_vm PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_script_vm PRIVATE ct_device_core)

# Unit test: the script INTERPRETER, against a RAM signal table. Where
# test_script_vm covers memory safety (the verifier), this covers the other
# half of the contract — liveness — which the verifier deliberately does not
# provide: it accepts an infinite self-jump as legal, so only the interpreter's
# per-dispatch budget stops one. Each of INTERPRETER REQUIREMENTS R1-R5 has a
# test that fails if the requirement is dropped.
#
# engine_math.c comes along for engine_math_eval, the evaluator the VM shares
# with executeMath — which is exactly the point: the test exercises the real
# arithmetic, not a stand-in. It used to be engine_core.c + flash_store.c;
# extracting the evaluator into its own translation unit is what let the whole
# engine drop out of this link, here and in the configurator.
add_executable(test_script_exec
    test/test_script_exec.cpp
)
target_include_directories(test_script_exec PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_script_exec PRIVATE ct_device_core)

# scriptc — the script compiler as a command-line tool, so the HARDWARE suite
# can get an image out of the real compiler as a file. Without it the only way
# to put GUI-compiled bytecode on a board would be to drive the dialog by hand,
# and the cross-language check (does the device's verifier accept what this
# compiler emits, and does the board compute what the desktop simulator said?)
# would not be automatable at all.
qt_add_executable(scriptc
    src/tools/scriptc_main.cpp
    src/scripting/script_compiler.cpp
    src/scripting/script_simulator.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(scriptc PRIVATE ${FIRMWARE_DIR}/include)
# No Widgets: a compiler has no business linking a GUI toolkit, and keeping it
# out is what lets this run on a build machine with no display.
target_link_libraries(scriptc PRIVATE ct_lua Qt6::Core Qt6::Network ct_device_core)

# The Lua-subset compiler, end to end: compile Lua -> the DEVICE's verifier ->
# the DEVICE's interpreter -> check the signal values. Linking the real VM
# rather than a stub is the whole point; bytecode is unreadable by inspection,
# so running it is the only way to know the compiler emitted what it meant to.
qt_add_executable(test_script_compiler
    test/test_script_compiler.cpp
    src/scripting/script_compiler.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_script_compiler PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_script_compiler PRIVATE ct_lua Qt6::Core Qt6::Network
    ct_device_core)

# The desktop simulator and the script's path to a device. Where
# test_script_compiler proves the compiler emits what it meant to, this proves
# the two things that stand between a correct compiler and a working feature:
# that the simulator's answers are the device's, and that the bytecode actually
# reaches the unit through mapWithScript() and the chunk table.
qt_add_executable(test_script_sim
    test/test_script_sim.cpp
    src/scripting/script_compiler.cpp
    # The disassembler is here rather than only under the dialog because what it
    # decodes is the retained image this test builds and round-trips: its
    # listing is checked against the instructions the compiler is known to have
    # emitted, which needs no widgets.
    src/scripting/script_disassembler.cpp
    src/scripting/script_simulator.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_script_sim PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_script_sim PRIVATE ct_lua Qt6::Core Qt6::Network
    ct_device_core)

# The Device Script DIALOG, driven through its own buttons on the offscreen
# platform. Everything below it is covered by the two tests above; this covers
# the wiring, and in particular the one failure that would be silent — OK not
# writing the script back into the document.
qt_add_executable(test_script_editor
    test/test_script_editor.cpp
    src/ui/script_editor_dialog.cpp
    src/ui/lua_console_dialog.cpp      # LuaHighlighter
    src/scripting/script_compiler.cpp
    src/scripting/script_disassembler.cpp
    src/scripting/script_simulator.cpp
    src/scripting/script_runner.cpp
    src/scripting/lua_sandbox.cpp
    src/scripting/config_bindings.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_script_editor PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_script_editor PRIVATE ct_lua Qt6::Widgets Qt6::Core Qt6::Network
    ct_device_core)

# Can the manual be READ from where F1 offers it? Two of the dialogs that offer
# help are modal, and a modal dialog does not merely cover other windows - it
# blocks input to them. This pins the arrangement that keeps the help window
# reachable, and does it for every dialog that offers help rather than for the
# two that do today. Run it with --live on a machine with a desktop and it
# checks the blocking itself, via Win32 IsWindowEnabled, with a polarity
# control; that mode is deliberately not in the sweep since it needs a session.
qt_add_executable(test_help_access
    test/test_help_access.cpp
    src/ui/help_window.cpp
    src/ui/script_editor_dialog.cpp
    src/ui/firmware_update_dialog.cpp
    src/ui/lua_console_dialog.cpp
    src/protocol/device_link.cpp
    src/protocol/device_session.cpp
    src/protocol/capacity.cpp
    src/protocol/hardware.cpp
    src/protocol/framer.cpp
    src/protocol/cobs.cpp
    src/protocol/firmware_image.cpp
    src/protocol/firmware_update.cpp
    src/protocol/config_transfer.cpp
    src/protocol/asc_log.cpp
    src/protocol/can_log_export.cpp
    src/scripting/script_compiler.cpp
    src/scripting/script_disassembler.cpp
    src/scripting/script_simulator.cpp
    src/scripting/script_runner.cpp
    src/scripting/lua_sandbox.cpp
    src/scripting/config_bindings.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_help_access PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_help_access
    PRIVATE ct_lua Qt6::Widgets Qt6::Help Qt6::SerialPort Qt6::PrintSupport
            Qt6::Core Qt6::Network ct_device_core)

# The Update Firmware window on a unit with a Get password. The status read is
# gated on Get and a reset forgets every proof, so after a good update the
# window used to report failure and skip the restore offer. This opens the
# real window against a fake link that refuses the read until the re-prove
# callback has run.
qt_add_executable(test_firmware_update_dialog
    test/test_firmware_update_dialog.cpp
    test/fake_device_link.h
    src/ui/firmware_update_dialog.cpp
    src/protocol/device_link.cpp
    src/protocol/device_session.cpp
    src/protocol/capacity.cpp
    src/protocol/hardware.cpp
    src/protocol/framer.cpp
    src/protocol/cobs.cpp
    src/protocol/firmware_image.cpp
    src/protocol/firmware_update.cpp
    src/protocol/config_transfer.cpp
    src/protocol/asc_log.cpp
    src/protocol/can_log_export.cpp
    src/scripting/script_compiler.cpp
    src/scripting/script_disassembler.cpp
    src/scripting/script_simulator.cpp
    src/scripting/script_runner.cpp
    src/scripting/lua_sandbox.cpp
    src/scripting/config_bindings.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_firmware_update_dialog PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_firmware_update_dialog
    PRIVATE ct_lua Qt6::Widgets Qt6::SerialPort Qt6::Core Qt6::Network ct_device_core)

# Online → LED Brightness… (a CAN Triple 2.0's own setting): the dialog's
# preview, keep and cancel against a model of the unit behind a fake link, and
# the session helpers under it.
qt_add_executable(test_led_brightness
    test/test_led_brightness.cpp
    test/fake_device_link.h
    src/ui/led_brightness_dialog.cpp
    src/protocol/device_link.cpp
    src/protocol/device_session.cpp
    src/protocol/capacity.cpp
    src/protocol/hardware.cpp
    src/protocol/framer.cpp
    src/protocol/cobs.cpp
    src/model/config_lock.cpp
    src/model/access_keys.cpp
)
target_include_directories(test_led_brightness PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_led_brightness
    PRIVATE Qt6::Widgets Qt6::SerialPort Qt6::Core Qt6::Network ct_device_core)

# Online → Event Log… (a CAN Triple 2.0 from firmware 2.1.0): the log read in
# pages from a fake unit that answers as the firmware does, a unit that keeps
# none, a reply that cannot be read, every record in words, and the window —
# newest first, and Clear proving the Send password before it clears.
qt_add_executable(test_event_log_view
    test/test_event_log_view.cpp
    test/fake_device_link.h
    src/ui/event_log_dialog.cpp
    src/protocol/device_link.cpp
    src/protocol/device_session.cpp
    src/protocol/capacity.cpp
    src/protocol/hardware.cpp
    src/protocol/framer.cpp
    src/protocol/cobs.cpp
    src/model/config_lock.cpp
    src/model/access_keys.cpp
)
target_include_directories(test_event_log_view PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_event_log_view
    PRIVATE Qt6::Widgets Qt6::SerialPort Qt6::Core Qt6::Network ct_device_core)

# Online → USB Mode… and the way back from a SocketCAN adapter: the session
# helpers, the dialog's choices against a fake link (what each sends, and that
# OK on what is offered never surprises), and finding adapters in a fake sysfs.
qt_add_executable(test_usb_mode
    test/test_usb_mode.cpp
    test/fake_device_link.h
    src/ui/usb_mode_dialog.cpp
    src/protocol/usb_adapter.cpp
    src/protocol/device_link.cpp
    src/protocol/device_session.cpp
    src/protocol/capacity.cpp
    src/protocol/hardware.cpp
    src/protocol/framer.cpp
    src/protocol/cobs.cpp
    src/model/config_lock.cpp
    src/model/access_keys.cpp
)
target_include_directories(test_usb_mode PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_usb_mode
    PRIVATE Qt6::Widgets Qt6::SerialPort Qt6::Core Qt6::Network ct_device_core)

# Tools → Theme: the four palettes read the way a customer reads them (WCAG
# contrast for every text colour on every surface it is drawn on, and the
# colours with a meaning on every theme), then switching, putting Windows
# Default back, and keeping the choice.
qt_add_executable(test_theme
    test/test_theme.cpp
    src/ui/theme.cpp
)
target_link_libraries(test_theme PRIVATE Qt6::Widgets Qt6::Core)

# Tools → Options…: the theme goes live as the combo changes and Cancel puts
# the old one back; "Remember last connection" is off by default, kept by OK
# and not by Cancel, and turning it off forgets the connection it kept.
qt_add_executable(test_options_dialog
    test/test_options_dialog.cpp
    src/ui/options_dialog.cpp
    src/ui/theme.cpp
)
target_link_libraries(test_options_dialog PRIVATE Qt6::Widgets Qt6::Core)

# The help in the theme: help.css as served on every palette (as shipped when
# light; every colour swapped, readable and nothing else changed when dark),
# then the real help window on the compiled manual built beside it, repainted
# where the reader was when the theme changes.
qt_add_executable(test_help_theme
    test/test_help_theme.cpp
    src/ui/help_window.cpp
    src/ui/theme.cpp
)
target_compile_definitions(test_help_theme
    PRIVATE CT_HELP_CSS="${CMAKE_CURRENT_SOURCE_DIR}/help/pages/help.css")
target_link_libraries(test_help_theme PRIVATE Qt6::Widgets Qt6::Help Qt6::Core)
add_dependencies(test_help_theme help_docs)

# The CAN Triple 2.0 firmware line's update scheme: what the Manager mirrors of
# it (the confirm command, the trial state, the rollback results, the copies in
# the status reply, the 2.0's image limits) held against that line's own
# headers, and what the Manager does with them. Built only beside a firmware
# tree that has the 2.0 line. v2_wire_values.c is a library of its own because
# the 2.0 headers and the 1.x ones define the same names and cannot share a
# translation unit, or even an include path.
if(EXISTS "${FIRMWARE_DIR}/v2/include/protocol.h")
    add_library(ct_v2_wire_values STATIC test/v2_wire_values.c)
    target_include_directories(ct_v2_wire_values PRIVATE ${FIRMWARE_DIR}/v2/include)
    qt_add_executable(test_firmware_v2
        test/test_firmware_v2.cpp
        test/fake_device_link.h
        src/protocol/device_link.cpp
        src/protocol/framer.cpp
        src/protocol/cobs.cpp
        src/protocol/capacity.cpp
        src/protocol/hardware.cpp
        src/protocol/firmware_image.cpp
        src/protocol/firmware_update.cpp
        # ScriptCostScope: the 2.0's script cost model, read from its report
        src/scripting/script_simulator.cpp
    )
    target_include_directories(test_firmware_v2 PRIVATE ${FIRMWARE_DIR}/include)
    target_link_libraries(test_firmware_v2
        PRIVATE ct_v2_wire_values Qt6::Core Qt6::SerialPort ct_device_core)
endif()

# The plan's arithmetic (phase 4): what the Manager works out a configuration
# takes of a CAN Triple 2.0 that takes a plan (DeviceCapacity::planCost over
# its report, planReferences over the records) held against what the unit
# itself answers, from the 2.0 line's real store and engine compiled for the
# host (v2_plan_oracle.c, test_engine_plan.c's harness). The oracle is a
# library of its own, with only the 2.0 include directory, and the test links
# nothing of the 1.x firmware: the two lines define the same C names.
if(EXISTS "${FIRMWARE_DIR}/v2/src/engine_core.c")
    add_library(ct_v2_plan_oracle STATIC
        test/v2_plan_oracle.c
        ${FIRMWARE_DIR}/v2/src/engine_core.c
        ${FIRMWARE_DIR}/v2/src/engine_math.c
        ${FIRMWARE_DIR}/v2/src/flash_store.c
        ${FIRMWARE_DIR}/v2/src/fw_image.c
        ${FIRMWARE_DIR}/v2/src/signal_scaling.c
        ${FIRMWARE_DIR}/v2/src/crc8_rule.c
        ${FIRMWARE_DIR}/v2/src/can_field.c
        ${FIRMWARE_DIR}/v2/src/script_exec.c
        ${FIRMWARE_DIR}/v2/src/script_vm.c
        ${FIRMWARE_DIR}/v2/src/script_frames.c
        ${FIRMWARE_DIR}/v2/src/script_cycles.c
        ${FIRMWARE_DIR}/v2/src/label_store.c
    )
    target_include_directories(ct_v2_plan_oracle PRIVATE ${FIRMWARE_DIR}/v2/include)
    qt_add_executable(test_plan_v2
        test/test_plan_v2.cpp
        src/protocol/capacity.cpp
        src/model/plan_budget.cpp
    )
    target_link_libraries(test_plan_v2 PRIVATE ct_v2_plan_oracle Qt6::Core)
endif()

# Channel labels show the unit; channel IDENTITY stays the bare name. The
# dialogs' read-only "Input :" boxes used to BE the identity — decorating them
# without separating the two jobs rewrites the configuration to name a channel
# that does not exist, silently. This drives each calculation editor open and
# shut and checks the document is unchanged.
qt_add_executable(test_channel_labels
    test/test_channel_labels.cpp
    src/ui/math_dialog.cpp
    src/ui/conditions_dialog.cpp
    src/ui/counters_dialog.cpp
    src/ui/timers_dialog.cpp
    src/ui/integrators_dialog.cpp
    src/ui/pid_controllers_dialog.cpp
    src/ui/tables_dialog.cpp
    src/model/target_features.cpp
    src/model/target_features.h
    src/ui/numeric_grid.cpp
    src/ui/axis_setup_dialog.cpp
    src/ui/select_channel_dialog.cpp
    src/ui/edit_channel_dialog.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_channel_labels PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_channel_labels PRIVATE Qt6::Widgets Qt6::Core Qt6::Network
    ct_device_core) # device_mapper.cpp — see test_roundtrip

# Move Up / Move Down in the seven Calculations dialogs, driven offscreen by
# the buttons' object names: the row follows the button, the edges refuse, OK
# commits the new order, Tables never cross from 2x16 into 8x8, and the
# rename-tracking lists in Constants and Tables move with their rows (a
# consumer of a moved row must still name it after OK). Same link list as
# test_channel_labels plus constants_dialog.cpp.
qt_add_executable(test_calc_order
    test/test_calc_order.cpp
    src/ui/math_dialog.cpp
    src/ui/conditions_dialog.cpp
    src/ui/counters_dialog.cpp
    src/ui/timers_dialog.cpp
    src/ui/integrators_dialog.cpp
    src/ui/pid_controllers_dialog.cpp
    src/ui/constants_dialog.cpp
    src/ui/tables_dialog.cpp
    src/model/target_features.cpp
    src/model/target_features.h
    src/ui/numeric_grid.cpp
    src/ui/axis_setup_dialog.cpp
    src/ui/select_channel_dialog.cpp
    src/ui/edit_channel_dialog.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/comms_template.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_calc_order PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_calc_order PRIVATE Qt6::Widgets Qt6::Core Qt6::Network
    ct_device_core) # device_mapper.cpp — see test_roundtrip

# ct3check - load a configuration, map it, and report what it costs, without a
# device or a GUI. Same three calls the Manager makes on a Send, so a file this
# accepts is one the Manager accepts. Not a test: it takes a path and is meant
# to be run by hand or from a script (exit 0 = clean).
qt_add_executable(ct3check
    tools/ct3check.cpp
    src/scripting/script_compiler.cpp   # mapWithScript — the Send's mapping call
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/protocol/firmware_image.cpp     # --target: a firmware image's capacity report
    src/protocol/hardware.cpp           # the board families the image loader names
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(ct3check PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(ct3check PRIVATE ct_lua Qt6::Core Qt6::Gui Qt6::Network
    ct_device_core) # device_mapper.cpp - see test_roundtrip

# CANTripleInitialProgramming - program the bootloader and application over
# the built-in ST-LINK, via a bundled OpenOCD. First programming of a
# factory-fresh board and the unbrick path in one: it depends on no code
# running on the target, so it works on a blank, corrupt or reset-looping
# unit, and a failed attempt is always recoverable by running it again.
# Validates both images with the device's own code (fw_image.c) before any
# flash is touched — the same compile-the-firmware's-sources pattern as the
# tests and ct3check, so the tool and the bootloader cannot disagree about
# what a valid image is.
#
# Plain add_executable, no Qt, and statically linked: it ships in the
# Firmware/ subfolder of an install, away from the Qt and MinGW DLLs in the
# program directory, and the whole folder is meant to be copyable onto a USB
# stick as a self-contained programming kit. A DLL dependency would quietly
# break both properties.
add_executable(CANTripleInitialProgramming
    tools/initial_programming_tool.cpp
)
target_include_directories(CANTripleInitialProgramming PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(CANTripleInitialProgramming PRIVATE ct_device_core) # fw_image
target_link_options(CANTripleInitialProgramming PRIVATE -static)

# A stand-in for OpenOCD that plays an STM32G473 through a state file: not a
# test itself (no test_ prefix, so the sweep does not run it), the fixture for
# the next one.
add_executable(fake_openocd test/fake_openocd.cpp)
target_link_options(fake_openocd PRIVATE -static)

# The initial programming tool, end to end against fake_openocd: the prompts,
# the OpenOCD commands in order, and the chip it leaves behind, for every path
# including the single-bank switch, which on real silicon is a mass erase.
qt_add_executable(test_initial_programming
    test/test_initial_programming.cpp
)
target_include_directories(test_initial_programming PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_initial_programming PRIVATE Qt6::Core ct_device_core)
add_dependencies(test_initial_programming CANTripleInitialProgramming fake_openocd)

# Multiple selection in Communications Setup, driven through the real dialog.
# The list order is the TRANSMIT order, so a reorder that loses a message or
# changes the order within the moved group corrupts a configuration in a way
# nothing downstream would flag — every section stays individually valid.
qt_add_executable(test_comms_multiselect
    test/test_comms_multiselect.cpp
    src/ui/communications_dialog.cpp
    src/ui/obd_answers_dialog.cpp
    src/model/dbc_export.cpp
    src/protocol/hardware.cpp
    src/ui/section_editor_dialog.cpp
    src/ui/import_dbc_dialog.cpp
    src/ui/select_channel_dialog.cpp
    src/ui/edit_channel_dialog.cpp
    src/ui/add_channel_dialog.cpp
    src/ui/bit_layout_table.cpp
    src/ui/numeric_grid.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/comms_template.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/target_features.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_comms_multiselect PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_comms_multiselect PRIVATE Qt6::Widgets Qt6::Core Qt6::Network
    ct_device_core) # device_mapper.cpp — see test_roundtrip

# What a message type is allowed to expose, on both sides of the same idea:
# an affordance offered where it cannot mean anything is worse than none,
# because the user reaches for it, gets a result, and the device ignores it.
#
# OFF has no channels - mapToDevice skips the section and findLayoutClashes
# returns nothing for it - so the Received Channels tab is grayed exactly as a
# relay's is. Grayed and not gone, and the rows KEPT: turning a configured
# message off and back on must return it intact, which is what separates this
# from the relay case where the rows really are dropped. Both halves are pinned,
# because merging the two branches would look like a tidy-up.
#
# A TRANSMIT ROW cannot invent a channel: what a message puts on the wire has to
# be produced on the device first, so a channel named at that picker has nothing
# writing it and the message would carry its default forever. New... is removed
# there and NOWHERE else, and the suite states all four of the pickers that keep
# it so a later tightening cannot spread unnoticed.
qt_add_executable(test_message_type_gating
    test/test_message_type_gating.cpp
    src/ui/section_editor_dialog.cpp
    src/ui/obd_answers_dialog.cpp
    src/ui/select_channel_dialog.cpp
    src/ui/edit_channel_dialog.cpp
    src/ui/add_channel_dialog.cpp
    src/ui/bit_layout_table.cpp
    src/ui/numeric_grid.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/comms_template.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/target_features.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_message_type_gating PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_message_type_gating PRIVATE Qt6::Widgets Qt6::Core Qt6::Network
    ct_device_core) # device_mapper.cpp - see test_roundtrip

# What the Add Comms Channel preview says a field can hold.
#
# Two things decide it and only two: the DBC Type chosen in the dialog and the
# Bit Length beside it. The CHANNEL's own data type must not come into it - a
# signed channel packed into an unsigned 6-bit field carries 0..63, and saying
# -32..31 there describes a field that does not exist. Arithmetic nobody checks
# by hand: the number is read, believed, and used to pick a scaling factor.
qt_add_executable(test_add_channel_preview
    test/test_add_channel_preview.cpp
    src/ui/add_channel_dialog.cpp
    src/ui/select_channel_dialog.cpp
    src/ui/edit_channel_dialog.cpp
    src/ui/numeric_grid.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/comms_template.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_add_channel_preview PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_add_channel_preview PRIVATE Qt6::Widgets Qt6::Core Qt6::Network
    ct_device_core) # device_mapper.cpp - see test_roundtrip

# Name fields cannot hold more than the device stores.
#
# The budget is a BYTE count and QLineEdit::setMaxLength counts QChars. For an
# ASCII name the two agree, which is why the gap stayed invisible - the channel
# fields were capped at 31 "characters" against a 31-BYTE label and every name
# anyone typed fitted both. One non-ASCII character is 2-4 bytes, so a
# 21-character German name is 22 bytes: over budget, clipped by the mapper, and
# returned by a Get as a different name than the one on screen. The message name
# field (17 bytes, store v18) had no cap at all.
qt_add_executable(test_name_limits
    test/test_name_limits.cpp
    src/ui/section_editor_dialog.cpp
    src/ui/edit_channel_dialog.cpp
    src/ui/constants_dialog.cpp
    src/ui/add_channel_dialog.cpp
    src/ui/select_channel_dialog.cpp
    src/ui/bit_layout_table.cpp
    src/ui/numeric_grid.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/comms_template.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/target_features.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_name_limits PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_name_limits PRIVATE Qt6::Widgets Qt6::Core Qt6::Network
    ct_device_core) # device_mapper.cpp - see test_roundtrip

# The hex-aware spin boxes behind every decimal field, driven offscreen: a 0x
# spelling reads as the value, an incomplete one can be typed through, an
# out-of-range one lands on the limit, and decimal is untouched. Header-only
# classes, so nothing but Qt links.
qt_add_executable(test_hex_input
    test/test_hex_input.cpp
)
target_link_libraries(test_hex_input PRIVATE Qt6::Widgets Qt6::Core)

# Every number field and list box shows each of its values whole, in the
# Fusion themes and in the Windows 11 style alike, and no number field has
# up/down arrows: the application-wide rule (field_widths.h) installed as main()
# does, over the kinds of field the editors use. Whether a value shows whole is
# read off the pixels Qt draws, not the rule's own sums; the --screenshots
# helper's check (input_audit.h) runs over the same fields. Header-only, so
# nothing but Qt links.
qt_add_executable(test_field_widths
    test/test_field_widths.cpp
)
target_link_libraries(test_field_widths PRIVATE Qt6::Widgets Qt6::Core)

# Windows remember their size between runs, and only when main() has enabled
# it: a dialog hidden at one size opens at it next time, per key; a tiny saved
# size is ignored; the main window's whole geometry comes back. Header-only
# (window_memory.h), so nothing but Qt links; QSettings goes to a scratch dir.
qt_add_executable(test_window_memory
    test/test_window_memory.cpp
)
target_link_libraries(test_window_memory PRIVATE Qt6::Widgets Qt6::Core)

# The Monitor Channels picker, driven offscreen: which rows >> and << move and
# in what order, what selection() returns, the Find box, and that an empty
# right-hand list means every channel. Depends on channel.h alone, so nothing
# but Qt links.
qt_add_executable(test_monitor_select
    test/test_monitor_select.cpp
    src/ui/monitor_channel_select_dialog.cpp
    src/model/channel_list.cpp
    src/model/user_paths.cpp
)
target_link_libraries(test_monitor_select PRIVATE Qt6::Widgets Qt6::Core)

# Monitor Channels' channel selection, driven offscreen against a document
# mapped through the real mapper and a DeviceLink that is never opened: the
# chosen channels shown first in the chosen order and the rest hidden, the
# reorder made through the vertical header so a value arriving by signal index
# still lands on its channel's row, Show All putting name order back, and the
# selection surviving a rebuild. The model list is test_protection's;
# device_session -> device_link brings SerialPort in, as in test_firmware_link.
qt_add_executable(test_monitor_channels
    test/test_monitor_channels.cpp
    src/ui/monitor_channels_dialog.cpp
    src/ui/live_plot_dialog.cpp
    src/model/plot_history.cpp
    src/ui/monitor_channel_select_dialog.cpp
    src/model/channel_list.cpp
    src/protocol/access_state.cpp
    src/protocol/capacity.cpp
    src/protocol/hardware.cpp
    src/protocol/cobs.cpp
    src/protocol/framer.cpp
    src/protocol/device_link.cpp
    src/protocol/device_session.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/comms_template.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_monitor_channels PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_monitor_channels PRIVATE Qt6::Widgets Qt6::Core Qt6::Network
    Qt6::SerialPort ct_device_core) # device_mapper.cpp — see test_roundtrip

# The two licensing dialogs, driven offscreen with no device: which inputs
# enable Build/Apply, which refuse them and why, and the clear-password box's
# gating. The device-facing halves cannot run here and are not pretended to.
# device_session -> device_link brings SerialPort in, exactly as in
# test_firmware_link; no port is ever opened.
qt_add_executable(test_license_dialogs
    test/test_license_dialogs.cpp
    src/ui/secure_builder_dialog.cpp
    src/ui/firmware_license_dialog.cpp
    # The Target Firmware dialog is driven here too: same shape (a document, a
    # link that never opens), and its Choose Firmware Image… needs the image
    # loader, which needs the device's validator from ct_device_core.
    src/ui/target_firmware_dialog.cpp
    src/protocol/firmware_image.cpp
    src/protocol/device_session.cpp
    src/protocol/capacity.cpp
    src/protocol/hardware.cpp
    src/protocol/device_link.cpp
    src/protocol/access_state.cpp
    src/protocol/cobs.cpp
    src/protocol/framer.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/comms_template.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/target_features.cpp
    src/model/bundled_firmware.cpp
    src/model/unit_target.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_license_dialogs PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_license_dialogs PRIVATE Qt6::Widgets Qt6::Core Qt6::Network
    Qt6::SerialPort ct_device_core)

# Which product and firmware a document is made for, and what that lets it use.
#
# A document's TARGET decides which of the CAN Triple 2.0's features the editors
# offer (target_features.h), and File > New makes one for a product as the
# firmware installed beside the program (bundled_firmware.h). This suite pins the
# gate's answers and words for an original CAN Triple, an older CAN Triple 2.0
# and a current one; the newest image of the right board being the one taken
# from a folder of them; the target's firmware travelling in the file; and a
# change of target listing what the new one cannot run (checkTargetChange) while
# a move up lists nothing.
qt_add_executable(test_target_features
    test/test_target_features.cpp
    src/model/target_features.cpp
    src/model/bundled_firmware.cpp
    src/model/unit_target.cpp
    src/protocol/firmware_image.cpp
    src/protocol/hardware.cpp
    src/protocol/capacity.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_target_features PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_target_features PRIVATE Qt6::Core Qt6::Network ct_device_core)

# Lookup tables of one kind (schema 26): 2-axis and 3-axis, each axis with a
# data type and decimal places of its own (Default: its channel's), the values
# in the output's. The model, the file and an older document's 2x16 and 8x8
# migrating into it, every type packed as the unit lays it out, the mapper both
# ways for a CAN Triple 2.0 from 2.0.12 and down to the fixed tables for any
# other target, and Check Channels; then, where the 2.0 line's engine is in the
# tree, random tables of every type mapped by the Manager and run by the unit's
# own engine (v2_plan_oracle.c, v2o_tables_eval).
qt_add_executable(test_lookup_tables
    test/test_lookup_tables.cpp
    src/model/target_features.cpp
    src/model/bundled_firmware.cpp
    src/model/unit_target.cpp
    src/protocol/firmware_image.cpp
    src/protocol/hardware.cpp
    src/protocol/capacity.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_lookup_tables PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_lookup_tables PRIVATE Qt6::Core Qt6::Network ct_device_core)
if(TARGET ct_v2_plan_oracle)
    target_link_libraries(test_lookup_tables PRIVATE ct_v2_plan_oracle)
    target_compile_definitions(test_lookup_tables PRIVATE CT_HAS_V2_ORACLE=1)
endif()

# Exponential moving averages (the maths op EMA, a CAN Triple 2.0 from 2.0.12):
# the op in the one table, the target's report deciding where it runs, the
# mapper both ways and its refusals, Check Channels and the file; then, where
# the 2.0 line's engine is in the tree, averages mapped by the Manager and run
# by the unit's own engine (v2_plan_oracle.c, v2o_math_run).
qt_add_executable(test_math_ema
    test/test_math_ema.cpp
    src/model/target_features.cpp
    src/model/bundled_firmware.cpp
    src/model/unit_target.cpp
    src/protocol/firmware_image.cpp
    src/protocol/hardware.cpp
    src/protocol/capacity.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_math_ema PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_math_ema PRIVATE Qt6::Core Qt6::Network ct_device_core)
if(TARGET ct_v2_plan_oracle)
    target_link_libraries(test_math_ema PRIVATE ct_v2_plan_oracle)
    target_compile_definitions(test_math_ema PRIVATE CT_HAS_V2_ORACLE=1)
endif()

# The device script's frame buffers (bytecode version 2, a CAN Triple 2.0 from
# 2.0.12): the target's report and its features, a transmit message sent by
# the script alone through the mapper, Check Channels, the summary and the
# file, the script compiled against the configuration's messages with its RAM
# counted and its listing; then, where the 2.0 line's engine is in the tree,
# the Manager's tables and script run by the unit's own engine (v2_plan_oracle.c,
# v2o_script_run): frames in, replies out, and the RAM its SAVE counts.
qt_add_executable(test_script_frames
    test/test_script_frames.cpp
    src/scripting/script_compiler.cpp
    src/scripting/script_disassembler.cpp
    src/model/target_features.cpp
    src/model/bundled_firmware.cpp
    src/model/unit_target.cpp
    src/protocol/firmware_image.cpp
    src/protocol/hardware.cpp
    src/protocol/capacity.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_script_frames PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_script_frames PRIVATE ct_lua Qt6::Core Qt6::Network)
# The 2.0 line's library AHEAD of the device core: both define the script VM's
# C names (script_vm.c, script_frames.c), and the linker takes each from the
# first library that has it. Behind the core, the 2.0's engine ran the 1.x
# tree's copy of the verifier and its cost table; ahead of it, the Manager's
# compiled image is verified and run by the 2.0's own, and every firmware
# object in the link is the 2.0's (a link map shows it). The core stays after
# it for anything the 2.0's library does not define.
if(TARGET ct_v2_plan_oracle)
    target_link_libraries(test_script_frames PRIVATE ct_v2_plan_oracle)
    target_compile_definitions(test_script_frames PRIVATE CT_HAS_V2_ORACLE=1)
endif()
target_link_libraries(test_script_frames PRIVATE ct_device_core)

# The CAN Triple 2.0's own device channels (the supply, vehicle sleep, Device
# Script Running) left out of a configuration for the original CAN Triple: the
# catalogue, the lists following the target, the mapper's slots and warnings,
# and a device script that reads one, run on the device's own interpreter.
qt_add_executable(test_x1_device_channels
    test/test_x1_device_channels.cpp
    src/scripting/script_compiler.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_x1_device_channels PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_x1_device_channels PRIVATE ct_lua Qt6::Core Qt6::Network
    ct_device_core)

# The gateway's functions (a CAN Triple 2.0 from 2.1.0, store v26): messages
# sent on a change, on an event and on receipt, alive counters, identifiers
# received under a mask, vehicle sleep, the checksum rule's algorithms and the
# maths ops with a memory - the report, the target's gating, the file, the
# mapper both ways and its refusals, Check Channels; then, where the 2.0 line's
# engine is in the tree, the Manager's tables run by the unit's own engine
# (v2_plan_oracle.c, v2o_gateway_run). The 2.0 line's library ahead of the
# device core, as for test_script_frames.
qt_add_executable(test_gateway_v2
    test/test_gateway_v2.cpp
    src/model/target_features.cpp
    src/model/bundled_firmware.cpp
    src/model/unit_target.cpp
    src/protocol/firmware_image.cpp
    src/protocol/hardware.cpp
    src/protocol/capacity.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_gateway_v2 PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_gateway_v2 PRIVATE Qt6::Core Qt6::Network)
if(TARGET ct_v2_plan_oracle)
    target_link_libraries(test_gateway_v2 PRIVATE ct_v2_plan_oracle)
    target_compile_definitions(test_gateway_v2 PRIVATE CT_HAS_V2_ORACLE=1)
endif()
target_link_libraries(test_gateway_v2 PRIVATE ct_device_core)

# The PID controllers (a CAN Triple 2.0 from 2.1.0, store v26): the report and
# the target's gating, the file, the mapper both ways and its refusals, Check
# Channels, a rename and the report; then, where the 2.0 line's engine is in the
# tree, the Manager's records run by the unit's own engine (v2o_gateway_run).
# The 2.0 line's library ahead of the device core, as for test_gateway_v2.
qt_add_executable(test_pid_controllers
    test/test_pid_controllers.cpp
    src/model/target_features.cpp
    src/model/bundled_firmware.cpp
    src/model/unit_target.cpp
    src/protocol/firmware_image.cpp
    src/protocol/hardware.cpp
    src/protocol/capacity.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_pid_controllers PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_pid_controllers PRIVATE Qt6::Core Qt6::Network)
if(TARGET ct_v2_plan_oracle)
    target_link_libraries(test_pid_controllers PRIVATE ct_v2_plan_oracle)
    target_compile_definitions(test_pid_controllers PRIVATE CT_HAS_V2_ORACLE=1)
endif()
target_link_libraries(test_pid_controllers PRIVATE ct_device_core)

# A device script reading a lookup table (bytecode version 3, a CAN Triple 2.0
# from 2.1.0): the target, table() compiled against the configuration's tables
# and its refusals, the listing, kept images; then, where the 2.0 line's engine
# is in the tree, the script's readings run by the unit against the tables' own.
# The 2.0 line's library ahead of the device core, as for test_script_frames.
qt_add_executable(test_script_tables
    test/test_script_tables.cpp
    src/scripting/script_compiler.cpp
    src/scripting/script_disassembler.cpp
    src/model/target_features.cpp
    src/model/bundled_firmware.cpp
    src/model/unit_target.cpp
    src/protocol/firmware_image.cpp
    src/protocol/hardware.cpp
    src/protocol/capacity.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_script_tables PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_script_tables PRIVATE ct_lua Qt6::Core Qt6::Network)
if(TARGET ct_v2_plan_oracle)
    target_link_libraries(test_script_tables PRIVATE ct_v2_plan_oracle)
    target_compile_definitions(test_script_tables PRIVATE CT_HAS_V2_ORACLE=1)
endif()
target_link_libraries(test_script_tables PRIVATE ct_device_core)

# What a DBC signal is imported as: underscores become spaces.
#
# DBC signal names are C identifiers, so an author who wants "Engine Speed" has
# to write "Engine_Speed" - the underscore is the format's limitation, and the
# channel catalogue has no such rule.
#
# The part that is easy to get wrong is WHERE. The file refers to its own
# signals by the underscored name: a SIG_VALTYPE_ line is what marks a signal as
# a float, and it is matched against DbcSignal::name. Substitute in the parser
# and every float in the file silently stops being one. So the parser keeps the
# file's spelling and the substitution sits at the one point where a signal
# becomes a CHANNEL - the import dialog's editable name column. This suite pins
# both halves together, because either alone looks fine.
# DBC export: a bus written as a .dbc reads back, through Import DBC's own
# parser and conversions, as the rows it was written from.
qt_add_executable(test_dbc_export
    test/test_dbc_export.cpp
    src/model/dbc_export.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/comms_template.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_dbc_export PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_dbc_export PRIVATE Qt6::Widgets Qt6::Core Qt6::Network
    ct_device_core) # device_mapper.cpp - see test_roundtrip

qt_add_executable(test_dbc_names
    test/test_dbc_names.cpp
    src/ui/import_dbc_dialog.cpp
    src/ui/select_channel_dialog.cpp
    src/ui/edit_channel_dialog.cpp
    src/ui/numeric_grid.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/comms_template.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_dbc_names PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_dbc_names PRIVATE Qt6::Widgets Qt6::Core Qt6::Network
    ct_device_core) # device_mapper.cpp - see test_roundtrip

# The Channel Editor's Source column: where a value COMES FROM.
#
# Reported as a bug: the column named a TRANSMIT message as a channel's source.
# A transmit row READS the channel - the message is where the value goes, not
# where it comes from - and for a channel that is only transmitted the column
# was also disclosing which message carries it.
#
# The fix was a deletion rather than a special case: the column had its own walk
# of the document, a second implementation of a rule analyzeChannelUsage()
# already owns for Check Channels and the Config Summary. Four more
# disagreements came out with the transmit one (a relay's leftover rows, a
# zero-mask identifier, an inactive calculation, an Off section), and this suite
# pins all five plus the one transmit message that IS a source: a Transmit CRC8
# publishes its computed checksum into a channel.
qt_add_executable(test_channel_source
    test/test_channel_source.cpp
    src/ui/channel_editor_dialog.cpp
    src/ui/edit_channel_dialog.cpp
    src/ui/numeric_grid.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/comms_template.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_channel_source PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_channel_source PRIVATE Qt6::Widgets Qt6::Core Qt6::Network
    ct_device_core) # device_mapper.cpp - see test_roundtrip

# Saving as JSON: the deliberate exception to the sealed .ct3.
#
# Two properties in tension, and both are pinned. The bytes must really be
# LEGIBLE - that is the entire reason to choose the format, so this suite looks
# for the plaintext and requires it PRESENT, the exact inverse of what
# test_comms_template asserts about .ct3t. And it must never happen by
# ACCIDENT: a new document, a Save on a .ct3 and a Save on a .ct3s all stay
# sealed, because a format that leaks into files nobody chose it for is the
# failure this option was weighed against before it was built.
#
# Headless: no widgets.
qt_add_executable(test_json_format
    test/test_json_format.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/comms_template.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_json_format PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_json_format PRIVATE Qt6::Core Qt6::Network Qt6::Widgets
    ct_device_core) # device_mapper.cpp - see test_roundtrip

# Bit collisions in a CAN frame, and which of them refuse.
#
# The rule this pins was computed in four places before frame_layout.h existed
# and one of them disagreed: the channel-vs-identifier check treated a row as a
# contiguous run of absolute bit positions, which holds under WordSwap and not
# under Normal - the default. It therefore refused correct layouts and passed
# broken ones, and it is the rule this release makes BLOCKING. A refusal
# computed the wrong way is worse than no refusal, so the geometry is pinned
# here against the device's own bit walk, with the worked example that fails
# under the old rule kept as the regression guard.
#
# Headless: no widgets, so no Qt GUI needed.
qt_add_executable(test_frame_layout
    test/test_frame_layout.cpp
    src/ui/section_editor_dialog.cpp
    src/ui/add_channel_dialog.cpp
    src/ui/select_channel_dialog.cpp
    src/ui/edit_channel_dialog.cpp
    src/ui/bit_layout_table.cpp
    src/ui/numeric_grid.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/target_features.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_frame_layout PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_frame_layout PRIVATE Qt6::Core Qt6::Network Qt6::Widgets
    ct_device_core) # device_mapper.cpp - see test_roundtrip

# Communications templates: the .ct3t container, the channel merge, and the
# Save… / Load… buttons driven through the real Communications Setup dialog.
#
# Three properties this pins, and each of them is a way a template quietly
# corrupts a configuration rather than failing:
#   1. the file gives up NOTHING to a text search — that is the entire reason it
#      is not JSON, and "encrypted" is a claim worth testing rather than
#      asserting;
#   2. loading never rewrites a channel the target document already had, because
#      re-scaling somebody's existing channel changes what every other message
#      using it decodes to, silently;
#   3. a template round-trips a message BYTE FOR BYTE through its JSON — a
#      dropped field is a message that looks right in the list and is wrong on
#      the wire.
qt_add_executable(test_comms_template
    test/test_comms_template.cpp
    src/ui/communications_dialog.cpp
    src/ui/obd_answers_dialog.cpp
    src/model/dbc_export.cpp
    src/protocol/hardware.cpp
    src/ui/section_editor_dialog.cpp
    src/ui/import_dbc_dialog.cpp
    src/ui/select_channel_dialog.cpp
    src/ui/edit_channel_dialog.cpp
    src/ui/add_channel_dialog.cpp
    src/ui/bit_layout_table.cpp
    src/ui/numeric_grid.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/comms_template.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/target_features.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_comms_template PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_comms_template PRIVATE Qt6::Widgets Qt6::Core Qt6::Network
    ct_device_core) # device_mapper.cpp — see test_roundtrip

# The CAN Viewer's display filters and Overwrite Mode, driven through the real
# dialog. Two properties this pins: a filter is a view and never a loss (the
# capture buffer is what Save to File writes), and an Overwrite Mode row always
# holds its identifier's LATEST frame — a stale row in a view whose whole
# purpose is "the value right now" reads as live data.
qt_add_executable(test_can_viewer
    test/test_can_viewer.cpp
    src/ui/can_viewer_dialog.cpp
    src/protocol/asc_log.cpp
    src/protocol/can_log_export.cpp
    src/protocol/cobs.cpp
    src/protocol/device_link.cpp
    src/protocol/framer.cpp
)
target_include_directories(test_can_viewer PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_can_viewer PRIVATE Qt6::Widgets Qt6::Core Qt6::Network
    Qt6::SerialPort)

# Every shipped device-script example, compiled and run on the real VM. These
# files are installed with the program and offered by the editor's Load Script…,
# so one that does not compile — or that the engine kills for exceeding its tick
# budget — reads to a user as a broken product. Headless: no Qt GUI needed.
qt_add_executable(test_script_examples
    test/test_script_examples.cpp
    src/scripting/script_compiler.cpp
    src/scripting/script_simulator.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_script_examples PRIVATE ${FIRMWARE_DIR}/include)
target_compile_definitions(test_script_examples PRIVATE
    CT_EXAMPLES_DIR="${CMAKE_SOURCE_DIR}/examples/scripts")
# The CAN Triple 2.0's cost table and budget, read as text: every example is
# held to that unit's budget too. Only where the 2.0 line's source is in the
# tree: a public clone carries its firmware as binaries, not headers, and holds
# the examples to the CAN Triple's costs alone.
if(EXISTS "${FIRMWARE_DIR}/v2/include/script_vm.h")
    target_compile_definitions(test_script_examples PRIVATE
        CT_V2_SCRIPT_VM_H="${FIRMWARE_DIR}/v2/include/script_vm.h")
endif()
target_link_libraries(test_script_examples PRIVATE ct_lua Qt6::Core Qt6::Network
    ct_device_core)

# The table editors' clipboard and the Axis Setup dialog, on the offscreen
# platform. Covers GridClipboard's TSV/clamp/skip mechanics directly, and drives
# the axis window through its own buttons — the one thing that would be silent is
# OK not returning what the grid shows.
qt_add_executable(test_tables
    test/test_tables.cpp
    src/ui/axis_setup_dialog.cpp
    src/ui/numeric_grid.cpp
    src/ui/select_channel_dialog.cpp
    src/ui/edit_channel_dialog.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_tables PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_tables PRIVATE Qt6::Widgets Qt6::Core Qt6::Network
    ct_device_core) # device_mapper.cpp — see test_roundtrip

# The scripting layer, headless: sandbox fences, ct.* bindings against a real
# Configuration, and the runner's rollback contract. Drives the same
# ScriptRunner the Lua Console does — the dialog is a thin shell over it.
qt_add_executable(test_lua
    test/test_lua.cpp
    src/scripting/lua_sandbox.cpp
    src/scripting/config_bindings.cpp
    src/scripting/script_runner.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_lua PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_lua PRIVATE ct_lua Qt6::Core Qt6::Network
    ct_device_core) # device_mapper.cpp — see test_roundtrip

# The per-message protection TIER: the ordered level, its JSON and wire
# encodings, the schema 13 -> 14 migration, the applyBusSections untick
# chokepoint, what a Get preserves, and isChannelConcealed vs
# isChannelEditLocked. Separate from test_roundtrip on purpose — as of 2.3.0 the
# device enforces nothing about message protection, so these host rules are the
# only ones left holding the feature up and they deserve a binary whose failure
# names the subject.
#
# It links the two DIALOGS as well as the model, and that is not scope creep.
# 2.3.1's rules — every marked tier carries a password of its own, changing a
# tier proves the old one and then sets a new one, and a still-concealing
# section re-locks when its editor closes — are enforced in
# SectionEditorDialog::accept() and in CommunicationsDialog, and Configuration
# cannot answer for any of them: it deliberately records only THAT a section's
# challenges were met, never which ones ran. Testing them without the widgets
# would be testing a paraphrase. Runs offscreen; the source sets QT_QPA_PLATFORM
# itself.
qt_add_executable(test_protection
    test/test_protection.cpp
    src/protocol/access_state.cpp
    src/ui/communications_dialog.cpp
    src/ui/obd_answers_dialog.cpp
    src/model/dbc_export.cpp
    src/protocol/hardware.cpp
    src/ui/section_editor_dialog.cpp
    src/ui/import_dbc_dialog.cpp
    src/ui/select_channel_dialog.cpp
    src/ui/channel_editor_dialog.cpp
    src/ui/edit_channel_dialog.cpp
    src/ui/add_channel_dialog.cpp
    src/ui/bit_layout_table.cpp
    src/ui/numeric_grid.cpp
    src/model/access_keys.cpp
    src/model/channel_catalog.cpp
    src/model/comms_template.cpp
    src/model/config_lock.cpp
    src/model/config_report.cpp
    src/model/frame_layout.cpp
    src/model/configuration.cpp
    src/model/lookup_table.cpp
    src/model/lookup_table.h
    src/model/dbc_import.cpp
    src/model/device_mapper.cpp
    src/model/plan_budget.cpp
    src/protocol/capacity.cpp
    src/model/secure_file.cpp
    src/model/config_file.cpp
    src/model/target_features.cpp
    src/model/user_paths.cpp
    src/model/validation.cpp
    src/model/obd_answers.cpp
)
target_include_directories(test_protection PRIVATE ${FIRMWARE_DIR}/include)
target_link_libraries(test_protection PRIVATE Qt6::Widgets Qt6::Core Qt6::Network
    ct_device_core) # device_mapper.cpp — see test_roundtrip

# ---------------------------------------------------------------------------
# Standalone deployment: `cmake --build build --target deploy`
#
# Produces deploy/ containing everything needed to run on a PC with no Qt and
# no MinGW installed. Two halves, and both are required:
#   1. windeployqt  -> Qt DLLs + the plugin subdirs (platforms/ especially;
#                      without qwindows.dll the app dies with "no Qt platform
#                      plugin could be initialized").
#   2. the MinGW C/C++ runtime. windeployqt --compiler-runtime is NOT used here
#      on purpose: it copies from whichever MinGW it finds, which is Qt's
#      bundled GCC 11.2.0. This project links with GCC 13.1.0, whose libstdc++
#      exports symbol versions (GLIBCXX_3.4.30+) the 11.2 DLL lacks. Shipping
#      the older one gives a "procedure entry point not found" box at launch.
#      So the runtime is copied from the actual CMAKE_CXX_COMPILER's own bin dir.
#
# The licences are staged here too, and this is the only place they are staged.
# deploy/ is the payload of BOTH distribution channels — `package` zips it and
# the Inno script installs it wholesale — so putting the notices in the payload
# means neither channel can ship binaries without them, and there is one copy to
# keep correct rather than one per channel.
# ---------------------------------------------------------------------------
if(WIN32)
    get_filename_component(_qt_bin "${Qt6_DIR}/../../../bin" ABSOLUTE)
    find_program(WINDEPLOYQT_EXE windeployqt HINTS "${_qt_bin}")

    # Runtime DLLs live beside the compiler that linked the exe.
    get_filename_component(_cxx_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
    set(MINGW_RUNTIME_DLLS "")
    foreach(_dll libgcc_s_seh-1.dll libstdc++-6.dll libwinpthread-1.dll)
        if(EXISTS "${_cxx_bin}/${_dll}")
            list(APPEND MINGW_RUNTIME_DLLS "${_cxx_bin}/${_dll}")
        else()
            message(WARNING "deploy: ${_dll} not found in ${_cxx_bin}")
        endif()
    endforeach()

    set(DEPLOY_DIR "${CMAKE_SOURCE_DIR}/deploy")

    add_custom_target(deploy
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${DEPLOY_DIR}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${DEPLOY_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy
                $<TARGET_FILE:CANTripleDeviceManager> "${DEPLOY_DIR}"
        COMMAND "${WINDEPLOYQT_EXE}" --release --no-translations
                --dir "${DEPLOY_DIR}" "${DEPLOY_DIR}/CANTripleDeviceManager.exe"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${MINGW_RUNTIME_DLLS} "${DEPLOY_DIR}"
        # The manual travels with the program — HelpWindow expects the pair
        # next to the executable.
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${HELP_BIN_DIR}/cantriple.qch" "${HELP_BIN_DIR}/cantriple.qhc"
                "${DEPLOY_DIR}"
        # And so do the licences. The MIT notice must accompany every copy of
        # the application, and LGPLv3 section 4 requires Qt's texts to travel
        # with the *binaries* — and the zip used to satisfy neither: it was a
        # folder of executables with no licence in it at all. Staging into
        # deploy/ fixes both channels at once (see the header comment above).
        #
        # COPYING is renamed on the way in for one reason: double-clicking a
        # file with no extension in Explorer opens the "how do you want to open
        # this file?" dialog, and .txt opens Notepad. The bytes are the
        # repository's own COPYING, unchanged.
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_SOURCE_DIR}/COPYING" "${DEPLOY_DIR}/COPYING.txt"
        # The other four are maintained in installer/ because that is where the
        # rest of the distribution paperwork lives; nothing but this command
        # copies them anywhere. LICENSE.LGPLv3.txt and GCC-RUNTIME-EXCEPTION.txt
        # are the verbatim texts the bundled Qt 6 and the MinGW runtime are used
        # under; LICENSE.GPLv3.txt is the GPL text both of those layer on
        # (carried for THEM — the application itself is MIT, see COPYING);
        # THIRD-PARTY-NOTICES.txt is the inventory that says which is which and
        # where the corresponding sources are.
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_SOURCE_DIR}/installer/LICENSE.LGPLv3.txt"
                "${CMAKE_SOURCE_DIR}/installer/LICENSE.GPLv3.txt"
                "${CMAKE_SOURCE_DIR}/installer/GCC-RUNTIME-EXCEPTION.txt"
                "${CMAKE_SOURCE_DIR}/installer/THIRD-PARTY-NOTICES.txt"
                "${DEPLOY_DIR}"
        # The worked device-script examples, so the editor's "Load Script…"
        # opens onto something useful on a machine that has never had a script
        # on it. Every one of them compiles and runs inside the tick budget —
        # test_script_examples proves it against the real compiler and VM.
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_SOURCE_DIR}/examples/scripts" "${DEPLOY_DIR}/examples"
        # The device's USB drivers — ST's stsw-link009 v3 package, vendored
        # verbatim in installer/drivers (the device presents as an STLINK-V3
        # composite: the Manager talks to its Virtual COM Port interface).
        # Windows Update provides the same driver on a connected machine, but
        # this tool lives on offline bench laptops, where "plug it in and wait"
        # ends at an unknown-device icon. Staged into deploy/ like everything
        # else so both distribution channels carry them and the installer's
        # single [Files] entry stays the only path into {app}.
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_SOURCE_DIR}/installer/drivers" "${DEPLOY_DIR}/Drivers"
        # The initial-programming tool, built from this repository: statically
        # linked, no DLL needs, so the Firmware/ folder works from a USB stick.
        #
        # The make_directory is NOT redundant with the one inside
        # stage_firmware.cmake below. `cmake -E copy_if_different <file> <dest>`
        # treats a dest that does not exist as a FILE NAME, so on a clean tree
        # this copy would silently produce a 500 KB file called Firmware and the
        # staging script would then fail trying to make a directory over it.
        COMMAND ${CMAKE_COMMAND} -E make_directory "${DEPLOY_DIR}/Firmware"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:CANTripleInitialProgramming>" "${DEPLOY_DIR}/Firmware"
        # The rest of Firmware/ — the .ctf this Manager release pairs with, the
        # bootloader image, and the OpenOCD kit — is staged by a script rather
        # than by copies listed here, because WHERE those files live depends on
        # which tree this is. The private tree builds them under .pio/; the
        # public repository ships the released binaries instead and has no
        # PlatformIO at all, so the copies this replaced died on it with a bare
        # file-not-found. See cmake/stage_firmware.cmake for the full reasoning,
        # including why the choice is made here at build time and not at
        # configure time.
        COMMAND ${CMAKE_COMMAND}
                -D "FIRMWARE_DIR=${FIRMWARE_DIR}"
                -D "DEPLOY_DIR=${DEPLOY_DIR}"
                -D "FW_VERSION=${FW_VERSION}"
                -D "PIO_PACKAGES=$ENV{USERPROFILE}/.platformio/packages"
                -P "${CMAKE_SOURCE_DIR}/cmake/stage_firmware.cmake"
        DEPENDS CANTripleDeviceManager CANTripleInitialProgramming help_docs
        COMMENT "Deploying standalone build to deploy/"
        VERBATIM
    )

    # Keep the in-tree build runnable after a fresh checkout/clean, so running
    # straight out of build/ behaves the same as the deployed copy.
    add_custom_command(TARGET CANTripleDeviceManager POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${MINGW_RUNTIME_DLLS} "$<TARGET_FILE_DIR:CANTripleDeviceManager>"
        VERBATIM
    )

    # `cmake --build build --target package` -> the distributable zip.
    # Staged through a CANTripleDeviceManager/ directory so the archive expands
    # into one named folder instead of spraying 32 files into the user's
    # Downloads.
    #
    # It is a straight copy of deploy/ and nothing else, which is how the zip
    # gets its licences: COPYING.txt and the three notice files are already in
    # the payload by the time this target runs. Nothing licence-shaped is listed
    # here on purpose — a second mechanism is a second thing to forget.
    set(PACKAGE_STAGE "${CMAKE_BINARY_DIR}/package")
    set(PACKAGE_ZIP "${CMAKE_SOURCE_DIR}/CANTripleDeviceManager-windows-x64.zip")

    # WORKING_DIRECTORY is the binary dir (which always exists) rather than the
    # stage dir, because the first command deletes the stage — the shell cannot
    # cd into it before it has been recreated. The tar step gets the directory
    # it needs via `cmake -E chdir`, so archive paths stay relative.
    add_custom_target(package
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${PACKAGE_STAGE}"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${DEPLOY_DIR}" "${PACKAGE_STAGE}/CANTripleDeviceManager"
        COMMAND ${CMAKE_COMMAND} -E rm -f "${PACKAGE_ZIP}"
        COMMAND ${CMAKE_COMMAND} -E chdir "${PACKAGE_STAGE}"
                ${CMAKE_COMMAND} -E tar cf "${PACKAGE_ZIP}" --format=zip
                CANTripleDeviceManager
        WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
        COMMENT "Packaging ${PACKAGE_ZIP}"
        VERBATIM
    )
    add_dependencies(package deploy)

    # -----------------------------------------------------------------------
    # `cmake --build build --target installer` -> the Setup executable.
    #
    # Same payload as `package`, wrapped by Inno Setup instead of zipped:
    # installer/CANTripleDeviceManager.iss compresses the whole of deploy/ into
    # dist/CANTripleDeviceManager-<version>-Setup.exe. It depends on deploy for
    # the obvious reason, and the script refuses to compile if that directory is
    # missing rather than emitting an empty installer.
    #
    # PROJECT_VERSION is pushed in with /D so the number lives in exactly one
    # place — the project() call at the top of this file, the same source the
    # application's own CT_APP_VERSION comes from. The .iss defaults the same
    # value behind an #ifndef purely so it still compiles standalone; a build
    # through this target always overrides it.
    #
    # Inno Setup is not a build dependency of the application, so a machine
    # without it must still configure and build normally. Hence the missing
    # compiler is reported when someone asks for an installer, not at configure
    # time.
    # -----------------------------------------------------------------------
    find_program(ISCC_EXE ISCC
        HINTS "C:/Program Files (x86)/Inno Setup 6"
              "C:/Program Files/Inno Setup 6")

    set(DIST_DIR "${CMAKE_SOURCE_DIR}/dist")
    set(INSTALLER_ISS "${CMAKE_SOURCE_DIR}/installer/CANTripleDeviceManager.iss")

    if(ISCC_EXE)
        # /O overrides the script's own OutputDir. Both point at dist/; naming
        # it here as well keeps the output path under CMake's control for
        # anyone who moves the script or builds out of a different source tree.
        add_custom_target(installer
            COMMAND ${CMAKE_COMMAND} -E make_directory "${DIST_DIR}"
            COMMAND "${ISCC_EXE}" "/DMyAppVersion=${PROJECT_VERSION}"
                    "/O${DIST_DIR}" "${INSTALLER_ISS}"
            COMMENT "Building ${DIST_DIR}/CANTripleDeviceManager-${PROJECT_VERSION}-Setup.exe"
            VERBATIM
        )
        add_dependencies(installer deploy)
    else()
        add_custom_target(installer
            COMMAND ${CMAKE_COMMAND} -E echo
                    "ISCC.exe not found. Install Inno Setup 6.3 or newer from"
            COMMAND ${CMAKE_COMMAND} -E echo
                    "https://jrsoftware.org/isinfo.php, or configure with"
            COMMAND ${CMAKE_COMMAND} -E echo
                    "-DISCC_EXE=<path-to>/ISCC.exe if it is installed elsewhere."
            COMMAND ${CMAKE_COMMAND} -E false
            VERBATIM
        )
    endif()
endif()
