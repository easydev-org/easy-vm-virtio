# 非 Linux 内核 shim（FreeBSD / illumos）

`crates/virtio-core` 只用 `no_std` Rust 实现协议与队列逻辑；每个 OS 只需要提供一个薄薄的
`HalTable` 适配层（C 代码），把平台原语映射进去：

| HAL 原语 | FreeBSD (`shims/freebsd/evcore.c`) | illumos (`shims/illumos/evcore.c`) |
|---|---|---|
| PCI config | `pci_read_config` / `pci_write_config` | `pci_config_setup` + `pci_config_get*/put*` |
| BAR 映射 | `bus_alloc_resource_any` + `pmap_mapdev` | `ddi_regs_map_setup`（解析设备的 `reg` 属性） |
| DMA | `contigmalloc` + `pmap_kextract` | `ddi_dma_alloc_handle` + `ddi_dma_mem_alloc` + `ddi_dma_addr_bind_handle` |
| 时间 | `nanouptime` + `DELAY` | `gethrtime` + `drv_usecwait`/`delay` |
| 轮询线程 | `kproc_create`（16 页内核栈） | `ddi_taskq_create`（单 worker） |
| RPC 文件操作 | `kern_openat` / `kern_preadv` / `kern_pwritev` / `kern_statat` / `kern_getdirentries` | `vn_openat` / `vn_rdwr` / `fop_getattr` / `fop_readdir` / `VN_RELE` |

两者都用 `virtio_serial_init_pci()` 驱动 QEMU `virtio-serial-pci-non-transitional`（1af4:1043），
通过 `virtio_rpc_init()` 挂上 EVRP 文件操作，并跑内核轮询循环；host 端直接用 EVRP 帧访问
guest 文件系统，无需任何用户态 agent。

## 构建

### Rust core（两端共用）

内核模块加载器（FreeBSD `link_elf_obj`、illumos `krtld`）都只支持有限的 x86-64 relocation
且没有 GOT/PLT，所以 core 用 `-C relocation-model=static -C code-model=kernel` 编到一个裸机
target，再用 `ld.lld -r` 和 nightly `build-std` 的 `core`/`compiler_builtins` 链接成单个
可重定位对象（只剩 `memcpy/memmove/memset` 未定义，由内核导出）：

```sh
cd shims/freebsd && ./build-rust.sh      # -> virtio_core_kmod.o
# 或
cd shims/illumos && ./build-rust.sh
```

需要 nightly 工具链 + `rust-src` 组件和 `ld.lld`。

### FreeBSD kmod

需要一个与目标内核完全匹配的 FreeBSD 15.2 源码树和内核构建目录（`KERNBUILDDIR`，提供
`opt_*.h` 和生成的 `bus_if.h`/`device_if.h`）：

```sh
bmake -m $SRC/share/mk SRCTOP=$SRC SYSDIR=$SRC/sys KERNBUILDDIR=$OBJ \
      MACHINE=amd64 MACHINE_ARCH=amd64 BLOB_OBJS=$PWD/virtio_core_kmod.o all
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

FreeBSD（QEMU q35 + FileOS FreeBSD 15.2 盘 + `virtio-serial-pci-non-transitional`）：

```sh
cd shims/freebsd
./build-rust.sh && (bmake ... all)
python3 load_and_test.py      # -> FREEBSD_RPC_TEST PASS
```

illumos（QEMU q35 + OmniOS r151060 builder 盘 + `virtio-serial-pci-non-transitional`；
通过 SSH 把 `evcore` 拷进 `/kernel/drv/amd64/` 并 `add_drv -i '"pci1af4,1043"' evcore`）：

```sh
cd shims/illumos
python3 load_and_test.py      # -> ILLUMOS_RPC_TEST PASS
```

两端测试都验证：PING、INFO、FS_STAT、FS_READ、FS_WRITE + 回读、FS_LIST、缺失文件错误码、
SHUTDOWN。

## bring-up 注意事项

- FreeBSD：64-bit BAR（virtio-pci 的 BAR4）低 32 位和高 32 位是同一个资源，不能对高半部分再
  调 `bus_alloc_resource_any`（会把高位地址当成独立 BAR 覆盖）。BAR 映射用 `pmap_mapdev`。
- FreeBSD：`kern_pread`/`kern_pwrite` 固定用 `UIO_USERSPACE`，内核模块必须自己组 `struct uio`
  （`UIO_SYSSPACE`）调用 `kern_preadv`/`kern_pwritev`。
- FreeBSD：Rust core 的 `RpcServer` 约 740 KiB 缓冲区不能放内核栈；core 已把全部大缓冲区
  放在结构体 / `.bss`（`RpcServer::init_in_place`），内核线程仍建议给 16 页栈。
- illumos：`devfsadm` 与 `add_drv` 可能并发调用 `attach()`，需要互斥锁并在已 attach 时直接
  返回成功；poll 线程停止用 `condvar` + `stopped` 标志，不能用会被 `bzero` 清零的字段。
- 设备 id：`virtio-serial-pci-non-transitional` 的 PCI device id 是 `0x1043`
  （`0x1040 + 3`），`add_drv -i '"pci1af4,1043"'`。
