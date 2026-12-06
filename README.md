# 可莉壁纸 · KleeWallpaper

> 免费、零广告、零捆绑、单文件便携的 Windows 原生硬件加速动态壁纸引擎（Native C++17 + Direct3D 11 + Media Foundation + Direct2D/DirectWrite）。

![桌面组件 - 夜间模式](docs/preview-widgets-dark.png)

![桌面组件 - 日间锁定沉浸](docs/preview-widgets-light.png)

---

## 核心特性

- **极简轻量 · 单文件便携**
  - 纯原生 Win32 + C++17 编写（静态链接 CRT `/MT`），不依赖 Electron、Chromium、Qt 或 .NET 运行时，打包产物仅约 **420 KB**，复制单个 `可莉壁纸.exe` 即可运行或分享。
  - 配置全部保存在同目录 `KleeWallpaper.ini`（若目录不可写则回退至 `%APPDATA%\KleeWallpaper`）。
- **GPU 硬件加速播放**
  - 基于 Windows Media Foundation (`IMFMediaEngine`) + Direct3D 11 (`DXVA` GPU 硬解与 `IDXGISwapChain1` 合成)，支持 `MP4 / MKV / MOV / WMV / AVI / WEBM`，支持填充铺满、完整显示、拉伸铺满、0.5x~1.5x 倍速与定时轮播。
  - 兼容 Windows 10 与 Windows 11（含 Win11 24H2+ Raised Desktop / `WorkerW` / `Progman` 桌面注入），Explorer 重启或显示器拓扑变化后自动重挂，支持多显示器策略（所有屏幕铺满 / 仅主屏幕 / 跨屏拼接）。
- **Direct2D + DirectWrite 高精界面与日夜双主题**
  - 矢量图标、ClearType 亚像素文字排版、浮动磨砂高斯模糊控制栏与背景微光晕染。
  - 支持 **跟随系统 / 日间浅色（暖瓷釉 × 陶土红）/ 夜间深色（暮色炭灰 × 月夜深靛）** 切换；关闭管理窗口即缩入系统托盘并自动释放界面显存与工作集内存。
- **桌面自由组件与透明 PNG 艺术签名**
  - 内置 **16:9 实时排版画布**：可在画布内自由拖拽移动、拖角缩放或通过滑块精细调节极简纸墨风桌面时钟（`50%~200%`）与个人署名（`30%~250%`）。
  - 署名支持 **纯文字短句** 或导入 **透明背景 PNG/WEBP/BMP 艺术签名图片**（WIC 解码，支持 `-180° ~ +180°` 自由旋转）。
  - **锁定沉浸模式**：位置与角度调整完成后点击「锁定组件 · 开启沉浸」，预览画布与组件立即隐藏边框与控制点、悬停无交互干扰。
- **智能省资源 · 防卡顿**
  - 全屏游戏/视频自动暂停（渲染线程直接休眠，CPU/GPU 占用归零）、可选普通窗口最大化暂停、锁屏/息屏暂停、笔记本电池供电暂停。

---

## 快速使用

1. 前往 [Releases](../../releases) 下载最新便携包，解压运行 `可莉壁纸.exe`。
2. 点击 **「添加视频」** 或直接将本地视频 / 文件夹拖入窗口即可自动生成缩略图并应用为桌面壁纸（若软件同级或上级存在 `Wallpapers`、`Videos` 或 `视频File` 文件夹，首次启动会自动扫描导入）。
3. 设好后直接关闭窗口即可隐藏到右下角系统托盘运行；右键托盘图标可随时暂停、静音、切换壁纸或彻底退出并恢复系统静态壁纸。

### 窗口内快捷键

| 快捷键 | 功能 |
| --- | --- |
| `Space` | 暂停 / 恢复动态壁纸 |
| `←` / `→` | 切换上一张 / 下一张壁纸 |
| `M` | 快速静音 / 取消静音 |
| `F1` | 打开新手指南 |

---

## 从源码编译

需要 **Visual Studio 2022**（Community 或 Build Tools，包含 MSVC x64 工具链与 Windows 10/11 SDK）。

在项目根目录运行：

```bat
build.bat
```

脚本会编译 `src\` 下所有源文件与资源并生成 `build\KleeWallpaper.exe` 及同目录 `可莉壁纸.exe`。

---

## 目录结构

```text
├── build.bat          # MSVC x64 一键编译脚本
├── LICENSE            # MIT 开源协议
├── README.md
├── docs/              # 界面预览截图
└── src/
    ├── main.cpp           # 程序入口、单实例通信与 DPI 感知
    ├── config.h/.cpp      # INI 读写、播放列表发现与开机自启管理
    ├── desktop_host.h/.cpp# Win10 / Win11 24H2 桌面窗口宿主挂载
    ├── video_engine.h/.cpp# D3D11 + IMFMediaEngine 解码与 Direct2D 桌面组件合成
    ├── smart_pause.h/.cpp # 全屏 / 最大化 / 锁屏 / 电源智能暂停检测
    ├── ui_manager.h/.cpp  # Direct2D 管理界面、排版画布、高斯模糊 Dock 与托盘菜单
    ├── app.rc / app.ico / app.manifest / resource.h
```

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。
