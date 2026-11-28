# 生化危机6 安卓版（re6-recomp）

[English](README.md)

把 **Nintendo Switch 版《生化危机6》**原生搬到安卓上运行：游戏自己的 ARM64 代码直接在手机 CPU 上执行，图形（NVN）翻译成 Vulkan，Switch 的系统服务由安卓端实现。不模拟 CPU，所以比模拟器快得多。

> 本项目**不含任何游戏文件、游戏代码和密钥**。你需要从自己的 Switch 导出自己拥有的游戏。

基于 [mhrise-recomp](https://github.com/klark231/mhrise-recomp)（IamWilmar、klark231 的《怪物猎人 崛起》移植），改成运行《生化危机6》。

---

## 快速开始

1. **导出游戏**：用自己的 Switch 导出《生化危机6》**本体 1.0.0 版**的 `exefs` 和 `romfs`（[怎么做](#1-准备游戏文件)）。
2. **装 app**：从 [Releases](https://github.com/MithrandirTheBrave/re6-recomp/releases) 下载 `re6port-vX.Y.Z.apk` 安装，核对 SHA-256。
3. **首次设置**：授权文件访问 → 选游戏文件夹 → 选数据文件夹 → 选 GPU 驱动（[说明](#2-安装和首次设置)）。
4. **开玩**。第一次进新场景会因为编译着色器短暂卡一下，之后就好了。

---

## 适用设备

需要 **安卓 11+、ARM64** 的设备，约 **19 GB** 空间放游戏文件。目前只在两台骁龙设备上测试过：

| 设备 | 芯片 / GPU | 推荐驱动 | 表现 |
|---|---|---|---|
| 联想拯救者 Y700（TB323FU） | 骁龙 SM8850 / Adreno 840 | **Mesa Turnip v27.0.0（A8xx）** | 上限 90 帧时大部分时间满 90，灯光多的场景 70 多帧；720p（全屏适配后 1280×800） |
| AYN Odin 2 | 骁龙 8 Gen 2 / Adreno 740 | **高通系统驱动** | 720p 稳定 60 帧（屏幕上限） |

驱动经验：
- **Adreno 8xx 先试 Turnip，Adreno 7xx 先试系统驱动**。Y700 用系统驱动会掉帧、菜单卡、光影闪烁；Odin 2 用 Turnip 最重的场景只有 43–51 帧。
- 用高通系统驱动时，app 会强制关闭「扩展动态状态」和「动态顶点输入」，否则模型会画坏。
- Turnip 不随 app 提供，需要自己以 `.zip`（AdrenoTools 格式）导入。
- Mali、PowerVR 等 GPU 还没测过，欢迎反馈。

---

## 1. 准备游戏文件

app 需要游戏**本体 1.0.0 版**（标题 ID `01002A000CD48000`，不含更新）的 **ExeFS** 和 **RomFS**，必须来自你自己拥有的游戏：

1. 用你自己的卡带或 eShop 版和你自己的 Switch。**不要从网上下载游戏或密钥**，本项目不提供任何帮助。
2. 在自己的 Switch 上用备份工具（如 nxdumptool）导出游戏本体。
3. 在同一台主机上导出它自己的 `prod.keys`（如 Lockpick_RCM），只供自己使用，不要分享。
4. 用这份密钥提取本体的 ExeFS 和 RomFS：可以用已经装好你自己密钥的模拟器里的「导出 ExeFS / RomFS」，也可以用 `hactool` / `hactoolnet`。

使用前请了解所在地区关于备份的法律。提取后的文件夹（名字随意）：

```
RE6 游戏文件夹
├─ exefs   main、main.npdm、rtld、sdk、subsdk0
└─ romfs   nativeNXx64/（arc、etc、movie、sa、sound、sound_dlc、system、update、serial.srt …）
```

app 会核对 `main` 的 build ID（`2a797a895c35383b0c8052bc6e2b281b`）和 `romfs/nativeNXx64/serial.srt`，版本不对会拒绝。

## 2. 安装和首次设置

1. 安装 APK，把游戏文件夹拷到手机，例如 `内部存储/RE6Port/game`。18 GB 用 `adb push exefs romfs /sdcard/RE6Port/game/` 比 MTP 快很多。
2. 打开 **RE6 port**，按提示：
   - **文件访问**：开启「允许访问所有文件」。游戏只读游戏文件夹，只写数据文件夹。
   - **游戏文件夹**：选到 `RE6Port/game`，app 会自动找 `exefs` 和 `romfs` 并检查版本，应显示「游戏版本 1.0.0 (base)」。
   - **数据文件夹**：放存档、设置、着色器缓存和日志，建议单独一个，例如 `RE6Port/data`。
   - **GPU 驱动**：保持「系统驱动」，或「添加驱动（.zip）」导入 Turnip 后选中。之后也能在 设置 → 系统 → GPU 驱动 里换，下次启动生效。
3. 第一次启动会出现使用条款，同意后创建存档。

---

## 游玩

### 触屏按键

默认布局为 RE6 设计：右手拇指负责瞄准和射击，左摇杆是浮动的（拇指落在哪儿就出现在哪儿），屏幕空白处拖动就是转视角。接上实体手柄时触屏按键自动隐藏；长按空白处可以手动隐藏或显示。

| 按键 | 作用 |
|---|---|
| ZL | 举枪 / 掩护。**轻点**保持举枪，再点放下；**按住拖动**边举枪边瞄准 |
| 准星按钮（ZL 左边） | **辅助瞄准开关**，亮起为开 |
| ZR | 体术；举枪时射击。按住拖动可以边射边跟枪 |
| ZL+ZR（闪电） | 快速射击 |
| Y / X | 换弹、拾取 / 道具栏 |
| B / A | 单人动作（冲刺、转身、闪避）/ 搭档动作 |
| R / L | 草药药片 / 路线指引 |
| 十字键 | 上下切换道具，左右切换武器 |
| R3 | 切换左右肩视角 |
| − / + | 道具菜单 / 暂停 |

每个按键都可以在 设置 → 操作 → 编辑布局 里移动、缩放、隐藏、改图标和文字，也可以添加一次按多个键的按钮。

### 设置菜单

点齿轮打开。顶部是标签页：**操作**、**画面与声音**、**游戏**、**联机**、**模组与金手指**、**系统**、**鸣谢与许可**。大多数设置立即生效，需要重启的会注明。常用的有：

- **画面与声音**：宽高比（「全屏适配」铺满非 16:9 屏幕）、基础分辨率（360p–1080p）、帧率上限（最高 144）、低性能模式、帧率计数器、滤镜。
- **游戏**：
  - **辅助瞄准**（关 / 弱 / 中 / 强）：举枪时准星吸附到最近敌人的头部并跟随它，你仍然可以用摇杆微调，移开较远就解除；准星在敌人身上会减速。强度决定吸附范围（10° / 20° / 35°）和减速程度。
  - **作弊**：无限弹药、快速射击、一击必杀、无限生命、无限体力、敌人不会抓人。只影响本机；联机时请关闭。一击必杀会让任何伤害都致命，倒下的尸体碰到敌人也会致死，敌人扎堆时会连锁死亡。
  - 存档导出（Switch / Eden 格式）。
- **操作**：布局方案、编辑布局、瞄准灵敏度、浮动摇杆、功能图标、实体手柄设置。
- **系统**：GPU 驱动、菜单语言（简体中文 / English）和配色、性能与调试选项。

---

## 局域网联机

目前只有局域网联机，互联网联机还没做。游戏自带的「本地通信」会走 Wi-Fi：一台设备建房，同一网络里的另一台搜索时会自动找到，不需要服务器和 IP。已实测剧情模式（Y700 建房，Odin 2 加入），其他模式还没试。

1. 两台设备连**同一个 Wi-Fi**（或一台开热点），都**关掉 VPN**。
2. 两边 设置 → 联机：「自动搜索同一 Wi-Fi 的房间」保持开；「匹配密钥」两边都留空或填同一个。
3. 主机：开始剧情模式，网络选择里选 **Local Communication（本地通信）**，停在等待画面。
4. 另一台：**Play Game → Friend Match**，房间出现后加入。

找不到房间时：
- 有的路由器开了「AP / 客户端隔离」，换成手机热点试试。
- 也可以直连：在建房的设备上查看 设置 → 联机 →「本机地址」，在加入的设备上选「直接连接」→「添加搜索主机」，填这个地址。
- 端口：搜索用 UDP 39511，房间用 TCP / UDP 39510（可以在「直接连接」里改）。

---

## 常见问题

**闪退或画面异常？** 换另一种驱动（系统驱动 ↔ Turnip）。用系统驱动时，「扩展动态状态」和「动态顶点输入」要保持关闭。

**两边有黑边？** 画面与声音 → 宽高比 → 全屏适配，然后重启游戏。

**帧率低？** 降低基础分辨率或开低性能模式，并检查帧率上限。

**提示找不到 ExeFS 或版本不对？** 要用本体 1.0.0 的 ExeFS（里面有 `main`、`main.npdm`），不能是更新的。

**目前的限制**
- 只支持本体 1.0.0，不读取更新数据。之后计划支持 1.0.2 更新（这个更新加入了体感瞄准）。
- 只有局域网联机。
- 全屏适配下少数 2D 菜单文字会被横向拉伸，16:10 屏上约 11%。
- 游戏内网页（如隐私政策）打不开，会自动跳过；好友、任天堂账号、震动暂时是空实现。
- 「模组与金手指」页里的外部 Mod、Lua 脚本、金手指文件还没在本游戏上全面测试。正式版 APK 不含 Lua 运行时，用 `LUA_LAB=1` 编译的版本才有。

**反馈问题**：开 issue，写明设备、驱动、相关设置，附上数据文件夹里的 `log.txt`；如果有 `crash.txt`，也一起附上。

### 数据文件夹里有什么

| 文件 | 内容 |
|---|---|
| `save/`、`save.bak/` | 存档和它的备份 |
| `mhr.ini` | 设置 |
| `log.txt`、`crash.txt` | 上次运行的日志、上次崩溃的信息 |
| `shaders/`、`pipelines*.bin`、`spirv.bin` | 着色器缓存，删掉会自动重建 |
| `mods/` | 你自己放的 Mod 和金手指文件 |

游戏文件只读，从不修改。

---

## 从源码编译

需要 Android SDK（platform `android-33`、build-tools `35.0.0`）、NDK `28.2.13676358`、JDK 17、Python 3、`curl`：

```sh
bash tools/setup.sh         # 下载第三方源码到 third_party/
bash tools/shaders.sh       # 编译运行时的 compute 着色器
bash tools/build_ffmpeg.sh  # 可选：FFmpeg MP4 解复用（视频备用方案）
bash tools/build_apk.sh     # 输出 build/re6port.apk
```

`build_apk.sh` 的环境变量：`PACKAGE` / `LABEL` 换包名与其他版本共存；`RELEASE=1` 配合 `KEYSTORE` / `KEY_ALIAS` 打签名正式版；`LUA_LAB=1` 带上 Lua 运行时。GitHub 工作流（`.github/workflows/build.yml`）执行的也是这几步。

在设备上调试：`tools/re6_dev.sh build|install|run` 打包可调试版（`com.re6port.dev`）并安装、启动、拉日志；`tools/lldb/` 用于给不留日志的崩溃挂调试器。运行时原理见 `docs/`，那些文档最初是为《怪物猎人 崛起》写的，大部分同样适用。

---

## 版权、致谢与许可证

**声明**：非官方爱好者项目，与 Capcom、任天堂无关，也未获得它们认可。「生化危机」「Resident Evil」「Biohazard」「Capcom」是 Capcom Co., Ltd. 的商标，「Nintendo Switch」是任天堂的商标。本仓库不含游戏代码、游戏数据、密钥或游戏中受版权保护的素材。

**致谢**
- [IamWilmar](https://github.com/IamWilmar)：原版 [mhrise-recomp](https://github.com/IamWilmar/mhrise-recomp)。
- [klark231](https://github.com/klark231)：本项目所基于的 [mhrise-recomp 分支](https://github.com/klark231/mhrise-recomp)，包括 NVN→Vulkan、SDK 实现、app、IP 本地联机等。
- [yun-wulian](https://github.com/yun-wulian)：Lua 运行时、PC Mod 导入、中文菜单和 NVN / Vulkan 修复。
- [khorne-hub](https://github.com/khorne-hub/gu-native) 的 gu-native（《怪物猎人 XX》安卓版）：全屏适配等思路的启发。本项目不含 gu-native 的代码或美术素材。
- 作弊功能：武器和防抓取用的是社区为本版本制作的 Atmosphere 金手指（switch-cheats-db）；生命和体力用的数据位置来自 xtatu、ZiT866、gamerjin、Marloondx 的金手指。
- Eden 模拟器的着色器重编译器，以及 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) 里列出的库。
- 《生化危机6》移植：MithrandirTheBrave（2026）。

**许可证**：[GPL-3.0-or-later](LICENSE)，与 mhrise-recomp 相同。原仓库的提交历史没有保留，本仓库以 2026 年 11 月的 mhrise-recomp 代码为基础加入了《生化危机6》的修改。第三方组件保留各自的许可证，见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
