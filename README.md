# 盯帧 | Yet Another Image Viewer

一款专为 **Windows 11** 打造的极速、全格式、真 HDR 看图软件。

## 核心特性

- **极致 Win11 原生简洁美学**：基于 WinUI 3 + Mica 融合标题栏，全部辅助控件按需浮现，最大化看图画布占比。
- **全格式原生支持**：内置开源解码器，开箱即用支持 JPG、PNG、WebP、TIFF、PSD、PSB、SVG、AVIF、HEIC、JXL、JXR、各类相机 RAW、GIF、ICO、FITS（含天文自动拉伸与去拜耳）、BMP 等。
- **全链路 HDR 与色彩管理**：基于 C++20 + Direct3D 11 / Direct2D FP16 引擎，完整支持 Ultra HDR、Gainmap、HDR JXL/AVIF/HEIC/PNG/JXR，具备全链路 ICC 色彩管理与 SDR 自适应映射。
- **延时摄影级流畅连切**：RAW 两阶段渐进解码（内嵌预览秒切 + 停留/放大无缝精解），配合常规 1~2GB / 连播按本机物理内存自适应（不设 16GB 死上限、128GB 机器默认可用 64GB、设置可自由调节）与停止连播即时内存释放，按住方向键丝滑回放延时序列。
- **按需目录树与底部缩略图栏**：目录树默认不加载不影响启动速度；底部悬浮控制栏内置当前目录虚拟化缩略图胶片条。
- **轻巧二级编辑面板**：裁剪、旋转/翻转/拉直、批注（画笔/箭头/形状/文字/马赛克）、亮度/对比度/饱和度调节，全链路保留 HDR 能力并保护专业原片安全。

## 文档索引

- [项目开发总档.md](项目开发总档.md)
- [AGENTS.md](AGENTS.md)
- [CLAUDE.md](CLAUDE.md)
- [决策文档](决策文档.md)

## 开源协议

本项目采用 [GNU General Public License v3.0](LICENSE) 开源协议。
