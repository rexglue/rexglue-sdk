"""Compile the GPU shader sources in src/gpu into the bytecode headers checked in next to them.

  python tools/build_shaders.py --check      compare every header with a fresh compile
  python tools/build_shaders.py              rewrite the headers that differ
  python tools/build_shaders.py mip_generate only the shaders named

Sources are <shader directory>/<name>.<stage>.hlsl and .glsl:
  .glsl  vulkan_spirv/<name>_<stage>.h, from glslangValidator, spirv-opt and spirv-remap
  .hlsl  bytecode/d3d12_5_1/<name>_<stage>.h, from fxc (Windows only, skipped elsewhere)

glslangValidator and spirv-opt come from the Vulkan SDK. Current SDKs have no spirv-remap, so it
is built once from thirdparty/glslang into out/shader-tools. Headers without a source in the tree
are left alone.

@copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
             All rights reserved.
@license     BSD 3-Clause License, see LICENSE in the project root.
"""

import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SHADER_DIRS = ["src/gpu/xenos/shaders", "src/gpu/xenos/host/shaders"]
EXE = ".exe" if os.name == "nt" else ""

# HLSL profiles and GLSL stage names by the stage in the file name.
STAGES = {
    "vs": ("vs_5_1", "vert"),
    "hs": ("hs_5_1", "tesc"),
    "ds": ("ds_5_1", "tese"),
    "gs": ("gs_5_1", "geom"),
    "ps": ("ps_5_1", "frag"),
    "cs": ("cs_5_1", "comp"),
}
FXC_FLAGS = ["/nologo", "/E", "main", "/all_resources_bound", "/Qstrip_reflect", "/Qstrip_debug",
             "/Qstrip_priv"]

HEADER = """/**
 * @file        {path}
 * @brief       Compiled {source}.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

"""
ARRAY = re.compile(r"const\s+(BYTE|u32|uint32_t)\s+(k\w+)\[\]\s*=\s*\{(.*?)\};", re.S)


class ToolError(Exception):
    pass


def run(args):
    result = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    if result.returncode:
        raise ToolError(f"{Path(args[0]).name} failed:\n{result.stdout}{result.stderr}")
    return result.stdout


def find_tool(name, directories):
    for directory in directories:
        path = Path(directory) / (name + EXE)
        if path.is_file():
            return path
    found = shutil.which(name)
    return Path(found) if found else None


def version_key(path):
    return [int(n) for n in re.findall(r"\d+", path.parent.parent.name)]


def find_vulkan_tool(name):
    sdk = os.environ.get("VULKAN_SDK")
    tool = find_tool(name, [Path(sdk) / "Bin", Path(sdk) / "bin"] if sdk else [])
    if not tool:
        raise ToolError(f"{name} not found: install the Vulkan SDK and set VULKAN_SDK")
    return tool


def find_fxc():
    if os.name != "nt":
        return None
    kits = Path(os.environ.get("ProgramFiles(x86)", "C:/Program Files (x86)")) / "Windows Kits/10/bin"
    found = sorted(kits.glob("10.*/x64/fxc.exe"), key=version_key)
    tool = found[-1] if found else find_tool("fxc", [])
    if not tool:
        raise ToolError("fxc not found: install the Windows SDK")
    return tool


def find_spirv_remap():
    tool = find_tool("spirv-remap", [])
    if tool:
        return tool
    build = ROOT / "out/shader-tools"
    pattern = f"**/spirv-remap{EXE}"
    built = next(build.glob(pattern), None)
    if not built:
        print("building spirv-remap from thirdparty/glslang", flush=True)
        run(["cmake", "-S", ROOT / "thirdparty/glslang", "-B", build, "-DCMAKE_BUILD_TYPE=Release",
             "-DENABLE_OPT=OFF", "-DENABLE_CTEST=OFF", "-DENABLE_HLSL=OFF",
             "-DCMAKE_POLICY_VERSION_MINIMUM=3.5"])
        run(["cmake", "--build", build, "--config", "Release", "--target", "spirv-remap"])
        built = next(build.glob(pattern), None)
    if not built:
        raise ToolError(f"spirv-remap was not built in {build}")
    return built


class Compiler:
    """Finds each tool the first time a shader needs it."""

    def __init__(self):
        self.tools = {}

    def tool(self, name, find):
        if name not in self.tools:
            self.tools[name] = find()
        return self.tools[name]

    def glsl(self, source, stage, work):
        glslang = self.tool("glslang", lambda: find_vulkan_tool("glslangValidator"))
        opt = self.tool("opt", lambda: find_vulkan_tool("spirv-opt"))
        remap = self.tool("remap", find_spirv_remap)
        compiled, optimized, remapped = work / "a.spv", work / "b.spv", work / "remapped"
        remapped.mkdir()
        run([glslang, source, "-DXESL_LANGUAGE_GLSL=1", "-S", STAGES[stage][1], "-o", compiled,
             "-V"])
        run([opt, "-O", compiled, "-o", optimized])
        run([remap, "--do-everything", "-i", optimized, "-o", remapped])
        data = (remapped / "b.spv").read_bytes()
        return list(struct.unpack(f"<{len(data) // 4}I", data))

    def hlsl(self, source, stage, work):
        fxc = self.tool("fxc", find_fxc)
        compiled = work / "a.dxbc"
        run([fxc, "/T", STAGES[stage][0], *FXC_FLAGS, "/Fo", compiled, source])
        return list(compiled.read_bytes())


def array_name(name, stage):
    """mip_generate_3d.cs is kMipGenerate3DCS."""
    words = []
    for word in name.split("_"):
        upper = re.fullmatch(r"\d+(d|cp|bpp|bpb)|pwl|fxaa", word)
        words.append(word.upper() if upper else (word[:1].upper() + word[1:]).replace("msaa", "MSAA"))
    return "k" + "".join(words) + stage.upper()


def read_array(text):
    match = ARRAY.search(text)
    if not match:
        return None
    return [int(v, 0) for v in re.findall(r"0[xX][0-9a-fA-F]+|\d+", match[3])]


def format_array(values, is_spirv, name):
    per_line, spec = (8, "0x{:08X}") if is_spirv else (16, "{}")
    lines = [", ".join(spec.format(v) for v in values[i:i + per_line])
             for i in range(0, len(values), per_line)]
    body = ",\n    ".join(lines)
    return f"const {'u32' if is_spirv else 'BYTE'} {name}[] = {{\n    {body}{',' if is_spirv else ''}\n}};"


def render(old, values, is_spirv, header, source, stage):
    """Replaces only the array of an existing header, keeping its notice and array name."""
    match = ARRAY.search(old) if old else None
    if match:
        return old[:match.start()] + format_array(values, is_spirv, match[2]) + old[match.end():]
    text = HEADER.format(path=header.relative_to(ROOT / "src").as_posix(), source=source.name)
    if is_spirv:
        text += "#include <rex/types.h>\n\n"
    return text + format_array(values, is_spirv, array_name(source.name.split(".")[0], stage)) + "\n"


def find_sources(names):
    sources = []
    for directory in SHADER_DIRS:
        for path in sorted((ROOT / directory).glob("*.*sl")):
            parts = path.name.split(".")
            if len(parts) == 3 and parts[1] in STAGES and parts[2] in ("hlsl", "glsl"):
                sources.append((path, parts[0], parts[1], parts[2] == "glsl"))
    unknown = set(names) - {s[1] for s in sources}
    if unknown:
        raise ToolError(f"no shader source named {', '.join(sorted(unknown))}")
    return [s for s in sources if not names or s[1] in names]


def build(names, check):
    compiler = Compiler()
    clang_format = shutil.which("clang-format")
    stale = []
    for source, name, stage, is_spirv in find_sources(names):
        folder = "vulkan_spirv" if is_spirv else "bytecode/d3d12_5_1"
        header = source.parent / folder / f"{name}_{stage}.h"
        label = header.relative_to(ROOT).as_posix()
        if not is_spirv and os.name != "nt":
            print(f"skipped  {label} (fxc needs Windows)")
            continue
        with tempfile.TemporaryDirectory() as work:
            compile_source = compiler.glsl if is_spirv else compiler.hlsl
            values = compile_source(source, stage, Path(work))
        old = header.read_text(encoding="utf-8") if header.is_file() else ""
        if read_array(old) == values:
            print(f"same     {label}")
            continue
        stale.append(label)
        if check:
            print(f"differs  {label}")
            continue
        header.parent.mkdir(parents=True, exist_ok=True)
        text = render(old, values, is_spirv, header, source, stage)
        header.write_text(text, encoding="utf-8", newline="\n")
        if clang_format:
            run([clang_format, "-i", header])
        print(f"written  {label}")
    if stale and not check and not clang_format:
        print("clang-format not found: format the written headers before committing")
    return 1 if check and stale else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("names", nargs="*", help="shader names without the stage; all by default")
    parser.add_argument("--check", action="store_true",
                        help="write nothing, exit 1 when a header differs from its source")
    args = parser.parse_args()
    try:
        return build(args.names, args.check)
    except ToolError as error:
        print(error, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
