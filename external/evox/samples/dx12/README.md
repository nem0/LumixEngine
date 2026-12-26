# Evox DX12 clear example

This Windows x64 sample opens a window, creates a D3D12 device and swapchain, and clears the back buffer to dark blue every frame. It is written entirely in Evox, with no handwritten C or C++. Close the window or press Esc to exit.

Build `external/evox` with `build.bat`, then run this directory's `build.bat`. No C compiler or Windows SDK is needed. Run `build/dx12_sample.exe`. A D3D12-capable adapter and driver are required.

`evoxc build` builds the program with the RAD linker. The generated program does not use the Evox VM or runtime.

Notes:

- COM interfaces are declared as `extern struct` vtables. Only the used methods are typed, and `_pad` arrays skip the rest. Their sizes and the method signatures are not checked against the Windows SDK headers.
- COM methods that return a struct, such as `GetCPUDescriptorHandleForHeapStart`, take a pointer to the result as the second argument.
- The window can't be resized and only one frame is in flight.
