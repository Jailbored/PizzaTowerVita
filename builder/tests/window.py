"""Drives the Windows builder as a player would: its console window and its folder windows. Run it
from its own unpacked folder; all input goes straight to that program's windows.

usage: from window import Builder   (see main() for an example)
       python builder/tests/window.py <PizzaTowerBuilder.exe> <game folder> <folder to save to>
"""
import ctypes
import subprocess
import sys
import time
from ctypes import wintypes as w

k = ctypes.WinDLL('kernel32', use_last_error=True)
u = ctypes.WinDLL('user32', use_last_error=True)
k.CreateFileW.restype = w.HANDLE
u.SendMessageW.argtypes = [w.HWND, w.UINT, w.WPARAM, w.LPARAM]
u.PostMessageW.argtypes = [w.HWND, w.UINT, w.WPARAM, w.LPARAM]
u.GetDlgItem.argtypes = [w.HWND, ctypes.c_int]
u.GetDlgItem.restype = w.HWND
ENUM = ctypes.WINFUNCTYPE(w.BOOL, w.HWND, w.LPARAM)


class KEY(ctypes.Structure):
    _fields_ = [('type', w.WORD), ('pad', w.WORD), ('down', w.BOOL), ('repeat', w.WORD), ('vk', w.WORD), ('scan', w.WORD),
                ('char', w.WCHAR), ('state', w.DWORD)]


class INFO(ctypes.Structure):
    _fields_ = [('size', w._COORD), ('cursor', w._COORD), ('attr', w.WORD), ('win', w.SMALL_RECT), ('max', w._COORD)]


class Builder:
    def __init__(self, exe, *args):
        self.p = subprocess.Popen([exe, *args], creationflags=subprocess.CREATE_NEW_CONSOLE)
        time.sleep(1)

    def _console(self, name, fn):
        """runs fn with a handle to the program's console (CONIN$ or CONOUT$)"""
        k.FreeConsole()
        if not k.AttachConsole(self.p.pid):
            return None
        h = w.HANDLE(k.CreateFileW(name, 0xC0000000, 3, None, 3, 0, None))
        try:
            return fn(h)
        finally:
            k.CloseHandle(h)
            k.FreeConsole()

    def text(self):
        def read(h):
            i = INFO()
            k.GetConsoleScreenBufferInfo(h, ctypes.byref(i))
            n = i.size.X * (i.cursor.Y + 1)
            buf, got = ctypes.create_unicode_buffer(n + 1), w.DWORD()
            k.ReadConsoleOutputCharacterW(h, buf, n, w._COORD(0, 0), ctypes.byref(got))
            s = buf[:got.value]
            return '\n'.join(s[j:j + i.size.X].rstrip() for j in range(0, len(s), i.size.X))
        return self._console('CONOUT$', read) or ''

    def type(self, s):
        def write(h):
            for c in s + '\r':
                for down in (1, 0):
                    e = KEY(1, 0, down, 1, 13 if c == '\r' else 0, 0, c, 0)
                    k.WriteConsoleInputW(h, ctypes.byref(e), 1, ctypes.byref(w.DWORD()))
        self._console('CONIN$', write)

    def wait(self, s, seconds=20):
        """until the window shows s"""
        for _ in range(int(seconds * 5)):
            if s in self.text():
                return True
            if self.p.poll() is not None:
                return False
            time.sleep(0.2)
        return False

    def dialog(self, seconds=20):
        """the folder window, when it is open"""
        for _ in range(int(seconds * 5)):
            found = []

            def look(h, _):
                pid, cls = w.DWORD(), ctypes.create_unicode_buffer(32)
                u.GetWindowThreadProcessId(h, ctypes.byref(pid))
                u.GetClassNameW(h, cls, 32)
                if pid.value == self.p.pid and cls.value == '#32770' and u.IsWindowVisible(h):
                    found.append(h)
                return True
            u.EnumWindows(ENUM(look), 0)
            if found:
                time.sleep(1)
                return found[0]
            time.sleep(0.2)

    def pick(self, folder):
        """chooses folder in the folder window; None: cancels it. Returns its title."""
        d = self.dialog()
        title = ctypes.create_unicode_buffer(200)
        u.GetWindowTextW(d, title, 200)
        if folder is None:
            u.PostMessageW(d, 0x0111, 2, 0)      # WM_COMMAND, IDCANCEL
        else:
            text = ctypes.create_unicode_buffer(folder)
            for i in range(8):                   # the first click may only open the typed folder
                if u.IsWindow(d) and u.IsWindowVisible(d):
                    if i % 2 == 0:
                        u.SendMessageW(u.GetDlgItem(d, 1152), 0x000C, 0, ctypes.addressof(text))   # WM_SETTEXT, "Folder:"
                    u.PostMessageW(u.GetDlgItem(d, 1), 0x00F5, 0, 0)     # BM_CLICK, "Select Folder"
                    time.sleep(1.2)
        time.sleep(1)
        return title.value

    def close_window(self):
        """the X of the console window"""
        k.FreeConsole()
        k.AttachConsole(self.p.pid)
        k.GetConsoleWindow.restype = w.HWND
        h = k.GetConsoleWindow()
        k.FreeConsole()
        u.PostMessageW(h, 0x0010, 0, 0)


def main():
    exe, game, out = sys.argv[1:4]
    b = Builder(exe)
    log = []
    if b.wait('type N', 3):
        log.append(b.text())
        b.type('n')
    log.append('[%s]' % b.pick(None))
    log.append('cancel is fine: %s' % b.wait('No folder was chosen'))
    b.type('')
    b.pick(out)
    log.append('wrong folder is said: %s' % b.wait('no data.win in that folder'))
    b.type('')
    b.pick(game)
    log.append('started: %s' % b.wait('% done'))
    log.append('done: %s' % b.wait('Choose where to save', 900))
    log.append('[%s]' % b.pick(game))
    log.append('not into the game: %s' % b.wait('the folder of the game itself'))
    b.type('')
    b.pick(out)
    log.append('saved: %s' % b.wait('Press Enter to close', 120))
    log.append(b.text())
    b.type('')
    log.append('exit code %s' % b.p.wait(20))
    with open(1, 'w', encoding='utf-8', closefd=False) as f:
        f.write('\n'.join(log) + '\n')


if __name__ == '__main__':
    main()
