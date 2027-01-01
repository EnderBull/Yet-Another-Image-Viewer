// SPDX-License-Identifier: GPL-3.0-or-later
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;

namespace Yaiv.App.Settings;

internal sealed record PersonalGalleryRow(Guid Id, string[] Paths);

internal static class PersonalGalleryStore
{
    private static readonly string FilePath = Path.Combine(AppSettings.DataDirectory, "gallery.json");

    internal static string ImportsDirectory => Path.Combine(Path.GetDirectoryName(FilePath)!, "Gallery imports");

    private static readonly string MutexName = "Yaiv.PersonalGallery." +
        Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(FilePath.ToUpperInvariant())).AsSpan(0, 8));

    internal static PersonalGalleryRow[] Read()
    {
        try
        {
            using FileStream file = File.Open(FilePath, FileMode.Open, FileAccess.Read, FileShare.Read | FileShare.Delete);
            var rows = JsonSerializer.Deserialize<PersonalGalleryRow[]>(file)
                ?? throw new InvalidDataException("Invalid gallery index");
            var ids = new HashSet<Guid>();
            var paths = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            foreach (var row in rows)
            {
                if (row is null || row.Id == Guid.Empty || !ids.Add(row.Id) || row.Paths is not { Length: > 0 } ||
                    row.Paths.Any(path => string.IsNullOrEmpty(path) || path.Contains('\0') ||
                        !Path.IsPathFullyQualified(path) || !paths.Add(path)))
                {
                    throw new InvalidDataException("Invalid gallery row");
                }
            }
            return rows;
        }
        catch (Exception ex) when (ex is FileNotFoundException or DirectoryNotFoundException)
        {
            return [];
        }
    }

    internal static (PersonalGalleryRow[] Rows, int Added) Append(Guid? targetRow, IReadOnlyList<string> paths)
    {
        return Update(rows =>
        {
            var seen = new HashSet<string>(rows.SelectMany(row => row.Paths), StringComparer.OrdinalIgnoreCase);
            string[] added = paths.Where(seen.Add).ToArray();
            if (added.Length == 0) return (rows, 0);
            int index = Array.FindIndex(rows, row => row.Id == targetRow);
            if (index < 0) return ([.. rows, new(Guid.NewGuid(), added)], added.Length);
            rows[index] = rows[index] with { Paths = [.. rows[index].Paths, .. added] };
            return (rows, added.Length);
        });
    }

    internal static PersonalGalleryRow[] Remove(IReadOnlyCollection<string> paths)
    {
        var removed = new HashSet<string>(paths, StringComparer.OrdinalIgnoreCase);
        return Update(rows =>
        {
            var remaining = rows.Select(row => row with { Paths = row.Paths.Where(path => !removed.Contains(path)).ToArray() })
                .Where(row => row.Paths.Length > 0).ToArray();
            return (remaining, 0);
        }).Rows;
    }

    private static (PersonalGalleryRow[] Rows, int Added) Update(
        Func<PersonalGalleryRow[], (PersonalGalleryRow[] Rows, int Added)> edit)
    {
        using var mutex = new Mutex(false, MutexName);
        try
        {
            if (!mutex.WaitOne(TimeSpan.FromSeconds(5))) throw new IOException("Gallery index is busy");
        }
        catch (AbandonedMutexException)
        {
            // The index is replaced atomically. Read the last completed write.
        }
        try
        {
            var original = Read();
            var result = edit(original);
            if (ReferenceEquals(original, result.Rows) && result.Added == 0) return result;
            Directory.CreateDirectory(Path.GetDirectoryName(FilePath)!);
            string temporary = FilePath + ".tmp";
            using (var file = File.Create(temporary))
            {
                JsonSerializer.Serialize(file, result.Rows);
                file.Flush(flushToDisk: true);
            }
            File.Move(temporary, FilePath, overwrite: true);
            return result;
        }
        finally
        {
            mutex.ReleaseMutex();
        }
    }
}
