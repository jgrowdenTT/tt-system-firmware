# Copyright (c) 2026 Tenstorrent AI ULC
# SPDX-License-Identifier: Apache-2.0

zephyr_library_amend()
zephyr_library_include_directories(${ZEPHYR_BASE}/drivers/memc)
zephyr_library_sources_ifdef(CONFIG_MEMC_TT_MIMIR memc_tt_mimir.c)

if(CONFIG_MEMC_TT_MIMIR)
  include(${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/sival_sdk.cmake)
  tt_sival_sdk_extract(${CMAKE_CURRENT_SOURCE_DIR}/../../zephyr/blobs/grendel-sival-sdk.tar.gz)
  set(SIVAL_SDK ${SIVAL_EXTDIR}/grendel_sival_sdk)
  set(SIVAL_GDDR_LIB ${SIVAL_SDK}/lib/libdriver_gddr.a)

  if(NOT EXISTS ${SIVAL_GDDR_LIB})
    message(FATAL_ERROR "${SIVAL_GDDR_LIB} not found")
  endif()

  zephyr_library_sources(
    ${SIVAL_SDK}/firmware/libs/gddr/src/gddr_bringup.c
    ${SIVAL_SDK}/firmware/libs/gddr/src/gddr_cmd.c
    ${SIVAL_SDK}/firmware/libs/gddr/src/gddr_irq.c
    ${SIVAL_SDK}/firmware/libs/gddr/src/gddr_lib_service.c
  )
  zephyr_library_include_directories(${SIVAL_SDK}/firmware/libs/gddr/include)
  zephyr_library_link_libraries(${SIVAL_GDDR_LIB})

  # gddr_params.bin, next to zephyr.bin: the devicetree GDDR params as a fw_params_t, for the
  # host to stage in BUN2 for Keraunos to send. Built from its own object, not linked into the
  # image, so it has the layout of the firmware that reads it.
  add_library(memc_tt_mimir_params_blob OBJECT memc_tt_mimir_params.c)
  target_link_libraries(memc_tt_mimir_params_blob PRIVATE zephyr_interface)
  target_include_directories(memc_tt_mimir_params_blob PRIVATE
    ${ZEPHYR_BASE}/drivers/memc
    ${SIVAL_SDK}/firmware/libs/gddr/include
  )
  add_dependencies(memc_tt_mimir_params_blob zephyr_generated_headers)
  set(MEMC_GDDR_PARAMS_BIN ${ZEPHYR_BINARY_DIR}/gddr_params.bin)
  add_custom_command(
    OUTPUT ${MEMC_GDDR_PARAMS_BIN}
    COMMAND ${CMAKE_OBJCOPY} -O binary --only-section=.rodata.memc_tt_mimir_dt_params
            $<TARGET_OBJECTS:memc_tt_mimir_params_blob> ${MEMC_GDDR_PARAMS_BIN}
    DEPENDS memc_tt_mimir_params_blob $<TARGET_OBJECTS:memc_tt_mimir_params_blob>
    COMMENT "Extracting GDDR params to gddr_params.bin"
  )

  # gddr_image.bin, next to zephyr.bin: the image the host stages in BUN2 for Keraunos to copy to
  # each Mimir. The params above, and for silicon GDDR the controller and PHY regconfigs and PHY
  # uController images, from the Sival SDK, for the memc devicetree's vendor and operating rate
  # (fsp1).
  set(MEMC_GDDR_BLOBS)
  set(MEMC_GDDR_BLOB_FILES)
  set(MEMC_GDDR_IMAGE_DESC "params only")
  dt_nodelabel(memc_node NODELABEL memc)
  dt_prop(memc_exec_mode PATH ${memc_node} PROPERTY exec-mode)
  dt_prop(memc_phy_type PATH ${memc_node} PROPERTY phy-type)
  if(memc_exec_mode STREQUAL "hw" AND memc_phy_type STREQUAL "cad")
    dt_prop(memc_vendor PATH ${memc_node} PROPERTY vendor)
    dt_prop(memc_rate PATH ${memc_node}/fsp1 PROPERTY freq)
    if(NOT memc_vendor STREQUAL "samsung")
      message(FATAL_ERROR "memc: the Sival SDK has silicon GDDR blobs for samsung only, not ${memc_vendor}")
    endif()
    if("${memc_rate}" STREQUAL "")
      message(FATAL_ERROR "memc: silicon GDDR needs an fsp1 (operating rate) node")
    endif()
    set(GDDR_DATA ${SIVAL_SDK}/firmware/drivers/gddr/data)
    set(MEMC_GDDR_BLOBS
      ctrl_reg=${GDDR_DATA}/ctrl_regconfig/hw/ctrl_cad_samsung_${memc_rate}gbps.bin
      phy_fsp0=${GDDR_DATA}/phy_regconfig/hw/samsung_fsp0.bin
      phy_fsp1=${GDDR_DATA}/phy_regconfig/hw/samsung_${memc_rate}gbps_fsp1.bin
      phy_fsp2=${GDDR_DATA}/phy_regconfig/hw/samsung_${memc_rate}gbps_fsp2.bin
      phy_iram=${GDDR_DATA}/phy_fw/iram0_nocc.bin:trim
      phy_dram=${GDDR_DATA}/phy_fw/dram0_nocc.bin:trim
    )
    foreach(blob ${MEMC_GDDR_BLOBS})
      string(REGEX REPLACE "^[a-z0-9_]+=|:trim$" "" blob_file ${blob})
      if(NOT EXISTS ${blob_file})
        message(FATAL_ERROR "memc: ${blob_file} not found (Sival SDK without GDDR blobs?)")
      endif()
      list(APPEND MEMC_GDDR_BLOB_FILES ${blob_file})
    endforeach()
    set(MEMC_GDDR_IMAGE_DESC "samsung ${memc_rate} Gbps blobs")
  endif()
  set(MEMC_GDDR_IMAGE_BIN ${ZEPHYR_BINARY_DIR}/gddr_image.bin)
  set(MEMC_GDDR_IMAGE_PACK ${CMAKE_CURRENT_SOURCE_DIR}/../../scripts/gddr_image_pack.py)
  add_custom_command(
    OUTPUT ${MEMC_GDDR_IMAGE_BIN}
    COMMAND ${PYTHON_EXECUTABLE} ${MEMC_GDDR_IMAGE_PACK} -o ${MEMC_GDDR_IMAGE_BIN}
            params=${MEMC_GDDR_PARAMS_BIN} ${MEMC_GDDR_BLOBS}
    DEPENDS ${MEMC_GDDR_IMAGE_PACK} ${MEMC_GDDR_PARAMS_BIN} ${MEMC_GDDR_BLOB_FILES}
    COMMENT "Packing the GDDR image (${MEMC_GDDR_IMAGE_DESC}) to gddr_image.bin"
  )
  add_custom_target(memc_tt_mimir_gddr_image_bin ALL DEPENDS ${MEMC_GDDR_IMAGE_BIN})
endif()
