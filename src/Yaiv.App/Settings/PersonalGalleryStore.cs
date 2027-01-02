// SPDX-License-Identifier: GPL-3.0-or-later
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using Yaiv.App.Interop;

namespace Yaiv.App.Settings;

internal sealed record PersonalGalleryRow(Guid Id, string[] Paths);

internal static class PersonalGalleryStore
{
    private static readonly string FilePath = Path.Combine(AppSettings.DataDirectory, "gallery.json");

    internal static string ImportsDirectory => Path.Combine(Path.GetDirectoryName(FilePath)!, "Gallery imports");

    private static readonly string MutexName = "Yaiv.PersonalGallery." +
        Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(FilePath.ToUpperInvariant())).AsSpan(0, 8));

    // Serialize recovery with writers and re-read under the mutex. A different
    // window may have replaced the index between a failed read and recovery.
    internal static PersonalGalleryRow[] Read()
    {
        try { return ReadIndex(); }
        catch (Exception ex) when (ex is JsonException or InvalidDataException)
        {
            return WithLock(() =>
            {
                try { return ReadIndex(); }
                catch (Exception second) when (second is JsonException or InvalidDataException)
                {
                    File.Move(FilePath, FilePath + $".invalid-{Guid.NewGuid():N}.bak");
                    throw new InvalidDataException("Invalid index backed up", second);
                }
            });
        }
    }

    private static PersonalGalleryRow[] ReadIndex()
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

    internal static List<string> FindGalleryPhotos(IEnumerable<string> sources, CancellationToken token, IProgress<int> progress)
    {
        var photos = new List<string>();
        var options = new EnumerationOptions
        {
            RecurseSubdirectories = true, IgnoreInaccessible = true, AttributesToSkip = System.IO.FileAttributes.ReparsePoint,
        };
        foreach (string source in sources)
        {
            token.ThrowIfCancellationRequested();
            string path = Path.GetFullPath(source);
            if (Directory.Exists(path))
            {
                int first = photos.Count;
                foreach (string file in Directory.EnumerateFiles(path, "*", options))
                {
                    token.ThrowIfCancellationRequested();
                    if (NativeMethods.IsSupportedPath(file) == 0) continue;
                    photos.Add(file);
                    if ((photos.Count & 511) == 0) progress.Report(photos.Count);
                }
                // Preserve natural order per source. List.Sort wraps comparer exceptions.
                int comparisons = 0;
                try
                {
                    photos.Sort(first, photos.Count - first, Comparer<string>.Create((a, b) =>
                    {
                        if ((++comparisons & 1023) == 0) token.ThrowIfCancellationRequested();
                        return NativeMethods.NaturalCompare(a, b);
                    }));
                }
                catch (InvalidOperationException) when (token.IsCancellationRequested)
                {
                    throw new OperationCanceledException(token);
                }
            }
            else if (NativeMethods.IsSupportedPath(path) != 0 && File.Exists(path))
            {
                photos.Add(path);
            }
        }
        return photos;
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
        => WithLock(() =>
        {
            var original = ReadIndex();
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
        });

    private static T WithLock<T>(Func<T> action)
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
            return action();
        }
        finally
        {
            mutex.ReleaseMutex();
        }
    }
}
