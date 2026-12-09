# Guest isolation (M2) — 方案

状态：**方案待评审**（2026-12-09）。M1 已上线并移除了管理门禁，本文解决 M1 留下的唯一缺口：
**用一次性邀请码配对进来的手机，目前与机主设备同权。**

## 1. 目标

| 身份 | 判定依据 | 权限 |
|---|---|---|
| 机主设备 | 用长期配对码完成配对 | 全权，**无 unlock 步骤** |
| 访客设备 | 用一次性邀请码完成配对 | 只能使用 KVM（HID / BLE-Eth 隧道），管理命令一律 `0xE7` |
| USB | 物理接触 | 全权（恢复路径，永远保留） |

硬性约束：**不允许再引入"每次连接输一次配对码"**。M1 之前的 revision 2 就是死在这里。

## 2. 机制：配对时登记，连接时比对

ROM 不提供 bond 枚举、也不提供 bond→连接 的映射，但两个回调给了我们需要的原料：

```c
/* 配对过程中被调用，deviceAddr 就是对端地址 */
static void Peripheral_PasscodeCB(uint8_t *deviceAddr, uint16_t conn, ...)
{
    if (Peripheral_InviteActive()) {
        Guest_Record(deviceAddr);   /* 本次配对用的是邀请码 ⇒ 访客 */
    }
}
```

```c
/* 链路建立事件里带对端地址 */
typedef struct {
    uint8_t devAddrType;
    uint8_t devAddr[B_ADDR_LEN];
    uint16_t connectionHandle;
    ...
} gapEstLinkReqEvent_t;
```

门禁即可写成查表：

```c
uint8_t Peripheral_AuthorityAllowed(void)
{
    if (origin == USB) return 1u;
    return Guest_Contains(g_link_addr, g_link_addr_type) ? 0u : 1u;
}
```

不再有任何 bond 计数、不再有 unlock。访客限制是**属性**，不是每次都要证明的东西。

## 3. 唯一的未知：地址是否稳定

iOS / Android 在绑定后使用 RPA，地址会轮换。问题在于 **ROM 上报的是 RPA 还是已解析的身份地址**。
WCH 没有文档，只能实测：

**实验（约 5 分钟）**
1. 一台已配对的 iPhone 连接设备；
2. 固件在 `GAP_LINK_ESTABLISHED_EVENT` 里把 `devAddrType` + `devAddr` 打到 USB 串口；
3. 断开重连 3 次，比较 6 字节地址。

| 结果 | 结论 |
|---|---|
| 3 次一致 | controller 已用 resolving list 解析 → 白名单方案成立，按 §2 实现 |
| 每次都变 | 拿到的是 RPA → 见 §4 备选 |

## 4. 备选（地址不稳定时）

- **B1 fail-open（默认放行）**：只有命中访客表才限制。实现成本最低，但地址轮换会让访客"越权成功"——等于没做隔离，只是概率性生效。
- **B2 窗口期限制**：邀请有效期内 + 首条新 bond 建立后的 N 分钟内限制所有 BLE 管理命令，窗口过后放行。访客断开重连即越权。
- **B3 分享即临时**：邀请码产生的 bond 在访客断开时删除（`GAPBOND_ERASE_SINGLEBOND` 需要地址，同样受制于 §3）。
- **B4 放弃隔离**：明确写进文档「分享 = 交出管理权，只借给信任的人」，并保留 5 秒 BOOT 复位作为事后补救。

若 §3 实验失败，建议选 **B4 + 文档明示**，而不是 B1/B2 这类"看起来有隔离、实际能被绕过"的方案——安全特性不应该给出虚假保证。

## 5. 存储

访客表：最多 8 条 ×（1 字节 type + 6 字节地址 + 1 字节有效位）= 64 字节，加 CRC 后仍在一页 Flash 内。

- 首选新开一页，例如 `0x08070000`（需先确认未被占用；`BLE_SNV_ADDR` 是 `0x08077800..0x08077FFF`）；
- 次选复用 `BLE_PAIR_FLASH_ADDR` 的记录并升 `record_version`。代价：旧配置被判无效 → 回到默认（4 槽、`666666`、可见性 always）。对已分享的设备等于丢配置，必须在发布说明里写清。

淘汰策略：表满时覆盖最旧一条（FIFO），并在响应里带一个"N 条访客"计数供 App 展示。

## 6. 代码改动点

| 位置 | 改动 |
|---|---|
| `APP/peripheral.c` `Peripheral_PasscodeCB` | 邀请码生效时登记 `deviceAddr` |
| `APP/peripheral.c` 链路建立处理 | 缓存 `devAddr`/`devAddrType` 到 `g_link_*`，断开清空 |
| `APP/peripheral.c` `Peripheral_AuthorityAllowed` | 改为 `Guest_Contains()` 查表 |
| 新增 `APP/ble_guest_list.c/.h` | 表结构、CRC、Flash 读写、FIFO 淘汰 |
| `0x02` 复位 | 一并清空访客表 |
| `0x0E` | **保持不改权限**（仅兼容），避免重新引入 unlock 心智 |
| App | 分享页显示"N 台访客设备"；访客端管理项置灰并说明原因 |

### 6.1 App 侧遗留物（M1 之后应清理）

M1 让 `0xE7` 不再出现，App 里为 revision 2 加的解锁 UI 就成了死代码：

- `BLEManager`：`SecurityRequest.unlock`、`unlockManagement(with:)`、`autoUnlockIfPossible()`、
  `isManagementUnlocked` / `needsManagementUnlock`、`cachedPIN` 缓存；
- `BLESecuritySheet`：`unlockSection` 与 `unlockPIN` 状态；
- 6 个语种里的 7 条解锁文案（`Unlock Management Access`、`Pairing code`、
  `Unlocked for this connection.`、五次锁定说明等）。

建议在 M2 落地时一并删除，或保留代码但把入口隐藏——留着会让下一个人以为还有解锁流程。
`managementLocked` 这个失败枚举本身仍有价值（M2 的访客限制会复用它）。

## 7. 测试计划

| # | 场景 | 期望 |
|---|---|---|
| M2-1 | 访客（邀请码配对）发 `0x23` / `0x04` / `0x0A` | `0xE7`，名称/码/邀请不变 |
| M2-2 | 访客断开重连 3 次后发 `0x23` | 仍 `0xE7`（地址轮换不影响判定） |
| M2-3 | 机主设备（长期码配对）发同样命令 | `0x00`，无需 unlock |
| M2-4 | 机主 + 访客同时在线 | 机主全权、访客受限，互不影响 |
| M2-5 | 访客表写满 8 条后再来一台访客 | 最旧一条被淘汰，新访客受限 |
| M2-6 | `0x22 0x02` 复位 | 访客表清空，之后不再限制任何人 |
| M2-7 | 访客发 HID / BLE-Eth 数据 | 正常工作（控制通道从不受门禁影响） |

## 8. 风险

- **RPA 不稳定是最大风险**，所以 §3 的实验必须在动手写代码之前完成；
- Flash 页若被占用，改动会波及已有配置版本；
- 访客表是"读多写少"，但要保证断电不产生半写记录（沿用 `BLE_PairConfig` 的 CRC + 单记录写法即可）。
