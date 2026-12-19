"""Build a local UI skin from the supported installed game (UnityPy 1.25.4)."""
import argparse
import hashlib
import pathlib
import re
import struct

import UnityPy

SPRITES = (
    "Button_Gray", "Button_Yellow", "Slot4", "Slot4_bold",
    "Slot Default Outline Bold", "Check Mark", "Icon_SystemBack",
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--game-dir", required=True, type=pathlib.Path)
    parser.add_argument("--output", required=True, type=pathlib.Path)
    args = parser.parse_args()
    profile = (pathlib.Path(__file__).resolve().parents[1] / "src/profile.h").read_text(encoding="utf-8")
    expected = re.search(r'AssemblySha256\[\] = L"([a-f0-9]+)"', profile)[1]
    assert hashlib.sha256((args.game_dir / "GameAssembly.dll").read_bytes()).hexdigest() == expected
    game_data = args.game_dir / "dungeonslasher_Data"
    env = UnityPy.load(str(game_data / "data.unity3d"))
    sprites, font = {}, None
    for obj in env.objects:
        if obj.type.name not in ("Sprite", "Font"):
            continue
        data = obj.read()
        if obj.type.name == "Sprite" and data.m_Name in SPRITES:
            assert data.m_Name not in sprites, f"Ambiguous sprite: {data.m_Name}"
            image = data.image.convert("RGBA")
            border = data.m_Border
            sprites[data.m_Name] = (image, (border.x, border.y, border.z, border.w))
        elif obj.type.name == "Font" and data.m_Name == "NotoSansCJKkr-Medium":
            font = bytes(data.m_FontData)
    if not font:
        # Build 27407304 ships the CJK font as a separate Addressables bundle.
        bundles = game_data / "StreamingAssets/aa/StandaloneWindows64"
        candidates = list(bundles.glob("fonts_assets_fonts_notosanscjkkr-mediumsdf_*.bundle"))
        if len(candidates) != 1:
            raise ValueError(f"Expected one native CJK font bundle, found {len(candidates)}")
        for obj in UnityPy.load(str(candidates[0])).objects:
            if obj.type.name == "Font":
                data = obj.read()
                if data.m_Name == "NotoSansCJKkr-Medium":
                    font = bytes(data.m_FontData)
                    break
    assert font, "Native CJK font missing"
    assert len(sprites) == len(SPRITES), f"Missing sprites: {set(SPRITES) - sprites.keys()}"
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open("wb") as out:
        out.write(b"DSUI0001" + struct.pack("<I", len(SPRITES)))
        for name in SPRITES:
            image, border = sprites[name]
            pixels = image.tobytes()
            out.write(struct.pack("<II4fI", *image.size, *border, len(pixels)))
            out.write(pixels)
        out.write(struct.pack("<I", len(font)) + font)
    print(f"Extracted {len(SPRITES)} native sprites and native CJK font: {args.output}")


if __name__ == "__main__":
    main()
