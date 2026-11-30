# atomvm_littlefs: development recipes (Linux and macOS). `just --list` for help.
#
# SPDX-License-Identifier: Apache-2.0 OR LGPL-2.1-or-later

set shell := ["bash", "-euo", "pipefail", "-c"]

# AtomVM checkout (with src/platforms/esp32) and ESP-IDF v5.4.x, for atomvm-image
atomvm := env_var_or_default("ATOMVM_DIR", "../AtomVM")
idf := env_var_or_default("IDF_PATH", env_var("HOME") + "/esp/esp-idf-v5.4")
target := "esp32s3"

default:
    @just --list

# Compile the Erlang module with erlc (syntax and warnings)
check:
    mkdir -p build/ebin
    erlc -Wall -o build/ebin src/*.erl
    @echo "ok: $(ls build/ebin)"

# Check C formatting with clang-format (skipped if not installed)
fmt-check:
    @if command -v clang-format >/dev/null; then clang-format --dry-run --Werror nifs/*.c && echo "ok"; else echo "clang-format absent: skipped"; fi

# Build the AtomVM ESP32 firmware with this component, out of tree (build/atomvm)
atomvm-image:
    . "{{idf}}/export.sh" >/dev/null && cd "{{atomvm}}/src/platforms/esp32" && \
        idf.py -B "{{justfile_directory()}}/build/atomvm" \
               -D SDKCONFIG="{{justfile_directory()}}/build/sdkconfig" \
               -D EXTRA_COMPONENT_DIRS="{{justfile_directory()}}" \
               -D CMAKE_PROJECT_INCLUDE="{{justfile_directory()}}/cmake/dependencies_lock_in_build.cmake" \
               set-target {{target}} build

# Remove build outputs
clean:
    rm -rf build
