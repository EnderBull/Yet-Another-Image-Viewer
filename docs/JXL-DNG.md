# JPEG XL 压缩的 DNG 与单图文件复制

## 目标和验收

- 无预览 DNG 能显示半分辨率预览和全图。带小图的 DNG 在后台精解后能显示原尺寸像素。测试全图时检查高位深标记、像素尺寸和文件身份，排除内嵌缩略图回退。
- 单图右键的「复制图片」复制像素，「复制文件」提供资源管理器可粘贴的原文件，「复制路径」提供路径文本。Ctrl+C 保持复制图片。切图、源文件变化或剪贴板在准备期间更新时，放弃旧操作。虚拟书页不提供原文件复制。

## 解码流程

项目默认的 LibRaw 0.22.3 对压缩代码 52546 使用占位解包器。其 [DNG SDK 集成说明](https://github.com/LibRaw/LibRaw/blob/0.22.3/README.DNGSDK.txt) 要求启用 Adobe DNG SDK 并提供运行时宿主。

先保留原来的预览和 LibRaw 路径。DNG 解包失败后，用同一份内存数据调用与 Yaiv.Native.dll 同目录的可选 Yaiv.Dng.dll。请求取消或内存不足时跳过重试。组件构建独立的 LibRaw，使用 dng_host 并检查 SDK 处理标记。单线程版本的 SDK 通过互斥锁串行使用。组件只返回线性 RGB16 和尺寸，并负责释放自己分配的内存。颜色、色调匹配、缩放和原文件身份由现有流程处理。

未提供组件时，项目仍可按原方法编译和使用原有回退路径。此时不能保证 JPEG XL 压缩的 DNG 能完整解码。此改动不涉及资源管理器的独立缩略图提供程序。

## 可选组件的构建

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
