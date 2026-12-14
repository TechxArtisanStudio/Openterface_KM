# 管理权判据 v2：用固定 PIN 解锁当前链路

- 日期：2026-12-09
- 状态：**已被 §12（M1）与 M2（revision 4）取代**。本方案的 revision 2 曾在四个目标上编译通过并在
  KeyMod-T 上跑过 G0–G8，但真机随即暴露出设计缺陷：用正确配对码完成配对的手机
  仍然拿不到管理权。§12 撤销了门禁，改为「配对即凭据」；M2 在此之上加了访客隔离，
  见 `ble-owner-authority-plan-m2-guest-isolation.md`。以下 §1–§11 保留为决策记录，
  **不要据此实现**。
- 替代：`ble-guest-authority-gating-plan-2026-12-09.md` §2/§3 的 `bondCount <= 1` 判据
- 关联：`ble-pairing-and-sharing-mechanism.md`、`ble-pairing-design.md`
- 适用：所有 `ENABLE_BLE` 构建（KeyMod / KVM-GO / MiniKVM）

---

## 1. 对今日三次提交的复核

| 提交 | 内容 | 对本问题的影响 |
|---|---|---|
| `76be4d2` | SNV `0x08077C00/3` → `0x08077800/8`，槽位默认 2→4、上限 8 | 修掉了「表满 → NO_PAIRING → 谁也配不上」的死锁；但把死锁换成了**权限死锁**，见 §2 |
| `f645425` | `Peripheral_AuthorityAllowed()` = `bondCount <= 1` | 判据未变，原诊断成立 |
| `1b5a60a` | BLE 堆 8 KB→10 KB | RAM 53212 B / 64 KB（≈83%），与判据无关；后续新增状态不要放大块静态内存 |

`76be4d2` 带来三个必须处理的后果：

1. **机主天然会 ≥2 条 bond。** 提交信息里 macOS 那个场景就是：Mac + iPhone 各配一次 = 2 条。门禁从此把「两台都是机主」当成「有访客」，改名/设 PIN/读 PIN/发邀请/改网络/重启全部 `0xE7`。这不是「临时 PIN 用多了」，而是判据本身不成立。
2. **8 个槽位放大了问题。** 访客可以累积到 4~8 条，而门禁在第一条访客 bond 时就已经关闭，多出来的槽位对分享毫无意义。
3. **迁移假设需要台架确认。** 新的 8 扇区窗口 `0x08077800–0x08077FFF` 完整包住了旧的 3 个扇区 `0x08077C00–0x08077FFF`（对应新槽 4/5/6）。若 ROM 的 bond 记录不带位置绑定，升级后未配对任何手机也会读到「幽灵 bond」。用 `tests/test_guest_authority_gate.py` 的 Test 2（`0x22 0x03`）确认：只要 `count != 0`，先 USB 发 `0x22 0x02` 清一次。

---

## 2. 为什么 `bondCount` 不能当判据

- 机主可能有多台设备（Mac / iPhone / iPad），这是产品明确支持的用法；
- iOS/Android「忽略此设备」后重配，设备侧收不到解绑通知，孤儿 bond 永久累积；
- 访客无论是用邀请码还是用固定 PIN 配对，结果都只是「再多一条 bond」；
- ROM 没有 bond 枚举、没有身份解析，对端地址还会 RPA 轮换。

结论：以「条数」推断「身份」，只能二选一——要么误杀机主，要么放过访客。现在的实现选择了误杀，而且锁死后没有任何 BLE 侧出口（`0x22 0x02` 自己也被门禁挡住）。

---

## 3. 新判据：固定 PIN 解锁「当前链路」

利用已有事实：**访客不知道固定 PIN**（邀请码路径不经过它），**机主知道**。链路本身已加密（GATT encrypt-write + `LINK_ENCRYPTED` 兜底），PIN 只在加密链路上传输，安全等级与配对时输入 PIN 相同。

### 3.1 新命令

```
0x22 0x0E <6 ASCII digits>     → 0xA2 [0x00]        解锁成功
                                → 0xE2 [0xE7]        密码错 / 次数用尽
```

- 成功：把**发送该命令的 connHandle** 记为 `g_authorized_link`，直到断连（可选 30 分钟定时失效）。
- 失败：同一链路连续 5 次后拒绝再受理，必须断开重连；断连时计数清零。
- `0x0E` 本身**不设门禁**——它就是门禁的钥匙。

### 3.2 门禁顺序

```c
uint8_t Peripheral_AuthorityAllowed(void)
{
    if (g_ble_ch9329_response == BLE_CH9329_RESP_USB)  return 1;   /* USB 永远可信 */
    if (g_ble_ch9329_response != BLE_CH9329_RESP_BLE)  return 0;

    if (g_current_link == GAP_CONNHANDLE_INIT)         return 0;   /* 来源不可归属（延迟解析）→ 拒 */
    if (g_current_link == g_authorized_link)           return 1;   /* 已用 PIN 解锁 */

    (void)GAPBondMgr_GetParameter(GAPBOND_BOND_COUNT, &cnt);
    return (cnt <= 1) ? 1 : 0;                                     /* 兼容旧 App / 单机主 */
}
```

- 单机主不装新 App 也能继续改名（回归不掉）。
- 多机主或共享状态下，输一次配对码即可恢复管理权，**不需要 USB、不需要清 bond**。
- 访客拿不到 PIN，解锁必然失败；即使访客在线，机主也能凭 PIN 行使管理权——这正是「临时用户受限、机主不受限」的要求。

### 3.3 顺带堵住的洞

- **延迟解析绕过**（`usbd_compostie_km.c:895` 的 `RingMemBLE` 排空）：这些帧在主循环里解析，origin 已被恢复成 USB，等于以 USB 身份通过门禁。改为：排空时 `SetCurrentLink(INVALID)` + `Set(BLE)`，让门禁按「来源不可归属」拒绝。分片写 `0x23` 也就绕不过去了。
- **出厂 PIN 公开**：固定 PIN 仍是 `666666` 时，`0x0A` 拒绝发邀请码（`0xE7`），倒逼用户先改 PIN。否则「访客用固定 PIN 配对」= 直接拿到机主权限。

---

## 4. 权限矩阵（相对 v1 的变化）

| 命令 | v1 规则 | v2 规则 |
|---|---|---|
| `0x22 0x0E` | — | **新增**，任何 BLE 链路可调用 |
| `0x22 0x02/0x04/0x07/0x0A/0x0B/0x0D` | USB 或 `count<=1` | USB，或已解锁链路，或 `count<=1` |
| `0x23` / `0x26` / `0x31` | 同上 | 同上 |
| BLE-ETH `SET_ECM_IP` / `SET_DEFAULT` | 同上（`0xEA`） | 同上 |
| `0x22 0x03/0x06/0x09/0x0C`、`0x27`、GET_* | 不设门禁 | 不变 |
| HID、隧道 `CONNECT/DATA/PING` | 不设门禁 | 不变 |

---

## 5. 实现步骤（不改 Flash 布局、不加源文件）

1. **链路上下文**（`peripheral.c`）
   - `static uint16_t g_current_link, g_authorized_link; static uint8_t g_unlock_fails;`
   - 新增 `Peripheral_SetCurrentLink(uint16_t)`，在 `ble_usb_ServiceEvt` 入口、三个分支解析之前调用（CH9329 与 BLE-Eth 都覆盖）。
   - 链路终止回调中：`handle == g_authorized_link` 则清 `g_authorized_link`；每次 LinkEstablished 把 `g_unlock_fails` 清零。
2. **解锁命令**（`peripheral.c` `Peripheral_SecurityCommand` 增加 `case 0x0E`）
   - `data_len == 7`、6 位 ASCII 数字，转换成 `uint32` 后与 `BLE_PairConfig_GetEffectivePin()` 比较。
   - 成功置 `g_authorized_link = g_current_link`、`g_unlock_fails = 0`；失败 `++g_unlock_fails`，≥5 直接回 `0xE7` 并拒绝后续。
   - 不写 Flash、不重启，**不要**复用 `0x04` 的写路径。
3. **门禁**：按 §3.2 改 `Peripheral_AuthorityAllowed()`；USB 分支保持返回 1。
4. **堵延迟解析**：`USB_DataRx_To_KMHandle()` 的 `RingMemBLE` 循环外层加 `Set(BLE)` / `SetCurrentLink(INVALID)`，结束后恢复 `Set(USB)`。
5. **硬化**：`0x0A` 入口判断 `GetEffectivePin() == 666666` → 拒绝；`0x22 0x02` 维持 USB/BOOT 5 秒。
6. **文档**：`ch9329-communication-protocol.md` 补 `0x0E`；`ble-pairing-security-user-guide.md` 改「共享时如何解锁」；v1 plan 标注被本文替代。

---

## 6. App 侧（KeyCmd iOS / Android）

1. `BLESecurityCommand` 增加 `unlockFrame(pin)`（`0x22 0x0E`）。
2. 改名 / 网络 / 发邀请收到 `0xE7` 时：弹出「输入配对码解锁管理权限」→ 发 `0x0E` → 成功后重试一次。
3. **缓存配对码**：共享状态下 `0x07` 会被拒，不能再依赖每次连接读取；本次会话内保留 `devicePIN`（或让用户手输）。
4. 修正今日改动的两处与新门禁的冲突：
   - `handleSecurityResponse` 把**所有** `.issueInvite` 失败都映射成 `.inviteUnsupported`；共享时新加的 “Reissue invite code” 会显示「固件不支持邀请码」。应先判 `status == 0xE7` → 提示「设备处于共享状态」。
   - `readPIN` 被拒时直接 `return`，新增的 `refreshInviteStatus()` 永远跑不到；共享状态下邀请码会一直显示为有效。应在失败分支里同样刷新 `0x0C`（该命令不设门禁）。
5. 可选：`bondCount >= 2` 且未解锁时，把改名/网络按钮置灰并说明原因。

---

## 7. 测试矩阵

复用 `tests/test_guest_authority_gate.py`，加 `--unlock <pin>`：

| # | 场景 | 期望 |
|---|---|---|
| G0 | 刷完新固件、未配对任何手机 | `0x22 0x03` → count == 0（幽灵 bond 检查；非 0 先 USB `0x22 0x02`） |
| G1 | 机主两台设备（count=2），未解锁发 `0x23` | `0xE7`；发 `0x0E` 正确 PIN 后重发 → 成功 |
| G2 | 同上，`0x0E` 错 PIN | `0xE7`；第 5 次后本链路不再响应；重连后计数清零 |
| G3 | 解锁成功后断开重连 | `0x23` 再次 `0xE7`（会话级） |
| G4 | 访客（邀请码配对）发 `0x23` / `0x0E`（猜 PIN） | 均 `0xE7`；无法解锁 |
| G5 | 出厂 PIN 未改，发 `0x0A` | 拒绝（硬化生效） |
| G6 | 把 `0x23` 拆成两次 GATT 写 | 仍 `0xE7` 或无响应，不能以 USB 身份放行 |
| G7 | 单机主（count=1）、旧 App、不解锁发 `0x23` | 成功（回归） |
| G8 | 解锁后 USB 同时插入 | USB 命令始终成功 |

---

## 8. 风险与取舍

| 项 | 说明 | 处理 |
|---|---|---|
| PIN 经 BLE 传输 | 与配对时输 PIN 同级；链路已 LESC 加密 | 仅在加密链路上解析；不做明文日志 |
| 出厂 PIN 公开 | 任意人可猜 `666666` 解锁 | `0x0A` 拒绝 + 文档要求先改 PIN |
| 5 次锁定可被用来骚扰 | 只锁当前链路，重连即重置；不影响 USB | 可调为 10 次或按时间窗 |
| 旧 App 无 `0x0E` | 单机主不受影响；共享时只能 USB 恢复 | 发版说明写清 |
| 未解锁时仍读不到 PIN | 这是 v1 的既有行为 | App 用缓存/手输兜底 |

## 9. 后续可选

- **`0x0F` 定向撤销**：邀请码配对时记录 `PasscodeCB` 的 `deviceAddr`，`0x0F` 用 `GAPBOND_ERASE_SINGLEBOND` 只删访客。需台架确认 ROM 存的是配对时的 RPA 还是 identity address，匹配不上就放弃此路。
- 把 `0x0E` 升级为 challenge-response（固件出随机数、App 回 `HMAC(PIN, nonce)`），避免 PIN 出现在空中；需要引入轻量哈希。

---

## 10. 实现记录（2026-12-09）

| 步骤 | 落地位置 | 说明 |
|---|---|---|
| 链路上下文 | `APP/peripheral.c`（`g_current_link` / `g_authorized_link` / `g_unlock_fails` / `g_unlock_fail_link`）、`APP/include/peripheral.h`（`PERIPHERAL_NO_LINK`、`Peripheral_SetCurrentLink`） | `PERIPHERAL_NO_LINK = 0xFFFE` 就是 `GAP_CONNHANDLE_INIT`，单独命名是因为 `usbd_compostie_km.c` 不包含 `wchble.h` |
| 打标位置 | `ble_usb_ServiceEvt()` 入口 | 命令在本次调用内同步派发，覆盖 CH9329 与 BLE-Eth 两个分支 |
| 解锁命令 | `Peripheral_SecurityCommand()` `case 0x0E` | `data_len == 7`、6 位 ASCII 数字转 `uint32` 与 `BLE_PairConfig_GetEffectivePin()` 比较；成功置 `g_authorized_link`，失败计数，≥5 次直接回 `0xE7`；不写 Flash、不重启 |
| 门禁重排 | `Peripheral_AuthorityAllowed()` | USB → 已解锁链路 → 邀请/窗口期拒绝单 bond 回退 → `count <= 1` |
| 断连清理 | `Peripheral_LinkTerminated()` | 清 `g_authorized_link` 与失败计数 |
| 堵延迟解析 | `APP/usbd_compostie_km.c` `USB_DataRx_To_KMHandle()` | `RingMemBLE` 排空期间 `Set(BLE)` + `SetCurrentLink(PERIPHERAL_NO_LINK)`，结束后恢复 `Set(USB)` |
| 硬化 | `Peripheral_SecurityCommand()` `case 0x0A` | `GetEffectivePin() == BLE_PAIR_DEFAULT_PIN` → `0xE7` |

构建体积：`keymod-plus` text 228972 B / data 1060 B / bss 54204 B（≈ 64 KB 的 82.7%）；
改动本身是 4 个静态变量与 `0x0E` 分支，未新增源文件、未改 Flash 布局。

文档同步：`ch9329-communication-protocol.md`（`0x0E` 行 + 门禁说明 + 状态码）、
`ble-pairing-security-user-guide.md`（§5.1 共享时解锁、附录 A 帧样例）、
`ble-pairing-and-sharing-mechanism.md`（§7.6 重写、T25–T29）、v1 plan 标注被替代。

台架脚本：`tests/test_guest_authority_gate.py` 已加 `--unlock` / `--wrong-unlock` /
`--split-rename`，对应 §7 的 G0–G8。


## 11. 台架实测（2026-12-09，KeyMod-T）

设备：KeyMod-T（`6394CA18-EFFA-B42A-08F1-B3B05DE16E9C`），链路 MTU 60、已加密，
配对码 `888888`，`0x22 0x03` → `bonds=2, limit=1`（共享态）。

| # | 现象 | 结论 |
|---|---|---|
| G0a | `0x01` → `03 01 01 06 00 00 00 00` | 链路可用 |
| G0b | `bonds=2 max=1` | 共享态；`count >= max` 会让后续配对落到 `NO_PAIRING`，与门禁无关，需 USB `0x22 0x05 04` 修回 |
| G1 | 未解锁 `0x22 0x07` → `0xE7`；`0x23` → `0xE7`；`0x0E` + `888888` → `0x00`；随后 `0x07` 允许、`0x23` 改名成功 | 门禁与解锁均生效 |
| G2 | 连发 5 次错码均 `0xE7`；第 5 次后正确码仍 `0xE7`；断开重连后正确码恢复 `0x00` | 预算生效且按链路清零 |
| G3 | 解锁成功后断开重连，`0x07` 重回 `0xE7` | 解锁是会话级，不跨链路泄漏 |
| G5 | 解锁后 `0x22 0x04` 改码为 `666666`，再发 `0x0A` → `0xE7` | 出厂码硬化生效（随后已改回 `888888`） |
| G6 | `0x23` 拆两次 GATT 写 → 无响应/未执行 | 延迟解析绕过已堵 |

尚未覆盖：G4（需第二台设备扮演访客）、G7（需先清 bond 到 `count == 1`，会解除本机绑定）、
G8（需同时插 USB）。三者都依赖物理状态变更，留待整理设备后补跑。

台架脚本为此新增 `--set-pin CODE`（内部 `0x22 0x04`，需配合 `--unlock`），并把 G5 挪到解锁之后：
解锁前发 `0x0A` 只会拿到门禁的 `0xE7`，测不到硬化本身。

### 11.1 现场发现：`limit=1` 会让邀请码整体失效（2026-12-09）

现象：签发邀请码成功（`0x0A` → `0x00` + 6 位码），但手机仍然「无法配对」。

原因不在 `0x0A`，而在 `Peripheral_RefreshPairingMode()`：

```
pairMode = (bondCount >= GetMaxBonds()) ? NO_PAIRING : WAIT_FOR_REQ
```

该机 `bonds=2 / limit=1` → `NO_PAIRING`，SMP 配对直接被固件关闭，`PasscodeCB`
（返回邀请码的那段）根本不会被调用。`limit=1` 是旧固件写进
`0x0806A000` 的残留值，刷写新固件不会覆盖这个扇区。

处置：`0x22 0x02`（`Peripheral_FactoryResetSecurity` → `BLE_PairConfig_ResetAll`）
把槽位上限写回 `BLE_PAIR_DEFAULT_BONDS = 4`、清空 bond、配对码回到 `666666`，
比 USB 单独发 `0x22 0x05 04` 更彻底，且只要当前链路已解锁就能执行。

教训：任何「发码成功但配对失败」的现场，先读 `0x22 0x03` 看
`bondCount >= maxBonds`；只要成立，邀请码、握手窗口、广播都无从生效。

## 12. M1（2026-12-09）：撤回门禁，改为「配对即凭据」

v2（revision 2）上线当天即被真机推翻。现场现象：

- 手机用正确的配对码完成系统配对，发 `0x23` 改名仍得到 `0xE7`；
- 手机发 `0x0A` 邀请码同样得到 `0xE7`，App 把状态翻译成「此固件不支持邀请码」；
- 只有先发一条 App 根本不存在的 `0x22 0x0E` 才能恢复，用户无从触发。

根因不是实现错误，而是判据选错：revision 2 检验的是「这条链路有没有重新证明自己」，
而配对本身已经是最强的证明。把「已配对」重新定义为「未受信」，必然制造这种自相矛盾的现场。

### 改动

| 位置 | 改动 |
|---|---|
| `Peripheral_AuthorityAllowed()` | 直接 `return 1u`（USB 与任何已完成配对的 BLE 链路同权）；不再读 bond 计数、不再读 unlock 状态 |
| `0x0A` | 删除出厂码硬化（原先 `GetEffectivePin() == 666666 → 0xE7`），新设备可立即分享 |
| `0x0E` | 保留并继续校验配对码、继续 5 次限流，但**不再影响权限**，仅供 revision 2 的 App 兼容，以及 M2 复用其记账 |
| 延迟解析隔离 | 保留（分包帧仍不被当作 USB），与权限模型无关 |

构建：四目标全绿、0 警告；`keymod-plus` text 228700 B（M1 前 228972 B）。

### 代价（已知缺口）

访客（邀请码配对）与机主设备在协议层不可区分，因此**访客暂时同权**。
隔离方案见 `ble-owner-authority-plan-m2-guest-isolation.md`，其中 §3 的地址稳定性实验是前置条件。

### 教训

判断管理权要用**身份**（哪条 bond、当初用什么凭据建立），不要用**可数/可问的东西**
（bond 数量、每次连接的再次证明）。ROM 不给身份的时候，宁可在文档里明说缺口，
也不要造一个「看起来有权限模型、实际拦不住也放不过」的门禁。
