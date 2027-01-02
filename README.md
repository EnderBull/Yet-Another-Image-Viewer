<p align="center">
  <img src="src/Yaiv.App/Assets/app-icon-512.png" width="128" height="128" alt="盯帧 应用图标" />
</p>

<h1 align="center">盯帧 · Yet Another Image Viewer</h1>

<p align="center">
  专为 <strong>Windows 11</strong> 打造的极速看图工具，支持超多图片格式与原生 HDR 显示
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
  <a href="#图库与编辑">图库与编辑</a>
  &nbsp;·&nbsp;
  <a href="#支持格式80-个后缀">支持格式</a>
  &nbsp;·&nbsp;
  <a href="#常用快捷键">快捷键</a>
  &nbsp;·&nbsp;
  <a href="#从源码构建">从源码构建</a>
  &nbsp;·&nbsp;
  <a href="CONTRIBUTING.md#贡献者致谢">贡献者致谢</a>
</p>

![盯帧打开南迦巴瓦日照金山照片，右侧显示直方图和拍摄信息，下方显示胶片条](docs/screenshots/viewer.jpg)

---

## 核心特性

- **极速看图。** 后台提前解码相邻照片，减少切图等待。长按方向键可连续逐张浏览连拍照片和延时序列。
- **跨文件夹连续浏览。** 可选同级或递归浏览。在文件夹首尾短按左右方向键就能切换文件夹，长按连播仍只在当前文件夹内进行。
- **Windows 11 原生界面**：基于 WinUI 3 和 Mica 云母效果。支持拖放图片和文件夹，可在设置中切换深浅主题和调整浏览习惯。
- **HDR 与多屏色彩管理**：在 HDR 屏幕上保留高光，在普通屏幕上自动调整亮度，也可以一键对比 HDR 和 SDR 效果。窗口移到另一块屏幕时，盯帧会按该屏的亮度和色彩设置重新显示照片，并识别图片内嵌的 ICC 色彩配置。
- **实况照片。** 支持带增益图的 iPhone HDR HEIC、同名 MOV 配对、带匹配标识的 vivo JPG + MP4，以及部分安卓单文件动态照片。前台看图停留 0.5 秒后默认静音播放一次并恢复原图。在「设置 → 实况照片」可关闭自动播放、分别设置自动和手动静音、选择手动默认模式。
  - 空格或底栏按钮播放、暂停和继续，Shift + 空格恢复原图，M 切换 Live 静音，L 轮换实况、循环和来回播放。右键底栏 Live 还可选择长曝光，选定后仅用于当前照片，点击「将所选模式设为默认」可长期使用。
  - 整张照片可见时，按住左键约 0.3 秒临时播放，松开恢复原图。在「设置 → 鼠标与滚轮」选择「拖出图片（复制）」后，直接拖动或长按播放后拖动均可复制原文件或插入静态图片。放大后优先平移，左键启用「按住临时放大」时不触发长按播放，改用中键放大可保留左键长按播放。
  - 导入双文件照片时请保留同名视频并放在同一目录。移动、重命名、删除、复制或发送静图时，盯帧不会自动处理伴随视频。单文件实况的原图本身包含视频和可能的声音，分享前请注意隐私。
  - 播放依赖 Windows 的媒体解码能力，部分设备需安装 HEVC 视频扩展。首次生成来回播放或长曝光可能需要等待，再次点击可以取消。特效以 SDR 预览，原片不变。支持范围见[实况照片记录](docs/实况照片.md)。
- **压缩包与漫画。** 打开压缩包即可翻页，按文件夹和文件名自然排序，优化了网络共享中的 ZIP 和 CBZ 读取，也可以在图库和底部缩略图栏中快速跳页。原包只读，编辑后的图片可另存。
- **长图与无边框看图。** 一键适应宽度，配合滚轮上下浏览长图。无边框窗口随图片缩放，鼠标移到顶部可显示窗口按钮。窄窗口的常用操作收在「更多操作」里，也可以右键切换模式、打开侧栏或返回缩略图。看图时可直接旋转，不改动原片。
- **触摸板手势。** 双指滑动可平移放大的照片，捏合或张开双指可缩放。
- 单图按 Ctrl+C，同时复制图片和原文件。粘贴到文档或聊天框时，接收程序自行选择格式。若显示为文件附件，可右键选「仅复制图片」。粘贴到文件夹会复制原文件，保留原始格式和元数据。右键也可单独「复制文件」或「复制路径」。
- **复制图片。** 复制时尽量直接使用原 JPG、PNG 或 GIF。需要转码时，不透明静图用 JPG，含透明像素的静图用 PNG，动图提供整段 GIF。只接受位图的程序仍会得到按键时的静态画面。等「已复制」提示出现后即可粘贴，关闭盯帧也能使用。
- **工程文件角标。** 图库和底部缩略图栏用彩色角标区分 PSD、PSB、Ai 和 EPS。系统角标需安装新版并启用关联，资源管理器使用盯帧对应文件类型且开启「在缩略图上显示文件图标」时可见。详见[复制与工程格式角标](docs/复制与工程格式角标.md)。
- **RAW / 超大 PSB / 天文图像专项优化**：
  - 适马 X3F（开发版）在浏览时优先显示与文件标称画幅一致的全尺寸相机成片，信息栏会标明来源。复制图像和编辑时仍请求 RAW 精解，颜色、裁切可能与机内成片不同。
  - 相机 RAW 优先显示机内预览。没有内嵌预览时，先用半分辨率解码显示，停留或放大时可在后台切换到完整解码；
  - Photoshop `PSD / PSB` 直接读取文件中保存的合成图，支持原始像素、PackBits、ZIP 和带预测的 ZIP 压缩。缺少可用合成图时可显示文件内嵌的预览图；
  - 分层 TIFF 显示文件保存的最终合成图，普通多页 TIFF 显示第一张主图；
  - 天文 `FITS`（含压缩 `.fits.fz`）与 `XISF` 支持 Auto-STF 自动拉伸、常见拜耳图案去马赛克和原亮度切换。底栏的像差九宫格可按 1:1 查看原图四角、四边中点和中心，手动进出时有过渡动画，九宫格内可继续切图。
- **直方图与亮度统计。** 信息面板显示亮度最大值、最小值、平均值和标准差。点按方向键切图后在后台计算，连播时暂停。FITS／XISF 统计拉伸前的原始亮度。
- **资源管理器集成。** 将盯帧设为对应格式的默认应用后，资源管理器可按格式显示文件图标。盯帧补充并优化 JPEG、PNG、TIFF、WebP、AVIF、FITS、XISF、部分相机 RAW、OpenEXR、JPEG 2000、Radiance HDR、PSD、PSB、TGA、DDS、PCX、QOI、Netpbm、SVGZ、AI、PDF、EPS、EMF 和 WMF 的缩略图生成。
- **缩略图图库、拷卡与批量重命名**：图库优先加载可见缩略图，退出图库时释放内存中的缩略图。网格保留照片比例，支持按格式分组和合并同名 RAW＋JPG。拷卡中断后，可在当前会话查看结果并重试未完成的文件。SD 卡与 U 盘的缩略图仅缓存在内存中。
- **轻巧二级编辑与原片安全保护**：支持裁剪（含横竖构图一键翻转）、旋转/翻转/拉直、画笔/箭头/形状/文字（描边与底色精细调节）/马赛克/模糊、亮度/对比度/饱和度调整、批量调整图像大小与全链路 HDR 保存；RAW、PSD/PSB、FITS、多页/高位深 TIFF 等专业原片严格受保护，绝不静默覆盖。
- **多窗口 / 单窗口自由切换**：默认记住窗口大小、位置和最大化状态，可选择独立多窗口或单窗口复用，安装时注册图片后缀至右键「打开方式」与 Windows「默认应用」候选。

---

## 图库与编辑

### 缩略图图库

![盯帧图库，左侧为目录树，右侧显示 JPG、RAW、FITS 和 TIFF 缩略图，两张照片已选中](docs/screenshots/gallery.jpg)

### 我的画廊（开发版）

在欢迎页点击「我的画廊」，也可从缩略图库工具栏或单图右键菜单进入。拖入照片或文件夹即可收藏原始路径，文件夹会包含子目录中支持的照片。拖到已有行可追加，拖到空白处可新建一行。双击看图后按方向键依次浏览，按 Backspace 返回。Delete 仅从画廊移除，保留原文件。移动原文件后需要重新添加。

默认直接启动仍显示欢迎页。在「设置 → 常规与窗口 → 直接启动时显示」可改为「我的画廊」。从资源管理器打开照片始终按原文件夹浏览。

### 轻量编辑

![盯帧编辑一张 Sony ARW 照片，画面显示 16:9 裁剪网格和右侧调色、批注工具](docs/screenshots/editor.jpg)

---

## 支持格式（80 个后缀）

盯帧支持 80 个图片后缀，另可打开以下压缩包和漫画文件。

- 漫画包支持 `.cbz`、`.cbr`、`.cb7` 和 `.cbt`。安装时可登记为「打开方式」候选。
- 通用压缩包支持 `.zip`、`.rar`、`.7z`、`.tar`、`.tar.gz` 和 `.tgz`，不接管系统关联。按需读取图片，会使用临时磁盘空间。暂不支持分卷或嵌套包，部分加密包可能无法读取。

| 类别 | 支持扩展名 |
| :--- | :--- |
| **常规与高动态范围图像（18 个后缀）** | `.jpg` `.jpeg` `.jpe` `.jfif` `.jif` `.jfi` `.png` `.apng` `.webp` `.bmp` `.dib` `.gif` `.tif` `.tiff` `.ico` `.jxr` `.wdp` `.hdp`（含 Ultra HDR / Gainmap JPEG） |
| **OpenEXR 与 Radiance HDR（2 个后缀）** | `.exr` `.hdr` |
| **JPEG 2000（4 个后缀）** | `.jp2` `.j2k` `.j2c` `.jpc` |
| **相机 RAW（24 个后缀）** | `.dng` `.arw` `.nef` `.cr2` `.cr3` `.orf` `.rw2` `.rwl`（徕卡） `.raf` `.pef` `.srw` `.3fr` `.iiq` `.nrw` `.fff` `.gpr` `.crw` `.srf` `.sr2` `.mrw` `.x3f` `.dcr` `.kdc` `.erf` |
| **矢量图与文档（7 个后缀）** | `.svg` `.svgz` `.ai` `.pdf` `.eps` `.emf` `.wmf` |
| **现代编码（5 个后缀）** | `.jxl` `.avif` `.heic` `.heif` `.hif` |
| **天文与设计原稿（10 个后缀）** | `.fit` `.fits` `.fts` `.fz`（含 `.fits.fz`） `.fit.gz` `.fits.gz` `.fts.gz` `.xisf` `.psd` `.psb` |
| **纹理与通用图像（10 个后缀）** | `.tga` `.targa` `.dds` `.pbm` `.pgm` `.ppm` `.pnm` `.qoi` `.cur` `.pcx` |

AI 与 PDF 支持只读浏览。AI 会优先读取 PDF 兼容画面，其次尝试旧版 PostScript 绘图，再尝试内嵌 JPEG 预览。部分私有格式或缺少有效预览的文件无法显示。新增五种格式单图文件最大 256 MiB，资源管理器缩略图最大 128 MiB。

压缩 FITS 可从盯帧中打开或直接拖入，支持自动拉伸和九宫格。安装器提供 77 个图片单后缀的默认应用候选，保留普通 `.gz` 压缩包的打开方式。多面 DDS 可在底栏按缩略图选面或展开六面，也能切换纹理数组和体积切片。六面展开时每面最长 2048 像素，查看细节可单独选面。图库缩略图显示主面。Netpbm 支持 P1 至 P6，CUR 支持静态光标。相机 RAW 的预览质量和完整解码能力取决于具体机型和文件变体，GPR 已验证单块 VC-5 编码的样片。

OpenEXR 显示可识别的平面 RGB、RGBA 或灰度主画面。Radiance HDR 支持 RGBE 和 XYZE。XISF 支持单文件中的灰度与 RGB 图像，兼容 zlib、LZ4／LZ4HC 和 Zstandard 压缩。编辑这四种格式时可另存为。

GIF、WebP、APNG 和动画 AVIF 支持自动播放、暂停和逐帧查看。APNG／AVIF 边解码边播放，自动调整预读帧缓存。HDR 序列在 HDR 屏幕上保留高光，在普通屏幕上自动调整亮度。

---

## 下载与安装

前往 [**GitHub Releases**](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/latest) 下载并运行 `Yaiv-Setup-1.8.2-x64.exe`。也可以下载同名 ZIP，解压后运行其中的安装程序。

- 支持 **Windows 11 x64**，建议使用仍受微软支持的系统版本。安装器的最低系统版本为 Build 22000。 [微软的 .NET 系统支持列表](https://learn.microsoft.com/dotnet/core/install/windows#supported-versions)
- 安装包包含 Windows App SDK 和**微软官方签名的 `.NET 10` x64 运行时**。安装程序会检查运行时的关键文件，已满足要求时跳过安装。
- 安装时可选择单用户或所有用户，并注册图片文件关联候选。已有 .NET 10 x64 运行时的电脑可以免管理员进行单用户安装；首次安装运行时需要管理员授权。

安装向导支持选择安装目录。升级默认沿用原目录，也可选择新的空目录。

在「设置 → 关于与更新」中可检测缩略图登记并查看修复步骤。个人版默认只注册当前账户的缩略图组件。若资源管理器仍无法显示缩略图，可按检测提示重新运行安装包，主动勾选系统级修复（需要管理员权限）。

可在「设置 → 关于与更新」手动检查更新、查看最近成功检查时间、忽略某一版的自动提醒或关闭自动检查。启动约 15 秒后在后台查询 GitHub 最新正式版，成功后 24 小时内复用结果，断网后自动重试。手动检查发现新版后，直接点击「下载新版本」即可开始下载，支持取消和重试。盯帧会核对文件大小、SHA-256 和更新签名，验证通过后由你确认是否启动安装向导。

### [1.8.2 更新说明](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/tag/v1.8.2)

- 加快 Ctrl+C 复制静图和动图。文档和聊天软件可读取图片，资源管理器可粘贴原文件。动图可粘贴为整段 GIF，具体取决于接收软件支持的格式。
- 图库、底部缩略图栏和资源管理器新增 PSD、PSB、Ai、EPS 工程文件角标，方便区分源文件和导出的图片。
- 加快相机 RAW 完整解码和复制，优化大像素富士 RAF、JPEG XL DNG 和尼康 NEF 切图时的响应。

### [1.8.1 更新说明](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/tag/v1.8.1)

- 安装或升级时可选择安装目录。升级默认沿用原位置，也可以改到其他本地目录。更换目录前请关闭盯帧，选择独立的空文件夹并保留图片关联和缩略图选项。
- 从个人版改为全用户安装时，先验证新程序和文件关联，再清理旧版。遇到文件占用可关闭相关程序后重试，保留原有设置和用户文件。
- 修复关闭 UAC 时部分 TIFF 等图片在资源管理器中只显示图标的问题。新增「设置 → 关于与更新 → 检测与修复缩略图」。
- 已有 .NET 10 x64 运行库时，默认个人版安装、升级和日常看图无需额外管理员授权。全用户安装、补装运行库或主动修复系统级组件可能需要管理员权限。

### [1.8.0 更新说明](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/tag/v1.8.0)

- 中键可选「按住临时放大」，左键仍可用于拖出图片或长按播放实况照片。
- 设置窗口采用紧凑布局，按 Ctrl+F 搜索设置或快捷键，点星标加入「我的常用」。保存前可以查看和撤销修改。「配置与历史」支持保存方案、导入导出和查看最近修改。
- 新增实况照片（Live Photo）。可自动播放一次、长按预览，或手动选择实况、循环、来回播放和长曝光。支持 iPhone 同名 MOV、部分安卓单文件实况和带相同实况标识的 vivo JPG + MP4。
- 优化首次播放、倒放和循环衔接，保留原片的时间间隔，支持取消特效生成。视频解码依赖 Windows，部分 HEVC 片段需要系统扩展。
- 支持部分 iPhone HDR HEIC 的亮度增益图，改进高光显示和合成速度。感谢 [@ZacharyHu0](https://github.com/ZacharyHu0) 的 [贡献](https://github.com/EnderBull/Yet-Another-Image-Viewer/pull/18)。

### [1.7.4 更新说明](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/tag/v1.7.4)

- 支持 JPEG XL 压缩的 DNG，改善大量此类文件的缩略图加载、连续浏览和高像素拜耳原片的全分辨率解码。
- 单图看图时按 Ctrl+C，向资源管理器粘贴原文件，向支持的文档和聊天框粘贴图片。接收方优先选择附件时，可用右键菜单的「仅复制图片」。
- 随应用提供微软 OpenMP 运行库，修复部分新系统无法加载解码器的问题。

### [1.7.3 更新说明](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/tag/v1.7.3)

- 左键可选「按住临时放大」，移动查看细节，松开恢复。原左键单击「适应窗口 / 原大」用户升级后自动切换到此模式。
- 新增「拖出图片（复制）」，可把整图拖到文件夹或支持图片的文档。图片放大后仍可拖动平移。
- 右下角新增缩略导航图，白框标出当前视野，可关闭或连续调节不透明度。
- 改进 Windows 原生打印预览，处理管理员启动时无法打开预览的问题，并防止重复提交打印任务。

### [1.7.2 更新说明](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/tag/v1.7.2)

- 加快双击图片后的首次显示，尤其是直接进入全屏时。切回普通窗口时恢复标题栏和原来的窗口位置。
- 改善连续浏览 JPG 时的预读，减少快速翻图中途等待。保持原有的画质、色彩和显示顺序。
- 浏览大量照片后返回图库，闲置时根据图片占用释放更多预读内存。重新看图时恢复原来的预读预算。

### [1.7.1 更新说明](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/tag/v1.7.1)

- 改善启动全屏、切换窗口和返回缩略图库时的闪烁、短暂裁切及任务栏遮挡。最大化图库返回时保持最大化。
- 在「设置 → 快捷键与鼠标」中将「左键单击图片」设为「适应窗口 / 原大」，即可在点击处放大至 100%，按住拖动查看细节，再单击恢复。默认保留原有双击操作，单击无动作。
- 提前准备首张图片的显示。返回图库停留 10 秒后，按需释放较远图片的预读缓存，再次看图时恢复原预算。
- 「设置 → 浏览与操控 → 网络文件删除」新增 NAS / SMB 直接删除，默认关闭。开启后默认仍确认，可单独允许单图 Delete 免确认。图库和右键始终确认。**直接删除不经过 Windows 回收站，无法用 Ctrl+Z 撤回，文件可能永久丢失。**

### [1.7.0 更新说明](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/tag/v1.7.0)

- 全屏侧栏可直接切换当前文件夹的图片。在「设置 → 常规与窗口」中，可分别开启左缘呼出目录和左上角的图片信息，并选择要显示的字段。
- 全屏新增最小化和关闭。全屏与无边框下，浮动栏避让侧栏和底部缩略图，窄窗口提供更多菜单。默认一次 Esc 回图库，F11 可从全屏回到原来的无边框窗口。
- 取消图库与单图之间的过渡动画，改善切换时的闪烁和画面跳动。主键和备用键支持小键盘数字、运算键以及 Ctrl、Shift 组合。

### [1.6.1 更新说明](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/tag/v1.6.1)

- 优化 4K HDR APNG 和 AVIF 动图播放，减少开播、循环衔接以及多个窗口同时播放时的卡顿。保持原始画质和播放顺序。
- 让解码、颜色转换和显卡上传并行工作。对符合条件的 AVIF 短动图，保留原始亮度和色度数据，减少完整画面的重复缓存。
- 根据可用内存自动调整动图缓存。内存充足时可临时多备几帧，暂停播放或内存紧张时释放扩展缓存。

### [1.6.0 更新说明](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/tag/v1.6.0)

- 快速连续点按方向键浏览 JPG 时，提前准备前方图片，减少中间画面跳过。长按连播仍按顺序逐张显示。
- 资源管理器新增 OpenEXR、JPEG 2000 和 Radiance HDR 缩略图，支持 `.exr`、`.jp2`、`.j2k`、`.j2c`、`.jpc`、`.hdr`。
- 加快 GoPro GPR 小缩略图生成。XISF 优先读取合适的内嵌预览，没有预览的大型单块 zlib 压缩图像可在条件允许时并行解压。

### [1.5.4 更新说明](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/tag/v1.5.4)

- 在「设置 → 浏览与缩放」中开启跨文件夹连续浏览，默认关闭。同级模式按文件夹名称自然排序，递归模式还会深入子文件夹。
- 到末张短按右方向键，进入下一个文件夹。到首张短按左方向键，回到上一个文件夹的末张。长按连播到边界时停止，松开不会跳转。
- 自动跳过空文件夹和没有可查看图片的文件夹。切换后显示文件夹名称，序号和底部缩略图同步更新。压缩包内浏览保持独立。

### [1.5.3 更新说明](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/tag/v1.5.3)

- 修复旋转图片后，上一张、下一张、目录和详细信息按钮的图标与圆形背景错位的问题。
- 修复旋转后目录树、详细信息面板和底部缩略图栏的磨砂背景错位。
- 取消四个悬浮按钮的文字提示，避免遮挡窗口关闭按钮。顶栏和底栏的提示仍然保留。

### [1.5.2 更新说明](https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/tag/v1.5.2)

- 修复部分 SVG、SVGZ 文件中的文字消失、图案遮挡和蒙版等效果显示异常。
- 新增 AI、PDF、EPS、EMF 和 WMF 看图与缩略图支持。多页 PDF 和兼容的 AI 多画板可在底栏切换，放大时重新绘制细节。
- AI 优先读取 PDF 兼容画面，也支持部分旧版文件。只有内嵌预览时会标明「低分辨率预览」，没有可用画面时提示不支持。无需安装 Illustrator。

---

## 常用快捷键

下表列出默认操作。在设置的「键盘快捷键」中修改快捷键和 Esc 行为，在「鼠标与滚轮」中修改鼠标操作。

**按住临时放大**。在「设置 → 鼠标与滚轮」把「左键操作」或「中键」设为「按住临时放大」。两个按键可以同时启用，共用下方「按住临时放大」里的倍率和隐藏指针设置。图片完整显示时，按住所选按键查看指针处的细节，向右移动查看右侧，松开或按 Esc 恢复。可选当前画面的 2、3、4、6、8 倍或原始尺寸。使用原始尺寸时，已达 100% 的图片不会缩小。图片超出窗口时，左键仍可拖动平移。

1.7.3 将原有左键单击「适应窗口 / 原大」改为按住临时放大，其他绑定不变。仅左键启用临时放大时会暂停左键双击，改回「无操作」即可重新使用原来的双击设置。

**拖出图片**。在「设置 → 鼠标与滚轮」中，将「左键操作」设为「拖出图片（复制）」。整张图片可见时，从图片上按住左键拖到资源管理器或盯帧目录树中的文件夹可复制原文件。拖到支持图片的文档，接收程序可以读取原文件或图片内容。图片内容包含当前旋转方向，动图取拖动时的一帧。具体插入方式由接收程序决定。

需要平移时，拖动仍移动图片。无边框下可按住 Alt 拖动窗口。左键双击保留原设置。压缩包内图片请先另存为，超大图仅提供原文件。

**缩略导航图**。放大到窗口只能显示部分图片时，右下角会显示全图，白框标出当前可见范围。移动视野时白框同步跟随，整张图能放下时导航图自动隐藏。动图使用一帧作参考。

在「设置 → 浏览与缩放」中，拖动「缩略导航图不透明度」可在 10% 到 100% 之间连续调节，默认为 100%。放大图片后调整可实时预览，点「取消」恢复调整前的效果。取消勾选「放大时显示缩略导航图」可完全隐藏，再开启时保留上次的不透明度。

| 场景 | 快捷键 | 功能 |
| :--- | :--- | :--- |
| **看图与浏览** | `←` / `→` | 上一张 / 下一张（短按可跨文件夹，长按只在当前文件夹内连播） |
| | 滚轮 / 双击 | 默认以指针为中心缩放 / 适应窗口与 `1:1` 切换 |
| | `W` / `Ctrl+滚轮` | 适应宽度 / 缩放图片 |
| | `R` / `Shift+R` | 顺时针 / 逆时针旋转 90° |
| | `F10` / `F11` / `Ctrl+W` | 切换无边框 / 切换全屏 / 关闭窗口 |
| | 触摸板双指滑动 / 捏合与张开 | 平移放大的图片 / 以光标位置为中心缩放 |
| | `Space` / `,` / `.` | 动图播放暂停 / 上一帧 / 下一帧 |
| | `Ctrl+B` / `I` / `Ctrl+,` | 展开或收起目录树 / 信息与直方图抽屉 / 设置窗口 |
| | `Ctrl+O` / `Ctrl+S` | 打开图片或压缩包 / 另存为 |
| | Shift + L | 锁定或解除翻图区域，按画面相对位置对比不同尺寸的照片。右键底栏锁形按钮可切换锁定方式 |
| | 底栏锁形按钮 | 切图时保持倍率和观察位置，再点一次解除锁定 |
| | `Ctrl+C` / 右键「复制图片和原文件」 | 同时提供完整图片和原文件。图片按当前旋转方向，HDR 转 SDR。动图提供整段 GIF 和当前帧位图。压缩包内仅复制图片 |
| | `Ctrl+P` / 右键「打印…」 | 单图查看时打开 Windows 打印预览 |
| | `E` | 进入编辑面板 |
| **编辑** | `Esc` | 逐步取消标注选中、退出当前工具或关闭编辑面板 |
| **文件管理与图库** | `Esc` / `Backspace` | 从单图返回图库。默认全屏和无边框按一次 Esc 直接返回，普通窗口有侧栏时 Esc 先收起侧栏。只退全屏按 F11，从无边框进入全屏时会回到无边框窗口 |
| | `F2` / `Delete` | 批量重命名 / 移入回收站（单图默认连按两次可跳过确认，也可开启单按回收） |
| | `Ctrl+C` / `Ctrl+X` / `Ctrl+V` | 图库复制、剪切、粘贴图片文件，`Esc` 取消剪切 |
| | `Ctrl+Z` | 撤回本窗口的回收站删除、复制和移动，保留最近 20 批，手动覆盖和网络直接删除无法撤回 |
| | `Ctrl+Shift+C` | 复制当前图片完整路径 |
| | `Ctrl+滚轮` | 缩略图图库下缩放网格卡片尺寸 |

---

## 从源码构建

### 环境要求
- Windows 11 (x64)
- Visual Studio 2022 Build Tools（MSVC 19.44+、CMake、Ninja、Windows 11 SDK `10.0.26100.0`）
- .NET 10 SDK (`10.0.200+`)
- Rust stable（x64 MSVC，含 Cargo，完整构建使用 [resvg](https://github.com/linebender/resvg) 绘制 SVG 复杂效果，使用 [stet](https://docs.rs/stet/0.13.0/stet/) 绘制 EPS 和旧版 AI，版本由 Cargo.lock 锁定）
- Inno Setup 6（仅构建安装包时需要）

### 首次准备完整编解码依赖

在 Windows 构建命令中加上 `-WithDngReader` 可从固定版本的源码构建 [JPEG XL DNG 读取组件](docs/JXL-DNG.md)。首次构建需要 Python 3.10+ 和网络访问。单独的 JPEG XL 图片仍使用项目原有的 libjxl 解码器。

在仓库根目录执行。依赖版本由 `vcpkg.json` 固定，安装目录供 Windows 构建脚本使用。请保留仓库的 `vcpkg-configuration.json` 和 `ports/libraw`，以启用 X3F。Windows 构建还使用 DirectXTex、zlib 和 [GoPro 的 VC-5 解码器](https://github.com/gopro/gpr/tree/446c736a38fb14f51343605c0780d347dc602f89)。首次配置会下载并校验固定版本的 GoPro 源码。

```powershell
New-Item -ItemType Directory -Path .cache -Force | Out-Null
git clone https://github.com/microsoft/vcpkg.git .cache/vcpkg
git -C .cache/vcpkg checkout 0e54c56a29db185d784a3afeb864b8ca822c1866
& .\.cache\vcpkg\bootstrap-vcpkg.bat -disableMetrics
# 锁定版本的 libavif 需要预先安装 JPEG 和 PNG。
& .\.cache\vcpkg\vcpkg.exe install --classic 'libjpeg-turbo[turbojpeg]' libpng --triplet x64-windows-static "--x-install-root=$PWD\.cache\vcpkg-installed"
& .\.cache\vcpkg\vcpkg.exe install --triplet x64-windows-static "--x-install-root=$PWD\.cache\vcpkg-installed"
```

### 一键编译与打包
```powershell
# 全量编译 C++20 原生引擎和矢量绘制组件、运行 CTest 单元测试并构建 WinUI 3 Release 应用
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

## 贡献者致谢

感谢以下贡献者帮助改进盯帧！[查看详细贡献与参与方式](CONTRIBUTING.md#贡献者致谢)

- [@MenYa-sky](https://github.com/MenYa-sky) 修复了 Windows 11 打印预览闪退（[PR #13](https://github.com/EnderBull/Yet-Another-Image-Viewer/pull/13)），并改进了资源管理器缩略图注册与安装迁移（[PR #19](https://github.com/EnderBull/Yet-Another-Image-Viewer/pull/19)）。
- [@y-g-jiang](https://github.com/y-g-jiang) 让盯帧能够完整解码使用 JPEG XL 压缩的 DNG，并新增「复制文件」右键菜单项（[PR #17](https://github.com/EnderBull/Yet-Another-Image-Viewer/pull/17)）。还为适马 X3F 提供快速预览和色彩校准，实现了翻图区域锁定与「我的画廊」（[PR #20](https://github.com/EnderBull/Yet-Another-Image-Viewer/pull/20)）。
- [@ZacharyHu0](https://github.com/ZacharyHu0) 实现了 iPhone HDR HEIC 增益图解析与合成，以及实况照片播放和长曝光等功能（[PR #18](https://github.com/EnderBull/Yet-Another-Image-Viewer/pull/18)）。
- [@ciscotr](https://github.com/ciscotr) 持续跟进[全屏与图库切换时的闪烁问题](https://github.com/EnderBull/Yet-Another-Image-Viewer/issues/9)，并提出了[跨文件夹连续浏览](https://github.com/EnderBull/Yet-Another-Image-Viewer/issues/5)和[按住鼠标临时放大](https://github.com/EnderBull/Yet-Another-Image-Viewer/issues/15)等建议。

## 开源协议

本项目采用 [GNU General Public License v3.0 (GPL-3.0)](LICENSE) 开源协议。
