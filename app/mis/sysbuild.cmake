# SPDX-License-Identifier: Apache-2.0

if(TARGET mis_mimir)
  return()
endif()

# Resolve board family
string(REPLACE "/" ";" BOARD_PARTS "${BOARD}")
list(GET BOARD_PARTS 0 BOARD_FAMILY)

# SoCs built for each board family
if(BOARD_FAMILY STREQUAL "tt_mmk")
  set(SOCS mimir keraunos)
elseif(BOARD_FAMILY STREQUAL "tt_qsr1a1")
  set(SOCS mimir keraunos quasar)
elseif(BOARD_FAMILY STREQUAL "tt_qsr3a2")
  set(SOCS mimir keraunos quasar)
  set(SECONDARY_KERAUNOS k1)
else()
  message(FATAL_ERROR "sysbuild: no SoC mapping for board family '${BOARD_FAMILY}'")
endif()

# Every SoC gets a bl1 and a mis image, except Keraunos, which has no mis image.
foreach(soc ${SOCS})
  ExternalZephyrProject_Add(
    APPLICATION bl1_${soc}
    SOURCE_DIR ${APP_DIR}/../bl1
    BOARD ${BOARD_FAMILY}/tt_${soc}/smc
    BUILD_ONLY 1
  )

  if(NOT soc STREQUAL "keraunos")
    ExternalZephyrProject_Add(
      APPLICATION mis_${soc}
      SOURCE_DIR ${APP_DIR}
      BOARD ${BOARD_FAMILY}/tt_${soc}/smc
      BUILD_ONLY 1
    )
  endif()
endforeach()

# bl0p5 is only built for Keraunos.
if("keraunos" IN_LIST SOCS)
  ExternalZephyrProject_Add(
    APPLICATION bl0p5_keraunos
    SOURCE_DIR ${APP_DIR}/../bl0p5
    BOARD ${BOARD_FAMILY}/tt_keraunos/smc
    BUILD_ONLY 1
  )
endif()

# A secondary Keraunos (QSR3.A2 k1) gets its own BL1 and MIS, built for the Keraunos board target
# with FILE_SUFFIX=<name>, which selects boards/<board>_<name>.conf/.overlay in each app. k0
# OCCP-loads them; they are not the primary's images.
foreach(k ${SECONDARY_KERAUNOS})
  set(bl1_keraunos_${k}_FILE_SUFFIX ${k} CACHE INTERNAL "secondary Keraunos BL1 variant")
  ExternalZephyrProject_Add(
    APPLICATION bl1_keraunos_${k}
    SOURCE_DIR ${APP_DIR}/../bl1
    BOARD ${BOARD_FAMILY}/tt_keraunos/smc
    BUILD_ONLY 1
  )

  set(mis_keraunos_${k}_FILE_SUFFIX ${k} CACHE INTERNAL "secondary Keraunos MIS variant")
  ExternalZephyrProject_Add(
    APPLICATION mis_keraunos_${k}
    SOURCE_DIR ${APP_DIR}
    BOARD ${BOARD_FAMILY}/tt_keraunos/smc
    BUILD_ONLY 1
  )
endforeach()
