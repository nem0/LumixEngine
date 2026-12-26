# Evox Vulkan clear example

This Windows x64 sample opens a window, creates a Vulkan device and swapchain, and clears the swapchain image to dark blue every frame. It is written entirely in Evox, with no handwritten C or C++. Close the window or press Esc to exit.

The Vulkan SDK is not needed. `vulkan-1.dll`, which GPU drivers install, is loaded at run time.

Build `external/evox` with `build.bat`, then run this directory's `build.bat`. No C compiler or Windows SDK is needed. Run `build/vulkan_sample.exe`.

`evoxc build` builds the program with the RAD linker. The generated program does not use the Evox VM or runtime.

Notes:

- Structs, constants and function signatures are declared by hand and are not checked against the Vulkan headers.
- API misuse is not reported by default. With the Vulkan SDK installed, set `VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation` and redirect the output of the sample to a file to see validation messages.
- The window can't be resized and only one frame is in flight. The swapchain is recreated when it becomes out of date, for example after the window was minimized.
