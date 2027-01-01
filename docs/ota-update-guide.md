# KeyMod 固件 OTA 升级使用说明（Route I IAP bootloader）

面向使用者的操作手册：怎么用 `tools/ota_update.sh` 一条命令完成「编译 → 打包 → 上传 → 设备自复位 → 复核」。
实现细节、分区表、协议和测试矩阵见 [`docs/ota-iap-bootloader.md`](ota-iap-bootloader.md)；本文只讲怎么用。

## 1. 适用条件

- 设备当前运行的固件必须已包含 Route I（BOOT 校验 + 0x40–0x44 DFU 命令），例如出厂/首次迁移时经 ROM ISP 刷入的 v1 及之后版本。
- 升级全程**不需要断电、不需要按 BOOT 键、不需要 wchisp**：`APPLY` 后设备自己写入 PENDING 记录并软件复位，bootloader 校验后启动新固件，USB 自行重新枚举。
- 设备还在旧固件（没有 Route I）时，先做一次 ROM ISP 烧录（见 §6.3），之后才能走 OTA。

## 2. 环境与连接

- 工程目录：`~/projects/Openterface/Openterface_KM`（bbot `bbot@192.168.1.11` 或本机 Mac）。
- 构建工具链：脚本会自动探测——bbot 上用 MRS 自带 GCC 8.2.0（`~/tools/MRS-linux-x64/.../RISC-V Embedded GCC/bin`），Mac 上用 `~/tools/wch-wrappers`，也可用 `--compiler` 或环境变量 `RISC_COMPILER_PATH` 指定。
- Python 3 即可：`ota_upload.py` / `ota_pack.py` 只用标准库，不需要 pyserial。
- 接线：KeyMod 的 **Host 口**（`1a86:fe0c`，NCM + ACM）插到主机并上电；Target 口不用接。脚本会扫描 `/dev/ttyACM*`，自动挑回答 `OTA_INFO` 的那个口。

## 3. 快速开始（一条命令）

```bash
cd ~/projects/Openterface/Openterface_KM
./tools/ota_update.sh
```

它会读取设备当前的 `installed_version` 和 `rollback_floor`，按 `max(installed, floor) + 1` 自动取下一版本号，完成全部步骤。本机存在 `~/.config/openterface/ota_release.seed`（生产发布密钥）时脚本会自动用它签名，否则退回仓库开发密钥。台架实测（v1 → v2）的典型输出：

```
==> Reading device state (OTA_INFO)...
✓ device: hw_id=3 installed_version=1 rollback_floor=1
==> Building keymod-plus v2 (compiler: .../RISC-V Embedded GCC/bin)...
  OTA package: .../output/openterface-km-firmware-keymod-plus-v2.ota
==> Package: .../output/openterface-km-firmware-keymod-plus-v2.ota
==> Detected bench xHCI controller; will rebind 0000:00:15.0 if the port stalls after reset
==> Uploading: the device resets itself after APPLY (no power cycle)...
device: hw_id=3 installed_version=1 rollback_floor=1 max_comp=159616
START accepted: version=2 raw=225176 comp=150371 (66.8%)
   ...
uploaded 150499 bytes (150371 payload + 128 header/sig) in 36.2s (4158 B/s)
APPLY accepted; device resets into the bootloader (verify + inflate)...
port did not come back; rebinding xHCI 0000:00:15.0
OK: device back on /dev/ttyACM1, installed_version=2 (after 21.7s)
==> Verifying device state after reboot...
✓ installed_version=2 rollback_floor=2 meta=OK seq=4 ok_state=OK
✓ device is running v2
```

耗时参考：150.5 KB 包上传约 36 s（约 4.2 KB/s），从 APPLY 到新固件回来约 21 s（台架含 xHCI rebind；普通主机更快）。

## 4. 脚本选项

| 选项 | 默认 | 说明 |
|---|---|---|
| `-v, --version N` | 设备当前 `max(installed, floor)+1` | 指定 `fw_version`；无设备或只编译时必填 |
| `-p, --product NAME` | `keymod-plus` | `kvmgo` / `minikvm` / `keymod-plus` / `keymod-plus-beta` / `keymod-mini` |
| `-c, --compiler PATH` | 自动探测 | RISC-V 工具链 `bin` 目录 |
| `-s, --seed FILE` | `$OTA_SEED` → `~/.config/openterface/ota_release.seed` → `tools/ota_devkey.seed` | Ed25519 签名种子；本机有生产种子时自动使用，也可显式传 `-s` |
| `--pkg FILE` | — | 不编译，直接上传已有 `.ota` 包 |
| `--no-build` | — | 不编译，复用 `output/...-vN.ota`（建议同时给 `--version`） |
| `--port DEV` | 自动扫描 | 优先尝试的 ACM 口，失败仍会扫其它 `/dev/ttyACM*` |
| `--chunk N` | 128 | 每帧 DATA 载荷字节数（1..128） |
| `--xhci-rebind P` | `auto` | 复位后端口不回来自动 rebind 该 xHCI；`auto` = 本机存在 `0000:00:15.0` 时启用，`none` 禁用 |
| `--reboot-timeout S` | 60 | APPLY 后等待新固件重新枚举的最长秒数 |
| `--skip-verify` | 关 | 上传成功后不再回读 `OTA_INFO` |
| `--dry-run` | 关 | 只打印将执行的命令，不做任何事 |

## 5. 脚本内部做了什么

1. **读状态**：`OTA_INFO`（0x40）取 `installed_version` / `rollback_floor` / `hw_id`，算下一版本号。
2. **构建**：`./build.sh --compiler <toolchain> --ota-version N [--ota-seed FILE] <product>`，按产品重编 BOOT（`HW_ID = BOARD_VERSION`），产出：
   - `output/openterface-km-firmware-<product>[-transport].bin`：仅 app（链接在 0x7000，**不能**从 0 地址刷）；
   - `output/...-full.bin`：`[BOOT 24K][META 4K 擦除态][app @0x7000]`，274,432 B，工厂/恢复用；
   - `output/...-vN.ota`：签名 OTA 包（当前约 150 KB）。
3. **上传**：`START`（0x41，带 64 字节包头）→ `DATA`（0x42，offset+数据，逐帧确认）→ 写入 STAGING 分区 → `APPLY`（0x43）。
4. **自复位**：app 向 META 追加 PENDING 记录并复位；BOOT 校验包头/硬件 ID/Ed25519 签名/SHA-512/CRC32/`fw_version ≥ 回滚下限` → raw-DEFLATE 解压写入 APP（逐页擦写回读）→ 追加 OK 记录 → 跳转新 app → USB 重新枚举。
5. **等待**：轮询 `OTA_INFO` 直到 `installed_version == N`（超时 `--reboot-timeout`）。期间若端口 4 s 未回来且检测到台架 xHCI，自动 rebind 一次。
6. **复核**：再读一次 `OTA_INFO`，比对 `installed_version`，打印 `rollback_floor / meta / seq / ok_state`。

设备侧恢复语义（无需人工干预）：未 APPLY 的暂存内容在下次启动被忽略；升级中断（掉电/断线）后重跑同一命令即可，下一次 `START` 会覆盖暂存；APPLY 后掉电则下次启动重新校验 STAGING 并完成升级；签名/校验失败则追加 FAIL 记录并继续启动旧固件。

## 6. 常见场景

### 6.1 发一个新版本

```bash
./tools/ota_update.sh                    # 版本号自动 +1
./tools/ota_update.sh --version 5        # 或显式指定
```

也可以在 GitHub Actions 出包：`Build Openterface Keyboard and Mouse emulator firmware` 手动触发时把
`ota_version` 填上（如 `10203`），四个产品的 artifact 里就会多出 `-v10203.ota` 和 `-full.bin`。
`Release` 流程会自动把 tag `vX.Y.Z` 换算成 `X*10000+Y*100+Z` 并附带 `.ota`。
签名用仓库 secret `OTA_SIGNING_SEED`（32 字节 hex seed，一行）——已配置为生产密钥，与 `boot/ota_pubkey.h` 里的生产公钥配套；CI 会校验 secret 格式以及它推导出的公钥是否与 `boot/ota_pubkey.h` 一致，不一致直接失败。未配置时才退回开发密钥并给出 warning（生产 BOOT 会拒绝开发密钥签名的包）。
CI 的 BLE 产品带 `BLE_SLIM=1` 编译（KVMGo 227.5K，否则 240K APP 分区放不下）。

### 6.2 只重传 / 传已有包

```bash
./tools/ota_update.sh --no-build --version 2
./tools/ota_update.sh --pkg output/openterface-km-firmware-keymod-plus-v2.ota
```

### 6.3 手动分步（等价命令）

```bash
cd ~/projects/Openterface/Openterface_KM
export MRS=$HOME/tools/MRS-linux-x64/resources/app/resources/linux/components/WCH/Toolchain/RISC-V\ Embedded\ GCC/bin

# 1) 编译 + 打包（Mac 上 --compiler 换成 ~/tools/wch-wrappers）
#    生产密钥在 ~/.config/openterface/ota_release.seed，必须用 --ota-seed 指定
./build.sh --compiler "$MRS" --ota-version 2 \
    --ota-seed ~/.config/openterface/ota_release.seed keymod-plus

# 2) 查包和设备（设备应为 installed_version=1 rollback_floor=1）
python3 tools/ota_pack.py info output/openterface-km-firmware-keymod-plus-v2.ota
python3 tools/ota_upload.py info

# 3) 上传 + 设备自复位（bbot 台架加 --xhci-rebind 0000:00:15.0，普通主机不用）
python3 tools/ota_upload.py upload output/openterface-km-firmware-keymod-plus-v2.ota \
    --xhci-rebind 0000:00:15.0

# 4) 复核：installed_version=2 rollback_floor=2 meta state=OK
python3 tools/ota_upload.py info
```

### 6.4 首次迁移 / 恢复出厂 / 改动了 bootloader

只能走 ROM ISP 从 0 地址烧 `-full.bin`（`[BOOT][META 擦除态][app]`，会清空 META、回滚下限归零）：

```bash
./tools/flash.sh keymod-plus        # 只接受 -full.bin；app-only bin 会被拒绝并报错
# 台架：tools/ctrl_board.py 进入 ISP 后用 wchisp 刷 output/...-full.bin
```

以下情况必须走这条：设备还在无 Route I 的旧固件；改了 BOOT 或其公钥（`boot/ota_pubkey.h`）；设备启动异常需要兜底。

## 7. 输出解读与故障排查

### 7.1 状态码（`ota_upload.py` 显示的名称）

| 码 | 名称 | 含义 / 处理 |
|---|---|---|
| 0x00 | OK | 成功 |
| 0x01 | ERR_STATE | 会话状态不对（未 START 就 DATA、ABORT 后继续 DATA）；重跑脚本 |
| 0x02 | ERR_PARAM | 参数不对 |
| 0x03 | ERR_HDR | 包头或包头 CRC 错；重新打包 |
| 0x04 | ERR_HW | 包的 `hw_id` 与设备不符；用 `--product` 选对产品（kvmgo 1 / minikvm 2 / keymod 3） |
| 0x05 | ERR_ROLLBACK | `fw_version` 低于回滚下限；用更大的版本号 |
| 0x06 | ERR_SIZE | 压缩后超过 STAGING 上限 159,616 B；裁体积 |
| 0x07 | ERR_OFFSET | DATA 偏移不连续（传输丢帧）；脚本会自动重发/回绕，频繁出现时减小 `--chunk` 或加大 `--timeout` |
| 0x08 | ERR_FLASH | STAGING 擦写或回读校验失败；重试，仍失败走 ROM ISP |
| 0x09 | ERR_CRC | 暂存内容 CRC 不符（传输损坏）；重跑脚本 |
| 0x0A | ERR_SIG | 包未签名（签名标志位为 0）；用 `build.sh --ota-version N` 重新打包 |
| 0x0B | ERR_STATE_META | META 记录写入失败 |
| 0x0C | ERR_HASH | 载荷哈希不符（包与头不匹配）；重新打包 |
| 0xE7 | DENIED | 来源不被允许（仅 USB 与已加密、非 guest 的 BLE 链路；guest 链路、链路未知或网络桥隧道会被拒绝） |

### 7.2 常见报错

| 现象 | 原因 | 处理 |
|---|---|---|
| `no OTA-capable port found` / `no OTA-capable device answered` | 设备未上电、Host 口没接、串口被占用、设备仍是旧固件、台架 xHCI 卡死 | 检查接线与上电；台架 rebind xHCI（`--xhci-rebind` 自动处理）；`ota_upload.py info` 手工复查 |
| `No device found and no --version given` | 读不到设备且未指定版本 | 给 `--version N`，或先解决连接问题 |
| `package not found for <product> vN` | `--no-build` 时包的版本/产品不匹配 | 核对 `--version`、`--product` 与 `output/` 文件名 |
| `device had a stale upload session; aborting it` | 上次上传没结束 | 正常提示，脚本已自动 ABORT，继续即可 |
| `warning: package version N is not newer than installed M` | 重复装同版本或更低版本 | 属于提示；不低于回滚下限就允许重装 |
| `new firmware did not come up within Ns` | APPLY 后新固件没在超时内回来：签名/版本被 BOOT 拒绝（会追加 FAIL 并启动旧固件），或设备太慢 | `ota_upload.py info` 看 `installed_version` 与 `meta state`；用正确密钥/版本重新打包；或 `--reboot-timeout 90` |
| `upload failed: the device keeps its current firmware` | 上传阶段被拒或超时 | 看上一行的具体状态码（§7.1），处理后重跑同一命令 |
| 一直 `rebinding xHCI ...` | 仅台架；xHCI 控制器在设备复位时卡住 | 等脚本自动完成；无效时检查 `--xhci-rebind` 的 PCI 地址 |
| 设备 `meta state=FAIL` | BOOT 拒绝了暂存包（签名/版本/CRC） | 看 `ok_state` / `flags`，用正确密钥与更高版本重新打包后重试；旧固件仍在运行 |

`ota_upload.py info` 字段：`installed_version` 当前运行的 fw_version；`rollback_floor` 允许安装的最低版本（来自最新 OK 记录）；`upload_active` 是否有未结束的上传会话；`meta: state=PENDING/OK/FAIL flags=0x.. seq=.. ok_state=..`，其中 `flags & 0x01` 表示 APP 已被擦除（APPLY 中途失败），`seq` 是 META 记录序号（每次追加 +1）。

## 8. 安全与注意事项

- **签名密钥（生产已配置）**：`boot/ota_pubkey.h` 中固化了生产 Ed25519 公钥
  `8b07c56fbc3d037b30ebb6050a374c452239a6645f74c5c6a1888a0372cb66c0`，对应私钥种子保存在：
  - GitHub 仓库 secret `OTA_SIGNING_SEED`（CI / Release 自动签名用）；
  - 本机与 bbot 台架的 `~/.config/openterface/ota_release.seed`（权限 0600，**不在仓库内**）。

  本地给生产 BOOT 打包时必须带 `--ota-seed`（`ota_update.sh` 会自动选用本机这个文件）；也可以用
  `python3 tools/ota_pack.py keycheck --seed ~/.config/openterface/ota_release.seed --header boot/ota_pubkey.h`
  核对种子和公钥是否配套。仓库里的 `tools/ota_devkey.seed` 是公开的开发密钥，只对用开发公钥编译的旧 BOOT 有效，生产 BOOT 会拒绝它签名的包。

  **务必备份生产种子**：GitHub secret 设置后无法再读回，本地文件丢失就只能轮换密钥（并让现场设备经 ROM ISP 重刷 BOOT）。
- **轮换 / 换钥**：

  ```bash
  python3 tools/ota_pack.py keygen --seed-out <离线目录>/release.seed --header-out boot/ota_pubkey.h
  grep -v '^#' <离线目录>/release.seed | tr -d '\n' | gh secret set OTA_SIGNING_SEED -R TechxArtisanStudio/Openterface_KM
  ./build.sh --ota-seed <离线目录>/release.seed --ota-version N <product>
  ```

  注意：换了公钥后，现场设备里的旧 BOOT 只认旧公钥，必须经 ROM ISP 刷一次新 `-full.bin`，之后才能用新密钥签名的 OTA 包。
- 签名强制且只在 BOOT 里校验（app 无 RAM 做 Ed25519）：换了密钥的包能上传到 APPLY，但会被 BOOT 拒绝并继续启动旧固件，所以「上传成功」不等于「已安装」，以脚本最后一步的复核为准。
- `fw_version` 必须单调递增；回滚下限取自 META 最新 OK 记录。
- 数据通路为 Host ACM（USB）或已加密、非 guest 的 BLE 链路；网络桥隧道调用 `0x40–0x44` 会被 `DENIED`。BLE 上传请用 Write Without Response 流水线（每帧 ≤128 B），逐帧等应答约 52 s。
- BOOT 自身不能被 OTA 更新；改了 bootloader 只能 ROM ISP。APP 分区上限 240K（当前 app 约 225K），STAGING 压缩上限 159,616 B（当前约 150K）。
- 已知限制：DATA 每帧 128 B、约 4.2 KB/s；OPQT 尚未接入 0x40–0x44；META 为页级 RMW 日志，擦写窗口内掉电最多可能丢 8 条记录（不影响已安装固件启动）。

## 9. 相关文件

| 文件 | 作用 |
|---|---|
| `tools/ota_update.sh` | 一键脚本（本说明主体） |
| `tools/ota_upload.py` | `info` / `upload` / `abort`，CH9329 OTA 客户端 |
| `tools/ota_pack.py` | `keygen` / `pack` / `info` / `combine` / `selftest` |
| `tools/flash.sh` | ROM ISP 烧录（只接受 `-full.bin`） |
| `boot/` | IAP bootloader（`main.c`、Ed25519、inflate、链接脚本） |
| `APP/ota.c`、`APP/ota_shared.c`、`APP/include/ota.h` | app 侧 DFU 接收与 META 日志 |
| `docs/ota-iap-bootloader.md` | 实现细节、分区、协议、测试矩阵 |
