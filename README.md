<p align="center">
  <img src="src/Yaiv.App/Assets/app-icon-512.png" width="128" height="128" alt="盯帧 应用图标" />
</p>

<h1 align="center">盯帧 · Yet Another Image Viewer</h1>

<p align="center">
  专为 <strong>Windows 11</strong> 打造的极速、全格式、真 HDR 看图与轻量化照片整理工具
</p>

<p align="center">
  <a href="https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/latest">
    <img src="https://img.shields.io/github/v/release/EnderBull/Yet-Another-Image-Viewer?style=flat-square&color=2B6BFF&label=Release" alt="Latest Release" />
  </a>
  <img src="https://img.shields.io/badge/Windows-11%20x64-14BAFA?style=flat-square" alt="Windows 11 x64" />
  <img src="https://img.shields.io/badge/WinUI%203%20%2B%20C%2B%2B20-Direct3D%2011%20FP16-8B46FF?style=flat-square" alt="WinUI 3 + C++20" />
  <a href="LICENSE">
    <img src="https://img.shields.io/badge/License-GPL--3.0-4E5BFF?style=flat-square" alt="GPL-3.0 License" />
  </a>
</p>

<p align="center">
  <a href="https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/latest"><strong>下载 Windows 11 安装包 (setup.exe)</strong></a>
  &nbsp;·&nbsp;
  <a href="#核心特性">核心特性</a>
  &nbsp;·&nbsp;
  <a href="#支持格式39-个后缀">支持格式</a>
  &nbsp;·&nbsp;
  <a href="#常用快捷键">快捷键</a>
  &nbsp;·&nbsp;
  <a href="#从源码构建">从源码构建</a>
</p>

---

## 核心特性

- **Windows 11 原生云母美学**：基于 WinUI 3 + Mica 融合标题栏打造；空启动页与图库共享双栏云母画布，全窗口支持柔和蓝紫起伏内发光拖放提示，独立云母设置窗提供 5 分类卡片与深浅色主题实时切换。
- **全链路真 HDR 与色彩管理**：底层由 **C++20 + Direct3D 11 / Direct2D FP16 scRGB** 渲染管线驱动，支持 HDR 显示器原生高亮输出、SDR 屏幕自动 Tone Mapping、一键 HDR/SDR 对比预览，以及基于 `lcms2` 与多线程 RGB 矩阵-曲线快速路径的全链路 ICC 色彩管理。
- **极速预读与物理页即时归还**：内置多线程定向预读引擎与逐帧节奏步进，按住方向键可丝滑回放高像素连拍/延时序列不跳帧；常规浏览低内存驻留，连播突发预算默认按本机物理内存 50% 自适应，松手 0.5 秒后通过 Windows 物理页即时归还机制自动释放内存。
- **RAW / 超大 PSB / 天文 FITS 专项优化**：
  - 相机 RAW 采用两阶段渐进解码（内嵌预览毫秒级秒开连切 + 停留/放大后台 `LibRaw` 精解，配合预览引导平滑影调对齐）；
  - Photoshop `PSD / PSB` 直接读取文件中保存的合成图，支持原始像素、PackBits、ZIP 和带预测的 ZIP 压缩。缺少可用合成图时可显示文件内嵌的预览图；
  - 天文 `FITS` 原生支持 Auto-STF 自动拉伸、拜耳去马赛克与原亮度一键切换。
- **缩略图图库、极速拷卡与批量重命名**：完整原比例不裁切缩略图网格、按格式可折叠分组、RAW+JPG 合并开关、双向非线性的图库↔大图缩放过渡、常驻可折叠目录树与顶部常用目录、后台多任务拷卡进度条、以及变量胶囊两阶段安全批量重命名。
- **轻巧二级编辑与原片安全保护**：支持裁剪（含横竖构图一键翻转）、旋转/翻转/拉直、画笔/箭头/形状/文字（描边与底色精细调节）/马赛克/模糊、亮度/对比度/饱和度调整、批量调整图像大小与全链路 HDR 保存；RAW、PSD/PSB、FITS、多页/高位深 TIFF 等专业原片严格受保护，绝不静默覆盖。
- **多窗口 / 单窗口自由切换**：支持默认独立多窗口或即时切换单窗口复用，安装时注册图片后缀至右键「打开方式」与 Windows「默认应用」候选。

---

## 支持格式（39 个后缀）

下表对应当前源码。内置静态编译开源解码库（`libjpeg-turbo`、`LibRaw`、`libjxl`、`libavif`、`libheif`、`cfitsio`、`libtiff`、`libpng`、`libwebp`、`lcms2` + WIC / Direct2D）。

| 类别 | 支持扩展名 |
| :--- | :--- |
| **常规与高动态范围图像（16 个后缀）** | `.jpg` `.jpeg` `.jpe` `.jfif` `.png` `.apng` `.webp` `.bmp` `.dib` `.gif` `.tif` `.tiff` `.ico` `.jxr` `.wdp` `.hdp`（含 Ultra HDR / Gainmap JPEG） |
| **相机 RAW（12 个后缀）** | `.dng` `.arw` `.nef` `.cr2` `.cr3` `.orf` `.rw2` `.raf` `.pef` `.srw` `.3fr` `.iiq` |
| **矢量与现代编码（6 种）** | `.svg` `.jxl` `.avif` `.heic` `.heif` `.hif` |
| **天文与设计原稿（5 种）** | `.fit` `.fits` `.fts` `.psd` `.psb` |

GIF、WebP、APNG 和动画 AVIF 支持自动播放、暂停和逐帧查看。HDR APNG／AVIF 序列在 HDR 屏幕上保留高光，在普通屏幕上自动调整亮度。

---

## 下载与安装

前往 [**GitHub Releases**](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/latest) 下载并运行 `Yaiv-Setup-1.1.0-x64.exe`。

- 仅支持 **Windows 11 (x64)**（Windows 11 21H2 / Build 22000 及以上）。
- 安装包已自包含 Windows App SDK 并**内嵌微软官方签名的 `.NET 10` x64 运行时**；若目标电脑已安装 `.NET 10` 运行时，安装程序会自动检测并跳过，绝不重复安装。
- 安装时可选择单用户或所有用户，并注册图片文件关联候选。已有 .NET 10 x64 运行时的电脑可以免管理员进行单用户安装；首次安装运行时需要管理员授权。

---

## 常用快捷键

| 场景 | 快捷键 | 功能 |
| :--- | :--- | :--- |
| **看图与浏览** | `←` / `→` | 上一张 / 下一张（长按丝滑连播） |
| | 滚轮 / 双击 | 以指针为中心缩放 / 适应窗口与 `1:1` 切换 |
| | 触摸板双指滑动 / 捏合与张开 | 平移放大的图片 / 以光标位置为中心缩放 |
| | `Space` / `,` / `.` | 动图播放暂停 / 上一帧 / 下一帧 |
| | `Ctrl+B` / `I` / `Ctrl+,` | 展开或收起目录树 / 信息与直方图抽屉 / 设置窗口 |
| | `Ctrl+O` / `Ctrl+S` | 打开图片 / 另存为 |
| | `E` | 进入或退出二级编辑面板 |
| **文件管理与图库** | `Esc` / `Backspace` | 从单图返回缩略图图库 |
| | `F2` / `Delete` / `Ctrl+Z` | 批量重命名 / 移入回收站（快按两次直删）/ 撤回删除 |
| | `Ctrl+Shift+C` | 复制当前图片完整路径 |
| | `Ctrl+滚轮` | 缩略图图库下缩放网格卡片尺寸 |

---

## 从源码构建

### 环境要求
- Windows 11 (x64)
- Visual Studio 2022 Build Tools（MSVC 19.44+、CMake、Ninja、Windows 11 SDK `10.0.26100.0`）
- .NET 10 SDK (`10.0.200+`)
- Inno Setup 6（仅构建安装包时需要）

### 首次准备完整编解码依赖

在仓库根目录执行。依赖版本由 `vcpkg.json` 固定，安装目录供 Windows 构建脚本使用。

```powershell
New-Item -ItemType Directory -Path .cache -Force | Out-Null
git clone https://github.com/microsoft/vcpkg.git .cache/vcpkg
& .\.cache\vcpkg\bootstrap-vcpkg.bat -disableMetrics
& .\.cache\vcpkg\vcpkg.exe install --triplet x64-windows-static "--x-install-root=$PWD\.cache\vcpkg-installed"
```

### 一键编译与打包
```powershell
# 全量编译 C++20 原生引擎、运行全部 26 组 CTest 单元测试并构建 WinUI 3 Release 应用
powershell -ExecutionPolicy Bypass -File scripts\build-windows.ps1 -Configuration Release -RequireReleaseCodecs

# 构建含 .NET 10 前提包的 Windows 安装器（输出至 .cache\dist\）
powershell -ExecutionPolicy Bypass -File scripts\package-windows.ps1
```

正式打包会核对完整编解码依赖，缺少依赖时停止并报告缺项。

---

## 项目文档

- [项目开发总档.md](项目开发总档.md)
- [决策文档.md](决策文档.md)
- [AGENTS.md](AGENTS.md)
- [CLAUDE.md](CLAUDE.md)

## 开源协议

本项目采用 [GNU General Public License v3.0 (GPL-3.0)](LICENSE) 开源协议。
