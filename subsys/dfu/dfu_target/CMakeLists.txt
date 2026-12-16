#
# Copyright (c) 2020 Nordic Semiconductor
#
# SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
#

zephyr_library()
zephyr_library_include_directories(include)

zephyr_library_sources(
  src/dfu_target.c
)

zephyr_library_sources_ifdef(CONFIG_DFU_TARGET_STREAM
  src/dfu_target_stream.c
)
zephyr_library_sources_ifdef(CONFIG_DFU_TARGET_MODEM_DELTA
  src/dfu_target_modem_delta.c
)
zephyr_library_sources_ifdef(CONFIG_DFU_TARGET_FULL_MODEM
  src/dfu_target_full_modem.c
)
zephyr_library_sources_ifdef(CONFIG_DFU_TARGET_MCUBOOT
  src/dfu_target_mcuboot.c
)
zephyr_library_sources_ifdef(CONFIG_DFU_TARGET_SMP
  src/dfu_target_smp.c
)
zephyr_library_sources_ifdef(CONFIG_DFU_TARGET_SMP_TRANSPORT_BT
  src/dfu_target_smp_bt.c
)
zephyr_library_sources_ifdef(CONFIG_DFU_TARGET_STREAM_FLATTEN
  src/dfu_stream_flatten.c
)

if(CONFIG_DFU_TARGET_SMP OR CONFIG_DFU_TARGET_MCUBOOT)
  zephyr_library_link_libraries(MCUBOOT_BOOTUTIL)
endif()

zephyr_library_sources_ifdef(CONFIG_DFU_TARGET_VPR
  src/dfu_target_vpr.c
)

if(CONFIG_DFU_TARGET_VPR AND CONFIG_DFU_TARGET_VPR_VERIFY_SIGNATURE)
  if(NOT CONFIG_DFU_TARGET_VPR_SIGNATURE_KEY_FILE)
    message(FATAL_ERROR "DFU_TARGET_VPR_SIGNATURE_KEY_FILE must be set when "
                        "DFU_TARGET_VPR_VERIFY_SIGNATURE is enabled")
  endif()

  set(dfu_target_vpr_pubkey_h ${ZEPHYR_BINARY_DIR}/include/generated/dfu_target_vpr_pubkey.h)
  file(REAL_PATH "${CONFIG_DFU_TARGET_VPR_SIGNATURE_KEY_FILE}" dfu_target_vpr_key_file
       BASE_DIRECTORY ${APPLICATION_SOURCE_DIR})

  add_custom_command(
    OUTPUT ${dfu_target_vpr_pubkey_h}
    COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/gen_vpr_pubkey.py
            --key ${dfu_target_vpr_key_file} --out ${dfu_target_vpr_pubkey_h}
    DEPENDS ${dfu_target_vpr_key_file} ${CMAKE_CURRENT_LIST_DIR}/gen_vpr_pubkey.py
    COMMENT "Generating the DFU target VPR public key"
  )
  add_custom_target(dfu_target_vpr_pubkey DEPENDS ${dfu_target_vpr_pubkey_h})
  add_dependencies(zephyr_interface dfu_target_vpr_pubkey)
endif()
