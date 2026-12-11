# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.13.1)
# Every BL1 target brings the SMC to 800 MHz, so the overlay is common to all boards.
list(APPEND EXTRA_DTC_OVERLAY_FILE ${CMAKE_CURRENT_LIST_DIR}/smc_clock.overlay)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})

project(app LANGUAGES C)

include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/git_version.cmake)

target_sources(app PRIVATE main.c)
if(CONFIG_BL1_REMOTE_KERAUNOS)
    # A secondary Keraunos (QSR3.A2 k1) is booted by the primary Keraunos like a Mimir or Quasar
    target_sources(app PRIVATE mis_launch_mq.c)
elseif(CONFIG_SOC_TT_KERAUNOS_SMC)
    target_sources(app PRIVATE mis_launch_k.c)
elseif(CONFIG_SOC_TT_MIMIR_SMC)
    target_sources(app PRIVATE mis_launch_mq.c)
elseif(CONFIG_SOC_TT_QUASAR_SMC)
    target_sources(app PRIVATE mis_launch_mq.c)
else()
    message(FATAL_ERROR "BL1 app is only supported on keraunos_smc, mimir_smc, or quasar_smc")
endif()

# Mimir chip init and the boot checkpoints around the GDDR memc bring-up
target_sources_ifdef(CONFIG_MEMC_TT_MIMIR app PRIVATE chip_init_m.c)
