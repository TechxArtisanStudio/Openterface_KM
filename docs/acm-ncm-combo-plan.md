# CDC-ACM + CDC-NCM 组合工作模式（mode 9）计划

状态：**M1 已实施并设为默认**（固件代码、构建脚本、KeyCmd App 模式名；`kvmgo`、`keymod-plus` / `keymod-plus-beta` 默认 mode 9，`keymod-mini` 保持 mode 8；mode 9/8/7 均编译通过，待烧录做 M2–M4 实机验证）。端点级参考见 [usb-endpoint-map-mode9.md](usb-endpoint-map-mode9.md)。
适用：Openterface_KM 固件（CH32V208，host 侧 USBLIB 控制器 + target 侧 USBFS 控制器）与 KeyCmd macOS。

## 0. 结论

可行，建议新增一个独立编译的 USB 工作模式 **9**：

- 名称：`USB_WORK_MODE_HID_ACM_NCM_BRIDGE`，Makefile 名 `hid_acm_ncm_bridge`，构建参数 `USB_TRANSPORT=acm-ncm`
- host 侧（USBLIB，512 B PMA）：**CDC-NCM 网卡（IF0 comm + IF1 data） + CDC-ACM 串口（IF2 comm + IF3 data）**
- target 侧（USBFS）：与 mode 8 完全一致（4×HID + target NCM bridge），不改
- 串口继续承载 CH9329 控制命令（与 mode 1–7 的 USB 控制口相同），NCM 继续承载以太网帧 / SSH 终端

**host 端点布局直接对齐 ECM 组合模式（mode 7）**：

| 功能 | mode 7（ACM + ECM） | mode 9（ACM + NCM） |
| --- | --- | --- |
| ACM 通知 | EP1 IN interrupt | EP1 IN interrupt |
| ACM 数据 OUT | EP5 OUT bulk | EP5 OUT bulk |
| ACM 数据 IN | EP3 IN bulk | EP3 IN bulk |
| 网络通知 | EP2 IN interrupt（ECM） | EP2 IN interrupt（NCM） |
| 网络数据 OUT | EP6 OUT bulk | EP6 OUT bulk |
| 网络数据 IN | EP6 IN bulk | EP6 IN bulk |

端点号完全一致，差异只在 PMA 槽大小：ECM 的 EP6 是 32 B × 2，NCM 需要 64 B × 2 才能保持现有 mode 8 的吞吐（32 B 也能跑，但吞吐减半）。具体：EP2 `0x150`(16 B)、EP6 OUT `0x160`(64 B)、EP6 IN `0x1A0`(64 B)，EP4 空闲。

两点先说明：

1. **macOS / Linux 主机现在就能拿到“网卡 + 串口”**：mode 7 `hid_acm_ecm_bridge`（`./build.sh --ecm keymod-plus`）已经是 host CDC-ACM + host CDC-ECM + target ECM。仅为了让当前 Mac 上的 KeyCmd 通过 USB 直连，重编并烧录 mode 7 即可，不需要等 mode 9。mode 9 解决的是“网络侧保持 NCM（Windows 免驱）的同时把 COM 口加回来”。
2. **不能简单在 mode 8 上叠加 ACM**：CH32V20x USBLIB 的 `EP_TYPE` 按端点号共享（`usb_regs.h` 中 `_SetEPType` 操作同一个 `EPnR`），mode 8 的 EP5 IN 是 interrupt（NCM notify），而 ACM 的 EP5 OUT 是 bulk，二者同号不同类型，不能并存；另外 EP3 OUT（NCM RX）与 ACM EP3 IN 虽然同为 bulk，但 mode 8 的 PMA 地址重叠，且 mode 8 也没有为第二个接口预留 PMA。把 NCM 改到 ECM 现有的 EP2 + EP6（双向 bulk）后，既避开同号类型冲突，又让 ACM 端点保持 mode 1–7 的编号与地址不变。

## 1. 模式定义

```c
#define USB_WORK_MODE_HID_ACM_NCM_BRIDGE 9
```

| 宏 | mode 9 取值 | 说明 |
| --- | --- | --- |
| `USB_WORK_MODE_HAS_HOST_CDC_ACM` | 1 | 串口控制口，逻辑与 mode 1–7 相同 |
| `USB_WORK_MODE_HAS_HOST_CDC_NCM` | 1 | host 侧 NCM 网卡 |
| `USB_WORK_MODE_BRIDGE_NCM` | 1 | target 侧 NCM bridge，复用 mode 8 的 `ncm_bridge.c` |
| `USB_WORK_MODE_BRIDGE_TUNNEL` | 1 | 由 `BRIDGE_ECM || BRIDGE_NCM` 自动成立 |
| `USB_WORK_MODE_HAS_HOST_CDC_ECM` | 0 | 不编译 ECM |
| `USB_WORK_MODE_HAS_TARGET_CDC_ECM` | 0 | target 侧不跑 ECM |
| `USB_WORK_MODE_BRIDGE_ACM` / `_BRIDGE_ECM` | 0 / 0 | 无 ACM/ECM 桥 |
| `USB_WORK_MODE_HAS_HOST_ACM_AND_ECM` | 0 | 仅 mode 6/7 使用 |
| 新增 `USB_WORK_MODE_HAS_HOST_ACM_AND_NCM` | 1 | 等价于 `HAS_HOST_CDC_ACM && HAS_HOST_CDC_NCM`，用于设备描述符 IAD 判定与组合逻辑 |

`USB_WORK_MODE_RUNTIME_PROFILES` 保持 0（单模式编译）。mode 7 ↔ mode 9 的运行时切换因 RAM 不足不做（见 `cdc-ecm-vs-cdc-ncm.md` §6）。

## 2. 端点与 PMA 分配

原则：**ACM 三个端点保持 mode 1–7 的编号与 PMA 地址不动**（EP1 IN / EP5 OUT / EP3 IN，正在使用的 CH9329 串口路径零回归）；NCM 复用 ECM 组合模式（mode 7）的 EP2（通知）+ EP6（双向数据），使每个端点号的 `EP_TYPE` 唯一且与 mode 7 一致。

| 用途 | 端点 | 方向/类型 | 最大包 | PMA 地址 | PMA 大小 |
| --- | --- | --- | --- | --- | --- |
| ACM 通知 | EP1 | IN interrupt | 16 B | `0x0C0` | 16 B |
| ACM 数据 主机→设备 | EP5 | OUT bulk | 16 B（`DEF_USB_FS_PACK_LEN`） | `0x0D0` | 64 B（沿用现有槽） |
| ACM 数据 设备→主机 | EP3 | IN bulk | 64 B（CH9329 响应） | `0x110` | 64 B |
| NCM 通知 | EP2 | IN interrupt | 16 B | `0x150` | 16 B |
| NCM 数据 主机→设备 | EP6 | OUT bulk | 64 B（NTB 分片） | `0x160` | 64 B |
| NCM 数据 设备→主机 | EP6 | IN bulk | 64 B（NTB 分片） | `0x1A0` | 64 B |

- 已用：`0x000–0x03F` BTABLE(64) + EP0 RX/TX `0x040`/`0x080`(各 64) + 上述 288 B = **480 B (`0x1E0`)**，512 B PMA 剩 **32 B**（`0x1E0–0x1FF`）。EP4、EP7 空闲。
- 所有地址 16 B 对齐；EP6 双向 bulk 与 mode 7 ECM 的用法相同（`SetEPType(ENDP6, EP_BULK)` 一次设置，TX/RX 分地址与状态位）。
- 与 mode 7 对照：mode 7 的 EP2 在 `0x150`（16 B）、EP6 OUT 在 `0x180`（32 B）、EP6 IN 在 `0x1A0`（32 B），总 `0x1C0` = 448 B。mode 9 只是把 EP6 OUT 前移到 `0x160` 并扩到 64 B、EP6 IN 扩到 64 B，地址边界 `0x1E0` 不越界。
- EP5 RX 计数在 mode 9 设为 16（与描述符和 `UART2_Tx_Buf` 16 B 槽对齐），不要沿用 mode 7 的 64，避免主机发 64 B 时写穿下一槽。
- `usb_conf.h` 注释里的 “1KB PMA” 与实测 512 B 不符，顺手修正。

`usb_conf.h` 新增/调整：

```c
/* Mode 9 (ACM + NCM bridge): same endpoint numbers as mode 7 (ACM + ECM).
 * NCM notify on EP2 IN, NCM data on EP6 OUT/IN (bidirectional bulk, 64B slots). */
#define ENDP2_NCM_TXADDR    (0x150)   /* 16B, NCM notification IN */
#define ENDP6_NCM_RXADDR    (0x160)   /* 64B, NCM bulk OUT      */
#define ENDP6_NCM_TXADDR    (0x1A0)   /* 64B, NCM bulk IN       */
```

`NCM_USBD_*` 别名按模式选择：mode 8 保持 EP5/EP3/EP4；mode 9 为：

| 宏 | mode 9 |
| --- | --- |
| `NCM_USBD_INT_ENDP` / `NCM_USBD_INT_BUSY` / `NCM_USBD_EP_INT_IN` | ENDP2 / `USBD_Endp2_Busy` / `EP2_IN` |
| `NCM_USBD_BULK_OUT_ENDP` / `NCM_USBD_EP_BULK_OUT` | ENDP6 / `EP6_OUT` |
| `NCM_USBD_BULK_IN_ENDP` / `NCM_USBD_BULK_IN_BUSY` / `NCM_USBD_EP_BULK_IN` | ENDP6 / `USBD_Endp6_Busy` / `EP6_IN` |

## 3. 描述符设计

host 侧复合设备（`usb_desc.c` 新增 `USBD_AcmNcmConfigDescriptor[160]`）：

- 配置描述符：`wTotalLength = 160`，`bNumInterfaces = 4`，`bmAttributes = 0x80`，`MaxPower = 0x32`
- 设备描述符：`bDeviceClass/SubClass/Protocol = 0xEF / 0x02 / 0x01`（当前代码只在 `HAS_HOST_CDC_ECM` 时用 IAD 复合类，需把 mode 9 纳入）
- 接口布局：

| 接口 | 功能 | 端点 | 备注 |
| --- | --- | --- | --- |
| IF0 | NCM Communication | EP2 IN `0x82` interrupt 16 B, interval 16 | IAD: first=0, count=2, class 02, subclass 0D, protocol 00；Header / Union(0,1) / Ethernet Networking(iMAC=4, wMaxSegmentSize=1514) / NCM Functional(6 B, bcdNCM=1.00, bmNetworkCapabilities=0x01) |
| IF1 | NCM Data alt 0 / alt 1 | alt1: EP6 OUT `0x06` bulk 64 B + EP6 IN `0x86` bulk 64 B | `bInterfaceClass 0x0A`, `bInterfaceProtocol 0x01`（macOS 绑定 AppleUSBNCMData 的必要条件） |
| IF2 | ACM Communication | EP1 IN `0x81` interrupt 16 B, interval 1 | IAD: first=2, count=2, class 02, subclass 02, protocol 01；Header / Call Management / ACM / Union(2,3) |
| IF3 | ACM Data | EP5 OUT `0x05` bulk 16 B + EP3 IN `0x83` bulk 64 B | `bInterfaceClass 0x0A`, subclass/protocol 0 |

总长度：`9(cfg) + 85(NCM: 8 IAD + 9+5+5+13+6+7 + 9+9+7+7) + 66(ACM: 8 IAD + 9+5+5+4+5+7 + 9+7+7) = 160 B`。静态断言沿用现有 `typedef char ..._SizeCheck[...]` 写法。

- `usb_desc.h`：`USBD_SIZE_CONFIG_DESC` 条件表在 `BRIDGE_NCM` 之前增加 mode 9 → 160；extern 声明改为三路（mode 9 / mode 8 / 传统）。
- `usb_desc.c` 的 `#if USB_WORK_MODE_BRIDGE_NCM` 要拆成 `#if 模式9 ... #elif 模式8 ... #else ...`，否则 mode 9 会误编译成 94 B 的纯 NCM 描述符；`USBD_GetActiveConfigDescriptorData()` 的 `#else` 分支同样要加 mode 9 分支。
- 字符串索引 4 保持 = `USBD_StringNcmMac`（`String_Descriptor[]`、`USBD_MacString_Init()` 现有 `#if USB_WORK_MODE_BRIDGE_NCM` 对 mode 9 仍成立）。
- runtime 描述符（`USBD_RuntimeAcmConfigDescriptor` 等）本次不加，保持 `RUNTIME_PROFILES=0`。
- Windows host：Win11 自带 NCM 驱动，理论免驱；不使用 MS OS 描述符。若需兼容旧 Windows，可另开一阶段评估 MS OS descriptor（非本计划必做）。

## 4. 固件改动清单

### `APP/include/usb_work_mode.h`
- 增加 mode 9 定义、合法模式 `#if` 列表、`HAS_HOST_CDC_ACM` / `HAS_HOST_CDC_NCM` / `BRIDGE_NCM` 并入 mode 9，新增 `HAS_HOST_ACM_AND_NCM`。

### `APP/usb_mode_config.c`
- `mode_is_valid()`、`mode_is_runtime_supported()`（runtime 开启分支）加入 mode 9。
- `USB_ModeConfig_ModeHasHostCdcAcm()`、`ModeHasHostCdcNcm()`、`ModeBridgeNcm()` 返回 1；其余 `ModeHasHostCdcEcm/BridgeEcm/BridgeAcm/HasTargetCdc*/HasHostUac` 对 mode 9 返回 0。
- `USB_ModeConfig_GetCapabilityMask()`：非 runtime 分支 `1u << 9` 自动成立，无需改。

### `APP/USBLIB/CONFIG/usb_conf.h`
- 增加 mode 9 的 PMA 宏、`NCM_USBD_*` 别名（见 §2）。
- 回调屏蔽宏：`EP2_IN_Callback`、`EP6_IN_Callback`、`EP6_OUT_Callback` 不能对 mode 9 用 `NOP_Process`（现有条件为 `HAS_HOST_ACM_AND_ECM`，应扩展为 `HAS_HOST_ACM_AND_ECM || HAS_HOST_ACM_AND_NCM`）；`EP5_IN_Callback`/`EP3_OUT_Callback` 仅 mode 8 需要；`EP4_OUT_Callback` 保持真实函数（mode 8 NCM 使用，mode 9 不用）。

### `APP/USBLIB/CONFIG/usb_desc.c` / `usb_desc.h`
- 新复合描述符 160 B、尺寸表、extern、`GetActiveConfigDescriptorData` 分支、设备描述符 IAD 条件（见 §3）。

### `APP/USBLIB/CONFIG/usb_prop.c`
- `Config_Descriptor` 选择：mode 9 → `USBD_AcmNcmConfigDescriptor`。
- `USBD_Reset()` 端点初始化改为「按能力而不是按 `BRIDGE_NCM` 互斥」：
  - ACM（`HAS_HOST_CDC_ACM` 为真，含 mode 9）：EP1 IN interrupt `ENDP1_TXADDR`；EP3 IN bulk `ENDP3_TXADDR` TX_DIS；EP5 OUT bulk `ENDP5_BULK_RXADDR`，RX 计数 mode 9 用 16，RX_VALID。
  - NCM：
    - mode 8：保持现有 EP3 OUT / EP4 IN / EP5 IN 初始化与 `NCM_Bridge_HostLinkReset()`。
    - mode 9：与现有 `HAS_HOST_ACM_AND_ECM` 的 EP2/EP6 初始化同构：`SetEPType(ENDP2, EP_INTERRUPT); SetEPTxAddr(ENDP2, ENDP2_NCM_TXADDR); SetEPTxStatus(ENDP2, EP_TX_NAK);` `SetEPType(ENDP6, EP_BULK); SetEPRxAddr(ENDP6, ENDP6_NCM_RXADDR); SetEPRxCount(ENDP6, 64); SetEPTxAddr(ENDP6, ENDP6_NCM_TXADDR);` 初始 RX/TX DIS（或 RX_DIS、TX_DIS，等 host 选 alt1），清 DTOG；调 `NCM_Bridge_HostLinkReset()`。
  - busy 标志清零：mode 9 加 `USBD_Endp2_Busy = 0; USBD_Endp6_Busy = 0;`（`USBD_Endp4_Busy/Endp5_Busy` 在 mode 9 未用，保留定义无害）。
  - `NCM_Bridge_Init()` 的调用条件改为 `ActiveModeBridgeNcm()`（mode 9 成立）。
- `USBD_SetInterface_Impl()`：
  - mode 9 校验：IF0 alt0、IF1 alt0/1、IF2 alt0、IF3 alt0。
  - NCM data IF（mode 9 为 IF1，mode 8 也为 IF1）：`if (ActiveModeBridgeNcm() && iface == 1)` 内按模式分支：
    - mode 8：现有 EP3 OUT / EP4 IN 逻辑。
    - mode 9：alt=1 时 `_ClearDTOG_RX(ENDP6); _ClearDTOG_TX(ENDP6); SetEPRxAddr(ENDP6, ENDP6_NCM_RXADDR); SetEPRxCount(ENDP6, 64); SetEPRxStatus(ENDP6, EP_RX_VALID); SetEPTxAddr(ENDP6, ENDP6_NCM_TXADDR); SetEPTxStatus(ENDP6, EP_TX_NAK); g_host_ncm_data_if_active = 1;` alt=0 时 `SetEPRxStatus(ENDP6, EP_RX_DIS); SetEPTxStatus(ENDP6, EP_TX_DIS); g_host_ncm_data_if_active = 0;` 末尾 `NCM_Bridge_HostLinkReset();`。
- `USBD_SetConfiguration()` / `USBD_Status_In()`：现有 `ActiveModeHasHostCdcAcm()` 门控对 mode 9 生效（EP3 IN 使能、`USBD_EP3_AbortTx`），无需改动，但需确认 `UART2_USB_Init()` 在 mode 9 被调用（`!ActiveModeBridgeAcm()` 为真，成立）。
- 类请求：`USBD_Data_Setup`/`NoData_Setup` 已按请求号区分 NCM(0x80–0x8A) 与 ACM(0x20–0x22)，且注释已预留 ACM+NCM 组合；mode 9 两者同时为真可工作。建议增加 `pInformation->USBwIndex0` 接口号校验（NCM 请求仅 IF0，ACM 请求仅 IF2）作为防御。

### `APP/USBLIB/CONFIG/usb_endp.c`
- `USBD_ENDPx_DataUp()`：
  - EP3 的 `max_pack`：由 `ActiveModeBridgeEcm() ? 64 : 16` 改为 `(ActiveModeBridgeEcm() || ActiveModeBridgeNcm()) ? 64 : 16`，否则 mode 9 的 CH9329 响应被限制在 16 B。
  - EP2 分支（通知 IN，≤16 B）与 EP6 分支（bulk IN）目前只在 `#if USB_WORK_MODE_HAS_HOST_ACM_AND_ECM` 下编译；把条件扩展为 `HAS_HOST_ACM_AND_ECM || HAS_HOST_ACM_AND_NCM`，EP6 的 `len` 上限按模式取（mode 6/7 ECM 为 32 B，mode 9 NCM 为 `NCM_NTB_MAX_SIZE` / 64 B 分片）。EP2 通知模式 9 同样 16 B。
  - `USBD_Endp2_Busy` / `USBD_Endp6_Busy` 已是无条件定义，可直接复用。
- 回调：
  - `EP2_IN_Callback()`：现有 `#if HAS_HOST_ACM_AND_ECM` 块的判断扩为 `(ACM && ECM) || ActiveModeBridgeNcm()`（mode 9 清 `USBD_Endp2_Busy`）。
  - `EP6_OUT_Callback()`：现有块扩为 `HAS_HOST_ACM_AND_ECM || HAS_HOST_ACM_AND_NCM`；mode 9 分支读 64 B（缓冲 `uint8_t buf[64]`）→ `NCM_Bridge_HostRxPacket(buf, len)` → `SetEPRxCount(ENDP6, 64); SetEPRxValid(ENDP6)`；mode 6/7 保持 32 B ECM 逻辑。
  - `EP6_IN_Callback()`：同样扩展；mode 9 清 `USBD_Endp6_Busy` 并调 `NCM_Bridge_Poll()`；mode 6/7 只清 busy。
  - `EP5_OUT_Callback()`（ACM 数据 OUT）、`EP3_IN_Callback()`（ACM 响应完成）保持不变。
  - `EP3_OUT_Callback()`、`EP4_IN_Callback()`、`EP5_IN_Callback()` 的 NCM 逻辑仅 mode 8 需要，避免 mode 9 误触发；`EP4_OUT_Callback()` 在 mode 9 无动作（仅 UAC / mode 8 NCM 用）。

### `APP/ncm_bridge.c`
- 把主机侧 bulk IN 的硬编码端点换成宏：`ENDP4` → `NCM_USBD_BULK_IN_ENDP`，`USBD_Endp4_Busy` → `NCM_USBD_BULK_IN_BUSY`（约 line 2161/2182/2199）。
- `NCM_Bridge_HostLinkReset()` 清零的 busy 改为 `NCM_USBD_BULK_IN_BUSY` / `NCM_USBD_INT_BUSY`（line 1941–1942），并把 extern 声明同步改为对应 busy 变量（mode 9 为 `USBD_Endp6_Busy` / `USBD_Endp2_Busy`）。
- 通知发送已用 `NCM_USBD_INT_ENDP`，无需改。
- 诊断输出（line 1996–1998、2106 的 EP3/EP4/EP5 状态）在 mode 9 改为对应端点或加 `#if`。

### `APP/km_ring.c`、`APP/usbd_compostie_km.c`
- `km_ring.c` 响应队列条件已含 `ActiveModeHasHostCdcAcm()`，mode 9 自动经 EP3 IN 发 CH9329 响应。
- `usbd_compostie_km.c` `USB_DataRx_To_KMHandle()`：mode 9 下 `COMPILES_BRIDGE_NCM` 为真、`HAS_HOST_CDC_ACM` 为真；EP5 OUT 数据先判 `USBD_IsCh9329ModeCommandFrame` 再走 `HAS_HOST_CDC_ACM` 分支进 `CH9329_RxBuffer_Add`，符合预期。末尾 `SetEPRxValid(ENDP5)` 的 `#if HAS_HOST_ACM_AND_ECM` 仅 mode 6/7，mode 9 的 USB_Down_StopFlag 逻辑不要误用（保持现状即可，必要时补 mode 9）。
- `APP/UART/UART.h` 的 `DEF_USB_FS_PACK_LEN = 16` 不变。

### target 侧
- `APP/usbd_desc.c`、`ch32v20x_usbfs_device.c` 不改：target 侧仍按 `HAS_HOST_CDC_NCM` 枚举 4×HID + NCM，与 mode 8 相同。

## 5. 构建系统

- `build/Makefile`：
  - `USB_TRANSPORT` 允许值 `ncm ecm acm-ncm`；keymod-plus / keymod-plus-beta 选择表：
    `ecm → hid_acm_ecm_bridge`，`acm-ncm → hid_acm_ncm_bridge`，否则 `hid_ncm_bridge`。
  - 模式名表加 `hid_acm_ncm_bridge → USB_WORK_MODE_ID := 9`、`USB_WORK_MODE_ENABLE_UAC := 0`。
  - 注释补充 mode 9；`CFLAGS += -DUSB_WORK_MODE=9` 走现有逻辑。
  - `USB_WORK_MODE_RUNTIME_PROFILES ?= 0` 不变。
- `build.sh`：
  - 新增 `--acm-ncm`（默认仍 NCM），帮助说明「NCM 网络 + CDC-ACM COM 口」；与 `--ecm` 互斥。
  - 输出后缀 `-acm-ncm`（如 `openterface-km-firmware-keymod-plus-acm-ncm.bin`），使三份镜像可并存。
  - 第 170 行 NCM 警告补一句：mode 9 无此限制。
- `tools/build_firmware.sh`：补齐 mode 7/8/9 名称映射（当前只到 6，已过时），硬编码 `RUNTIME_PROFILES=0` 保留。

## 6. App 侧（KeyCmd macOS）

- `Sources/KeyCmdCore/HID/USBMode.swift`：新增 `case hidACMNCMBridge = 9`；`displayName = "HID + ACM + NCM bridge"`，`compactName = "ACM + NCM bridge"`；`enumeratesHostNIC` 加入该 case；更新文件头注释（模式表不再是 8 个）。
- `USBPortIdentity`：组合模式沿用同一 VID/PID `0x1A86:0xFE0C`，`PortIdentity.isKeyMod` 自动识别；`SerialTransport` 仍只枚举 `/dev/cu.usbmodem*`，连接面板 `wiredRows` 自动出现 `KeyMod USB <suffix>`，控制口 115200 8N1 逻辑不变，**传输层无需改动**。
- 可能的 UI 细节：模式名 `ACM + NCM bridge` 在 seat strip 的宽度；是否要在连接面板显示 NIC 状态（已有 `enumeratesHostNIC` 用途）。
- 测试：`Tests/KeyCmdCoreTests` 增加 `USBMode(rawValue: 9)` 解析与 `enumeratesHostNIC == true`、`USBModeStatus.parse` 含 mode 9 的帧；若 UI 字符串进 `Localizable.xcstrings`，按 `scripts/i18n.py` 规则补 10 种语言并跑 `python3 scripts/i18n.py check`（当前进度模式名是英文常量，通常无需 i18n）。
- 文档：`docs/multi-target.md` 等的「USB 控制口」说明可补一句：mode 9 同时提供 NCM 网卡与控制串口。

## 7. 资源预算与风险

| 项 | 现状 / 影响 |
| --- | --- |
| Flash | mode 8 image text ≈ 226 KB / 440 KB；新增 descriptor ~160 B + 约 1–2 KB 代码，无压力 |
| RAM | mode 8 构建仅剩约 1.8 KB（64 KB SRAM）。ACM 复用现有 `UART2_Tx_Buf`(1 KB) 与 `Uart` 结构，无新增大缓冲；但新回调栈帧、常量与对齐需实测 map，必须在编译后用 `size`/map 确认余量 |
| PMA | 480 / 512 B，较 mode 8 多 80 B，仍剩 32 B |
| EP_TYPE 共享 | 已通过把 NCM 移到 ECM 同款 EP2/EP6 规避；后续改动不得把不同传输类型塞到同号端点 |
| EP6 双向 | mode 7 ECM 已验证同号双向 bulk 可用；mode 9 仅把 PMA 槽从 32 B 扩到 64 B，需确认 `usb_endp.c` 中 EP6 回调与 `SetEPRxCount/SetEPRxAddr` 在 mode 9 下都按 64 B 设置（不能沿用 ECM 的 32 B 常量） |
| 类请求分发 | NCM 与 ACM 同时 active，靠请求号区分（无重叠）；建议补接口号校验 |
| Windows NCM | Win11 原生驱动预期可用；Win10 旧版可能仍需 MS OS descriptor，列为可选后续 |
| 与 mode 7/8 回归 | 改动都在 `BRIDGE_NCM` / `HAS_HOST_CDC_ACM` 条件分支，务必回归 mode 7（ACM+ECM）与 mode 8（NCM-only）构建及现有 CH9329 路径；EP6 回调扩展后重点回归 mode 6/7 ECM 的 32 B 路径 |
| 运行时切换 | 不做；模式保存与现有 0x30 记录一致，切换镜像后重新枚举 |

## 8. 里程碑与验证

- **M1 编译与静态检查**：完成 `usb_work_mode.h`、`usb_mode_config.c`、Makefile/构建脚本；编译 mode 9 通过，描述符 `sizeof == 160` 静态断言通过，增加 PMA 越界静态断言（`ENDP6_NCM_TXADDR + 64 <= 0x200`）；同时编译 mode 7、mode 8 确认无回归。
- **M2 macOS 枚举与串口**：烧录 `keymod-plus-acm-ncm`；`system_profiler SPUSBDataType`/`ioreg -p IOUSB` 看到复合设备 4 接口，端点布局与 mode 7 一致（EP1/5/3 ACM，EP2/6 NCM）；确认 `Openterface Host` NCM 网卡（`enXX`）与 `/dev/cu.usbmodem*` 同时出现；KeyCmd 扫描出现 USB 行并连接；`0x30` 查询返回 active mode 9；CH9329 键鼠 / `0x30` 命令响应正常（验证 EP3 IN 64 B 限制已修）。
- **M3 网络平面**：经 NCM 网卡完成 target IP 获取 / SSH 登录，同时保持串口控制口打开，二者互不干扰；检查 NCM 吞吐与现有 mode 8 持平（64 B 分片；若 EP6 只有 32 B 槽，吞吐会减半）。
- **M4 跨系统**：Linux host（`cdc_acm` + `cdc_ncm` 同设备双绑定）、Windows host（COM 口 + NCM 网卡）验证；target 侧 HID 与网络回归。
- **M5 回归与收尾**：`swift test`、`python3 scripts/i18n.py check`；固件 mode 1–8 编译矩阵；文档新增 `docs/usb-endpoint-map-mode9.md`，更新 `cdc-ecm-vs-cdc-ncm.md`、`ncm-architecture.md`、`build-and-flash-guide.md`；决定默认模式与发布镜像。

## 9. 待确认决策

1. 模式编号/命名：mode 9、`hid_acm_ncm_bridge`、`--acm-ncm` 是否 OK？
2. 默认值：**已决定并实施**——`keymod-plus` / `keymod-plus-beta` 的默认 transport 为 `acm-ncm`（mode 9），`keymod-mini` 保持 `ncm`（mode 8）；`--ncm` / `--ecm` 仍可显式构建非默认镜像，分别写 `-ncm` / `-ecm` 后缀。
3. 是否需要 Windows 旧版免驱的 MS OS 描述符（会额外增加描述符与测试成本）？
4. 是否需要同步在 KeyCmd App 里把模式 9 的名称/图标补齐并出一个小版本（否则只显示 `Unknown (9)`，但不影响 USB 串口连接）？

## 10. 备选方案对比

| 方案 | 内容 | 结论 |
| --- | --- | --- |
| A（本计划） | 新 mode 9；host 端点完全对齐 mode 7 ECM：ACM EP1 IN / EP5 OUT / EP3 IN，NCM EP2 IN notify + EP6 双向 bulk（PMA 64 B 槽） | 推荐：端点布局与 mode 7 一致，串口路径零回归，PMA 480/512 B |
| B | NCM 使用 EP2 notify + EP4 OUT + EP6 IN（三个独立方向） | 可行但多占一个端点号且描述符/代码与 ECM 不一致；无额外收益 |
| C | NCM 使用 mode 7 原样 EP6 32 B 槽 | PMA 更省（448 B），但 NCM 数据包降到 32 B，吞吐约为现有 mode 8 的一半；不建议作默认 |
| D | 运行时在 mode 7 与 mode 8 间切换 | 不可行：编译期结构体与 RAM 余量不足（文档 §6） |
| E | NCM 承载控制协议（不走 ACM） | 长期可探索，但 KeyCmd App/Windows 都要新协议，工作量远大 |

## 11. 实施记录（M1）

已落地的文件：

| 文件 | 改动 |
| --- | --- |
| `APP/include/usb_work_mode.h` | mode 9 定义与合法列表；`HAS_HOST_CDC_ACM`/`_NCM` 纳入 mode 9；`BRIDGE_NCM` 纳入 mode 9（`BRIDGE_TUNNEL` 自动成立）；新增 `HAS_HOST_ACM_AND_NCM`、`NCM_ONLY` |
| `APP/usb_mode_config.c` | `mode_is_valid`、runtime 支持、`ModeHasHostCdcAcm`、`ModeHasHostCdcNcm`、`ModeBridgeNcm` 纳入 mode 9 |
| `APP/USBLIB/CONFIG/usb_conf.h` | mode 9 PMA 宏（EP2 `0x150`、EP6 RX `0x160`、EP6 TX `0x1A0`）+ 边界断言；`NCM_USBD_*` 别名按 mode 9/8 分流；回调屏蔽按 `NCM_ONLY` / `HAS_HOST_ACM_AND_NCM` 拆分 |
| `APP/USBLIB/CONFIG/usb_desc.h/.c` | `USBD_SIZE_CONFIG_DESC = 160`、`USBD_AcmNcmConfigDescriptor[160]` + 尺寸断言、设备描述符 IAD、`GetActiveConfigDescriptorData` 分支 |
| `APP/USBLIB/CONFIG/usb_prop.c` | `Config_Descriptor`、Reset（EP2/EP6 初始化、EP5 仍为 ACM OUT、busy 清零）、SetInterface NCM 数据 alt1 用 EP6 64 B、`Get_Interface_Setting` 4 接口表 |
| `APP/USBLIB/CONFIG/usb_endp.c` | `EP2_IN`/`EP6_IN`/`EP6_OUT` 扩展到 mode 9；mode 8 专属回调加 `NCM_ONLY` 与 `!HasHostCdcAcm()` 防误命中；`DataUp` EP3 max_pack 含 NCM、EP6 max_pack 64/32 |
| `APP/ncm_bridge.c` | busy extern 与 `HostLinkReset`/诊断/`host_tx_feed`/poll 改用 `NCM_USBD_*` 别名 |
| `APP/usbd_compostie_km.c` | `USB_Down_StopFlag` 重挂 EP5 的条件纳入 `HAS_HOST_ACM_AND_NCM` |
| `build/Makefile` | `USB_TRANSPORT` 允许 `acm-ncm`；keymod-plus/-beta 映射 `hid_acm_ncm_bridge`；模式名表加 mode 9；keymod-mini 拒绝 `acm-ncm` |
| `build.sh` | `--acm-ncm`、帮助、输出后缀 `-acm-ncm` |
| `tools/build_firmware.sh` | 补齐 mode 7/8/9 名称映射 |
| KeyCmd `Sources/KeyCmdCore/HID/USBMode.swift` + `Tests/KeyCmdCoreTests/USBModeTests.swift` | `case hidACMNCMBridge = 9`、`HID + ACM + NCM bridge` / `ACM + NCM bridge`、`enumeratesHostNIC = true`、测试 |

编译验证（`keymod-plus`，BLE on，LTO on，runtime profiles 0）：

- mode 9：FLASH 240588 B（53.40%），RAM 61880 B（94.42%）
- mode 8：FLASH 240020 B（53.27%），RAM 61880 B（94.42%）
- mode 7：FLASH 236096 B（52.40%），RAM 53064 B（80.97%）

产物：`output/openterface-km-firmware-keymod-plus-acm-ncm.bin`。

待办（需实机配合）：烧录 mode 9 做 M2–M4（macOS 同时出现 NCM 网卡 + `/dev/cu.usbmodem*`、KeyCmd USB 行可连、SSH 经 NCM、Linux/Windows 回归）。
