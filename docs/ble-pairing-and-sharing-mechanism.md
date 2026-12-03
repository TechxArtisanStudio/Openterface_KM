# BLE 配对、可见性与设备分享机制说明

本文说明 Openterface KM 固件中 BLE 配对、bond 管理、广播可见性、一次性邀请码和多设备共享（交接窗口）的完整机制。内容基于 2026-12-02 的代码状态，与实现保持一致。

## 1. 术语与边界

| 术语 | 含义 |
| --- | --- |
| Central | 主动发起连接的设备，通常是手机或电脑 |
| Peripheral | 本固件所在的 BLE 从设备，即 KVM 控制器 |
| bond | 配对成功后保存在 NV/Flash 中的长期密钥（LTK/IRK 等）记录 |
| max_bonds | 允许保存的最大 bond 数，范围 1..4，默认 2 |
| 白名单（White List） | 链路层过滤表，只有表内地址可扫描/连接，取决于过滤策略 |
| 解析列表（Resolving List） | 保存对端 IRK，用于识别手机轮换的随机私有地址 |
| advData | 广播包数据，被动扫描即可看到 |
| scanRspData | 扫描响应数据，只有主动扫描请求后才会返回 |
| 连接槽位 | 协议栈可同时维持的外设连接数，当前为 2（主链路 + 共控链路） |
| 交接窗口 | `0x22 0x0D` 打开的短广播窗口（10..60 s），供第二台手机接入 |

关键代码位置：

- `APP/ble_pair_config.c/.h`：Flash 中持久化的配对配置
- `APP/peripheral.c`：GAP 角色、广播策略、配对回调、CH9329 安全命令
- `APP/include/peripheral.h`：TMOS 事件定义
- `HAL/include/config.h`：`PERIPHERAL_MAX_CONNECTION` 编译期配置

## 2. 整体状态机

```mermaid
flowchart TD
    A[开机 / 广播中] --> B{Central 发起连接}
    B -- 拒绝 --> A
    B -- 接受 --> C[链路建立, 记录 connHandle]
    C --> D[4 ms 后主动请求加密]
    D --> E{链路已加密?}
    E -- 否 --> F[CH9329 / BLE 安全命令不可用]
    E -- 是 --> G{GAPBOND_BOND_COUNT < max_bonds?}
    G -- 否 --> H[pairMode = NO_PAIRING]
    G -- 是 --> I[pairMode = WAIT_FOR_REQ]
    H --> J[已绑定设备用 LTK 重连]
    I --> K[新设备触发配对]
    K --> L[PasscodeCB 返回 PIN 或邀请码]
    L --> M[配对成功, 写入 bond]
    M --> N[连接中]
    N --> O[断开连接]
    O --> P[按当前可见性策略重建广播]
    P --> A
```

要点：

1. 链路建立后固件主动请求加密，避免手机在 CCCD 写入时因未加密而收到 ATT 0x0F 后放弃订阅。
2. 只有加密链路上的 BLE 安全命令才被接受；USB 是始终可用的管理通道。
3. `NO_PAIRING` 只阻止新的配对请求，已绑定手机用存储的 LTK 重连不受影响。

## 3. 配对配置与 Flash 记录

### 3.1 PIN 与槽位

- 出厂 PIN：`666666`。
- 可通过 `0x22 0x04` 设置覆盖 PIN，范围 0..999999，必须是 6 位 ASCII 数字。
- `GetEffectivePin()` 返回覆盖 PIN（若设置）或出厂 PIN。
- `max_bonds` 可通过 `0x22 0x05` 设置，范围 1..4，仅 USB 允许；**默认 2**，与 `PERIPHERAL_MAX_CONNECTION=2` 对应——两台手机可以各自绑定并共享控制。
- `0x22 0x03` 读取当前 bond 数量和配置的槽位数。

### 3.2 Flash 记录布局

单页 `0x0806A000`，一页只保存一条记录，写操作均为人工触发，不做磨损均衡。

| 偏移 | 字段 | 说明 |
| --- | --- | --- |
| 0x00 | magic | `0x50454C42`，即 ASCII "BLEP" |
| 0x04 | record_version | 固定为 1 |
| 0x05 | max_bonds | 1..4，默认 2 |
| 0x06 | has_pin_override | 0 或 1 |
| 0x07 | visibility | 0=始终可见，1=仅已绑定可连 |
| 0x08 | pin_override | 0..999999，无覆盖时为 0 |
| 0x0C | sequence | 写序号，每次写递增 |
| 0x10 | crc | FNV-1a，覆盖除 crc 自身外的全部字节 |

兼容性：`visibility` 占用了原来的 padding 字节，magic/version/字段偏移/CRC 覆盖范围均未改变。旧记录全 0 或新值越界都会回落到默认 `0=始终可见`，因此不需要固件版本迁移。

### 3.3 配对模式刷新

`Peripheral_RefreshPairingMode()` 在开机、配对成功和出厂重置时调用：

```c
pairMode = (bondCount >= BLE_PairConfig_GetMaxBonds())
             ? GAPBOND_PAIRING_MODE_NO_PAIRING
             : GAPBOND_PAIRING_MODE_WAIT_FOR_REQ;
```

这是分享机制的关键约束：默认 `max_bonds=2` 时，前两台手机都能配对入库，第三台起需要先用 `0x22 0x05` 调大上限或删除旧设备。

## 4. 广播与可见性

### 4.1 广播数据结构

`Peripheral_RebuildAdvertData()` 统一生成广播数据：

- 前 7 字节是 Flags + 16-bit Service UUID。
- `visibility=0` 时，设备名放在 advData 中；`visibility=1` 且有 bond 时，设备名从 advData 移除，仅保留在 scanRspData。
- scanRspData 始终包含设备名和连接间隔范围。
- 传统广播/扫描响应上限 31 字节。20 字节名字占 22 字节，连接间隔占 7 字节，共 29 字节；TX Power Level 这个 AD structure 至少 3 字节，放不下时省略。名字上限保持 20，不做截断。

### 4.2 可见性策略

`Peripheral_ApplyAdvVisibility()` 是唯一的策略执行点，必须在无连接状态下调用。流程固定为：

1. 停广播；
2. 读取 bond 数和配置；
3. 设置 `GAPROLE_ADV_FILTER_POLICY`；
4. 重建 advData / scanRspData；
5. 开广播。

| visibility | bondCount | 过滤策略 | advData 中的名字 | 效果 |
| --- | --- | --- | --- | --- |
| 0（默认） | 任意 | `GAP_FILTER_POLICY_ALL` | 有 | 任何设备可扫描、可连接 |
| 1 | 0 | `GAP_FILTER_POLICY_ALL` | 有 | 无 bond 时完全开放，便于首次配对 |
| 1 | >0 | `GAP_FILTER_POLICY_WHITE` | 无 | 只有白名单设备可扫描/连接；白名单手机仍可从 scanRsp 读到名字 |

`GAPBOND_AUTO_SYNC_WL` 会在每次策略刷新时从 bond 记录重建白名单；`GAPBOND_AUTO_SYNC_RL` 同步解析列表，用于识别 iOS/Android 轮换的随机私有地址。

WCH 栈支持的过滤策略：

| 值 | 名称 | 扫描请求 | 连接请求 |
| --- | --- | --- | --- |
| 0x00 | `GAP_FILTER_POLICY_ALL` | 任意设备 | 任意设备 |
| 0x01 | `GAP_FILTER_POLICY_WHITE_SCAN` | 仅白名单 | 任意设备 |
| 0x02 | `GAP_FILTER_POLICY_WHITE_CON` | 任意设备 | 仅白名单 |
| 0x03 | `GAP_FILTER_POLICY_WHITE` | 仅白名单 | 仅白名单 |

连接中更改 advData 和过滤策略可能被 ROM 拒绝，因此连接中发生的配置变更只设置 `g_adv_visibility_pending`，等链路断开后再执行。开机、配对成功、断连、出厂重置、改可见性、改名字、切信道、测试模式结束都已收口到这个 helper。

**重启广播必须延迟执行**：角色层停止广播是异步的，`GAP_END_DISCOVERABLE_DONE_EVENT` 会在收尾时把使能位清零（`AdvertOffTime == 0` 时角色层强制 `gapRole_AdvEnabled = FALSE`）。如果在同一次调用里同步做“停→改参数→开”，随该事件到达的清零动作会覆盖刚刚置位的使能位，设备停在 WAITING 状态、不再广播。因此 `Peripheral_ApplyAdvVisibility()` 现在只做停止和参数设置，真正的重启通过 `SBP_ADV_RESTART_EVT` 延迟约 200 ms 执行；期间若建立了新链路则跳过本次重启，由该链路的断开路径重新应用策略。

## 5. 连接管理

- `HAL/include/config.h` 中 `PERIPHERAL_MAX_CONNECTION=2`，配套 `BLE_MEMHEAP_SIZE=10240`（build/makefile）。
- 应用层跟踪两条链路：主链路（`peripheralConnList`，拥有 BLE-Eth 隧道、参数更新、RSSI、MTU 等状态）和共控链路（`g_second_conn_handle`，仅记录 handle）。
- USB→BLE 的串口通知（`SBP_PROCESS_USBDATA_EVT`）发往两条链路：主链路失败触发重试，共控链路 best-effort；BLE-Eth 隧道只走主链路。
- 主链路断开而共控链路存活时，共控链路被提升为主链路（重置 MTU/连接参数缓存，`BLE_Eth_OnLinkLost()` 丢弃旧隧道状态）。
- 第三台手机（槽位已满）建立连接时会被立即断开。
- **ROM 硬约束（源码对照 TI/phy6222 血统 + 实测确认）**：角色层在已有链路时开启广播，`START_ADVERTISING_EVT` 会把广播类型强制为 `GAP_ADTYPE_ADV_NONCONN_IND`（不可连接非定向）。载荷对扫描器可见，但任何 Central 都无法通过它建立连接，且 iOS 设置及多数按"可连接"过滤的 App 根本不显示。因此**"旧机保持连接、新机直接扫到并连上"在本芯片上不可行**；第二台手机接入必须通过交接窗口（第 7 节）在设备完全空闲时完成广播。

## 6. CH9329 安全命令 `0x22`

| 子命令 | 功能 | 请求载荷 | 应答 | 权限 |
| --- | --- | --- | --- | --- |
| `0x01` | 打开配对窗口（已废弃） | — | `E2` | — |
| `0x02` | 出厂重置安全参数 | 无 | status，随后重启 | USB 或加密 BLE |
| `0x03` | 读取 bond 状态 | 无 | status, count, max_bonds | USB / BLE |
| `0x04` | 设置配对 PIN | 6 字节 ASCII | status | USB 或加密 BLE |
| `0x05` | 设置 bond 上限 | 1 字节 1..4 | status | 仅 USB |
| `0x06` | 读取 bond 上限 | 无 | status, max_bonds | USB / BLE |
| `0x07` | 读取有效 PIN | 无 | status + 6 字节 ASCII | USB 或加密 BLE |
| `0x08` | 设置配对后可见性 | 1 字节 0/1 | status | 仅 USB |
| `0x09` | 读取配对后可见性 | 无 | status, visibility | USB / BLE |
| `0x0A` | 生成一次性邀请码并自动打开交接窗口 | 2 字节 TTL（30..600 s） | status + 6 字节 ASCII + TTL | USB 或加密 BLE |
| `0x0B` | 取消邀请码 / 交接窗口 | 无 | status | USB 或加密 BLE |
| `0x0C` | 查询邀请码状态 | 无 | status, active, TTL 余量, 窗口开 (u8) | USB / BLE |
| `0x0D` | 打开交接窗口（开始添加设备） | 1 字节窗口秒数（10..60，钳位） | status, 实际秒数 | USB 或加密 BLE |

消歧规则：`0x22` 也用于 BLE-Eth ECM IP 命令，其载荷形状为 1/9/13/21 字节。上述新子命令的请求长度为 1、2 或 3 字节，不与已知形状冲突。

## 7. 多设备共享机制（邀请码 / 固定码 + 交接窗口）

### 7.1 设计约束（为什么必须断开旧机）

多台手机共享设备的目标是：**每台都可以绑定（固定 PIN 或一次性邀请码），多台可同时连接，控制权共用**。实现上受一个 ROM 硬约束支配：

> WCH 角色层（TI/phy6222 血统，已对照源码并在真机验证）：只要存在链路，`START_ADVERTISING_EVT` 就把广播类型强制为 `GAP_ADTYPE_ADV_NONCONN_IND`——手机扫不到（iOS 按可连接过滤）或扫到也连不上。

推论：**新手机要连上来，广播时段内设备必须处于完全空闲（0 链路）状态**。所以第二台手机的接入流程必然是"断开旧机 → 开放广播 → 新机连上配对 → 旧机回连（第二槽位）"。

### 7.2 配对凭据：固定码或一次性邀请码

- **固定码**：随时可用。`PasscodeCB()` 在无有效邀请码时返回预设 PIN（出厂 `666666`，可 `0x22 0x04` 覆盖）。
- **一次性邀请码**：`0x22 0x0A` 生成 6 位随机码 + TTL（30..600 s）。**只被第一次配对消费**（`BONDED` 成功即清除），输错码不消耗，TTL 内可重试。邀请有效期内广播强制开放、配对模式强制 `WAIT_FOR_REQ`，设备名回到广播数据。发码同时自动打开交接窗口（见 7.3）。

两种凭据可以混用：App 发了邀请码就走码，没发就直接用固定码。唯一的门槛是 bond 槽位：`bondCount >= max_bonds` 时配对模式为 `NO_PAIRING`（默认 2 槽，两台手机共享无需任何设置）。

### 7.3 交接窗口

App 发 `0x22 0x0A` 生成邀请码时**自动打开交接窗口**（默认 30 s）；`0x22 0x0D` 可在邀请码 TTL 内再次开窗（秒数 10..60，钳位后回显），也可在纯固定码路径下单独使用。固件行为：

1. 记录窗口到期时间；**不擦除任何 bond**。
2. 若当前有链路：应答先发出，约 400 ms 后断开旧机（`SBP_SHARE_DISCONNECT_EVT`，400 ms 是应答离开链路的传输下限，不是竞速猜测；旧机 App 会看到一次主动断开）。**"连接中保持旧机让新机直接连"在这颗 ROM 上不可行**——旧式广播连接中被强制为不可连接（iOS/Android 均不显示或拒绝连接），BLE 5.0 扩展可连接广播实验也在双平台实测失败（安卓同样无法连接）；且 ROM 协议栈为黑盒（参考手册中 BLE 5.3 区域标注 Reserved，无链路层寄存器文档，库符号表无广播参数 API），没有绕过手段。
3. 若空闲：立即按当前可见性策略刷新广播——窗口期内强制开放（全名 + `GAP_FILTER_POLICY_ALL` + 可连接），并把广播间隔临时提到 **20 ms**（`HANDOVER_ADV_INTERVAL`，协议最小值；平时 50 ms），手机一两轮扫描即可发现设备；关窗由统一的 `Peripheral_CloseHandoverWindow()` 恢复常规间隔与配对模式。
4. **窗口期最后 3 秒 LED 快闪**（`SBP_WINDOW_WARN_EVT`，RGB 环快闪蓝色 / KeyMod PWM LED 快闪）：提示双方窗口即将到期，到期后自动恢复正常指示。
5. **窗口期内旧机重连会被拒绝**：`LinkEstablished()` 识别出对端是旧机（连接建立时缓存的地址）且窗口开着，直接断开该连接。这是 ROM 提供的唯一可靠拒绝方式，不依赖任何时序。非旧机对端（受邀手机）正常接入。
6. **窗口到期**（周期任务检测，空闲时也保持周期任务运行）：关闭窗口，恢复正常可见性策略。旧机 App 自动重连即恢复一切。邀请码保留至 TTL，可再次 `0x0D` 开窗。
7. **新机配对成功**（`BONDED`）：消费邀请码并立即关闭窗口——此后旧机重连不再被拒，两台手机各自占用一个槽位同时在线（共控模式）。
8. **取消**（`0x0B`）：清邀请码 + 关窗口 + 撤销尚未执行的断链；若旧链路仍在则原样保留，若已断开则恢复广播供旧机重连。注意：开窗后旧机已被断开，BLE 通道发不了 `0x0B`，取消只能走 USB 或等窗口到期。

设计原则：**没有任何"猜时序"的环节**。唯一的固定延迟（400 ms）是"让应答先离开链路"的传输下限；其余全部由事件驱动（连接建立、配对完成、窗口到期），手机快慢只影响事件何时到来，不影响机制的正确性。旧机不会陷入"永远连不上"：窗口最长 60 秒且由用户主动触发，到期自动恢复。

时间基准：TMOS 系统时钟单位为 0.625 ms/tick（1600 tick/s）。窗口与邀请码 TTL 的换算统一走 `TMOS_TICKS_PER_SEC`——此前用 `×1000` 存在单位错误，30 s 窗口实际只开 18.75 s，已在 2026-12-03 修复。

### 7.4 行为时序

```mermaid
sequenceDiagram
    participant Host as USB/上位机
    participant FW as 固件
    participant Old as 旧手机
    participant New as 新手机

    Host->>FW: 0x22 0x0A + TTL
    FW-->>Host: status + 6位邀请码 + TTL
    FW->>FW: 自动打开交接窗口（默认 30 s）
    FW->>FW: 400 ms 后断开旧机（连接中广播物理不可行）
    Old->>FW: 链路断开
    FW->>FW: 空闲旧式可连接广播（全名 + 开放策略）
    New->>FW: 扫描到设备，发起连接，配对（邀请码或固定 PIN）
    FW->>FW: BONDED → 消费邀请码，关闭窗口
    Old->>FW: 旧机回连（第二槽位）
    Note over Old,New: 两台手机同时在线，共控模式
```

新机没来的退化路径：窗口到期 → 恢复正常广播策略 → 旧机回连 → 回到初始状态，仅损失窗口时长。

### 7.5 多连接并存

两台手机同时在线时：主链路拥有 BLE-Eth 隧道与全部链路级状态；USB→BLE 通知双发（共控链路 best-effort）。主链路断开时共控链路自动提升为主链路。共控链路上的手机同样会收到固件主动发起的加密请求（`SBP_SECURITY_REQ_EVT` 覆盖两条链路）。

身份判定注意：连接建立时缓存的对端地址（`g_owner_addr`）在"窗口开启 + 空闲"状态下用于识别旧机回连并拒绝；窗口关闭后同样的回连被正常接受。iOS 地址轮换不会误伤——轮换后的地址若不在解析列表匹配范围内，会被当作新对端处理，而窗口关闭后新对端本来就被放行。

## 8. 故障排查

| 现象 | 最可能原因 | 检查方式 |
| --- | --- | --- |
| 手机完全扫不到设备 | 广播未开启；或 `visibility=1` 且已有 bond 时 advData 隐藏了名字 | `0x22 0x09` 读可见性；用 nRF Connect 看是否有 FFF0 UUID |
| 能扫到但连接被拒 | `GAP_FILTER_POLICY_WHITE` 且设备不在白名单 | 关闭可见性限制或生成邀请码 |
| 连上但无法配对 | `pairMode=NO_PAIRING`（bond 槽位已满） | `0x22 0x03` 看 bond 数；临时把 `max_bonds` 调大 |
| 配对码错误 | 邀请码已过期或已被消费；或固定 PIN 被改过 | `0x22 0x0C` 查邀请码；`0x22 0x07` 读有效 PIN |
| 分享时新机扫不到 | 窗口未开或已过期：设备仍连接着时 ROM 只能发不可连接广播（iOS 不显示） | 发 `0x22 0x0A` 即自动开窗（旧机先断开）；`0x0C` 查窗口状态，必要时 `0x0D` 重新开窗 |
| 交接窗口内旧机连不上 | 窗口期内旧机回连被固件按设计拒绝（防止抢占广播窗口） | 窗口到期（最长 60 s）后自动恢复；或 App 发 `0x0B` 提前取消 |
| 交接后第三台手机连不上 | bond 槽位或连接槽位已满（默认各 2） | `0x22 0x03` 看 bond 数，`0x22 0x05` 调大上限；连接槽位固定 2 |
| 断开后设备彻底不再广播 | 停止广播与重启广播之间被 `GAP_END_DISCOVERABLE_DONE_EVENT` 清掉了使能位（已在 2026-12-02 修复：重启延迟到 `SBP_ADV_RESTART_EVT`） | 升级固件；复现时观察 LED 是否停在断开色 |

LED 状态约定：0=未初始化，1=广播，2=已连接，3=断开，4=错误，5=配对成功瞬间，6=配对失败瞬间。

## 9. 测试矩阵

| 编号 | 场景 | 预期 |
| --- | --- | --- |
| T1 | 未配对时任何手机可扫描、可配对 | 默认 PIN 666666 可用 |
| T2 | `visibility=1`，bond 已存在，已绑定手机重连 | 自动重连成功 |
| T3 | `visibility=1`，bond 已存在，陌生手机扫描 | advData 无名字；白名单策略生效 |
| T4 | `0x22 0x05` 把上限设为 4 | 第四台之后才拒绝新配对 |
| T5 | `0x22 0x04` 设置 PIN 后掉电重启 | 新 PIN 生效 |
| T6 | `0x22 0x08` 设置可见性后改名 | 名字策略仍生效，不泄漏到 advData |
| T7 | `0x22 0x0A` 生成邀请码，旧机在线 | 回包先返回，自动开窗，旧机约 400 ms 后断开 |
| T8 | `0x22 0x0D` 再次开窗（邀请码 TTL 内） | 旧机（若已回连）再次被断开，设备重新开放广播 |
| T9 | 新机在窗口期内用邀请码配对 | 配对成功，窗口关闭，邀请码被消费 |
| T10 | 新机在窗口期内用固定 PIN 配对（未发邀请码） | 同样成功——两种凭据可混用 |
| T11 | 窗口期内旧机重连 | 被立即断开（按设计拒绝） |
| T12 | 窗口到期没有新机来 | 恢复正常广播策略，旧机自动重连，一切如初 |
| T13 | 新机配对成功后旧机回连 | 两台手机同时在线（各占一个连接槽位），均能收到通知 |
| T14 | 新机输错码后重试 | TTL 内邀请码仍可用，输错不消耗 |
| T15 | `0x0B` 取消（窗口开着、旧机已断） | 广播恢复常态，旧机可直接重连，bond 完好 |
| T16 | `visibility=1`，新机配对后断开 | 白名单 + 隐藏名字恢复，未绑定设备被拒 |
| T17 | 两台手机在线时主链路断开 | 共控链路自动提升为主链路，设备继续工作 |
| T18 | 出厂重置 | bond、PIN 覆盖、槽位、可见性、邀请码、窗口全部回默认 |

## 10. 参考

- `docs/ble-pairing-design.md`：设计决策与原始测试矩阵
- `docs/ch9329-communication-protocol.md`：命令协议与字节格式
- `docs/pairing_code_guide.md`：配对码使用指南
- `docs/ble-pairing-security-user-guide.md`：面向用户的操作指南
