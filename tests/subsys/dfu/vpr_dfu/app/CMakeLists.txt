#
# Copyright (c) 2026 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: LicenseRef-Nordic-5-Clause
#

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(vpr_dfu_test)

if(NOT DEFINED VPR_TEST_IMAGES_DIR AND DEFINED ENV{VPR_TEST_IMAGES_DIR})
  set(VPR_TEST_IMAGES_DIR $ENV{VPR_TEST_IMAGES_DIR})
endif()

if(NOT DEFINED VPR_TEST_IMAGES_DIR)
  message(FATAL_ERROR "Set VPR_TEST_IMAGES_DIR to the output directory of build_images.py")
endif()

target_sources(app PRIVATE src/main.c)

foreach(image ppr_v1 ppr_v2 ppr_v2_bad flpr_v1 flpr_v2)
  generate_inc_file_for_target(
    app
    ${VPR_TEST_IMAGES_DIR}/${image}.signed.bin
    ${ZEPHYR_BINARY_DIR}/include/generated/${image}.inc
  )
endforeach()
