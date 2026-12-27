// SPDX-License-Identifier: GPL-3.0-or-later
using System.IO;
using Yaiv.App.Interop;
using Yaiv.App.Settings;

namespace Yaiv.App;

// Only read the branches between the current folder and its neighbour. Never
// build a flattened catalog of the user's disk, or use the native UI list here.
internal static class FolderTraversal
{
    private static readonly StringComparer Paths = StringComparer.OrdinalIgnoreCase;
    private const FileAttributes Skip = FileAttributes.Hidden | FileAttributes.System | FileAttributes.ReparsePoint;

    internal static bool Unavailable(Exception e) =>
        e is IOException or UnauthorizedAccessException or System.Security.SecurityException or ArgumentException or NotSupportedException;

    private static bool Accessible(string path)
    {
        try { return (File.GetAttributes(path) & (Skip | FileAttributes.Directory)) == FileAttributes.Directory; }
        catch (Exception e) when (Unavailable(e)) { return false; }
    }

    private static List<string> Children(string parent, CancellationToken token)
    {
        token.ThrowIfCancellationRequested();
        var paths = new List<string>();
        try
        {
            foreach (string child in Directory.EnumerateDirectories(parent, "*", new EnumerationOptions
                     { IgnoreInaccessible = true, AttributesToSkip = Skip }))
            {
                token.ThrowIfCancellationRequested();
                paths.Add(child);
            }
        }
        catch (Exception e) when (Unavailable(e)) { paths.Clear(); }
        paths.Sort((a, b) =>
        {
            int order = NativeMethods.NaturalCompare(Path.GetFileName(a), Path.GetFileName(b));
            return order != 0 ? order : Paths.Compare(a, b);
        });
        return paths;
    }

    // Reversing postorder means visiting the parent first, then its children
    // in reverse order. Only the explicitly opened folder starts before its children.
    private static IEnumerable<string> Walk(string root, string start, bool forward, bool recursive, CancellationToken token)
    {
        var stack = new Stack<(string Path, bool Expanded)>();
        stack.Push((root, false));
        while (stack.TryPop(out var node))
        {
            token.ThrowIfCancellationRequested();
            if (!Accessible(node.Path)) continue;
            if (node.Expanded || !recursive)
            {
                yield return node.Path;
                continue;
            }
            if (forward == Paths.Equals(node.Path, start)) yield return node.Path;
            else stack.Push((node.Path, true));
            var children = Children(node.Path, token);
            if (forward) children.Reverse();
            foreach (var path in children) stack.Push((path, false));
        }
    }

    internal static IEnumerable<string> Candidates(string start, string current, FolderBrowseMode mode,
                                                   int direction, CancellationToken token)
    {
        if (mode == FolderBrowseMode.Off || direction is not (-1 or 1)) yield break;
        bool recursive = mode == FolderBrowseMode.Recursive;
        bool forward = direction > 0;
        start = Path.TrimEndingDirectorySeparator(start);
        current = Path.TrimEndingDirectorySeparator(current);
        string root = Path.GetDirectoryName(start) ?? start;
        // A stale or unrelated source must not expand the browsing scope.
        var ancestors = new List<string>();
        for (string? path = current; !Paths.Equals(path, root); path = Path.GetDirectoryName(path))
        {
            if (path == null || !Accessible(path)) yield break;
            ancestors.Add(path);
        }
        if (!recursive && ancestors.Count != 1) yield break;
        if (recursive && forward == Paths.Equals(current, start))
        {
            var children = Children(current, token);
            if (!forward) children.Reverse();
            foreach (var child in children)
                foreach (var path in Walk(child, start, forward, true, token)) yield return path;
        }
        foreach (var node in ancestors)
        {
            string parent = Path.GetDirectoryName(node)!;
            var siblings = Children(parent, token);
            int index = siblings.FindIndex(p => Paths.Equals(p, node));
            if (index < 0) yield break; // removed, disconnected or no longer visible
            for (int i = index + direction; i >= 0 && i < siblings.Count; i += direction)
            {
                foreach (var path in Walk(siblings[i], start, forward, recursive, token)) yield return path;
            }
            if (recursive && forward != Paths.Equals(parent, start) && Accessible(parent))
                yield return parent;
        }
    }
}
