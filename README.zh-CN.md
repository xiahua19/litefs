# litefs

简体中文 | [English](README.md)

用 C++20 编写的单节点高性能文件系统，设计上仿照
[3FS](https://github.com/[redacted:model]/3FS)：事务型键值元数据、
按算术方式寻址且带校验和的 chunk，以及作为集群化部署接缝（seam）的 storage client。
这是一个自包含的项目——与 3FS 不共享任何代码。

同一个文件系统核心之上承载着三种前端：

| 前端 | 二进制 / 类 | 说明 |
| --- | --- | --- |
| 标准 FUSE | `litefs_fuse` | libfuse3 lowlevel API |
| 用户态 FUSE 协议 | `litefs_ufuse` | 直接与 `/dev/fuse` 线协议通信，不使用 libfuse；也可通过 socketpair 驱动 |
| 进程内用户态客户端 | `litefs::usr::Client` | 链接进应用程序，支持批量并行 IO |

## 目录结构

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

## 架构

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

**元数据。** 关于命名空间的全部信息都存放在一个事务型键值
store 中，使用三个 ASCII 表前缀，与 3FS 完全一致：
`INOD | inode id` 用于 inode 记录，`DENT | parent id | name` 用于目录
项（dentry），`SUPRNEXTID` 用于 inode id 分配器。inode id 以小端序
存储，使相邻的 id 分散到分布式 store 的各个分片上，
而同一目录的条目保持连续且按名称排序，以服务于
`readdir`。

自带的 store（`kv::MvccStore`）实现了元数据层所需的 FoundationDB 风格子集：
带有显式读集合的乐观事务、经过冲突检查的点读与快照读、依据最老的活跃快照
进行裁剪的版本链、组提交（follower 加入 leader 的批次，使一次 `fsync`
覆盖所有提交）、带 CRC32C 帧格式的预写日志（WAL），以及
checkpoint + 日志轮转。

**数据。** 文件是按算术方式寻址的 chunk 序列：
`index = offset / chunk_size`，因此元数据层不存储任何 per-chunk
记录。16 字节的 chunk id 布局与 3FS 相同：
`[tenant 1B][reserved 1B][inode 8B][track 2B][index 4B]`，采用大端序，
使得逐字节比较等价于数值比较。

`LocalChunkStore` 为每个 chunk 保存一个文件：一个 32 字节、带 CRC 保护的
header，其后是自带描述信息的 block（数据 + CRC32C）。整块写入以单次
`pwritev` 发出；部分写入则采用读-改-写，以保证 block 校验和始终有效。
从未写入过的 block 是一个洞（hole），读回为零，无论它是不存在于文件中，
还是处于未写入的稀疏区域。截断只会缩小文件，因此 block 绝不会意外获得
零校验和。打开的文件保存在 LRU 描述符缓存中；chunk 由条带化的共享互斥锁
保护。

**持久性与孤儿。** 当最后一个链接消失而仍有句柄打开时，删除文件会把 inode
标记为孤儿（orphan），而不是释放它；孤儿在最后一个句柄释放时被回收，并在
挂载时再次回收，后者同时也会回收崩溃客户端遗留的 chunk。目录则直接删除
——它们不拥有数据。`litefs_cli fsck` 校验每一个 block 的校验和，
`litefs_cli gc` 清除已不属于任何存活 inode 的 chunk。

## 分布式扩展点

三个接口把"做什么"与"在哪里做"分离开来；每个接口都有一个单节点
实现和一份有文档说明的集群形态。

* `kv::Store` / `kv::Transaction` — 一个分区、多副本的 store
  （3FS 中的 FoundationDB）可以替换 `MvccStore`，而无需改动元数据
  层。
* `meta::MetadataService` — 每个命名空间操作对应一个方法；集群化
  实现会把每个方法变成一次 RPC。`LocalMetadataService` 是
  进程内版本。
* `storage::StorageClient`，`storage::StorageTarget`，
  `storage::PlacementPolicy` — 分别是客户端侧、服务端侧和
  放置决策，全部仅以 `(chunk id, offset)` 寻址，完全不涉及任何
  inode 概念。`LocalStorageClient` 驱动一个本地 target；
  `ChainStorageClient` 沿着由 `RendezvousPlacement` 选出的链
  （head → tail）写入，并从 tail 读取，即 3FS 的复制模型。

## 构建、测试与运行

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
./build/tests/litefs_tests          # 55 tests, no framework needed
./build/bench/litefs_bench          # all groups; or e.g. `litefs_bench kv`
```

警告即错误（`-Wall -Wextra -Wpedantic -Wshadow -Wconversion
-Wnon-virtual-dtor -Wold-style-cast -Woverloaded-virtual -Wdouble-promotion
-Wformat=2 -Werror`）。选项：`LITEFS_BUILD_TESTS`、`LITEFS_BUILD_BENCHMARKS`、
`LITEFS_WITH_LIBFUSE`、`LITEFS_WARNINGS_AS_ERRORS`、`LITEFS_CLANG_TIDY`
（当 clang-tidy 找不到某个特殊 GCC triple 的 libstdc++ 头文件时，
`LITEFS_CLANG_TIDY_EXTRA_ARGS` 用于传入额外的标志）。

```sh
# format and lint
find include src apps tests bench -name '*.cc' -o -name '*.h' | xargs clang-format -i
cmake -S . -B build -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
find include src apps tests bench -name '*.cc' | xargs clang-tidy -p build --quiet
```

挂载并检查：

```sh
build/litefs_cli mkfs --meta /var/tmp/meta --data /var/tmp/data
build/litefs_fuse  --meta /var/tmp/meta --data /var/tmp/data /mnt/point   # libfuse3
build/litefs_ufuse --meta /var/tmp/meta --data /var/tmp/data /mnt/point   # wire protocol
build/litefs_cli stats|fsck|gc|ls --meta /var/tmp/meta --data /var/tmp/data
```

常用选项：`--chunk-size`（1M）、`--block-size`（64K）、`--io-threads`（8）、
`--threads`（8）、`--no-sync`、`--allow-other`、`--default-permissions`。

## 观察文件系统

`litefs_dashboard` 提供一个零依赖的页面（纯 HTML、CSS 与
`fetch()`，不含任何外部资源），展示文件系统的两个平面：

```sh
build/litefs_dashboard --meta /var/tmp/meta --data /var/tmp/data   # http://127.0.0.1:8080
```

| 面板 | 显示内容 |
| --- | --- |
| cards | 元数据版本、存活 key 数、inode 计数、逻辑字节与物理字节、容量 |
| 元数据面 | KV 计数器、目录浏览器、分页 inode 列表、原始 `INOD`/`DENT`/`SUPR` key 抽样 |
| 存储面 | chunk 几何结构、在 256 个 shard 目录上的分布、带 inode 过滤的分页 chunk 列表、对每个 chunk 按需进行 CRC32C 校验 |

页面每 1–5 秒刷新一次，并调用 `/api/summary`、`/api/dir`、
`/api/inodes`、`/api/chunks`、`/api/keys` 与 `/api/verify`；支撑这些接口的
快照最多每 1.5 s 重建一次。`--host` 和 `--port` 用于修改绑定地址
（默认仅回环地址）。

这个观察器会自己打开键值 store 和 chunk store，因此请将它指向一个
没有被其他 litefs 进程写入的文件系统；它报告的 commit、conflict 和
checkpoint 计数器属于它自己的 store 实例，其余一切都从磁盘读取。

## 基准测试

`litefs_bench`，Release 构建，AMD EPYC 9754（可见 64 核），Linux 5.4，
数据位于 `/tmp`。chunk 相关数字受 page cache 限制（storage 基准测试
不执行 fsync）；KV 与 fsync 各行才是持久化的数据。

| 组 | 测量项 | 结果 |
| --- | --- | --- |
| kv | 提交，不 fsync | 494,608 ops/s |
| kv | 只读事务 | 2.35–2.90 M ops/s |
| kv | 提交，每批次一次 fsync | 1,327 ops/s |
| kv | 8 线程，每批次一次 fsync | 5,382 ops/s |
| kv | 8 线程，单个热点 key | 17,358 ops/s (61,526 retries) |
| metadata | create / unlink（20,000 个文件） | 224,991 / 206,632 ops/s |
| metadata | lookup / getattr / 分页 readdir | 1.24 M / 1.83 M / 1.20 M ops/s |
| storage | 顺序写，每批 16 个 chunk | 4,082 MiB/s |
| storage | 顺序读，每批 16 个 chunk | 18,478 MiB/s |
| storage | 随机 4 KiB 读 / 写 | 24,961 / 24,860 ops/s |
| storage | 校验每个 chunk 的每个 block | 2,766 MiB/s |
| vfs | 写 / 读一个 128 MiB 文件 | 2,012 / 2,729 MiB/s |
| vfs | 该文件的 fsync | 0.296 s |
| vfs | create+write+read+unlink 一个 4 KiB 文件 | 11,836 files/s |
| usr | 单批次 64 × 256 KiB 写 | 26,998 ops/s (6,749 MiB/s) |
| usr | 单批次 64 × 256 KiB 读 | 61,753 ops/s (15,438 MiB/s) |
| fuse | GETATTR 往返 | 55,222 ops/s |
| fuse | READ / WRITE 4 KiB 往返 | 31,277 / 19,859 ops/s |
| fuse | READ 4 KiB，32 个在途请求 | 159,138 ops/s (621.6 MiB/s) |

FUSE 各行运行的是真实的线协议，通过 socketpair 与 `UfuseServer` 通信，
因为内核挂载需要 `CAP_SYS_ADMIN`（测量所用的沙箱无法打开 `/dev/fuse`）。
将 32 个读请求流水线化，相比逐个往返把吞吐提升 5×，这正是乱序回复路径
（out-of-order reply path）的用途所在。

## 限制

* 权限检查委托给内核（`--default-permissions`）；
  守护进程自身并不检查 mode bits。
* 文件大小缓存按挂载维护；在单个进程内大小是一致的，
  但同一目录的并发挂载之间不一致。
* 没有配额、没有快照、没有扩展属性，也没有超出内核 page cache
  通过 FUSE 所提供的范围之外的 `mmap`。
* chain storage client 是复制模型的一个可用的单进程实现，而不是网络协议；
  传输层是集群化部署需要补上的部分。
