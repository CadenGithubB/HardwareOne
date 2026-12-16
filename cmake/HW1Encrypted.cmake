# Opt-in flash + NVS encryption for ordinary board builds (ARTEX #35; owner
# decision: a build option plus warnings, nothing on by default). These guards
# do not need ESP-IDF except hw1_encrypted_check_resolved, which reads the
# resolved CONFIG_* values after project().

# Before project(), on every configure: refuse every combination the overlay
# was not made for. The first boot of an encrypted image burns eFuses, so the
# option must never reach a build directory, layout or chip by accident.
function(hw1_encrypted_check_build _binary_dir _sdkconfig _defaults _encrypted _target
         _board _ota_layout _deployment_active)
    # Kconfig values stick in a build directory's sdkconfig, so an encrypted
    # sdkconfig in an ordinary directory would make every later build of that
    # board burn eFuses, and the reverse would silently drop the encryption.
    # Same rule as the watchdog soak (a -wdt-soak suffix may follow).
    get_filename_component(_dir_name "${_binary_dir}" NAME)
    if(NOT _encrypted)
        if(_dir_name MATCHES "-encrypted(-wdt-soak)?$")
            message(FATAL_ERROR
                "${_binary_dir} is an encrypted build directory but HW1_ENCRYPTED is off. "
                "Use tools/build_board.sh <board> [--config <name>] --encrypted, or "
                "another directory for a plain build.")
        endif()
        return()
    endif()
    if(_deployment_active OR _ota_layout)
        # The recovery updater, its pair audit and the release contracts would
        # all need an encrypted variant too; feathers3_fe is the one board that
        # has one.
        message(FATAL_ERROR
            "HW1_ENCRYPTED applies to ordinary (non-OTA, non-deployment) board "
            "builds only. The encrypted recovery-OTA FeatherS3 is HW_BOARD=feathers3_fe.")
    endif()
    if(_board STREQUAL "feathers3_fe")
        message(FATAL_ERROR
            "feathers3_fe is already the flash-encrypted FeatherS3 build; "
            "build it without --encrypted.")
    endif()
    # ESP-IDF supports flash encryption on the P4 too, but its bootloader starts
    # at 0x2000, leaving 28 KB below the 0x9000 table that the shared partition
    # tables allow (nvs starts at 0xA000); the encrypting bootloader needs more.
    if(NOT _target STREQUAL "esp32s3" AND NOT _target STREQUAL "esp32")
        message(FATAL_ERROR
            "HW1_ENCRYPTED supports ESP32-S3 and classic ESP32 boards only, "
            "not '${_target}'.")
    endif()
    if(NOT _dir_name MATCHES "-encrypted(-wdt-soak)?$")
        message(FATAL_ERROR
            "HW1_ENCRYPTED needs its own build directory (name ending in "
            "-encrypted). Use tools/build_board.sh <board> [--config <name>] --encrypted.")
    endif()
    get_filename_component(_sdk_dir "${_sdkconfig}" DIRECTORY)
    get_filename_component(_sdk_dir "${_sdk_dir}" REALPATH)
    get_filename_component(_bin_dir "${_binary_dir}" REALPATH)
    if(NOT _sdk_dir STREQUAL _bin_dir)
        message(FATAL_ERROR
            "HW1_ENCRYPTED needs SDKCONFIG inside its build directory, not ${_sdkconfig}. "
            "Use tools/build_board.sh <board> [--config <name>] --encrypted.")
    endif()
    if(NOT EXISTS "${_defaults}")
        message(FATAL_ERROR "Missing flash-encryption overlay: ${_defaults}")
    endif()
endfunction()

# After project(): the overlay must have taken effect as a whole. A partial
# result (for example NVS keys protected by the S3's HMAC peripheral, which
# burns an eFuse key block, or the 0x8000 table under a bootloader that no
# longer fits below it) is refused rather than flashed.
function(hw1_encrypted_check_resolved _partitions_csv)
    foreach(_required IN ITEMS
            CONFIG_SECURE_FLASH_ENC_ENABLED
            CONFIG_SECURE_FLASH_ENCRYPTION_MODE_DEVELOPMENT
            CONFIG_NVS_ENCRYPTION
            CONFIG_NVS_SEC_KEY_PROTECT_USING_FLASH_ENC)
        if(NOT ${_required})
            message(FATAL_ERROR
                "Encrypted build resolved ${_required} off; run reconfigure in this "
                "-encrypted directory or start a fresh one.")
        endif()
    endforeach()
    if(CONFIG_IDF_TARGET STREQUAL "esp32s3" AND NOT CONFIG_SECURE_FLASH_ENCRYPTION_AES128)
        message(FATAL_ERROR "Encrypted ESP32-S3 build must use XTS-AES-128 (as feathers3_fe).")
    endif()
    if(CONFIG_SECURE_BOOT OR CONFIG_SECURE_FLASH_UART_BOOTLOADER_ALLOW_DEC OR
       NOT CONFIG_PARTITION_TABLE_OFFSET STREQUAL "0x9000")
        message(FATAL_ERROR
            "Encrypted build needs secure boot off, UART decryption off and the "
            "partition table at 0x9000; resolved SECURE_BOOT='${CONFIG_SECURE_BOOT}', "
            "ALLOW_DEC='${CONFIG_SECURE_FLASH_UART_BOOTLOADER_ALLOW_DEC}', "
            "offset='${CONFIG_PARTITION_TABLE_OFFSET}'.")
    endif()
    # NVS keys live in the nvs_keys partition, which flash encryption protects.
    file(STRINGS "${_partitions_csv}" _nvs_keys_lines
        REGEX "^[ \t]*[A-Za-z0-9_]+[ \t]*,[ \t]*data[ \t]*,[ \t]*nvs_keys[ \t]*,.*encrypted")
    if(NOT _nvs_keys_lines)
        message(FATAL_ERROR
            "Encrypted build needs an encrypted nvs_keys partition in ${_partitions_csv}.")
    endif()
endfunction()
