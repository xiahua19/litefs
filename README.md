# litefs

[简体中文](README.zh-CN.md) | English

A single-node, high-performance file system in C++20, modelled on the design
of [3FS](https://github.com/[redacted:model]/3FS): transactional key/value metadata,
arithmetically addressed checksummed chunks, and a storage client that is the
seam for a clustered deployment. It is a self-contained project — it shares no
code with 3FS.

Three front-ends sit on the same file system core:

| front-end | binary / class | what it is |
| --- | --- | --- |
| standard FUSE | `litefs_fuse` | libfuse3 low-level API |
| userspace FUSE protocol | `litefs_ufuse` | speaks the `/dev/fuse` wire protocol directly, no libfuse; also drivable over a socketpair |
| in-process userspace client | `litefs::usr::Client` | linked into the application, with batched parallel IO |

## Layout

```
include/litefs/        public headers, one directory per layer
  common/              status, byte helpers, CRC32C, POSIX helpers, thread pool
  kv/                  transactional store interface + MVCC implementation, WAL
  meta/                inodes, key layout, metadata service interface + local impl
  storage/             chunk id, storage target/client interfaces, local store,
                       rendezvous placement, chain-replication client
  vfs/                 the file system: POSIX-shaped operations over meta+storage
  fuse/                libfuse adapter, wire-protocol server, mount helper
  usr/                 in-process client with batched IO
src/                   implementations, mirroring include/litefs
apps/                  litefs_fuse, litefs_ufuse, litefs_cli, litefs_dashboard
tests/                 55 unit and protocol tests (no external framework)
bench/                 litefs_bench: six benchmark groups
```

## Architecture

```
   application                kernel
       |                        |
  usr::Client            litefs_fuse / litefs_ufuse
       |                        |
       +-----------+------------+
                   |
            vfs::FileSystem          POSIX-shaped ops, chunk fan-out, size cache
              /        \
   meta::MetadataService   storage::StorageClient
        |                        |
   kv::Store (MVCC)        StorageTarget(s) + PlacementPolicy
   WAL + checkpoint        LocalChunkStore / chain of targets
```

**Metadata.** Everything about the namespace lives in a transactional key/value
store under three ASCII table prefixes, exactly like 3FS:
`INOD | inode id` for inode records, `DENT | parent id | name` for directory
entries, `SUPRNEXTID` for the inode id allocator. Inode ids are stored little
endian so that neighbouring ids spread over the shards of a distributed store,
while the entries of one directory stay contiguous and name-ordered for
`readdir`.

The bundled store (`kv::MvccStore`) implements the FoundationDB-style subset the
metadata layer needs: optimistic transactions with an explicit read set,
conflict-checked point reads versus snapshot reads, version chains with pruning
against the oldest live snapshot, group commit (followers join the batch of a
leader so one `fsync` covers all of them), a CRC32C-framed write-ahead log, and
checkpoint + log rotation.

**Data.** A file is a sequence of chunks addressed arithmetically:
`index = offset / chunk_size`, so the metadata layer stores no per-chunk
records. The 16-byte chunk id is laid out like 3FS:
`[tenant 1B][reserved 1B][inode 8B][track 2B][index 4B]`, big endian, so
byte-wise comparison equals numeric comparison.

`LocalChunkStore` keeps one file per chunk: a 32-byte CRC-protected header
followed by self-describing blocks (data + CRC32C). A whole-block write goes out
as a single `pwritev`; a partial write is a read-modify-write so the block
checksum stays valid. A block that was never written is a hole and reads back as
zeroes, whether it is absent from the file or an unwritten sparse region.
Truncation only ever shrinks the file, so a block never acquires a zero checksum
by accident. Open files are kept in an LRU descriptor cache; chunks are
protected by striped shared mutexes.

**Durability and orphans.** Unlinking a file whose last link disappears while a
handle is open marks the inode as an orphan instead of freeing it; orphans are
reaped when the last handle is released and again at mount time, which also
reclaims the chunks of a crashed client. Directories are deleted outright — they
own no data. `litefs_cli fsck` verifies every block checksum and `litefs_cli gc`
drops chunks that no longer belong to a live inode.

## Distributed extension points

Three interfaces separate "what" from "where"; each has a single-node
implementation and a documented clustered shape.

* `kv::Store` / `kv::Transaction` — a partitioned, replicated store
  (FoundationDB in 3FS) can replace `MvccStore` without touching the metadata
  layer.
* `meta::MetadataService` — one method per namespace operation; a clustered
  implementation turns each into an RPC. `LocalMetadataService` is the
  in-process version.
* `storage::StorageClient`, `storage::StorageTarget`,
  `storage::PlacementPolicy` — the client side, the server side and the
  placement decision, all addressed by `(chunk id, offset)` only and free of any
  inode concept. `LocalStorageClient` drives one local target;
  `ChainStorageClient` writes through a chain (head → tail) selected by
  `RendezvousPlacement` and reads from the tail, the 3FS replication model.

## Build, test, run

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
./build/tests/litefs_tests          # 55 tests, no framework needed
./build/bench/litefs_bench          # all groups; or e.g. `litefs_bench kv`
```

Warnings are errors (`-Wall -Wextra -Wpedantic -Wshadow -Wconversion
-Wnon-virtual-dtor -Wold-style-cast -Woverloaded-virtual -Wdouble-promotion
-Wformat=2 -Werror`). Options: `LITEFS_BUILD_TESTS`, `LITEFS_BUILD_BENCHMARKS`,
`LITEFS_WITH_LIBFUSE`, `LITEFS_WARNINGS_AS_ERRORS`, `LITEFS_CLANG_TIDY`
(`LITEFS_CLANG_TIDY_EXTRA_ARGS` passes extra flags when clang-tidy cannot find
the libstdc++ headers of an unusual GCC triple).

```sh
# format and lint
find include src apps tests bench -name '*.cc' -o -name '*.h' | xargs clang-format -i
cmake -S . -B build -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
find include src apps tests bench -name '*.cc' | xargs clang-tidy -p build --quiet
```

Mount and inspect:

```sh
build/litefs_cli mkfs --meta /var/tmp/meta --data /var/tmp/data
build/litefs_fuse  --meta /var/tmp/meta --data /var/tmp/data /mnt/point   # libfuse3
build/litefs_ufuse --meta /var/tmp/meta --data /var/tmp/data /mnt/point   # wire protocol
build/litefs_cli stats|fsck|gc|ls --meta /var/tmp/meta --data /var/tmp/data
```

Common options: `--chunk-size` (1M), `--block-size` (64K), `--io-threads` (8),
`--threads` (8), `--no-sync`, `--allow-other`, `--default-permissions`.

## Observing a file system

`litefs_dashboard` serves one dependency-free page (plain HTML, CSS and
`fetch()`, no external resources) that shows both planes of a file system:

```sh
build/litefs_dashboard --meta /var/tmp/meta --data /var/tmp/data   # http://127.0.0.1:8080
```

| panel | what it shows |
| --- | --- |
| cards | metadata version, live keys, inode counts, logical and physical bytes, capacity |
| 元数据面 | KV counters, directory browser, paged inode list, raw `INOD`/`DENT`/`SUPR` key sampling |
| 存储面 | chunk geometry, the distribution over the 256 shard directories, paged chunk list with an inode filter, on-demand CRC32C verification of every chunk |

The page refreshes every 1–5 seconds and calls `/api/summary`, `/api/dir`,
`/api/inodes`, `/api/chunks`, `/api/keys` and `/api/verify`; the snapshot behind
them is rebuilt at most every 1.5 s. `--host` and `--port` change the bind
address (loopback by default).

The observer opens the key/value store and the chunk store itself, so point it
at a file system that is not being written by another litefs process; the
commit, conflict and checkpoint counters it reports are the ones of its own
store instance, everything else is read from disk.

## Benchmarks

`litefs_bench`, Release build, AMD EPYC 9754 (64 cores visible), Linux 5.4,
data under `/tmp`. Chunk numbers are page-cache bound (the storage benchmarks
do not fsync); the KV and fsync rows are the durable ones.

| group | measurement | result |
| --- | --- | --- |
| kv | commit, no fsync | 494,608 ops/s |
| kv | read-only transaction | 2.35–2.90 M ops/s |
| kv | commit, fsync per batch | 1,327 ops/s |
| kv | 8 threads, fsync per batch | 5,382 ops/s |
| kv | 8 threads, one hot key | 17,358 ops/s (61,526 retries) |
| metadata | create / unlink (20,000 files) | 224,991 / 206,632 ops/s |
| metadata | lookup / getattr / paged readdir | 1.24 M / 1.83 M / 1.20 M ops/s |
| storage | sequential write, 16 chunks per batch | 4,082 MiB/s |
| storage | sequential read, 16 chunks per batch | 18,478 MiB/s |
| storage | random 4 KiB read / write | 24,961 / 24,860 ops/s |
| storage | verify every block of every chunk | 2,766 MiB/s |
| vfs | write / read a 128 MiB file | 2,012 / 2,729 MiB/s |
| vfs | fsync of that file | 0.296 s |
| vfs | create+write+read+unlink a 4 KiB file | 11,836 files/s |
| usr | 64 × 256 KiB writes in one batch | 26,998 ops/s (6,749 MiB/s) |
| usr | 64 × 256 KiB reads in one batch | 61,753 ops/s (15,438 MiB/s) |
| fuse | GETATTR round trip | 55,222 ops/s |
| fuse | READ / WRITE 4 KiB round trip | 31,277 / 19,859 ops/s |
| fuse | READ 4 KiB, 32 requests in flight | 159,138 ops/s (621.6 MiB/s) |

The FUSE rows run the real wire protocol against `UfuseServer` over a
socketpair, because a kernel mount needs `CAP_SYS_ADMIN` (the sandbox this was
measured in cannot open `/dev/fuse`). Pipelining 32 reads lifts throughput 5×
over one-at-a-time round trips, which is what the out-of-order reply path is
for.

## Limitations

* Permission checks are delegated to the kernel (`--default-permissions`); the
  daemon itself does not evaluate mode bits.
* A file size cache is kept per mount; sizes are coherent within one process,
  not across concurrent mounts of the same directories.
* No quota, no snapshots, no extended attributes, no `mmap` beyond what the
  kernel's page cache provides through FUSE.
* The chain storage client is a working single-process implementation of the
  replication model, not a network protocol; the transport is the piece a
  clustered deployment supplies.
