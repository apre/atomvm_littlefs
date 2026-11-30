#
# This file is part of atomvm_littlefs.
#
# SPDX-License-Identifier: Apache-2.0 OR LGPL-2.1-or-later
#

# Optional helper. When a component with an idf_component.yml is added to a project, the ESP-IDF
# component manager writes "dependencies.lock" at the project root. To keep a pristine AtomVM checkout
# (for instance a git submodule), pass this file to idf.py:
#
#   idf.py -D CMAKE_PROJECT_INCLUDE=<this file> ...
#
# CMake includes it from project(), before ESP-IDF resolves the dependencies, and the lock file then
# goes to the build directory instead.
idf_build_set_property(DEPENDENCIES_LOCK "${CMAKE_BINARY_DIR}/dependencies.lock")
