# bypass-reader 自定义 USB 协议（v1）

主机（`vusdd`，libusb）与设备端（Cardputer ADV 固件）之间使用一对 bulk 端点。
设备接口声明为 **厂商自定义类 `bInterfaceClass = 0xFF`**，不走 USB Mass
Storage，系统里不会出现 U 盘 / 块设备。

- `bDeviceClass/SubClass/Protocol = 0x00`（类型由接口类决定）
- 接口 0：`bInterfaceClass=0xFF`、`bInterfaceSubClass=0x00`、`bInterfaceProtocol=0x00`
- 端点：bulk OUT（主机→设备，地址 `0x01`）、bulk IN（设备→主机，地址 `0x81`）
- FS bulk `wMaxPacketSize = 64`

所有字段**小端**。请求 / 回复结构体在主机与固件中各有一份，必须逐字节一致。

## 请求头（16 字节，bulk OUT）

| offset | size | 字段 | 说明 |
|---|---|---|---|
| 0 | 1 | `op` | 0x01 GET_INFO / 0x02 READ_SECTORS / 0x03 WRITE_SECTORS / 0x04 FLUSH |
| 1 | 1 | `flags` | 保留，填 0 |
| 2 | 2 | `reserved` | 填 0 |
| 4 | 4 | `sector` | 起始 LBA（512 字节扇区） |
| 8 | 4 | `nr_sectors` | 扇区数，最大 `VUSB_MAX_XFER_SECTORS = 128`（64 KiB） |
| 12 | 4 | `tag` | 主机分配的序号，回复原样带回 |

`READ_SECTORS` / `WRITE_SECTORS` 的 `nr_sectors` 不能为 0；`GET_INFO` / `FLUSH`
忽略 `sector`、`nr_sectors`。

## 回复头（12 字节，bulk IN，数据紧接其后）

| offset | size | 字段 | 说明 |
|---|---|---|---|
| 0 | 2 | `status` | 0 = OK；否则为 `-errno` 的绝对值（5 = EIO，22 = EINVAL，...） |
| 2 | 2 | `reserved` | 填 0 |
| 4 | 4 | `tag` | 对应请求的 `tag` |
| 8 | 4 | `len` | 后随数据字节数（`READ` = `nr_sectors*512`；其余为 0） |

## 时序

```
GET_INFO        H -> D : 16B 请求
                D -> H : 12B 回复头 + 结构 { u64 capacity_sectors; u32 sector_size; u32 flags; }
                         sector_size = 512；flags 保留 0

READ_SECTORS    H -> D : 16B 请求
                D -> H : 12B 回复头 + nr_sectors*512 数据字节

WRITE_SECTORS   H -> D : 16B 请求 + nr_sectors*512 数据字节（同一次 bulk OUT 传输内）
                D -> H : 12B 回复头

FLUSH           H -> D : 16B 请求
                D -> H : 12B 回复头
```

`len` 可以大于一次 bulk 传输能承载的字节数（FS 上每次传输 ≤ 1216B 有效载荷
时效率最高）。主机循环 `bulk_transfer(IN)` 直到拿满 `len` 字节；`nr_sectors`
上限 128 保证固件不需要处理超大单次传输。

**数据块紧跟在回复头之后**，不额外握手；WRITE 的数据紧跟请求头，在同一次
bulk OUT 里由主机连续发出。

## 状态码（`status`）

| 值 | 含义 |
|---|---|
| 0 | OK |
| 5 | I/O 错误（介质错误、超时等） |
| 22 | 参数错误（`nr_sectors` 为 0 或超过 128、扇区越界等） |
| 30 | 只读介质 |
| 其他 | 对应 `-errno` 的绝对值 |

## 错误处理

- `status != 0` 时不发数据（`len = 0`）。
- 主机在传输超时（默认 5s）后返回 `-EIO`，由块层决定重试。
- 热插拔：主机每次 `card_usb_io` 出错后重新枚举并重新 claim 接口（最多重试
  一次），重新 `GET_INFO`。
- `nr_sectors > 128`：主机侧在 `card_usb_io` 中拆成多个 ≤128 扇区的请求
  （`vusd` 内核模块允许一次最多 255 扇区；`card_usb` 负责拆包）。

## 性能参考（Cardputer ADV / ESP32-S3）

- USB 全速 bulk 上限 ~1.216 MB/s（理论）；设备端实测约 0.75–1.15 MB/s
- microSD SPI 20MHz：读 ~1.8 MB/s、写 ~1.0–1.4 MB/s
- microSD SD 1-bit 40MHz：读 ~4.85 MB/s、写 ~2.2–2.6 MB/s（同引脚可切）
- 因此 SD 侧 1-bit 就足够喂满 USB；瓶颈是 USB 全速，不是卡。
- 固件需要 1-bit SD 时，先确保卡从未被 SPI 模式初始化过（否则断电重插）。

## 文件系统：块设备层面无关

主机端看到的是普通块设备（`/dev/vusd0`），SD 卡上是什么文件系统由**卡本身**
决定，和 `vusd` / 协议无关——主机内核挂载它、读写的扇区原样转发：

- **FAT32**：`mkfs.vfat -F 32 /dev/vusd0` → `mount -t vfat`（已验证：写文件、
  建目录、128 KB 随机文件、卸载重挂 MD5 不变）
- **FAT16**：`mkfs.vfat -F 16`（已验证）
- **exFAT**：`mkfs.exfat` → `mount -t exfat`（已验证：写文件、建目录、64 KB
  随机文件、卸载重挂 MD5 不变）
- ext4 也能用（`mkfs.ext4`），只是 Windows/相机等设备更认 FAT 系列。

注意：**卡在嵌入式设备（相机、Switch 等）上已经格式化好的 FAT/exFAT，
插到 Cardputer 上由固件原样转发扇区即可，不需要在主机上重新 mkfs**。
固件侧只要按 512 字节扇区读/写卡，不要自己解释文件系统。
