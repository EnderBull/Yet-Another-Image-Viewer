// SPDX-License-Identifier: GPL-3.0-or-later
namespace Yaiv.App.Settings;

[Flags]
internal enum PhotoFields
{
    Name = 1, Resolution = 2, Megapixels = 4, Size = 8, Index = 16, Zoom = 32,
    All = Name | Resolution | Megapixels | Size | Index | Zoom
}
