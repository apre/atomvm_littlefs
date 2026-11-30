#
# This file is part of atomvm_littlefs.
#
# SPDX-License-Identifier: Apache-2.0 OR LGPL-2.1-or-later
#

# LittleFS NIFs for AtomVM (ESP32). Add this directory to EXTRA_COMPONENT_DIRS of the AtomVM ESP-IDF
# project (src/platforms/esp32); joltwallet/littlefs is fetched by the ESP-IDF component manager
# (see idf_component.yml). WHOLE_ARCHIVE keeps the NIF collection, registered by a constructor.
idf_component_register(
    SRCS "nifs/atomvm_littlefs.c" "nifs/ram_fs.c"
    REQUIRES "avm_sys" "libatomvm"
    PRIV_REQUIRES "vfs" "heap"
    WHOLE_ARCHIVE
)

# The RAM file system (nifs/ram_fs.c) uses the LittleFS core compiled by joltwallet/littlefs; its
# header (src/littlefs/lfs.h) is private to that component, so add its directory here, with the same
# LFS_CONFIG as the library.
idf_component_get_property(littlefs_dir joltwallet__littlefs COMPONENT_DIR)
target_include_directories(${COMPONENT_LIB} PRIVATE "${littlefs_dir}/src")
set_source_files_properties("nifs/ram_fs.c" PROPERTIES COMPILE_FLAGS "-DLFS_CONFIG=lfs_config.h")

target_compile_features(${COMPONENT_LIB} INTERFACE c_std_11)
