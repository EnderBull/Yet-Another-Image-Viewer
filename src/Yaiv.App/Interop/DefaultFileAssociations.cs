// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;
using System.Security;
using Microsoft.Win32;

namespace Yaiv.App.Interop;

internal static partial class DefaultFileAssociations
{
    private const string RegistrationName = "YetAnotherImageViewer";
    private const string CapabilitiesKey = @"Software\YetAnotherImageViewer\Capabilities";
    private const string LegacyProgId = "Yaiv.Image";
    private const uint AssocStrProgId = 20;  // ASSOCSTR_PROGID
    internal static Uri SettingsPage { get; } = new("ms-settings:defaultapps");

    internal static Uri? FindAppSettingsPage()
    {
        string? parameter = IsRegisteredIn(RegistryHive.CurrentUser) ? "registeredAppUser"
            : IsRegisteredIn(RegistryHive.LocalMachine) ? "registeredAppMachine" : null;
        return parameter is null ? null : new Uri($"{SettingsPage}?{parameter}={Uri.EscapeDataString(RegistrationName)}");
    }

    private static bool IsRegisteredIn(RegistryHive hive)
    {
        try
        {
            using RegistryKey root = RegistryKey.OpenBaseKey(hive, RegistryView.Registry64);
            using RegistryKey? registered = root.OpenSubKey(@"Software\RegisteredApplications");
            if (!string.Equals(registered?.GetValue(RegistrationName) as string, CapabilitiesKey,
                StringComparison.OrdinalIgnoreCase))
            {
                return false;
            }

            using RegistryKey? capabilities = root.OpenSubKey(CapabilitiesKey);
            return capabilities is not null;
        }
        catch (Exception ex) when (ex is UnauthorizedAccessException or SecurityException or IOException)
        {
            return false;
        }
    }

    internal static bool IsYaivDefault(string extension)
    {
        string? progId = QueryProgId(extension);
        return progId is not null &&
            (progId.Equals(LegacyProgId, StringComparison.OrdinalIgnoreCase) ||
             progId.StartsWith("Yaiv.Comic.", StringComparison.OrdinalIgnoreCase) ||
             progId.StartsWith(LegacyProgId + ".", StringComparison.OrdinalIgnoreCase) ||
             progId.Equals(@"Applications\Yaiv.exe", StringComparison.OrdinalIgnoreCase));
    }

    private static unsafe string? QueryProgId(string extension)
    {
        uint size = 0;
        const int bufferSizeReturned = 1; // S_FALSE
        if (AssocQueryString(0, AssocStrProgId, extension, null, null, ref size) != bufferSizeReturned ||
            size == 0 || size > 32_768)
        {
            return null;
        }

        var buffer = new char[size];
        fixed (char* output = buffer)
        {
            int result = AssocQueryString(0, AssocStrProgId, extension, null, output, ref size);
            return result == 0 ? new string(output) : null;
        }
    }

    [LibraryImport("shlwapi.dll", EntryPoint = "AssocQueryStringW", StringMarshalling = StringMarshalling.Utf16)]
    private static unsafe partial int AssocQueryString(uint flags, uint kind, string association, string? extra,
        char* output, ref uint size);
}
