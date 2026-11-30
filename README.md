# atomvm_littlefs

> [!WARNING]
> **AI-generated code.** This repository was written by an AI coding assistant (Claude, Anthropic) under
> human direction, for a personal project. It was tested on one board (ESP32-S3, AtomVM v0.6.6, ESP-IDF
> v5.4.1), but has not been reviewed line by line by a human. Read the code before relying on it,
> especially the C NIFs, and report issues.

[LittleFS](https://github.com/littlefs-project/littlefs) for [AtomVM](https://github.com/atomvm/AtomVM)
on ESP32, as an external ESP-IDF component: no change to AtomVM itself.

LittleFS is a small fail-safe file system for flash: every update is copy-on-write, so a power cut
leaves either the old or the new state of the file system, and it spreads erases over the whole
partition (wear levelling). This component mounts a data partition in the ESP-IDF VFS with
[joltwallet/littlefs](https://components.espressif.com/components/joltwallet/littlefs) and exposes it to
Erlang and Elixir through NIFs of a `littlefs` module.

Tested with AtomVM v0.6.6, ESP-IDF v5.4.1, ESP32-S3 (Arduino Nano ESP32), joltwallet/littlefs 1.22.3.

## API

All functions are NIFs; paths are full VFS paths (`"/data/conf.bin"`), as binaries or strings. Errors
are `{error, Atom}` with a POSIX-like reason (`enoent`, `eexist`, `enotdir`, `eisdir`, `enotempty`,
`enospc`, `enametoolong`, `eio`, ...).

| Function | Result |
|---|---|
| `littlefs:mount(PartitionLabel, Path)` | `{ok, Ref}`: mounts the partition, **formatting it if it cannot be mounted** (first use). The file system is unmounted when `Ref` is garbage collected: keep it in a long-lived process. Errors: `partition_not_found`, `already_mounted`, `enomem`, `mount_failed`. |
| `littlefs:umount(Ref)` | `ok`, or `{error, not_mounted}` |
| `littlefs:format(PartitionLabel)` | `ok`: erases and recreates the file system (mounted or not) |
| `littlefs:info(Ref)` | `{ok, #{total => Bytes, used => Bytes}}` |
| `littlefs:read_file(Path)` | `{ok, Binary}` |
| `littlefs:write_file(Path, IoData)` | `ok`. **Atomic**: written to `Path ++ ".tmp~"`, `fsync`ed, then renamed over `Path`; after a power cut the file holds its old or its new content, never a mix |
| `littlefs:delete(Path)` | `ok`: file or empty directory |
| `littlefs:rename(From, To)` | `ok`: an existing file `To` is replaced atomically |
| `littlefs:list_dir(Path)` | `{ok, [{Name :: binary(), file \| directory, Size}]}` (without `.` and `..`) |
| `littlefs:mkdir(Path)` | `ok` (the parent must exist) |

The NIFs block the calling scheduler while the flash is accessed (writing 1 MB takes about 20 s on an
ESP32-S3). AtomVM's own `atomvm:posix_*` functions work on the same files.

```erlang
{ok, Ref} = littlefs:mount("data", "/data"),
ok = littlefs:write_file("/data/settings.bin", term_to_binary(#{speed => 20})),
{ok, Bin} = littlefs:read_file("/data/settings.bin"),
{ok, #{total := Total, used := Used}} = littlefs:info(Ref).
```

```elixir
{:ok, ref} = :littlefs.mount("data", "/data")
:ok = :littlefs.write_file("/data/hello.txt", "hello")
{:ok, [{"hello.txt", :file, 5}]} = :littlefs.list_dir("/data")
```

## Building AtomVM with the component

1. Partition table: a `data` partition with the label you will mount, for instance

   ```
   data,     data, spiffs,    0x800000,   0x800000
   ```

   (`spiffs` is the subtype used for LittleFS by ESP-IDF tools; the component finds the partition by
   label, whatever its subtype.) Point AtomVM to your table with `CONFIG_PARTITION_TABLE_CUSTOM=y` and
   `CONFIG_PARTITION_TABLE_CUSTOM_FILENAME` in an sdkconfig defaults file.

2. Build AtomVM's ESP-IDF project (`src/platforms/esp32`) with the component directory in
   `EXTRA_COMPONENT_DIRS` (absolute path). The ESP-IDF component manager downloads joltwallet/littlefs
   (pinned in `idf_component.yml`) into `managed_components/`.

   ```sh
   cd AtomVM/src/platforms/esp32
   C=/path/to/atomvm_littlefs
   idf.py -D EXTRA_COMPONENT_DIRS=$C \
          -D CMAKE_PROJECT_INCLUDE=$C/cmake/dependencies_lock_in_build.cmake \
          -D SDKCONFIG_DEFAULTS="sdkconfig.release-defaults;/path/to/your/sdkconfig.defaults" \
          set-target esp32s3
   idf.py build
   ```

   `CMAKE_PROJECT_INCLUDE` is optional: it moves the component manager's `dependencies.lock` from the
   AtomVM source tree to the build directory, so that an AtomVM checkout (a git submodule, say) stays
   unmodified (`managed_components/` and `build/` are already ignored by AtomVM's `.gitignore`).

   Check in the build output: `Component idf::atomvm_littlefs will be linked with -Wl,--whole-archive`.

3. Add `src/littlefs.erl` to your application (it documents the API and lets the compiler resolve the
   calls; on the device the calls are bound to the NIFs when the calling module is loaded). With Mix:
   `erlc_paths: ["path/to/atomvm_littlefs/src"]`; with rebar3: `src_dirs` or `extra_src_dirs`.

On first boot the log shows `mount failed, (-84). formatting...` once, then the mount succeeds.

## Notes

- `CONFIG_LITTLEFS_*` options (page size, cache size, maximum number of partitions, name length: 64
  bytes by default) are set in sdkconfig like any ESP-IDF option.
- `write_file/2` leaves `Path ++ ".tmp~"` behind only if power is lost during the write; the next
  `write_file/2` to the same path overwrites it.
- File handles are not exposed: files are read and written whole. Use `atomvm:posix_*` for streaming.

## License

Apache-2.0 OR LGPL-2.1-or-later, like AtomVM: see [LICENSE](LICENSE) and [`LICENSES/`](LICENSES/).

## Development

[`just`](https://github.com/casey/just) recipes (`just --list`):

| Recipe | What it does |
|---|---|
| `just check` | compiles `src/*.erl` with `erlc` (syntax and warnings, OTP 27) |
| `just fmt-check` | checks the C code with `clang-format`, if installed |
| `ATOMVM_DIR=<AtomVM checkout> IDF_PATH=<ESP-IDF v5.4> just atomvm-image` | builds the AtomVM ESP32 firmware with this component (`EXTRA_COMPONENT_DIRS`), out of tree in `build/` |
| `just clean` | removes `build/` |

The component cannot be built alone: it is an ESP-IDF component of the AtomVM ESP32 project.
