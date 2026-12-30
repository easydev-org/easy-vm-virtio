
## 共享内存强化 virtio 驱动（分支 `feat/evio-shmem-dma`）

基于 `feat/evio` 的 `evio-shmem`（1af4:106b）对 virtio 驱动做的两层强化，标准 virtio
路径与 10 OS shim 保持兼容（没有 evio-shmem 时行为不变）：

1. **共享 DMA 区域（`dma_pool`）**
   - shim 映射 evio-shmem 窗口后调用 `evio_shmem_use_as_dma(win, size)`（或直接
     `virtio_dma_shared_register(virt, dma, len)`），把该窗口登记为 `virtio-core` 的
     首选 DMA 区域；`evio_shmem_init*` 若在映射之后调用则自动登记，`evio_shmem_shutdown`
     自动注销。
   - `dma_pool` 的每次 `alloc` 优先从共享窗口切分（bump 游标 + 回收空闲块复用），窗口
     用完才回退到平台 `HalTable::dma_alloc`；共享窗口本身是宿主已注册为 KVM memory slot
     的连续 guest RAM，因此无需各 OS 的 `contigmalloc`/`dma_alloc_attrs` 等大块连续分配，
     宿主也可直接访问这些缓冲区。
   - `virtio_dma_pool_reset()`/`reset()` 会清空共享区域登记和从它切分的空闲块。

2. **virtio-blk 大块 + 批量提交（`blk_dev`）**
   - `MAX_IO_CHUNK` 32 KiB → **64 KiB**（`virtio_blk_max_chunk()`），一次 64 KiB 对齐读
     是一个 3 描述符链 `[req][data 64 KiB][status]`，正好命中宿主 io_uring 的零拷贝快路径
     （单数据描述符、≥16 KiB、4 KiB 对齐）；对不支持 64 KiB 的旧宿主 QEMU 也只是对齐
     512 字节，无额外限制。
   - 新增批量接口 `virtio_blk_read_batch_inst` / `virtio_blk_write_batch_inst`（以及默认
     实例的 `virtio_blk_read_batch` / `virtio_blk_write_batch`）：最多 `MAX_BATCH = 8` 个
     请求（各 ≤64 KiB，单数据描述符）用 **一次 queue notify** 提交，然后轮询 used ring
     直到全部完成；宿主的 `submit_async` 会把同一批 avail 链一起读入并交给 io_uring 并发
     处理，隐藏单请求的同步往返延迟。
   - 批路径使用独立的 8×16 B 请求头 + 8×8 B 状态 DMA 缓冲（在共享窗口可用时同样来自共享
     窗口）；单请求 `read/write` 路径与原 ABI 完全不变。

兼容性：新增符号只做追加（`evio_shmem_use_as_dma`、`virtio_dma_shared_register/unregister`、
`virtio_blk_max_chunk`、`virtio_blk_{read,write}_batch[_inst]`），各 OS 的 `build-rust.sh`
导出列表与 `shims/common/evcore_abi.h` 已同步；不启用 evio-shmem 的标准 virtio 驱动行为
与原来一致（QEMU/上游 virtio-pci/virtio-mmio 走 64 KiB 单请求与可选的批量）。
