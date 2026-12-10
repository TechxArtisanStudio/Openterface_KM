# M2 — 临时码：一次会话 + 无管理权

状态：**已实现**（2026-12-09，固件 revision 4；2026-12-10 修正两处机主锁死，见 §2.1 与 §4.3）。
四目标编译通过，0 警告。

M1（revision 3）把「配对即凭证」做到了位，但留下一个缺口：**用一次性邀请码配对进来的手机与机主同权，
而且断电之后还在**。本文记录 M2 的语义、实现与已知边界。

## 1. 语义

用户对「临时码」的定义只有两条，实现也只围绕这两条：

> 「不建立绑定，但是有一个内存的临时记录，断电之后再不能连接」
> 「临时码不能做上面所说的那几个功能」

| 身份 | 判定 | 权限 | 生命周期 |
|---|---|---|---|
| 机主（长期码配对） | 用 `666666` 或用户设定的码配对 | 全权 | 永久，写 SNV |
| 访客（临时码配对） | 用一次性邀请码配对 | 只能 KVM，管理命令 `0xE7` | 断电即失效 |
| USB | 物理接触 | 全权（恢复路径） | — |

不再有 unlock，不再要求每次连接输码，不做 bond 计数推断。

## 2. 断电失效怎么实现

`GAPBOND_BOND_AUTO`（`0x418`，Write Only）控制 bond 是否自动落盘。默认 `TRUE`。

这个开关是**整表级**的，不是"对某一条 bond 生效"，所以唯一要紧的问题是什么时候关。
当前实现让**每次配对开始前**自己决定（`Peripheral_PasscodeCB`）：

```c
if (Peripheral_InviteActive()) {
    Peripheral_SetBondPersistence(0);   /* 访客：bond 只进 RAM */
    passcode = g_inviteToken;
} else {
    Peripheral_SetBondPersistence(1);   /* 机主：bond 必须进 SNV */
    passcode = BLE_PairConfig_GetEffectivePin();
}
```

`0x22 0x0A` **不再**碰这个开关（初版会关，那正是 §2.1 的病灶）。整个固件只有
`Peripheral_SetBondPersistence()` 一个写点，调用方两处：`Peripheral_PasscodeCB`（每次配对
按凭证决定）和 `Peripheral_ClearInvite()`（`g_guest_bond_seen == 0` 时恢复默认的可持久化——
已经躺在 RAM 里的访客记录不该被顺手刷进 SNV）。

效果：

| 场景 | 结果 |
|---|---|
| 访客断开后重连（未断电） | 用 RAM 里的 LTK 正常连上，KVM 可用 |
| 拔插 dongle / 掉电 | RAM 表清零，SNV 里从来没写过 → 连不上 |
| 机主的 bond | 一定进 SNV，分享与否都不影响 |
| Flash 写入 | 访客会话零写入 |

### 2.1 为什么不是"一关到底到重启"（2026-12-10 修正）

初版把 `BOND_AUTO` 一直关到重启，理由是：一旦有访客 bond 进了 RAM，后续任何 bond 更新
都可能把整张表刷进 SNV，访客会跟着活过断电。

这个防御本身是对的，代价却打在机主身上——**签发过邀请码、且访客真的连过之后，本次上电
周期内机主再配任何设备都不会持久化**。真机（KeyMod-T）的完整链：

1. 访客用过临时码 → 本轮 `BOND_AUTO` 锁在 `FALSE`
2. 机主用 `666666` 重新配对 → 配对成功，但 bond 只进 RAM
3. 机主改名 → `0x23` 成功，设备按设计重启
4. 重启后 bond 没了，手机还留着旧 LTK → 加密失败 → iOS 报配对错误
5. 用户看到的只有「改名之后就连不上了」，没有任何入口能自己恢复

所以持久化改成**按单次配对决定**，窗口从"整个上电周期"缩到"一次 SMP 交换"。

残留风险（**未实测**）：如果 ROM 在写机主记录时把整张 RAM 表一起 flush，访客 bond 会
跟着进 SNV。台架判据见 §6 M2-16。

## 3. 访客限权怎么实现

判定只发生在**配对那一刻**——那是设备唯一同时知道「哪条链路」「用的什么凭证」的时刻。

```c
/* Peripheral_PairStateCB, BONDED && SUCCESS */
if (Peripheral_InviteActive()) {
    g_guest_link = connectionHandle;
    g_guest_bond_seen = 1;
}
```

门禁：

```c
uint8_t Peripheral_AuthorityAllowed(void)
{
    /* USB 帧、以及携带了链路的同步派发：放行 */
    if (origin == USB) return (link_known && link == guest) ? 0u : 1u;
    /* BLE 帧但链路不可知（延迟环形缓冲、链路已断）：拒绝 */
    if (!link_known) return 0u;
    return (link == guest) ? 0u : 1u;
}
```

访客身份是**链路属性**，不是每次连接要重新证明的东西。链路断开时 `g_guest_link` 清零，
复用的 handle 不会继承上一条链路的判决。

### 3.1 访客被拒的命令

| 命令 | 功能 |
|---|---|
| `0x23` | 改设备名 |
| `0x26` / BLE-ETH `0x22` / `0x20` | 改 ECM IP、改默认目标 IP 与端口 |
| `0x22 0x04` | 改配对码 |
| `0x22 0x07` | 读配对码 |
| `0x22 0x0A` | 发邀请码（访客不能二次分享） |
| `0x22 0x0B` / `0x0D` | 取消邀请 / 开交接窗口 |
| `0x22 0x02` | 清空 bond + 安全复位 |
| `0x31` | 重启设备 |

返回 `0xE7`（CH9329）/ `0xEA`（BLE-ETH）。

### 3.2 访客保留的能力

HID 键鼠、BLE-ETH 隧道（`0x10` / `0x11` / `0x12`）、ping/info、以及只读查询
（`0x22 0x03 / 0x06 / 0x09 / 0x0C`、BLE-ETH `0x21 / 0x23`）。只读查询挡掉只会让访客端
界面缺数据，没有安全收益。

### 3.3 延迟路径（`RingMemBLE`）不再可绕过

BLE 帧可能被排进 `RingMemBLE`，由 USB 任务上下文出队解析——那时链路信息已经丢了。
M1 时代门禁恒真，这条路径无关紧要；M2 下它就是访客的越权通道（拆包让命令落到延迟路径）。

修法：写环形缓冲时记 `g_ring_link`，出队时用 `Peripheral_GetRingLink()` 取回——
若该 handle 已不在连接列表中，返回 `PERIPHERAL_NO_LINK`，门禁判为不可知并**拒绝**。

## 4. 槽位

`BLE_PAIR_DEFAULT_BONDS` 从 4 改为 8，即 `BLE_SNV_NUM` 的上限（ROM 只有 8 个 256 B 扇区，
这是物理上限，无法再大）。

同时修掉一个会卡死分享的判据：

```c
pairMode = (bondCount >= max && !Peripheral_InviteActive()) ? NO_PAIRING : WAIT_FOR_REQ;
```

以前只要 `count >= max` 就整体关闭 SMP 配对，邀请码再对也配不上（实际踩过：
旧固件留下的 `limit=1` 加上 `bonds=2`）。M2 的访客 bond 不占槽位，所以邀请码不该受槽位限制。

## 4.1 `0x22 0x02` 顺带修掉的清 bond 失败（2026-12-09）

不属于 M2 的语义，但同一轮真机调试里必须一起修，否则「清 bond → 重新分享」这条路走不通。

ROM 在**任一链路在线**时会把 `GAPBOND_ERASE_ALLBONDS` 挂起，等链路全部断开才落地。
旧代码在同一次调用里「擦 bond → 500 ms 后重启」，重启跑在挂起的擦除前面，于是
`0x22 0x02` 回了 `0x00`、设备也重启了，bond 却还在 —— 真机表现是「分享像是一次性的，
怎么清都清不掉」，`0x22 0x03` 一直返回 `2 / 1`（旧默认上限），邀请码因此发不出去。

修法：`Peripheral_FactoryResetSecurity()` 若发现有链路在线，就置
`g_erase_bonds_pending`；`SBP_SYSTEM_RESET_EVT` 先 `GAPRole_TerminateLink()` 断链，
每 200 ms 重试一次，链路清零后再发一次 `GAPBOND_ERASE_ALLBONDS`，最后才
`NVIC_SystemReset()`。另有 20 次重试上限，避免异常链路把设备卡在重启之前。
5 s BOOT 长按走同一个函数，一并修好。

## 4.2 台架抓到的回归：机主重连被误判成访客（2026-12-09 20:15）

真机（KeyMod-T，本机已绑定）跑「机主发码 → 链路按设计断开 → 30 s 窗口过期 → 机主重连」，
结果机主自己被判成访客：`0x22 0x0B` / `0x22 0x07` 全 `0xE7`，并且邀请码在重连时被消耗
（`0x0C` 返回 `active=0`，而 TTL 还有 90 s）。

根因：**WCH ROM 对已绑定对端的重连也会上报 `GAPBOND_PAIRING_STATE_BONDED`**。M2 原实现
把「BONDED + 邀请码有效」当作访客证据，于是每一次机主重连都命中这条判据。这正好复现了
用户最初抱怨的现象，所以必须修掉，不能留作已知边界。

修法：把判据从「BONDED」改成「**真的跑过 SMP**」。

- 新增 `g_pairing_link`：收到 `GAPBOND_PAIRING_STATE_STARTED` 时记下 handle。
  复用旧绑定的重连只做加密、不做配对，不会进这个回调。
- 新增 `g_invite_bond_base`：`0x0A` 签发时快照 `GAPBOND_BOND_COUNT`，作为第二判据
  （万一某个栈不发 STARTED，bond 表变大同样说明出现了新绑定）。
- 判定改为 `InviteActive() && Peripheral_IsNewBond(handle)`；**邀请码只在真出现新绑定时消耗**，
  机主在分享窗口内重连不再烧掉那张码。
- `LinkTerminated` / `FactoryResetSecurity` 一并清理这两个新状态。

验证：修复后机主重连仍可读 PIN、改名、发码，邀请码在重连后保持有效（见 §6 M2-12/M2-13）。

## 4.3 台架抓到的回归：机主用长期码重配后仍被判访客（2026-12-10）

真机（KeyMod-T）：手机先用临时码当过访客，之后用 `666666` 重新配对，改名仍然返回
`0xE7`。App 侧把 `0xE7` 当作访客证据，于是把设备标记成"分享已结束"、清掉自动重连目标，
用户看到的是"改名之后连不上了"。

根因：`Peripheral_LinkEstablished()` 每建立一条链路都按地址重放访客判定——

```c
if (g_guest_addr_valid && tmos_memcmp(g_guest_addr, event->devAddr, B_ADDR_LEN))
    g_guest_link = event->connectionHandle;
```

而 `g_guest_addr_valid` 只在断电和恢复出厂时清零。于是"这个地址当过访客"被当成了本上电
周期内的永久判决，**不检查这次配对用的是哪个码**。

修法：一次真的跑过 SMP、且不是邀请码消耗掉的配对，就是设备能拿到的最强机主证据，直接
退休地址标记：

```c
if (Peripheral_InviteActive() && Peripheral_IsNewBond(connectionHandle)) {
    /* 访客：登记 handle / 地址，消耗邀请码 */
} else if (g_pairing_link == connectionHandle) {
    g_guest_addr_valid = 0;
    tmos_memset(g_guest_addr, 0, B_ADDR_LEN);
    if (g_guest_link == connectionHandle) g_guest_link = GAP_CONNHANDLE_INIT;
}
```

判据必须是 `g_pairing_link`（收到过 `PAIRING_STATE_STARTED`），不能用 `BONDED`：访客用
RAM bond 重连时 ROM 同样上报 `BONDED`，拿它当判据会把一张已作废的临时码提升成机主。

## 5. 已知边界（必须写进用户文档）

1. **访客断开后重连，会重新变成「不可知」链路**。`g_guest_link` 随断开清零，而 RAM bond
   让访客能连回来——重连后的链路在协议层与机主无法区分，因此**拥有全权**。
   这是「不建立绑定 + 允许重连」这个组合的直接代价：ROM 不提供 bond 枚举，也不提供
   `bond → 连接` 的映射，地址比对又依赖对端是否上报稳定身份地址。

   `g_guest_addr` 是尽力而为的兜底，**不能当作保证**：实测 macOS 重连后上报的地址与上次
   不同，比对落空而不是误判（`Peripheral_IsOwnerAddr()` 判为不同设备）。这种情况下的
   行为是"访客重连变机主"，不是"机主被误拒"——2026-12-10 之前它两个方向都会错。

   若要求"重连后仍受限"，只能在"断电前不允许重连"和"换一套配对模型"之间二选一，
   见 `ble-guest-authority-closure-plan.md`。
2. 访客能看到设备名、能读 IP 与 bond 计数（只读），以及广播参数（`0x19` 只读）。
3. 访客能用 HID 完全控制被控机——这就是分享的本意。
4. 设备被访客物理带走时本方案不提供任何保护。
5. `0x30`（USB 人格）、`0x33`（bootloader）、`0x19`（广播参数写入）目前**没有门控**，
   访客仍可发送。M2 之前这不是问题（访客本来就有全权），M2 之后它成了边界上的缺口，
   收口方案见 `ble-guest-authority-closure-plan.md` §2。

## 6. 台架验证

| # | 场景 | 期望 |
|---|---|---|
| M2-1 | 机主链路发 `0x22 0x0A` | `0x00` + 6 位码 |
| M2-2 | 手机用该码配对 | 配对成功，KVM 可用 |
| M2-3 | 该链路发 `0x23` / `0x22 0x04` / `0x22 0x07` / `0x22 0x0A` | 全部 `0xE7`，设备名、码、邀请状态不变 |
| M2-4 | 该链路发 HID 与 BLE-ETH 数据 | 正常 |
| M2-5 | 断开重连（未断电） | 连得上（RAM bond 有效） |
| M2-6 | 拔插 dongle | **连不上**，需新临时码 |
| M2-7 | 断电后机主重连 | 正常，全权 |
| M2-8 | 签发邀请码但不使用，TTL 过期 | 签发本身**不再改动** `BOND_AUTO`；随后用长期码配对正常持久化（§2.1） |
| M2-9 | 访客用拆包方式把 `0x23` 挤进延迟路径 | 仍 `0xE7` |
| M2-10 | `0x22 0x02`（有链路在线） | 先回 `0x00`，约 0.5 s 后断链，再重启；`0x22 0x03` 显示 `0 / 8` —— 见 §4.1 |
| M2-11 | 5 s BOOT 长按（有链路在线） | 同 M2-10：先断链，再以空 bond 表重启 |
| M2-12 | 发码后让窗口过期，**机主手机**重连 | 机主仍有全权（读 PIN / 改名 / 发码全通），邀请码**未被消耗**（`0x0C` 仍 `active=1`） |
| M2-13 | 发码后机主重连，再由访客用该码配对 | 访客被正确判成 `0xE7`，机主链路不受影响 |
| M2-14 | 手机先用临时码当访客，再用 `666666` 重新配对，然后改名 | `0x00`，设备名改变（§4.3）。**当前固件已修** |
| M2-15 | 机主配对 → 改名（重启）→ 重连 | 重连成功，`0x22 0x03` 的 bond 数与改名前后一致（§2.1）。USB 已实测 2 → 2 |
| M2-16 | 访客连上 → 机主在本周期内重新用长期码配对 → 断电 → 访客再连 | 访客**连不上**。若连得上，说明 ROM 写机主记录时 flush 了整张 RAM 表，§2.1 的按单次配对方案不成立 |

M2-5 / M2-6 / M2-15 / M2-16 需要人工拔插或手机，其余可用 `tests/test_guest_authority_gate.py` 覆盖。
USB 侧的管理命令矩阵可用 `docs/ble-guest-authority-closure-plan.md` §8 的清单手工跑。

## 7. 改动清单

| 文件 | 改动 |
|---|---|
| `APP/peripheral.c` | `g_guest_link` / `g_guest_ram_mode` / `g_guest_bond_seen` / `g_ring_link`；门禁改为默认拒绝 + 访客判定；`0x0A` 记邀请凭证（**不再**改 `BOND_AUTO`，见 §2.1）；`PairStateCB` 登记访客；`LinkTerminated` 清访客；`FactoryResetSecurity` 复位全部新状态；`RefreshPairingMode` 让邀请码绕过槽位上限；新增 `Peripheral_GetRingLink()` |
| `APP/include/peripheral.h` | 导出 `Peripheral_GetRingLink()`，更新门禁注释 |
| `APP/usbd_compostie_km.c` | 环形缓冲出队改用真实链路，而不是 `PERIPHERAL_NO_LINK` |
| `APP/include/ble_pair_config.h` | 默认槽位 4 → 8 |
| `APP/peripheral.c`（§4.1） | `g_erase_bonds_pending` / `g_erase_retries`；`FactoryResetSecurity` 记账；`SBP_SYSTEM_RESET_EVT` 先断链、再擦 bond、最后重启 |
| `APP/peripheral.c`（§4.2） | `g_pairing_link` / `g_invite_bond_base` / `Peripheral_IsNewBond()`；`PairStateCB` 改判据并只在真出现新绑定时消耗邀请码；`0x0A` 快照 bond 数 |
| `APP/peripheral.c`（§2.1，2026-12-10） | 新增 `Peripheral_SetBondPersistence()`；`Peripheral_PasscodeCB` 按本次凭证决定 `BOND_AUTO`；`Peripheral_ClearInvite()` 走同一个 helper |
| `APP/peripheral.c`（§4.3，2026-12-10） | `PairStateCB` 新增 `else if (g_pairing_link == handle)` 分支，退休 `g_guest_addr` / `g_guest_addr_valid` |
| `KeyCmd/Managers/BLEManager.swift`（App） | 访客墓碑 `ble_no_auto_connect_uuids`；`PairingIssue.guestShareEnded`；`finalizeConnection` 清墓碑；访客断链不再设全局 `suppressAutoReconnect` |

## 8. 被否决的路径（决策记录，不要据此实现）

| 方案 | 否决原因 |
|---|---|
| v1：`bond_count <= 1` 推断机主 | 第一次分享后判据永久失效，机主自己被锁死 |
| v2：`0x22 0x0E` 每次连接解锁 | 把「已配对」当成「不可信」，改名/发码在共享态直接报错 |
| 访客地址白名单 | **已实现为兜底，但不可依赖**：实测 macOS 重连上报的地址会变，判据落空。见 §5.1 |
| 物理按键开管理窗口 | 产品不接受按键操作 |
| 设备令牌 + 挑战应答 | 需要新协议、App 同步发版、密钥存储路径，相对本需求过重 |
| 临时码配对时关闭 bonding | **2026-12-10 重新评估**：当初的否决理由是"断开即无法重连，比用户要的语义更严"，但用户明确要的就是"一次会话、断链即失效"。若 CH32V208 在 `GAPBOND_PERI_BONDING_ENABLED=FALSE` 时确实不交换 LTK，这一步能一次性删掉 §2 的整机持久化开关、§4.3 的地址标记和 App 侧的墓碑。待实测，见 `ble-guest-authority-closure-plan.md` |
