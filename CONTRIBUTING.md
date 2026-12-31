# 贡献者致谢

感谢每一位分享样片、复现问题、测试新版本和提交代码的朋友。

## 代码贡献

### [@MenYa-sky](https://github.com/MenYa-sky)

- [#13 · Windows 11 打印预览](https://github.com/EnderBull/Yet-Another-Image-Viewer/pull/13)　定位并修复了以管理员身份运行盯帧时，系统原生打印预览一闪即退的问题。
- [#19 · 资源管理器缩略图与安装迁移](https://github.com/EnderBull/Yet-Another-Image-Viewer/pull/19)　修复了关闭 UAC 后部分 TIFF 只显示文件图标的问题，支持更换安装目录，并为个人版转全用户版提供迁移校验和失败回滚。

### [@y-g-jiang](https://github.com/y-g-jiang)

- [#17 · JPEG XL 压缩的 DNG 与复制文件](https://github.com/EnderBull/Yet-Another-Image-Viewer/pull/17)　增加完整解码支持，解决了部分 DNG 无法打开或只能看到小预览的问题，并在单图右键菜单中加入「复制文件」。

### [@ZacharyHu0](https://github.com/ZacharyHu0)

- [#18 · HDR HEIC 与实况照片](https://github.com/EnderBull/Yet-Another-Image-Viewer/pull/18)　实现了 iPhone HDR HEIC 增益图的解析与合成，为实况照片带来单次播放、循环、来回播放和长曝光功能。

## 问题反馈与使用建议

### [@ciscotr](https://github.com/ciscotr)

感谢你详细记录看图时遇到的问题，也感谢你在新版本发布后继续试用，帮我们发现了第一次修复时遗漏的细节。

- **全屏看图**　建议在全屏时从左侧呼出目录、查看照片信息（[#7](https://github.com/EnderBull/Yet-Another-Image-Viewer/issues/7)），并持续跟进全屏与图库切换时的闪烁和窗口状态恢复问题（[#8](https://github.com/EnderBull/Yet-Another-Image-Viewer/issues/8)、[#9](https://github.com/EnderBull/Yet-Another-Image-Viewer/issues/9)）。
- **浏览与放大**　提出跨文件夹连续浏览的建议（[#5](https://github.com/EnderBull/Yet-Another-Image-Viewer/issues/5)），还用具体操作说明了「按住放大、移动查看、松开恢复」的使用方式（[#15](https://github.com/EnderBull/Yet-Another-Image-Viewer/issues/15)）。
- **速度与内存**　反馈从 NAS 打开大型 ZIP 漫画时等待过久的问题（[#1](https://github.com/EnderBull/Yet-Another-Image-Viewer/issues/1)），并建议缩短启动时间、降低内存占用（[#11](https://github.com/EnderBull/Yet-Another-Image-Viewer/issues/11)）。

## 参与盯帧

- **反馈问题或建议**　欢迎在 [Issues](https://github.com/EnderBull/Yet-Another-Image-Viewer/issues) 说明盯帧版本、Windows 版本、复现步骤和预期效果。遇到特定图片显示异常时，可以附上方便公开的样片。
- **提交代码**　可参考[从源码构建](README.md#从源码构建)。提交 [Pull Request](https://github.com/EnderBull/Yet-Another-Image-Viewer/pulls) 时，简要说明解决了什么问题、如何验证，以及还有哪些情况未测试，方便大家复核。
