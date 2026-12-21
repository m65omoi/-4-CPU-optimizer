# HOI4 Thread & Affinity Optimizer (钢铁雄心 IV 线程与核心亲和度优化器)

[![Version: 2.0.0](https://img.shields.io/badge/Version-2.0.0-informational.svg)]()
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Platform: Windows x64](https://img.shields.io/badge/Platform-Windows%20x64-brightgreen.svg)]()
[![Game: Hearts of Iron IV](https://img.shields.io/badge/Game-Hearts%20of%20Iron%20IV%20v1.20.*-orange.svg)]()
[![Zero File Mutation](https://img.shields.io/badge/Integrity-Zero%20Disk%20Mutation-success.svg)]()
[![Steam Workshop](https://img.shields.io/badge/Steam%20Workshop-3860364244-1b2838.svg?logo=steam)](https://steamcommunity.com/sharedfiles/filedetails/?id=3860364244)

基于 **REA（Reverse Engineer Anything）** 逆向工程分析实现的《钢铁雄心 IV》（Hearts of Iron IV）多核调度与线程池优化模块。

> **Steam 创意工坊（源码与指引版，不含二进制 DLL）**：[https://steamcommunity.com/sharedfiles/filedetails/?id=3860364244](https://steamcommunity.com/sharedfiles/filedetails/?id=3860364244)

专为现代 **Intel 混合大小核（P-Core / E-Core，12~15 代 / Arrow Lake）** 以及 **AMD 3D V-Cache 双 CCD 处理器** 设计。通过运行时内存挂钩（Hooking）与 Proxy DLL 代理技术，**缓解原版游戏将工作线程死锁在小核/非缓存核心上导致的“掉队者顿挫”与高线程并发拥堵问题**。

> [!IMPORTANT]
> **零文件破坏保证（Zero Disk Mutation）**：本工具采用非侵入式 `version.dll` 代理转发技术，运行期间仅在内存中执行挂钩，**完全不修改、不破坏任何原版游戏 `.exe`、DLC 或脚本文件**，随时删除即可 100% 复原，兼容 Steam 成就系统与联机校验。

---

## ✨ v2.0.0 更新亮点（跨版本自动适配）

1. **动态 PE IAT 解析**：不再硬编码 `SetThreadAffinityMask` 的 IAT RVA，启动时直接遍历 `hoi4.exe` 导入表定位 `KERNEL32.dll!SetThreadAffinityMask`（已验证 `v1.20.2.1` 自动解析为 `0x2790650`）。
2. **动态 AOB 特征码扫描**：不再硬编码核心探测函数 RVA，改为在可执行段内匹配特征码，并在多重命中时通过 `"Spawning %d worker threads"` 字符串引用交叉消歧（已验证 `v1.20.2.1` 唯一命中 `0x2560E20`）。
3. **宿主进程安全守卫（`hoi4.exe` Guard）**：在 `DllMain` 中严格校验宿主进程名，非 `hoi4.exe`（如启动器 `dowser.exe`）直接跳过所有初始化与日志写入，仅透明转发系统导出。
4. **同步注入与线程安全日志**：移除旧版 `Sleep(100)` 异步竞态，在静态导入阶段同步完成挂钩；日志使用 `CRITICAL_SECTION` 保护并对亲和度拦截日志限流（前 32 条），避免长局游戏日志膨胀。
5. **UTF-8 安全 INI 解析**：改用 Win32 文件 API 直接解析 `hoi4_optimizer.ini`，兼容 UTF-8 BOM 与中英文注释。
6. **Python 外挂补丁器同步升级**：`tools/hoi4_memory_patcher.py` 同样支持动态 PE 节解析 + AOB 扫描。

---

## 🔍 逆向背景：为什么 P 社游戏在现代多核 CPU 上依然卡顿？

通过 REA 工具链对 `hoi4.exe`（PE32+ 64-bit）进行静态与符号分析，揭示了以下调度缺陷：

```mermaid
flowchart TD
    subgraph EngineDefect["原版游戏调度缺陷 (Vanilla Clausewitz)"]
        A["1. 探测逻辑核心数 (Core Count Evaluator)"] --> B["2. 派生 N-1 个 Worker 线程"]
        B --> C["3. 硬编码逐核绑定: SetThreadAffinityMask\n(1 << core_id，部分线程被锁死在小核 E-Core)"]
        C --> D["4. 任务切块分发: PdxParallelFor"]
        D --> E["5. 同步屏障阻断: WaitAndClear()"]
        E --> F["大核早早算完，被迫等待小核\n(掉队者短板效应 / Straggler Effect)"]
    end

    subgraph OptimizerFix["优化器接管逻辑 (HOI4 Optimizer v2.0.0)"]
        G["自适应 CPU 拓扑识别\n(P-Core / E-Core 硬件探测)"] --> H["AOB 动态定位并收敛线程池\n(如 8 纯大核)"]
        H --> I["动态 IAT 拦截 SetThreadAffinityMask\n交由 Windows 11 Thread Director 智能调度"]
        I --> J["大核满载、各 Worker 算力对齐"]
        J --> K["WaitAndClear() 等待大幅缩短，推演更平滑"]
    end
```

### 1. 致命的小核硬绑定（Anti-E-Core Stutter）
- **逆向发现**：游戏通过位移 `1 << core_index` 逐核调用 `SetThreadAffinityMask`。
- **后果**：在 8 P-Core + 12 E-Core 的 20 核 CPU 上，部分工作线程会被**死死锁死在小核（E-Core）上**。由于每小时/每日结算必须调用 `WaitAndClear()`（`pdx_task_details.cpp` 断言），**所有高频大核跑完后必须停下来等待跑在小核上的最慢 Worker**，引发明显的每小时掉帧与午夜顿挫。

### 2. 线程池规模过载与锁竞争（Over-Subscription）
- **逆向发现**：核心探测函数直接读取所有逻辑核心，上限可达 64 线程（`cmp r14d, 40h`）。
- **后果**：在 16 核 32 线程甚至更多核心的 CPU 上，过多的 Worker 线程频繁竞争临界区与 L3 缓存行，导致线程切换剧增、多核效率倒挂。

### 版本偏移对照表（v2.0.0 自动适配，无需手动更新）

| 游戏版本 | `SetThreadAffinityMask` IAT RVA | Core Count Evaluator RVA | 适配状态 |
| :--- | :---: | :---: | :---: |
| 旧版（2026-10 构建） | `0x273E670` | `0x2506F60` | v1.0 / v2.0 |
| `v1.20.2.1` (Operation Postern) | `0x2790650` | `0x2560E20` | **v2.0.0 已实测唯一命中** |
| 未来补丁 | 动态扫描 | 动态 AOB 扫描 | 自动适配 |

---

## 🚀 核心功能特性

1. **CPU 拓扑自适应感知（Anti-E-Core Stutter Hook）**
   - 自动检测 Intel 混合架构（P-Core / E-Core）与 AMD 拓扑；
   - 动态挂钩 `KERNEL32.dll!SetThreadAffinityMask`，绕过小核死锁，交由 Windows 11 Thread Director 和现代调度器动态分发。
2. **线程池黄金规模重塑（Thread Scaler Hook）**
   - 动态 AOB 扫描核心探测函数，默认在混合架构下自动匹配 P-Core 数（限制 `[4..16]`），在均质多核下最高收敛至 **8 线程（1 主线程 + 7 工作线程）**。
3. **针对重度大型 Mod（如 TFR / KR / MD）特别优化**
   - 大型 Mod 包含庞大的国家割据与主线程脚本逻辑。锁定纯大核能保留更高的全核睿频与 L3 缓存命中率。
4. **完全透明的 Proxy DLL 代理架构**
   - 完整转发 `version.dll` 的全部 17 个原生 Windows API 至 `C:\Windows\System32\version.dll`，并对非 `hoi4.exe` 进程完全静默。

---

## 📦 快速安装与使用

### 方法一：Proxy DLL 自动加载（推荐）

1. 下载本仓库中的 [`bin/version.dll`](bin/version.dll) 与 [`bin/hoi4_optimizer.ini`](bin/hoi4_optimizer.ini)（或使用 `build.bat` 自行编译）；
2. 将两个文件复制到《钢铁雄心 IV》游戏根目录（即 `hoi4.exe` 所在目录）：
   ```text
   C:\Program Files (x86)\Steam\steamapps\common\Hearts of Iron IV\
   ├── hoi4.exe
   ├── version.dll           <-- 复制到此处
   └── hoi4_optimizer.ini    <-- 复制到此处
   ```
3. 按日常方式直接从 **Steam** 或 **Paradox Launcher** 启动游戏即可自动生效。

#### 如何验证优化器已正常工作？
启动游戏后，游戏根目录下会自动生成 `hoi4_optimizer.log`，看到以下关键行即表示挂钩成功：
```text
=== Hearts of Iron IV REA-Guided CPU & Thread Optimizer v2.0.0 ===
[SUCCESS] Hooked KERNEL32.dll!SetThreadAffinityMask dynamically (IAT RVA: 0x2790650).
[SUCCESS] Patched Core Count Evaluator dynamically (RVA: 0x2560E20, matches: 1) -> 8 Threads (1 Main + 7 Workers).
[INIT COMPLETE] Optimizer v2.0.0 active (synchronous DllMain attach).
```

#### 如何卸载？
前往游戏目录，直接删除 `version.dll`、`hoi4_optimizer.ini` 和 `hoi4_optimizer.log`，游戏立刻恢复原状。

---

### 方法二：纯外挂内存补丁器（零文件驻留）

如果希望游戏目录下不放置任何 DLL，可以使用外部 Python 注入脚本：
1. 正常启动游戏；
2. 打开终端运行：
   ```bash
   python tools/hoi4_memory_patcher.py 8
   ```
3. 脚本会动态解析运行中 `hoi4.exe` 的 PE 段与 AOB 特征码并写入内存补丁，游戏关闭后自动失效。

---

## ⚙️ 配置文件说明 (`hoi4_optimizer.ini`)

```ini
[Hoi4Optimizer]
; 1 = 启用优化器, 0 = 禁用所有 Hook
Enabled = 1

; 1 = 拦截并绕过硬编码的单核绑定 (拦截 SetThreadAffinityMask)
; 解决大小核 (Intel P-Core / E-Core) 掉队拖累问题，允许 Windows 调度器动态平衡
BypassAffinityPinning = 1

; 目标工作线程池总数 (1 主线程 + N-1 工作线程):
; 0  = 自动模式 (自适应物理大核数量，通常为 8 线程)
; 6  = 强制 6 线程 (1 主线程 + 5 工作线程)
; 8  = 强制 8 线程 (推荐，最适合多数 8 物理大核 CPU 及 TFR/KR/MD)
; 12 = 强制 12 线程
; -1 = 禁用线程池重塑 (使用游戏默认的全部逻辑核心)
WorkerThreadCount = 0

; 1 = 输出运行日志至 hoi4_optimizer.log, 0 = 关闭日志
EnableLog = 1
```

---

## 🛠️ 自行编译源码 (Build from Source)

环境要求：
- Windows 10/11 x64
- Visual Studio 2022 / 2026（勾选“使用 C++ 的桌面开发”）

双击运行根目录下的 `build.bat`，即可一键编译生成 `bin/version.dll`：
```cmd
build.bat
```

---

## 📜 许可证 (License)

本项目基于 [MIT License](LICENSE) 开源。仅供计算机逆向工程技术交流与个人性能优化研究使用。
