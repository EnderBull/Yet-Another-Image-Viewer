# JPEG XL 压缩的 DNG 与单图文件复制

## 目标和验收

- 无预览 DNG 能显示半分辨率预览和全图。带小图的 DNG 在后台精解后能显示原尺寸像素。测试全图时检查高位深标记、像素尺寸和文件身份，排除内嵌缩略图回退。
- 单图右键的「复制图片」复制像素，「复制文件」提供资源管理器可粘贴的原文件，「复制路径」提供路径文本。Ctrl+C 保持复制图片。切图、源文件变化或剪贴板在准备期间更新时，放弃旧操作。虚拟书页不提供原文件复制。

## 解码流程

项目默认的 LibRaw 0.22.3 对压缩代码 52546 使用占位解包器。其 [DNG SDK 集成说明](https://github.com/LibRaw/LibRaw/blob/0.22.3/README.DNGSDK.txt) 要求启用 Adobe DNG SDK 并提供运行时宿主。

先保留原来的预览和 LibRaw 路径。DNG 解包失败后，用同一份内存数据调用与 Yaiv.Native.dll 同目录的可选 Yaiv.Dng.dll。请求取消或内存不足时跳过重试。组件构建独立的 LibRaw，使用 dng_host 并检查 SDK 处理标记。单线程版本的 SDK 通过可取消等待的互斥锁串行使用。组件只返回线性 RGB16 和尺寸，并负责释放自己分配的内存。颜色、色调匹配、缩放和原文件身份由现有流程处理。

未提供组件时，项目仍可按原方法编译和使用原有回退路径。此时不能保证 JPEG XL 压缩的 DNG 能完整解码。此改动不涉及资源管理器的独立缩略图提供程序。

## Windows 常规构建

先按 README 准备 vcpkg 静态依赖和 Visual Studio x64 工具。另需 Python 3.10+、curl 和 tar。下面的命令只构建和运行测试。

~~~powershell
pwsh -NoProfile -File scripts/build-windows.ps1 -Configuration Release -RequireReleaseCodecs -WithDngReader
~~~

- 构建脚本校验 Adobe DNG SDK 1.7.1 与 LibRaw 0.22.3 源码归档的 SHA-256，优先复用本项目缓存。下载和中间文件位于 `.cache/dng-reader/`。MSVC 路径复用已安装的 libjxl、JPEG、zlib 等静态依赖，独立编译 LibRaw 和只读 SDK，不修改下载的源码。仅在构建目录适配新版 libjxl 的颜色接口，并跳过不需要的 XMP 读写模块。作者原有 MinGW 脚本仍可使用。
- 组件只从原生库同一目录加载。普通开发构建不带参数仍可使用原解码流程。切换配置时会重置 CMake 选项和本次原生目录的组件校验标记，未启用的构建不会加载残留 DLL。正式打包脚本要求启用组件并校验对应原生库和 DLL 的散列。运行离线打包前应先在有网络时准备源码缓存。
- [Adobe 许可说明](https://www.adobe.com/support/downloads/dng/dng_sdk_eula_mac.html)涉及授权和版权声明保留。保留 SDK 版权头，组件说明见 `scripts/dng/NOTICE.txt`。仅在本地从源码构建，不向仓库提交 SDK、SDK 示例或组件二进制。正式分发前仍需核对所用版本的实际许可、第三方声明及源码交付材料，本轮没有制作安装包。

### 原作者提供的可选构建

需要 Python 3.10 或更高版本、MinGW-w64 x64、LibRaw 0.22.3 源码、Adobe DNG SDK 1.7.1 源码和使用同一套 MinGW 工具链预编译的静态库。SDK 需使用 qDNGThreadSafe=0、qDNGUseLibJPEG=1、qDNGUseLibJXL=1 和 qDNGUseXMP=1。SDK 静态库应包含 Adobe 随附的 libjpeg 或在参数中另行提供。脚本在输出目录内复制并调整 LibRaw 的线程配置，不会修改原始检出目录。

下面的示例假设源码和静态库放在项目的 .cache 下。按实际位置调整名称，静态库之间的依赖通过链接组解析。需要其他头文件时可重复使用 -I。

~~~powershell
$libs = @(
    'libdng-jxl.a', 'libjxl.a', 'libjxl_cms.a', 'libjxl_threads.a', 'libhwy.a',
    'libbrotlienc.a', 'libbrotlidec.a', 'libbrotlicommon.a',
    'libxmpcore.a', 'libxmpfiles.a', 'libexpat.a', 'libz.a'
) | ForEach-Object { Join-Path '.cache/sdk-libs' $_ }
python scripts/build-dng-reader.py --libraw .cache/LibRaw --sdk .cache/dng_sdk_1_7_1 --out .cache/dng --lib @libs
pwsh scripts/build-windows.ps1 -Configuration Release -DngReaderDll .cache/dng/Yaiv.Dng.dll
~~~

也可以在原生 CMake 配置中设置 YAIV_DNG_READER_DLL 指向组件的绝对路径。应用构建和发布会复制原生输出目录中的组件。切换回无组件构建时使用新的构建和发布目录，避免旧 DLL 残留。仓库不附带 SDK、照片或编译好的组件。分发前应核对所用依赖的许可与声明。

## 测试

运行以下命令时传入自己的样片，可在 DLL 参数后连续指定多个文件。

~~~powershell
python scripts/test_jxl_dng.py .cache/windows-build/Release/bin/Yaiv.Native.dll sample.dng
~~~

在单图界面右击图片，检查三个复制命令。可分别向图像编辑器、文件夹和文本框粘贴。图库多选的复制和剪切应保留原行为。

## 开发记录

2026-12-30 在 Windows x64 构建独立 DNG 组件、原生库和 WinUI 应用。原生 CTest 29 项通过。无预览的 JCam 样片可精解到 4096×3072，带 256×171 预览的松下 S5II 样片可精解到 6008×4008。检查文件剪贴板格式时使用内存替身和 Windows DragQueryFileW，未做跨应用粘贴测试。

## 2026-12-30 · 上游集成验收

- 主线 f14eb43，保留作者提交 814c18c。用户授权方案 A，在独立工作树处理总档冲突、构建和验证，通过后合并并更新快捷方式。不打包，Phase 27 暂缓。
- 验收覆盖从源代码构建、依赖许可和组件校验，启用与禁用切换，JXL DNG 带预览及无预览、原尺寸和颜色对照、批量缩略图、并发取消、内存及普通格式性能对比。单图复制验证原文件、路径、图片及图库行为。Ctrl+C 混合格式仅评估。

### 集成实现与本机结果

作者的 814c18c 及其 MinGW 构建脚本保留。唯一合并冲突在项目总档，保留主线 1.7.3 的发布状态。Windows 11 x64，VS 2022，.NET 10，测试产物及证据在主工作区 `.cache/pr17/`。

- 增加独立 MSVC 组件构建、输入归档及输出散列检查、禁用开关保护和 Adobe 雪景的尺寸与颜色回归。原生 CTest 29/29。无组件时普通 DNG 仍可精解，缺少预览的 JPEG XL DNG 在本机无法打开，符合回退预期。组件启用后同文件正常，截断文件两种情况下均拒绝。无组件测试使用独立目录，未反复切换同一构建树。未运行安装器。
- 发现 Adobe 01 雪景在原始方案下精解明显偏粉。三通道线性 RAW 按需应用 OpcodeList2 的分通道还原后再做白平衡，拜耳阵列保留原流程，避免改变传感器有效尺寸。复用内嵌 TIFF 预览拟合影调。Adobe 官方 01、02、03 的完整输出分别为 9504 × 6336、4667 × 7000、9600 × 6376。精解保留真实细节和高位深。机内预览可能带有不同的裁切和曝光，不能据此要求精解与预览逐像素一致。见 `orig.log`、`tone.log`、`final.jpg` 和 `approved-formats.log`。
- 有预览时优先显示，缩略图缓存命中优先，临时小图不落盘。图库优先填新卡片，随后后台精解。96 个文件为三个官方样片各复制 32 份。四线程读取全部临时图约 32～63 ms，仅为原生接口时间。360 像素缩略图精解后再读缓存，三种类型均返回精解尺寸。真实窗口实测打开、精解、Esc 返回、跳到末尾、再打开第 96 张通过。窗口进程私有内存采样最高约 1602 MiB，非连续峰值。见 `gallery-final.log`、`approved-verify.log`。
- 无预览组使用同一份 2048 × 1536 测试拜耳数据生成四种无损 JPEG XL 文件，覆盖不同分块及容器。解码后的 BGRA8 和 RGBA16F 整帧散列分别与未压缩参考一致。受限并发只用于线程安全构建的小型整数拜耳预览（至多 1200 万像素、文件不超过 32 MiB、最多三路），完整解码和大图保留独立串行限制。非线程安全组件仍全程串行。取消等待每隔几毫秒检查一次。相同 96 个文件、6 个请求线程、关闭磁盘缩略图缓存，生成 360 像素图从 9.982 秒到 4.158 秒，每张像素校验值相同。最终组件复跑为 3.596 秒。真实无预览窗口从首张返回图库并跳到第 96 张，私有内存采样 301～398 MiB。见 `serial.log`、`parallel.log`、`approved-stress.log`。该倍率不外推到大图或独立实拍照片。
- 以 1.7.3 正式版对照，16 份普通样本的预览和完整解码共 32 项尺寸、格式、标记及像素散列一致。包括 DNG、NEF、ARW、RW2、JPG、PNG、JP2、EXR、HDR、AVIF、APNG、FITS 和 XISF。动图这里比较首帧。JPG 实际采集均按顺序显示 1～103，最后 90 次输入 2969.4 → 2970.0 ms。普通首图 684、658 → 650、682 ms，全屏 538、540 → 565、557 ms，新版全屏这两次略慢，样本不足以认定稳定回退。补测四轮后，合计六次全屏首图中位数 604.5 → 561 ms，未见稳定回退。所有启动测试的立即翻页响应 13～30 ms。见 `*-matrix.log`、`order-*.log`、`speed.log`、`extra.log`。
- 键鼠及按住放大、压缩包、跨目录、更新识别、文件保护、双屏、全屏、无边框、欢迎页、异常图和两次打印取消回归通过。Windows 沙盒禁用网络和共享剪贴板，用候选程序集的 FileClipboard 验证复制、图库多选剪切标记、拒绝覆盖已变化的剪贴板及跨进程读取。通过 Windows Shell 的 paste 命令粘贴并核对原件和副本哈希。见 `private/out/`。右键菜单实体点击沿用作者验证，未接管用户鼠标。
- 未取得作者使用的 JCam 和松下 S5II 原始样片，建议补测实拍色彩、不同裁切和大规模无预览高像素连翻。完整精解仍有秒级成本。Ctrl+C 保持原行为，多格式组合粘贴只做评估，未改动。Phase 27 暂缓。

### 试用交接

- 2026-12-30，作者原始提交 814c18c，双亲合并提交 70cdc8e，集成修正 3d528a3。`main` 已同步至 GitHub，[PR #17](https://github.com/EnderBull/Yet-Another-Image-Viewer/pull/17) 已确认合并，主线保留原作者提交。工作区「启动 盯帧」已备份并指向 `.cache/pr17/trial/Yaiv.exe`，版本 1.7.4-test.1+3d528a3。最终目录复核原生库和 XBF、官方雪景颜色、96 张图库首末跳转通过。证据见 `trialcheck.log`、`verified-trial.json` 和 `shortcut.json`。试用编号仅供本地识别，未定下次正式版本号。未制安装包、未发版。Phase 27 继续暂缓。
