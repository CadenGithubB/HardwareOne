# For more information about build system see
# https://docs.espressif.com/projects/esp-idf/en/latest/api-guides/build-system.html
# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

# ─────────────────────────────────────────────────────────────────────────────
# Pre-project configuration: target detection, board selection, partition
# table selection, SDKCONFIG_DEFAULTS layering, and sdkconfig auto-recovery.
#
# Order matters: target → board → flash size → partition table → defaults →
# auto-recovery, since each step's output feeds the next.
# ─────────────────────────────────────────────────────────────────────────────

# --- 1. Target detection ---
# Precedence: IDF_TARGET env var (set by `idf.py set-target` and by idf.py
# during normal builds) → existing sdkconfig → S3 fallback for a totally
# fresh checkout (project is S3-first).
# `idf.py set-target <chip>` and normal builds pass the target as a CMake cache
# variable (-DIDF_TARGET=<chip>). Prefer it so board/target validation compares
# against the target being configured RIGHT NOW, not a stale sdkconfig. Without
# this, switching to an ESP32 board while an ESP32-S3 build exists (or vice
# versa) trips the mismatch guard below during set-target's own reconfigure and
# aborts the switch (the reconfigure deletes/replaces sdkconfig, so reading it
# yields the old chip or the S3 fallback). Env var and sdkconfig remain fallbacks.
set(_inferred_target "")
set(_inferred_target_explicit FALSE)
if(DEFINED IDF_TARGET AND NOT "${IDF_TARGET}" STREQUAL "")
    set(_inferred_target "${IDF_TARGET}")
    set(_inferred_target_explicit TRUE)
endif()
if(NOT _inferred_target)
    set(_inferred_target "$ENV{IDF_TARGET}")
    if(_inferred_target)
        set(_inferred_target_explicit TRUE)
    endif()
endif()
# The saved config lives in config/, not at the project root. IDF would otherwise
# default SDKCONFIG to ${project_dir}/sdkconfig, so claim it here BEFORE
# project.cmake runs. tools/build_board.sh still overrides this per board with
# -DSDKCONFIG=build-<board>/sdkconfig; this default only serves a bare idf.py,
# and hw1_check_board_selection (after step 2) refuses it unless HW_BOARD is set.
set(_sdkconfig "${CMAKE_CURRENT_SOURCE_DIR}/config/sdkconfig")
if(NOT DEFINED SDKCONFIG OR "${SDKCONFIG}" STREQUAL "")
    set(SDKCONFIG "${CMAKE_CURRENT_SOURCE_DIR}/config/sdkconfig" CACHE FILEPATH
        "HardwareOne saved sdkconfig" FORCE)
endif()
if(DEFINED SDKCONFIG AND NOT "${SDKCONFIG}" STREQUAL "")
    if(IS_ABSOLUTE "${SDKCONFIG}")
        set(_sdkconfig "${SDKCONFIG}")
    else()
        set(_sdkconfig "${CMAKE_CURRENT_SOURCE_DIR}/${SDKCONFIG}")
    endif()
endif()
if(NOT _inferred_target)
    if(EXISTS "${_sdkconfig}")
        file(STRINGS "${_sdkconfig}" _target_line REGEX "^CONFIG_IDF_TARGET=\"[^\"]+\"")
        if(_target_line)
            string(REGEX REPLACE "^CONFIG_IDF_TARGET=\"([^\"]+)\".*" "\\1"
                   _inferred_target "${_target_line}")
        endif()
    endif()
endif()

# --- Optional deployment profile selection ---
#
# Boards describe hardware. Deployments describe a reproducible feature/layout
# policy for that hardware. Keep those axes separate: the Headless Node remains
# a feather_esp32_v2 on the wire and in board tooling, while gaining its own
# feature header, OTA identity, and partition table.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/HW1Deployment.cmake")
set(_hw_deployment "$ENV{HW_DEPLOYMENT}")
hw1_load_deployment("${CMAKE_CURRENT_SOURCE_DIR}" "${_hw_deployment}")
if(HW1_DEPLOYMENT_ACTIVE)
    if(_inferred_target_explicit AND
       NOT _inferred_target STREQUAL HW1_DEPLOYMENT_TARGET)
        message(FATAL_ERROR
            "HW_DEPLOYMENT=${_hw_deployment} requires target "
            "${HW1_DEPLOYMENT_TARGET}, but IDF_TARGET=${_inferred_target}")
    endif()
    set(_inferred_target "${HW1_DEPLOYMENT_TARGET}")
    set(IDF_TARGET "${HW1_DEPLOYMENT_TARGET}" CACHE STRING
        "ESP-IDF target selected by HardwareOne deployment" FORCE)
    set(HW1_DEPLOYMENT_FEATURE_FILE "${HW1_DEPLOYMENT_FEATURE_FILE}"
        CACHE INTERNAL "HardwareOne deployment feature header" FORCE)
    set(HW1_DEPLOYMENT_SDKCONFIG_FILE "${HW1_DEPLOYMENT_SDKCONFIG_FILE}"
        CACHE INTERNAL "HardwareOne deployment sdkconfig overlay" FORCE)
else()
    set(HW1_DEPLOYMENT_FEATURE_FILE "" CACHE INTERNAL
        "HardwareOne deployment feature header" FORCE)
    set(HW1_DEPLOYMENT_SDKCONFIG_FILE "" CACHE INTERNAL
        "HardwareOne deployment sdkconfig overlay" FORCE)
endif()
if(NOT _inferred_target)
    set(_inferred_target "esp32s3")
endif()

# --- 2. Board selection (HW_BOARD, all targets) ---
#
# Each file in boards/ holds the settings that distinguish one board from the
# others in its chip family (Arduino variant, PSRAM mode/CS, flash size, …).
# The chip-family defaults (sdkconfig.defaults.<target>) are auto-loaded by IDF
# based on target; the board file is layered on top so its values override.
#
# Each board file declares which chip it targets with a "# HW_TARGET: <chip>"
# marker. The active target (step 1) is chosen by `idf.py set-target`; HW_BOARD
# only LAYERS board deltas on top of it — it does not switch chips — so the two
# must agree. We validate that below and fail with a fix-it hint rather than
# silently mis-building (e.g. an S3 PSRAM mode baked onto an ESP32 bootloader).
#
# Usage: tools/build_board.sh <board> builds each board in its own build-<board>/
# directory with its own target, so switching boards never needs a fullclean
# (docs/BOARD_SWITCHING.md). Plain idf.py on the shared build/ directory:
#   HW_BOARD=xiao_s3          idf.py set-target esp32s3 && idf.py fullclean && idf.py build
#   HW_BOARD=feather_esp32_v2 idf.py set-target esp32   && idf.py fullclean && idf.py build
#
# Default board per target: esp32s3 → feathers3, esp32 → qtpy_esp32. Any other
# target has no default and must name its board with HW_BOARD: with no board
# file, step 4 would layer none of the project's defaults (partition table
# included), so that configure is refused.
set(_hw_board "$ENV{HW_BOARD}")
set(_board_file "")
set(_flash_size "8mb")   # used by the partition picker; overridden from the board file below
if(HW1_DEPLOYMENT_ACTIVE)
    if(_hw_board AND NOT _hw_board STREQUAL HW1_DEPLOYMENT_BOARD)
        message(FATAL_ERROR
            "HW_DEPLOYMENT=${_hw_deployment} is for board "
            "${HW1_DEPLOYMENT_BOARD}, but HW_BOARD=${_hw_board}")
    endif()
    set(_hw_board "${HW1_DEPLOYMENT_BOARD}")
endif()
if(NOT _hw_board)
    if(_inferred_target STREQUAL "esp32s3")
        set(_hw_board "feathers3")
    elseif(_inferred_target STREQUAL "esp32")
        set(_hw_board "qtpy_esp32")
    endif()
endif()
if(_hw_board)
    set(_board_file "${CMAKE_CURRENT_SOURCE_DIR}/boards/${_hw_board}.defaults")
    if(NOT EXISTS "${_board_file}")
        file(GLOB _available_boards
             RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}/boards"
             "${CMAKE_CURRENT_SOURCE_DIR}/boards/*.defaults")
        list(TRANSFORM _available_boards REPLACE "\\.defaults$" "")
        string(JOIN ", " _available_str ${_available_boards})
        message(FATAL_ERROR
            "HW_BOARD=${_hw_board} but boards/${_hw_board}.defaults does not exist. "
            "Available: ${_available_str}")
    endif()
    # Re-run configure when the board file changes. Everything below reads it
    # with file(STRINGS), which does NOT create a dependency on its own, so
    # without this an edit to boards/<board>.defaults is silently ignored on an
    # existing build dir: ninja sees no reason to re-run CMake, the auto-recovery
    # block in step 4 never fires, and the build succeeds with a byte-identical
    # binary. That failure mode looks exactly like a change that worked.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_board_file}")
    # Validate the board's declared chip matches the active target. HW_BOARD
    # layers settings; it cannot change the target, so a mismatch is always a
    # mistake — point the user at set-target instead of producing a bad image.
    file(STRINGS "${_board_file}" _bt_line REGEX "^# *HW_TARGET:")
    if(_bt_line)
        string(REGEX REPLACE "^# *HW_TARGET:[ \t]*([A-Za-z0-9]+).*" "\\1" _board_target "${_bt_line}")
        if(NOT _board_target STREQUAL _inferred_target)
            message(FATAL_ERROR
                "HW_BOARD=${_hw_board} targets '${_board_target}', but the active chip is "
                "'${_inferred_target}'. HW_BOARD only layers board settings — it does not "
                "switch chips. Build it with:\n"
                "    tools/build_board.sh ${_hw_board}\n"
                "(its own build directory and target), or on this directory run\n"
                "    idf.py set-target ${_board_target} && idf.py fullclean\n"
                "then rebuild with HW_BOARD=${_hw_board}.")
        endif()
    endif()
    # Flash size comes from the board file's CONFIG_ESPTOOLPY_FLASHSIZE_*MB
    # marker. The partition picker below uses it to pick partitions_*_<size>.csv.
    file(STRINGS "${_board_file}" _fs_line REGEX "^CONFIG_ESPTOOLPY_FLASHSIZE_[0-9]+MB=y")
    if(_fs_line)
        string(REGEX MATCH "FLASHSIZE_([0-9]+MB)" _ "${_fs_line}")
        string(TOLOWER "${CMAKE_MATCH_1}" _flash_size)
    endif()
    if(HW1_DEPLOYMENT_ACTIVE AND
       NOT _flash_size STREQUAL HW1_DEPLOYMENT_FLASH_SIZE)
        message(FATAL_ERROR
            "Deployment ${_hw_deployment} declares flash "
            "${HW1_DEPLOYMENT_FLASH_SIZE}, but boards/${_hw_board}.defaults "
            "declares ${_flash_size}")
    endif()
    message(STATUS "HW_BOARD=${_hw_board} (target=${_inferred_target}, flash=${_flash_size}) → layering ${_board_file}")
else()
    message(FATAL_ERROR
        "Target '${_inferred_target}' has no default board and HW_BOARD is not set, "
        "so no boards/*.defaults file would be layered: the build would take none "
        "of the project's sdkconfig defaults and ESP-IDF's stock partition table. "
        "Name the board:\n"
        "    tools/build_board.sh <board> [idf.py actions]\n"
        "(boards: the names of boards/*.defaults), or set HW_BOARD=<board>.")
endif()

# A defaulted board must not be combined with the shared config/sdkconfig or a
# sdkconfig saved for another board. Runs before anything below writes the
# sdkconfig (the partition-path and reconcile steps in section 4).
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/HW1BoardGuard.cmake")
set(_hw_board_explicit FALSE)
if((DEFINED ENV{HW_BOARD} AND NOT "$ENV{HW_BOARD}" STREQUAL "") OR HW1_DEPLOYMENT_ACTIVE)
    set(_hw_board_explicit TRUE)
endif()
hw1_check_board_selection("${CMAKE_CURRENT_SOURCE_DIR}" "${_sdkconfig}"
    ${_hw_board_explicit} "${_hw_board}" "${_board_file}")

# Optional board feature profile: boards/<board>.features.h. A board whose
# application features differ from the shared editable defaults (the P4X-EYE
# has no I2C display, a different radio and its own peripherals) states them
# here instead of in System_BuildConfig.h, because the CMake source gates below
# read literal `#define NAME value` lines and cannot evaluate board #if blocks.
# A deployment profile is more specific and is applied after (so it wins).
set(HW1_BOARD_FEATURE_FILE "")
if(_hw_board AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/boards/${_hw_board}.features.h")
    set(HW1_BOARD_FEATURE_FILE "${CMAKE_CURRENT_SOURCE_DIR}/boards/${_hw_board}.features.h")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${HW1_BOARD_FEATURE_FILE}")
    message(STATUS "HW_BOARD=${_hw_board} feature profile: ${HW1_BOARD_FEATURE_FILE}")
endif()

# An ordinary build can select an isolated, generated feature header without
# changing its board identity or choosing a deployment/partition contract.
set(HW1_FEATURE_CONFIG_FILE "" CACHE FILEPATH "HardwareOne feature configuration header")
if(HW1_FEATURE_CONFIG_FILE)
    if(HW1_DEPLOYMENT_ACTIVE)
        message(FATAL_ERROR
            "HW1_FEATURE_CONFIG_FILE cannot be combined with HW_DEPLOYMENT; "
            "use an ordinary board build for feature configurations.")
    endif()
    get_filename_component(HW1_FEATURE_CONFIG_FILE "${HW1_FEATURE_CONFIG_FILE}"
        ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    if(NOT EXISTS "${HW1_FEATURE_CONFIG_FILE}" OR IS_DIRECTORY "${HW1_FEATURE_CONFIG_FILE}")
        message(FATAL_ERROR
            "HW1 feature configuration header is missing or not a file: ${HW1_FEATURE_CONFIG_FILE}")
    endif()
    set(HW1_FEATURE_CONFIG_FILE "${HW1_FEATURE_CONFIG_FILE}" CACHE FILEPATH
        "HardwareOne feature configuration header" FORCE)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${HW1_FEATURE_CONFIG_FILE}")
    message(STATUS "HardwareOne feature configuration: ${HW1_FEATURE_CONFIG_FILE}")
endif()

# Named SDK choices accompany a named feature selection; deployments keep their
# own complete release contract. The helper also validates the editable keys.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/HW1Sdkconfig.cmake")
set(HW1_SDK_CONFIG_FILE "" CACHE FILEPATH "HardwareOne optional SDK configuration")
if(HW1_SDK_CONFIG_FILE)
    if(HW1_DEPLOYMENT_ACTIVE)
        message(FATAL_ERROR "HW1_SDK_CONFIG_FILE cannot be combined with HW_DEPLOYMENT")
    endif()
    get_filename_component(HW1_SDK_CONFIG_FILE "${HW1_SDK_CONFIG_FILE}"
        ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    set(HW1_SDK_CONFIG_FILE "${HW1_SDK_CONFIG_FILE}" CACHE FILEPATH
        "HardwareOne optional SDK configuration" FORCE)
endif()
hw1_sdkconfig_policy_files("${CMAKE_CURRENT_SOURCE_DIR}" "${_hw_board}"
    "${HW1_FEATURE_CONFIG_FILE}" "${HW1_SDK_CONFIG_FILE}"
    "${HW1_DEPLOYMENT_SDKCONFIG_FILE}" _sdk_policy_files)

# Opt-in task-watchdog soak (readiness P1-7). OFF for every ordinary build.
# When ON, config/sdkconfig.wdt_soak.defaults is layered last (panic, longer
# timeout) and the app gets HW1_WDT_SOAK=1 (main loop subscribed). Kconfig
# values stick in a build directory's sdkconfig, so the soak must never share
# one with an ordinary build: tools/build_board.sh --wdt-soak uses a directory
# ending in -wdt-soak, and anything else is refused here.
option(HW1_WDT_SOAK "Task-watchdog soak build: panic on a trip, main loop subscribed" OFF)
set(HW1_WDT_SOAK_DEFAULTS "${CMAKE_CURRENT_SOURCE_DIR}/config/sdkconfig.wdt_soak.defaults")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/HW1WdtSoak.cmake")
if(HW1_WDT_SOAK)
    hw1_wdt_soak_check_build_dir("${CMAKE_BINARY_DIR}" "${_sdkconfig}" "${HW1_WDT_SOAK_DEFAULTS}")
    message(STATUS "Task-watchdog SOAK build: ${HW1_WDT_SOAK_DEFAULTS}")
endif()

# Opt-in flash + NVS encryption (ARTEX #35). OFF for every ordinary build. When
# ON, config/sdkconfig.security_fe.defaults (and its .esp32 delta, which IDF
# picks up by target) is layered after the board and policy files. The first
# boot of such an image burns eFuses, so cmake/HW1Encrypted.cmake (checked
# after the layout is known, below) refuses it outside a directory ending in
# -encrypted, on OTA layouts, deployments, feathers3_fe and the P4 boards.
# tools/build_board.sh <board> --encrypted is the supported way in.
option(HW1_ENCRYPTED "Flash + NVS encryption (Development mode); first boot burns eFuses" OFF)
set(HW1_ENCRYPTED_DEFAULTS "${CMAKE_CURRENT_SOURCE_DIR}/config/sdkconfig.security_fe.defaults")
# Every configure needs this file: commit it with the config/sdkconfig.security_fe.* overlays.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/HW1Encrypted.cmake")

# --- 3. Partition table selection ---
#
# The CSVs under partitions/ are the only source of partition offsets and
# sizes; read them there rather than copying numbers into this comment.
# The picker further down (after the OTA registry) chooses, in order:
#   1. a deployment's own table (HW1_DEPLOYMENT_PARTITION_FILE), else
#   2. partitions_ota_no_sr_<flash>.csv when the recovery-OTA layout is on
#      ("sr" is refused there), else
#   3. partitions_<sr>_<flash>_<board>.csv if that file exists
#      (today: p4x_eye, waveshare_p4_touch_lcd_5), else
#   4. partitions_<sr>_<flash>.csv.
# <sr> is "sr" only when ENABLE_ESP_SR is 1 and HW1_SR_MODELS_IN_FILESYSTEM is
# not 1, as first defined in the saved-configuration, deployment or board
# feature header or else System_BuildConfig.h (first definition wins); that
# layout adds a "model" SPIFFS partition for WakeNet/MultiNet. Otherwise it is
# "no_sr" and the space goes to LittleFS.
# <flash> comes from the active board file (8mb by default and as a fallback).
set(_ota_layout FALSE)
if(HW1_DEPLOYMENT_ACTIVE AND HW1_DEPLOYMENT_OTA_LAYOUT)
    set(_ota_layout TRUE)
elseif(HW1_DEPLOYMENT_ACTIVE)
    # A factory-only deployment (OTA_LAYOUT=0) is still a deployment: its
    # feature header, partition table and release limit apply, but there is no
    # recovery updater, no signing and no layout id. Refuse HW_OTA_LAYOUT=1 on
    # top of it rather than silently building something the contract does
    # not describe.
    if(DEFINED ENV{HW_OTA_LAYOUT} AND NOT "$ENV{HW_OTA_LAYOUT}" STREQUAL "" AND
       NOT "$ENV{HW_OTA_LAYOUT}" STREQUAL "0")
        message(FATAL_ERROR
            "HW_DEPLOYMENT=${_hw_deployment} is a factory-only deployment "
            "(OTA_LAYOUT=0); HW_OTA_LAYOUT=$ENV{HW_OTA_LAYOUT} does not apply")
    endif()
elseif(DEFINED ENV{HW_OTA_LAYOUT})
    string(TOLOWER "$ENV{HW_OTA_LAYOUT}" _ota_layout_env)
    if(_ota_layout_env STREQUAL "1" OR
       _ota_layout_env STREQUAL "on" OR
       _ota_layout_env STREQUAL "true" OR
       _ota_layout_env STREQUAL "yes")
        set(_ota_layout TRUE)
    endif()
endif()

# Recovery-OTA board registry.
#
# Adding a row here is NOT sufficient on its own. Each supported board also
# needs, in lock-step:
#   * partitions_ota_<sr>_<flash>.csv     the partition picker below, AND the
#                                         updater, both compile this one file
#   * tools/updater/boards/<board>.defaults     recovery updater board file: chip
#                                         marker, flash size, console channel
#   * a matching row in tools/updater/CMakeLists.txt's own board registry
#   * board/layout/suffix ids in components/hw1_ota_protocol/include/...
#   * BOARD_CONTRACT / BOARD_LAYOUTS / BOARD_SUFFIXES under tools/ota
#   * boards/<board>.ota.defaults         OPTIONAL: chip deltas that apply only
#                                         to the OTA layout. The S3 boards need
#                                         none; feather_esp32_v2 needs one.
# A partial addition produces artifacts that build and then fail the paired
# audit, or worse, pass it while disagreeing about where partitions live.
#
# A board does NOT have to appear here to be OTA-capable. A deployment contract
# supplies the layout id, version suffix, partition table and release limits on
# its own and overrides this registry (see below), so a board that only ever
# ships as a deployment -- xiao_s3, which ships as pocket_assistant/xiao_s3 --
# needs only the updater board file, the updater registry row and the protocol
# constants. Adding a row here would assert a board-only layout that does not
# exist.
#
# _ota_updater_max_bytes is a release gate, not a physical limit: it is the
# point past which the updater is too close to filling its factory slot to be
# safely grown. For feather_esp32_v2 the factory partition is itself the
# tightest constraint (1144 KiB), so the gate equals the partition size.
set(_ota_expected_target "")
set(_ota_expected_flash "")
set(_ota_layout_id "")
set(_ota_version_suffix "")
set(_ota_expect_flash_encryption FALSE)
set(_ota_updater_max_bytes 0)
if(_hw_board STREQUAL "feathers3")
    set(_ota_expected_target "esp32s3")
    set(_ota_expected_flash "16mb")
    set(_ota_layout_id "hw1-f3-ota-v1")
    set(_ota_version_suffix "f3o1")
    set(_ota_updater_max_bytes 1205862)
elseif(_hw_board STREQUAL "feathers3_fe")
    set(_ota_expected_target "esp32s3")
    set(_ota_expected_flash "16mb")
    set(_ota_layout_id "hw1-f3fe-ota-v1")
    set(_ota_version_suffix "f3feo1")
    set(_ota_expect_flash_encryption TRUE)
    set(_ota_updater_max_bytes 1205862)
elseif(_hw_board STREQUAL "feather_esp32_v2")
    set(_ota_expected_target "esp32")
    set(_ota_expected_flash "8mb")
    set(_ota_layout_id "hw1-fv2-ota-v1")
    set(_ota_version_suffix "fv2o1")
    set(_ota_updater_max_bytes 1171456)
elseif(_hw_board STREQUAL "qtpy_esp32")
    # Same die and same 8 MB flash as feather_esp32_v2, so it shares
    # partitions_ota_no_sr_8mb.csv. It differs in two ways that matter:
    # CONFIG_BT_ENABLED=n (so the BLE otawrite path compiles out entirely --
    # recovery SoftAP upload is the ONLY way to get an image on), and no
    # battery hardware at all (CONFIG_HW1_UPDATER_POWER_NONE).
    set(_ota_expected_target "esp32")
    set(_ota_expected_flash "8mb")
    set(_ota_layout_id "hw1-qtpy-ota-v1")
    set(_ota_version_suffix "qtpyo1")
    set(_ota_updater_max_bytes 1171456)
endif()

# A deployment contract is more specific than the physical-board OTA registry.
# It deliberately overrides the board's legacy layout without changing the
# boardId used by the manifest protocol.
if(HW1_DEPLOYMENT_ACTIVE AND HW1_DEPLOYMENT_OTA_LAYOUT)
    set(_ota_expected_target "${HW1_DEPLOYMENT_TARGET}")
    set(_ota_expected_flash "${HW1_DEPLOYMENT_FLASH_SIZE}")
    set(_ota_layout_id "${HW1_DEPLOYMENT_LAYOUT_ID}")
    set(_ota_version_suffix "${HW1_DEPLOYMENT_VERSION_SUFFIX}")
    set(_ota_updater_max_bytes "${HW1_DEPLOYMENT_UPDATER_RELEASE_MAX}")
    if(HW1_DEPLOYMENT_FLASH_ENCRYPTION STREQUAL "1")
        set(_ota_expect_flash_encryption TRUE)
    else()
        set(_ota_expect_flash_encryption FALSE)
    endif()
endif()

if(_ota_layout)
    if(_ota_layout_id STREQUAL "")
        message(FATAL_ERROR
            "HW_OTA_LAYOUT=1 does not support HW_BOARD=${_hw_board}. Supported "
            "recovery-OTA boards: feathers3, feathers3_fe (16 MB, esp32s3), "
            "feather_esp32_v2, qtpy_esp32 (8 MB, esp32). A board with no "
            "board-only layout can still be built through a deployment "
            "contract, which supplies the layout id and partition table "
            "itself: xiao_s3 ships as HW_DEPLOYMENT=pocket_assistant/xiao_s3.")
    endif()
    if(NOT _inferred_target STREQUAL _ota_expected_target OR
       NOT _flash_size STREQUAL _ota_expected_flash)
        message(FATAL_ERROR
            "HW_BOARD=${_hw_board} recovery OTA expects target "
            "'${_ota_expected_target}' with ${_ota_expected_flash} flash, but "
            "this configure resolved target='${_inferred_target}' "
            "flash='${_flash_size}'.")
    endif()
endif()

# The ordinary/encrypted split stays out of hw1-layout-mode.txt (idf_ext.py
# reads any mode it does not know as a recovery layout); the directory name
# carries it instead, checked both ways.
hw1_encrypted_check_build("${CMAKE_BINARY_DIR}" "${_sdkconfig}" "${HW1_ENCRYPTED_DEFAULTS}"
    "${HW1_ENCRYPTED}" "${_inferred_target}" "${_hw_board}" "${_ota_layout}"
    "${HW1_DEPLOYMENT_ACTIVE}")
if(HW1_ENCRYPTED)
    message(STATUS "Flash + NVS encryption build: ${HW1_ENCRYPTED_DEFAULTS}")
endif()

# A CMake build directory must never change between the ordinary and recovery-
# OTA layouts.  The two modes use different partition tables, application
# destinations, rollback policy, and sdkconfig files; silently reusing cached
# state across them is a deployment hazard even when the source still builds.
set(_hw1_layout_mode "ordinary")
if(_ota_layout)
    set(_hw1_layout_mode "recovery-ota")
endif()
if(HW1_DEPLOYMENT_ACTIVE AND HW1_DEPLOYMENT_OTA_LAYOUT)
    set(_hw1_layout_mode "deployment:${_hw_deployment}:${_ota_layout_id}")
elseif(HW1_DEPLOYMENT_ACTIVE)
    set(_hw1_layout_mode "deployment:${_hw_deployment}:factory")
endif()
set(_hw1_layout_mode_file "${CMAKE_BINARY_DIR}/hw1-layout-mode.txt")
if(EXISTS "${_hw1_layout_mode_file}")
    file(READ "${_hw1_layout_mode_file}" _hw1_cached_layout_mode)
    string(STRIP "${_hw1_cached_layout_mode}" _hw1_cached_layout_mode)
    if(NOT _hw1_cached_layout_mode STREQUAL _hw1_layout_mode)
        message(FATAL_ERROR
            "This build directory was configured for '${_hw1_cached_layout_mode}' "
            "and cannot be reused for '${_hw1_layout_mode}'. Use a fresh -B "
            "directory; OTA and ordinary build caches are intentionally isolated.")
    endif()
else()
    file(WRITE "${_hw1_layout_mode_file}" "${_hw1_layout_mode}\n")
endif()

if(_ota_layout)
    # Keep OTA configuration isolated from the ordinary shared sdkconfig. A
    # cached default SDKCONFIG from an older ordinary configure must be replaced
    # too; otherwise explicit `# ... is not set` lines defeat OTA defaults.
    get_filename_component(_ordinary_sdkconfig
        "${CMAKE_CURRENT_SOURCE_DIR}/config/sdkconfig" ABSOLUTE)
    get_filename_component(_active_sdkconfig "${_sdkconfig}" ABSOLUTE)
    if(NOT DEFINED SDKCONFIG OR "${SDKCONFIG}" STREQUAL "" OR
       "${_active_sdkconfig}" STREQUAL "${_ordinary_sdkconfig}")
        set(SDKCONFIG "${CMAKE_CURRENT_SOURCE_DIR}/config/sdkconfig.ota" CACHE FILEPATH
            "HardwareOne OTA sdkconfig" FORCE)
        set(_sdkconfig "${SDKCONFIG}")
    else()
        message(STATUS "Recovery OTA build uses isolated SDKCONFIG=${_active_sdkconfig}")
    endif()
endif()

set(_buildconfig "${CMAKE_CURRENT_SOURCE_DIR}/components/hardwareone/System_BuildConfig.h")
if(EXISTS "${_buildconfig}")
    file(READ "${_buildconfig}" _bc_contents)
    if(HW1_BOARD_FEATURE_FILE)
        file(READ "${HW1_BOARD_FEATURE_FILE}" _board_bc_contents)
        set(_bc_contents "${_board_bc_contents}\n${_bc_contents}")
    endif()
    if(HW1_DEPLOYMENT_ACTIVE)
        file(READ "${HW1_DEPLOYMENT_FEATURE_FILE}" _deployment_bc_contents)
        set(_bc_contents "${_deployment_bc_contents}\n${_bc_contents}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
            "${HW1_DEPLOYMENT_FEATURE_FILE}"
            "${HW1_DEPLOYMENT_CONTRACT_FILE}"
            "${HW1_DEPLOYMENT_PARTITION_FILE}")
    endif()
    if(HW1_FEATURE_CONFIG_FILE)
        file(READ "${HW1_FEATURE_CONFIG_FILE}" _feature_config_contents)
        set(_bc_contents "${_feature_config_contents}\n${_bc_contents}")
    endif()
    # Partition selection reads these two flags as text (first definition
    # wins). Refuse a first definition that is not a bare integer literal, as
    # the component's source selection does (components/hardwareone).
    foreach(_bc_flag IN ITEMS HW1_SR_MODELS_IN_FILESYSTEM ENABLE_ESP_SR)
        string(REGEX MATCH "#define[ \t]+${_bc_flag}[ \t][^\n]*" _bc_definition "${_bc_contents}")
        if(_bc_definition AND NOT _bc_definition MATCHES
           "^#define[ \t]+${_bc_flag}[ \t]+[0-9]+[ \t\r]*(//.*|/\\*.*)?$")
            message(FATAL_ERROR
                "${_bc_flag} must be defined as a bare integer literal, found: ${_bc_definition}\n"
                "CMake selects the partition table from this flag's text; see System_BuildConfig.h.")
        endif()
    endforeach()
    string(REGEX MATCH "#define[ \t]+HW1_SR_MODELS_IN_FILESYSTEM[ \t]+([0-9]+)"
           _model_location_match "${_bc_contents}")
    set(_sr_models_in_filesystem "${CMAKE_MATCH_1}")
    string(REGEX MATCH "#define[ \t]+ENABLE_ESP_SR[ \t]+([0-9]+)" _match "${_bc_contents}")
    set(_espsr_val "${CMAKE_MATCH_1}")
    # File-backed models share LittleFS/SD and need no dedicated model region.
    # Keeping the no_sr layout preserves existing user data during SR upgrades.
    if(_espsr_val STREQUAL "1" AND NOT _sr_models_in_filesystem STREQUAL "1")
        set(_sr_flag "sr")
    else()
        set(_sr_flag "no_sr")
    endif()
    if(HW1_DEPLOYMENT_ACTIVE)
        set(_partitions_src "${HW1_DEPLOYMENT_PARTITION_FILE}")
    elseif(_ota_layout)
        # A board-only recovery layout has no model partition: the recovery
        # updater and the release tools take the no_sr table for these boards,
        # so an SR table here would not be the one the updater is built for.
        if(_sr_flag STREQUAL "sr")
            message(FATAL_ERROR
                "HW_OTA_LAYOUT=1 on HW_BOARD=${_hw_board} is a board-only recovery "
                "layout, which has no ESP-SR model partition, but this build sets "
                "ENABLE_ESP_SR 1 (System_BuildConfig.h or the saved configuration) "
                "and would take a partition table the recovery updater is not "
                "built for. Set ENABLE_ESP_SR 0 for this build, build it without "
                "HW_OTA_LAYOUT, or use a deployment (HW_DEPLOYMENT), whose "
                "contract names its own partition table.")
        endif()
        set(_partitions_src
            "${CMAKE_CURRENT_SOURCE_DIR}/partitions/partitions_ota_${_sr_flag}_${_flash_size}.csv")
    else()
        set(_partitions_src
            "${CMAKE_CURRENT_SOURCE_DIR}/partitions/partitions_${_sr_flag}_${_flash_size}.csv")
        # A board may carry its own ordinary layout when the shared one does
        # not fit it: partitions_<sr>_<flash>_<board>.csv. The P4X-EYE image
        # outgrew the shared 16 MB factory partition, and growing that table
        # would reformat every FeatherS3 in the field.
        set(_board_partitions_src
            "${CMAKE_CURRENT_SOURCE_DIR}/partitions/partitions_${_sr_flag}_${_flash_size}_${_hw_board}.csv")
        if(_hw_board AND EXISTS "${_board_partitions_src}")
            set(_partitions_src "${_board_partitions_src}")
        endif()
    endif()
    if(NOT EXISTS "${_partitions_src}")
        message(FATAL_ERROR
            "Expected partition file ${_partitions_src} does not exist. "
            "Add it (and any sibling _8mb / _16mb file you may have missed).")
    endif()
    message(STATUS "ENABLE_ESP_SR=${_espsr_val}, flash=${_flash_size} → ${_partitions_src}")

    # Point IDF directly at this build's authoritative checked-in table.  The
    # old design copied every selected layout into one source-root
    # `partitions.csv`; configuring another board could then change the inputs
    # of an already-configured build, and parallel builds raced each other.
    # Keep the saved value relative to the project so sdkconfig remains
    # portable, while IDF resolves it to an absolute dependency internally.
    file(RELATIVE_PATH _partitions_config_value
        "${CMAKE_CURRENT_SOURCE_DIR}" "${_partitions_src}")
    string(REPLACE "\\" "/" _partitions_config_value
        "${_partitions_config_value}")
    set(_partition_defaults
        "${CMAKE_BINARY_DIR}/hw1_partitions.defaults")
    file(WRITE "${_partition_defaults}"
        "CONFIG_PARTITION_TABLE_CUSTOM=y\n"
        "CONFIG_PARTITION_TABLE_CUSTOM_FILENAME=\"${_partitions_config_value}\"\n"
        "CONFIG_PARTITION_TABLE_FILENAME=\"${_partitions_config_value}\"\n")
endif()

# --- 4. SDKCONFIG_DEFAULTS layering + sdkconfig auto-recovery ---
# Defaults live in config/. IDF derives the chip-family file by appending
# .<target> to EACH entry of SDKCONFIG_DEFAULTS (esp-idf kconfig.cmake:175),
# not by a fixed project-root lookup, so config/sdkconfig.defaults.<target>
# is picked up automatically by moving its parent.
# Runs whenever a board file was selected in step 2 (any target).
if(_board_file)
    set(SDKCONFIG_DEFAULTS
        "${CMAKE_CURRENT_SOURCE_DIR}/config/sdkconfig.defaults"
        "${_board_file}")
    list(APPEND SDKCONFIG_DEFAULTS "${_partition_defaults}")

    # Defaults do not override a value already saved in sdkconfig.  Clear only
    # stale partition paths so the build-local selection above is authoritative
    # after switching a board/profile or upgrading an older build directory.
    # Matching values are left untouched, avoiding needless reconfiguration.
    if(EXISTS "${_sdkconfig}")
        file(STRINGS "${_sdkconfig}" _partition_configured_lines
            REGEX "^CONFIG_PARTITION_TABLE_(CUSTOM_FILENAME|FILENAME)=")
        set(_partition_expected_custom
            "CONFIG_PARTITION_TABLE_CUSTOM_FILENAME=\"${_partitions_config_value}\"")
        set(_partition_expected_filename
            "CONFIG_PARTITION_TABLE_FILENAME=\"${_partitions_config_value}\"")
        list(FIND _partition_configured_lines
            "${_partition_expected_custom}" _partition_custom_index)
        list(FIND _partition_configured_lines
            "${_partition_expected_filename}" _partition_filename_index)
        if(_partition_custom_index EQUAL -1 OR
           _partition_filename_index EQUAL -1)
            file(READ "${_sdkconfig}" _partition_sdk_contents)
            foreach(_partition_key IN ITEMS
                    CONFIG_PARTITION_TABLE_CUSTOM_FILENAME
                    CONFIG_PARTITION_TABLE_FILENAME)
                string(REGEX REPLACE
                    "(^|\n)${_partition_key}=[^\n]*"
                    "\\1" _partition_sdk_contents "${_partition_sdk_contents}")
                string(REGEX REPLACE
                    "(^|\n)# ${_partition_key} is not set"
                    "\\1" _partition_sdk_contents "${_partition_sdk_contents}")
            endforeach()
            file(WRITE "${_sdkconfig}" "${_partition_sdk_contents}")
            message(STATUS
                "Cleared stale partition-table path; selected ${_partitions_config_value}")
        endif()
    endif()
    if(_ota_layout)
        list(APPEND SDKCONFIG_DEFAULTS
            "${CMAKE_CURRENT_SOURCE_DIR}/config/sdkconfig.ota.defaults")

        # Chip deltas that apply ONLY to the OTA layout. These must not live in
        # boards/<board>.defaults: CONFIG_ESP32_REV_MIN_3 bakes a minimum chip
        # revision into the bootloader, and a board file is shared with the
        # ordinary build, which has no reason to refuse older silicon. The
        # overlay is optional -- the S3 boards need no such delta.
        set(_board_ota_file
            "${CMAKE_CURRENT_SOURCE_DIR}/boards/${_hw_board}.ota.defaults")
        if(EXISTS "${_board_ota_file}")
            list(APPEND SDKCONFIG_DEFAULTS "${_board_ota_file}")
            set_property(DIRECTORY APPEND PROPERTY
                CMAKE_CONFIGURE_DEPENDS "${_board_ota_file}")
        endif()
    endif()

    # Optional SDK policy follows hardware/layout: shared preset, board preset,
    # then a named selection or deployment contract. The updater is a separate
    # project and retains its own configuration.
    list(APPEND SDKCONFIG_DEFAULTS ${_sdk_policy_files})

    if(_ota_layout)

        # Keep workstation-specific key paths out of tracked configuration.
        # A conventional ignored local filename is supported for convenience;
        # HW1_OTA_SIGNING_KEY is preferable when the key lives in backed-up
        # secret storage.  OTA builds fail at configure time if neither exists.
        if(DEFINED ENV{HW1_OTA_SIGNING_KEY} AND
           NOT "$ENV{HW1_OTA_SIGNING_KEY}" STREQUAL "")
            get_filename_component(_ota_signing_key
                "$ENV{HW1_OTA_SIGNING_KEY}" ABSOLUTE)
        else()
            set(_ota_signing_key
                "${CMAKE_CURRENT_SOURCE_DIR}/ota_signing_key.pem")
        endif()
        if(NOT EXISTS "${_ota_signing_key}")
            message(FATAL_ERROR
                "Recovery OTA builds require an RSA-3072 signing key. Set "
                "HW1_OTA_SIGNING_KEY or create the ignored local file "
                "ota_signing_key.pem; never commit the private key. Missing: "
                "${_ota_signing_key}")
        endif()

        find_program(_ota_openssl openssl)
        if(NOT _ota_openssl)
            message(FATAL_ERROR "openssl is required for recovery OTA builds")
        endif()
        execute_process(
            COMMAND "${_ota_openssl}" pkey -in "${_ota_signing_key}" -text -noout
            RESULT_VARIABLE _ota_key_check_result
            OUTPUT_VARIABLE _ota_key_description
            ERROR_VARIABLE _ota_key_check_error)
        if(NOT _ota_key_check_result EQUAL 0 OR
           NOT _ota_key_description MATCHES "3072 bit")
            message(FATAL_ERROR
                "HW1_OTA_SIGNING_KEY must be a readable RSA-3072 private key: "
                "${_ota_key_check_error}")
        endif()

        # Generate the public half and the trusted-key table before project()
        # discovers components: the protocol component compiles the table
        # (HW1_OTA_TRUSTED_KEYS_SOURCE) from its own directory scope. The .pem
        # stays in the build directory for the pair audit and release bundles.
        set(_ota_public_key_file
            "${CMAKE_BINARY_DIR}/hw1_ota_public_key.pem")
        execute_process(
            COMMAND "${_ota_openssl}" pkey -in "${_ota_signing_key}" -pubout
                    -out "${_ota_public_key_file}"
            RESULT_VARIABLE _ota_public_key_result
            ERROR_VARIABLE _ota_public_key_error)
        if(NOT _ota_public_key_result EQUAL 0)
            message(FATAL_ERROR
                "Could not derive the OTA public key: ${_ota_public_key_error}")
        endif()
        include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/HW1OtaTrustedKeys.cmake")
        hw1_ota_write_trusted_keys("${_ota_public_key_file}" "${_ota_openssl}"
            "${CMAKE_BINARY_DIR}" HW1_OTA_TRUSTED_KEYS_SOURCE)

        # Defaults do not override an existing sdkconfig value. Remove only a
        # stale signing-key line so the current, explicitly supplied key cannot
        # diverge from the public key embedded below.
        if(EXISTS "${_sdkconfig}")
            file(READ "${_sdkconfig}" _ota_sdk_contents)
            file(STRINGS "${_sdkconfig}" _ota_configured_key_lines
                REGEX "^CONFIG_SECURE_BOOT_SIGNING_KEY=")
            set(_ota_expected_key_line
                "CONFIG_SECURE_BOOT_SIGNING_KEY=\"${_ota_signing_key}\"")
            list(FIND _ota_configured_key_lines "${_ota_expected_key_line}"
                _ota_expected_key_index)
            if(_ota_expected_key_index EQUAL -1)
                string(REGEX REPLACE
                    "(^|\n)CONFIG_SECURE_BOOT_SIGNING_KEY=\"[^\"]*\""
                    "\\1" _ota_sdk_contents "${_ota_sdk_contents}")
                string(REGEX REPLACE
                    "(^|\n)# CONFIG_SECURE_BOOT_SIGNING_KEY is not set"
                    "\\1" _ota_sdk_contents "${_ota_sdk_contents}")
                file(WRITE "${_sdkconfig}" "${_ota_sdk_contents}")
                message(STATUS
                    "Cleared stale OTA signing-key setting so the explicit key reapplies")
            endif()
        endif()
        set(_ota_key_defaults
            "${CMAKE_BINARY_DIR}/hw1_ota_signing_key.defaults")
        file(WRITE "${_ota_key_defaults}"
            "CONFIG_SECURE_BOOT_SIGNING_KEY=\"${_ota_signing_key}\"\n")
        list(APPEND SDKCONFIG_DEFAULTS "${_ota_key_defaults}")
    endif()

    # After the board file, so its 0x8000 table and FE/NVS =n pins give way.
    set(_encrypted_target_defaults "${HW1_ENCRYPTED_DEFAULTS}.${_inferred_target}")
    if(HW1_ENCRYPTED)
        list(APPEND SDKCONFIG_DEFAULTS "${HW1_ENCRYPTED_DEFAULTS}")
        # IDF layers the .<target> delta itself; list it only as an input.
        if(EXISTS "${_encrypted_target_defaults}")
            set_property(DIRECTORY APPEND PROPERTY
                CMAKE_CONFIGURE_DEPENDS "${_encrypted_target_defaults}")
        endif()
    endif()

    # The watchdog soak overlay goes last so it wins over the OTA layout's
    # 5 s panic and over any preset.
    if(HW1_WDT_SOAK)
        list(APPEND SDKCONFIG_DEFAULTS "${HW1_WDT_SOAK_DEFAULTS}")
    endif()

    # Same dependency gap for the defaults files themselves. IDF registers the
    # SAVED sdkconfig as a configure dependency (tools/cmake/kconfig.cmake) but
    # never the SDKCONFIG_DEFAULTS inputs, so editing sdkconfig.defaults or the
    # chip-family sdkconfig.defaults.<target> is inert until something else
    # forces a reconfigure. CMAKE_CONFIGURE_DEPENDS only works for files that
    # exist at CMake runtime, hence the EXISTS guard.
    foreach(_defaults_file IN LISTS SDKCONFIG_DEFAULTS)
        if(EXISTS "${_defaults_file}")
            set_property(DIRECTORY APPEND PROPERTY
                CMAKE_CONFIGURE_DEPENDS "${_defaults_file}")
        endif()
    endforeach()
    set(_family_defaults
        "${CMAKE_CURRENT_SOURCE_DIR}/config/sdkconfig.defaults.${_inferred_target}")
    if(EXISTS "${_family_defaults}")
        set_property(DIRECTORY APPEND PROPERTY
            CMAKE_CONFIGURE_DEPENDS "${_family_defaults}")
    endif()

    # Defaults affect unset keys only. Reconcile the merged selection so a
    # saved SDK choice wins over its preset, and deleting that choice restores
    # the inherited preset. Unrelated menuconfig tuning remains untouched.
    if((DEFINED ENV{HW_BOARD} AND NOT "$ENV{HW_BOARD}" STREQUAL "") OR
       HW1_FEATURE_CONFIG_FILE OR HW1_DEPLOYMENT_ACTIVE)
        set(_sdk_reconcile_files "${_board_file}")
        if(_ota_layout AND EXISTS "${_board_ota_file}")
            list(APPEND _sdk_reconcile_files "${_board_ota_file}")
        endif()
        list(APPEND _sdk_reconcile_files ${_sdk_policy_files})
        if(HW1_ENCRYPTED)
            list(APPEND _sdk_reconcile_files "${HW1_ENCRYPTED_DEFAULTS}")
            if(EXISTS "${_encrypted_target_defaults}")
                list(APPEND _sdk_reconcile_files "${_encrypted_target_defaults}")
            endif()
        endif()
        if(HW1_WDT_SOAK)
            list(APPEND _sdk_reconcile_files "${HW1_WDT_SOAK_DEFAULTS}")
        endif()
        hw1_reconcile_sdkconfig("${_sdkconfig}" ${_sdk_reconcile_files})
    endif()
endif()

if(HW1_DEPLOYMENT_ACTIVE)
    # Set this directory property before project(): ESP-IDF creates component
    # targets during project discovery, so a later add_compile_definitions()
    # would miss them. The hardwareone target receives the same definitions
    # explicitly below as a checked, load-bearing contract.
    add_compile_definitions(
        HW1_DEPLOYMENT_CONFIG_HEADER="${HW1_DEPLOYMENT_FEATURE_FILE}"
        HW1_DEPLOYMENT_ID="${HW1_DEPLOYMENT_ID}"
    )
endif()

if(HW1_BOARD_FEATURE_FILE)
    add_compile_definitions(HW1_BOARD_CONFIG_HEADER="${HW1_BOARD_FEATURE_FILE}")
endif()
if(HW1_FEATURE_CONFIG_FILE)
    add_compile_definitions(HW1_FEATURE_CONFIG_HEADER="${HW1_FEATURE_CONFIG_FILE}")
endif()

# Compile definitions for the vendored Arduino core. components/arduino is
# gitignored, so these tracked lines are the reviewable source of truth and
# survive a vendor resync. They must sit here, before project(): ESP-IDF
# creates every component target during project(), and a directory-level
# add_compile_definitions() placed after it never reaches those sources. The
# stack-size line below lived at the end of this file until 2026-11-03;
# compile_commands.json showed it absent from NetworkEvents.cpp in every
# build directory, and it only "worked" because the vendored default is 4096.
#
# NETWORK_EVENTS_MUTEX: NetworkEvents.{h,cpp} guard the callback vector with a
# std::mutex (held across the dispatch loop in _checkForEvent, taken by every
# onEvent/onSysEvent/removeEvent) only when this is defined and
# SOC_CPU_CORES_NUM > 1; single-core targets compile it out. Unlocked, the
# arduino_events task walks std::vector storage that another core may be
# reallocating (lazy Wi-Fi init registers wifiEventLogger from the boot
# connect task): Core 1 instruction access fault at address 0 inside
# arduino_events, Waveshare P4 boot #64, 2026-11-03. The macro changes the
# class layout, so it must be identical in every translation unit that
# includes NetworkEvents.h: directory scope, not one target. The mutex is
# NOT recursive (ESP-IDF's default pthread mutex type is NORMAL, so a relock
# blocks forever): no event callback may register or remove a callback or
# change the Wi-Fi mode (mode() registers/removes the STA/AP handlers).
# wifiCoexEvent and wifiEventLogger (System_WiFi.cpp) only touch atomics,
# spinlocked fields and a pending flag; Arduino's own dispatch-time handlers
# reconnect through esp_wifi_* calls that never take it.
#
# ARDUINO_NETWORK_EVENT_TASK_STACK_SIZE: arduino_events task stack, in BYTES
# (ESP-IDF xTaskCreate takes bytes, not words; NetworkEvents.cpp wraps its
# default in #ifndef). History: a local cut to 2560 believed the unit was
# words ("2560 words = 10 KB"), the 4x footgun, leaving 2.5 KB, which the
# disconnect-while-connected handler chain (wifiEventLogger -> logSystemEvent
# -> systemEventPost) overflowed on every wifi teardown (panic observed
# 2026-07-20). 4096 restores the upstream size.
add_compile_definitions(
    NETWORK_EVENTS_MUTEX
    ARDUINO_NETWORK_EVENT_TASK_STACK_SIZE=4096
)

# ESP32-P4 builds replace two ESP-IDF 5.5.5 components with verified patched
# copies (never edits to the shared SDK): `bt` carries the upstream TinyCrypt
# ECC fix that BLE Secure Connections needs on P4 (esp-idf#19002) and local
# fixes (see idf-bt-manifest.json): GAP's callbacks running after GAP_Deinit()
# during host teardown (tools/p4/patches/idf-bt-gap-deinit.patch), a failed LE
# connection complete releasing the live link that holds its meaningless
# handle (idf-bt-failed-conn-handle.patch), and HCI_Disconnect for a forgotten
# handle that keeps sending ACL data (idf-bt-unknown-handle-acl.patch); and
# `esp_driver_jpeg` fixes allocation/interrupt unwind and marks the hardware
# JPEG decoder as qualified. The managed espressif/esp-dl 3.3.12 is replaced
# the same way (tools/p4/patches/esp-dl-3.3.12-hw1.patch: P4 pointwise-conv tiles,
# cache-blocked dual-core depthwise convolution, conv args prepared in one
# pass before a model runs, ReLU-shaped int8 LUTs run as a vector max, and an
# allocator hook for model metadata, which the local STT runtime points at
# PSRAM);
# components/hardwareone/idf_component.yml names it as the dependency's
# override_path, so ESP-SR's edge to esp-dl uses it too. A plain
# EXTRA_COMPONENT_DIRS entry is not enough there: the component manager treats
# the first local component with a manifest as the project's main component
# and would ignore this one. ESP-Hosted 2.12.13 uses the same override mechanism
# for its common Wi-Fi TX pool's DMA-aligned block stride. Its allocation base
# was aligned, but 1600-byte strides failed SDIO with a 128-byte cache line.
# tools/p4/prepare_sdk.sh stages these components, ignored by git.
if(_inferred_target STREQUAL "esp32p4")
    set(_hw1_p4_sdk_dir "${CMAKE_CURRENT_SOURCE_DIR}/.sdk-overrides/esp32p4")
    foreach(_hw1_p4_component IN ITEMS bt esp_driver_jpeg espressif__esp-dl espressif__esp_hosted)
        if(NOT EXISTS "${_hw1_p4_sdk_dir}/${_hw1_p4_component}/CMakeLists.txt")
            message(FATAL_ERROR
                "ESP32-P4 builds need the patched component "
                "'${_hw1_p4_component}' in ${_hw1_p4_sdk_dir}. With ESP-IDF 5.5.5 "
                "exported, run:\n    tools/p4/prepare_sdk.sh")
        endif()
        list(APPEND EXTRA_COMPONENT_DIRS "${_hw1_p4_sdk_dir}/${_hw1_p4_component}")
    endforeach()
    # A staged `bt` copy is only verified, never refreshed, so a copy made
    # before a Bluetooth patch changed would otherwise build without it. Check
    # every patched file against its pin in idf-bt-manifest.json (the full
    # check is `tools/p4/prepare_idf_bt.py --check`), and re-check whenever the
    # manifest or a pinned file changes.
    set(_hw1_bt_manifest "${CMAKE_CURRENT_SOURCE_DIR}/tools/p4/patches/idf-bt-manifest.json")
    file(READ "${_hw1_bt_manifest}" _hw1_bt_manifest_json)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_hw1_bt_manifest}")
    string(JSON _hw1_bt_pins LENGTH "${_hw1_bt_manifest_json}" patched_files)
    math(EXPR _hw1_bt_last "${_hw1_bt_pins} - 1")
    foreach(_hw1_bt_index RANGE 0 ${_hw1_bt_last})
        string(JSON _hw1_bt_file MEMBER "${_hw1_bt_manifest_json}" patched_files ${_hw1_bt_index})
        string(JSON _hw1_bt_pin GET "${_hw1_bt_manifest_json}" patched_files "${_hw1_bt_file}")
        set(_hw1_bt_path "${_hw1_p4_sdk_dir}/bt/${_hw1_bt_file}")
        set(_hw1_bt_sha "missing")
        if(EXISTS "${_hw1_bt_path}")
            file(SHA256 "${_hw1_bt_path}" _hw1_bt_sha)
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_hw1_bt_path}")
        endif()
        if(NOT _hw1_bt_sha STREQUAL _hw1_bt_pin)
            message(FATAL_ERROR
                "Stale ${_hw1_p4_sdk_dir}/bt: ${_hw1_bt_file} does not match its pin "
                "in tools/p4/patches/idf-bt-manifest.json (a Bluetooth patch changed). Move "
                "that bt folder aside and, with ESP-IDF 5.5.5 exported, run:\n"
                "    tools/p4/prepare_sdk.sh")
        endif()
    endforeach()
    message(STATUS "ESP32-P4 SDK overrides: ${_hw1_p4_sdk_dir}/{bt,esp_driver_jpeg,espressif__esp-dl,espressif__esp_hosted}")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Component CMake files (including IDF's script-mode requirement expansion,
# which does not see these variables) read the profile from build properties.
idf_build_set_property(HW1_BOARD_FEATURE_FILE "${HW1_BOARD_FEATURE_FILE}")
idf_build_set_property(HW1_FEATURE_CONFIG_FILE "${HW1_FEATURE_CONFIG_FILE}")

# The component-manager lock embeds its target.  Keep classic ESP32 resolution
# out of the tracked ESP32-S3 lock so switching between Headless Feather and
# the ordinary S3 boards neither dirties the tree nor re-solves dependencies.
if(IDF_TARGET STREQUAL "esp32s3")
    set(_hw1_dependencies_lock
        "${CMAKE_CURRENT_SOURCE_DIR}/dependencies.lock")
elseif(IDF_TARGET STREQUAL "esp32p4")
    # The ESP-DL override is a local component, which the component manager
    # records in the lock by its absolute path (it has no relative form). P4
    # builds therefore solve against a copy in the build directory, seeded from
    # the tracked dependencies.lock.esp32p4 and re-seeded whenever that file
    # changes, so a P4 build never writes a machine path into the tree. The
    # tracked file keeps the registry versions the solve starts from (its
    # espressif/esp-dl entry is the 3.3.12 package the override is staged
    # from); a P4 dependency change is made there.
    set(_hw1_tracked_lock "${CMAKE_CURRENT_SOURCE_DIR}/dependencies.lock.esp32p4")
    set(_hw1_dependencies_lock "${CMAKE_BINARY_DIR}/dependencies.lock.esp32p4")
    set(_hw1_lock_seed "${CMAKE_BINARY_DIR}/dependencies.lock.esp32p4.seed")
    file(SHA256 "${_hw1_tracked_lock}" _hw1_tracked_lock_sha)
    set(_hw1_seeded_sha "")
    if(EXISTS "${_hw1_lock_seed}")
        file(READ "${_hw1_lock_seed}" _hw1_seeded_sha)
    endif()
    if(NOT EXISTS "${_hw1_dependencies_lock}" OR NOT _hw1_seeded_sha STREQUAL _hw1_tracked_lock_sha)
        configure_file("${_hw1_tracked_lock}" "${_hw1_dependencies_lock}" COPYONLY)
        file(WRITE "${_hw1_lock_seed}" "${_hw1_tracked_lock_sha}")
    endif()
    # configure_file lists the tracked lock as an input only in a configure
    # that re-seeds, and the stamp follows the copy, so list it here too: a pull
    # that changes only the P4 pins must re-seed and resync on the next build.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_hw1_tracked_lock}")
else()
    set(_hw1_dependencies_lock
        "${CMAKE_CURRENT_SOURCE_DIR}/dependencies.lock.${IDF_TARGET}")
endif()
idf_build_set_property(DEPENDENCIES_LOCK "${_hw1_dependencies_lock}")
# Every build directory shares managed_components/, synced to this lock inside
# project(). Record the lock around the sync so the build directories of other
# targets reconfigure (and resync) on their next build, and list the stamp as a
# configure dependency so this one does after theirs.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/HW1ManagedComponents.cmake")
set(_hw1_managed_components_stamp
    "${CMAKE_CURRENT_SOURCE_DIR}/.hw1-build/managed_components.stamp")
hw1_managed_components_stamp("${_hw1_dependencies_lock}"
    "${_hw1_managed_components_stamp}" PRE_SYNC)

if(_ota_layout)
    set(PROJECT_VER "1.1.0+${_ota_version_suffix}")
else()
    set(PROJECT_VER "1.1.0")
endif()
project(hardwareone-idf)
hw1_managed_components_stamp("${_hw1_dependencies_lock}"
    "${_hw1_managed_components_stamp}" POST_SYNC)

# ESP-IDF creates component targets while project() runs. Directory-level
# add_compile_definitions() calls made below therefore do not retroactively
# reach first-party component sources. Bind load-bearing layout definitions to
# the component target itself; otherwise System_OTA.cpp silently takes its
# HW1_OTA_LAYOUT=0 fallback even though the OTA partition/build gates are active.
idf_component_get_property(_hw1_app_component hardwareone COMPONENT_LIB)
if(NOT TARGET ${_hw1_app_component})
    message(FATAL_ERROR
        "Could not resolve the hardwareone component target for OTA definitions")
endif()
if(HW1_BOARD_FEATURE_FILE)
    target_compile_definitions(${_hw1_app_component} PRIVATE
        HW1_BOARD_CONFIG_HEADER="${HW1_BOARD_FEATURE_FILE}")
endif()

# lwIP's SNTP client takes any 48-byte reply that reaches its port by default
# (SNTP_CHECK_RESPONSE 0), so anyone on the LAN can set the clock. 2: only a
# reply from the server asked, carrying the originate timestamp of the last
# request. sntp_opts.h defines it only when it is not already defined.
idf_component_get_property(_hw1_lwip_component lwip COMPONENT_LIB)
target_compile_definitions(${_hw1_lwip_component} PRIVATE SNTP_CHECK_RESPONSE=2)
if(HW1_FEATURE_CONFIG_FILE)
    target_compile_definitions(${_hw1_app_component} PRIVATE
        HW1_FEATURE_CONFIG_HEADER="${HW1_FEATURE_CONFIG_FILE}")
endif()
if(HW1_WDT_SOAK)
    # A stale sdkconfig must not give a soak app with a print-only watchdog.
    hw1_wdt_soak_check_resolved("${HW1_WDT_SOAK_DEFAULTS}"
        "${CONFIG_ESP_TASK_WDT_PANIC}" "${CONFIG_ESP_TASK_WDT_TIMEOUT_S}")
    # main/ subscribes and feeds the loop; hardwareone feeds inside long waits.
    idf_component_get_property(_hw1_main_component main COMPONENT_LIB)
    target_compile_definitions(${_hw1_app_component} PRIVATE HW1_WDT_SOAK=1)
    target_compile_definitions(${_hw1_main_component} PRIVATE HW1_WDT_SOAK=1)
endif()

# Flash encryption only ever comes from the opt-in overlay, feathers3_fe, or a
# deployment that declares it: a value left by menuconfig or -D would otherwise
# give an image whose first boot burns eFuses on a board nobody meant to encrypt.
if(HW1_ENCRYPTED)
    hw1_encrypted_check_resolved("${_partitions_src}")
    message(WARNING
        "Flash + NVS encryption build: the first boot on a never-encrypted chip "
        "BURNS EFUSES AND ENCRYPTS THE FLASH IRREVERSIBLY. Reflash it later with "
        "encrypted-flash / encrypted-app-flash only.")
elseif(CONFIG_SECURE_FLASH_ENC_ENABLED AND
       NOT _hw_board STREQUAL "feathers3_fe" AND
       NOT HW1_DEPLOYMENT_FLASH_ENCRYPTION STREQUAL "1")
    message(FATAL_ERROR
        "CONFIG_SECURE_FLASH_ENC_ENABLED is on in ${_sdkconfig} without the opt-in. "
        "Use tools/build_board.sh ${_hw_board} --encrypted (its own build directory) "
        "or turn it off in menuconfig.")
endif()
# Owner decision for ARTEX #35: a warning, not an error, on every plain build.
if(NOT CONFIG_SECURE_FLASH_ENC_ENABLED OR NOT CONFIG_NVS_ENCRYPTION)
    # --encrypted is refused on these (cmake/HW1Encrypted.cmake), so do not suggest it.
    if(_ota_layout OR HW1_DEPLOYMENT_ACTIVE)
        string(CONCAT _encryption_hint "there is no encrypted variant for this layout "
            "(the encrypted recovery-OTA FeatherS3 is HW_BOARD=feathers3_fe)")
    elseif(CONFIG_IDF_TARGET STREQUAL "esp32s3" OR CONFIG_IDF_TARGET STREQUAL "esp32")
        set(_encryption_hint "opt in with tools/build_board.sh <board> --encrypted (docs/BOARD_SWITCHING.md)")
    else()
        set(_encryption_hint "no encrypted build option for ${CONFIG_IDF_TARGET} yet")
    endif()
    message(WARNING
        "Flash/NVS encryption is off: stored credentials can be read from this "
        "board's flash; ${_encryption_hint}. See SECURITY.md.")
endif()

if(HW1_DEPLOYMENT_ACTIVE)
    target_compile_definitions(${_hw1_app_component} PRIVATE
        HW1_DEPLOYMENT_CONFIG_HEADER="${HW1_DEPLOYMENT_FEATURE_FILE}"
        HW1_DEPLOYMENT_ID="${HW1_DEPLOYMENT_ID}"
    )
    get_target_property(_hw1_deployment_definitions
        ${_hw1_app_component} COMPILE_DEFINITIONS)
    list(FIND _hw1_deployment_definitions
        "HW1_DEPLOYMENT_CONFIG_HEADER=\"${HW1_DEPLOYMENT_FEATURE_FILE}\""
        _hw1_deployment_header_index)
    if(_hw1_deployment_header_index EQUAL -1)
        message(FATAL_ERROR
            "Deployment feature header definition did not reach hardwareone target")
    endif()
    message(STATUS
        "HW_DEPLOYMENT=${_hw_deployment} feature=${HW1_DEPLOYMENT_FEATURE_FILE}")
endif()

# ---------------------------------------------------------------------------
# Blank LittleFS image + `littlefs-flash` — EVERY board, not just OTA layouts
# ---------------------------------------------------------------------------
# initFilesystem() calls LittleFS.begin(formatOnFail=false) deliberately:
# retained data and cryptographic material live on this partition, so a mount
# error must never become an automatic wipe (System_Filesystem.cpp). The
# consequence is that a freshly erased chip has no mountable filesystem and the
# firmware halts at "LittleFS mount FAILED — data partition preserved". Since no
# firmware carries the ability to format its own storage, the repair has to come
# from the host toolchain — and it is needed after every `erase-flash` on every
# board, not only during an OTA migration. This block used to live inside the
# `if(_ota_layout)` branch, which left plain (non-OTA) boards such as the XIAO
# with no supported way to make their filesystem mountable at all.
#
# The seed directory is created in the build tree rather than tracked, so no
# placeholder file ends up on the device's filesystem.
set(_hw1_blank_fs_dir "${CMAKE_BINARY_DIR}/littlefs_blank")
file(MAKE_DIRECTORY "${_hw1_blank_fs_dir}")
littlefs_create_partition_image(littlefs "${_hw1_blank_fs_dir}")

# Name the port before writing it.
#
# `idf.py -p <port> <custom-target>` accepts -p and then throws it away: a plain
# CMake custom target is routed through fallback_target() (core_ext.py), which
# calls run_target() with no environment, so esptool scans and takes whichever
# device answers first. One board, harmless. Two boards, it writes the wrong one
# and says nothing. The guard refuses only genuine ambiguity; ESPPORT always
# wins. Defined here (rather than inside the OTA branch, where it used to live)
# so the filesystem targets above can use it on every board.
function(hw1_require_flash_port _program_target)
    set(_guard "hw1-flash-port-${_program_target}")
    if(NOT TARGET ${_guard})
        idf_build_get_property(_guard_python PYTHON)
        add_custom_target(${_guard}
            COMMAND "${_guard_python}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/ota/require_flash_port.py"
                "${_program_target}"
            USES_TERMINAL
            VERBATIM)
    endif()
    add_dependencies(${_program_target} ${_guard})
endfunction()

# littlefs_create_partition_image() defines a plaintext `littlefs-flash`
# unconditionally. esptool_py_flash_target_image() decides encryption solely from
# CONFIG_SECURE_FLASH_ENCRYPTION_MODE_DEVELOPMENT — it never consults the
# partition CSV — so on feathers3_fe and --encrypted builds the plaintext
# target would write an unencrypted image into a partition the device reads
# through the flash encryption engine, i.e. silent corruption. Refuse it there.
# This gate is driven by flash encryption, not the layout, which is the other
# reason it belongs at this scope.
if(CONFIG_SECURE_FLASH_ENCRYPTION_MODE_DEVELOPMENT)
    add_custom_target(hw1-plaintext-littlefs-refused
        COMMAND ${CMAKE_COMMAND} -E echo
            "Refusing plaintext littlefs programming on a flash-encrypted build; use encrypted-littlefs-flash"
        COMMAND ${CMAKE_COMMAND} -E false
        USES_TERMINAL)
    add_dependencies(littlefs-flash hw1-plaintext-littlefs-refused)
    hw1_require_flash_port(encrypted-littlefs-flash)
endif()
hw1_require_flash_port(littlefs-flash)

if(_ota_layout)
    # These are load-bearing OTA safety settings, not best-effort defaults.
    # Assert them during configure so a custom sdkconfig cannot produce an
    # unsafe OTA binary and rely on a later flash-time audit to notice.
    foreach(_ota_required_option IN ITEMS
            CONFIG_PARTITION_TABLE_CUSTOM
            CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
            CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT
            CONFIG_SECURE_SIGNED_APPS_RSA_SCHEME
            CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT
            CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES)
        if(NOT ${_ota_required_option})
            message(FATAL_ERROR
                "Recovery OTA requires ${_ota_required_option}=y. Use an "
                "isolated OTA sdkconfig/build directory and reconfigure.")
        endif()
    endforeach()
    foreach(_ota_forbidden_option IN ITEMS
            CONFIG_SECURE_BOOT
            CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK
            CONFIG_BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP
            CONFIG_BOOTLOADER_SKIP_VALIDATE_ON_POWER_ON
            CONFIG_BOOTLOADER_SKIP_VALIDATE_ALWAYS)
        if(${_ota_forbidden_option})
            message(FATAL_ERROR
                "Recovery OTA requires ${_ota_forbidden_option}=n.")
        endif()
    endforeach()
    string(TOUPPER "${_ota_expected_flash}" _ota_expected_flash_upper)
    if(NOT CONFIG_IDF_TARGET STREQUAL "${_ota_expected_target}" OR
       NOT CONFIG_ESPTOOLPY_FLASHSIZE STREQUAL "${_ota_expected_flash_upper}" OR
       NOT CONFIG_PARTITION_TABLE_OFFSET STREQUAL "0x9000")
        message(FATAL_ERROR
            "HW_BOARD=${_hw_board} recovery OTA requires target "
            "${_ota_expected_target}, ${_ota_expected_flash_upper} flash, and "
            "partition table offset 0x9000; the active sdkconfig has "
            "${CONFIG_IDF_TARGET} / ${CONFIG_ESPTOOLPY_FLASHSIZE} / "
            "${CONFIG_PARTITION_TABLE_OFFSET}.")
    endif()
    # Signed-app verification on the classic ESP32 is only available from
    # silicon revision 3 (SECURE_BOOT_V2_RSA_SUPPORTED in the IDF bootloader
    # Kconfig depends on ESP32_REV_MIN_FULL >= 300). Without this the RSA
    # scheme silently drops out of the choice group and the required-option
    # loop above fails with a confusing "set RSA scheme" message instead of
    # naming the real cause.
    if(CONFIG_IDF_TARGET STREQUAL "esp32" AND
       (NOT DEFINED CONFIG_ESP32_REV_MIN_FULL OR
        CONFIG_ESP32_REV_MIN_FULL LESS 300))
        message(FATAL_ERROR
            "Classic-ESP32 recovery OTA requires CONFIG_ESP32_REV_MIN_3=y "
            "(RSA-3072 signed apps need silicon revision 3+). Set it in "
            "boards/${_hw_board}.ota.defaults.")
    endif()
    if(_ota_expect_flash_encryption)
        if(NOT CONFIG_SECURE_FLASH_ENC_ENABLED OR
           NOT CONFIG_SECURE_FLASH_ENCRYPTION_MODE_DEVELOPMENT OR
           NOT CONFIG_SECURE_FLASH_ENCRYPTION_AES128 OR
           NOT CONFIG_NVS_ENCRYPTION OR
           NOT CONFIG_NVS_SEC_KEY_PROTECT_USING_FLASH_ENC)
            message(FATAL_ERROR
                "${_hw_board} recovery OTA requires Development-mode flash "
                "encryption and flash-encryption-protected NVS keys.")
        endif()
    elseif(CONFIG_SECURE_FLASH_ENC_ENABLED OR CONFIG_NVS_ENCRYPTION)
        message(FATAL_ERROR
            "Recovery OTA on ${_hw_board} must not inherit flash/NVS encryption.")
    endif()

    # HW1_OTA_VERSION_SUFFIX is as load-bearing as the board and layout ids.
    # System_OTA.cpp used to derive the required suffix from whether flash
    # encryption was on -- "+f3feo1" if yes, "+f3o1" if no -- which silently
    # assigned the plain-FeatherS3 suffix to every non-encrypted board. On
    # feather_esp32_v2 that meant the device would have demanded "+f3o1" while
    # its own build stamped "+fv2o1", and it would have rejected every
    # correctly-built image of itself. The suffix now comes from the same
    # registry row that produces PROJECT_VER, so the two cannot disagree.
    add_compile_definitions(
        HW1_OTA_LAYOUT=1
        HW1_OTA_BOARD_ID="${_hw_board}"
        HW1_OTA_LAYOUT_ID="${_ota_layout_id}"
        HW1_OTA_VERSION_SUFFIX="+${_ota_version_suffix}"
    )
    target_compile_definitions(${_hw1_app_component} PRIVATE
        HW1_OTA_LAYOUT=1
        HW1_OTA_BOARD_ID="${_hw_board}"
        HW1_OTA_LAYOUT_ID="${_ota_layout_id}"
        HW1_OTA_VERSION_SUFFIX="+${_ota_version_suffix}"
    )
    get_target_property(_hw1_app_compile_definitions
        ${_hw1_app_component} COMPILE_DEFINITIONS)
    foreach(_hw1_required_definition IN ITEMS
            "HW1_OTA_LAYOUT=1"
            "HW1_OTA_BOARD_ID=\"${_hw_board}\""
            "HW1_OTA_LAYOUT_ID=\"${_ota_layout_id}\""
            "HW1_OTA_VERSION_SUFFIX=\"+${_ota_version_suffix}\"")
        list(FIND _hw1_app_compile_definitions
            "${_hw1_required_definition}" _hw1_definition_index)
        if(_hw1_definition_index EQUAL -1)
            message(FATAL_ERROR
                "Recovery OTA definition did not reach hardwareone target: "
                "${_hw1_required_definition}")
        endif()
    endforeach()
    message(STATUS
        "Recovery OTA layout ENABLED: board=${_hw_board}, layout=${_ota_layout_id}. "
        "Stock ESP-IDF flash targets are disabled; use guarded HardwareOne targets.")

    # The protocol component compiled HW1_OTA_TRUSTED_KEYS_SOURCE during
    # project() discovery. The private key remains outside the source
    # tree/device image.

    # Stock IDF app-flash chooses the factory partition when one exists. Here
    # that would place a ~5 MiB main image in a 1.3 MiB recovery slot and write
    # across otadata into ota_0. Refuse every stock mutation target before it
    # opens a serial port; only the guarded targets below are valid.
    idf_build_get_property(_ota_build_dir BUILD_DIR)
    idf_component_get_property(_ota_flash_main_args esptool_py FLASH_ARGS)
    idf_component_get_property(_ota_flash_sub_args esptool_py FLASH_SUB_ARGS)

    # Port-guard note (hw1_require_flash_port is defined at file scope above,
    # so the filesystem targets can use it on non-OTA boards too):
    #
    # `idf.py -p <port> ota0-flash` accepts -p and then throws it away. The port
    # is a global click option (serial_ext.py) that the BUILT-IN flash actions
    # forward via run_target(..., {'ESPPORT': args.port}); every target below is
    # a plain CMake custom target, so idf.py routes it through fallback_target()
    # (core_ext.py), which calls run_target() with no environment. esptool then
    # scans and takes whichever device answers first. One board, harmless. Two
    # boards, it writes the wrong one and says nothing.
    #
    # The guard refuses only genuine ambiguity, so the single-board bench case
    # is unchanged apart from a line stating the port. ESPPORT always wins.
    # (The function itself now lives at file scope — see above.)
    add_custom_target(hw1-stock-flash-refused
        COMMAND ${CMAKE_COMMAND} -E echo
            "Refusing stock ESP-IDF flash/erase target for a recovery-OTA layout. Use migration-flash or ota0-flash. On feathers3_fe use the encrypted variants."
        COMMAND ${CMAKE_COMMAND} -E false
        USES_TERMINAL
        VERBATIM)
    foreach(_unsafe_ota_target IN ITEMS
            flash encrypted-flash app-flash encrypted-app-flash
            bootloader-flash encrypted-bootloader-flash
            partition-table-flash encrypted-partition-table-flash
            partition_table-flash otadata-flash encrypted-otadata-flash
            erase_flash erase-otadata erase_otadata dfu-flash)
        if(TARGET ${_unsafe_ota_target})
            add_dependencies(${_unsafe_ota_target} hw1-stock-flash-refused)
        endif()
    endforeach()

    # A direct ota_0 cable write is slot-safe but can still strand recovery if
    # the main and factory updater use different signing keys or layouts. Make
    # the same paired artifact audit mandatory for every safe flash target.
    set(_ota_updater_bin "")
    if(DEFINED ENV{HW1_UPDATER_BIN} AND
       NOT "$ENV{HW1_UPDATER_BIN}" STREQUAL "")
        get_filename_component(_ota_updater_bin
            "$ENV{HW1_UPDATER_BIN}" ABSOLUTE)
        if(NOT EXISTS "${_ota_updater_bin}")
            message(FATAL_ERROR
                "HW1_UPDATER_BIN does not exist: ${_ota_updater_bin}")
        endif()
        file(SIZE "${_ota_updater_bin}" _ota_updater_size)
        if(_ota_updater_size GREATER _ota_updater_max_bytes)
            message(FATAL_ERROR
                "Updater exceeds the ${_hw_board} release gate "
                "(${_ota_updater_max_bytes} bytes): ${_ota_updater_size} bytes")
        endif()
        get_filename_component(_ota_updater_build
            "${_ota_updater_bin}" DIRECTORY)
        idf_build_get_property(_ota_python PYTHON)
        set(_ota_pair_deployment_args "")
        if(HW1_DEPLOYMENT_ACTIVE)
            list(APPEND _ota_pair_deployment_args
                --deployment "${_hw_deployment}")
        endif()
        # The audit also reads partition_table/partition-table.bin and
        # ota_data_initial.bin from the main build. gen_project_binary makes
        # neither, so in a fresh build directory the first ota0-flash failed
        # with FileNotFoundError until a full build had run (readiness G-65).
        foreach(_ota_pair_input IN ITEMS partition_table_bin blank_ota_data)
            if(NOT TARGET ${_ota_pair_input})
                message(FATAL_ERROR
                    "Recovery OTA pair audit needs the ESP-IDF target "
                    "${_ota_pair_input}, which this configure did not define")
            endif()
        endforeach()
        add_custom_target(hw1-ota-pair-audit
            COMMAND "${_ota_python}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/ota/check_ota_builds.py"
                --board "${_hw_board}"
                ${_ota_pair_deployment_args}
                --main-build "${_ota_build_dir}"
                --updater-build "${_ota_updater_build}"
            DEPENDS
                gen_project_binary
                partition_table_bin
                blank_ota_data
                "${_ota_updater_bin}"
            USES_TERMINAL
            VERBATIM)
        set(_ota_pair_gate hw1-ota-pair-audit)
    else()
        add_custom_target(hw1-ota-updater-required
            COMMAND ${CMAKE_COMMAND} -E echo
                "Refusing OTA cable write without HW1_UPDATER_BIN=/absolute/path/to/matched/updater-build/hw1-updater.bin"
            COMMAND ${CMAKE_COMMAND} -E false
            USES_TERMINAL)
        set(_ota_pair_gate hw1-ota-updater-required)
    endif()

    # The HardwareOne application belongs in ota_0. This generated target also
    # handles Development-mode flash encryption and is paired-audit gated.
    esptool_py_flash_target(hw1-ota0-program
        "${_ota_flash_main_args}" "${_ota_flash_sub_args}")
    esptool_py_flash_to_partition(hw1-ota0-program "ota_0"
        "${_ota_build_dir}/${PROJECT_BIN}")
    add_dependencies(hw1-ota0-program gen_project_binary ${_ota_pair_gate})
    hw1_require_flash_port(hw1-ota0-program)
    if(CONFIG_SECURE_FLASH_ENCRYPTION_MODE_DEVELOPMENT)
        add_dependencies(encrypted-hw1-ota0-program
            gen_project_binary ${_ota_pair_gate})
        hw1_require_flash_port(encrypted-hw1-ota0-program)
        add_custom_target(encrypted-ota0-flash
            DEPENDS encrypted-hw1-ota0-program)
        add_custom_target(hw1-plaintext-ota0-refused
            COMMAND ${CMAKE_COMMAND} -E echo
                "Refusing plaintext ota_0 programming on feathers3_fe"
            COMMAND ${CMAKE_COMMAND} -E false
            USES_TERMINAL)
        add_dependencies(hw1-ota0-program hw1-plaintext-ota0-refused)
        add_custom_target(ota0-flash
            COMMAND ${CMAKE_COMMAND} -E echo
                "Use encrypted-ota0-flash for feathers3_fe"
            COMMAND ${CMAKE_COMMAND} -E false
            USES_TERMINAL)
    else()
        add_custom_target(ota0-flash DEPENDS hw1-ota0-program)
    endif()

    # The blank LittleFS image and its `littlefs-flash` / `encrypted-littlefs-flash`
    # targets are defined at file scope (see the top of this file) because every
    # board needs them after an erase, not only OTA migrations. The migration
    # target below consumes the same generated image via _ota_build_dir.
    #
    # That generated image is what lets NO firmware carry the ability to erase
    # its own storage: previously the relocated partition could only be made
    # mountable by a migration-only updater build shipping a destructive
    # `formatfs confirm` console command, replaced afterwards by a second build
    # and a second migration flash.

    # One-time layout installation is intentionally unavailable unless the
    # separately-built recovery image is named explicitly. This target writes
    # bootloader/table/factory/ota_0/otadata AND a blank littlefs: it is
    # first-time provisioning and it DOES destroy the filesystem. It still
    # preserves NVS. To replace only the recovery updater on a provisioned
    # device, use `factory-flash`, which touches nothing else.
    if(NOT "${_ota_updater_bin}" STREQUAL "")
        set(_ota_migration_deployment_args "")
        if(HW1_DEPLOYMENT_ACTIVE)
            list(APPEND _ota_migration_deployment_args
                --deployment "${_hw_deployment}")
        endif()
        add_custom_target(hw1-ota-migration-preflight
            COMMAND "${_ota_python}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tools/ota/confirm_migration.py"
                --board "${_hw_board}"
                ${_ota_migration_deployment_args}
            DEPENDS
                hw1-ota-pair-audit
                bootloader
                partition_table_bin
                blank_ota_data
            USES_TERMINAL
            VERBATIM)

        # Keep the low-level generated target private so the FE variant cannot
        # accidentally invoke its plaintext sibling by muscle memory.
        esptool_py_flash_target(hw1-layout-program
            "${_ota_flash_main_args}" "${_ota_flash_sub_args}")
        esptool_py_flash_target_image(hw1-layout-program bootloader
            "${CONFIG_BOOTLOADER_OFFSET_IN_FLASH}"
            "${_ota_build_dir}/bootloader/bootloader.bin")
        esptool_py_flash_target_image(hw1-layout-program partition-table
            "${CONFIG_PARTITION_TABLE_OFFSET}"
            "${_ota_build_dir}/partition_table/partition-table.bin")
        esptool_py_flash_to_partition(hw1-layout-program "factory"
            "${_ota_updater_bin}")
        esptool_py_flash_to_partition(hw1-layout-program "ota_0"
            "${_ota_build_dir}/${PROJECT_BIN}")
        esptool_py_flash_to_partition(hw1-layout-program "otadata"
            "${_ota_build_dir}/ota_data_initial.bin")
        esptool_py_flash_to_partition(hw1-layout-program "littlefs"
            "${_ota_build_dir}/littlefs.bin")
        add_dependencies(hw1-layout-program hw1-ota-migration-preflight
            littlefs_littlefs_bin)
        hw1_require_flash_port(hw1-layout-program)
        if(CONFIG_SECURE_FLASH_ENCRYPTION_MODE_DEVELOPMENT)
            add_dependencies(encrypted-hw1-layout-program
                hw1-ota-migration-preflight)
            hw1_require_flash_port(encrypted-hw1-layout-program)
            add_custom_target(hw1-plaintext-migration-refused
                COMMAND ${CMAKE_COMMAND} -E echo
                    "Refusing plaintext layout programming on feathers3_fe"
                COMMAND ${CMAKE_COMMAND} -E false
                USES_TERMINAL)
            add_dependencies(hw1-layout-program
                hw1-plaintext-migration-refused)
            add_custom_target(encrypted-migration-flash
                DEPENDS encrypted-hw1-layout-program)
            add_custom_target(migration-flash
                COMMAND ${CMAKE_COMMAND} -E echo
                    "Refusing plaintext migration for feathers3_fe; use encrypted-migration-flash"
                COMMAND ${CMAKE_COMMAND} -E false
                USES_TERMINAL)
        else()
            add_custom_target(migration-flash DEPENDS hw1-layout-program)
        endif()

        # Replace ONLY the recovery updater. Before this existed, updating the
        # factory slot meant re-running the whole migration, which is why the
        # procedure used to end by destroying and rebuilding the filesystem it
        # had just set up. Writes one partition; leaves ota_0, otadata, NVS and
        # littlefs untouched. Still behind the paired-build audit, so a
        # mismatched key or layout cannot reach the device.
        esptool_py_flash_target(hw1-factory-program
            "${_ota_flash_main_args}" "${_ota_flash_sub_args}")
        esptool_py_flash_to_partition(hw1-factory-program "factory"
            "${_ota_updater_bin}")
        add_dependencies(hw1-factory-program ${_ota_pair_gate})
        hw1_require_flash_port(hw1-factory-program)
        if(CONFIG_SECURE_FLASH_ENCRYPTION_MODE_DEVELOPMENT)
            add_dependencies(encrypted-hw1-factory-program ${_ota_pair_gate})
            hw1_require_flash_port(encrypted-hw1-factory-program)
            add_custom_target(encrypted-factory-flash
                DEPENDS encrypted-hw1-factory-program)
            add_custom_target(hw1-plaintext-factory-refused
                COMMAND ${CMAKE_COMMAND} -E echo
                    "Refusing plaintext factory programming on feathers3_fe"
                COMMAND ${CMAKE_COMMAND} -E false
                USES_TERMINAL)
            add_dependencies(hw1-factory-program
                hw1-plaintext-factory-refused)
            add_custom_target(factory-flash
                COMMAND ${CMAKE_COMMAND} -E echo
                    "Refusing plaintext factory flash for feathers3_fe; use encrypted-factory-flash"
                COMMAND ${CMAKE_COMMAND} -E false
                USES_TERMINAL)
        else()
            add_custom_target(factory-flash DEPENDS hw1-factory-program)
        endif()

        message(WARNING
            "One-time migration target enabled. It now writes a BLANK "
            "littlefs and destroys filesystem contents; back up first. Use "
            "'idf.py migration-flash' (unencrypted layouts) or "
            "'idf.py encrypted-migration-flash' (encrypted layouts). To replace "
            "only the recovery updater on a provisioned device use "
            "'idf.py factory-flash'.")
    endif()
else()
    add_compile_definitions(HW1_OTA_LAYOUT=0)
    target_compile_definitions(${_hw1_app_component} PRIVATE HW1_OTA_LAYOUT=0)
endif()

