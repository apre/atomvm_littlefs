%
% This file is part of atomvm_littlefs.
%
% Licensed under the Apache License, Version 2.0 (the "License");
% you may not use this file except in compliance with the License.
% You may obtain a copy of the License at
%
%    http://www.apache.org/licenses/LICENSE-2.0
%
% Unless required by applicable law or agreed to in writing, software
% distributed under the License is distributed on an "AS IS" BASIS,
% WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
% See the License for the specific language governing permissions and
% limitations under the License.
%
% SPDX-License-Identifier: Apache-2.0 OR LGPL-2.1-or-later
%

%%-----------------------------------------------------------------------------
%% @doc LittleFS file system for AtomVM on ESP32.
%%
%% Every function is a NIF implemented by the `atomvm_littlefs' ESP-IDF component
%% (`nifs/atomvm_littlefs.c'). AtomVM binds calls to `littlefs:F/A' to the NIF
%% when it loads the calling module, so the bodies below only run where the
%% component is missing (an AtomVM image built without it, or the BEAM): they
%% raise `nif_error'.
%%
%% Paths are VFS paths, including the mount point (`"/data/conf.bin"'), given as
%% binaries or strings. Errors are `{error, Reason}' with a POSIX-like atom
%% (`enoent', `eexist', `enotdir', `eisdir', `enotempty', `enospc', `eio', ...).
%%
%% The NIFs block the calling scheduler while the flash is accessed.
%% @end
%%-----------------------------------------------------------------------------
-module(littlefs).

-export([
    mount/2,
    mount_ram/2,
    umount/1,
    format/1,
    info/1,
    read_file/1,
    write_file/2,
    delete/1,
    rename/2,
    list_dir/1,
    mkdir/1
]).

-type path() :: binary() | string().
-type mount_ref() :: reference() | binary().
%% Opaque resource; the file system is unmounted when it is garbage collected.
-type entry_type() :: file | directory.

-export_type([path/0, mount_ref/0, entry_type/0]).

%% @doc Mounts the data partition `PartitionLabel' (for instance `"data"') on
%% `Path' (for instance `"/data"'), formatting it if it cannot be mounted (first
%% use, or a partition holding something else).
%%
%% Keep the returned reference for as long as the file system is used (in the
%% state of a long-lived process): when it is garbage collected, its destructor
%% unmounts the file system.
%%
%% Errors: `partition_not_found', `already_mounted', `enomem', `mount_failed'.
-spec mount(PartitionLabel :: path(), Path :: path()) -> {ok, mount_ref()} | {error, atom()}.
mount(_PartitionLabel, _Path) ->
    erlang:nif_error(undefined).

%% @doc Mounts an empty LittleFS file system held in RAM on `Path' (for
%% instance `"/ram"'), and registers it in the VFS like a partition: the file
%% functions of this module and `atomvm:posix_*' work on it.
%%
%% `SizeBytes' (32 KiB to 4 MiB, rounded down to a multiple of 512) are taken
%% from the PSRAM, or from the internal RAM, with a warning in the log, if there
%% is no PSRAM. The content is lost at reset. `Path' is `"/name"', at most 15
%% characters, without a trailing slash.
%%
%% Keep the returned reference: when it is garbage collected (or on `umount/1'),
%% the file system is unmounted and its memory freed. Up to 4 RAM file systems.
%%
%% Errors: `already_mounted' (something already answers on `Path'),
%% `too_many_mounts', `enomem', `mount_failed'; `badarg' for an invalid size or
%% path.
-spec mount_ram(Path :: path(), SizeBytes :: pos_integer()) ->
    {ok, mount_ref()} | {error, atom()}.
mount_ram(_Path, _SizeBytes) ->
    erlang:nif_error(undefined).

%% @doc Unmounts the file system now (a RAM one also frees its memory). `{error, not_mounted}' if it already is.
-spec umount(mount_ref()) -> ok | {error, atom()}.
umount(_Ref) ->
    erlang:nif_error(undefined).

%% @doc Erases the partition and creates an empty file system on it. Works
%% whether the partition is mounted or not (a mounted one stays mounted).
-spec format(PartitionLabel :: path()) -> ok | {error, atom()}.
format(_PartitionLabel) ->
    erlang:nif_error(undefined).

%% @doc Size of the file system and space in use, in bytes.
-spec info(mount_ref()) ->
    {ok, #{total := non_neg_integer(), used := non_neg_integer()}} | {error, atom()}.
info(_Ref) ->
    erlang:nif_error(undefined).

%% @doc Whole content of a file.
-spec read_file(path()) -> {ok, binary()} | {error, atom()}.
read_file(_Path) ->
    erlang:nif_error(undefined).

%% @doc Replaces (or creates) a file, atomically: the data is written to
%% `Path ++ ".tmp~"', synced, then renamed over `Path'. After a power cut the
%% file holds either its previous or its new content, never a mix.
-spec write_file(path(), iodata()) -> ok | {error, atom()}.
write_file(_Path, _Data) ->
    erlang:nif_error(undefined).

%% @doc Deletes a file or an empty directory.
-spec delete(path()) -> ok | {error, atom()}.
delete(_Path) ->
    erlang:nif_error(undefined).

%% @doc Renames a file or directory; an existing file `To' is replaced atomically.
-spec rename(From :: path(), To :: path()) -> ok | {error, atom()}.
rename(_From, _To) ->
    erlang:nif_error(undefined).

%% @doc Content of a directory (without `.' and `..'), in directory order.
%% Directories have size 0.
-spec list_dir(path()) ->
    {ok, [{Name :: binary(), entry_type(), Size :: non_neg_integer()}]} | {error, atom()}.
list_dir(_Path) ->
    erlang:nif_error(undefined).

%% @doc Creates a directory (its parent must exist).
-spec mkdir(path()) -> ok | {error, atom()}.
mkdir(_Path) ->
    erlang:nif_error(undefined).
