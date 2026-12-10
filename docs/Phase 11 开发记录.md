# Phase 11 开发记录

## 2026-12-09 开工

用户确认实施四种格式，追加 FITS 提速并要求兼顾各新格式的解码速度，尤其 XISF。按 [阶段规划](Phase%2011%20阶段规划.md) 执行。Windows 项目根目录 `main` 基线 `5f07060`，现行对照为 Phase 10 测试程序及现有全编解码原生库。

## 实现

- 对本机真实 FITS 样张 `result-1.fit`（6024 × 4024 RGB，291 MB）各解码三次。Phase 10 的首图预览、缩略图及全分辨率中位数分别为 834、983、1498 ms。
- FITS 通过 CFITSIO 磁盘接口按需读取。常见未压缩的 32 位浮点和 16 位整数，直接合并相邻像素生成小预览，并保留原始亮度范围。缩放值、未定义整数像素、拜耳阵列与压缩图继续走现有兼容路径。
- XISF 支持单文件的附加、内联与嵌入像素块，支持灰度、RGB、常见拜耳阵列以及原亮度与 Auto-STF 切换。未压缩的顺序像素分段读取，压缩数据解压后直接生成预览。JPEG 2000 可利用码流中的分辨率层，EXR 按条带或瓦片读取，并在适用时选择已有的小尺寸层。Radiance HDR 按扫描线读取 RGBE／XYZE。HDR 画面接入现有渲染器。
- 应用支持列表与安装器登记一致，包含 46 个后缀和 32 种资源管理器类型。新格式的编辑结果另存为。安装包附静态库版权声明。锁定的 libavif 端口需先装 JPEG 和 PNG，README 已补齐构建步骤。

## Windows 本机验证与测试包

Windows 11 x64（26300.9974）完整编解码 Release 构建与 26/26 组 CTest 通过。分别交替运行 Phase 10 DLL 和本轮 DLL 各三次，以下是同一 291 MB FITS 样张的解码中位数。此处耗时仅计算解码，磁盘缓存、缩略图缓存和机器性能会影响用户实际等待。

| FITS 场景 | Phase 10 | Phase 11 |
| --- | ---: | ---: |
| 1600 × 900 范围内预览 | 797 ms | 146 ms |
| 384 × 384 范围内缩略图 | 1331 ms | 252 ms |
| 完整分辨率 | 1509 ms | 861 ms |

- 上述三个 FITS 场景的自动拉伸和原亮度画面与旧版逐像素一致。另核对无符号 16 位、缩放值、缺失像素和拜耳样例。
- 用同一星空图像生成的非压缩 291 MB XISF，预览和缩略图分别约 509、517 ms。同图的 242 MB zlib 压缩文件约 1034、979 ms。解码会随分辨率、压缩方式、像素布局和电脑性能变化，较大的压缩文件仍会等待。验证了 zlib 字节重排、LZ4／LZ4HC、Zstandard、交错大端布局，以及 PixInsight 生成的嵌入灰度样张。等价样张的线性缩略图输出一致。[PixInsight 样张来源](https://github.com/wrenby/xisf/blob/main/tests/files/test.xisf)
- 验证 EXR 的条带、瓦片、显示窗口偏移和 ACES 色度样张，Radiance HDR 的 RGBE、XYZE、曝光、方向与旧式行压缩，JPEG 2000 的 JP2、原始码流、16 位灰度、透明与 ICC。核对 HDR 文件的 FP16 高光及普通缩略图回退。四类损坏文件均被拒绝，支持取消，原片受覆盖保护。[OpenEXR 官方样张](https://github.com/AcademySoftwareFoundation/openexr-images)
- 打包目录内的程序在隔离配置下显示 EXR、HDR、JP2、XISF、FITS 和 JPG 图片。测试包为 `.cache/dist/Yaiv-Setup-1.1.0-phase11-test-x64.exe`（72.26 MB），SHA-256 为 `3BE83A662355C825AE0A47E923775A8F4F60F20FAAB7F6EC93D8A7404A444CB6`。
- 本轮 EXR 范围为普通平面 RGB、RGBA 和灰度主图，XISF 范围为常见单文件灰度与 RGB。复杂图层、Deep EXR 和特殊 XISF 数据类型留在当前范围之外。

## 2026-12-09 用户验收

用户安装 Phase 11 测试包（源码 `541ed27`）后确认 OpenEXR、XISF、JPEG 2000 和 Radiance HDR 均能正常打开，FITS 预览明显加快。验收反馈覆盖安装、四种格式的开图和 FITS 预览体感。用户授权推送 GitHub 并发布 `v1.2.0`。

## 2026-12-09 正式发布

- Windows x64 完整编解码 Release 构建及 CTest 26/26 通过。已核对正式包内程序版本 `1.2.0` 对应源码 `9e26ccb`，并从打包目录启动后显示真实 FITS 样张。
- 本地正式安装包为 `.cache/dist/Yaiv-Setup-1.2.0-x64.exe`（75,766,315 字节），SHA-256 为 `e5c9af8ecd280f7e184a0fe268478bcbaa923a4ec690f3ed68f7f1b40b8ec111`。
- 已将源码和 `v1.2.0` 标签推送 GitHub。发布页已确认为最新正式版，安装包及校验文件的 SHA-256 均与本机一致。[GitHub Release](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/tag/v1.2.0)
