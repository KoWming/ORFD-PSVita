# 天晴传·伏龙之章（ORFD）— PS Vita 原生移植版

<p align="center">
  <img src="docs/assets/ui-title.png" alt="天晴传·伏龙之章 PS Vita 全屏标题界面" width="780" />
</p>

<p align="center">
  <a href="https://github.com/KoWming/ORFD-PSVita/actions/workflows/release-vpk.yml"><img src="https://github.com/KoWming/ORFD-PSVita/actions/workflows/release-vpk.yml/badge.svg" alt="Build and Release PS Vita VPK"></a>
  <a href="https://github.com/KoWming/ORFD-PSVita/releases/latest"><img src="https://img.shields.io/github/v/release/KoWming/ORFD-PSVita?label=Latest%20VPK" alt="Latest VPK"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPL--3.0-blue" alt="License: GPL-3.0"></a>
  <img src="https://img.shields.io/badge/Platform-PS%20Vita%20(HENkaku%20%2F%20Vita3K)-00439C?logo=playstationvita&logoColor=white" alt="Platform: PS Vita">
  <img src="https://img.shields.io/badge/Title%20ID-ORFD00002-246643" alt="Title ID: ORFD00002">
  <img src="https://img.shields.io/badge/%E8%BE%93%E5%87%BA%E5%88%86%E8%BE%A8%E7%8E%87-960%C3%97544%20%E5%85%A8%E5%B1%8F-007EC6" alt="输出分辨率: 960×544 全屏">
  <img src="https://img.shields.io/badge/%E6%B8%B2%E6%9F%93%E5%90%8E%E7%AB%AF-vita2d%20%2F%20NEON-5C4EE5" alt="渲染后端: vita2d / NEON">
  <img src="https://img.shields.io/badge/%E7%A7%BB%E6%A4%8D%E6%9E%B6%E6%9E%84-ARM32%20%E9%9D%99%E6%80%81%E9%87%8D%E7%BC%96%E8%AF%91-E05D44" alt="移植架构: ARM32 静态重编译">
  <img src="https://img.shields.io/badge/%E7%94%A8%E9%80%94-%E9%9D%9E%E5%95%86%E4%B8%9A%20%2F%20%E5%AD%A6%E4%B9%A0%E7%A0%94%E7%A9%B6-B60205" alt="非商业 / 学习研究">
</p>

本项目为 1996 年 DOS 经典日式 RPG **《天晴传·伏龙之章》（*Appare-den: Fukuryuu no Shou* / 天晴伝・伏竜の章）** 的 **PlayStation Vita 原生高性能移植版**。项目采用 **Route D（16-bit x86 静态重编译为原生 ARM32 C++17 + 净室 HAL + 净室外部模块 + `vita2d` / ARM32 NEON 硬件加速管线 + 和风中文 OSD 系统菜单）**，在零运行时 x86 模拟、零内核插件依赖的前提下，实现全 7 个模块原生流畅运行、三核线程异步分工、紧凑立体声 IMA-ADPCM 音轨与完整存读档体验。

---

## 版权声明、禁止商业行为与 AI 辅助移植声明

> [!IMPORTANT]
> **AI 辅助移植声明**：本项目的移植架构设计、16-bit DOS MZ 静态重编译器编写、净室 HAL 与外部模块实现、ARM32 NEON 渲染与大地图跨区性能优化、音频消爆音处理、和风漆金中文 OSD 系统菜单与双语字形图集工具、LiveArea 视觉重设计以及 GitHub Actions 自动化构建工作流，均**由 AI 辅助完成移植开发与验证**。  
> **原游戏版权归属**：《天晴传·伏龙之章》及其剧情、美术、音乐、音效、文字、角色设计与数据文件之全部著作权、商标权及其他知识产权，均归原版权方 **TGL（Technical Group Laboratory）** 及其合法权利继受方所有。  
> **严禁商业行为**：本项目仅限个人学习、怀旧保存与技术研究用途。**严禁**将本项目源码、编译产物（VPK）或自制资源用于任何形式的销售、付费下载、打包贩卖、广告变现、引流收费或其他商业行为；亦**严禁**将原版商业资源与本项目的 VPK 合并公开分发。

### 模块与版权边界说明

| 模块 / 组件 | 来源 / 架构 | 版权与分发说明 |
| :--- | :--- | :--- |
| **原版游戏数据（`OR.DAT`、`*.DAT`、CD 音轨等）** | **TGL（Technical Group Laboratory）**, 1996 | 版权归原版权方所有；**本仓库及发行 VPK 均不包含**，需玩家自备合法原版资源 |
| **净室运行时与平台前端（`recomp/runtime/`、`platform/`）** | 开源净室 C++17 实现（AI 辅助开发） | 零 x86 模拟器 / 零内核插件，接管 DOS/EMS/VGA/音频/存档与 Vita 交互 |
| **净室外部模块与资源解码（`recomp/clean_modules/`、`codecs/`）** | 100% 净室 C++17 重实现（`OPENING` / `ORTITLE` / `ENDING`） | 独立内建 GEM / CFONT / Canvas / Text 解码库，零外部依赖 |
| **核心玩法模块（`ORFIELD` / `ORBTL` / `SFIGHT` / `NEKORUN`）** | 由 `recomp/tools/orfd_recomp.py` 编译期静态提升 | 派生 `mod_*.cpp` 仅在本地/CI 编译期临时生成，**不入库、不分发** |
| **中文 OSD 字体、按键图标与 LiveArea 套图** | `osd_font_zh.hpp`、`osd_icons.hpp`、`sce_sys/*.png` | 自制 8-bit 索引 PNG、离线字形图集（Apache-2.0 `Droid Sans Fallback` 与 `DejaVu Sans`）与内嵌 PS Vita 按键提示图标图集，随开源 VPK 一并发布 |

> `docs/assets/` 中的运行截图仅用于非营利性的移植界面与渲染效果展示，相关游戏画面权利仍归原版权方所有。

### 开源协议（GNU GPL-3.0）

- 本仓库中的全部原创净室移植代码、重编译工具链与构建脚本均依据 **[GNU General Public License v3.0（GPL-3.0）](LICENSE)** 开源发布（详见根目录 [`LICENSE`](LICENSE)）。任何基于本项目代码修改或再分发的衍生作品，均须以兼容的 GPL-3.0 协议公开对应完整源码，防止闭源打包倒卖。
- **版权范围排除**：GPL-3.0 仅适用于本项目原创净室代码，**不授予、亦不涵盖**原游戏《天晴传·伏龙之章》任何受版权保护的数据文件、剧情、美术、音频及商标之权利；原游戏相关资产一律归属 **TGL** 且严禁商业用途与公开随包分发。
- **第三方开源组件致谢**：[VitaSDK](https://vitasdk.org/) / `libvita2d`（MIT）、`Droid Sans Fallback`（Apache-2.0）、`DejaVu Sans`（DejaVu / Bitstream Vera License）。

---

## 游戏真实运行 UI 截图

以下截图均为移植版在 PS Vita **`960×544` 全屏模式**（零黑边拉伸显示）下的真实运行画面与实机 LiveArea 效果：

<table>
  <tr>
    <td align="center" width="50%">
      <img src="docs/assets/ui-title.png" alt="标题画面（全屏模式）" />
      <br />
      <sub><b>标题画面</b>（净室 <code>ORTITLE</code> 模块 · 960×544 全屏模式）</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/assets/ui-field.png" alt="城镇探索画面（全屏模式）" />
      <br />
      <sub><b>城镇探索</b>（<code>ORFIELD</code> · 左上角和风漆金实时 FPS 角标）</sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="50%">
      <img src="docs/assets/ui-battle.png" alt="战斗界面（全屏模式）" />
      <br />
      <sub><b>回合制战斗</b>（<code>ORBTL</code> · 指令菜单与状态栏）</sub>
    </td>
    <td align="center" width="50%">
      <img src="docs/assets/ui-osd-menu.png" alt="和风中文 OSD 系统设置菜单" />
      <br />
      <sub><b>和风中文 OSD 系统设置</b>（<code>START</code> 唤起 · 漆金包角 UI、默认开启即时存档、大地图不遇敌与金钱修改）</sub>
    </td>
  </tr>
  <tr>
    <td align="center" colspan="2">
      <img src="docs/assets/ui-livearea.png" alt="PS Vita 主界面气泡与 LiveArea 效果" width="72%" />
      <br />
      <sub><b>PS Vita 气泡与 LiveArea 视觉</b>（完整中文气泡名「天晴传·伏龙之章」· 8-bit 索引 PNG）</sub>
    </td>
  </tr>
</table>

---

## PS Vita 移植特性亮点

- **零插件依赖，全 7 模块原生 ARM32 运行**：经 `arm-vita-eabi-g++` 编译为纯 ARMv7 机器码，覆盖 `OPENING`、`ORTITLE`、`ENDING`、`ORFIELD`、`ORBTL`、`SFIGHT`、`NEKORUN` 全部模块（静态覆盖率 98.9%–100.0%、111,105 条指令、2,440 入口、`undecoded=0`），并内置净室 x86-16 安全回退解释器兜底动态跳转。**无需** `libshacccg.suprx` 或 `kubridge.skprx` 等任何插件。
- **三核线程分工与极速冷启动**：
  - 启动 `<50 ms` 即刻显示和风漆金中文加载界面，告别冷启动黑屏；
  - **CPU Core 0**：主游戏逻辑、控制器输入与 GPU 渲染提交；
  - **CPU Core 1**：独立高优先级内核音频线程（三缓冲乒乓 DMA + 原生 48 kHz `MAIN` 端口 + 2048 采样平滑缓冲；8-tap 半带抗混叠 FIR 22.05→44.1 kHz 上采样 + 零漂移 `147/160` Catmull-Rom 三次重采样至 48 kHz；4 声道复音 SFX 混音器、单级 C1 双曲软限幅器、逐采样音量平滑与无缝循环交叉淡变，彻底消除大地图破音与尾音爆音）；
  - **CPU Core 2**：后台异步预载 24 MB `OR.DAT` 至内存（1 MB 分块零卡顿）并同步预载当前 BGM 音轨至内存（32 KB 秒开后零闪存 I/O 播放）。
- **深度性能优化（60 Hz 双模式三层平滑卷轴 + 稳帧节拍）**：
  - **60 Hz 亚像素平滑卷轴（默认开启，OSD 可开关）**：将原版 12–15 Hz 整格跳变升级为真正 60.0 Hz 连续亚像素运动；地图中心启用**三层镜头平滑卷轴**（672×432 洁净背景全景层 + 居中锁定主角层 + 屋檐/NPC 前景层），进入地图边缘或小房间时无缝切换为**边缘/室内主角 60 Hz 顺滑滑行**（背景完全静止零回弹），并直接依据原版 `0x0400` 标志与 `ds:0x0042` 1-bit 透明掩码精确提取主角周围 `±24 px` 内全部屋檐/树冠/栅栏遮挡物，杜绝移动穿透与鬼影；
  - **ARM32 NEON（`vtbl.8` × 3 + `vst4.8`）** 单通 4 平面 VGA Mode 12h → `A8B8G8R8` 扫描输出 + 400-bit 脏行增量刷新 + 无除法行索引计算；
  - 三缓冲 `vita2d` 硬件缩放，以硬件 VSync 作为主节拍源，消除双 VSync 拍频抖动；
  - 静态函数直调 `run_call_direct`、热点段独立 `-O2` 编译，配合 `ORFIELD` EMS 标签映射与 `FMAP00..FMAP19` 区块批量搬运快路径，大地图跨区峰值从 `16.97–18.60 ms` 降至 **`2.45 ms`**（800-tick 连续跨区 **0 尖峰、0 跳帧**）。
- **掌机零漏键输入与毫秒级安全退出**：
  - 通过 PS Vita 16 采样控制器环形缓冲按时间戳捕获短促点按边沿，结合读感知快速点按 FIFO 队列与 RPG 单键优先级隔离，彻底解决快速点击菜单/对话无反馈问题；
  - 内置 `QuitModuleSignal` 安全栈展开与有界线程等待，在任意场景/等待循环中从 OSD 菜单或快捷键退出均可即时干净返回 LiveArea，杜绝卡死。
- **和风漆金中文 OSD 系统菜单、即时存档（自动续玩）与设置持久化**：
  - 贴合原版系统窗口美学的绀蓝织纹底板、四角镏金包角、抗锯齿 SDF 同心圆角几何与平滑实心圆角三角形方向指示，内嵌 4-bit 抗锯齿中文字形图集与 PS Vita 原生质感按键图标（零运行时字体/图片文件 I/O）；
  - **默认开启「即时存档（自动续玩）」**：基于指令边界无栈续跑快照（常规 RAM + 4 平面 VGA + 动态 EMS + 定时器 + BGM），Core 0 `< 2 ms` 内存抓取、Core 2 异步 LZ 压缩与 `auto_a`/`auto_b` 双槽位 CRC32 原子轮转落盘；支持每 30 秒定时、切换场景、打开 OSD、待机/低电量与退出自动保存，下次冷启动直接从上次位置续玩，并内置 3 秒防崩溃死循环保护与冷启动按住 `L + R` 跳过续玩 / OSD「返回标题画面」逃生口；
  - **大地图不遇敌（默认关闭，大地图按 `□` 极速开关）**：可在 OSD 菜单中开关，或在大地图自由探索时直接按 **`□`（方块键）** 一键切换并弹出和风中文提示条；仅屏蔽大地图随机遇敌，不影响剧情强制战斗、城镇/迷宫探索或进出场景；
  - 支持画面比例（16:10 / 4:3 / 全屏拉伸 / 1:1 点对点）、双线性/点采样滤镜、原版/2 倍速/极速移动、平滑卷轴（60Hz）、L 键冲刺、方框键双模式、BGM/SFX 独立音量、FPS 角标、大地图不遇敌、金钱修改器（上限 `9,999,999`）、返回标题画面与安全退出；
  - 全部 12 项配置通过 `ux0:data/orfd/settings.cfg` 原子保存（三缓冲增量脏行上传 + 模态 60 Hz 渲染），完全退出重启后自动恢复。
- **原子存档与实机电源兼容**：存档通过 `.SAV.tmp -> rename` 原子写入防止掉电损坏；接入 Vita 本地 RTC 日期、防自动休眠与挂起恢复时钟重置。

---

## 安装与运行说明（PS Vita / PS TV / Vita3K）

### 1. 运行环境要求
- 已破解变革系统（HENkaku / Enso `3.60` / `3.65` 及以上）的 **PS Vita** 或 **PS TV** 实机（亦兼容 **Vita3K** 模拟器）；
- 若包含紧凑 BGM 包，存储卡剩余空间建议不少于 **120 MB**（无 BGM 仅基础资源约 **30 MB**）。

### 2. VPK 安装步骤
1. 前往本仓库 [Releases](../../releases) 页面下载最新带版本号的公开合规安装包（文件名格式：`ORFD_RECOMP-v<版本号>.vpk`，例如 `ORFD_RECOMP-v1.0.0.vpk`，不含任何商业资源）。
2. 通过 USB 或 FTP 将 `.vpk` 文件传输至 PS Vita（如 `ux0:download/`），使用 **VitaShell** 安装（桌面气泡 Title ID 为 `ORFD00002`，名称为 **「天晴传·伏龙之章」**）。
3. 将游戏 `data` 数据文件解压放置到 `ux0:data/orfd/` 目录（见下方数据目录说明与下载链接），然后点击气泡启动游戏。

> **升级提示**：更新新版 VPK 后如需立即刷新气泡名称与 LiveArea 图片缓存，可先卸载旧气泡再安装新版（卸载气泡不会清除 `ux0:data/orfd/saves/` 与 `settings.cfg`）。

### 3. 数据与存档目录说明

- **配套 `data` 数据下载链接**：[夸克网盘（提取码：`XPXB`）](https://pan.quark.cn/s/ec23de358872?pwd=XPXB)（`https://pan.quark.cn/s/ec23de358872?pwd=XPXB`，下载解压后将文件放入 `ux0:data/orfd/`；仅限个人怀旧学习与研究体验，严禁商业用途）

| 文件路径 | 必需 | 用途说明 |
| :--- | :---: | :--- |
| `ux0:data/orfd/OR.DAT` | ✅ | 原版主资源包（约 24 MB） |
| `ux0:data/orfd/OPENING.DAT`、`ORTITLE.DAT`、`ENDING.DAT` | ✅ | 开场、标题、结局原版模块（兼作兼容回退） |
| `ux0:data/orfd/ORFIELD.DAT`、`ORBTL.DAT`、`SFIGHT.DAT`、`NEKORUN.DAT` | ✅ | 城镇/大地图、战斗、格斗与跑酷小游戏原版模块 |
| `ux0:data/orfd/ORFD_BGM.ADP` | 推荐 | 紧凑 4-bit IMA-ADPCM 音轨包（可由 `recomp/tools/pack_audio.py` 生成；亦可直接放置原版 `ORFD.cue` + `ORFD.bin`） |
| `ux0:data/orfd/settings.cfg` | 自动 | 中文 OSD 设置持久化配置文件 |
| `ux0:data/orfd/states/` | 自动 | 即时存档双槽位快照目录（`auto_a.orss` / `auto_b.orss` + CRC32 校验与防死循环守卫） |
| `ux0:data/orfd/saves/` | 自动 | 原版游戏常规存档目录（`APPARE01.SAV` 等，原子写入） |

---

## PS Vita 按键操作说明

| 按键 / 输入 | 游戏内功能说明 |
| :--- | :--- |
| **十字键 / 左摇杆** | 四方向移动角色；在各类菜单与 OSD 中移动高亮焦点 |
| **`×`（交叉键）** | **确定** / 对话 / 调查 / 攻击 / 跳跃（对应 `Space`） |
| **`○`（圆圈键）** | **取消** / 返回 / 副动作（对应 `X`，状态菜单自动映射退出） |
| **`△`（三角键）** | 打开或关闭 **营地菜单 / 返回**（对应 `Esc`） |
| **`□`（方块键）** | **大地图自由探索时**：一键快速开关 **大地图不遇敌**（默认关闭，弹出和风中文提示）；**城镇/迷宫/对话/战斗中**：按 OSD 所选模式运行——默认 **对话快进**（15 Hz `Z` 脉冲，小游戏内保持长按 `Z`），可选 **一键切换 2 倍速移动** |
| **`L` 肩键** | 冲刺加速（对应 `LShift`，可在 OSD 中开关） |
| **`R` 肩键** | 快捷确认（对应 `Enter`） |
| **`START`** | 唤起或关闭 **和风中文 OSD 系统设置菜单** |
| **`SELECT`** | 循环切换画面比例（`16:10 宽屏` / `4:3 复古` / `全屏拉伸` / `1:1 点对点`） |
| **`L + △`** | 切换画面缩放滤镜（`双线性柔和` / `锐利点采样`） |
| **`L + R`（冷启动时按住）** | 跳过本次即时存档自动续玩，直接进入标题画面 |
| **`L + R + START`** | 紧急安全退出并返回 LiveArea（开启即时存档时同步落盘） |

---

## 项目目录结构

```text
ORFD/
├── .github/
│   └── workflows/
│       ├── ci.yml                     # 净室 CI：合规扫描、工具语法、PNG 规范、单元测试
│       └── release-vpk.yml            # 版本更新自动交叉编译并发布 ORFD_RECOMP-v<VER>.vpk
├── docs/
│   └── assets/                        # README 展示用 LiveArea 与 960×544 全屏运行截图
├── recomp/                            # PS Vita 原生移植工程（Route D，100% 净室开源自包含）
│   ├── CMakeLists.txt                 # PS Vita ARM32 (VitaSDK) 与桌面验证双平台构建配置
│   ├── README.md                      # Route D 架构、热点优化与模块技术说明
│   ├── clean_modules/                 # 100% 净室外部模块（OPENING / ORTITLE / ENDING）
│   ├── codecs/                        # 自包含净室资源解码库（GEM / CFONT / Canvas / Text）
│   ├── platform/
│   │   ├── vita/                      # PS Vita 前端、和风漆金中文 OSD UI/字形图集、sce_sys LiveArea
│   │   └── desktop/                   # 桌面端回归验证、性能压测与音频测试入口
│   ├── runtime/                       # 净室运行时（HAL、NEON VGA、音频引擎、CPU、解释器兜底）
│   ├── tools/
│   │   ├── orfd_recomp.py             # 16-bit DOS MZ 静态重编译器（直调与快路径钩子）
│   │   ├── pack_audio.py              # CD 音轨转紧凑 IMA-ADPCM 打包工具
│   │   ├── pack_livearea.py           # 路径空格安全的 LiveArea 资源打包脚本
│   │   ├── gen_osd_font.py            # 双语 4-bit 抗锯齿 OSD 字形图集生成器
│   │   └── gen_osd_icons.py           # PS Vita 按键图标 RGBA8888 内嵌图集生成器
│   └── tests/                         # CPU/VGA、资源解码器单元测试与模块帧回归脚本
├── scripts/
│   ├── build-recomp-desktop.sh        # 静态提升 7 模块并构建桌面验证版
│   └── build-recomp-vita.sh           # 交叉编译公开合规 VPK（支持 --versioned 输出）
├── LICENSE                            # GNU General Public License v3.0 开源协议
├── VERSION                            # 当前发布版本号（更新提交后自动触发 GitHub Release）
└── README.md                          # 项目说明文档
```

---

## 本地编译与 GitHub Actions 自动构建发布

### 1. 自动构建发布工作流（GitHub Actions）

仓库已配置两套自动化工作流：

- **[`.github/workflows/ci.yml`](.github/workflows/ci.yml)（净室 CI）**：每次推送或 PR 自动运行（**零商业数据依赖**），执行仓库商业文件与隐私路径合规扫描、Python 工具语法检查、LiveArea 8-bit PNG 与 `template.xml` 规范验证、CPU/VGA、资源解码器以及中文 OSD SDF 渲染与配置持久化单元测试。
- **[`.github/workflows/release-vpk.yml`](.github/workflows/release-vpk.yml)（版本化 VPK 自动发布）**：
  1. **版本提交更新自动触发**：修改根目录 [`VERSION`](VERSION)（如改为 `1.0.1`）并推送至 `main`/`master`，或推送 `v*` 标签（如 `git tag v1.0.1 && git push origin v1.0.1`）；
  2. **手动网页触发**：在 GitHub Actions 页面选择 **Build and Release PS Vita VPK** 点击 `Run workflow`，可自定义版本号；
  3. **自动产出与合规审计**：自动同步 `VERSION` 到 `param.sfo`（`APP_VER`）、强制校验 VPK 内**零商业资源**、并发布带版本号的安装包 **`ORFD_RECOMP-v<版本号>.vpk`** 与 **`ORFD_RECOMP-v<版本号>.vpk.sha256`** 至 GitHub Release。

> [!NOTE]
> 因静态重编译器需要在**编译期**读取 7 个原版 DOS `.DAT` 文件，但本仓库绝不存放商业资产，使用 `release-vpk.yml` 自动发版前请通过以下任一私密方式配置编译期输入（构建结束后立即销毁，不会进入发布 VPK）：
> - **方式 A（自建 Runner）**：配置仓库变量 `ORFD_DAT_DIR` 指向 Runner 本地合法 `.DAT` 目录；
> - **方式 B**：配置私密 Secret `ORFD_DAT_BUNDLE_URL`（及可选 `ORFD_DAT_BUNDLE_TOKEN`、`ORFD_DAT_BUNDLE_SHA256`）；
> - **方式 C**：配置 4 段私密 Secrets `ORFD_DAT_LZMA_B64_1` ~ `ORFD_DAT_LZMA_B64_4`（7 个 `.DAT` 做 LZMA 压缩并 base64 编码切分，总计约 125 KB / 170 KB 文本）。

### 2. 本地交叉编译 PS Vita VPK

需预先安装 [VitaSDK](https://vitasdk.org/)（确保 `VITASDK` 环境变量已配置且通过 `vdpm` 安装 `libvita2d`）以及 `CMake >= 3.16`、`Python 3`，并将合法原版 `ORFD.zip` 置于仓库根目录：

```bash
export VITASDK=/usr/local/vitasdk
export PATH="$VITASDK/bin:$PATH"

# 1. 将本地合法 ORFD.zip 中的 7 个 .DAT 模块静态提升并构建桌面验证版
bash scripts/build-recomp-desktop.sh

# 2. 交叉编译公开合规 PS Vita VPK（加 --versioned 输出 dist/ORFD_RECOMP-v<VERSION>.vpk 与 .sha256）
bash scripts/build-recomp-vita.sh --versioned

# 3. （可选）将合法原版 CD 音轨转换为紧凑立体声 IMA-ADPCM BGM 包（拷贝至 ux0:data/orfd/ORFD_BGM.ADP）
python3 recomp/tools/pack_audio.py --zip ORFD.zip --rate 22050 --output dist/ORFD_BGM.ADP
```

### 3. 本地净室单元测试（无需 VitaSDK 与商业数据）

```bash
mkdir -p .work-data/tmp

# CPU / VGA Mode 12h 单元测试
g++ -O2 -std=c++17 -Irecomp/runtime \
    recomp/tests/cpu_vga_unit_test.cpp recomp/runtime/orfd_vga.cpp \
    -o .work-data/tmp/cpu_vga_unit_test && .work-data/tmp/cpu_vga_unit_test

# GEM / CFONT / Canvas 净室解码器单元测试
g++ -O2 -std=c++17 -Irecomp/codecs/include \
    recomp/tests/gem_tests.cpp recomp/codecs/src/gem.cpp \
    -o .work-data/tmp/gem_tests && .work-data/tmp/gem_tests
g++ -O2 -std=c++17 -Irecomp/codecs/include \
    recomp/tests/font_tests.cpp recomp/codecs/src/font.cpp \
    -o .work-data/tmp/font_tests && .work-data/tmp/font_tests
g++ -O2 -std=c++17 -Irecomp/codecs/include \
    recomp/tests/canvas_tests.cpp recomp/codecs/src/canvas.cpp recomp/codecs/src/gem.cpp \
    -o .work-data/tmp/canvas_tests && .work-data/tmp/canvas_tests
```
