"""The zoom map's ground, in the app: the roads are drawn on it.

Playtest report #20: roads did not show on the zoom map (Space). It coloured
each cell by the mean of one texture -- the base, replaced only by a layer
holding all four of the cell's corners -- and a road one vertex wide never
holds four, so the roads the settlement templates lay on Crossroads (layers
7 and 19, 2,248 vertices) came out as the ground under them. The original
composes the zoom map as it composes the ground, every layer at a corner
through its mask, from `Minimap.pak`'s own tiles (0x006186a0, see
`core/world/zoom_ground.hpp`); `engine/tests/test_zoom_ground.cpp` pins the
rule on synthetic cells, and this checks it on a shipped map.

The app prints a `zoom map:` line when it composes the picture: its size, the
minimap tiles and masks that loaded, and the pixels at least half road. Every
app run here is headless (`conftest.py` sets `IMPERIVM_HEADLESS=1`).
"""

from __future__ import annotations

import re
import subprocess
from pathlib import Path

import pytest

import corpus
from conftest import requires_game
from imperivm import png

pytestmark = requires_game

CROSSROADS = "Scenarios/Crossroads.BFHP"
GOLDEN_LAND = "Scenarios/Golden land.BFHP"
ARENA = "Scenarios/Arena of Sorrow.BFHP"
NUMANTIA = "Adventures/Numantia.BFHP"
ZOOM = re.compile(
    r"^zoom map:\s+(\d+)x(\d+) at 1/(\d+), (\d+) tiles, (\d+) masks, (\d+) pixels of road$",
    re.MULTILINE,
)


@pytest.fixture(scope="module")
def app() -> Path:
    candidates = [
        path
        for directory in corpus.tool_directories()
        if (path := directory / "engine" / "app" / "imperivm").is_file()
    ]
    if not candidates:
        pytest.skip("the app is not built")
    return max(candidates, key=lambda p: p.stat().st_mtime)


def test_the_roads_are_drawn_on_the_zoom_map(app, game_dir):
    if not (game_dir / CROSSROADS).is_file():
        pytest.skip(f"{CROSSROADS} is not in this installation")
    done = subprocess.run(
        [str(app), "--game", str(game_dir), "--map", CROSSROADS, "--play",
         "--width", "1100", "--height", "850", "--input", "wait:5;key:Space;wait:5",
         "--frames", "20"],
        capture_output=True, text=True, timeout=300,
    )
    out = done.stdout + done.stderr
    assert done.returncode == 0, out[-2000:]
    zoom = ZOOM.search(done.stdout)
    assert zoom, out[-2000:]
    width, height, divisor, tiles, masks, road = map(int, zoom.groups())
    # A 16,384-unit map at a sixteenth.
    assert (width, height, divisor) == (1024, 736, 16)
    # Every layer's minimap tile ships but the waves' (10), which names a
    # `%season%/waves.bmp` that is not in the pack; and the fourteen C and
    # fourteen D masks.
    assert tiles == 40
    assert masks == 28
    # 26,035 pixels when this was written: a road vertex is about 11.5 of
    # them at this scale, and the old rule drew a road only in a cell it
    # wholly covered.
    assert road > 13000


def test_overview_draws_ownership_and_tracks_supply_changes(app, game_dir, tmp_path):
    if not (game_dir / GOLDEN_LAND).is_file():
        pytest.skip(f"{GOLDEN_LAND} is not in this installation")

    before, sending, after = (tmp_path / f"{name}.png" for name in ("before", "sending", "after"))
    # Golden Land's player-one village and castle fitted between the HUD bars
    # in a 1100 x 850 display. Fog stays enabled.
    village = (247, 122)
    castle = (176, 190)
    script = (
        f"wait:8;key:Space;wait:4;shot:{before};"
        f"click:{village[0]},{village[1]};wait:6;"
        f"rclick:{castle[0]},{castle[1]};move:500,400;wait:65;shot:{sending};"
        f"click:437,821;wait:55;shot:{after}"
    )
    done = subprocess.run(
        [str(app), "--headless", "--game", str(game_dir), "--map", GOLDEN_LAND, "--play",
         "--player", "0", "--user-dir", str(tmp_path / "user"),
         "--width", "1100", "--height", "850", "--frames", "210", "--input", script],
        capture_output=True, text=True, timeout=45,
    )
    out = done.stdout + done.stderr
    assert done.returncode == 0, out
    assert "order: 1 issued" in out, out
    assert "command: stoptribute issued" in out, out

    def rgb(image: png.Image, x: int, y: int) -> bytes:
        start = (y * image.width + x) * image.channels
        return image.pixels[start:start + 3]

    initial = png.read(before)
    def owner_red(pixel: bytes) -> bool:
        red, green, blue = pixel
        return red >= 145 and red >= 2 * max(green, blue)

    for centre_x, centre_y in (castle, village):
        assert sum(
            owner_red(rgb(initial, x, y))
            for x in range(centre_x - 35, centre_x + 36)
            for y in range(centre_y - 30, centre_y + 31)
        ) > 15
    assert rgb(initial, 4, 220) == rgb(initial, 540, 500)
    assert rgb(initial, 4, 20) != rgb(initial, 4, 220)
    assert rgb(initial, 4, 824) != rgb(initial, 4, 220)

    def route_columns(file: Path) -> set[int]:
        image = png.read(file)
        ink = bytes((20, 18, 14))
        return {
            x for x in range(199, 224)
            if any(rgb(image, x, y) == ink for y in range(143, 174))
        }

    assert not route_columns(before)
    assert 6 <= len(route_columns(sending)) < 24
    assert not route_columns(after)


def test_overview_targets_castle_listed_after_its_walls(app, game_dir, tmp_path):
    if not (game_dir / ARENA).is_file():
        pytest.skip(f"{ARENA} is not in this installation")

    # The declared town hall is at (3131, 2543). This settlement lists a
    # tower and wall pieces before it in the object list.
    done = subprocess.run(
        [str(app), "--headless", "--game", str(game_dir), "--map", ARENA, "--play",
         "--player", "0", "--user-dir", str(tmp_path / "user"),
         "--width", "1100", "--height", "850", "--frames", "92",
         "--input", "wait:8;key:Space;wait:4;click:123,113;wait:6;key:T;wait:5;"
                    "click:241,190"],
        capture_output=True, text=True, timeout=45,
    )
    out = done.stdout + done.stderr
    assert done.returncode == 0, out
    assert "command: tribute issued at the target" in out, out


def test_overview_hides_ai_supply_arrows_even_without_fog(app, game_dir, tmp_path):
    if not (game_dir / ARENA).is_file():
        pytest.skip(f"{ARENA} is not in this installation")
    screenshot = tmp_path / "overview.png"
    done = subprocess.run(
        [str(app), "--headless", "--game", str(game_dir), "--map", ARENA, "--play",
         "--player", "0", "--no-fog", "--user-dir", str(tmp_path / "user"),
         "--width", "1100", "--height", "850", "--frames", "100",
         "--input", f"wait:8;key:Space;wait:75;shot:{screenshot}"],
        capture_output=True, text=True, timeout=45,
    )
    assert done.returncode == 0, done.stderr
    image = png.read(screenshot)
    stride = image.width * image.channels
    route_ink = bytes((20, 18, 14))
    ink_pixels = set()
    for y in range(80, 794):
        for x in range(image.width):
            offset = y * stride + x * image.channels
            if image.pixels[offset:offset + 3] == route_ink:
                ink_pixels.add((x, y))
    # Terrain may contain individual matches. A route draws solid 3x3 dots.
    assert not any(
        all((x + dx, y + dy) in ink_pixels for dx in range(3) for dy in range(3))
        for x, y in ink_pixels
    )


def test_overview_shows_both_armies_in_player_colours(app, game_dir, tmp_path):
    if not (game_dir / NUMANTIA).is_file():
        pytest.skip(f"{NUMANTIA} is not in this installation")

    screenshot = tmp_path / "armies.png"
    done = subprocess.run(
        [str(app), "--headless", "--game", str(game_dir), "--map", NUMANTIA,
         "--play", "--player", "0", "--no-fog", "--user-dir", str(tmp_path / "user"),
         "--width", "1100", "--height", "850", "--frames", "30",
         "--input", f"wait:6;key:P;wait:4;key:Space;wait:4;shot:{screenshot}"],
        capture_output=True, text=True, timeout=45,
    )
    assert done.returncode == 0, done.stderr
    image = png.read(screenshot)
    stride = image.width * image.channels
    pixels = image.pixels[80 * stride:793 * stride]
    colours = [pixels[i:i + 3] for i in range(0, len(pixels), image.channels)]
    assert colours.count(bytes((255, 255, 0))) > 2000
    assert colours.count(bytes((255, 16, 16))) > 850


def test_overview_keeps_selected_troops_and_accepts_successive_orders(app, game_dir, tmp_path):
    if not (game_dir / NUMANTIA).is_file():
        pytest.skip(f"{NUMANTIA} is not in this installation")

    before, after, detail, double = (tmp_path / f"{name}.png" for name in ("before", "after", "detail", "double"))
    script = (
        f"wait:6;select:class:Unit;wait:4;key:Space;wait:5;shot:{before};"
        "rclick:605,469;wait:5;rclick:817,644;wait:6;"
        f"shot:{after};click:605,469;wait:5;shot:{detail};"
        f"key:Space;wait:4;dblclick:817,644;wait:5;shot:{double}"
    )
    done = subprocess.run(
        [str(app), "--headless", "--game", str(game_dir), "--map", NUMANTIA, "--play",
         "--player", "0", "--no-fog", "--user-dir", str(tmp_path / "user"),
         "--width", "1100", "--height", "850", "--frames", "70", "--input", script],
        capture_output=True, text=True, timeout=45,
    )
    assert done.returncode == 0, done.stderr
    orders = re.findall(r"^queue:\s+object (\d+) holds \d+ \| (\w+)", done.stdout, re.M)
    assert len(orders) == 2, done.stdout
    assert orders[0][0] == orders[1][0]
    assert orders[0][1] == "move"
    assert orders[1][1] in ("capture", "attack", "approach"), done.stdout

    def map_margin(path):
        image = png.read(path)
        start = (400 * image.width + 4) * image.channels
        return image.pixels[start:start + 3]

    assert map_margin(before) == map_margin(after)
    assert map_margin(after) != map_margin(detail)
    assert map_margin(after) != map_margin(double)
