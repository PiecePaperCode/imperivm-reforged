"""Opt-in smoke test for a locally served, data-enabled Emscripten build."""

import argparse
from collections import deque
import re
import sys


SDL_STARTUP_MESSAGES = ("vfs: skipping AdditionalArt.pak (", "gpu: webgl2, swapchain ",
                        "selection rings: no UI\\SELECTIONS\\")

PROBE = r"""
(() => {
    const probe = window.imperivmSmoke = {drawFrames: 0, contextLost: false};
    const requestFrame = window.requestAnimationFrame;
    let frame, lastDrawFrame;
    window.requestAnimationFrame = function (callback) {
        return requestFrame.call(this, function (timestamp) {
            frame = timestamp;
            try {
                return callback.call(this, timestamp);
            } finally {
                frame = undefined;
            }
        });
    };

    if (!window.WebGL2RenderingContext) return;
    const gl = WebGL2RenderingContext.prototype;
    const watched = new WeakSet();
    for (const name of ["drawArrays", "drawArraysInstanced", "drawElements",
                        "drawElementsInstanced", "drawRangeElements", "blitFramebuffer"]) {
        const draw = gl[name];
        gl[name] = function (...args) {
            const result = draw.apply(this, args);
            if (this.canvas !== document.querySelector("#canvas") || this.isContextLost()) {
                return result;
            }
            if (!watched.has(this.canvas)) {
                this.canvas.addEventListener("webglcontextlost", () => { probe.contextLost = true; });
                watched.add(this.canvas);
            }
            if (frame !== undefined && frame !== lastDrawFrame) {
                probe.drawFrames++;
                lastDrawFrame = frame;
            }
            return result;
        };
    }
})();
"""

DISABLE_WEBGL2 = r"""
(() => {
    const getContext = HTMLCanvasElement.prototype.getContext;
    HTMLCanvasElement.prototype.getContext = function (type, ...args) {
        if (String(type).toLowerCase().startsWith("webgl")) return null;
        return Reflect.apply(getContext, this, [type, ...args]);
    };
})();
"""

FAIL_GAME_CANVAS_WEBGL2 = r"""
(() => {
    const getContext = HTMLCanvasElement.prototype.getContext;
    HTMLCanvasElement.prototype.getContext = function (type, ...args) {
        if (this.id === "canvas" && String(type).toLowerCase() === "webgl2") return null;
        return Reflect.apply(getContext, this, [type, ...args]);
    };
})();
"""

STATUS = r"""
() => {
    const canvas = document.querySelector("#canvas");
    const {drawFrames, contextLost} = window.imperivmSmoke;
    const fs = window.Module?.FS;
    let gameMounted = false;
    if (fs) {
        try {
            const entries = new Map(fs.readdir("/game").map(name => [name.toLowerCase(), name]));
            gameMounted = entries.has("packs") && entries.has("rle.mmp") &&
                fs.isDir(fs.stat(`/game/${entries.get("packs")}`).mode) &&
                fs.isFile(fs.stat(`/game/${entries.get("rle.mmp")}`).mode);
        } catch (_) {
            // The preload may still be in progress.
        }
    }
    return {gameMounted, drawFrames, contextLost, canvasReady: !!(canvas?.width && canvas?.height)};
}
"""


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("url", help="HTTP URL for the built imperivm.html")
    parser.add_argument("--timeout", type=int, default=90, help="timeout in seconds (default: 90)")
    parser.add_argument("--headed", action="store_true", help="show the Chromium window")
    parser.add_argument("--chromium-executable", help="use an existing Chromium executable")
    webgl_test = parser.add_mutually_exclusive_group()
    webgl_test.add_argument("--expect-no-webgl", action="store_true",
                            help="verify the unsupported-WebGL message appears before imperivm.js loads")
    webgl_test.add_argument("--expect-canvas-webgl-failure", action="store_true",
                            help="verify a failed SDL context claim on the game canvas is explained")
    parser.add_argument("--expect-screenshot", metavar="PATH",
                        help="require a varied PNG in the browser filesystem at a positive game turn")
    args = parser.parse_args(argv)
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    if args.expect_screenshot and (args.expect_no_webgl or args.expect_canvas_webgl_failure):
        parser.error("--expect-screenshot requires a working WebGL context")

    try:
        from playwright.sync_api import Error, sync_playwright
    except ImportError:
        parser.exit(1, "Install Playwright and its Chromium browser; see docs/engine/platform-support.md.\n")

    errors = []
    console_tail = deque(maxlen=15)
    screenshot_turn = 0
    state = None
    try:
        with sync_playwright() as playwright:
            browser = playwright.chromium.launch(
                executable_path=args.chromium_executable,
                headless=not args.headed,
                args=[] if args.headed else ["--use-angle=swiftshader", "--enable-unsafe-swiftshader"],
            )
            page = browser.new_page()

            def on_console(message):
                nonlocal screenshot_turn
                console_tail.append(f"console {message.type}: {message.text}")
                if message.text.startswith("language:") and "cannot mount" in message.text:
                    errors.append(console_tail[-1])
                expected_canvas_failure = (
                    args.expect_canvas_webgl_failure
                    and "SDL_ClaimWindowForGPUDevice" in message.text
                    and "Could not create webgl context" in message.text
                )
                if (message.type == "error" and not message.text.startswith(SDL_STARTUP_MESSAGES)
                        and not expected_canvas_failure):
                    errors.append(console_tail[-1])
                if args.expect_screenshot and message.text.startswith(f"screenshot: {args.expect_screenshot} ("):
                    turn = re.search(r" at turn (\d+)$", message.text)
                    if turn:
                        screenshot_turn = int(turn[1])

            page.route("**/favicon.ico", lambda route: route.fulfill(status=204))
            page.on("console", on_console)
            page.on("pageerror", lambda error: errors.append(f"page error: {error}"))
            page.on("requestfailed", lambda request: errors.append(f"{request.url}: {request.failure}"))
            page.on("response", lambda response: errors.append(f"HTTP {response.status}: {response.url}")
                    if response.status >= 400 else None)
            runtime_requests = []
            page.on("request", lambda request: runtime_requests.append(request.url)
                    if re.search(r"/imperivm\.js(?:[?#]|$)", request.url) else None)
            if args.expect_no_webgl:
                page.add_init_script(DISABLE_WEBGL2)
            elif args.expect_canvas_webgl_failure:
                page.add_init_script(FAIL_GAME_CANVAS_WEBGL2)
            page.add_init_script(PROBE)
            timeout = args.timeout * 1000
            page.goto(args.url, wait_until="domcontentloaded", timeout=timeout)
            if args.expect_no_webgl or args.expect_canvas_webgl_failure:
                try:
                    page.wait_for_function(
                        "() => { const panel = document.querySelector('#webgl-error'); "
                        "return panel && !panel.hidden; }",
                        timeout=timeout,
                    )
                except Error:
                    if not page.is_closed():
                        print(f"Last browser state: {page.evaluate(STATUS)}", file=sys.stderr)
                    raise
                message = page.locator("#webgl-error").inner_text()
                if "WebGL 2" not in message:
                    errors.append("The browser did not show the WebGL 2 recovery message")
                if args.expect_no_webgl and runtime_requests:
                    errors.append(f"imperivm.js loaded despite unsupported WebGL 2: {runtime_requests}")
                if args.expect_canvas_webgl_failure and not runtime_requests:
                    errors.append("imperivm.js was not requested before the game-canvas failure")
            else:
                try:
                    page.wait_for_function(
                        f"""() => {{
                            const state = ({STATUS})();
                            return state.contextLost ||
                                (state.gameMounted && state.canvasReady && state.drawFrames >= 3);
                        }}""",
                        timeout=timeout,
                    )
                except Error:
                    if not page.is_closed():
                        print(f"Last browser state: {page.evaluate(STATUS)}", file=sys.stderr)
                    raise
                state = page.evaluate(STATUS)
                if state["contextLost"]:
                    errors.append("WebGL2 context lost")
                elif args.expect_screenshot:
                    page.wait_for_function("path => Module.FS.analyzePath(path).exists",
                                           arg=args.expect_screenshot, timeout=timeout)
                    varied = page.evaluate("""async path => {
                        const image = await createImageBitmap(new Blob([Module.FS.readFile(path)],
                                                                       {type: 'image/png'}));
                        const canvas = new OffscreenCanvas(32, 32);
                        const context = canvas.getContext('2d');
                        context.drawImage(image, 0, 0, 32, 32);
                        image.close();
                        const rgba = context.getImageData(0, 0, 32, 32).data;
                        const colors = new Set();
                        for (let i = 0; i < rgba.length; i += 4) {
                            colors.add((rgba[i] << 16) | (rgba[i + 1] << 8) | rgba[i + 2]);
                        }
                        return colors.size >= 16;
                    }""", args.expect_screenshot)
                    if not varied or screenshot_turn <= 0:
                        errors.append(f"Expected a varied screenshot at a positive turn; turn={screenshot_turn}")
            browser.close()
    except Error as error:
        errors.append(str(error))

    if errors:
        print("Browser smoke test failed:", *dict.fromkeys(errors), sep="\n", file=sys.stderr)
        if console_tail:
            print("Recent console output:", *console_tail, sep="\n", file=sys.stderr)
        return 1

    if args.expect_no_webgl:
        print("Browser smoke passed: unsupported WebGL 2 was explained before imperivm.js loaded.")
    elif args.expect_canvas_webgl_failure:
        print("Browser smoke passed: failed game-canvas WebGL 2 creation was explained.")
    else:
        print(f"Browser smoke passed: /game mounted; WebGL2 drew in {state['drawFrames']} distinct frames.")
    if args.expect_screenshot:
        print(f"Verified varied screenshot pixels at simulation turn {screenshot_turn}.")
    return 0


if __name__ == "__main__":
    sys.exit(main())