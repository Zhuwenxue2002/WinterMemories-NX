# WinterMemories-NX — 《冬日狂想曲》Nintendo Switch 原生 C++23 移植引擎

[![pipeline status](https://gitlab.com/adou-nx/WinterMemories-NX/badges/main/pipeline.svg)](https://gitlab.com/adou-nx/WinterMemories-NX/-/commits/main)

> **English Summary**  
> **WinterMemories-NX** is a standalone native C++23 Nintendo Switch runtime port for *Winter Memories* (RPG Maker MV 1.6.1 / PIXI v4.5.4, 59 active plugins), built directly on **libnx + Deko3D + Audren + FreeType + QuickJS-ng** (zero SDL2 / OpenGL ES / EGL / Dear ImGui / libmpg123).  
> **Legal Notice:** This repository contains **engine source code and asset-processing scripts only**. No copyrighted game assets (`.rpgmvp`/`.rpgmvo`/`.json`/`.js`), fonts, official artwork, saves, or Nintendo console keys are included or distributed. You must provide your own legally purchased PC copy of the game.

---

## 免责声明与版权边界

- 本项目以 **[GPL-3.0-or-later](LICENSE)** 协议开源（`third_party/quickjs/` 保留其上游 MIT 许可证）。
- 本仓库及 Release 附件**不包含任何游戏本体数据、剧情文本、图片/音频（`.rpgmvp`/`.rpgmvo`）、版权字体（`LOLITA.ttf`/`setofont.ttf`/`cour.ttf`）、官方图标、已签名 `.nsp` 或任何任天堂密钥**。
- 运行本项目需要您自行准备合法购买的 PC 正版游戏文件（Steam `ver2.14` + 官方简中补丁 `v1.04`）。

---

## 核心架构特性

- **1:1 原版渲染与精准视口**：原生 `745×400` 逻辑画布经 Deko3D 严格等比居中输出（掌机 `1280×720` `{0,16,1280,688}`，底座 `1920×1080` `{0,24,1920,1032}`，上下纯黑边零拉伸），支持按图层 `Nearest` / `Linear` 双采样、透明 PNG 零分配去白边、5 个 `per_warp_scratch_sz == 0` 的 Maxwell SM53 着色器、自适应分块上传与 `h <= 8` `OneGob` 修复，掌机/底座热插拔保活显存纹理不重载。
- **固定三核分工与零 JIT**：
  - **Core 0**：主游戏循环、纯 C 字节码解释器 **QuickJS-ng**（兼容 Horizon `W^X`）、Deko3D 命令提交与融合手柄状态机；
  - **Core 1**：专用单线程异步 PNG 解码与预热队列（实时/预热双优先级，Full-RAM `512 MiB` LRU）；
  - **Core 2**：专用 `audren` 48 声道硬件流式混音（`vorbisidec` 直解 `.rpgmvo`，4 档采样率原速直传、`LOOPSTART` 无缝循环、短 SE PCM16 LRU 缓存）。
- **7 万文件秒级挂载与安全存档**：离线 `SVFS1` 二进制索引（`winter_vfs.idx`）实现约 7 万文件 O(1) 挂载；16 槽存档采用四步原子写（`.tmp -> fsync -> .bak -> rename`）+ `.bak` 损坏自愈 + 单帧合并 NAND 提交。
- **原生 Switch 体验适配**：
  - 23 态零篡改融合操控（1:1 电容触控 + 十字键/摇杆智能焦点吸附 + 全部实时小游戏与睡眠拖拽专属适配，绝不修改原版游戏开关/变量）；
  - 原生系统中文输入法 `swkbd` 起名与手动 30 秒系统录屏（长按截图键）；
  - 零顶层黑遮罩：配套无版权脚本 `scripts/build-switch-overrides.py`，可在本地读取玩家正版原图按原画风生成 Switch 教学覆写图。

---

## 快速上手（免编译，使用 Release 提供的 `.nro`）

> **重要**：请务必使用 **Title Override** 方式启动 Homebrew Menu（按住 **R** 键打开任意已安装游戏进入相册外全内存模式），以获取完整的 Full-RAM 内存与系统录屏支持；Applet 模式内存受限仅用于应急。

### 1. 准备 SD 卡目录结构

将 Release 中的 `WinterMemories.nro` 解压至 Switch SD 卡，并把您自己的 PC 正版游戏 `www/` 目录下的内容（已打好官方补丁）放入 `data/`：

```text
sdmc:/switch/WinterMemories/
├── WinterMemories.nro        # 来自 Release（内置 5 个着色器，零版权资源）
├── data/                     # 您的正版游戏 www/ 目录内容（包含 data/System.json、img/、audio/、fonts/、js/ 等）
│   └── winter_vfs.idx        # [强烈建议] 由 scripts/build-vfs-index.py 生成，大幅加速约 7 万文件启动挂载
└── switch_overrides/         # [可选] 由 scripts/build-switch-overrides.py 生成的 16 张 Switch 按键教学图
```

### 2. （推荐）在电脑端生成加速索引与 Switch 教学覆写图

只需 Python 3（生成教学覆写图需安装 `Pillow`）：

```bash
# 1. 生成约 7 万文件的 SVFS1 离线高速索引（写入 data/winter_vfs.idx）
python3 scripts/build-vfs-index.py /path/to/your/data

# 2. [可选] 基于您的正版原图本地生成 16 张原画风 Switch 教学图
python3 scripts/build-switch-overrides.py \
  --clean-dir /path/to/your/data \
  --out-dir /path/to/your/switch_overrides
```

将生成的 `winter_vfs.idx` 放入 `sdmc:/switch/WinterMemories/data/`，`switch_overrides/` 放入 `sdmc:/switch/WinterMemories/switch_overrides/`，启动 `WinterMemories.nro` 即可游玩。存档默认安全保存在 `sdmc:/switch/WinterMemories/save/`。

---

## Switch 手柄与触控按键说明

| 场景 | 按键 / 操作 | 功能 |
| :--- | :--- | :--- |
| **全局** | 电容触控屏 | 1:1 逻辑画布直触（含 `PictureDrag` 睡眠直接拖拽，黑边自动忽略） |
| **全局** | `L + R + -`（长按 0.5 秒） | 防卡死复位（对应原作 `T` 键 `tasukete`） |
| **大地图 / 房间** | 方向键 / 左摇杆 | 智能吸附房间门、浮动箭头、人物与图标 |
| **大地图 / 房间** | `A` / `B` / `ZL` | `A` 确认交互；`B` 立即清焦点并打开菜单（或取消技能施放）；`ZL` 纯取消焦点不开菜单 |
| **大地图 / 房间** | `L` / `R` · `Y` · `X` | `L/R` 切换技能栏；`Y` 快捷选技能（`Y→A→A` 零拖杆施放）；可挑战对象聚焦时 `X` 发起拍拍卡 |
| **对话** | `A` / `B` / `Y` 或 `ZR` | `A` 推进对话；`B` 隐藏对话框 / 取消选项；按住 `Y` / `ZR` 快进 |
| **H 场景 / 换位** | `ZR` / `ZL` / `X` / `A` / `B` | 按住 `ZR` 加速、`ZL` 锁定速度、`X` 手动射精（条件满足时）、`A` 选中当前组合切换体位、`B` 取消 |
| **绘画日记** | `L` / `R` · `Y` · `B` | `L/R` 翻页；`Y` 查看笔记；`B` 重画 / 返回 |
| **小游戏** | 方向键 / `A` / `B` / `ZR` / 触屏 | 算数/洗碗支持 `↑/↓` 选档或 `ZR`/触屏直控；射的支持 `2×5` 跳靶与精密瞄准；端盘配膳四车道瞬切 |

---

## 从源码构建

### 环境要求
- **Linux 宿主机测试**：CMake `>= 3.24`、Ninja、GCC/Clang（C++23）、FreeType、libpng、zlib、libogg、libvorbis / vorbisidec
- **Switch 交叉编译**：[devkitPro](https://devkitpro.org/) `devkitA64`、`libnx`、`deko3d`、`uam` 及 Switch portlibs（`switch-freetype`、`switch-libpng`、`switch-zlib`、`switch-libogg`、`switch-libvorbisidec`）

### 编译与验证命令

```bash
# 1. 受控 UI 零裸色检查
bash scripts/audit-ui-tokens.sh

# 2. 宿主机 Debug (ASan + UBSan + LSan) 全量单元测试
cmake --preset debug-asan && cmake --build build/debug-asan -j$(nproc) \
  && env -u ASAN_OPTIONS -u LSAN_OPTIONS -u UBSAN_OPTIONS ctest --test-dir build/debug-asan --output-on-failure

# 3. 宿主机 Release 单元测试
cmake --preset release && cmake --build build/release -j$(nproc) \
  && ctest --test-dir build/release --output-on-failure

# 4. 编译 5 个 Maxwell SM53 着色器（.dksh）
bash scripts/build-shaders.sh

# 5. Nintendo Switch 交叉构建（产出 build/switch/WinterMemories.nro 及 ExeFS/NACP）
bash scripts/build-switch.sh
```

> 若需本地离线封装自用 NSP，可使用 `scripts/package-nsp.sh`（需用户自行在本地提供 `hacbrewpack` 与从个人主机导出的 `prod.keys`，本仓库不提供任何密钥或签名工具）。

---

## 仓库目录结构

- `src/core/`：C++23 跨平台基础库（`FlatContainers`、四步原子写 `AtomicFile`、日志脱敏、默认关闭的只读 `ONX1` USB 遥测）
- `src/platform/`：Switch 生命周期、手动录屏、共享字体链（`NintendoExt` + 简中兜底）、系统中文 `swkbd`
- `src/audio/`：`vorbisidec` OGG/WAV 解码与 Core 2 `audren` 48 声道硬件混音器（含短 SE PCM16 LRU）
- `src/rhi/`：Deko3D 后端（GM20B 一致性屏障、双采样器、自适应分块上传、`h <= 8` `OneGob` 修复、VRAM LRU）与 FreeType 字库图集
- `src/vfs/`：`RpgmvVfs`（`SVFS1` 索引 + `switch_overrides/` 优先层 + UTF-8/`%XX` 双通）、`MvImageDecoder`（透明 PNG 去白边）与 Core 1 异步解码线程
- `src/mv/`、`src/app/`：RPG Maker MV / PIXI / Canvas2D / 16 槽存档桥接、23 态手柄融合状态机、SDF 提示角标与应用主循环
- `shaders/`：5 个活跃 GLSL 着色器源码
- `switch/`：Switch 应用权限配置 `winter_npdm.json`
- `scripts/`：构建、着色器编译、门禁审计、索引生成、教程改图生成与只读 USB 遥测客户端
- `tests/`、`tools/`：7 套宿主机无头单元测试与无头校样工具
- `third_party/quickjs/`：上游纯 C QuickJS-ng 引擎（MIT）

---

## 许可证

- 本项目源码采用 **[GNU General Public License v3.0 or later](LICENSE)**。
- `third_party/quickjs/` 遵循其原始 MIT 许可证（见 `third_party/quickjs/LICENSE` 与 `third_party/quickjs/UPSTREAM.txt`）。
