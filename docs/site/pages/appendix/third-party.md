# Third Party

The SDK contains code and files from other projects. This page lists each of them with its version, its license and the parts of the SDK that include it. Use it to find the obligations that apply when you distribute a program built with the SDK.

An installed SDK has the license files of the parts that it includes in `licenses/<name>`, and the license of the SDK itself in `licenses/LICENSE`.

## Folders in `thirdparty`

In the SDK source, the license file of a part is in its folder. If the License column gives `docs/licenses`, the file is in `docs/licenses/<name>`. The part `ffmpeg-overlay` uses the license files of FFmpeg, and `pe` has no license file. Git pins the commit of each submodule, which `git submodule status` shows.

When you add a dependency to the SDK, add a row to this table. The configure step fails when a folder or submodule in `thirdparty` has no row.

| Name | Source | Upstream and version | License | Included in | Obligation |
|---|---|---|---|---|---|
| libmspack | submodule | [kyz/libmspack](https://github.com/kyz/libmspack) v1.11 | LGPL-2.1-only | `rexfilesystem` | license text, library source, relinking allowed |
| glslang | submodule | [KhronosGroup/glslang](https://github.com/KhronosGroup/glslang) 16.6.0 | BSD-3-Clause and others | `rexgpu-xenos-vulkan` | attribution |
| FFmpeg | submodule | [wmarti/FFmpeg](https://github.com/wmarti/FFmpeg) n4.4-22-g0604b464c7 | LGPL-2.1-or-later | `rexkernel` | license text, library source, relinking allowed |
| ffmpeg-overlay | vendored | the codec, parser and filter lists of the FFmpeg configure | LGPL-2.1-or-later | `rexkernel` | as FFmpeg |
| tomlplusplus | submodule | [marzer/tomlplusplus](https://github.com/marzer/tomlplusplus) v3.4.0 | MIT | SDK libraries, `rexglue` tool | attribution |
| simde | submodule | [simd-everywhere/simde](https://github.com/simd-everywhere/simde) v0.8.2 | MIT | SDK libraries, installed headers | attribution |
| xxHash | submodule | [Cyan4973/xxHash](https://github.com/Cyan4973/xxHash) v0.8.3 | BSD-2-Clause | SDK libraries, `rexglue` tool | attribution |
| catch2 | submodule | [catchorg/Catch2](https://github.com/catchorg/Catch2) v3.12.0 | BSL-1.0 | tests only | none |
| imgui | submodule | [ocornut/imgui](https://github.com/ocornut/imgui) `6d910d5` | MIT | `rexbase`, installed headers | attribution |
| cli11 | submodule | [CLIUtils/CLI11](https://github.com/CLIUtils/CLI11) `bfffd37` | BSD-3-Clause | `rexglue` tool | attribution |
| sdl3 | submodule | [libsdl-org/SDL](https://github.com/libsdl-org/SDL) release-3.4.14 | Zlib | SDL3 shared library, SDL3 modules | none for binaries |
| inja | submodule | [pantor/inja](https://github.com/pantor/inja) v3.5.0 | MIT | `rexglue` tool | attribution |
| nlohmann-json | inside inja | [nlohmann/json](https://github.com/nlohmann/json) 3.11.3 | MIT | `rexglue` tool | attribution |
| tracy | submodule | [wolfpld/tracy](https://github.com/wolfpld/tracy) v0.13.1 | BSD-3-Clause | `TracyClient` when `REXGLUE_ENABLE_TRACY` is on | attribution |
| excrypt | submodule | [emoose/ExCrypt](https://github.com/emoose/ExCrypt) `0880945` | BSD-3-Clause | `rexfilesystem`, `rexkernel` | attribution |
| spdlog | submodule | [gabime/spdlog](https://github.com/gabime/spdlog) `79524dd` | MIT | `rexbase` | attribution |
| tlsf | submodule | [mattconte/tlsf](https://github.com/mattconte/tlsf) `deff9ab` | BSD-3-Clause, text in `docs/licenses` | `rexkernel`, installed library | attribution |
| VulkanMemoryAllocator | submodule | [GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator) `0f1a757` | MIT | `rexgpu-xenos-vulkan` | attribution |
| Vulkan-Headers | submodule | [KhronosGroup/Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) v1.4.367 | Apache-2.0 AND MIT | `rexgpu-xenos-vulkan`, `rexgpu-xd3d` | license text |
| zstd | submodule | [facebook/zstd](https://github.com/facebook/zstd) v1.6.0 | BSD-3-Clause OR GPL-2.0-only | `rexbase` (the decoder only), `rexglue` tool | attribution |
| smol-v | submodule | [aras-p/smol-v](https://github.com/aras-p/smol-v) `6303e97` | MIT OR Unlicense | `rexxenos`, `rexglue` tool | none under the Unlicense |
| NRI | submodule | [NVIDIA-RTX/NRI](https://github.com/NVIDIA-RTX/NRI) v192 | MIT | `rexgpu-xd3d`, installed headers | attribution |
| D3D12MemoryAllocator | submodule | [GPUOpen-LibrariesAndSDKs/D3D12MemoryAllocator](https://github.com/GPUOpen-LibrariesAndSDKs/D3D12MemoryAllocator) v3.2.1 | MIT | NRI Direct3D 12 backend, Windows | attribution |
| metal-cpp | submodule | [apple/metal-cpp](https://github.com/apple/metal-cpp) macOS 27.0.1 | Apache-2.0 | NRI Metal backend, macOS with `REXGLUE_GPU_METAL` | license text |
| disasm | vendored | the PowerPC disassembler of [GNU binutils](https://sourceware.org/binutils/), copyright years up to 2007 | GPL-2.0-or-later, text in `docs/licenses` | `rexglue` tool only | GPL source of the tool |
| dxbc | vendored | [GPUOpen-Archive/common-src-ShaderUtils](https://github.com/GPUOpen-Archive/common-src-ShaderUtils) `545195d`, `DX10/DXBCChecksum.cpp` | MIT AND RSA-MD, text in `docs/licenses` | `rexgpu-xenos-d3d12`, Windows | attribution, MD5 identification |
| dxc | vendored | [microsoft/DirectXShaderCompiler](https://github.com/microsoft/DirectXShaderCompiler) `6b6f402`, two headers | NCSA, text in `docs/licenses` | `rexgpu-xenos-d3d12`, Windows | attribution |
| pe | vendored | `pe_image.h` as in Xenia | Microsoft, terms not stated | header only, compiled into `rexfilesystem` | none stated |
| renderdoc | vendored | [baldurk/renderdoc](https://github.com/baldurk/renderdoc) `renderdoc_app.h`, API 1.0.1 | MIT, text in `docs/licenses` | Xenos graphics modules | attribution |
| stb | vendored | [nothings/stb](https://github.com/nothings/stb) `stb_image.h` v2.29 | MIT OR Unlicense, text in `docs/licenses` | `rexbase`, `rexui` | none under the Unlicense |

## Other Third Party Code

| Name | Upstream and version | License | License files | Included in | Obligation |
|---|---|---|---|---|---|
| Xenia | [xenia-project/xenia](https://github.com/xenia-project/xenia) | BSD-3-Clause | `LICENSE` of the SDK | SDK libraries, shaders | attribution |
| XenonRecomp | [hedge-dev/XenonRecomp](https://github.com/hedge-dev/XenonRecomp) | MIT | `docs/licenses/XenonRecomp/LICENSE` | `rexglue` tool | attribution |
| XenosRecomp | [hedge-dev/XenosRecomp](https://github.com/hedge-dev/XenosRecomp) | MIT | `docs/licenses/XenosRecomp/LICENSE` | `rexxenos`, `rexglue` tool | attribution |
| ProggyTiny | [bluescan/proggyfonts](https://github.com/bluescan/proggyfonts) `139ec08` | MIT | `docs/licenses/ProggyFonts/LICENSE` | `rexui` | attribution |
| GNU binutils | GNU binutils 2.24 with the VMX128 patch of [Xenia](https://github.com/xenia-project/xenia/tree/master/third_party/binutils), the `powerpc-none-elf` tools in `tools/binutils`, with the Cygwin 1.7.25 DLLs on Windows | GPL-3.0 | `tools/binutils/LICENSE` | build only, the PowerPC tests, not installed | GPL source |

## Files From Outside the Repository

| Name | Upstream and version | License | License files | Included in | Obligation |
|---|---|---|---|---|---|
| Vulkan loader | [KhronosGroup/Vulkan-Loader](https://github.com/KhronosGroup/Vulkan-Loader) vulkan-sdk-1.4.363.0, from the Vulkan SDK 1.4.363.1 | Apache-2.0 and others | `docs/licenses/Vulkan-Loader/LICENSE.txt`, `docs/licenses/Vulkan-Loader/LICENSES` | macOS install | license text |
| MoltenVK | [KhronosGroup/MoltenVK](https://github.com/KhronosGroup/MoltenVK) v1.4.1, from the Vulkan SDK 1.4.363.1 | Apache-2.0 | `docs/licenses/MoltenVK/LICENSE` | macOS install | license text |
| Direct3D 12 Agility SDK | [Microsoft.Direct3D.D3D12](https://www.nuget.org/packages/Microsoft.Direct3D.D3D12) 1.620.1 | Microsoft | `docs/licenses/AgilitySDK` | Windows install, and the `D3D12` folder of a program | license text |
| Windows SDK | the Windows SDK of the build | Microsoft SDK license | none | build only | none |
| D3DCompiler and DXC | `D3DCompiler_47.dll` and `dxcompiler.dll`, loaded from the system at run time | Microsoft | none | not copied | none |

## LGPL Parts

libmspack and FFmpeg use the LGPL. They are linked statically into the shared libraries `rexfilesystem` and `rexkernel`. The source of the SDK is public, so anyone who receives your program can rebuild these two libraries with a changed copy of libmspack or FFmpeg and replace the files.

`thirdparty/CMakeLists.txt` lists the FFmpeg sources that the SDK uses, which come from libavutil and libavcodec. The configuration of FFmpeg turns off the parts with other terms. `CONFIG_GPL`, `CONFIG_NONFREE`, `CONFIG_VERSION3` and `CONFIG_POSTPROC` are 0 on every platform, and the license is LGPL version 2.1 or later.

## License Text Inside a Source File

Some projects keep their license text in a source file:

| Name | Location of the license text |
|---|---|
| tlsf | `tlsf.h`, with a copy in `docs/licenses/tlsf` |
| renderdoc | `renderdoc_app.h`, with a copy in `docs/licenses/renderdoc` |
| stb | The end of `stb_image.h`, with a copy in `docs/licenses/stb` |
| NVIDIA FXAA 3.11, BSD-3-Clause | `src/gpu/xenos/shaders/fxaa.hlsli`, a changed copy of FXAA, with the license text in `docs/licenses/fxaa`. `rexgpu-xenos-d3d12` includes the compiled shaders. |
| RSA MD5 Message Digest Algorithm | `DXBCChecksum.cpp` in `thirdparty/dxbc`. The notice must stay in the file. |
| pe | `pe_image.h` has only the copyright line of Microsoft, with no terms. |

## The rexglue Tool and the GPL

The `rexglue` tool is distributed under the GNU General Public License version 2 or, at your option, any later version. It includes the PowerPC disassembler of GNU binutils (`thirdparty/disasm/ppc-dis.c`), which has this license.

This license does not apply to the programs that you build. They do not link the disassembler, and the SDK libraries use the license of the SDK. The configure step fails when a target other than the code generation library, the `rexglue` tool or a test program links it.

| File in the installed SDK | Contents |
|---|---|
| `bin/rexglue-COPYING.txt`, `licenses/disasm/COPYING` | License text |
| `bin/rexglue-NOTICE.txt` | Notice about the license of the tool |

In an [Android package](../reference/android.md#package-layout), the tool and the two `rexglue-` files are in `host/bin`.

The source of the tool is the public repository [rexglue/rexglue-sdk](https://github.com/rexglue/rexglue-sdk) at the release tag.
