# ImageView

Minimalist Image Viewer. Yes, I know there are a million of these already, none of them are quite what I want.

### Goals

- Minimize application size and system resource usage
- Minimalist, responsive UI
- Flexible user input settings
- Handle most common image file formats
- Run standalone with no installer
- Rotate/flip images
- Can be localized without too much hassle

### Limitations

- Windows only (Windows 7 and newer)
- Cannot edit or mark up images

### Implementation

- Native Win32 APIs
- C++ std library
- WIC for all image load/save operations
- UTF16 exclusively
- D3D11 for drawing
- DirectWrite for text output
- Registry to store settings

### Building

Requires Visual Studio 2022 with the C++ desktop workload, including the "C++ CMake tools for Windows" component (which provides CMake and Ninja), and the Windows 10/11 SDK (for `fxc.exe`).

```
build.cmd                 Debug   -> build\x64-Debug\imageview.exe
build.cmd release         Release -> build\x64-Release\imageview.exe
build.cmd dist            Dist    -> build\x64-Dist\imageview.exe
build.cmd all clean       clean rebuild of all three
```

Use the Dist build for anything you give to other people. It's the Release build with the test automation compiled out. The Debug and Release builds include it (dormant unless switched on, see below), so the tests run against them.

`build.cmd` sets up the MSVC environment itself, so it works from any shell. In a VS developer prompt you can use the presets directly (`cmake --preset x64-Debug`, `cmake --build --preset x64-Debug`), or open the folder in Visual Studio (File > Open > Folder) which picks up `CMakePresets.json`.

CMake options:

- `IMAGEVIEW_AUTOMATION` (default `ON`) - compile in the test automation server (see below). It does nothing unless the `IMAGEVIEW_AUTOMATION` environment variable is set when the app starts. The `x64-Dist` preset (`build.cmd dist`) turns it off.
- `IMAGEVIEW_CODE_ANALYSIS` (default `OFF`) - run MSVC `/analyze` with `imageview.ruleset`

### Test automation

A running instance can be driven and inspected over a named pipe with `tools/ivctl.py` (Python 3, no dependencies):

```
python tools/make_test_images.py          # generate fixtures in build\test_images
python tools/ivctl.py launch --fresh      # start a test instance (Debug build; --release for Release)
python tools/ivctl.py load E:\pics\a.png
python tools/ivctl.py wait_idle
python tools/ivctl.py state               # current file, view rect, selection, cache, folder scan...
python tools/ivctl.py key right           # keys go through the accelerator table
python tools/ivctl.py screenshot out.png  # renders a frame and saves the back buffer
python tools/ivctl.py perf                # cpu time, memory, handles, threads
python tools/ivctl.py help                # everything else
python tools/ivctl.py kill
```

Test instances use a separate settings key (`HKCU\Software\ImageView-Automation`) and window class, so they never touch your real settings or interact with a normal ImageView window, and they don't add files to the shell's Recent Items. `ivctl batch` runs a script of commands (one per line) over a single connection. See `src/automation.h` for the protocol.
