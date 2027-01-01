# SPDX-License-Identifier: GPL-3.0-or-later
"""Render a dp2 Quattro X3F with SIGMA Photo Pro 6.10 on a private desktop."""

import ctypes
from ctypes import wintypes
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time

import pywintypes
import win32api
import win32con
import win32event
import win32gui
import win32process
import win32service


INPUT_NAME = "Yaiv-DP2Q.X3F"
TIFF_NAME = "SPP.tif"
CACHE_PREFIX = "spp610-dp2q-x3f-rgb16-v1-"
CACHE_LIMIT = 6


class ExportDialog:
    def __init__(self, desktop, process, pid):
        self.desktop = desktop
        self.process = process
        self.pid = pid

    def windows(self):
        try:
            windows = self.desktop.EnumDesktopWindows()
        except pywintypes.error as exc:
            if exc.winerror in (0, 2):  # The desktop does not have any windows yet.
                return []
            raise
        return [w for w in windows if win32gui.IsWindowVisible(w)
                and win32process.GetWindowThreadProcessId(w)[1] == self.pid]

    @staticmethod
    def children(window):
        children = []
        win32gui.EnumChildWindows(window, lambda child, out: out.append(child), children)
        return [child for child in children if win32gui.IsWindowVisible(child)]

    def title(self, name):
        return next((w for w in self.windows() if win32gui.GetWindowText(w) == name), None)

    def label(self, window, name):
        return next((w for w in self.children(window) if win32gui.GetWindowText(w) == name), None)

    def control(self, window, x, y):
        left, top, _, _ = win32gui.GetWindowRect(window)
        controls = [w for w in self.children(window) if win32gui.GetWindowRect(w)[:2] == (left + x, top + y)]
        if len(controls) != 1:
            raise RuntimeError(f"Could not find SPP 6.10 control at {x}, {y}")
        return controls[0]

    def click(self, window, point=None):
        if not window or not win32gui.IsWindowEnabled(window):
            raise RuntimeError("SPP control is unavailable")
        if point is None:
            _, _, w, h = win32gui.GetClientRect(window)
            point = (w // 2, h // 2)
        x, y = point
        for msg, button in ((win32con.WM_MOUSEMOVE, 0), (win32con.WM_LBUTTONDOWN, 1),
                            (win32con.WM_LBUTTONUP, 0)):
            win32gui.PostMessage(window, msg, button, x | (y << 16))
            time.sleep(0.045)

    @staticmethod
    def edit(window, value):
        send = ctypes.windll.user32.SendMessageW
        send.argtypes = (wintypes.HWND, wintypes.UINT, wintypes.WPARAM, ctypes.c_void_p)
        send.restype = ctypes.c_ssize_t
        text = ctypes.create_unicode_buffer(value)
        send(window, win32con.WM_SETTEXT, 0, text)
        readback = ctypes.create_unicode_buffer(len(value) + 2)
        send(window, win32con.WM_GETTEXT, len(readback), readback)
        if readback.value != value:
            raise RuntimeError("SPP rejected the output path")

    def wait(self, predicate, seconds, description):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            if win32event.WaitForSingleObject(self.process, 0) == win32event.WAIT_OBJECT_0:
                code = win32process.GetExitCodeProcess(self.process)
                raise RuntimeError(f"SPP exited with code {code:#x} while waiting for {description}")
            error = self.title("Error:")
            if error:
                details = [win32gui.GetWindowText(w) for w in self.children(error)]
                raise RuntimeError(f"SPP reported an error: {details!r}")
            result = predicate()
            if result:
                return result
            time.sleep(0.20)
        raise TimeoutError(f"SPP timed out waiting for {description}")

    def export(self, target):
        # SPP 6.10 WinForms controls on the isolated desktop use resource IDs
        # for their titles and fixed layout offsets for the unlabeled buttons.
        review = self.wait(lambda: self.title(INPUT_NAME), 40, "X3F review")
        time.sleep(1)

        def adjustment_panel():
            return next((w for w in self.windows() if self.label(w, "04066")), None)

        if not adjustment_panel():
            self.click(self.control(review, 976, 61))
        self.wait(adjustment_panel, 10, "adjustment panel")
        self.click(self.control(review, 452, 65))  # Restore the settings stored in the X3F.
        time.sleep(1.6)
        self.click(self.control(review, 15, 60))
        dialog = self.wait(lambda: self.title("05000"), 12, "save dialog")
        time.sleep(0.4)
        self.wait(lambda: self.label(dialog, "05030") and self.label(dialog, "05033"),
                  4, "original-size sRGB settings")
        if not self.label(dialog, "05040"):  # TIFF 16-bit
            self.click(self.control(dialog, 406, 297))
            combo = self.wait(lambda: self.title("CtmComboBoxList"), 6, "format list")
            self.click(self.children(combo)[0], (40, 47))
            self.wait(lambda: self.label(dialog, "05040"), 6, "TIFF 16-bit format")
        self.edit(self.control(dialog, 166, 395), str(target.parent))
        self.edit(self.control(dialog, 166, 420), target.name)

        def save_button():
            save = self.label(dialog, "05045")
            return save if save and win32gui.IsWindowEnabled(save) else None

        self.click(self.wait(save_button, 6, "enabled save button"))

        def finished():
            # SPP writes an uncompressed full-size RGB TIFF. Wait for its save
            # and progress dialogs to close before making the result visible.
            return (target.is_file() and target.stat().st_size >= 5424 * 3616 * 6
                    and not self.title("05700") and not self.title("05000"))

        self.wait(finished, 90, "finished 16-bit TIFF")

    def close(self):
        review = self.title(INPUT_NAME)
        if review:
            win32gui.PostMessage(review, win32con.WM_CLOSE, 0, 0)
            time.sleep(0.7)
            prompt = self.title("04702")
            if prompt and self.label(prompt, "07012"):
                self.click(self.label(prompt, "07004"))
            self.wait(lambda: not self.title(INPUT_NAME), 6, "review to close")
        main = self.title("00999")
        if main:
            win32gui.PostMessage(main, win32con.WM_CLOSE, 0, 0)
            win32event.WaitForSingleObject(self.process, 3000)


def render(sigma, source_copy, target):
    job = target.parent.parent
    # SPP relies on the Windows shell and uses its real per-user profile.
    environment = dict(os.environ, TEMP=str(job), TMP=str(job))
    bundled_data = sigma.parent / "C_" / "ProgramData"
    if (bundled_data / "SIGMA").is_dir():
        environment["PROGRAMDATA"] = str(bundled_data)

    name = f"YaivSppDp2q_{os.getpid()}"
    access = 0x1ff  # All desktop-specific rights, used only on this private desktop.
    desktop = win32service.CreateDesktop(name, 0, access, None)
    saved_desktop = win32service.GetThreadDesktop(win32api.GetCurrentThreadId())
    try:
        desktop.SetThreadDesktop()
        startup = win32process.STARTUPINFO()
        startup.lpDesktop = "WinSta0\\" + name
        args = subprocess.list2cmdline([str(sigma), str(source_copy)])
        process, thread, pid, _ = win32process.CreateProcess(
            str(sigma), args, None, None, False, subprocess.CREATE_NO_WINDOW,
            environment, str(sigma.parent), startup)
        thread.Close()
        dialog = ExportDialog(desktop, process, pid)
        try:
            dialog.export(target)
        except (RuntimeError, TimeoutError) as exc:
            windows = [(win32gui.GetWindowText(w),
                        [win32gui.GetWindowText(child) for child in dialog.children(w)][:10])
                       for w in dialog.windows()]
            raise RuntimeError(f"{exc}. SPP windows: {windows!r}") from exc
        finally:
            try:
                dialog.close()
            except (RuntimeError, TimeoutError, pywintypes.error):
                pass
            if win32event.WaitForSingleObject(process, 0) == win32event.WAIT_TIMEOUT:
                win32process.TerminateProcess(process, 0)
                win32event.WaitForSingleObject(process, 3000)
            process.Close()
    finally:
        saved_desktop.SetThreadDesktop()
        desktop.CloseDesktop()


def copy_and_hash(source, copy):
    digest = hashlib.sha256()
    with source.open("rb") as original, copy.open("xb") as snapshot:
        for block in iter(lambda: original.read(1024 * 1024), b""):
            digest.update(block)
            snapshot.write(block)
    return digest.hexdigest()


def expose(cached, output):
    try:
        os.link(cached, output)
    except OSError:
        shutil.copyfile(cached, output)
    try:
        os.utime(cached, None)
    except OSError:
        pass


def trim_cache(cache):
    entries = []
    for entry in cache.glob(CACHE_PREFIX + "*.tif"):
        digest = entry.stem.removeprefix(CACHE_PREFIX)
        if len(digest) != 64 or any(c not in "0123456789abcdef" for c in digest):
            continue
        try:
            entries.append((entry.stat().st_mtime_ns, entry))
        except FileNotFoundError:
            continue
    for _, entry in sorted(entries, reverse=True)[CACHE_LIMIT:]:
        try:
            entry.unlink(missing_ok=True)
        except OSError:
            pass  # A different viewer process may still be opening the entry.


def spp_is_open():
    # SPP's separate FileConverter uses shared IPC. Leave an interactive SPP
    # session alone, and only start a cold export when that renderer is free.
    access = win32con.PROCESS_QUERY_INFORMATION | win32con.PROCESS_VM_READ
    for pid in win32process.EnumProcesses():
        try:
            process = win32api.OpenProcess(access, False, pid)
            try:
                name = Path(win32process.GetModuleFileNameEx(process, 0)).name.casefold()
            finally:
                process.Close()
        except pywintypes.error:
            continue
        if name.startswith("sigma_photopro6") or name == "fileconverter.exe":
            return True
    return False


def main(sigma, source, output):
    version = win32api.GetFileVersionInfo(str(sigma), "\\")
    if (version["FileVersionMS"], version["FileVersionLS"]) != (6 << 16 | 10, 7527):
        raise RuntimeError("Expected SIGMA Photo Pro 6.10.0.7527")

    # Copy to private storage so SPP can never modify the user's source X3F.
    job = output.parent
    input_dir = job / "input"
    input_dir.mkdir()
    private_source = input_dir / INPUT_NAME
    key = copy_and_hash(source, private_source)
    cache = job.parent
    cached = cache / (CACHE_PREFIX + key + ".tif")
    try:
        expose(cached, output)
        return
    except FileNotFoundError:
        pass

    mutex = win32event.CreateMutex(None, False, r"Local\YaivSppDp2Quattro610")
    try:
        state = win32event.WaitForSingleObject(mutex, 120000)
        if state not in (win32event.WAIT_OBJECT_0, win32event.WAIT_ABANDONED):
            raise TimeoutError("SPP renderer is busy")
        try:
            # A different viewer may have generated our image while we queued.
            try:
                expose(cached, output)
                return
            except FileNotFoundError:
                pass
            if spp_is_open():
                raise RuntimeError("Close the interactive SPP session before starting an uncached export")
            out_dir = job / "out"
            out_dir.mkdir()
            rendered = out_dir / TIFF_NAME
            render(sigma, private_source, rendered)
            # Keep a link for this decode while the reusable entry is published.
            expose(rendered, output)
            try:
                os.replace(rendered, cached)
                trim_cache(cache)
            except OSError:
                pass
        finally:
            win32event.ReleaseMutex(mutex)
    finally:
        mutex.Close()


if __name__ == "__main__":
    sigma, source, output = (Path(value) for value in sys.argv[1:])
    try:
        main(sigma, source, output)
    except Exception as error:
        # With no console, retain only the most recent worker error for diagnosis.
        try:
            report = output.parent / "error.txt"
            message = f"{type(error).__name__}: {error}\n"
            report.write_text(message, encoding="utf-8")
            os.replace(report, output.parent.parent / "last-error.txt")
        except OSError:
            pass
        raise
