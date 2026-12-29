"""Click through the older menu layouts against a locally installed game."""

import re
import subprocess
from pathlib import Path
import xml.etree.ElementTree as ET

import pytest

import corpus
from conftest import requires_game
from imperivm.formats.pak import PackFile

pytestmark = requires_game


def test_legacy_setup_can_start_a_match_after_cancelling_dialogs(game_dir: Path, tmp_path: Path):
    scenario = "Scenarios/Golden land.BFHP"
    if not (game_dir / scenario).is_file():
        pytest.skip("the older scenario corpus is not installed")
    apps = [
        app
        for build in corpus.tool_directories()
        if (app := build / "engine" / "app" / "imperivm").is_file()
    ]
    if not apps:
        pytest.skip("the app is not built")
    app = max(apps, key=lambda path: path.stat().st_mtime)
    script = (
        "wait:2;press:LoadGame;wait:4;press:CancelBtn;wait:4;"
        "press:Adventure;wait:4;press:Cancel;wait:4;"
        "press:SinglePlayer;wait:4;press:Settings;wait:4;press:CG.List.ScrollDown;wheel:600,220,-3;wait:4;press:CG.List@5;wait:4;press:OK;wait:5;"
        "press:Settings;wait:4;press:NoFogCB;wait:4;press:Cancel;wait:4;press:Start;"
        "wait:24;key:F10;wait:4;press:LoadGame;wait:4;press:CancelBtn;wait:4;press:Close"
    )
    shot = tmp_path / "match.png"
    result = subprocess.run(
        [str(app), "--headless", "--game", str(game_dir), "--user-dir", str(tmp_path / "user"),
         "--width", "1024", "--height", "768", "--frames", "160", "--input", script,
         "--screenshot", str(shot)],
        capture_output=True, text=True, timeout=45,
    )
    out = result.stdout + result.stderr
    assert result.returncode == 0, out
    assert f"map:      {scenario}" in out, out
    assert "fog on" in out, out
    assert "input: no open dialog" not in out, out
    assert "screen would not load" not in out, out
    assert "interface: no skin" not in out, out
    assert re.search(r"screenshot: .* at turn [1-9]\d*", out), out
    assert shot.is_file()


@pytest.mark.parametrize("language", ["Spanish", "English"])
def test_front_menu_opens_with_installed_text_language(language: str, game_dir: Path, tmp_path: Path):
    local = game_dir / "Local"
    if not local.is_dir():
        pytest.skip("the Local language-pack directory is not installed")
    language_pack = next(
        (path for path in local.iterdir()
         if path.name.casefold() == f"{language}.pak".casefold()),
        None,
    )
    if language_pack is None:
        pytest.skip(f"the {language} language pack is not installed")
    if language == "Spanish":
        table = ET.fromstring(PackFile(language_pack).read(r"CURRENTLANG\GAME.LOC.XML"))
        entries = {entry.get("text"): entry.get("result")
                   for entry in table.iter("translationtableentry")}
        assert entries.get("Credits@MainMenu Params:Credits") == "Créditos"

    apps = [
        app
        for build in corpus.tool_directories()
        if (app := build / "engine" / "app" / "imperivm").is_file()
    ]
    if not apps:
        pytest.skip("the app is not built")
    app = max(apps, key=lambda path: path.stat().st_mtime)
    user_dir = tmp_path / language
    result = subprocess.run(
        [str(app), "--headless", "--game", str(game_dir), "--user-dir", str(user_dir),
         "--language", language, "--width", "1024", "--height", "768", "--frames", "2"],
        capture_output=True, text=True, timeout=45,
    )
    out = result.stdout + result.stderr
    assert result.returncode == 0, out
    assert f"text language: {language} (" in out, out
    assert re.search(r"^front:\s+\d+ menu\(s\) open$", out, re.M), out
    assert "screen would not load" not in out, out
