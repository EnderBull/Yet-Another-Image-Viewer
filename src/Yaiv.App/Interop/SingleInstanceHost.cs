// SPDX-License-Identifier: GPL-3.0-or-later
using System.Buffers.Binary;
using System.Diagnostics;
using System.IO.Pipes;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Security.Principal;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace Yaiv.App.Interop;

public sealed partial class SingleInstanceHost : IDisposable
{
    // Windows paths can be almost 32K UTF-16 code units, each needing up to three UTF-8 bytes.
    private const int MaxPayloadBytes = 96 * 1024;
    private static readonly UTF8Encoding PathEncoding = new(false, true);
    private static readonly string PipeName = GetPipeName();

    // Scheduling hint only. Do not connect or send a path until the real
    // settings have been read. Busy or inaccessible listeners count as present.
    internal static bool MayHaveListener() =>
        WaitNamedPipe(@"\\.\pipe\" + PipeName, 1) || Marshal.GetLastPInvokeError() != 2; // ERROR_FILE_NOT_FOUND

    [LibraryImport("kernel32.dll", EntryPoint = "WaitNamedPipeW", StringMarshalling = StringMarshalling.Utf16, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static partial bool WaitNamedPipe(string name, uint timeout);

    private readonly NamedPipeServerStream _server;
    private int _disposed;

    private SingleInstanceHost(Action<string> receivePath)
    {
        // Creating the first pipe handle also elects the primary window. Keep that handle
        // across connections so startup and settings changes cannot create two listeners.
        _server = new NamedPipeServerStream(PipeName, PipeDirection.In, 1, PipeTransmissionMode.Byte,
            PipeOptions.Asynchronous | PipeOptions.CurrentUserOnly | PipeOptions.FirstPipeInstance);
        _ = Task.Run(() => ListenAsync(receivePath));
    }

    public static SingleInstanceHost? TryStart(Action<string> receivePath)
    {
        try
        {
            return new SingleInstanceHost(receivePath);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return null;
        }
    }

    public static bool TryForwardToExistingInstance(string? path, int connectTimeoutMs = 1200)
    {
        try
        {
            if (!string.IsNullOrWhiteSpace(path))
            {
                // Resolve relative paths in the launching process's working directory.
                try
                {
                    path = Path.GetFullPath(path.Trim().Trim('"'));
                }
                catch (Exception ex) when (ex is ArgumentException or IOException or NotSupportedException)
                {
                    // Let the existing window report the unresolvable path.
                }
            }

            byte[] payload = PathEncoding.GetBytes(path ?? string.Empty);
            if (payload.Length > MaxPayloadBytes)
            {
                return false;
            }

            using var client = new NamedPipeClientStream(".", PipeName, PipeDirection.Out, PipeOptions.CurrentUserOnly);
            client.Connect(connectTimeoutMs);
            if (GetNamedPipeServerProcessId(client.SafePipeHandle, out uint processId) != 0)
            {
                WindowChrome.AllowSetForegroundWindow(processId);
            }
            Span<byte> length = stackalloc byte[sizeof(int)];
            BinaryPrimitives.WriteInt32LittleEndian(length, payload.Length);
            client.Write(length);
            client.Write(payload);
            client.Flush();
            return true;
        }
        catch (Exception ex) when (ex is TimeoutException or IOException or UnauthorizedAccessException or EncoderFallbackException)
        {
            return false;
        }
    }

    private async Task ListenAsync(Action<string> receivePath)
    {
        byte[] length = new byte[sizeof(int)];
        while (Volatile.Read(ref _disposed) == 0)
        {
            bool accepted = false;
            try
            {
                await _server.WaitForConnectionAsync().ConfigureAwait(false);
                accepted = true;
                using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(2));
                await _server.ReadExactlyAsync(length, timeout.Token).ConfigureAwait(false);
                int size = BinaryPrimitives.ReadInt32LittleEndian(length);
                if (size < 0 || size > MaxPayloadBytes)
                {
                    continue;
                }

                byte[] payload = new byte[size];
                await _server.ReadExactlyAsync(payload, timeout.Token).ConfigureAwait(false);
                if (Volatile.Read(ref _disposed) == 0)
                {
                    string path = PathEncoding.GetString(payload);
                    try
                    {
                        receivePath(path);
                    }
                    catch (Exception ex)
                    {
                        Debug.WriteLine(ex);
                    }
                }
            }
            catch (Exception ex) when (ex is IOException or OperationCanceledException or DecoderFallbackException)
            {
                // A partial, invalid or abandoned request leaves the listener available for the next client.
            }
            catch (InvalidOperationException)
            {
                return;
            }
            finally
            {
                try
                {
                    if (accepted)
                    {
                        _server.Disconnect();
                    }
                }
                catch (Exception ex) when (ex is IOException or InvalidOperationException)
                {
                    // Disposal can close the handle between IsConnected and Disconnect.
                }
            }
        }
    }

    public void Dispose()
    {
        if (Interlocked.Exchange(ref _disposed, 1) == 0)
        {
            _server.Dispose();
        }
    }

    private static string GetPipeName()
    {
        using WindowsIdentity identity = WindowsIdentity.GetCurrent();
        using Process process = Process.GetCurrentProcess();
        string sid = identity.User!.Value;
        string hash = Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(sid)).AsSpan(0, 8));
        return $"Yaiv.SingleInstance.{hash}.{process.SessionId}";
    }

    [LibraryImport("kernel32.dll")]
    private static partial int GetNamedPipeServerProcessId(SafePipeHandle pipe, out uint processId);
}
