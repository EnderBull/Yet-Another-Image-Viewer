# X3F、翻图区域和启动画廊

## X3F

盯帧优先显示机内预览，并用 LibRaw 读取完整原片。支持经典 X3F、Merrill 和 Quattro；带 RGB 缩略图的旧版 X3F 可直接生成预览。完整解码使用位缓冲和 Huffman 前缀表，避免额外读取一份原片。

dp2 Quattro 可选用本机安装的 SIGMA Photo Pro 6.10 进行完整显影。此路径使用 SPP 导出的 16 位 sRGB TIFF，文件未配置或显影失败时使用 LibRaw。预览仍使用相机嵌图。此模式需要 Windows、英语界面的 SIGMA Photo Pro 6.10、Python 3 和该 Python 环境中的 `pywin32`。

在盯帧程序目录创建 `Yaiv.SppDp2Quattro.ini`，将下面的路径替换成实际位置。缓存目录必须可写。

```ini
[renderer]
python=C:\Path\To\Python\python.exe
sigma=C:\Path\To\SIGMA Photo Pro 6\SIGMA_PhotoPro6.exe
cache=D:\Caches\YaivSpp
```

SPP 由随盯帧提供的 Python 脚本在独立桌面调用。SIGMA Photo Pro、Python、pywin32 和测试原片由使用者自行提供。

## 翻图区域

按 **Shift+L** 或在右键菜单中选择「锁定翻图区域」。左右键翻图时，画面保留横向和纵向各自的相对边界，等比显示新图对应部分。调整缩放或位置后，后续翻图沿用新的范围。

## 启动画廊

直接启动时打开「我的画廊」。将照片或文件夹拖到末尾的空白行可新建一行，拖到已有行可追加。文件夹导入其可访问子目录中的受支持图片，同一路径只加入一次。

画廊自动保存行顺序和原始路径。双击照片后，方向键按画廊从左到右、从上到下翻页，按 Backspace 可返回。用资源管理器直接打开一张照片时，方向键按原目录翻页。从画廊移除条目会保留原文件。
