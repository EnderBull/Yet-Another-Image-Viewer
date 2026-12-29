// SPDX-License-Identifier: GPL-3.0-or-later
using System;
using System.Threading;
using System.Windows;

namespace Yaiv.Associations;

internal static class Program
{
    [STAThread]
    private static void Main()
    {
        using var instance = new Mutex(true, @"Local\Yaiv.Associations", out bool first);
        if (!first)
        {
            MessageBox.Show("批量关联助手已经打开。请先完成当前操作。", "盯帧");
            return;
        }
        try
        {
            new Application().Run(new MainWindow());
        }
        catch (Exception ex)
        {
            MessageBox.Show("无法启动关联助手。请使用 Windows 默认应用设置。\n" + ex.GetBaseException().Message, "盯帧");
        }
    }
}
