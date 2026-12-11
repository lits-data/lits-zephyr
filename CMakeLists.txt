# SPDX-License-Identifier: Apache-2.0

# Zephyr module build (see zephyr/module.yml)

if(CONFIG_LITS)
  zephyr_library_named(lits)
  zephyr_library_sources(src/lits_encoder.c)
  zephyr_include_directories(include)
endif()
