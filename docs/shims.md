# 内核 shim（Linux / FreeBSD / NetBSD / OpenBSD / DragonFly / illumos / Haiku / Darwin / Windows x64 / ReactOS x64）+ Redox 用户态驱动

`crates/virtio-core` 只用 `no_std` Rust 实现协议与队列逻辑；每个 OS 只需要提供一个薄薄的
`HalTable` 适配层（C 代码），把平台原语映射进去：

| HAL 原语 | Linux (`shims/linux` kmod / `shims/linux-initramfs` 测试) | FreeBSD (`shims/freebsd`) | NetBSD (`shims/netbsd`) | OpenBSD (`shims/openbsd`) | DragonFly (`shims/dragonfly`) | illumos (`shims/illumos`) | Redox (`shims/redox`, 用户态) | Haiku (`shims/haiku`) | Darwin (`shims/darwin`, IOKit kext) |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| PCI config | `/sys`/`/proc` 或 port I/O | `pci_read_config`/`pci_write_config` | `pci_conf_read`/`pci_conf_write` | `pci_conf_read`/`pci_conf_write` | `pci_read_config`/`pci_write_config` | `pci_config_setup` + get/put | 用户态 `mmap`/`SYS_IOPL` | `bus_managers/pci/v1` (`get_nth_pci_info`/`read_pci_config`/`write_pci_config`) | `IOPCIDevice::configRead/Write8/16/32` |
| BAR 映射 | `mmap`/port I/O | `bus_alloc_resource_any` + `pmap_mapdev` | `x86_mem_add_mapping` | `_bus_space_map` | `bus_alloc_resource_any(RF_ACTIVE)` + `rman_get_virtual` | `ddi_regs_map_setup` | `/scheme/memory/physical@uc` | `map_physical_memory` (`B_ANY_KERNEL_ADDRESS`) | `getDeviceMemoryWithRegister()->map()` / `IOMemoryDescriptor::withPhysicalAddress()` |
| DMA | `mmap`/virtio-mmio | `contigmalloc` + `pmap_kextract` | `bus_dmamem_alloc/map/load` | `bus_dmamem_alloc/map/load` | `bus_dmamem_coherent_any` | `ddi_dma_alloc_handle` + `ddi_dma_mem_alloc` + `ddi_dma_addr_bind_handle` | `zeroed@wb?phys_contiguous` + `SYS_VIRTTOPHYS` | `create_area(B_CONTIGUOUS)` + `get_memory_map` | `IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIOMemoryPhysicallyContiguous)` |
| 时间 | `clock_gettime` | `nanouptime` + `DELAY` | `getbinuptime` + `delay` | `getmicrouptime` + `DELAY` | `getmicrouptime` + `DELAY` | `gethrtime` + `drv_usecwait`/`delay` | `clock_gettime` | `system_time`/`snooze` | `clock_get_uptime`/`IODelay` |
| 轮询线程 | 用户态循环 | `kproc_create`（16 页栈） | `kthread_create` | `kthread_create_deferred` + `kthread_create` | `kthread_create` | `ddi_taskq_create`（单 worker） | 用户态进程主循环 | `spawn_kernel_thread`（EVRP 轮询） | `kernel_thread_start`（EVRP 轮询） |
| RPC 文件操作 | POSIX | `kern_openat/preadv/pwritev/statat/getdirentries` | `vn_open/vn_rdwr/VOP_GETATTR/VOP_READDIR/vn_close` | `NDINIT+vn_open/vn_rdwr/vn_stat/VOP_READDIR/vn_close` | `fp_open/fp_pread/fp_pwrite/fp_stat/VOP_READDIR/fp_close` | `vn_openat/vn_rdwr/fop_getattr/fop_readdir/VN_RELE` | POSIX（用户态） | `_kern_open/read/write/read_dir/read_stat/unlink/remove_dir` + `load_image_etc` | `vnode_open/vn_rdwr/vnode_getattr/vnode_iterate` + `KUNCExecute` |
| EVRP 验证 | `shims/linux-initramfs/evrp_test.py` + `evcore.ko` | `shims/freebsd/evrp_test.py` | `shims/netbsd/evrp_test.py` | `shims/openbsd/evrp_test.py` | `shims/dragonfly/evrp_test.py` | `shims/illumos/evrp_test.py` | `evcore` + `fileos/evrp.py` | `shims/haiku/evrp_test.py` | `shims/darwin/evrp_test.py` |
| EVRP 能力（文件/执行/关机） | 全部 | 全部 | 全部 | 全部 | 全部 | 全部 | 全部 | 全部 | 全部 |
| 加载方式 | `insmod evcore.ko`（内核模块；`shims/linux/initramfs` 仍保留给 QEMU 自测） | `kldload evcore.ko` | `modload evcore.kmod`（MISC 模块） | 内建进 `EASYFSMOD_MP` 内核（`evcore* at pci?`） | `kldload evcore.ko` | `add_drv -i '"pci1af4,1043"' evcore` | `evcore` 可执行文件 | legacy add-on（`drivers/bin/evcore` + `drivers/dev/evcore`） | IOKit kext（`kc-builder` 组装进 boot KC，`IOPCIPrimaryMatch` 匹配） | WDM `.sys`（boot-start service / `CreateService` / 可选 INF） |

**所有 10 个 OS 的 shim 都用同一套 EVRP 协议**（`virtio_serial_pci-non-transitional` 1af4:1043 的
`fileos` 命名端口 + `virtio_rpc_init()`/`virtio_rpc_poll()`）：Linux `evcore.ko` 内核模块、
FreeBSD/NetBSD/OpenBSD/DragonFly/illumos 内核模块、Haiku add-on、Darwin IOKit kext、
Windows WDM 驱动，以及 Redox 用户态 `evcore`（`/scheme/evcore/evrp`）。host 端直接用 EVRP 帧
访问 guest 文件系统 / 执行命令 / 关机，无需任何用户态 agent。统一能力：

| 操作 | 说明 |
|---|---|
| `PING` / `INFO` / `AUTH` | 握手、OS/version/arch/ops 列表、可选共享 token |
| `FS_READ` / `FS_WRITE` / `FS_STAT` / `FS_LIST` | 文件读写（含 offset）、stat、目录列举 |
| `FS_DELETE` | 文件/递归目录删除 |
| `EXEC` / `JOB` / `EXEC_STATUS` / `KILL` | shell 或 argv 执行（cwd/env/timeout）、stdout/stderr 收集、退出码、杀进程 |
| `SHUTDOWN` | poweroff / halt / reboot |

### 共享 C 头文件 `shims/common/evcore_abi.h`

各 OS shim 只保留本平台的薄适配（PCI/BAR/DMA、VFS 回调、线程、日志）；以下内容统一定义在
`shims/common/evcore_abi.h`，不再在每个 shim 里复制：

- Rust core 的 C ABI 结构体与 `extern` 声明（`HalTable`、`FileOpsTable`、`EvrpStr`、`virtio_*`）；
- x86 直映的默认 MMIO 访问器（`ev_mmio_read8/16/32`、`ev_mmio_write8/16/32`）；
- 统一的 DMA 池在 **Rust 侧** `crates/virtio-core/src/dma_pool.rs`（所有 OS 共用：向平台原始 `dma_alloc` 回调申请 64 KiB 连续 chunk，在其内切分/对齐并回收复用空闲块，`virtio_serial_shutdown()` / `virtio_dma_pool_reset()` 时归还 chunk）；平台 C shim 只实现原始连续内存分配（`EvDmaBump` 预映射区 或 各 OS 原生 alloc/free）；
- `ev_path()` 路径拷贝；
- `ev_blk_selftest()` 统一 virtio-blk 自测（cap/blksize/read0/write/flush/readback）；
- `ev_rng_selftest()` 统一 virtio-rng 自测（两次 32 字节读取，非零且互不相同）；
- 原生 OS 设备注册：Linux kmod（`shims/linux/evcore_main.c`）把 virtio-rng 注册为 `hwrng`（`/dev/hwrng`）、virtio-input 注册为 `evdev`（`/dev/input/event0`）、virtio-balloon 注册为原生 balloon 管理 kthread（按 config `num_pages` 用 `alloc_page`/`__free_page` 做 PFN inflate/deflate，QMP `balloon`/`query-balloon` 实测 `actual` 从 536870912 降到 514445312 再回到 536870912），guest 实测通过；DragonFly（`shims/dragonfly/evcore.c`）把 virtio-input 注册为原生 `evdev`（`/dev/input/eventN`）、virtio-balloon 注册为原生 balloon kthread（`vm_page_alloczwq`/`vm_page_freezwq` 跟随 config `num_pages` 做 PFN inflate/deflate；QMP `balloon`/`query-balloon` 实测 `actual` 1073741824 -> 1058586624 -> 1073741824），guest 实测通过；OpenBSD（`shims/openbsd/evcore.c`）把 virtio-input 注册为 wscons 键盘（`evcore: virtio-input registered as wskbd (wskbd0)`、`wskbd0 at evcore1 mux 1`），guest 实测通过；OpenBSD 另把 virtio-balloon 注册为原生 balloon kthread（`uvm_pagealloc`/`uvm_pagefree` 跟随 config `num_pages` 做 PFN inflate/deflate；QMP `balloon`/`query-balloon` 实测 `actual` 4294967296 -> 4283912192 -> 4294967296，与 rng/input 同时加载无 panic），guest 实测通过；illumos（`shims/illumos/evcore.c`）把 virtio-balloon 注册为原生 balloon 内核进程（`kmem_alloc` + `hat_getpfnum(kas.a_hat)` 跟随 config `num_pages` 做 PFN inflate/deflate，`kmem_free` 释放；Windows（`shims/windows/evcore.c`）把 virtio-rng 注册为原生 CNG 熵源（`cng.sys` 的 `EntropyRegisterSource`/`EntropyProvideData`，系统线程每 100ms 读 64 字节 `virtio_rng_read` 以 `n*8` bit 注入 CNG 熵池；Darwin（`shims/darwin/evcore.cpp`）把 virtio-balloon 注册为原生 balloon 内核线程（`IOBufferMemoryDescriptor` 分配 4 KiB 物理页取 PFN 做 inflate，deflate 后 release；QMP `balloon`/`query-balloon` 实测 `actual` 2147483648 -> 2131382272（约 3931 页） -> 2147483648），并把 virtio-input 注册为原生 `IOHIKeyboard` 子类（`EvKeyboard`，`dispatchKeyboardEvent` 送 ADB 键码并同步喂 PureDarwin 的 `/dev/usb_hid_kbd` 队列；串口控制台上 QMP `send-key a`/`b` 回显 `a\x08ab`），PureDarwin guest 实测通过；guest 实测 `EntropyRegisterSource=0`、`EntropyProvideData=0`、`virtio-rng fed 64 bytes into CNG entropy pool`），并把 virtio-balloon 注册为原生 balloon 系统线程（`MmAllocatePagesForMdl` 分配物理页并用 `MmGetMdlPfnArray` 取 PFN 做 inflate，`MmFreePagesFromMdl` + `IoFreeMdl` 释放；QMP `balloon`/`query-balloon` 实测 `actual` 4294967296 -> 4294705152（64 页） -> 4294967296），guest 实测通过；QMP `balloon`/`query-balloon` 实测 `actual` 4294967296 -> 4280274944 -> 4294934528），guest 实测通过；NetBSD（`shims/netbsd/evcore.c`）把 virtio-input 重新初始化后注册为 wscons 键盘（`wskbd1 at pckbd0 mux 1`、`evcore: virtio-input registered as wskbd (wskbd1)`，需内核配置含 `wsmux`/`pckbd`/`wskbd` 并在 `EASYFSMOD` 增加 `wskbd* at pckbd? console ? mux 1`），guest 实测通过；NetBSD 另把 virtio-balloon 注册为原生 balloon kthread（`uvm_pagealloc`/`uvm_pagefree` 跟随 config `num_pages` 做 PFN inflate/deflate；QMP `balloon`/`query-balloon` 实测 `actual` 1073741824 -> 1061879808 -> 1073741824，与 rng/input 同时加载正常），guest 实测通过；FreeBSD（`shims/freebsd/evcore.c`）virtio-rng `random(4)` 源 + virtio-input `evdev` + virtio-blk `g_disk` + virtio-net `ifnet` + evio-channel EVRP 同时存在时 guest 正常启动并 EVRP 通过（`dma_pool` 多设备共享修复：不同 `HalTable::ctx` 不再互相释放 chunk）；FreeBSD（`shims/freebsd/evcore.c`）把 virtio-rng 注册为 `random(4)` 快速熵源（`VirtIO Entropy Adapter (evcore)`）、virtio-input 注册为 `evdev`（`/dev/input/event0`）、virtio-balloon 注册为原生 balloon kproc（`vm_page_alloc_noobj`/`vm_page_free` 跟随 config `num_pages` 做 PFN inflate/deflate；QMP `balloon`/`query-balloon` 实测 `actual` 1073741824 -> 1057386496 -> 1073741824，与 rng/input 同时加载无 panic），guest 实测通过；NetBSD（`shims/netbsd/evcore.c`）的 virtio-rng 注册为 `rnd(4)` 源（`rnd_attach_source` + `rnd_add_data_sync`，`virtio-rng registered as rnd(4) source (64 bytes)`）；OpenBSD（`shims/openbsd/evcore.c`）把 virtio-rng 字节经 `enqueue_randomness()` 入 `rnd(4)` 池（`virtio-rng enqueued 64 bytes into rnd(4)`）；DragonFly（`shims/dragonfly/evcore.c`）经 `add_buffer_randomness_src()` 入 `random(4)` 池（`virtio-rng added 64 bytes to random(4)`）；illumos（`shims/illumos/evcore.c`）经 `random_add_entropy()` 入内核熵池（`virtio-rng added 64 bytes to random(4)`）；Haiku（`shims/haiku/evcore.c`）在内核线程里等 `/dev/urandom` 发布后经 `bus_managers/random/controller/driver_v1` 的 `queue_randomness()` 入 Yarrow 池（`virtio-rng added 64 bytes to Haiku random(4)`）；Haiku 另把 virtio-balloon 注册为原生 balloon 线程（`vm_page_reserve_pages`/`vm_page_allocate_page`/`vm_page_free_etc` 跟随 config `num_pages` 做 PFN inflate/deflate；QMP `balloon`/`query-balloon` 实测 `actual` 1073741824 -> 1065353216 -> 1073741824），guest 实测通过；Redox（`shims/redox/src/main09.rs`）读取 64 字节后写入系统 `rand` scheme（`/scheme/rand` 的 `write` 重新播种 randd 的 ChaCha20，日志 `virtio-rng added 64 bytes to randd (write ret=64)`），以上均 guest 实测通过；Redox 另把 virtio-input 注册为原生 orbclient 事件生产者：主循环轮询 `virtio_input_read`，把 EV_KEY 译成 24 字节 `Event{code=1, a=character, b=scancode|pressed<<8}` 写入 `/scheme/input/producer`（无 inputd 时回退追加到 `/var/log/evcore-input.log`；guest 实测 QMP 发送 `ret`/`a`/`b` 后输出 `Event code=1 a=10 b=0x11c`、`a=97 b=0x11e`、`a=98 b=0x130`，prod=24）；Redox 另把 virtio-balloon 注册为原生 balloon 用户态轮询线程（`memory` scheme 分配 4 KiB 物理连续页并用 `SYS_VIRTTOPHYS` 取 PFN 做 inflate，deflate 后 munmap；QMP `balloon`/`query-balloon` 实测 `actual` 1073741824 -> 1056964608（4096 页 = 16 MiB） -> 1073741824），guest 实测通过；Darwin（`shims/darwin/evcore.cpp`）在自测后重新初始化 virtio-rng 并调用 XNU `write_random()` 注入 CSPRNG 熵池（PureDarwin 实测 `rng id=1044 ... RNG_TEST PASS` 与 `virtio-rng wrote 64 bytes to XNU random (ret=0)`；若 `IOPCIDevice` 已被 AppleVirtIO 占用则 `open(this, kIOServiceSeize, 0)` 索取后接管）；Windows 有 EvIoGpu WDDM KMDOD、Darwin 有 EvIoGpu IOFramebuffer。
- `ev_balloon_selftest()` 统一 virtio-balloon 自测（DMA 页 PFN 的真实 inflate+deflate 往返并核对 `actual` 配置字段）；
- `ev_net_selftest()` 统一 virtio-net 自测（读 MAC / link 状态并在 transmitq1 上真实发送一帧 60 字节 ARP 请求）。

各 shim 的 Makefile/构建脚本需要加 `-I../common`（Linux initramfs 已加 `-I../common`）。

## 设备驱动

core 实现 8 个标准 virtio 1.0+ 设备驱动 + 2 个私有 evio 设备（evio-channel / evio-shmem），均通过 C ABI 暴露给各 OS shim（`virtio-9p` / `virtio-scsi` / `virtio-vsock` 已从 core 删除，分别由 EVRP `FS_*` 和 evio-channel 取代）：

| 设备 | 文件 | C ABI | 说明 |
|---|---|---|---|
| virtio-serial/console (id 3) | `serial.rs` / `serial_dev.rs` / `serial_rpc.rs` | `virtio_serial_init[_pci]` / `poll` / `read` / `write` / `port` / `shutdown`，`virtio_rpc_init` / `virtio_rpc_poll` | 多 port、EVRP 文件 RPC；已接入全部 10 个 shim |
| virtio-blk (id 2) | `blk.rs` / `blk_dev.rs` | `virtio_blk_init[_pci]` / `capacity` / `block_size` / `features` / `read` / `write` / `flush` / `last_status` / `shutdown`；多实例 `virtio_blk_alloc_inst` / `init_pci_inst` / `read_inst` / `write_inst` / `flush_inst` / `capacity_inst` / `block_size_inst` / `shutdown_inst` | 3 描述符链 `[req][data][status]`，同步轮询完成；最多 4 个实例；Linux（blk-mq `/dev/evio-blkN`）、FreeBSD（GEOM `g_disk` `/dev/evio-blkN`）、NetBSD（`dk(4)` `/dev/evio-blkNd`）、OpenBSD（`struct disk` + `bdevsw` `/dev/evio-blkN`）、DragonFly（`disk_create`/`dev_ops` `/dev/evio-blkN`）、illumos（`cb_ops` 块设备 `/dev/evio-blkN`）、Haiku（legacy block hooks `/dev/disk/virtual/evio-blk/N/raw`）、Redox（v2 scheme `/scheme/disk.evio-blk`）、Darwin（IOKit `IOBlockStorageDevice` → `/dev/disk*`/`/dev/rdisk*`）已作为 OS 真实块设备注册，其余 shim 仍为自测 |
| virtio-rng (id 4) | `rng.rs` / `rng_dev.rs` | `virtio_rng_init[_pci]` / `read` / `features` / `shutdown` | 单队列（8 项）、单 device-writable 描述符（最多 64 字节/次），同步轮询完成；已接入全部 6 OS shim 并 QEMU 验证 |
| virtio-balloon (id 5) | `balloon.rs` / `balloon_dev.rs` | `virtio_balloon_init[_pci]` / `features` / `num_pages` / `actual` / `config_actual` / `inflate` / `deflate` / `shutdown` | inflateq(0) + deflateq(1) 各 8 项，PFN 数组 device-readable 提交，同步轮询完成并维护配置空间 `actual`（偏移 4）；已接入全部 6 OS shim 并 QEMU 验证 |
| virtio-net (id 1) | `net.rs` / `net_dev.rs` | `virtio_net_init[_pci]` / `features` / `mac` / `link_up` / `tx` / `rx` / `shutdown`；多实例 `virtio_net_alloc_inst` / `init_pci_inst` / `mac_inst` / `link_up_inst` / `tx_inst` / `rx_inst` / `shutdown_inst` | 12 字节 modern 头；receiveq1(0) 常驻 8 个 2 KiB RX 缓冲并自动补投，transmitq1(1) 单帧同步发送；配置空间读取 MAC/link；最多 4 个实例；Linux（`net_device` `evio-netN`）、FreeBSD（`ifnet` `evio-netN`）、NetBSD（`ifnet` `evio-net0`）、OpenBSD（`arpcom`/`ifnet` `evio-netN`）、DragonFly（`ifnet` `evio-netN`）、Haiku（legacy ethernet `/dev/net/evio-net`）、Redox（v2 scheme `/scheme/network.evio-net`，`smolnetd` 自动发现）、Darwin（IOKit `IOEthernetController` → `en0`）已作为 OS 真实网卡注册，其余 shim 仍为自测 |
| virtio-input (id 18) | `input.rs` / `input_dev.rs` | `virtio_input_init[_pci]` / `features` / `name` / `devids` / `evbits` / `absinfo` / `read` / `wait` / `shutdown` | eventq(0) 8×64B 缓冲；配置空间 select/size/data 读取 name/ids/EV_BITS/ABS_INFO；Linux/FreeBSD/NetBSD/OpenBSD/DragonFly/illumos 已验证 |
| **evio-channel (type 42, PCI 0x106a)** | `evio_channel.rs` / `evio_channel_dev.rs` / `evio_channel_rpc.rs` | `evio_channel_init[_pci]` / `features` / `state` / `connect` / `poll` / `send` / `recv` / `last_frame` / `shutdown_stream` / `shutdown`，`virtio_rpc_poll_evio` | 私有连接式通道（不是 virtio-vsock，不接 OS socket）：2 队列、32 字节帧头、`CONNECT/CONNECT_ACK/DATA/CREDIT_UPDATE/SHUTDOWN/RESET/PING/PONG`、credit 窗口；EVRP 经 `evio_channel_rpc.rs` 跑在其上；easy-hypervisor 原生实现（`[virtio.evio-channel]`）；9 个 OS 实测 `EVIO_CHANNEL_TEST PASS`；EVRP over evio-channel 在 Linux initramfs / FreeBSD / NetBSD / OpenBSD / DragonFly / illumos / Haiku / Redox / Windows 11 / Darwin 实测 `PASS`（Windows 11 复测最新 core 构建的 `evcore_x86_64.sys` + `EvCoreExec`：`/healthz` `/info` `/exec` `/put` `/get` `/list` `/rm` 全 PASS，`/rm` 后 `/get` 失败预期；Darwin：PureDarwin `/healthz` `/info` `/put` `/get` `/list` `/rm`；macOS 14 `/healthz` `/info` `/exec`） |
| **evio-shmem (type 43, PCI 0x106b)** | `evio_shmem.rs` / `evio_shmem_dev.rs` | `evio_shmem_init[_pci]` / `features` / `base` / `size` / `notify` / `sync` / `shutdown` | 私有共享内存数据面：config 给 `base/size` 的共享窗口（host mmap 并注册 KVM memory slot 32），queue 0 为 24 字节 `ShmemMsg`（`NOTIFY/ACK/SYNC`）doorbell；easy-hypervisor `[virtio.evio-shmem]`；9 个 OS 实测 `EVIO_SHMEM_TEST PASS`（RPC-over-evio 模式下各 shim 跳过 shmem，避免与 evio-channel 共享的 `dma_pool` 冲突） |
| virtio-gpu 2D (id 16) | `gpu.rs` / `gpu_dev.rs` | `virtio_gpu_init[_pci]` / `display_info` / `framebuffer_init` / `width` / `height` / `stride` / `framebuffer` / `clear` / `fill_rect` / `flush` / `shutdown` | 纯软件线性 2D framebuffer（B8G8R8A8），无 3D/virgl；GET_DISPLAY_INFO + RESOURCE_CREATE_2D + ATTACH_BACKING + SET_SCANOUT + TRANSFER_TO_HOST_2D + RESOURCE_FLUSH；Linux/FreeBSD/NetBSD/OpenBSD/DragonFly/illumos 已验证 |
| virtio-snd (id 25) | `snd.rs` / `snd_dev.rs` | `virtio_snd_init[_pci]` / `counts` / `pcm_info` / `pcm_setup` / `pcm_start` / `pcm_release` / `pcm_write` / `play_silence` / `shutdown` | controlq(0)+txq(2)；PCM_INFO/SET_PARAMS/PREPARE/START/STOP/RELEASE，txq 静音播放；Linux（原生 ALSA `snd_card_new` + `snd_pcm_new`，卡名 `evcore-snd` / `/dev/snd/pcmC1D0p`，`SNDRV_DMA_TYPE_CONTINUOUS` 托管缓冲 64 KiB，kthread 按 period 从 `runtime->dma_area` 取数据经 `virtio_snd_pcm_write` 发送并 `snd_pcm_period_elapsed`；guest 静态 `snd_test` 以 48 kHz stereo S16 写 4×256 帧，QEMU `-audiodev wav` 抓到 1554 个非零采样 → `LINUX_SND_TEST PASS`，`shims/linux/snd_test.py`）、Darwin/PureDarwin（原生 `IOAudioDevice`/`IOAudioEngine` 子类 `EvAudioDevice`/`EvAudioEngine`，48 kHz stereo S16 `IOAudioStream` + `clipOutputSamples` float→S16，轮询线程 `virtio_snd_pcm_write` + `takeTimeStamp`；PureDarwin coreaudiod 日志 `Easy Hypervisor virtio-snd started`、`client 0 left, it wrote 2560 frames`，`/bin/pcmplay` 播放 QEMU WAV 抓到 942 个非零采样 → `DARWIN_SND_TEST PASS`，`shims/darwin/snd_test.py`）；FreeBSD 15.2（原生 sound(4) PCM：`evcore_snd` 子设备，`pcm_init`/`pcm_addchan`/`pcm_register` 注册 `evcore_snd0`（`/dev/dsp0`），`evcore_snd0: virtio-snd registered as sound(4) PCM`，48 kHz stereo S16 通道 + callout 泵送 `virtio_snd_pcm_write` + `chn_intr`；guest 实测 `/dev/sndstat` 显示 `evcore_snd0: <Easy Hypervisor virtio-snd PCM> (play) default`，`cat /tmp/t.raw > /dev/dsp0` 返回 0，QEMU WAV sink 抓到 60211 个非零采样 → `FREEBSD_SND_TEST PASS`，`shims/freebsd/snd_test.py`）；NetBSD 11.1（原生 audio(4) 设备：`shims/netbsd/evcore.c` 创建带 `audiobus` 接口属性的 `evcore_snd` 伪父设备并用 `audio_attach_mi(&evsnd_hw_if, ...)` 注册 `audio* at audiobus?`，`audio_hw_if` 实现 `query_format`/`set_format`/`round_blocksize`/`commit_settings`/`halt_output`/`getdev`/`set_port`/`get_port`/`query_devinfo`/`allocm`/`freem`/`round_buffersize`/`get_props`/`trigger_output`/`trigger_input`/`get_locks`，kthread 按 blocksize 从 ring 取 PCM 经 `virtio_snd_pcm_write` 发送并回调 `audio_pintr`；`EASYFSMOD` 内核配置加入 `pseudo-device pad`、`audio* at audiobus?` 及 `pckbc0`/`pckbd*`/`wskbd*`；guest 实测 `audio0 at evcore_snd0: playback`、`audio0: slinear_le:16 2ch 48000Hz, blk 1920 bytes (10ms) for playback`、`audioctl -a` 显示 `name=Easy Hypervisor` / `config=virtio-snd`，`audioplay -d /dev/sound0 /root/t.wav` 返回 `PLAY_RC=0`，QEMU WAV sink 抓到 60211 个非零采样 → `NETBSD_SND_TEST PASS`，`shims/netbsd/snd_test.py`）；DragonFly 6.4（原生 sound(4) PCM：`shims/dragonfly/evcore.c` 以 `DRIVER_MODULE_ORDERED(evsnd, evcore, ...)` 在 evcore 之前注册 `pcm` 子设备驱动（`PCM_SOFTC_SIZE`），`pcm_register`/`pcm_addchan(PCMDIR_PLAY)`/`pcm_setstatus` + `mixer_init`（`mixer_if.h`/`channel_if.h` kobj 方法），48 kHz stereo S16 通道 + `evsnd_thread` 泵送 `virtio_snd_pcm_write` + `chn_intr`；guest 实测 `/dev/sndstat` 显示 `pcm0: <Easy Hypervisor virtio-snd PCM> (play) default`、`/dev/dsp` 与 `/dev/dsp0` 存在，`cat /tmp/t.raw > /dev/dsp` 返回 `DSP_RC=0`，QEMU WAV sink 抓到 488284 个非零采样 → `DRAGONFLY_SND_TEST PASS`，`shims/dragonfly/snd_test.py`）；illumos / OmniOS r151060（原生 audio(7D) 设备：`shims/illumos/evcore.c` 使用 `audio_dev_alloc`/`audio_dev_set_description`/`audio_engine_alloc`（`ENGINE_OUTPUT_CAP`，`AUDIO_ENGINE_VERSION`，`evsnd_engine_ops` 实现 open/close/start/stop/count/format/channels/rate/sync，48 kHz stereo S16LE）/`audio_dev_add_engine`/`audio_dev_add_soft_volume`/`audio_dev_register` 注册为 `evcore#0 Easy Hypervisor virtio-snd`，`_init` 调用 `audio_init_ops` 并保留 `evio-blk` 的 cb_ops 分发（按 minor 分流到 audio 或 blk），`newproc` 泵线程按 480 帧分片调用 `virtio_snd_pcm_write`；guest 实测 `/dev/sndstat` 显示 `0: evcore#0 Easy Hypervisor virtio-snd, 1.0 (OUTPUT)`，`/dev/dsp0 -> sound/evcore:0dsp`，OSS 写 `/dev/dsp0` 20×1920 字节返回 `PLAY_OK`，QEMU WAV sink 抓到 17583 个非零采样 → `ILLUMOS_SND_TEST PASS`，`shims/illumos/snd_test.py`）；Redox OS 0.9（原生 `/scheme/audio` 音频 scheme：`shims/redox/src/main09.rs` 的 `register_native_snd()` 在 `virtio-snd` 上完成 `virtio_snd_init_pci`/`virtio_snd_counts`/`virtio_snd_pcm_info`/`virtio_snd_pcm_setup`(32768/1920/2ch/S16/48kHz)/`virtio_snd_pcm_start`，由 `serve_audio` 线程以 v2 Sqe/Cqe 协议提供 `/scheme/audio` PCM 流（`write` 分片调用 `virtio_snd_pcm_write`、`fsync` 停/启流）与 `/scheme/audio/volume`；guest 实测串口输出 `virtio-snd registered as native Redox /scheme/audio (stream=0 48kHz stereo S16LE)` 与 `registered native /scheme/audio`，`dd if=/dev/urandom of=/scheme/audio bs=4096 count=16` 返回 `AUDIO_WR_RC=0`，QEMU WAV sink 抓到 30103 个非零采样 → `REDOX_SND_TEST PASS`，`shims/redox/snd_test.py`）；Haiku（原生 `multi_audio` 设备：`shims/haiku/evcore.c` 在 virtio-snd 0x1059 上完成 selftest 后重新初始化并按 48 kHz stereo S16LE、32768/1024 周期重新启动 PCM 流，以 `create_area` + `B_READ_AREA|B_WRITE_AREA|B_KERNEL_READ_AREA|B_KERNEL_WRITE_AREA` 分配双缓冲，实现 `multi_description`/`multi_channel_enable`/`multi_format_info`/`multi_mix_control_info`/`multi_buffer_list`/`multi_buffer_info` + `device_hooks` 并发布 `/dev/audio/hmulti/evcore/0`，`evsnd_buffer_exchange` 用 `user_memcpy` 拷贝客户端 period 并推进 `buffer_cycle`/`played_frames_count`/`played_real_time`；`evsnd_attach` 向 tx 队列预填 8 个 1024 字节 440 Hz 三角波 period；guest 串口实测 `snd streams=2 dir=0 setup=0 play=0 -> SND_TEST PASS` 与 `virtio-snd registered as native Haiku multi_audio device (/dev/audio/hmulti/evcore/0)`，用户态 multi_audio 客户端实测 `getbuf rc=0 ret_b=2 ret_c=2 ret_sz=1024`、`exchanged cycles=0` + `SND_CLIENT_DONE`，QEMU `-audiodev wav` sink 抓到 3762 个非零采样 → `HAIKU_SND_TEST PASS`；其余 OS 仍为 `SND_TEST` 自测（OpenBSD 8.0 原生 `audio(4)` 设备：`shims/openbsd/evcore.c` 在 0x1059 分支完成 virtio-snd selftest 后以 `audio_attach_mi(&evsnd_hw_if, sc, NULL, &sc->sc_dev)` 注册 `audio0 at evcore0`（`audio_hw_if` 实现 open/close/set_params/round_blocksize/halt_output/trigger_output/trigger_input/allocm/freem/round_buffersize，播放-only：`trigger_input` 返回 0 以允许 `aucat`/`ausc` 打开读写流），`evsnd_thread` 首块发出 440 Hz 立体声 S16 三角波后再从 `audio(4)` ring 取块并把每块按 ≤8180 字节分片经 `virtio_snd_pcm_write` 发送、`audio_pintr` 回报进度；guest 实测 `audio0 at evcore0`、`aucat -d -d -i /root/t.raw -f rsnd/0` 与默认 `rsnd/0` 均 `RC=0`（`/root/t.raw: stopped`），QEMU `-audiodev wav` sink 抓到 476272 个非零采样 → `OPENBSD_SND_TEST PASS`，`shims/openbsd/snd_test.py`） |

### 驱动验证矩阵（10 OS × 8 标准 virtio + 2 evio 设备 + EVRP）

core 的 8 个标准 virtio 驱动（blk/net/serial/rng/balloon/input/gpu/snd）与 2 个私有 evio 设备
（evio-channel 0x106a / evio-shmem 0x106b）在每个 OS 的 shim 中都是同一份 Rust core；
`virtio-9p` / `virtio-scsi` / `virtio-vsock` 已从 core 删除（旧矩阵作废）。`BLK/NET/RNG/BALLOON/INPUT/GPU/SND`
为 guest 内自测（各 shim 的 `blk_test.py` / `net_test.py` / `rng_test.py` / `balloon_test.py` /
`new_drivers_test.py` / `snd_test.py`）；`EVRP` 为通过 evio-channel（无 0x1043 时）或 virtio-serial
fileos 命名端口跑通 PING/INFO/FS_*/EXEC（`evrp_test.py` / `evrp_evio_test.py`）；`evio-ctrl` 为
channel 0 HELLO/CAPS 协商 + VOLUME_ADD/REMOVE、PORT_ADD/REMOVE 热插拔；`evio-shmem` 为共享窗口
映射 + doorbell（v1 窗口协议 + 批量 doorbell）。

| OS | blk | net | serial | rng | balloon | input | gpu(2D) | snd | evio-channel | evio-shmem | EVRP | evio-ctrl |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| Linux (kmod / initramfs) | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS |
| FreeBSD 15.2 | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS |
| NetBSD 11.1 | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | 自测 |
| OpenBSD 8.0 | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | 自测 |
| DragonFly 6.4 | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | 自测 |
| illumos (OmniOS r151060) | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | 自测 |
| Haiku | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | 自测 |
| Redox (userspace) | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | 自测 |
| Darwin / PureDarwin | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS |
| Windows x64 (tiny11 / WDM PnP) | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS | PASS |

合并后（`c9dc75d` 合入 `feat/darwin-gpu` 的 evio-ctrl/shmem/热插拔/GPU framebuffer）实测记录：
- Linux：`evio-shmem` v1 窗口 E2E `SHMEM_WIN_E2E PASS`（g2h/h2g ring + 批量 doorbell）、多卷热插拔
  `EVIO_VOL_E2E PASS`（VOLUME_ADD + VOLUME_REMOVE）、多端口热插拔 `EVIO_PORT_E2E PASS`
  （PORT_ADD + PORT_REMOVE）、virtio-gpu framebuffer `LINUX_GPU_DIRTY PASS`（64x32, bands=2, dirty flush）；
  `shims/linux-initramfs/{shmem_win_e2e_test,evio_volume_e2e_test,port_e2e_test}.py`。
- FreeBSD：合并后新 `evcore.ko` 实测 8 个标准设备 + evio-channel/evio-shmem attach，EVRP
  `/healthz`/`/info`/`/put`/`/get` 通过（`evio-ctrl: init=0 negotiated=1 caps=7f`）。
  修复：合并引入的 evdev `EV_KEY/EV_REL` 位图循环越界（`KEY_CNT`/`REL_CNT`）触发
  `KASSERT(code < KEY_CNT)` panic（commit `d2e79c5`）。
- NetBSD：合并后新 `evcore.kmod` 实测 RNG/BALLOON/INPUT/GPU/SND/evio-channel/EVRP 全 PASS
  （含 ehyp `[virtio.evio-channel] listen="evrp:"` 下 EVRP `/healthz`/`/info`/`/put`/`/get`）；
  修复：每个 virtio 功能分配独立 softc，避免 rng/balloon/input/gpu/snd/evio 被共用 softc 跳过（commit `444549c`）。
- OpenBSD：合并后新内建内核（含 evio/audio）实测 GPU/BALLOON/RNG/INPUT/SND 全 PASS 且完整启动；
  修复：core 纯轮询，需屏蔽 MSI-X/MSI 并禁用 INTx，否则 pc 机器上 5 个 evcore 功能与 uhci0 共享
  GSI 11 造成中断风暴，启动卡死在 `uhci_intr1`（commits `b5c628b`、`0613a92`）。
  合并后 easy-hypervisor 实测（i440fx + BIOS + `bios_rsdp_loader=true` + `[virtio.evio-channel]
  listen="evrp:"` + `[virtio.evio-shmem]`）：`evcore2 ... 106a` 打印 `EVRP RPC server running on
  evio-channel`，evio-channel/evio-shmem 两个功能附着，EVRP `/healthz` `/info`
  （`fileos-openbsd-1`）`/exec`（`OB_EVRP_OK`）`/put` `/get` 全 PASS。注意 ehyp 上必须
  `[irq] allow_msi = true`（AHCI 走 MSI）；`allow_msi=false` 时 AHCI 回退 INTx 而
  `allow_intx_fallback=false` 会让 `ahci0: unable to map interrupt` 导致启动挂起。
- DragonFly：合并后新 `evcore.ko` 实测 RNG/BALLOON/INPUT/evdev 注册 PASS；修复 evdev 位图
  越界（commit `2ac80fa`）。合并后 easy-hypervisor 实测（`[storage] controller =
  "virtio-blk-legacy"` 才能找到根盘，`[virtio.evio-channel] listen="evrp:"` +
  `[virtio.evio-shmem]`，同时加载 `sound.ko` 与 `evcore.ko`）：`evcore0 ... 106a` 打印
  `EVRP RPC server running on evio-channel`、`evcore1 ... 106b` 附着，EVRP `/healthz`
  `/info`（`fileos-dragonfly-1`）`/exec`（`DF_EVRP_OK`）`/put` `/get` 全 PASS。追加实测：`virtio-blk /dev/evio-blk0 cap=8192 bs=512`、GPU
  `gpu disp=1280x800 fb=64x32 flush=0 -> GPU_TEST PASS`、`pcm0: <Easy Hypervisor virtio-snd PCM>
  on evcore1` + `pcm0: virtio-snd registered as sound(4) PCM`、`evio-net0: MAC address
  52:54:00:12:34:57` 原生 ifnet 注册。注意 FileOS DragonFly 盘用 virtio-net 作 agent 网卡时，
  加载 evcore 接管 0x1041 会使 agent 断线（改用 e1000 或看 `/dev/console`）；同时挂多个
  evcore 功能时曾在 input 初始化处挂起，单功能/两功能组合均 PASS。
- illumos：合并后新 `evcore`（gcc-14）实测 `ILLUMOS_SND_TEST PASS`（`evcore#0 Easy Hypervisor
  virtio-snd`，`/dev/dsp0` 写入 `PLAY_OK`，WAV sink 17581 非零采样）。
- Haiku：合并后新 `evcore`（PIC core + `evcore.o` 统一 `evio-blk` 前缀）实测
  `BLK/RNG/BALLOON/INPUT/SND_TEST PASS`，`disk/virtual/evio-blk/0/raw` 与
  `/dev/audio/hmulti/evcore/0` 原生注册。合并后 easy-hypervisor 实测（`machine = "q35"` +
  `firmware = "bios"` + `[storage] controller = "ahci"` + `[display] device = "stdvga"`，
  `[virtio.evio-channel] listen="evrp:"` + `[virtio.evio-shmem]`，使用已注入新 `evcore` 的
  `haiku_c9_w/disk.raw`）：q35 可正常启动，evio-channel 建立 EVRP 会话，`/healthz` 与
  `/info`（`fileos-haiku-1`）PASS；`/put` `/exec` `/list` 在 evio-channel 上超时（尚未解决，
  QEMU 下 virtio-serial 的 EVRP 仍为 PASS）。
- Darwin：合并后的 `evcore.kext` 编译通过（`macho2kext evcore: binds=3207 relocs=3206`）；修复
  合并残留的 `char todo[160]` 重复声明（commit `d9c6764`）。
- Redox：合并后 `evcore09` 实测 BLK/RNG/BALLOON/NET/INPUT/GPU/SND PASS；easy-hypervisor 下
  EVIO_CHANNEL/EVIO_SHMEM PASS 且 EVRP `/healthz` `/info` `/exec` `/put` `/get` 全 PASS（commit `745fe97`）。
- PureDarwin：合并后新 `evcore.kext` 注入 ext4 根盘实测 BLK/RNG/BALLOON/NET/SERIAL_TEST PASS
  （`evcore: blk id=1042 ... BLK_TEST PASS`、`serial id=1043 init=0 port=1 -> SERIAL_TEST PASS`）。
  该盘上的 INPUT/GPU/SND 在挂载后卡在 `start device id=1050/1052/1059`（旧 kext 同样复现，
  非合并回归；完整全设备回归需要 kc-builder 重建 boot KC，见上文）。
- Windows：合并后 `virtio_core_x86_64.a` + `evcore_x86_64.sys` + `evio-blk.sys` / `evio-gpu.sys` /
  `evio-net.sys` / `evio-rng.sys` / `evio-snd.sys` / `evio-balloon.sys` / `evio-input.sys` 全部编译通过。

共享测试脚本：
- Linux：`shims/linux-initramfs/{shmem_win_e2e_test,evio_volume_e2e_test,port_e2e_test,evrp_evio_test}.py`
- FreeBSD/NetBSD/OpenBSD/DragonFly/illumos：各自的 `evrp_test.py`、`blk_test.py`、`rng_test.py`、
  `balloon_test.py`、`net_test.py`、`new_drivers_test.py`、`snd_test.py`
- Haiku：`shims/haiku/evcore_test.py`、`evrp_test.py`（会先删掉镜像里的两个
  `virtio_scsi.disabled`，它们会被 boot 阶段加载并抢设备）
- Darwin：`shims/darwin/evcore_test_real.py` / `evcore_test.py`
- Windows：`shims/windows/evcore_tiny11_test.py` / `evcore_reactos_test.py`
- Redox：`evcore selftest <dev>`，见下节。

virtio-blk 测试：
- Linux：`shims/linux-initramfs/blk_test.py`（QEMU q35 + `virtio-blk-pci-non-transitional`，guest 自测容量/读/写/flush/回读）→ `LINUX_BLK_TEST PASS`
- FreeBSD：`shims/freebsd/blk_test.py`（FileOS FreeBSD 盘 + 额外 virtio-blk 盘，`kldload evcore.ko` 后 dmesg 出现 `BLK_TEST PASS`）→ `FREEBSD_BLK_TEST PASS`
- NetBSD：`shims/netbsd/blk_test.py`（FileOS NetBSD 盘 + 额外 virtio-blk 盘，`modload evcore.kmod` 后 dmesg 出现 `BLK_TEST PASS`）→ `NETBSD_BLK_TEST PASS`
- OpenBSD：`shims/openbsd/blk_test.py`（内建 evcore 的 EASYFSMOD_MP 内核 + 额外 virtio-blk 盘，dmesg 出现 `BLK_TEST PASS`）→ `OPENBSD_BLK_TEST PASS`
- DragonFly：`shims/dragonfly/blk_test.py`（FileOS DragonFly 盘 + 额外 virtio-blk 盘，`kldload evcore.ko` 后 dmesg 出现 `BLK_TEST PASS`）→ `DRAGONFLY_BLK_TEST PASS`
- illumos：`shims/illumos/blk_test.py`（OmniOS builder 盘 + 额外 virtio-blk 盘，`add_drv -i '"pci1af4,1042.1af4.1100.1"' evcore` 后重启，dmesg 出现 `BLK_TEST PASS`）→ `ILLUMOS_BLK_TEST PASS`

virtio-rng 测试（`virtio-rng-pci-non-transitional`，1af4:1044；guest 自测两次 32 字节随机读取）：
- Linux：`shims/linux-initramfs/rng_test.py`（内核参数 `rng=1`，需先 `pci_unbind` 解绑内核 `virtio-pci` 驱动）→ `LINUX_RNG_TEST PASS`
- FreeBSD：`shims/freebsd/rng_test.py`（`kldload evcore.ko`，dmesg `RNG_TEST PASS`）→ `FREEBSD_RNG_TEST PASS`
- NetBSD：`shims/netbsd/rng_test.py`（`modload evcore.kmod`）→ `NETBSD_RNG_TEST PASS`
- OpenBSD：`shims/openbsd/rng_test.py`（内建 evcore 内核）→ `OPENBSD_RNG_TEST PASS`
- DragonFly：`shims/dragonfly/rng_test.py`（`kldload evcore.ko`）→ `DRAGONFLY_RNG_TEST PASS`
- illumos：`shims/illumos/rng_test.py`（`add_drv -i '"pci1af4,1044.1af4.1100.1"' evcore` + 重启）→ `ILLUMOS_RNG_TEST PASS`

virtio-balloon 测试（`virtio-balloon-pci-non-transitional`，1af4:1045；guest 对一块 DMA 页做 inflate 再 deflate 并核对 `actual`）：
- Linux：`shims/linux-initramfs/balloon_test.py`（`balloon=1`，先 `pci_unbind`）→ `LINUX_BALLOON_TEST PASS`
- FreeBSD：`shims/freebsd/balloon_test.py` → `FREEBSD_BALLOON_TEST PASS`
- NetBSD：`shims/netbsd/balloon_test.py` → `NETBSD_BALLOON_TEST PASS`
- OpenBSD：`shims/openbsd/balloon_test.py` → `OPENBSD_BALLOON_TEST PASS`
- DragonFly：`shims/dragonfly/balloon_test.py` → `DRAGONFLY_BALLOON_TEST PASS`
- illumos：`shims/illumos/balloon_test.py` → `ILLUMOS_BALLOON_TEST PASS`

virtio-net 测试（`virtio-net-pci-non-transitional`，1af4:1041；guest 读取 MAC/link 并在 transmitq1 发送一帧 60 字节广播 ARP）：
- Linux：`shims/linux-initramfs/net_test.py`（`net=1`，先 `pci_unbind`）→ `LINUX_NET_TEST PASS`
- FreeBSD：`shims/freebsd/net_test.py` → `FREEBSD_NET_TEST PASS`
- NetBSD：`shims/netbsd/net_test.py` → `NETBSD_NET_TEST PASS`
- OpenBSD：`shims/openbsd/net_test.py` → `OPENBSD_NET_TEST PASS`
- DragonFly：`shims/dragonfly/net_test.py` → `DRAGONFLY_NET_TEST PASS`
- illumos：`shims/illumos/net_test.py` → `ILLUMOS_NET_TEST PASS`

真实块/网卡注册（`virtio-blk-pci-non-transitional` 1af4:1042 与 `virtio-net-pci-non-transitional`
1af4:1041 作为 OS 存储/网络栈里的正常设备出现，而不是只做自测）：
- Linux：`shims/linux/evrp_test.py`（FileOS Linux scratch 盘启动，加载 `evcore.ko`；检查
  `/dev/evio-blk0`、`/sys/block/evio-blk0/size`、`dd` 写/读回，`evio-net0` 配 IP 后 `ping 10.0.2.2`，
  再验证 EVRP `PING/INFO/FS_WRITE/FS_READ`）→ `LINUX_EVRP_BLK_NET_TEST PASS`。
  `evcore.ko` 在 `evcore_init` 里用 `device_release_driver()` 释放 in-tree `virtio_pci`
  对 1af4:1042/1041/1043 的绑定，然后用三个 `pci_driver`（`evcore`、`evcore-blk`、`evcore-net`）
  接管；块设备用 `blk_mq_alloc_tag_set` + `blk_mq_alloc_disk` + `add_disk`，`queue_rq` 把
  READ/WRITE/FLUSH 转 `virtio_blk_{read,write,flush}_inst`；网卡用 `alloc_etherdev` +
  `register_netdev`，`ndo_start_xmit` 转 `virtio_net_tx_inst`，后台 kthread 轮询
  `virtio_net_rx_inst` 后 `netif_rx`。
- FreeBSD：`shims/freebsd/evrp_test.py` 或实测脚本（启动 FileOS FreeBSD 盘，`kldload evcore.ko`；
  `sysctl kern.disks` 含 `evio-blk0`、`dd if=/dev/evio-blk0` 写/读回，`ifconfig evio-net0` 出现并可
  收发 ICMP）→ `FREEBSD_BLK_NET_TEST PASS`。块设备用 GEOM `g_disk`：`disk_alloc` /
  `disk_create`，`d_strategy` 转 `virtio_blk_*_inst` 并 `biodone`，`d_maxsize = 128 KiB`；
  网卡用 `if_alloc(IFT_ETHER)` + `ether_ifattach`，`if_transmit` 转 `virtio_net_tx_inst`，
  后台 kthread 收包经 `if_input`（`NET_EPOCH_ENTER/EXIT` 包裹）。模块在 mountroot 前 attach，
  `evcore_thread` 必须等 `rootvnode != NULL` 再 `pwd_set_rootvnode()`。
- NetBSD：`shims/netbsd/evcore.c` 已把 1af4:1042 注册为 `dk(4)` 块设备（`evio-blk0` 伪设备 +
  `devsw_attach("evio-blk", ...)`，`/dev/evio-blk0a..p` 与 `/dev/revio-blk0a..p`，`d_strategy` 走
  `dk_strategy`，`d_diskstart` 转 `virtio_blk_*_inst`，`dk_done` 完成；`dd if=/dev/evio-blk0d`
  写/读回验证通过），1af4:1041 注册为 `ifnet` `evio-net0`（`if_attach` + `ether_ifattach`，
  `if_transmit` 转 `virtio_net_tx_inst`，后台 kthread 收包进 `if_percpuq_enqueue`）。
  注意：FileOS 所有开源 OS 的内核已重新构建为**不含任何原生 virtio 驱动**（仅保留 evcore），
  测试盘也改用 SATA/AHCI（Linux `sda2`、FreeBSD `ada0p2`、NetBSD `wd0`/`dk1`、OpenBSD
  `ahci0`/`sd0`、DragonFly `da0s1`、Haiku/Redox/Darwin AHCI/IDE）。NetBSD EASYFSMOD 配置已
  移除 `virtio* at pv?`/`virtio* at pci?` 与 `include "dev/virtio/virtio.config"`，`vioif0` 不再
  出现，`evio-net0` 与 `evio-blk0d` 独占设备；DAD 期间地址短暂 TENTATIVE 属正常
  （`sysctl -w net.inet.ip.dad_count=0` 可立即使用）。
- OpenBSD：`shims/openbsd/evcore.c` 把 1af4:1042 注册为 `struct disk` + `bdevsw[19]`
  （`evio-blk0` 块设备，`/dev/evio-blk0`；`disk_attach` + 自带 disklabel，`d_strategy` 转
  `virtio_blk_*_inst`；实测 `dd` 写/读回 `QQQQQQQQ` 通过），1af4:1041 注册为 `arpcom`/`ifnet`
  `evio-net0`（`if_attach` + `ether_ifattach` + 后台 kthread 收包，实测 `PING_OK` 通过）。
  `build-in-openbsd.sh` 的 `EASYFSMOD_MP` 已排除所有原生 virtio/vioblk/vio 驱动，并把
  `evio-blk_open/close/strategy/ioctl/dump/size` 填入 `sys/arch/amd64/amd64/conf.c` 的
  `bdevsw` 槽位 19（原型必须在 `bdevsw[]` 声明前）。
- Haiku：`shims/haiku/evcore.c` 把 1af4:1042 注册为 legacy block device
  `/dev/disk/virtual/evio-blk/N/raw`（`B_GET_DEVICE_SIZE/GEOMETRY/MEDIA_STATUS`，read/write 经内核
  缓冲 + `user_memcpy` 转 `virtio_blk_*_inst`；实测 `dd` 写/读回 `QQQQQQQQ` 通过），1af4:1041
  注册为 `/dev/net/evio-net`（`ETHER_GETADDR/GETFRAMESIZE/GET_LINK_STATE`，read/write 转
  `virtio_net_rx/tx_inst`，设备节点 `/dev/net/evio-net` 已出现）。
- DragonFly：`shims/dragonfly/evcore.c` 把 1af4:1042 注册为 `disk_create` + `dev_ops`
  （`evio-blk0`，`d_strategy` 经 `bkvasync` 转 `virtio_blk_*_inst`；实测 `dd` 写/读回
  `QQQQQQQQ` 通过），1af4:1041 注册为 `ifnet` `evio-net0`（`if_alloc(IFT_ETHER)` +
  `ether_ifattach` + rx kthread；实测 `PING_OK` 通过）。注意每个 PCI function 必须有独立
  softc（`device_get_softc`），不能用全局单例。

### Redox 用户态驱动 shim（`shims/redox`）

Redox 的驱动是用户态进程，`shims/redox` 是一个链接共享 Rust core 的 Rust 可执行文件 `evcore`：

- PCI 配置空间：`SYS_IOPL`（110，root）后用 0xCF8/0xCFC 端口 I/O 扫描并读写；
- BAR 映射：`/scheme/memory/physical@uc` + `mmap(MAP_SHARED)`；
- DMA：`/scheme/memory/zeroed@wb?phys_contiguous` + `mmap(MAP_PRIVATE)` + `SYS_VIRTTOPHYS`（949）；
- `evcore` 既可作为 scheme 服务运行（`Socket::create()` + 通过 `INIT_NOTIFY` 把 root capability
  交给 init，按 unit 的 `type = { scheme = "evcore" }` 注册到 namespace），也可从 shell 直接
  `evcore` 或 `evcore selftest [blk|rng|balloon|net|serial|input|gpu|snd|evio|evioshm]` 运行自测；
- 自动扫描 `1af4:1040..107f` 的所有 virtio PCI 设备，调用 core 的
  `virtio_{blk,rng,balloon,net,serial,input,gpu,snd}_init_pci` / `evio_channel_init_pci` / `evio_shmem_init_pci` 并跑统一自测。
- 同时把 virtio-blk 注册为真实 v2 scheme `/scheme/disk.evio-blk`（目录 + `0` 整盘节点，实现
  Open/Close/Read/Write/Fsize/Fstat/Fstatvfs/Fpath/Fsync/Fcntl/Fevent/Cancel，经
  `virtio_blk_*_inst` 读写），把 virtio-net 注册为 `/scheme/network.evio-net`（`mac` 节点 +
  根节点数据帧，经 `virtio_net_*_inst` 收发）；`smolnetd` 会自动发现 `network.evio-net`。
  共享 core/DMA pool 用全局 `CORE_LOCK` + thread-local `CUR_PCI` 串行化。

```sh
cd shims/redox && REDOXLIBS=/path/to/redoxlibs ./build.sh   # -> ./evcore
```

验证（Redox OS 0.9 FileOS 镜像 + 同一份 `evcore09` 二进制，root 运行 `evcore selftest <dev>`）。
合并后实测（2026-12-28，使用 redox-support 配套 relibc sysroot 重新链接 `evcore09`）：
`BLK_TEST PASS`、`RNG_TEST PASS`、`BALLOON_TEST PASS`、`NET_TEST PASS`、`INPUT_TEST PASS`、
`GPU_TEST PASS`（`virtio_gpu_framebuffer_init_noscanout` 避免抢占 Redox 自己的显示）、
`SND_TEST PASS`；easy-hypervisor 下 `EVIO_CHANNEL_TEST PASS`（`feats=0x100000000 state=2
send=17 recv=17 data="evcore-evio-hello"`）、`EVIO_SHMEM_TEST PASS`（`base=0xcf000000
size=16777216 notify=0`）；EVRP 经 easy-hypervisor `[virtio.evio-channel] listen="evrp:"` 实测
`/healthz`、`/info`（`fileos-redox-1`）、`/exec`、`/put`、`/get` 全部 PASS（`EVRP server running
on evio-channel`）。`SERIAL_TEST` 在 QEMU 命名端口未连接时返回 FAIL（core 等待 host 发送
PORT_OPEN；Redox 经 evio-channel 提供 EVRP，不再依赖 virtio-serial）。
注意：`evcore`（`main.rs`，新版 relibc + 独立 scheme 服务）需要较新的 Redox 内核；Redox 0.9
镜像使用 `evcore09`（`main09.rs`，已补 INPUT/GPU/SND 自测，commit `745fe97`）。

### Haiku 内核驱动 shim（`shims/haiku`）

Haiku 驱动采用 legacy add-on 模型（`api_version` / `init_hardware` / `init_driver` /
`uninit_driver` / `publish_devices` / `find_device` + `device_hooks`），`evcore` 的 `HalTable`：

- PCI 枚举与配置空间：`bus_managers/pci/v1` 模块的 `get_nth_pci_info` / `read_pci_config` /
  `write_pci_config`；
- BAR MMIO：`map_physical_memory(..., B_ANY_KERNEL_ADDRESS, ...)`；
- DMA：`create_area(B_CONTIGUOUS)` + `get_memory_map()` 取物理地址；
- 时间：`system_time()` / `snooze()`。

`init_driver()` 扫描 `1af4:1040..107f`，调用共享 core 的 `virtio_{blk,rng,balloon,net,serial,input,gpu,snd}_init_pci` / `evio_channel_init_pci` / `evio_shmem_init_pci`
并跑统一自测，结果通过 `dprintf()` 输出并作为 `/dev/evcore` 设备节点（`cat /dev/evcore`）。
找到带命名端口的 virtio-serial 设备时，`evcore` 还会在端口上启动共享 EVRP RPC server
（`virtio_rpc_init` + `spawn_kernel_thread` 轮询 `virtio_serial_poll`/`virtio_rpc_poll`），
`EXEC` 通过 `/tmp/evcore-sh-*` 脚本 + 输出/退出码文件实现（Haiku `/bin/sh` 不依赖继承 fd、
不使用子 shell），`KILL` 用 `kill_team`，`SHUTDOWN` 用 `system_shutdown`。

不需要 Haiku 工具链：`clang -target x86_64-unknown-haiku` 编译 C shim，Rust core 以
`relocation-model=pic` 编译后用 `ld.lld -r` 合并，最终用 `ld.lld -shared` 链接一个带
`KERNEL_BASE` 版本符号的 `kernel.so` stub（与 Haiku 自己的 add-on 链接方式一致）。

```sh
cd shims/haiku && HAIKU_HEADERS=/path/to/haiku/headers ./build.sh   # -> ./evcore
```

验证（Haiku scratch 盘 + virtio-blk/rng/balloon/net/serial/input/gpu(2D)/snd，agent 内
`cat /dev/evcore`）：`BLK/RNG/BALLOON/NET/SERIAL/INPUT/GPU/SND_TEST PASS`；
合并后实测 `virtio-blk disk/virtual/evio-blk/0/raw cap=8192 -> real block device`、
`virtio-snd registered as native Haiku multi_audio device (/dev/audio/hmulti/evcore/0)`。
EVRP 端到端（`shims/haiku/evrp_test.py`）：`HAIKU_EVRP_TEST PASS`（PING/INFO/FS_WRITE/READ/STAT/LIST、
EXEC+JOB、argv+cwd、FS_DELETE）。
注意镜像里 `add-ons/kernel/boot/virtio_scsi.disabled` 和 `busses/scsi/virtio_scsi.disabled`
仍会被 boot 阶段加载并抢占 1af4:1048（表现为启动停在 Haiku logo 且 agent 不回来），
测试前需要删除这两个文件（测试脚本已处理）。

### Darwin / PureDarwin IOKit kext shim（`shims/darwin`）

PureDarwin 没有 DriverKit 运行时（镜像里只有 91 个 `.kext`，没有 `.dext`、没有
`SystemExtensions.framework`，`DriverKit.framework` 只有非 Apple-ABI 的头文件），所以 Darwin 侧是
一个绑定 `IOPCIDevice` 的 IOKit kext（`org.easydev.driver.evcore`，`IOPCIPrimaryMatch`
`1af4:1040..107f`，默认 match category、`IOProbeScore 100000`，独占设备）：

- PCI 配置空间：`IOPCIDevice::configRead/Write8/16/32`；
- BAR MMIO：`getDeviceMemoryWithRegister()->map()`，失败时探测 BAR 大小后用
  `IOMemoryDescriptor::withPhysicalAddress()` 映射；
- DMA：`IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
  kIODirectionInOut | kIOMemoryPhysicallyContiguous, ...)` + `getPhysicalAddress()`；
- 时间：`clock_get_uptime()` / `IODelay()`。

`Evcore`（1043）启动 EVRP；`EvioBlkDriver`（1042）注册真实 `IOBlockStorageDevice`（`/dev/disk*`、
`/dev/rdisk*`，整块读走 `virtio_blk_*_inst`）并挂载 `EvioBlkDisk`；`EvioNetDriver`（1041）注册真实
`IOEthernetController`（`en0`，`getHardwareAddress`/`outputPacket`/定时轮询 `virtio_net_rx_inst`）。
core/DMA pool 用 `IORecursiveLock` + 全局 DMA 表 + `sCurPci` 串行化；EVRP 轮询线程同样持锁。
自测/注册信息用 `IOLog()` 输出并镜像到 COM1（`EVCORE_REPORT_BEGIN..END`），COM1 写入由
`IOLockAlloc()` 分配的锁串行化。

构建不需要 Xcode：用 `clang++ -target x86_64-apple-darwin -fapple-kext` 编译 shim，
`ld64.lld` 链接，再由 `macho2kext.py` 转换成真实 IOKit kext 的 Mach-O 格式
（`MH_KEXT_BUNDLE`，`LC_DYSYMTAB` 的 external/local relocation 表；把 lld 的
bind/rebase opcode 流翻译成经典重定位，去掉 `LC_DYLD_INFO_ONLY`/`LC_BUILD_VERSION`/
`LC_FUNCTION_STARTS`/`LC_DATA_IN_CODE`/`LC_LOAD_DYLIB`、lazy stub 的 indirect symbol
table 和未绑定的未定义符号如 `dyld_stub_binder`）。`kmod_info.c` 里提供 kext 不能链接的
两个 libSystem 符号：空操作 `___cxa_atexit` 和用 `vfmadd213sd` 实现的 `fma`。
Rust core 用自定义 `x86_64-apple-macosx` target spec（`shims/darwin/darwin-kernel.json`）
+ `-Z build-std` 编译。

```sh
cd shims/darwin && DARWIN_SDK=/path/to/MacOSX.sdk ./build.sh   # -> ./evcore.kext
```

加载方式：PureDarwin 用 `kc-builder`（`github.com/PureDarwin/kc-tools`）以 `-kext` 加入
boot kernel collection（或把 bundle 放到 `/System/Library/Extensions/evcore.kext`）；`build.sh`
同时保留 `evcore.bundle`（原始 MH_BUNDLE，含 dyld bind/rebase 流）供 `kc-builder` 使用，
`evcore.kext`（`macho2kext.py` 转换的 MH_KEXT_BUNDLE + `LC_DYSYMTAB` 经典重定位）供 OpenCore；
`kc-builder` 不处理 `LC_DYSYMTAB` 的 external/local relocation 表，只解释 dyld bind/rebase 流，
所以给 `kc-builder` 的必须是 `evcore.bundle`，否则 `kmod_info.start/stop` 会保持未重定位的
image-relative 值。真实
macOS 14 由 OpenCore 的 `Kernel/Add` 注入 boot KC（SIP 开启时 `kmutil load -p` 未签名 kext
会返回 `KMErrorDomain Code=27`，需要用户批准）。kext 的 personality 使用默认
`IOMatchCategory`（不要自定义，否则和系统 `AppleVirtIO` 同时匹配会互相破坏队列）；
`IOPCIPrimaryMatch` 只匹配 modern ID `0x1040..0x107f`，transitional 设备留给系统驱动。
blk 自测写第 8 扇区，只对 ≤16 MiB 的 scratch 盘执行（更大的盘输出 `BLK_TEST SKIP`）。
报告同时镜像到 COM1（`EVCORE_REPORT_BEGIN..END`）。

EVRP：发现带命名端口的 virtio-serial（1af4:1043）时，`start()` 会 `virtio_rpc_init()` 并
`kernel_thread_start()` 一个轮询线程；`HalTable`/`BarMap` 常驻，EVRP 期间不释放 BAR 映射和
DMA 缓冲。文件操作用 `vnode_open/vn_rdwr/vnode_getattr/vnode_iterate(vnode_getparent)`，`EXEC`
通过 `KUNCExecute` 运行 `/tmp/evcore-sh-*` 脚本（stdout/stderr/rc/pid 写文件，`d_proc_poll`
读文件并用 `proc_find` 判活），`KILL` 通过脚本 `kill -9`，`FS_DELETE` 通过脚本 `rm`，`SHUTDOWN`
调用 `IOPMrootDomain::restartSystem/shutdownSystem`。kext 必须使用默认 `IOMatchCategory`
（不能自定义），否则系统自带的 Apple virtio 驱动也会匹配并重编程同一个 virtio 队列；
`shims/darwin/evrp_test.py` 在真实 macOS 14 上验证 `MAC_EVRP_TEST PASS`。

kext 链接：core 的 `-bundle` 链接使用新 `libvirtio_core.a`，并附一个极小的 `libkmod_stub.c`
提供 `_start`/`_stop`/`OSKextGetCurrent*`（旧 kext 用 `-undefined dynamic_lookup` 链接，
新驱动的符号会留成未解析，加载后首调用即崩溃）；`evcore_test_real.py` 支持
`EVCORE_OLDONLY=1` 只挂旧五项，`EVCORE_EXTRA=input,gpu,snd` 按需挑新设备。

验证（真实 macOS 14 + OpenCore 注入，另挂全部 modern non-transitional scratch 设备，读 COM1）：
`BLK/RNG/BALLOON/NET/SERIAL/INPUT/GPU/SND_TEST PASS`（逐项跑
`shims/darwin/evcore_test_real.py` 的 `EVCORE_EXTRA`）。PureDarwin 盘走 AHCI 启动的
旧测试脚本 `evcore_test.py` 仍保留。

重命名后各 OS shim 构建回归（`evio_blk`/`evio_net`/`evio_gpu` 符号与设备名）：
- FreeBSD 15.2 kmod 在 Linux 上用 FreeBSD clang 重新编译（`evcore.c` + 新 `virtio_core_kmod.o`），
  `nm` 确认 `evio_blk_open/strategy/close`、`evio_net_init` 等符号；guest（AHCI 启动）实测
  `evcore0: virtio-blk /dev/evio-blk0 cap=8192 bs=512 inst=0`、`evio-net0: Ethernet address:
  52:54:00:12:34:56`、`virtio-rng registered as random(4) source`、`virtio-input registered as
  evdev`、`virtio-balloon registered as native balloon device`、`EVIO_CHANNEL_TEST PASS`、
  `EVRP server running on evio-channel`（EVRP `/healthz`、`/info` 返回 `fileos-freebsd-1`）。
- NetBSD 11.1 `evcore.kmod` 用 NetBSD tooldir 重新编译（同时修复 `evcore_attach` evio 分支
  `return 0` in void 警告），guest 加载后 `virtio-rng registered as rnd(4) source (64 bytes)`、
  `virtio-balloon registered as native balloon device`、`virtio-input registered as wskbd
  (wskbd1)`、`RNG/BALLOON/INPUT_TEST PASS`。
- DragonFly 6.4 kmod 在 DragonFly 6.4.2 builder 中重新编译（`evcore.o` + `virtio_core_kmod.o`，
  `ld -r`），`nm` 确认 `evio_blk_*` 符号。
- OpenBSD 8.0 内建内核在 OpenBSD builder 中重新编译（`build-in-openbsd.sh` 改名后的
  `evio_blk_*` bdevsw 槽位），产出 `bsd` 含 `evio-blk`/`evio-net` 设备名。
- illumos 用 gcc-14 重新编译 `evcore` 与 `evio_net` 两个 kmod（`ld -ztype=kmod`），符号/字符串
  含 `evio_blk`/`evio_net`。
- Haiku 用 clang `-target x86_64-unknown-haiku` + 新 core 重新编译 add-on，通过 `bfs_shell`
  写入镜像后实测：`evcore: virtio-blk disk/virtual/evio_blk/0/raw cap=8192 -> real block
  device`、`RNG_TEST PASS` + `virtio-rng added 64 bytes to Haiku random(4)`、`BALLOON_TEST PASS`
  + `virtio-balloon registered as native balloon device`、`INPUT_TEST PASS`、`GPU_TEST PASS`。
  Haiku virtio-snd 原生 multi_audio 注册与播放实测：`snd streams=2 dir=0 setup=0 play=0 ->
  SND_TEST PASS`、`virtio-snd registered as native Haiku multi_audio device
  (/dev/audio/hmulti/evcore/0)`，multi_audio ioctl 客户端 `getbuf rc=0 ret_b=2 ret_c=2
  ret_sz=1024`、`SND_CLIENT_DONE`，QEMU WAV sink 3762 个非零采样（470Hz 内 440Hz 三角波）。

PureDarwin 全设备回归（`evcore.bundle` 经 `kc-builder` 重新组装进 boot KC，QEMU q35 + OVMF +
virtio-blk/rng/balloon/keyboard/serial 同时挂载）实测：`evio-blk0: /dev/evio-blk0 cap=8192 block=512`
（`IOMediaBSDClient: media=Easy Hypervisor evio-blk Media -> disk1`）、`RNG_TEST PASS` +
`virtio-rng wrote 64 bytes to XNU random (ret=0)`、`INPUT_TEST PASS` + `virtio-input registered as
native IOHIKeyboard`（QMP `send-key a`/`b` 串口回显 `a\x08ab`）、`BALLOON_TEST PASS` +
`virtio-balloon registered as native balloon device`（QMP `balloon`/`query-balloon` 实测
`actual` 2147483648 -> 2142924800 -> 2138075136，逐页 inflate；恢复中）、`SERIAL_TEST PASS`。
同时修复：`virtio_serial_shutdown()` 不再重置全局 `dma_pool`（其他设备共用同一池，原先会把
virtio-serial 启动后已分配的 evio-blk/rng/input/balloon DMA chunk 提前释放，导致
`BlkState::submit` 在首次块 I/O 时 page fault panic）。

## 构建

### Rust core（各平台共用）

内核模块加载器（FreeBSD `link_elf_obj`、NetBSD `kobj`、DragonFly `link_elf_obj`、illumos `krtld`）都只支持有限的 x86-64 relocation 且没有 GOT/PLT，所以 core 用
`-C relocation-model=static -C code-model=kernel` 编到一个裸机 target，再用 `ld.lld -r` 和
nightly `build-std` 的 `core`/`compiler_builtins` 链接成单个可重定位对象（只剩
`memcpy/memmove/memset` 未定义，由内核导出）：

```sh
cd shims/<os> && ./build-rust.sh      # -> virtio_core_kmod.o
```

需要 nightly 工具链 + `rust-src` 组件和 `ld.lld`。

### FreeBSD kmod

需要一个与目标内核完全匹配的 FreeBSD 15.2 源码树和内核构建目录（`KERNBUILDDIR`，提供
`opt_*.h` 和生成的 `bus_if.h`/`device_if.h`）：

```sh
bmake -m $SRC/share/mk SRCTOP=$SRC SYSDIR=$SRC/sys KERNBUILDDIR=$OBJ \
      MACHINE=amd64 MACHINE_ARCH=amd64 BLOB_OBJS=$PWD/virtio_core_kmod.o all
```

### NetBSD kmod（MISC 模块）

NetBSD 11.1 EASYFSMOD 内核已内置 `virtio_pci`（匹配 0x1040..0x107f）和 `viocon`，无法通过
`config_detach()` 驱逐（返回 EOPNOTSUPP/EBUSY），所以 shim 是 `MODULE_CLASS_MISC` 模块：加载时
用 `pci_find_device1()` 查找 1af4:1043，禁用其 MSI-X 后直接接管设备。64-bit BAR4 超过 4GiB，
`pci_mapreg_map`/`bus_space_map` 的 extent 拒绝映射，改用 `x86_mem_add_mapping()`（内部
`uvm_km_alloc` + `pmap_kenter_ma`）。

```sh
make -f shims/netbsd/Makefile N=/disks/easyfsmod/kbuild/netbsd   # -> evcore.kmod
```

### OpenBSD（内建内核驱动）

OpenBSD 8.0 没有可加载模块机制，所以 shim 以普通 `evcore* at pci?` 驱动编入 EASYFSMOD_MP
内核。`evcore_match()` 返回 2 以优先于通用 `virtio_pci`（返回 1，匹配 0x1040..0x107f）。
`kthread_create` 在 autoconf 阶段不安全，改用 `kthread_create_deferred()`。VFS 调用需
`KERNEL_LOCK()`，且 `vn_rdwr` 必须由调用者持 vnode 锁（`IO_NODELOCKED` 会 panic）。

```sh
# 在 OpenBSD 8.0 builder VM 中（/usr/src/sys 已解包）：
sh shims/openbsd/build-in-openbsd.sh /tmp/virtio_core_kmod.o /tmp/evcore.c
# -> /usr/obj/sys/arch/amd64/compile/EASYFSMOD_MP/bsd（替换 FileOS 盘的 /bsd）
```

### Windows x64 / ReactOS x64（WDM 驱动 `evcore.sys`，仅 64 位）

单个 PE32+ WDM 驱动 `evcore_x86_64.sys`（Rust core 静态链接，只 import `ntoskrnl.exe` 与
`HAL.dll`）。`HalTable` 用 WDM 原语实现：PCI config 用 `HalGetBusDataByOffset`/
`HalSetBusDataByOffset`（ReactOS 启动早期 PCI 总线 handler 未注册时回退到 CF8/CFC port I/O），
BAR 用 `MmMapIoSpace(MmNonCached)`，DMA 用 `MmAllocateContiguousMemory` +
`MmGetPhysicalAddress`（<4 GiB），时间用 `KeQueryPerformanceCounter`/
`KeStallExecutionProcessor`。报告写到 `\SystemRoot\evcore-report.txt`（早期启动回退到
`X:\evcore-report.txt`）并同步镜像到 COM1（0x3F8）。

要点：
- 链接 `--subsystem native --entry DriverEntry --image-base=0x400000`：FreeLoader 会把
  image base 截断成 32 位，`0x140000000` 无法加载；`0x400000` 在 Windows 与 ReactOS 都可用。
- ReactOS x64 的 PnP 在内核启动后异步分配 BAR；`DriverEntry` 若发现 BAR 未分配，用
  `PsCreateSystemThread` 等待后再跑自测。热插拔设备未分配的 BAR 放在私有高地址 MMIO 窗口
  （`0xfd000000 + slot*0x10000`），不依赖 BAR-size 探测写 config。
- 不要用 `DbgPrint`/`ev_log`：ReactOS x64 调试内核在 COM1 上会递归进入 KD；报告直接写 COM1。

```sh
cd shims/windows && ./build.sh                    # -> evcore_x86_64.sys
EVSIGN_CERT=cert.pem EVSIGN_KEY=key.pem ./build.sh  # Authenticode 签名（testsigning）
```

测试：
- Windows x64（WinPE）：`shims/windows/evcore_test.py`（重制 WinPE ISO，SYSTEM hive 用 `reged`
  注册 boot-start service，BCD 开 testsigning，自签名 `.sys`，挂 blk/rng/balloon/net/serial，
  读报告）→ `WIN_EVCORE_TEST PASS`（五项自测全 PASS）。
- Windows EVRP（virtio-serial EVRP server，1af4:1043 + `virtserialport,name=fileos`）：
  `shims/windows/evrp_test.py`（安装签名驱动、testsigning 重启、`sc start evcore` 后测
  PING/INFO/FS_*/EXEC/JOB）
- Windows 11 x64 新驱动：`shims/windows/evcore_tiny11_test.py` 默认挂上 input/gpu/snd 等 modern
  scratch 设备，期望 `INPUT/GPU/SND_TEST PASS`（`EVCORE_OLDONLY=1` 可只跑旧五项）。
- ReactOS x64：`shims/windows/evcore_reactos_test.py`（ReactOS 0.4.17-dev x64 boot CD Live 镜像，
  `evcore.sys` 作为 boot-start service；FreeLoader 不能带 virtio-blk 盘启动，所以 rng/balloon/
  net/serial 开机直接挂，blk 在 QEMU 启动约 12.5 s 后用 QMP 热插拔（LiveImg 入口不在 COM1 打
  内核 banner，故按时间点热插拔；`evcore.sys` 的 BAR 分配代码负责给它分配 BAR）；从 COM1 读报告）→
  `REACTOS_EVCORE_TEST PASS`（`RNG/BALLOON/NET/SERIAL/BLK_TEST PASS`；ReactOS 1586 实测
  `rng id=1044 ... RNG_TEST PASS`、`balloon ... BALLOON_TEST PASS`、`virtio-balloon registered as native balloon device`、
  `net id=1041 ... NET_TEST PASS`、`serial id=1043 ... SERIAL_TEST PASS`、
  `blk id=1042 init=0 cap=8192 blksize=512 feats=0x130000044 read0=512 write=512 flush=0 readback=512 data=BLK-WRITE-TEST-WINDOWS-O -> BLK_TEST PASS`）；
  扩展设备（`EVCORE_ROS_EXTRA=1` 默认开启）同时挂 virtio-keyboard / virtio-gpu / virtio-sound，COM1 报告实测
  `input id=1052 name="QEMU Virtio Keyboard" has_key=1 feats=0x130000000 -> INPUT_TEST PASS`、
  `gpu id=1050 disp=1280x800 fb=64x32 flush=0 -> GPU_TEST PASS`、
  `snd id=1059 streams=2 dir=0 setup=0 play=0 -> SND_TEST PASS`（8 个标准 virtio 设备自测全 PASS；ReactOS 无 VHF/IOAudio 框架，input/snd 仍为自测）。
  PureDarwin 全设备回归（`/tmp/pd_full_test.py`，QEMU `pd_renamed.raw`）：`evio-blk0 /dev/evio-blk0 cap=8192 block=512`、`RNG_TEST PASS`（`virtio-rng wrote 64 bytes to XNU random (ret=0)`）、`BALLOON_TEST PASS`（native balloon，QMP `actual` 2147483648 → 2142887936）、`INPUT_TEST PASS`（native IOHIKeyboard，QMP send-key `a`/`b` 回显 `a\x08ab`）、`SERIAL_TEST PASS`；evio-channel/evio-shmem/EVRP 在 PureDarwin 上经 easy-hypervisor 运行时卡在 `rooting via boot-uuid`（AHCI/NVMe/virtio-scsi 均未枚举出根盘，QEMU 正常），属 easy-hypervisor 存储兼容性阻塞。
- Windows 11 x64（真实 tiny11core 发布盘，`10.0.26200.6584`）：
  `shims/windows/evcore_tiny11_test.py`（盘内自带 `easyvm-agent` 作为 boot service 反连
  `172.30.0.1:47590`；第一阶段开 testsigning、把测试 CA 加进 Root/TrustedPublisher、推送
  `osslsigncode` 签名的 `evcore.sys`、`sc create evcore`，然后 `shutdown /r` 在同一台 VM 内
  重启；第二阶段 `sc start evcore`，读 `\Windows\evcore-report.txt` 与 COM1 镜像）→
  `WIN_TINY_EVCORE_TEST PASS`（五项自测全 PASS）。注意必须等重启使 testsigning 生效后再
  `sc start`，否则会得到错误 577（签名无法验证）。

### DragonFly kmod

DragonFly 6.4 的内置 `virtio_pci` 只匹配 0x1000..0x103F，不匹配 0x1043，所以 shim 用标准
`DRIVER_MODULE(evcore, pci, ...)` 注册即可。在 DragonFly builder VM 中（`/usr/src` 与
`/usr/obj/usr/src/sys/EASYFSMOD64` 已存在）：

```sh
make KERNBUILDDIR=/usr/obj/usr/src/sys/EASYFSMOD64 WERROR=   # -> evcore.ko
```

### illumos 驱动

在 illumos/OmniOS 环境用 GCC 编译链接。**必须**带内核 ABI 选项
`-mcmodel=kernel -mno-red-zone -mno-mmx -mno-sse -mno-sse2 -msoft-float`（否则 GCC 会生成
XMM 指令，内核栈未 16 字节对齐且 CR0/CR4 禁 SSE，会触发 #GP 挂死）：

```sh
make CC=/opt/gcc-14/bin/gcc LD=/usr/bin/ld evcore
# -> evcore（ELF64 REL，OSABI Solaris）
```

## 运行测试

每个 shim 目录下都有 `load_and_test.py`（QEMU q35 + FileOS 对应 OS 盘 +
`virtio-serial-pci-non-transitional`），验证 PING、INFO、FS_STAT、FS_READ、FS_WRITE + 回读、
FS_LIST、缺失文件错误码、SHUTDOWN：

```sh
python3 shims/freebsd/load_and_test.py      # -> FREEBSD_RPC_TEST PASS
python3 shims/netbsd/load_and_test.py       # -> NETBSD_RPC_TEST PASS
python3 shims/openbsd/load_and_test.py      # -> OPENBSD_RPC_TEST PASS
python3 shims/dragonfly/load_and_test.py    # -> DRAGONFLY_RPC_TEST PASS
python3 shims/illumos/load_and_test.py      # -> ILLUMOS_RPC_TEST PASS
```

## bring-up 注意事项

- FreeBSD：64-bit BAR（virtio-pci 的 BAR4）低 32 位和高 32 位是同一个资源，不能对高半部分再
  调 `bus_alloc_resource_any`（会把高位地址当成独立 BAR 覆盖）。BAR 映射用 `pmap_mapdev`。
- FreeBSD：`kern_pread`/`kern_pwrite` 固定用 `UIO_USERSPACE`，内核模块必须自己组 `struct uio`
  （`UIO_SYSSPACE`）调用 `kern_preadv`/`kern_pwritev`。
- Rust core 的 `RpcServer` 约 740 KiB 缓冲区不能放内核栈；core 已把全部大缓冲区放在结构体 /
  `.bss`（`RpcServer::init_in_place`），内核线程仍建议给 16 页栈。
- NetBSD：MISC 模块用 `pci_find_device1()` 自行查找设备；64-bit BAR4 用 `x86_mem_add_mapping()`；
  加载前需禁用设备 MSI-X（`PCI_MSIX_CTL` bit 15）。
- OpenBSD：shim 必须编入内核（无 kmod）；`evcore_match()` 返回 2 抢在 `virtio_pci` 前；
  `kthread_create_deferred()` 延后建线程；`vn_rdwr` 不能传 `IO_NODELOCKED`（调用者需持锁，
  `ev_open()` 中已 `VOP_UNLOCK`，所以传 0 让 `vn_rdwr` 自己加锁）；VFS 调用需 `KERNEL_LOCK()`。
- DragonFly：`virtio_pci` 只匹配 0x1000..0x103F，0x1043 空闲；`bus_dmamem_coherent_any` 分配
  连续 DMA；`VOP_READDIR_FP` 需要 `struct file *`（由 `fp_open` 得到）。
- illumos：`devfsadm` 与 `add_drv` 可能并发调用 `attach()`，需要互斥锁并在已 attach 时直接
  返回成功；poll 线程停止用 `condvar` + `stopped` 标志，不能用会被 `bzero` 清零的字段。
  `vn_openat` 参数不同（用 `vn_open`）；PCI command 需使能 Bus Master + Memory Space
  （`0x0006`），同时屏蔽 legacy INTx（bit 10）和 MSI/MSI-X（polled core 不装中断处理）。
- 设备 id：`virtio-serial-pci-non-transitional` 是 `0x1043`（`0x1040 + 3`），
  `virtio-rng-pci-non-transitional` 是 `0x1044`（`0x1040 + 4`），
  `virtio-balloon-pci-non-transitional` 是 `0x1045`（`0x1040 + 5`），
  `virtio-net-pci-non-transitional` 是 `0x1041`（`0x1040 + 1`）；
  `add_drv -i '"pci1af4,1043"'` / `-i '"pci1af4,1041.1af4.1100.1"'` /
  `-i '"pci1af4,1044.1af4.1100.1"'` / `-i '"pci1af4,1045.1af4.1100.1"'`。
- Linux initramfs：内核 `virtio-pci` 驱动会先绑定现代 virtio 设备，Rust core 直接访问 common
  config 前必须写 `/sys/bus/pci/drivers/virtio-pci/unbind` 解绑，否则读到的 feature 全为 0。
