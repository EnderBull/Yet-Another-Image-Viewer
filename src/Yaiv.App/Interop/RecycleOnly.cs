// SPDX-License-Identifier: GPL-3.0-or-later
using System.Runtime.InteropServices;

namespace Yaiv.App.Interop;

internal static partial class RecycleBin
{
    // IFileOperation and IFileOperationProgressSink follow ShObjIdl_core.h vtable order.
    // Never fall back to SHFileOperation or File.Delete for an unconfirmed keystroke.
    [ComImport, Guid("947AAB5F-0A5C-4C13-B4D6-4BF7836FC9F8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    private interface IFileOperation
    {
        void Advise(nint sink, out uint cookie);
        void Unadvise(uint cookie);
        void SetOperationFlags(uint flags);
        void SetProgressMessage(nint message);
        void SetProgressDialog(nint dialog);
        void SetProperties(nint properties);
        void SetOwnerWindow(nint owner);
        void ApplyPropertiesToItem(nint item);
        void ApplyPropertiesToItems(nint items);
        void RenameItem(nint item, nint name, nint progress);
        void RenameItems(nint items, nint name);
        void MoveItem(nint item, nint destination, nint name, nint progress);
        void MoveItems(nint items, nint destination);
        void CopyItem(nint item, nint destination, nint name, nint progress);
        void CopyItems(nint items, nint destination);
        void DeleteItem(nint item, [MarshalAs(UnmanagedType.Interface)] IRecycleGuard progress);
        void DeleteItems(nint items);
        void NewItem(nint destination, uint attributes, nint name, nint template, nint progress);
        void PerformOperations();
        void GetAnyOperationsAborted(out int aborted);
    }

    [DllImport("shell32.dll", CharSet = CharSet.Unicode, ExactSpelling = true, PreserveSig = false)]
    private static extern void SHCreateItemFromParsingName(string path, nint context, in Guid iid, out nint item);

    private static RecycleResult RecycleOnly(string path, nint owner)
    {
        const uint recycleOnDelete = 0x00080000, addUndoRecord = 0x20000000;
        var guard = new RecycleGuard();
        IFileOperation? operation = null;
        nint item = 0;
        try
        {
            if ((File.GetAttributes(path) & (FileAttributes.Directory | FileAttributes.ReparsePoint)) != 0)
                return new(RecycleOutcome.Unsupported);
            var cls = Type.GetTypeFromCLSID(new Guid("3AD05575-8857-4850-9277-11B85BDB8E09"), true)!;
            operation = (IFileOperation)Activator.CreateInstance(cls)!;
            operation.SetOwnerWindow(owner);
            operation.SetOperationFlags(recycleOnDelete | addUndoRecord | FOF_SILENT | FOF_NOCONFIRMATION | FOF_NOERRORUI);
            SHCreateItemFromParsingName(path, 0, new Guid("43826D1E-E718-42EE-BC55-A1E261C37BFE"), out item);
            operation.DeleteItem(item, guard);
            operation.PerformOperations();
            operation.GetAnyOperationsAborted(out int aborted);
            if (guard.Refused) return new(RecycleOutcome.Unsupported);
            if (aborted != 0) return new(RecycleOutcome.Cancelled);
            return new(guard.Recycled ? RecycleOutcome.Ok : RecycleOutcome.Failed);
        }
        catch (Exception ex)
        {
            if (guard.Recycled) return new(RecycleOutcome.Ok);
            return new(guard.Refused ? RecycleOutcome.Unsupported : RecycleOutcome.Failed, ex.Message);
        }
        finally
        {
            if (item != 0) Marshal.Release(item);
            if (operation != null) Marshal.ReleaseComObject(operation);
        }
    }
}

[ComVisible(true), Guid("04B0F1A7-9490-44BC-96E1-4296A31252E2"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
public interface IRecycleGuard
{
    void StartOperations();
    void FinishOperations(int hr);
    void PreRenameItem(uint flags, nint item, nint name);
    void PostRenameItem(uint flags, nint item, nint name, int hr, nint result);
    void PreMoveItem(uint flags, nint item, nint folder, nint name);
    void PostMoveItem(uint flags, nint item, nint folder, nint name, int hr, nint result);
    void PreCopyItem(uint flags, nint item, nint folder, nint name);
    void PostCopyItem(uint flags, nint item, nint folder, nint name, int hr, nint result);
    [PreserveSig] int PreDeleteItem(uint flags, nint item);
    void PostDeleteItem(uint flags, nint item, int hr, nint result);
    void PreNewItem(uint flags, nint folder, nint name);
    void PostNewItem(uint flags, nint folder, nint name, nint template, uint attributes, int hr, nint result);
    void UpdateProgress(uint total, uint done);
    void ResetTimer();
    void PauseTimer();
    void ResumeTimer();
}

[ComVisible(true), ClassInterface(ClassInterfaceType.None)]
public sealed class RecycleGuard : IRecycleGuard
{
    internal bool Refused { get; private set; }
    internal bool Recycled { get; private set; }

    public int PreDeleteItem(uint flags, nint item)
    {
        const uint recycleIfPossible = 0x80;
        if ((flags & recycleIfPossible) == 0) Refused = true;
        return Refused ? unchecked((int)0x80004004) : 0; // E_ABORT, including a permanent retry
    }
    public void PostDeleteItem(uint flags, nint item, int hr, nint result) => Recycled = hr >= 0 && result != 0;
    public void StartOperations() { }
    public void FinishOperations(int hr) { }
    public void PreRenameItem(uint flags, nint item, nint name) { }
    public void PostRenameItem(uint flags, nint item, nint name, int hr, nint result) { }
    public void PreMoveItem(uint flags, nint item, nint folder, nint name) { }
    public void PostMoveItem(uint flags, nint item, nint folder, nint name, int hr, nint result) { }
    public void PreCopyItem(uint flags, nint item, nint folder, nint name) { }
    public void PostCopyItem(uint flags, nint item, nint folder, nint name, int hr, nint result) { }
    public void PreNewItem(uint flags, nint folder, nint name) { }
    public void PostNewItem(uint flags, nint folder, nint name, nint template, uint attributes, int hr, nint result) { }
    public void UpdateProgress(uint total, uint done) { }
    public void ResetTimer() { }
    public void PauseTimer() { }
    public void ResumeTimer() { }
}
