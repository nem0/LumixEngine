# Evox WinAPI window example

This Windows x64 sample opens a window with text in it, written entirely in Evox. There is no handwritten C or C++: `std:os` opens the window and reports its events, and `winapi.evox` declares the few Win32 functions it needs to draw. Close the window or press Esc to exit.

Build `external/evox` with `build.bat`, then run this directory's `build.bat`. No C compiler or Windows SDK is needed. Run `build/winapi_sample.exe`.

`evoxc build` builds the program with the RAD linker. The generated program does not use the Evox VM or runtime.

Notes:

- Win32 headers are not imported. `extern struct` and `extern fn` declarations must match the native definitions exactly.
- The window class, window procedure and message loop are in [`std/os/windows.evox`](../../std/os/windows.evox).
- While the window is being resized its contents are blank, and are drawn when the mouse button is released.
