# Develop.md — easy-vm-virtio 开发者文档

> 本文档面向 `easy-vm-virtio` 仓库 / `feat/evio` 分支的开发者，说明仓库定位、目标、范围、
> 架构、当前进度、实测证据、遗留阻塞、环境与测试入口，以及下一步建议。最后更新：2026-12-29。

## 1. 仓库概况

- 远程：`https://github.com/easydev-org/easy-vm-virtio.git`
- 当前工作分支：`feat/evio`
- 当前提交：`4c5d4de`（`docs: record Haiku q35 post-merge ehyp evio-channel EVRP /healthz+/info PASS`）
- `origin/feat/evio` 与本地 `feat/evio` 完全同步（`git ls-remote origin refs/heads/feat/evio`
  = `4c5d4dec2ae0...`），工作区干净。
- 其他分支（均已推送到 GitHub，仅作历史/待处理参考）：
  - `origin/main` = `6758b98f`；本地 `main` 为 `b2f2396`（领先 38 个提交，是 `feat/evio`
    的祖先，未单独推送；本文档编写时未改动 `main`）。
  - `origin/feat/darwin-gpu` = `c29a478`，已通过合并提交 `c9dc75d` 合入 `feat/evio`。
  - `origin/fix/evcore-proc-slots` = `2e1e1d7`（**未合入 `feat/evio`**，注意：其中包含
    FreeBSD/Darwin EVRP proc 槽位在 poll 后释放、FreeBSD `kern_close` 移出 `evproc_mtx`、
    FreeBSD Makefile `-I../common` 等修复，后续开发需评估是否 cherry-pick/合并）。
  - `origin/serial-only` = `53e8c1f`（与 `fix/evcore-proc-slots` 有历史交叉；本地 `serial-only`
    为 `2006638`，相同内容已包含在 `fix/evcore-proc-slots`）。
  - 本地 `winpnp` = `675d41a`（与 `origin/main` 相同，未单独推送，是 Windows PnP 历史分支）、
    `x` = `bd0c89a`（`feat/evio` 祖先）。
- 第三方依赖/相邻仓库（名字保持不变，不属于本仓库）：
  - `easy-vm-filemod`（`/root/easy-vm-filemod`）：FileOS 镜像/agent 等；**不要覆盖其中他人未提交的改动**。
  - `easyvm-agent`：第三方 guest agent。
  - `easy-hypervisor`（本机源码在 `/root/work/easy-hypervisor`，分支 `feat/evio`）：
    私有设备 `evio-channel`/`evio-shmem` 的宿主端实现；不在本次提交范围内，但测试会用到其二进制。

## 2. 目标与范围

### 2.1 目标

用一套 `no_std` Rust 实现的 virtio 协议核心（`crates/virtio-core`），加上每个 OS 非常薄的
C/内核 API 适配层（`shims/<os>` 的 `HalTable`），让下列 **10 个 OS** 都完整支持：

- 8 个标准 virtio 驱动：`blk` / `net` / `serial(console)` / `rng` / `balloon` / `input` / `gpu(2D)` / `snd`
- 2 个私有 evio 设备：`evio-channel`（type 42，PCI `0x106a`）、`evio-shmem`（type 43，PCI `0x106b`）
- EVRP 协议（私有 RPC，`PING/INFO/FS_*/EXEC/JOB/KILL/SHUTDOWN` 等；主传输为 evio-channel，
  virtio-serial 保留为 console / fallback）
- 目标：每个 OS 都在 QEMU（以及可用时的 easy-hypervisor）下完成 **8+2+EVRP 实测**。

### 2.2 10 个 OS（仅此范围）

Linux、FreeBSD、NetBSD、OpenBSD、DragonFly、illumos、Haiku、Redox、PureDarwin、ReactOS x64。

- 原生 macOS 用 **PureDarwin** 代替；Windows 用 **ReactOS x64 nightly** 代替。
- **明确不做 Windows 11 或原生 macOS 的工作**；历史上 Windows 11/原生 macOS 的测试记录仅作参考，
  不是当前任务，不要继续在其上投入时间。
- 用户明确要求：**Haiku 必须能用 `q35` 启动**（已达成，见第 4 节）。

### 2.3 架构约定

- `crates/virtio-core` 只用 `no_std` Rust 实现协议、队列（split virtqueue）、PCI/MMIO transport、
  DMA pool、各设备逻辑和 EVRP RPC server；通过 `HalTable` C ABI 暴露给各 OS shim。
- `shims/<os>` 只做 OS API 适配（PCI config、BAR 映射、DMA、时间、日志、原生设备注册），
  不重复实现 virtio/EVRP 逻辑。
- `p9` / `scsi` / `vsock` 已从 core 删除；EVRP 走 evio-channel，virtio-serial 保留为
  console/fallback。evio-channel 是私有设备，不基于 virtio-vsock，也不接任何 OS socket 框架。
- 命名规范：设备/文档中不得出现旧品牌名（历史名），统一叫 **Easy Hypervisor**；
  设备统一叫 `evio-blk` / `evio-net` / `evio-gpu`；C 符号/文件名/目录使用
  `evio_blk`/`evio_net`/`evio_gpu`；OS 可见名称用 `evio-blk`/`evio-net`/`evio-gpu`。
- `dma_pool` 是全局单例：每个 `Chunk` 记录分配它的 HAL，仅在 `reset()` 时释放；
  `virtio_serial_shutdown()` 不调用 `dma_pool::reset()`。
- evio-channel 接收约束：`evio_channel_poll` 不得覆盖未读的 RX DATA 帧
  （`while d.rx_data_len <= d.rx_data_off && d.poll_once() > 0`）。
- 各 OS balloon 统一模式：后台线程/kproc/用户态轮询跟随 config `num_pages`，上限 8192 页
  （`EVBALLOON_MAX_PAGES`）。

## 3. 仓库结构

```
Cargo.toml / Cargo.lock
crates/virtio-core/        # no_std Rust 核心
  src/
    hal.rs queue.rs mmio.rs pci.rs transport.rs device.rs dma_pool.rs
    blk.rs blk_dev.rs
    net.rs net_dev.rs
    serial.rs serial_dev.rs serial_rpc.rs
    rng.rs rng_dev.rs
    balloon.rs balloon_dev.rs
    input.rs input_dev.rs
    gpu.rs gpu_dev.rs
    snd.rs snd_dev.rs
    evio_channel.rs evio_channel_dev.rs evio_channel_rpc.rs
    evio_shmem.rs evio_shmem_dev.rs
    evio_ctrl.rs
    rpc.rs rpc_server.rs
shims/
  common/evcore_abi.h      # 共享 HalTable C ABI 与 selftest 辅助
  linux/                   # Linux kmod evcore.ko + 测试（ALSA、evdev、hwrng、balloon kthread...）
  linux-initramfs/         # Linux initramfs 测试 harness（含 evio-shmem/volume/port e2e）
  freebsd/                 # FreeBSD kmod evcore.ko（g_disk/ifnet/evdev/random(4)/pcm...）
  netbsd/                  # NetBSD MISC kmod evcore.kmod
  openbsd/                 # OpenBSD 内建内核驱动（无 kmod）
  dragonfly/               # DragonFly kmod evcore.ko
  illumos/                 # illumos ELF kmod evcore + evio_net（GLD）
  haiku/                   # Haiku kernel add-on evcore
  redox/                   # Redox 用户态 Rust 驱动 evcore / evcore09
  darwin/                  # Darwin/PureDarwin IOKit kext evcore.kext
  windows/                 # Windows x64 / ReactOS x64 WDM 驱动 evcore.sys（仅 x86_64）
docs/
  phase1.md                # Phase 1 设计与模块说明
  shims.md                 # 10 OS × 设备矩阵、构建/测试方法、bring-up 注意事项（最重要）
Develop.md                 # 本开发者文档
```

## 4. 工作进度（截至 `4c5d4de`，合并 `feat/darwin-gpu` 后）

说明：`docs/shims.md` 的矩阵是能力/历史全量实测记录；下表区分“合并后（c9dc75d 之后）已重新实测”
与“仍有缺口的项”。合并 `feat/darwin-gpu` 修复提交：`d2e79c5`（FreeBSD evdev 位图）、
`444549c`（NetBSD 每功能独立 softc）、`2ac80fa`（DragonFly evdev 位图）、`b5c628b`/`0613a92`
（OpenBSD 屏蔽 MSI-X/MSI 并禁 INTx，对齐 PCI config 读改写）。

| OS | 合并后 8 标准 virtio | evio-channel / evio-shmem | EVRP | 状态 / 证据 |
|---|---|---|---|---|
| Linux | PASS（历史全量 + 合并后 e2e） | PASS | PASS | 合并后 `SHMEM_WIN_E2E PASS`、`EVIO_VOL_E2E PASS`、`EVIO_PORT_E2E PASS`、`LINUX_GPU_DIRTY PASS` |
| FreeBSD 15.2 | PASS | PASS | PASS | 合并后新 `evcore.ko`：8 标准 + evio-channel/evio-shmem attach，EVRP 全 PASS，`FREEBSD_SND_TEST PASS` |
| NetBSD 11.1 | PASS（RNG/BALLOON/INPUT/GPU/SND 合并后复测） | PASS | PASS | ehyp evio-channel EVRP PASS |
| OpenBSD 8.0 | PASS | PASS | PASS | 合并后全设备组合（GPU/BALLOON/RNG/INPUT/SND + 网卡）PASS；ehyp 下 evio-channel/shmem + EVRP `/healthz` `/info`(fileos-openbsd-1) `/exec`(OB_EVRP_OK) `/put` `/get` 全 PASS |
| DragonFly 6.4 | PASS（BLK/RNG/BALLOON/INPUT/GPU/SND/NET 单功能/组合） | PASS | PASS | ehyp 用 `controller="virtio-blk-legacy"` + 加载 `sound.ko` 后 evio-channel/shmem + EVRP `/healthz` `/info`(fileos-dragonfly-1) `/exec`(DF_EVRP_OK) `/put` `/get` 全 PASS；**多功能同挂仍会卡在 input 初始化** |
| illumos (OmniOS r151060) | 合并后新 `evcore`（gcc-14，359336 字节）编译通过；已复测 `ILLUMOS_SND_TEST PASS` | 已构建 `evio_net`（313384 字节）；**合并后完整 8+2+EVRP 尚未完成** | 未完成全量 | 见第 5.1 节；全设备同挂的测试脚本受 builder 盘启动问题影响 |
| Haiku | PASS（BLK/RNG/BALLOON/INPUT/SND 合并后复测，`evio-blk` 前缀） | PASS（evio-channel/shmem 可附着） | 部分 | **q35 已可启动**（`machine="q35"` + `firmware="bios"` + `storage.controller="ahci"` + `display.device="stdvga"`，使用新注入 `evcore` 的 `haiku_c9_w/disk.raw`）；ehyp 下 EVRP `/healthz` `/info`(fileos-haiku-1) PASS，但 `/put` `/exec` `/list` 超时；QEMU 下 virtio-serial 的 EVRP 为历史 PASS |
| Redox 0.9 | PASS（BLK/RNG/BALLOON/NET/INPUT/GPU/SND，`evcore09`） | PASS | PASS | ehyp 下 `EVIO_CHANNEL_TEST PASS`、`EVIO_SHMEM_TEST PASS`；EVRP `/healthz` `/info`(fileos-redox-1) `/exec` `/put` `/get` 全 PASS；`SERIAL_TEST` 依赖命名端口连接属预期 |
| PureDarwin | 部分：BLK/RNG/BALLOON/NET/SERIAL 合并后 PASS | 未在 ehyp 下完成（根盘枚举阻塞） | 历史 PASS | 合并后新 `evcore.kext` 注入 ext4 根盘后 5 项 PASS；**INPUT/GPU/SND 新盘挂载卡在 `start device id=1050/1052/1059`**（旧 kext 也复现，非合并回归）；完整回归需 `kc-builder` 重建 boot KC（见 `docs/shims.md`） |
| ReactOS x64 | 历史 QEMU 下 8 标准自测 PASS | 未完成 | 未完成 | **ReactOS + easy-hypervisor 仍阻塞**：`0x69 IO1_INITIALIZATION_FAILED`（疑 AHCI/中断路径）；EVRP RPC 线程调度（`KeDelayExecutionThread`/定时器不唤醒）未定位 |

历史全量矩阵（含各 OS 原生设备注册、ALSA/evdev/pcm/audio/input 等细节）见 `docs/shims.md`
的“驱动验证矩阵”及“设备驱动”章节；本文件不复制全部长表格以免过期，以 `docs/shims.md` 为准。

## 5. 遗留问题 / 阻塞（开发重点）

### 5.1 illumos 合并后完整实测（进行中）

- 已构建 `/root/kvmfs_test/c9_il/evcore`（359336 字节）与 `/root/kvmfs_test/c9_il/evio_net`
  （313384 字节），构建脚本 `/root/kvmfs_test/il_c9_build.py`（在 OmniOS builder VM 内用
  `/opt/gcc-14/bin/gcc` 编译，内核 ABI 选项见 `docs/shims.md`）。
- 已复测 SND（`ILLUMOS_SND_TEST PASS`，`evcore#0 Easy Hypervisor virtio-snd`、`/dev/dsp0`
  `PLAY_OK`、WAV sink 17581 非零采样）。
- 未完成：一次性挂齐 8 标准 + evio-channel + evio-shmem 并跑 EVRP 的全量回归。
  现象/教训：
  - 在 OmniOS builder 盘上额外加 `virtio-net` 会导致 SSH 起不来（控制台无有效输出 `NO SSH`）；
    去掉额外 `virtio-net` 的脚本仍未成功启动（`il_all_c9b.py` → `NO SSH`）。
  - primed 的 `c9_il/omnios.qcow2` 在 reboot 后 SSH 曾失败；需要从 pristine
    `/disks/easyfsmod/kbtest/il/omnios-r151060-build.qcow2` 重新克隆再安装驱动。
  - 建议：先用 `il_probe_extra.py` 逐设备确认哪些 QEMU 设备组合影响启动（已测 rng/kbd/gpu/snd
    单独加可启动，额外 virtio-net 不可），再分设备分批测试，避免一次性堆设备导致启动问题。
  - 相关脚本在 kvmfs：`/root/kvmfs_test/il_c9_build.py`、`il_c9_test*.py`、`il_all_c9.py`、
    `il_all_c9b.py`、`il_probe_extra.py`。
  - 驱动测试入口参考 `shims/illumos/{blk,rng,balloon,net,new_drivers,snd,evrp}_test.py`；
    evio-channel RPC 模式需要 `kernel/drv/evcore.conf` 里 `rpc_evio=1`（commit `37b38b0`）。

### 5.2 ReactOS x64 + easy-hypervisor（最高优先级阻塞）

- 历史：ReactOS x64 在 **QEMU** 下 8 个标准 virtio 自测 PASS（`docs/shims.md` 有报告原文）。
- 在 **easy-hypervisor** 下：启动报 `0x69 IO1_INITIALIZATION_FAILED`，疑 AHCI/中断路径；
  EVRP RPC 线程调度也不通（`KeDelayExecutionThread`/定时器不唤醒），RPC 线程无法推进。
- 实测配置（必须保持一致）：
  - `machine = "i440fx"`、`firmware = "bios"`、
    `[acpi] bios_rsdp_loader = true`
  - ReactOS ISO 的 `freeldr.ini` LiveImg `Options` 加 `/NODEBUG`
  - `evcore.sys` 作为 boot-start service 注入 SYSTEM hive（测试脚本
    `shims/windows/evcore_reactos_test.py`，ISO 默认 `$EVCORE_ROS_ISO`，可用
    `/root/kvmfs_test/rx.raw` 或 `/disks/osimages/reactos.iso`）。
- 待做：用 easy-hypervisor `feat/evio` 源码（本机 `/root/work/easy-hypervisor`）复现并定位
  `0x69`（AHCI/中断）与 RPC 线程调度；重制带 `/NODEBUG` 与 boot-start service 的 ReactOS ISO。
- kvmfs 上相关文件：`/root/kvmfs_test/rx.raw`、`ehyp_b248`（easy-hypervisor `feat/evio`
  二进制，可执行）、`/disks/osimages/rosdbg/`（ReactOS 调试 ISO）。

### 5.3 Haiku + easy-hypervisor EVRP 部分请求超时

- 已达成：**Haiku 在 easy-hypervisor 下用 q35 启动成功**（`machine="q35"` + BIOS + AHCI +
  stdvga；必须用已注入新 `evcore` 的盘 `/root/kvmfs_test/haiku_c9_w/disk.raw`，
  之前的 `haiku_evcore.raw` 未注入新二进制会导致启动失败）。
- ehyp 下 evio-channel 会话建立，EVRP `/healthz` 与 `/info`（`fileos-haiku-1`）PASS；
  但随后 `/put` `/exec` `/list` 超时，且第一次超时之后连 `/healthz` 也超时（RPC 线程疑似被
  `ops_proc_spawn`/文件操作阻塞，或 evio-channel 收包/发送在 RPC 线程里卡住）。
- 已排查方向：
  - `shims/haiku/evcore.c` 的 `evcore_rpc_thread()`：`evio_channel_poll()` + `virtio_rpc_poll_evio()`，
    `snooze(2000)` 轮询；
  - `crates/virtio-core/src/evio_channel_rpc.rs`（`EVIO_RX/EVIO_TX` 静态缓冲、逐帧收/发）；
  - `ops_proc_spawn` 在 Haiku 内核 team 里创建线程/进程、重定向输出到 `/tmp`；`ops_write_file`
    用 `_kern_open`/`_kern_write`。
  - QEMU 下 virtio-serial 的 EVRP `FS_WRITE/FS_READ/FS_STAT/FS_LIST/EXEC` 全 PASS
    （`shims/haiku/evrp_test.py`），所以问题集中在 evio-channel 传输或 RPC 线程被长阻塞。
- 测试脚本在 kvmfs：`haiku_ehyp8.py` ~ `haiku_ehyp12.py`、`haiku_ehyp_w8/`~`w12/`；
  成功 q35 启动的脚本为 `haiku_ehyp8.py`（复制 `haiku_c9_w/disk.raw`，端口 8845，
  `/healthz` 与 `/info` PASS）。

### 5.4 PureDarwin INPUT/GPU/SND 与 easy-hypervisor 根盘

- 合并后新 `evcore.kext` 注入 ext4 根盘（`/root/kvmfs_test/pd_c9.raw`，
  `evcore_kext_c9.tgz`），BLK/RNG/BALLOON/NET/SERIAL PASS；
  挂载 INPUT/GPU/SND 时卡在 `start device id=1050/1052/1059`（旧 kext 也复现，非合并回归）。
- 完整全设备回归需要按 `docs/shims.md` 用 `kc-builder`（`github.com/PureDarwin/kc-tools`）把
  `evcore.bundle` 重新组装进 boot KC，再配 QEMU q35 + OVMF。
- PureDarwin 在 easy-hypervisor 下曾卡在 `rooting via boot-uuid`（AHCI/NVMe/virtio-scsi 均未
  枚举根盘），属 easy-hypervisor 存储兼容性阻塞；QEMU 正常。
- 历史 PureDarwin 全设备回归（`docs/shims.md`）已有：BLK/RNG/BALLOON/INPUT/SERIAL PASS，
  原生 IOHIKeyboard、balloon、IOAudioDevice 等；这些是在 QEMU 下完成。

### 5.5 DragonFly 多 evcore 功能同挂挂起

- 单功能/两功能组合 PASS，同时挂 `blk+rng+balloon+input` 等多个时卡在 input 初始化；
  需要定位 softc/资源/中断或 evdev 注册冲突（`shims/dragonfly/evcore.c`）。
- DragonFly 在 ehyp 下另一注意点：根盘要 `[storage] controller = "virtio-blk-legacy"`；
  加载 `evcore.ko` 前要先加载 `sound.ko`；FileOS DragonFly 盘用 virtio-net 当 agent 网卡时，
  evcore 接管 0x1041 会断线（改用 e1000 或看 `/dev/console`）。
- ehyp 成功测试脚本/盘：`/root/kvmfs_test/df_ehyp_c9b.py`、
  `/root/kvmfs_test/c9_df_ehyp2/disk.raw`（已注入 sound.ko + evcore.ko）。

### 5.6 其他环境风险

- kvmfs pod 是 ephemeral-storage，容易被驱逐重建；`/tmp` 会被清空。
  持久测试产物要放 **`/root/kvmfs_test/`**（kvmfs pod 内），脚本不要只放 `/tmp`。
- RPC-over-evio 模式下各 shim 会跳过 evio-shmem（避免与 evio-channel 共享 `dma_pool` 冲突）；
  shmem 单独测试时再挂 0x106b。

## 6. 环境与关键路径（kvmfs pod）

- kubernetes namespace：`sandbox`，pod：`kvmfs`、`evio-dev`。
- 主仓库：`/root/easy-vm-virtio`（本地在宿主机/当前环境；`feat/evio` = `c9c0efe`）。
- easy-hypervisor 源码：`/root/work/easy-hypervisor`（`feat/evio`）；
  二进制在 kvmfs：`/root/kvmfs_test/ehyp_b248`（`serve --standalone --config ... --listen 127.0.0.1:PORT`）。
- QEMU 测试盘/镜像（kvmfs）的**下载来源**（kvmfs 上已有本地缓存，丢失后按此重新获取）：

  **1) 官方发布的 FileOS 盘：从 `easy-vm-filemod` 的 ghcr.io OCI artifact 拉取**

  - 仓库：`https://github.com/easydev-org/easy-vm-filemod`
  - 镜像：`ghcr.io/easydev-org/easy-vm-filemod:disk-<os>`
  - 可用 tag（`ghcr.io/v2/easydev-org/easy-vm-filemod/tags/list` 实测）：
    `disk-linux`、`disk-netbsd`、`disk-openbsd`、`disk-freebsd`、`disk-dragonfly`、
    `disk-illumos`、`disk-darwin`、`disk-redox`、`disk-haiku`（另有 `disk-solaris` 非 10 OS 范围）。
  - 拉取方式（二选一）：
    - 用 `easy-vm-filemod` 自带 CLI：`cd /root/easy-vm-filemod && go build -o vmfilemod ./cmd/vmfilemod && ./vmfilemod pull <os>`
      （默认仓库 `ghcr.io/easydev-org/easy-vm-filemod`，缓存目录 `VMFILEMOD_CACHE`，默认
      `/var/cache/easy-vm-filemod`）。
    - 手动 OCI 拉取（免登录 token）：
      ```sh
      TOK=$(curl -s "https://ghcr.io/token?scope=repository:easydev-org/easy-vm-filemod:pull" \
            | python3 -c 'import sys,json;print(json.load(sys.stdin)["token"])')
      curl -sL -H "Authorization: Bearer $TOK" \
           -H "Accept: application/vnd.oci.image.manifest.v1+json" \
           "https://ghcr.io/v2/easydev-org/easy-vm-filemod/manifests/disk-linux"
      # 取 layers[0].digest，再下载 blob：
      curl -sL -H "Authorization: Bearer $TOK" \
           "https://ghcr.io/v2/easydev-org/easy-vm-filemod/blobs/<digest>" -o img.zst
      zstd -d -q -f --sparse img.zst -o disk.raw
      ```
      每个镜像只有一层，layer 是 `.raw.zst`；解压后是整盘 raw（FileOS 9 OS，512 MiB 统一几何）。
  - 参考实现：`easy-vm-filemod/.github/workflows/e2e-fileos.yml` 的“拉取+解压 FileOS raw”步骤。
  - kvmfs 上现有缓存位置：`/disks/easyfsmod/fromghcr/FileOS-1.0-<os>-amd64.raw`
    （Linux/FreeBSD/NetBSD/OpenBSD/DragonFly/illumos），对应旧 `disks-v1` release 资产
    `linux_rust.zst` 等（`gh release download disks-v1 -R easydev-org/easy-vm-filemod`，
    或从 ghcr 拉取最新 `disk-<os>`）。

  **2) 各 OS 支撑包 / 内核 / 其他盘：GitHub Releases（`easydev-org/easy-vm-filemod`）**

  - `scratch-support-v2`：`haiku-support.tar.zst`、`redox-support.tar.zst`、
    `darwin-support.tar.zst`、`illumos-support.tar.zst`、`freebsd-support.tar.zst`、
    `netbsd-support.tar.zst`、`openbsd-support.tar.zst`、`dragonfly-support.tar.zst`、
    `linux-support.tar.zst`，以及 `freebsd-makefs-linux-amd64`、`netbsd-mount_ffs-linux-amd64`、
    `openbsd-mount_ffs-linux-amd64`、`dragonfly-mount_ufs-linux-amd64`。
    下载：
    `gh release download scratch-support-v2 -R easydev-org/easy-vm-filemod -D <dir> -p '<asset>'`
  - `kernels-v1`：`linux-microvm-bzImage`、`linux-full-bzImage`、`netbsd-netbsd-GENERIC`、
    `freebsd-freebsd-GENERIC`、`openbsd-bsd`、`dragonfly-kernel`、`illumos-unix`、
    `redox-redox-kernel`、`haiku-haiku-kernel_x86_64` 等（Linux 测试 `shims/linux-initramfs/run_qemu.sh`
    和一些 `fileos_scratch.py` 构建会下载）。
  - `evcore-serial-v1`：`puredarwin-kernel-evrp.zst` 等（PureDarwin 相关内核/固件支持）。
  - 以上 release 列表可通过 `gh release list -R easydev-org/easy-vm-filemod` 查看。

  **3) kvmfs 上已有的具体测试盘/镜像（可直接用，或按上面来源重建）**

  - `/disks/osimages/reactos.iso`（ReactOS x64 boot CD 镜像）、`/disks/osimages/rosdbg/`
    （ReactOS 0.4.17-dev x64 调试 ISO；ReactOS 官方 nightly/发布源，或本地已有的
    `/root/kvmfs_test/rx.raw`）。ReactOS 没有 FileOS 盘，`reactos.iso` 用于
    `shims/windows/evcore_reactos_test.py`（可用 `EVCORE_ROS_ISO` 指定）。
  - `/disks/easyfsmod/fromghcr/FileOS-1.0-*.raw`（来源见上 1）
  - `/disks/work/haiku_evcore.raw.zst`、`/disks/work/redox_disk.raw.zst`、
    `/disks/work/redox_scratch.raw.zst`、`/disks/work/pd_evcore.raw.zst`、
    `/disks/work/hurd_scratch.raw.zst`：kvmfs 上历史工作盘缓存（由 scratch-support 包 +
    对应内核构建/注入得到；`haiku_evcore.raw.zst` 和 `pd_evcore.raw.zst` 是旧版测试盘，
    Haiku 已改用下面注入新 `evcore` 的盘）。
  - `/disks/easyfsmod/kbtest/il/omnios-r151060-build.qcow2` + `omnios-r151060-build-host.id_rsa`
    （illumos/OmniOS builder 盘，kvmfs 本地已有，不从 ghcr 拉）。
  - `/root/kvmfs_test/haiku_c9_w/disk.raw`（由 `/disks/work/haiku_evcore.raw.zst` 解压后在
    Haiku 系统里注入新 `evcore`；测试盘，非发布盘）。
  - `/root/kvmfs_test/redox_support/`（从 `redox-support.tar.zst` 解压得到：
    `tools/redoxfs-ar`、`redox-initfs-ar`、`redoxlibs`、`boot`、`initfs`、`root`）、
    `/root/kvmfs_test/redox_c9.raw`、`/root/kvmfs_test/redorig/`（Redox 测试盘，由
    `redox_disk.raw.zst` / `redox-support` 注入 `evcore09` 构建）。
  - `/root/kvmfs_test/df_ehyp_c9b.py` + `c9_df_ehyp2/disk.raw`（DragonFly ehyp 测试盘：
    FileOS DragonFly 盘 + 注入 `sound.ko` + `evcore.ko`）
  - `/root/kvmfs_test/pd_c9.raw` + `evcore_kext_c9.tgz`（PureDarwin 新 kext 测试盘：
    由 `/disks/work/pd_evcore.raw.zst` 解压 + 注入 `evcore.kext`）
  - `/root/kvmfs_test/c9_il/evcore` + `evio_net`（illumos 合并后构建产物，源码在
    `shims/illumos/`，在 OmniOS builder VM 内编译）
- 旧 SDK：`/root/kvmfs_test/ef6_old`（含 `fileos.agent.ReverseAgentServer` /
  `fileos.launch.Appliance`）；`/root/kvmfs_test/ef6` 只有 `builder`（SshVM）。
- 测试脚本多在 kvmfs 的 `/root/kvmfs_test/`（`ob_ehyp.py`、`df_ehyp_c9b.py`、
  `haiku_ehyp*.py`、`redox_ehyp.py`、`pd_c9_test.py`、`il_*` 等）。

## 7. 构建与测试入口

### 7.1 通用 core

```sh
cd shims/<os> && ./build-rust.sh     # -> virtio_core_kmod.o（需 nightly + rust-src + ld.lld）
```

### 7.2 各 OS 构建要点（详见 `docs/shims.md`“构建”）

- FreeBSD：`bmake` + 目标内核树/构建目录（`KERNBUILDDIR`）。
- NetBSD：`make -f shims/netbsd/Makefile N=/disks/easyfsmod/kbuild/netbsd`（MISC 模块）。
- OpenBSD：无 kmod，编入 `EASYFSMOD_MP` 内核（`shims/openbsd/build-in-openbsd.sh`）。
- illumos：`make CC=/opt/gcc-14/bin/gcc LD=/usr/bin/ld evcore`（必须带内核 ABI 选项
  `-mcmodel=kernel -mno-red-zone -mno-mmx -mno-sse -mno-sse2 -msoft-float`）。
- DragonFly：在 builder VM 里 `make KERNBUILDDIR=/usr/obj/usr/src/sys/EASYFSMOD64 WERROR=`。
- Haiku：`shims/haiku/build.sh`。
- Redox：0.9 镜像用 support bundle 的 `redoxlibs` 链接 `evcore09`（`main09.rs`）：
  `RUSTC_BOOTSTRAP=1 RUSTFLAGS="-C linker=rust-lld -C link-arg=-static -C link-arg=-no-pie ..." cargo +nightly build --release --target x86_64-unknown-redox --bin evcore09`；
  旧 `main.rs` 的新版 relibc 在 0.9 内核报 `no thread fd present`。
- Darwin/PureDarwin：`shims/darwin/build.sh`（`macho2kext` / `evcore.bundle`，kc-builder）。
- Windows/ReactOS：`shims/windows/build.sh`（`evcore_x86_64.sys`，x86_64 only）。

### 7.3 测试方法

- 每个 `shims/<os>/` 下有 `blk_test.py`、`rng_test.py`、`balloon_test.py`、`net_test.py`、
  `new_drivers_test.py`（INPUT/GPU/SND）、`snd_test.py`、`evrp_test.py`、`load_and_test.py`。
- Linux initramfs 额外 e2e：`shims/linux-initramfs/{shmem_win_e2e_test,evio_volume_e2e_test,port_e2e_test,evrp_evio_test}.py`。
- Redox：`evcore selftest <dev>`（见 `docs/shims.md` Redox 章节）。
- easy-hypervisor 下的测试用 `ehyp_b248 serve --standalone --config <machine.toml> --listen 127.0.0.1:<port>`，
  然后 POST `/api/command`（`command: "agent"`, `text: "/healthz"` 等）；配置模板参考
  `docs/shims.md` 与各 `*_ehyp*.py` 脚本。
- OpenBSD ehyp 注意：`[irq] allow_msi = true`（AHCI 走 MSI；否则 `ahci0: unable to map interrupt`
  启动挂起）。
- ReactOS ehyp 注意：`machine="i440fx"`、`firmware="bios"`、`[acpi] bios_rsdp_loader=true`，
  ISO `freeldr.ini` 的 LiveImg Options 加 `/NODEBUG`。

## 8. 后续开发建议顺序

1. **ReactOS + easy-hypervisor**（用户优先级最高）：用 `/root/work/easy-hypervisor` 复现
   `0x69 IO1_INITIALIZATION_FAILED`，查 AHCI/中断路径；用 `KeDelayExecutionThread`/定时器
   排查 EVRP RPC 线程不被调度。
2. **illumos 合并后完整 8+2+EVRP**：修复测试环境的 QEMU 设备组合导致 SSH 不上的问题，
   分批挂设备完成全量实测并更新 `docs/shims.md`。
3. **Haiku ehyp EVRP**：定位 `/put`/`/exec` 超时根因（evio-channel 收包/RPC 线程阻塞），
   完成后更新 `docs/shims.md` 与 `Develop.md`。
4. **DragonFly 多设备同挂**：定位 input 初始化挂起（softc/中断/资源冲突）。
5. **PureDarwin INPUT/GPU/SND**：按 `docs/shims.md` 用 `kc-builder` 重建 boot KC 做完整回归。
6. 每次实测结果及时更新 `docs/shims.md`，代码与文档提交并推送到 `origin/feat/evio`。

## 9. 常用检查

```sh
cd /root/easy-vm-virtio
git status --short
git log --oneline -5
git ls-remote origin refs/heads/feat/evio | cut -c1-12   # 应等于本地 HEAD
kubectl -n sandbox get pods | grep -E 'kvmfs|evio-dev'
kubectl -n sandbox exec kvmfs -- bash -c 'ls /root/kvmfs_test | head'
```

> 注意：测试/构建产物（如 `shims/*/virtio_core_kmod.o`、`evcore`、`*.ko` 等二进制）大多已被
> `.gitignore` 忽略，不会进 git；需要时按第 7 节重新构建。不要在仓库中提交旧品牌名或与 10 OS
> 目标无关的 Windows 11 / 原生 macOS 改动。
