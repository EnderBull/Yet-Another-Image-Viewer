// SPDX-License-Identifier: GPL-3.0-or-later
using System.IO;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.Win32;

namespace Yaiv.App.Controls;

internal static partial class SettingsDialog
{
    // Inspect only when asked. Never instantiate shell extensions in the viewer.
    private static UIElement CreateThumbnailCheck()
    {
        var panel = new StackPanel { Spacing = 6 };
        var button = new Button { Content = "检测与修复缩略图" };
        var status = WrappedText("");
        var repair = new HyperlinkButton
        {
            Content = "获取官方安装包以修复",
            NavigateUri = new Uri("https://github.com/EnderBull/Yet-Another-Image-Viewer/releases/latest")
        };
        repair.Visibility = status.Visibility = Visibility.Collapsed;
        panel.Children.Add(button);
        panel.Children.Add(status);
        panel.Children.Add(repair);
        button.Click += async (_, _) =>
        {
            button.IsEnabled = false;
            string result = await Task.Run(CheckThumbnailRegistration);
            status.Text = result + "\n修复时请关闭盯帧，重新运行安装包，保留原安装范围和目录，勾选注册图片打开方式和盯帧缩略图。仅在个人版仍缺少缩略图时选择系统级修复，需要管理员权限。";
            repair.Visibility = status.Visibility = Visibility.Visible;
            button.IsEnabled = true;
        };
        return panel;
    }

    private static string CheckThumbnailRegistration()
    {
        if (System.Runtime.InteropServices.RuntimeInformation.OSArchitecture == System.Runtime.InteropServices.Architecture.Arm64)
            return "当前不支持 ARM64 资源管理器缩略图组件。";
        try
        {
            const string iid = "{E357FCCD-A995-4576-B01F-234630154E96}";
            using var classes = RegistryKey.OpenBaseKey(RegistryHive.ClassesRoot, RegistryView.Registry64);
            using var machine = RegistryKey.OpenBaseKey(RegistryHive.LocalMachine, RegistryView.Registry64);
            using var policy = machine.OpenSubKey(@"SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System");
            using var identity = System.Security.Principal.WindowsIdentity.GetCurrent();
            bool machineOnly = policy?.GetValue("EnableLUA") is 0 &&
                new System.Security.Principal.WindowsPrincipal(identity)
                    .IsInRole(System.Security.Principal.WindowsBuiltInRole.Administrator);
            int found = 0, valid = 0;
            foreach (string name in classes.GetSubKeyNames())
            {
                if (!name.StartsWith("Yaiv.Image.", StringComparison.OrdinalIgnoreCase)) continue;
                using var binding = classes.OpenSubKey($@"{name}\ShellEx\{iid}");
                if (binding?.GetValue("") is not string id || !Guid.TryParseExact(id, "B", out _)) continue;
                found++;
                string key = $@"CLSID\{id}\InprocServer32";
                using var server = machineOnly ? machine.OpenSubKey(@"Software\Classes\" + key) : classes.OpenSubKey(key);
                if (server?.GetValue("") is string path && Path.IsPathFullyQualified(path) &&
                    !path.StartsWith(@"\\") && Path.GetFileName(path).StartsWith("Yaiv.", StringComparison.OrdinalIgnoreCase)
                    && File.Exists(path)) valid++;
            }
            return $"已找到 {valid} 组盯帧缩略图组件登记及对应文件（本版共 40 组）。" +
                (machineOnly ? "当前管理员已关闭 UAC，检查系统级组件。" : "") +
                (valid == found && valid == 40 ? "未检测实际出图或默认打开方式。" : "登记或文件可能不完整。");
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or System.Security.SecurityException)
        {
            return "无法读取部分缩略图登记，请检查访问权限。";
        }
    }
}
