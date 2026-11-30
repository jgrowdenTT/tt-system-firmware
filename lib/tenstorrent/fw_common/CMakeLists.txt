# SPDX-License-Identifier: Apache-2.0

zephyr_library()
# Shared with bh_arc and other consumers of ReadReg/WriteReg.
zephyr_include_directories(.)

zephyr_library_sources_ifdef(CONFIG_TT_MSGQUEUE msgqueue.c)
zephyr_library_sources_ifdef(CONFIG_TT_FW_COMMON_EMUL reg_stub.c)
zephyr_library_sources_ifdef(CONFIG_TT_TELEMETRY telemetry.c)
if(CONFIG_TT_COVERAGE_HANDOFF)
  zephyr_library_sources(coverage_handoff.c)
  zephyr_library_include_directories(${ZEPHYR_BASE}/subsys/testsuite/coverage)
  # Redirect the stock gcov dump entry points; no Zephyr change needed.
  zephyr_link_libraries(
    -Wl,--wrap=gcov_coverage_dump
    -Wl,--wrap=gcov_coverage_dump_tagged
  )
endif()

if(EXISTS ${APPLICATION_SOURCE_DIR}/VERSION)
  zephyr_library_compile_definitions(HAS_APP_VERSION=1)
endif()

# Handler registrations (REGISTER_MESSAGE) live in product libs; keep the
# iterable section available even when the queue implementation is disabled.
zephyr_linker_sources(DATA_SECTIONS iterables.ld)
