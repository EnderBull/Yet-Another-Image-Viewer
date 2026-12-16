# Phase 19 开发记录

## 2026-12-16 立项

用户提出接入 Windows 原生打印，检查更新能简单实现就保留，明确只用 GitHub。基线为 Windows 11 x64 main `42ca6aa`。本机可用 Microsoft Print to PDF。GitHub 公开接口返回 v1.3.1，含 Yaiv-Setup-1.3.1-x64.exe 及校验文件。当前程序集版本为 1.3.1。

采用 [Windows 打印接口](https://learn.microsoft.com/en-us/windows/apps/develop/devices-sensors/print-from-your-app) 和 [GitHub 最新正式版接口](https://docs.github.com/en/rest/releases/releases#get-the-latest-release)。不需要自建服务、令牌或后台常驻进程。

## 2026-12-16 本地实现与验收

Windows 11 x64，代码提交 `5342cc8`，WinUI 3 Release 编译通过，0 警告、0 错误。试用程序沿用 1.3.1 版本号。用户明确单图只在右键菜单放「打印…」，支持 Ctrl+P，顶栏不放打印按钮。

### 打印

- 打印完整单图，保留宽高比，按所选纸张可打印区域居中。透明区域用白底，输出采用 SDR。取图前后复核文件和画面，常规静态图片请求最长边不超过 6000 像素，动图取当前帧，已切换的 DDS 使用所选视图。暂不提供拼版、批量打印或打印机色彩校准。
- 用 1600 × 1000 的 0.jif 测试。开发版使用 Microsoft Print to PDF 生成单页 A4，另存为窗口由系统托管，首次自动化未定位到该窗口，随后在该窗口完成保存并核对 PDF 页数和渲染图，图像居中且完整。最终版移除临时顶栏入口后，复测右键菜单、Ctrl+P、取消后重新打开、横向预览，原图 SHA-256 不变。返回图库后 Ctrl+P 未唤起打印。
- 实体打印机和特殊格式逐项打印未验。证据在 `.cache/phase19/` 下的 `print-3496.pdf`、`print.png`、`final-print.log`、`gallery.log` 和 `orientation.log`。

### 检查更新

- 默认开启，窗口加载约 15 秒后查询。自动检查使用本机用户目录下的 `latest-release.txt` 协调多窗口，成功后复用 24 小时，失败后 1 小时内新窗口不重复访问。手动检查不受该缓存限制。请求仅获取公开发布信息，不发送图片、文件路径或本地设置。
- 发现更高版本时标题栏显示新版入口。手动检查有新版时可点击下载和查看说明。只认本仓库正式版的数字版本号和匹配的已上传 x64 安装包，缺包时只打开对应 GitHub 发布页，无静默下载和安装。
- 试用程序在隔离配置中实测，自动和手动均返回 v1.3.1，与本地一致。关闭自动检查并保存后设置值为 false，独立禁用配置未产生检查缓存。模拟缓存 v1.10.0，标题栏出现新版入口。仅对测试进程模拟断网，手动检查提示稍后重试，仍可看图。未发布新版本进行线上升级测试。
- `tests/windows_release_updates.ps1` 对试用版 Yaiv.dll 完成离线测试，覆盖新旧与同版、异常标签、草稿与预发布、安装包匹配、缺失与上传未完成时的回退。证据在 `.cache/phase19/` 下的 `update-ui.log`、`update-mock.log`、`build.log`。

已核对「启动 盯帧.lnk」目标、工作目录和图标，以及程序、托管程序集、原生库及主窗口资源与编译输出的哈希。试用路径为 `.cache/phase19/preview/app/Yaiv.exe`。待用户试用，未打包、推送或发布。
