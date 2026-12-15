import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tools"))

from build_shaders import array_name, find_sources, read_array, render

SHADERS = REPO_ROOT / "src/gpu/xenos/shaders"


def test_array_names_match_the_checked_in_headers():
    for source, name, stage, is_spirv in find_sources([]):
        folder = "vulkan_spirv" if is_spirv else "bytecode/d3d12_5_1"
        text = (source.parent / folder / f"{name}_{stage}.h").read_text(encoding="utf-8")
        assert f" {array_name(name, stage)}[]" in text


def test_array_name_capitalizes_sizes():
    assert array_name("continuous_quad_4cp", "hs") == "kContinuousQuad4CPHS"
    assert array_name("resolve_full_128bpp_scaled", "cs") == "kResolveFull128BPPScaledCS"


def test_render_keeps_the_notice_and_name_of_a_header():
    old = "// Notice\nconst BYTE kOldName[] = {\n    1, 2};\n"
    text = render(old, [3, 255], False, SHADERS / "bytecode/a_cs.h", SHADERS / "a.cs.hlsl", "cs")
    assert text.startswith("// Notice\nconst BYTE kOldName[]")
    assert read_array(text) == [3, 255]


def test_render_makes_a_new_spirv_header():
    header = SHADERS / "vulkan_spirv/a_cs.h"
    text = render("", [0x07230203, 5], True, header, SHADERS / "a.cs.glsl", "cs")
    assert "@file        gpu/xenos/shaders/vulkan_spirv/a_cs.h" in text
    assert "#include <rex/types.h>" in text
    assert "const u32 kACS[]" in text
    assert read_array(text) == [0x07230203, 5]
