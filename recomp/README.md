# ORFD Native Static Recompilation & Clean-Room Architecture (`recomp/`)

本目录为 **100% 净室自包含开源移植工程**，采用 **Route D（16-bit x86 静态重编译为原生 ARM32 C++17 + 净室 HAL + 净室外部模块 + PS Vita `vita2d` GPU + 和风漆金中文 OSD）** 架构：

1. **零商业资产 / 零派生代码入库**：静态提升生成的中间 C++ 源码（`mod_*.cpp`）与紧凑音轨包（`ORFD_BGM.ADP`）仅在本地/CI 编译期输出至 `.work-data/recomp/`（已被 `.gitignore` 忽略）。
2. **原生 ARM32 高性能执行**：
   - 净室 16-bit DOS MZ 递归下降静态重编译器（[tools/orfd_recomp.py](tools/orfd_recomp.py)）将全游戏 7 个 `.DAT` 模块（111,105 条指令、2,440 入口、`undecoded=0`）提升为原生 C++17 函数，并生成静态直调 `run_call_direct`，热点段（`ORFIELD: 1000,126e,1278,1299,135b,15b5,1f05`、`ORBTL: 1000`）以 `-O2` 独立编译。
   - 净室安全解释器回退（[runtime/orfd_interp_fallback.cpp](runtime/orfd_interp_fallback.cpp)）兜底极少数动态计算跳转目标。
   - 净室 `APPARE.EXE` HAL（[runtime/orfd_hal.cpp](runtime/orfd_hal.cpp)）接管 `INT 21h`、`INT 67h` EMS 4.0、`INT F0h` CD-DA、`INT F1h` 60 Hz 定时、`INT F2h` WAV 音效、原子存档（`.SAV.tmp -> rename`）、`OR.DAT` 核心 2 异步预载、`ORFIELD` EMS/FMAP 批量快路径、读感知快速点按 FIFO 队列、`QuitModuleSignal` 安全解栈退出，以及**无栈续跑全机即时存档（A/B 双槽位 LZ 压缩 + CRC32 + 核心 2 异步落盘 + 3 秒防死循环守卫）**。
   - VGA Mode 12h 渲染（[runtime/orfd_vga.cpp](runtime/orfd_vga.cpp)）使用 **ARM32 NEON（`vtbl.8` × 3 + `vst4.8`）** 单通 4 平面转 `A8B8G8R8` 扫描输出、400-bit 脏行增量刷新与无除法行索引计算。
   - 音频引擎（[runtime/orfd_audio.cpp](runtime/orfd_audio.cpp)）运行在独立 **CPU Core 1** 内核线程，支持 `ORFD_BGM.ADP` 立体声 4-bit IMA-ADPCM 流解码、RIFF `data` 块长度精确裁剪、SFX 起音/释音包络与 BGM 淡出消爆音。
3. **自包含净室外部模块与解码库（`clean_modules/` + `codecs/`）**：
   - `clean_opening.cpp`（40 幕开场）、`clean_title.cpp`（标题菜单）、`clean_ending.cpp`（结局）均以 100% 净室 C++17 实现，复用内建 `codecs/`（GEM / CFONT / Canvas / Text）解码库。
   - `Machine::register_module()` 支持按模块 ID（`0=ORFIELD`, `1=ORBTL`, `2=SFIGHT`, `3=NEKORUN`, `6=ORTITLE`, `8=OPENING`, `9=ENDING`）无缝替换。
4. **PS Vita 前端、和风漆金中文 OSD 与 LiveArea**：
   - [platform/vita/main_vita.cpp](platform/vita/main_vita.cpp)：`vita2d` 三缓冲 `A8B8G8R8` 纹理、硬件 VSync 主节拍、16 采样控制器环形缓冲边沿捕获、有界超时线程收尾、标准 444 MHz 频率与和风冷启动加载画面。
   - [platform/vita/osd_ui.hpp](platform/vita/osd_ui.hpp) / [osd_font_zh.hpp](platform/vita/osd_font_zh.hpp) / [osd_icons.hpp](platform/vita/osd_icons.hpp)：抗锯齿 SDF 同心圆角几何 + 四角镏金包角 + 绀蓝织纹底板 + 边缘平滑实心圆角三角形方向指示，内嵌 4-bit 抗锯齿中文字形图集与 PS Vita 按键图标图集（零运行时文件 I/O），支持 `ux0:data/orfd/settings.cfg` 原子持久化、即时存档开关、大地图不遇敌、FPS 角标、动态宽度 Toast 提示条与金钱修改器。
   - [platform/vita/sce_sys/](platform/vita/sce_sys/)：完整中文气泡名「天晴传·伏龙之章」与 8-bit 索引 PNG LiveArea 视觉资源，由 [tools/pack_livearea.py](tools/pack_livearea.py) 安全打包。

## 构建命令

在仓库根目录执行（需预先配置 `VITASDK` 与本地合法 `ORFD.zip`）：

```bash
# 1. 静态提升全部 7 模块并构建桌面验证版
bash scripts/build-recomp-desktop.sh

# 2. 交叉编译公开合规 PS Vita VPK（加 --versioned 输出 dist/ORFD_RECOMP-v<VERSION>.vpk 与 .sha256）
bash scripts/build-recomp-vita.sh --versioned
```

## PS Vita 按键映射

- **十字键 / 左摇杆**：方向移动 / 菜单选择
- **`×` (Cross)**：确定 / 对话 / 调查 / 攻击 / 跳跃（`Space`）
- **`○` (Circle)**：取消 / 返回 / 副动作（`X`）
- **`△` (Triangle)**：营地菜单 / 返回（`Esc`）
- **`□` (Square)**：大地图自由探索时一键开关「大地图不遇敌」（默认关闭）；其他场景按 OSD 模式运行——默认「对话快进」（15 Hz `Z` 脉冲，`SFIGHT`/`NEKORUN` 内保持长按 `Z`）；可选「切换倍速」（一键开关 2 倍速移动）
- **`L` / `R`**：冲刺（`LShift`） / 快捷确认（`Enter`）
- **`START`**：唤起 / 关闭和风中文 OSD 系统设置菜单
- **`SELECT`**：循环切换画面比例（16:10 / 4:3 / 全屏 / 1:1）
- **`L + △`**：切换双线性柔和 / 锐利点采样滤镜
- **`L + R + START`**：紧急安全退出并返回 LiveArea
