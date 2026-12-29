"""Exercise a localized pack with mixed-case filenames and base-pack overrides."""

from pathlib import Path
import struct
import subprocess

import pytest

import corpus
import synthetic


@pytest.fixture(scope="module")
def app() -> Path:
    candidates = [
        path
        for directory in corpus.tool_directories()
        if (path := directory / "engine" / "app" / "imperivm").is_file()
    ]
    if not candidates:
        pytest.skip("the app is not built")
    return max(candidates, key=lambda path: path.stat().st_mtime)


def test_language_pack_overrides_a_base_resource(app: Path, tmp_path: Path):
    game = tmp_path / "game"
    packs = game / "Packs"
    local = game / "Local"
    packs.mkdir(parents=True)
    local.mkdir()
    (game / "rle.mmp").write_bytes(b"\0")
    (game / "settings.ini").write_bytes(b"[Language]\nDefault=Spanish\n")

    table_path = r"CURRENTLANG\GAME.LOC.XML"
    first = b'<translationtableentry text="one" result="uno"/>'
    second = b'<translationtableentry text="two" result="dos"/>'
    (packs / "data.pak").write_bytes(synthetic.build_pack([
        (table_path, b"<translationtable>" + first + b"</translationtable>"),
    ]))
    language_pack = local / "spanish.pak"
    language_pack.write_bytes(synthetic.build_pack([
        (table_path, b"<translationtable>" + first + second + b"</translationtable>"),
    ]))
    english_pack = local / "english.pak"
    english_pack.write_bytes(synthetic.build_pack([
        (table_path, b'<translationtable><translationtableentry text="one" result="one"/></translationtable>'),
    ]))
    user_dir = tmp_path / "user"
    user_dir.mkdir()
    (user_dir / "settings.ini").write_text("[Options]\nTextLanguage=English\n", encoding="ascii")

    result = subprocess.run(
        [str(app), "--headless", "--game", str(game), "--user-dir", str(user_dir),
         "--width", "640", "--height", "480", "--frames", "1"],
        capture_output=True, text=True, timeout=30,
    )
    assert result.returncode == 0, result.stdout + result.stderr
    assert f"Spanish ({language_pack}), 2 translations" in result.stdout
    assert "text language: English (1 translations)" in result.stdout


def test_default_english_language_pack_can_be_lzis_wrapped(app: Path, tmp_path: Path):
    game = tmp_path / "game"
    packs = game / "Packs"
    local = game / "Local"
    packs.mkdir(parents=True)
    local.mkdir()
    (game / "rle.mmp").write_bytes(b"\0")
    (packs / "data.pak").write_bytes(synthetic.build_pack([]))

    table_path = r"CURRENTLANG\TRANSLATION.LOC.XML"
    translation = b'<translationtableentry text="one" result="uno"/>'
    translation_table = b"<translationtable>" + translation + b"</translationtable>"
    archive = synthetic.build_pack([
        (table_path, translation_table),
        (r"ZZZ\FILLER.BIN", b"\0" * 2048),
    ])
    data_start = 0x28 + struct.unpack_from("<I", archive, 36)[0]
    filler_start = data_start + len(translation_table)
    tokens = [("lit", byte) for byte in archive[:filler_start + 1]]
    remaining = len(archive) - len(tokens)
    while remaining:
        length = min(258, remaining)
        tokens.append(("match", length, 1))
        remaining -= length
    chunk = synthetic.compressed_chunk(tokens)
    language_pack = local / "english.pak"
    language_pack.write_bytes(synthetic.build_lzis(
        [chunk], chunk_size=len(archive),
    ))

    result = subprocess.run(
        [str(app), "--headless", "--game", str(game), "--user-dir", str(tmp_path / "user"),
         "--width", "640", "--height", "480", "--frames", "1"],
        capture_output=True, text=True, timeout=30,
    )
    assert result.returncode == 0, result.stdout + result.stderr
    assert f"English ({language_pack}), 1 translations" in result.stdout


def test_oversized_default_english_lzis_pack_reports_the_limit(app: Path, tmp_path: Path):
    game = tmp_path / "game"
    (game / "Packs").mkdir(parents=True)
    (game / "Local").mkdir()
    (game / "rle.mmp").write_bytes(b"\0")
    (game / "Packs" / "data.pak").write_bytes(synthetic.build_pack([]))
    language_pack = game / "Local" / "english.pak"
    language_pack.write_bytes(
        b"LZIS" + struct.pack("<II", 512 * 1024 * 1024 + 1, 32768) + b"\x02\x00"
    )

    result = subprocess.run(
        [str(app), "--headless", "--game", str(game), "--user-dir", str(tmp_path / "user"),
         "--width", "640", "--height", "480", "--frames", "1"],
        capture_output=True, text=True, timeout=30,
    )
    assert result.returncode == 0, result.stdout + result.stderr
    assert f"cannot mount {language_pack}: LZIS output exceeds the 512 MiB pack limit" in result.stdout
