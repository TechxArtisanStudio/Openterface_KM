# 访客权限收口方案

> 状态：待评审
> 前置：M1（配对即凭证，`49428aa`）、M2（配对时判定访客，`952c4fd`）、App 侧访客忘记设备（`bca0399`）
> 目标：让"访客不能管理设备"这句话在**每一条**管理命令上都成立，并把剩余的两个实测问题结掉

---

## 1. 为什么还需要这个方案

M2 把访客的判定从"运行时猜"改成了"配对时记"：一次性邀请码配对的链路记进 `g_guest_link`，之后 `Peripheral_AuthorityAllowed()` 对它返回 0。

问题在于，这个门是**逐个命令手动安装**的。当前装好的只有 8 处：

| 命令 | 含义 | 门控 |
|---|---|---|
| `0x22 0x02` | 擦除全部 bond + 复位 PIN + 槽位 + 可见性 | ✅ |
| `0x22 0x04` | 写配对码 | ✅ |
| `0x22 0x07` | 读配对码 | ✅ |
| `0x22 0x0A` | 签发一次性邀请码 | ✅ |
| `0x22 0x0B` | 取消邀请 | ✅ |
| `0x22 0x0D` | 打开交接窗口 | ✅ |
| `0x23` | 改蓝牙名 | ✅ |
| `0x26` | 写 ECM 网络配置 | ✅ |
| `0x31` | 系统复位 | ✅ |

而下面这些**没有**：

| 命令 | 含义 | 后果 |
|---|---|---|
| `0x30 0x01` | 写 USB 人格（落 Flash） | 访客可把设备改成 HID+ECM 或纯 HID，机主下次插上发现行为变了 |
| `0x30 0x02` | 清除 USB 人格 | 同上 |
| `0x30 0x03` | 立即重启 | 访客可随时踢掉机主，无需等断电 |
| `0x33 0x01` | `FLASH_EnterBootloader()` | 访客可把设备推进 bootloader |
| `0x19 0x01` | 设广播信道图 / 连续发射测试 | 访客可让设备广播不出来（DoS） |

这不是新增的回归——在 M2 之前访客本来就有全部权限，`0x30` 敞开是自洽的。是 M2 **把这条门变成了安全边界**，于是门上的缺口就从"无所谓"变成了"漏洞"。

结论：继续一个一个补门是错的方向，因为下次加命令还会漏。方案的主线是**把默认值反过来**。

---

## 2. P0：门控从白名单反过来（fail-closed）

### 2.1 设计

现在是"黑名单"：默认放行，逐条拒绝。改成"白名单"：**访客只允许 KVM 命令集，其余一律拒绝**。

```c
/* peripheral.c */

/* Commands a guest link may use. Everything else is management and is
 * refused for the whole life of the link. Written as an allow-list on
 * purpose: a command added later is denied to guests until someone
 * deliberately adds it here, which is the failure direction we want. */
static uint8_t Peripheral_IsGuestCommand(uint8_t cmd_code)
{
    switch (cmd_code)
    {
    case CMD_GET_INFO:              /* 0x01 - version string, no side effect */
    case CMD_SEND_KB_GENERAL_DATA:  /* 0x02 */
    case CMD_SEND_KB_MEDIA_DATA:    /* 0x03 */
    case CMD_SEND_MS_ABS_DATA:      /* 0x04 */
    case CMD_SEND_MS_REL_DATA:      /* 0x05 */
    case CMD_GET_PARA_CFG:          /* 0x08 - fixed compatibility block */
        return 1u;
    default:
        return 0u;
    }
}

uint8_t Peripheral_IsGuestLink(void)
{
    uint8_t link_known = (g_current_link != GAP_CONNHANDLE_INIT &&
                          g_current_link != PERIPHERAL_NO_LINK) ? 1u : 0u;
    if (Peripheral_GetBleCh9329Response() == BLE_CH9329_RESP_USB)
    {
        return (link_known && g_current_link == g_guest_link) ? 1u : 0u;
    }
    /* BLE frame with no attributable link fails closed, same as before. */
    return 1u;
}
```

然后在命令分发入口，`switch (cmd_code)` 之前加一次判断：

```c
#ifdef ENABLE_BLE
    if (Peripheral_IsGuestLink() && !Peripheral_IsGuestCommand(cmd_code))
    {
        uint8_t denied = STATUS_ERR_DENIED;
        CH9329_SendResponse(addr, cmd_code, &denied, 1, 0);
        return;
    }
#endif
```

### 2.2 为什么放在分发入口而不是各 case 里

- 一处生效，覆盖 `0x22 / 0x23 / 0x26 / 0x27 / 0x30 / 0x31 / 0x33 / 0x19` 全部，不需要再逐条追。
- 新增命令默认对访客关闭，漏装门的可能性消失。
- 原来那 9 处 `Peripheral_AuthorityAllowed()` 可以保留（冗余但无害），也可以逐步删掉——建议**保留**，因为它们表达了"这条命令即使不是访客也要额外确认"的语义，且删改面大。

### 2.3 需要确认的三件事

1. **`0x27`（读 ECM 配置）要不要给访客**：读 IP 属于信息泄露但不改变状态。倾向**拒绝**，因为访客拿到 IP 就能扫内网。App 侧 `ECMIPFailure.managementLocked` 已有对应文案，不会变成白屏。
2. **`0x22 0x03`（读 bond 数量）和 `0x06`（读槽位数）**：无害，可以留在放行集里，也可以一起拒。倾向**放行**，因为连接页要用它们渲染槽位提示。
3. **`0x30 0x00`（读 USB 人格）**：无副作用，倾向放行。但 `0x30` 的子命令是同一个 `cmd_code`，白名单按 `cmd_code` 判定无法区分 `0x00` 与 `0x03`。**处理办法**：`0x30` 整条拒绝给访客（访客不需要知道 USB 人格），或者把白名单细化到 `(cmd_code, sub_cmd)`。倾向**整条拒绝**，简单且没有真实损失。

### 2.4 工作量与风险

- 约 60 行（含注释），无 RAM 增量，无 Flash 增量可忽略。
- 风险点：白名单漏掉某个 KVM 命令会让访客键鼠失效。**必须**用真实键鼠把 `0x02/0x03/0x04/0x05` 全打一遍（含绝对坐标和滚轮）。
- 回退：删掉分发入口那 6 行即可，其余代码不动。

---

## 3. P1：`0x33` 调试命令的处理

`CMD_ISP_DEBUG`（`0x33`）是 Phase 1 诊断入口，子命令 `0x01` 直接调 `FLASH_EnterBootloader()`，且没有任何编译开关。

两个选择：

- **A（推荐）**：把它关进 `#ifdef ENABLE_ISP_DEBUG`，默认不编译。它是调查阶段的工具，量产固件没有理由留着。
- **B**：保留但加上 `Peripheral_AuthorityAllowed()`，仅 USB 可用。

选 A。理由：一条能进 bootloader 的命令不应该存在于出货镜像里，哪怕它被门挡着——门是软件，bootloader 是最后一道防线。

顺带：`0x32`（`CMD_ENTER_ISP_MODE`）目前只打日志、回 success，不做实际动作，留着无害，但同样建议一起收进同一个宏，避免以后有人给它补上实现。

---

## 4. P1：USB CDC 开端口首帧丢失

### 4.1 已确认的事实

| 项 | 结论 |
|---|---|
| 回包是否正常 | 正常。`0x01`、`0x22 *`、`0x30`、错误码都能收到，之前的"完全无回包"是误判 |
| 丢失位置 | **输入侧**。`0x22 0x0A` 作为首帧发出后，紧跟的 `0x0C` 报 `active=0`，说明 `0x0A` 没被解析 |
| 频率 | 只在打开端口后的第一帧出现；同一会话内连发 120 帧，0 丢失 |
| 仓库工具 | 两个测试脚本硬编码端口（`/dev/cu.usbmodem211201`、`COM5`），换机器即失败，与本问题无关但会干扰复现 |

### 4.2 需要定位的问题

首帧是丢在 **USB 接收中断 → EP5 ring buffer → `USB_DataRx_To_KMHandle()` 消费**这条链的哪一段。三个候选：

1. `CDC_Receive` 回调在 `USBD_Start()` 之前注册，第一包到达时 `pData` 还是空指针 → 直接丢；
2. EP5 ring buffer 的 `write/read` 指针在枚举完成时不同步，第一包的 `len` 被写成 0；
3. `USB_DataRx_To_KMHandle()` 在首帧时 `RingMemBLE`/EP5 两个缓冲都空，走了 early-return，但没把已取出的字节放回。

### 4.3 提议的定位手段（临时插桩，抓完即撤）

你定过"不要往固件里加日志"，所以这里走**最小侵入**：

- 在 EP5 接收回调和 `USB_DataRx_To_KMHandle()` 各加**一个静态计数器**，不打印，只累加；
- 加一条只在 USB 侧生效的只读命令（复用 `0x22` 一个未用子命令号，如 `0x1F`）读回两个计数；
- 脚本连发 5 次"开端口 → 发一帧 → 读计数 → 关端口"，对比"收到"与"解析"的差值，即可判定丢在哪一段；
- 定位后**整段删除**，不进提交。

如果这个侵入度你也觉得过了，备选是纯主机侧：用 `dtrace`/`usbdump` 看主机发出的第一包是否真的离开了主机。这能排除"主机没发"，但不能排除"设备没收到"。**建议还是做固件侧计数**，因为它是唯一能区分第 1/2/3 种情况的办法。

---

## 5. P2：纵深防御与已知限制

### 5.1 `g_guest_link` 是单变量

`PERIPHERAL_MAX_CONNECTION = 2`，但访客链路只有一个变量。理论上两条访客链路同时在线时，后配对的会覆盖前者，前者重新获得机主权限。

**可达性分析**（结论：实际很难触发，但应该修）：

- `0x0A` 签发邀请码时会打开交接窗口，约 400 ms 后踢掉当前链路；
- 设备只在空闲时广播，且连接态下只能发 NONCONN 广播，手机不会连；
- 访客无法签发第二个邀请码（`0x0A` 已被门挡）。

所以要让两条访客链路同时存在，需要设备在已连接状态下接受新的配对，而这条路径只存在于 `g_second_conn_handle` 的"窗口外"分支里。

**修法**：`uint16_t g_guest_link[PERIPHERAL_MAX_CONNECTION]`，配对的线性查找，断开时按 handle 清零。约 40 行，RAM +2 字节。`g_guest_addr` 同样数组化（+6 字节）。

评级 P2 不是因为问题不严重，而是因为前置条件苛刻。如果你希望一次做完，可以并进第 2 节一起提。

### 5.2 `g_guest_addr` 在隐私地址下失效

已实测：macOS 重连后上报的地址会变，`Peripheral_IsOwnerAddr()` 因此判为不同设备。iOS 同理（RPA 轮换）。

这意味着"iOS 在 SMP 后立刻重开 GATT"这个窗口的兜底是**尽力而为**，不是保证。**不要**在文档里把它写成保证。

真正的保证来自另一件事：访客 bond 不落 SNV，邀请码在配对成功时即被 `Peripheral_ClearInvite()` 消耗，所以访客断链后**无法重连**，只能等机主发新码。这是设计意图（你要求的"一次会话"），不是缺陷——但必须在用户手册里明说，否则会被当成"断线后连不上"的 bug 报上来。

### 5.3 App 侧 `suppressAutoReconnect` 的全局副作用

访客分支里设了 `suppressAutoReconnect = true`，而这个标志是**全局**的，且只在 `beginConnecting` 里复位。结果是：访客设备断链后，用户手里的另一台（机主）设备也不会被自动重连，直到手动点一次。

修复只有一行——删掉访客分支里的 `suppressAutoReconnect = true`。墓碑（`ble_no_auto_connect_uuids`）已经能阻止对这台设备的自动重连，全局标志在这里既冗余又有害。

```swift
if guestLinkIdentifier == peripheral.identifier {
    guestLinkIdentifier = nil
-   suppressAutoReconnect = true          // 全局的，会连累别的设备
    suppressAutoConnect(for: peripheral.identifier)
```

---

## 6. 实施顺序

| 批次 | 内容 | 前置 | 验证方式 |
|---|---|---|---|
| **B1** | 第 2 节白名单门控 + 第 3 节关掉 `0x33` | 无 | 烧录后用访客码连，逐条打 `0x30/0x31/0x33/0x19/0x23/0x26/0x27` 应全 `0xE7`；键鼠四类命令应正常 |
| **B2** | 第 5.3 节 App 一行修复 | 无 | 两台设备，一台访客断链后另一台应自动重连 |
| **B3** | 第 4 节首帧定位（临时插桩） | 你的许可 | 计数差值定位到具体一段，修完后连发 50 次开端口不再丢 |
| **B4** | 第 5.1 节 `g_guest_link` 数组化 | B1 | 单链路回归即可，双访客链路难以构造，靠代码审查 |
| **B5** | 文档同步 | B1 | 见第 7 节 |

B1 是唯一的必做项，其余可以按你的节奏。

---

## 7. 文档要改的地方

| 文件 | 改什么 |
|---|---|
| `ble-owner-authority-plan-m2-guest-isolation.md` | 补 `COMPLETE \|\| BONDED` 判据、`g_guest_addr` 兜底与其失效条件、临时码不产生 SNV bond、白名单门控 |
| `ble-pairing-and-sharing-mechanism.md` | 明确"访客 = 一次会话"，断链后不可重连，必须换新码 |
| `ble-pairing-security-user-guide.md` | 用户视角：访客能看到什么、不能做什么、断了怎么办、插 USB 为什么就有全权限 |
| `ch9329-communication-protocol.md` | `0xE7` 的完整触发命令表（现在是 8 条，B1 之后是全部管理命令） |
| `pairing_code_guide.md` | 一次性码的有效期与消耗时机 |

关于"插 USB 就有全权限"：这是**设计**，不是漏洞——物理接触就是最高凭证，也是机主修好一台被访客搞乱的设备的唯一入口。文档要正面写清楚，否则会被读成越权。

---

## 8. 验收清单

B1 完成后逐条打勾：

- [ ] 访客码连上，键鼠可用（`0x02/0x03/0x04/0x05` 四类全过）
- [ ] 访客码连上，`0x23` 改名 → `0xE7`
- [ ] 访客码连上，`0x26` 写 IP → `0xE7`
- [ ] 访客码连上，`0x30` 任意子命令 → `0xE7`，且**重启后 USB 人格未变**
- [ ] 访客码连上，`0x31` → `0xE7`，设备未重启
- [ ] 访客码连上，`0x33` → 命令不存在（已编译掉）
- [ ] 访客码连上，`0x19` 设信道图 → `0xE7`
- [ ] 机主码连上，上述全部成功
- [ ] 机主码连上，USB 插上后上述全部成功
- [ ] 访客断链 → 设备重启 → 访客码无法重连（邀请码已消耗）
- [ ] 访客断链 → App 显示「分享已结束」、设备仍可扫描、用新码可全新配对

---

## 9. 明确不做

- **不做**运行时身份解析（ROM 没有 bond 枚举，也没有身份查询 API，做不出来）
- **不做**访客的"部分管理权限"分级（两级已经够用，分级只会增加解释成本）
- **不恢复** `0x0E` unlock（已删，且与新模型冲突）
- **不改** `FIRMWARE_VERSION`（按你的决定保持 `0x06`）
- **不引入**新的持久化结构（墓碑、白名单都在 RAM 或已有 Flash 记录里）
