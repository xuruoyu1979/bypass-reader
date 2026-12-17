# bypass-reader (vusd)

把 USB 读卡器变成自定义设备（概念验证）。

目标：不被飞连归类为「U 盘和存储卡」，同时系统里仍能像普通磁盘一样读写 SD 卡。

当前进度：**里程碑 0.1 —— 内核块设备层闭环（RAM 后备存储）**。
USB 传输（libusb、厂商自定义 0xFF 接口、读卡器 CMD 映射）在下一里程碑接入
`controls/`，内核模块无需改动。

```
.
├── kmod/
│   ├── Makefile
│   ├── vusd_main.c       内核模块：/dev/vusd + /dev/vusd0..7 块设备
│   └── uapi/vusd_uapi.h  用户态/内核态 ABI
├── controls/
│   ├── card.h            卡后端接口（struct card_ops）
│   ├── card_ram.c        RAM 后备存储（0.1 用）
│   ├── card_usb.c        0xFF 设备后端（libusb，0.2）
│   ├── vusb_proto.h      USB 协议结构（与固件共用）
│   ├── Makefile          编译 vusdd（-lusb-1.0）
│   └── vusdd.c           用户态守护进程：FETCH → card->io → COPY → COMPLETE
├── docs/
│   └── protocol.md       USB 自定义协议 v1（固件照此实现）
├── test/
│   ├── verify.c          O_DIRECT 写读往返校验
│   └── ...
└── build/                编译产物
```

## 设计

```
vusdd  ──(VUSD_IOC_ATTACH capacity)──▶ /dev/vusd0  出现（16 MiB 测试盘）
                     │
    /dev/vusd0 上的读写请求
                     │  queue_rq：分配 bounce buffer，排队，不睡眠
                     ▼
vusdd  ──(VUSD_IOC_FETCH)──▶ 取走一个请求 (slot, op, sector, buf)
                     │
                     │  ← 这里将来是 USB 读卡机 I/O（厂商 0xFF 接口）
                     ▼
vusdd  ──(VUSD_IOC_COMPLETE)──▶ 内核把数据拷贝回 bio，结束请求
```

- 内核不做任何 USB 相关的事；`usb-storage` 完全不被使用、不被替换。
- 一个磁盘一次只处理一个请求（`queue_depth=16` 但由 vusdd 串行完成）；
  足够 `mkfs` / `mount` / `cp` 这类测试。
- 已知为里程碑简化而保留的点：`GET_INFO` 不做错误恢复；卡被拔掉时
  下个里程碑需要 `DETACH` 让在途请求以 `-EIO` 失败；bounce buffer
  单次最大受 kmalloc 限制（测试场景远小于上限）。

## 编译

```sh
# 内核模块（需要内核头文件；本机 7.0.14-aios2 可直接编）
cd kmod && make          # 产出 vusd_main.ko

# 守护进程
gcc -O2 -Wall -Wextra -o build/vusdd controls/vusdd.c
```

## 快速验证（需要 root）

```sh
sudo insmod kmod/vusd_main.ko              # 可选 max_disks=8
ls -l /dev/vusd                            # 控制节点，0600

# 创建 0 号槽：16 MiB、可写，并在 RAM 中挂一张“卡”
sudo ./build/vusdd --create 0 --writable --size-mb 16 &

lsblk | grep vusd                          # 应该只看到 /dev/vusd0
sudo mkfs.ext4 -F /dev/vusd0               # 标准工具，无需任何改动
sudo mkdir -p /mnt/sd && sudo mount /dev/vusd0 /mnt/sd
echo hello > /mnt/sd/hello.txt && sync && sudo umount /mnt/sd
sudo dd if=/dev/vusd0 bs=512 count=1 | xxd | head   # 看到 EXT4 超级块

sudo pkill vusdd && sudo rmmod vusd_main
```

### 关于挂载/rmmod 的安全说明（两次踩坑）

`vusd` 的请求完成（`blk_mq_end_request`）依赖用户态 `vusdd` 应答。因此：

1. **`VUSD_IOC_ATTACH` 不能触发分区扫描**：`add_disk()` 内部会自动做一次
   `disk_scan_partitions()`（会发一次 READ，然后一直等应答），而应答者正是
   调用 ATTACH 的这个线程 —— 自锁。所以驱动给磁盘打了 `GENHD_FL_NO_PART`，
   `add_disk()` 立即返回；代价是**整个盘只能当无分区表设备用**，只保证
   `mkfs.ext4 /dev/vusd0`、`mount /dev/vusd0` 这种全盘式用法。
   需要分区请等里程碑 0.2 用一个内核线程去应答后台请求。
2. **卸载模块前先杀 `vusdd` 再 `rmmod`**：如果还有没人应答的请求挂在队列里，
   `del_gendisk()` 会等队列排空 -> 永远等不到 -> `rmmod` 卡死不返回。
   驱动现在先 `blk_mark_disk_dead()` 把队列打掉再 `del_gendisk()`；
   `close(/dev/vusd)` 时也会把在途请求以 `-EIO` 全部失败掉。

所以测试顺序是：`vusdd` 起来 -> 测试 -> `pkill vusdd` -> `rmmod vusd_main`。

在**装了飞连**的机器上，关键观测：

```sh
lsusb -v -d 16c0:05df 2>/dev/null | grep -E "bInterfaceClass|bDeviceClass"
# 期望：bInterfaceClass = 0xff（Vendor Specific），全文没有 0x08 Mass Storage
cat /sys/bus/usb/devices/*/bInterfaceClass
lsblk                                    # 期望：没有对应 /dev/sdX
```

## 待办（里程碑 0.2 起）

1. USB 传输层：libusb 打开 0xFF 接口，实现 `card_io(slot, op, sector, buf)`。
2. 读卡器固件/描述符改造：去掉 0x08 接口，换成 0xFF 接口，保留
   `dummy_hcd` 之外尽量不要动主机侧现有驱动。
3. 错误恢复与热插拔：`DETACH`/`ATTACH`、在途请求失败、介质变化通知。
4. 决定文件系统层的落点：内核块设备（A）还是用户态文件级客户端（B）。

## 合规提示

绕开企业外设管控可能违反所在单位的合规要求。建议先向 IT/安全确认，或请管理员在飞连外设
白名单里加入该设备（VID/PID/序列号即可）。

## 0.2 规划（USB 传输层）

0.1 已把“卡后端”抽象成 `controls/card.h` 的 `struct card_ops`：
`vusdd` 只调 `card->io(ctx, op, sector, nr_sectors, buf)`，RAM 版在
`controls/card_ram.c`。0.2 只需新增 `controls/card_usb.c`，实现同一接口：

- 用 libusb 打开读卡器（**厂商自定义 0xFF 接口**，不是 usb-storage）
- 通过 bulk 端点发卡命令：UHS 卡用 CMD18/CMD25（多块读/写），
  单块写会被写保护，必须多块
- `VUSD_IOC_COPY` / 内核模块都不用改

依赖：`libusb-1.0`（开发包 `libusb-1.0-0-dev`，本机尚未安装）。

## 0.2 USB 后端（可控设备端，如 Cardputer ADV）

`vusdd --card usb --create 0 --writable` 会走 `controls/card_usb.c`：
libusb 按 VID/PID 打开设备（默认 0x303a:0x8000，可用 `VUSD_USB_VID` /
`VUSD_USB_PID` 覆盖），claim 接口 0（`bInterfaceClass = 0xFF`），从描述符
里发现 bulk IN/OUT 端点，按 `docs/protocol.md` 的 v1 协议发
GET_INFO / READ_SECTORS / WRITE_SECTORS / FLUSH。

- 设备端需要自己写固件（Cardputer ADV / ESP32-S3），暴露 0xFF 接口 + 一对
  bulk 端点，协议照 `docs/protocol.md` 实现即可；固件不在本仓库。
- 测试：`test/verify`（O_DIRECT 写读 4K 比对）。
- 依赖 `libusb-1.0-0-dev`（`apt install libusb-1.0-0-dev`）。
