# Platform support

## Native desktop

The SDL3 application targets Linux, macOS, and Windows. It needs CMake 3.24+, a C++20
compiler, and SDL3's CMake package:

```
cmake -S . -B build-native
cmake --build build-native --config RelWithDebInfo
ctest --test-dir build-native -C RelWithDebInfo --output-on-failure
```

The renderer uses SDL3's GPU API and the shipped SPIR-V and MSL shaders. Linux and Windows
use Vulkan through SDL; macOS uses Metal. D3D12 has no DXIL shaders in this project, so it is
not a backend yet. The CI native-app matrix is configured to build the SDL-backed executable
and run the engine tests on all three desktop systems. Running the game requires a separate
installation of the original data; it is not part of the build.

New installations start windowed. The Options dialog stores fullscreen mode in the engine's
user `settings.ini`; `--fullscreen` and `--windowed` override that preference at startup, and
F11 toggles fullscreen for the current session. Resolution positions 0–7 keep their original
meaning; widescreen, ultrawide, and 4K sizes are appended. A window is limited to the active
display's usable area without changing the saved resolution choice. In map view, moving the
pointer to a focused window edge pans the camera; edge panning stops when a menu is open or the
map editor is active.

## Browser build (experimental)

The browser target uses SDL3 and requires WebGL 2. It runs on the browser's animation loop
rather than the native SDL GPU backends. The native CI matrix does not verify the web build.
With an activated Emscripten SDK that provides the SDL3 port (`emcmake`, `emcc`;
tested with 4.0.23), configure and build the HTML target from the repository root:

```sh
emcmake cmake -S . -B build-web -DCMAKE_BUILD_TYPE=Release \
  -DIMPERIVM_BUILD_TESTS=OFF -DIMPERIVM_BUILD_TOOLS=OFF
cmake --build build-web --target imperivm --parallel
```

This build emits `build-web/engine/app/imperivm.html` and its JavaScript and Wasm sidecars.
The HTML entry page first probes WebGL 2 before requesting the game runtime or any preloaded
data. If that probe succeeds but SDL cannot create a context on the game canvas, the page
shows the same recovery guidance instead of leaving a blank screen. The probe context is
released before SDL initializes its own canvas context.
By default it does **not** package game data, so the app cannot open the game. For a local
playable build, use a separate build directory and explicitly point at an installation you
own, with `Packs/` and `rle.mmp` directly under its root:

```sh
emcmake cmake -S . -B build-web-private -DCMAKE_BUILD_TYPE=Release \
  -DIMPERIVM_BUILD_TESTS=OFF -DIMPERIVM_BUILD_TOOLS=OFF \
  -DIMPERIVM_WEB_GAME_DIR='/absolute/path/to/private game installation'
cmake --build build-web-private --target imperivm --parallel
```

Emscripten packs the supplied directory into `imperivm.data`, mounts it at `/game`, and
supplies `--game /game` to the app. Use a private copy containing only the files you intend
to preload; remove personal saves, profiles, or other unrelated files before building.
Keep the installation and private build outputs out of version control. Do not publish
the generated `.data` file or serve the data-enabled build publicly: anyone who can load
it can download the original assets. Use a fresh build directory for data-free artifacts
so an old `.data` file is not accidentally shipped.

To launch a map instead of the front menu, add this option to the same configure command
and rebuild. Each argument is a separate JSON string, so a path with spaces is one token:

```sh
'-DIMPERIVM_WEB_ARGS=["--map","Scenarios/Crossroads.BFHP","--play"]'
```

The map must exist in that installation. Set `-DIMPERIVM_WEB_ARGS='[]'` to clear the cached
arguments. The data package can be several hundred megabytes and must finish loading before
the game starts. Browser builds use an in-memory filesystem; saves and settings are not
persisted across reloads. Click the canvas to focus it for mouse and keyboard input. A browser
may reserve keys such as F11 or block fullscreen and audio until a user gesture.

Serve the output directory over localhost HTTP, not `file://`. Keep the HTML, JavaScript,
Wasm, and private `.data` together:

```sh
python3 -m http.server 8000 --bind 127.0.0.1 --directory build-web-private/engine/app
```

Open <http://127.0.0.1:8000/imperivm.html>. Wait for the private data package to finish
loading. If the page reports that WebGL 2 is unavailable, enable “Use graphics acceleration
when available” in Chromium at `chrome://settings/system`, relaunch, and check `chrome://gpu`
for driver or WebGL errors. For a local diagnostic only, start a separate Chromium instance
with software WebGL enabled; it is slower and is not a recommended everyday browser setting:

```sh
chromium --user-data-dir="$(mktemp -d)" --use-angle=swiftshader \
  --enable-unsafe-swiftshader http://127.0.0.1:8000/imperivm.html
```

To smoke-test startup on the same URL, install Playwright and its Chromium in a local Python
environment, then run this opt-in harness from a second terminal:

```sh
python3 -m pip install playwright
python3 -m playwright install chromium
python3 tests/browser_smoke.py http://127.0.0.1:8000/imperivm.html
```

The harness requires a data-enabled build for the normal game smoke. It checks that the game
files are mounted and that the canvas receives WebGL 2 draw calls in at least three distinct
animation frames. It also reports load failures and browser errors. Use `--expect-no-webgl`
to simulate a browser with WebGL 2 disabled and verify that the runtime is not requested, or
`--expect-canvas-webgl-failure` to simulate SDL failing to claim the game canvas after a
successful probe. Pass `--headed` to see the window or `--timeout 180` to allow more time for
a large package. To try a system Chromium instead of installing Playwright's browser, pass
`--chromium-executable /path/to/chromium`.

For a gameplay smoke test, build with a map from your installation and add
`"--frames","60","--screenshot","/web-smoke.png"` to `IMPERIVM_WEB_ARGS`. Run the same
harness with `--expect-screenshot /web-smoke.png` to check that the screenshot has varied
pixels and was taken after the simulation advanced. This was tested with Imperivm II's
`Scenarios/Arena of Sorrow.BFHP` in Chromium.

## Multiplayer status

The native multiplayer library uses UDP and is deliberately omitted from Emscripten builds;
there is no browser transport or server backend in this repository. The deterministic turn
protocol and simulation in `engine/core` can remain shared, but browser multiplayer needs a
replacement transport. One possible design is WebRTC data channels with a signaling service
and a server relay; the relay, peer lifecycle, and server
responsibilities still need to be designed and implemented. A release-quality web milestone
must build the actual game and verify two browser clients can join the same server-hosted
session, exchange turns, and stay deterministic.