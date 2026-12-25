# TerryDock (LightDock)

面向 Windows 10 / Windows 11 的轻量级仿 macOS 风格桌面 Dock，纯 C++20 + Win32 + Direct2D 编写，单文件绿色运行，无需安装额外运行库。

- **下载最新版（v1.1.0）**：[Releases · TerryDock v1.1.0](https://github.com/terry-xu-2077/TerryDock/releases/tag/v1.1.0)（[直接下载 `LightDock.exe`](https://github.com/terry-xu-2077/TerryDock/releases/download/v1.1.0/LightDock.exe)）

---

## 核心特性

### 视觉与交互
- **原生 Direct2D 逐像素 Alpha 渲染**：圆角、毛玻璃、渐变、高光描边、投影、缩放与弹跳全部自绘，不使用 Electron / Tauri / WebView2 / WPF / Qt / Chromium。
- **实时毛玻璃与丰富自定义**：基于 DWM Acrylic / Blur 合成，支持自定义底栏背景色/渐变、不透明度、圆角与高光边框；支持全局与单图标圆角底板（多样式渐变、缩放、不透明度、轮廓）以及内置 HSV 取色器。
- **四边停靠与平滑放大**：支持底部 / 顶部 / 左侧 / 右侧停靠，支持「悬停放大」与「静态」模式，基于阻尼弹簧积分，在 60Hz / 120Hz / 144Hz 刷新率下保持一致手感。
- **高分屏与多显示器支持**：Per-Monitor DPI Aware v2，支持热切换显示器与 RDP 会话重连后自动恢复位置和工作区占位。

### 自动隐藏与系统任务栏
- **自动隐藏 Dock**：支持不占用工作区空间的悬浮自动隐藏，可自定义收回延迟与动画时长；兼容无边框最大化应用（如钉钉、微信、Electron / Qt 等），仅在独占 D3D 全屏下静默隐藏。
- **独立隐藏提示条**：隐藏状态在屏幕边缘显示圆角胶囊提示条，支持**单独设置提示条颜色与不透明度**（设为 `0%` 可完全隐藏提示条同时保留边缘呼出）。
- **隐藏系统任务栏**：可选隐藏当前屏幕底部的 Windows 任务栏（退出时自动恢复），并支持鼠标移至右下角临时呼出系统托盘。

### 内置组件与效率工具
- **开始面板 & 聚焦搜索**：
  - 点击「开始」可弹出自绘开始面板（支持应用置顶、按开始菜单文件夹分组、隐藏应用、电源/设置入口），也可在设置中切换为直接打开系统开始菜单。
  - 点击「搜索」打开聚焦搜索，支持后台 NTFS 文件名索引、应用/文件/文件夹模糊检索与 Google / Bing / 百度联网建议，并支持自定义排除隐私目录。
- **自定义控制中心 / 系统托盘弹窗**：代理拦截并收纳托盘图标，提供仿 macOS 风格的控制中心弹窗，支持快速唤起应用与右键菜单，同时集成快捷设置与通知中心入口。
- **实用内置图标**：
  - **时钟**：支持指针时钟与数字时钟、多样式配色、秒针开关及双格宽幅数字样式。
  - **文件浏览器**：内置快捷入口，右键可直接访问最近文件夹。
  - **下载堆栈**：支持系统图标 / 最新文件 / 叠放堆栈视图与自定义监听目录。
  - **回收站**：实时监听回收站空/满状态，支持自定义空/满图标与右键清空。
  - **应用合集（分组）**：支持拖放或手动将多个应用/文件夹收纳为 2×2 缩略图合集，点击展开浮动菜单。
- **实时窗口预览与消息提醒**：悬停已打开应用直接显示 DWM 实时缩略图预览气泡（单窗口/多窗口均支持，点击精确切换或关闭窗口）；支持应用闪烁消息提醒（图标弹跳 + 未读红点）。
- **内置图标库与中英双语**：支持从本地图片 / ICO 收集图标或直接选用内置 Emoji 图标；完整支持简体中文与 English 界面切换，支持开机自启。

---

## 快速使用

1. 前往 [Releases](https://github.com/terry-xu-2077/TerryDock/releases/tag/v1.1.0) 下载 `LightDock.exe`。
2. 双击直接运行，无需安装。
3. 常用交互：

| 操作 | 行为 |
| --- | --- |
| 左键点击图标 | 启动或激活对应应用（未打开时带启动弹跳） |
| 右键点击图标 | 打开 / 打开所在文件夹 / 图标配置… / 从 Dock 移除 |
| 右键点击 Dock 空白 | 添加应用… / 添加正在运行的应用 ▸ / 新建合集 / Dock 设置… / 退出 |
| 拖拽文件或快捷方式到 Dock | 固定到 Dock，或拖到已有图标/合集上打开与归类 |
| 悬停已运行应用 | 显示实时 DWM 窗口预览气泡，点击切换对应窗口 |
| 点击「开始」/「搜索」 | 打开自定义开始面板 / 聚焦搜索（支持 ↑↓ 选择、回车打开、Ctrl+回车定位目录） |
| 点击「控制中心」 | 打开自定义系统托盘弹窗，管理后台托盘图标与快捷设置 |
| 右键点击系统托盘图标 | Dock 设置… / 显示器 ▸ / 语言 ▸ / 关于 / 退出 |

所有外观与行为调整（大小、停靠边、自动隐藏细节、提示条颜色与不透明度、底栏与单图标底板样式等）均支持**实时预览**，取消则自动回滚。

---

## 配置文件

配置文件与缓存保存在用户目录下：

```text
%APPDATA%\LightDock\config.json       应用列表、布局与外观参数
%APPDATA%\LightDock\icons\            图标缓存（PNG）
%LOCALAPPDATA%\LightDock\filenames.idx 聚焦搜索本地文件名索引
```

图标在首次添加时按 `PrivateExtractIconsW` → `SHIL_JUMBO` → `IShellItemImageFactory` → `SHGetFileInfoW` 择优提取并做内容归一化后缓存为 PNG，后续启动直接读取缓存。

---

## 从源码构建

项目使用 CMake + 项目内置 MinGW-w64 工具链，无需安装 Visual Studio。

1. 首次克隆仓库后，运行一次工具链初始化脚本（安装 WinLibs MinGW-w64 到 `_toolchain\mingw\mingw64`）：

```bat
setup-toolchain.bat
```

2. 运行构建脚本（自动停止旧实例、编译并启动新构建的 `LightDock.exe`）：

```bat
build.bat
```

仅编译不启停程序可使用：

```bat
build.bat --build-only --no-pause
```

构建产物位于：

```text
build_mingw\LightDock.exe
```

静态链接 GCC 与 C++ 运行库（`-static -static-libgcc -static-libstdc++`），运行时仅依赖 Windows 系统自带 DLL，拷贝即可运行。

开发调试时也可直接运行 `update-build-run.bat`，依次完成停旧实例 → `git pull --ff-only` → 编译 → 启动。

---

## 技术栈与渲染架构

| 项 | 选择 |
| --- | --- |
| 语言 | C++20 |
| 窗口 | Win32 API（无第三方 UI 框架） |
| 渲染 | Direct2D + DirectWrite + WIC + DWM |
| 系统集成 | Windows Shell API / AppBar / Shell Hook / DWM Thumbnail |
| 构建 | CMake + MinGW-w64（静态链接） |

```text
Win32 HWND (WS_EX_LAYERED)
    ↓
Direct2D DC RenderTarget（绑定 32bpp DIB Section）
    ↓
Premultiplied BGRA 离屏位图
    ↓
UpdateLayeredWindow → 桌面
```

- **透明穿透与不抢焦点**：`WM_NCHITTEST` 仅在面板与图标区域返回 `HTCLIENT`，其余透明区域返回 `HTTRANSPARENT`；`WM_MOUSEACTIVATE` 返回 `MA_NOACTIVATE`。
- **低空闲占用**：动画期间按显示器刷新率推进弹簧；静止后退出渲染循环，仅以低频定时器做指针命中与 1Hz 进程状态检查，空闲 CPU 接近 0%。

---

## 目录结构

```text
TerryDock/
├─ CMakeLists.txt
├─ README.md
├─ LICENSE
├─ build.bat                   一键停止旧实例、编译并启动
├─ setup-toolchain.bat         下载配置本地 MinGW-w64 工具链
├─ update-build-run.bat        拉取代码并重新构建运行
└─ src/
   ├─ main.cpp                 程序入口（无控制台）
   ├─ App.{h,cpp}              主循环、自动隐藏/全屏检测、输入与渲染调度
   ├─ AppInternal.h            App 内部公共声明
   ├─ AppHelpers.cpp           窗口属性判定、任务栏/显示器辅助工具
   ├─ AppCollections.cpp       应用合集、下载堆栈与浮动菜单
   ├─ AppMenus.cpp             右键菜单、托盘菜单与中英文文案映射
   ├─ AppRunningApps.cpp       运行中应用同步、窗口激活与消息提醒
   ├─ AppSettingsUi.cpp        Dock 设置、单图标配置与图标库弹窗
   ├─ AppLauncher.{h,cpp}      应用启动器（ShellExecuteEx / AUMID）
   ├─ DockWindow.{h,cpp}       Win32 分层窗口、AppBar、隐藏提示条与拖放目标
   ├─ GlassLayer.h             DWM Acrylic / Blur 毛玻璃底层窗口
   ├─ DockRenderer.{h,cpp}     Direct2D 离屏绘制（背景、图标、时钟、气泡）
   ├─ ClockDigitPaths.h        数字时钟矢量路径
   ├─ DockLayout.{h,cpp}       高斯放大与面板布局计算
   ├─ DockTransform.h          四边停靠坐标变换
   ├─ Animation.{h,cpp}        阻尼弹簧积分器
   ├─ DockItem.{h,cpp}         Dock 条目模型与多级位图缓存
   ├─ WindowPreview.{h,cpp}    DWM 实时缩略图窗口预览气泡
   ├─ TrayService.{h,cpp}      系统托盘代理与自定义控制中心弹窗
   ├─ Launcher.{h,cpp}         自定义开始面板与聚焦搜索界面
   ├─ FileSearch.{h,cpp}       后台 NTFS 文件名索引与增量监听
   ├─ SearchOptions.{h,cpp}    聚焦搜索选项与隐私排除列表
   ├─ MacUi.{h,cpp}            Direct2D 自绘 macOS 风格设置窗口与菜单
   ├─ ColorPicker.{h,cpp}      自绘 HSV 颜色选择器与屏幕吸管
   ├─ ProcessMonitor.{h,cpp}   进程与顶层窗口轮询
   ├─ IconLoader.{h,cpp}       Shell 高清图标提取与 PNG 缓存
   ├─ Config.{h,cpp}           config.json 序列化与加载
   ├─ Json.{h,cpp}             轻量 JSON 解析器
   └─ Utils.{h,cpp}            路径、编码与 ComPtr 等基础工具
```

---

## License

MIT
