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

## 性能参考

### Cardputer ADV（ESP32-S3，USB 全速）

| 环节 | 上限/实测 |
|---|---|
| USB-OTG 全速 bulk（理论） | 1.216 MB/s |
| USB-OTG 全速 bulk（实测，队列≥2） | 0.75–1.15 MB/s |
| microSD SPI 20 MHz | 读 ~1.8 MB/s；写 ~1.0–1.4 MB/s（SPI 40 MHz 会失败） |
| microSD SD 1-bit 40 MHz | 读 ~4.85 MB/s；写 ~2.2–2.6 MB/s |
| microSD SD 1-bit 80 MHz（超频，实验） | 读 ~9.4 MB/s |

- Cardputer ADV 只引出 SD 的 SPI 引脚（CLK 40 / CMD 14 / DAT0 39 / DAT3 12），
  DAT1/DAT2 没接，**做不了 4-bit SD 模式**；同一组引脚可以切到 1-bit SD。
- 整机端到端速度由 USB 全速决定：**≈0.7–1.1 MB/s**（读、写同量级）。
  固件用 SPI 20 MHz 已经能喂满 USB；1-bit 40 MHz 留余量，但提升不了总速。
- 1-bit SD 前要保证卡之前没被 SPI 模式初始化过（否则断电重插）。
- 小文件额外受命令往返延迟影响（一次 16B 请求 + 12B 回复 ≈ 数百 µs–1 ms）。

### ESP32-S31（如果要更高的速度）

S31 的数据手册/ESP-IDF 6.1 显示：

| 项 | ESP32-S31 |
|---|---|
| USB | **USB 2.0 High-Speed OTG（480 Mbps）**，设备模式实测应用层 ~159 Mbps（~19.9 MB/s） |
| SD/MMC 主机 | **SDHOST**，两个 slot 各 4-bit；slot0（GPIO20–25）支持 **UHS-I**：SDR104(200 MHz)/SDR50(100 MHz)/DDR50(50 MHz) |
| 其他 | 双核 RISC-V 320 MHz、内置 8/16/32 MB PSRAM、千兆以太网 MAC |

也就是说换 S31 后，USB 侧的 ~1.2 MB/s 天花板抬到 ~20 MB/s，SD 侧 4-bit
UHS-I 也不再是 1-bit 的 5 MB/s 级别——瓶颈会变成卡本身的速度
（普通 UHS-I 卡读 40–90 MB/s、写 10–30 MB/s）。

限制：
- S31 的 SDHOST 走 SD 引脚（slot0 GPIO20–25 / slot1 GPIO35–40），不是所有开发板
  都引出了 4-bit；**用 S31 造板子时需要把 4-bit + UHS 的 SD 引脚引出来**。
- 需要主机侧也有 USB 2.0 HS（现代 PC 的 USB 2.0/3.x 口都支持）。
- 协议 v1 不用改；S31 固件同样实现 0xFF 接口 + bulk（`wMaxPacketSize=512`）。
  主机 `card_usb.c` 只要把 bulk 传输块大小调大（一次最多 128 扇区已够）。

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
