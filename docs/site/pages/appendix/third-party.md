# Third Party

This page lists the third party code and files that the SDK builds with or copies.

- The install puts the license files of each part in `licenses/<name>`, and the license of the SDK in `licenses/LICENSE`.
- Git pins the commit of each submodule. `git submodule status` lists them.
- When a vendored folder has no license text, the text is in `docs/licenses/<name>` in the repository, copied from the upstream in the table.

The configure fails when a folder or submodule in `thirdparty` has no row in the table of the next section.

## Folders in `thirdparty`

The license file of a part is in its folder under `thirdparty`. Where the License column gives `docs/licenses`, the folder has no license text and the text is in `docs/licenses/<name>`.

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
| sdl3 | submodule | [libsdl-org/SDL](https://github.com/libsdl-org/SDL) release-3.4.14 | Zlib | SDL3 shared library, SDL3 driver modules | none for binaries |
| inja | submodule | [pantor/inja](https://github.com/pantor/inja) v3.5.0 | MIT | `rexglue` tool | attribution |
| nlohmann-json | inside inja | [nlohmann/json](https://github.com/nlohmann/json) 3.11.3 | MIT | `rexglue` tool | attribution |
| tracy | submodule | [wolfpld/tracy](https://github.com/wolfpld/tracy) v0.13.1 | BSD-3-Clause | `TracyClient` when `REXGLUE_ENABLE_TRACY` is on | attribution |
| excrypt | submodule | [emoose/ExCrypt](https://github.com/emoose/ExCrypt) `0880945` | BSD-3-Clause | `rexfilesystem`, `rexkernel` | attribution |
| spdlog | submodule | [gabime/spdlog](https://github.com/gabime/spdlog) `79524dd` | MIT | `rexbase` | attribution |
| tlsf | submodule | [mattconte/tlsf](https://github.com/mattconte/tlsf) `deff9ab` | BSD-3-Clause, text in `docs/licenses` | `rexkernel`, installed library | attribution |
| VulkanMemoryAllocator | submodule | [GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator) `0f1a757` | MIT | `rexgpu-xenos-vulkan` | attribution |
| Vulkan-Headers | submodule | [KhronosGroup/Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) v1.4.367 | Apache-2.0 AND MIT | `rexgpu-xenos-vulkan` | license text |
| zstd | submodule | [facebook/zstd](https://github.com/facebook/zstd) v1.6.0 | BSD-3-Clause OR GPL-2.0-only | `rexbase` (the decoder only), `rexglue` tool | attribution |
| smol-v | submodule | [aras-p/smol-v](https://github.com/aras-p/smol-v) `6303e97` | MIT OR Unlicense | `rexxenos`, `rexglue` tool | none under the Unlicense |
| disasm | vendored | the PowerPC disassembler of [GNU binutils](https://sourceware.org/binutils/), copyright years up to 2007 | GPL-2.0-or-later, text in `docs/licenses` | `rexglue` tool only | GPL source of the tool |
| dxbc | vendored | [GPUOpen-Archive/common-src-ShaderUtils](https://github.com/GPUOpen-Archive/common-src-ShaderUtils) `545195d`, `DX10/DXBCChecksum.cpp` | MIT AND RSA-MD, text in `docs/licenses` | `rexgpu-xenos-d3d12`, Windows | attribution, MD5 identification |
| dxc | vendored | [microsoft/DirectXShaderCompiler](https://github.com/microsoft/DirectXShaderCompiler) `6b6f402`, two headers | NCSA, text in `docs/licenses` | `rexgpu-xenos-d3d12`, Windows | attribution |
| pe | vendored | `pe_image.h` as in Xenia | Microsoft, terms not stated | header only, compiled into `rexfilesystem` | none stated |
| renderdoc | vendored | [baldurk/renderdoc](https://github.com/baldurk/renderdoc) `renderdoc_app.h`, API 1.0.1 | MIT, text in `docs/licenses` | Xenos graphics driver modules | attribution |
| stb | vendored | [nothings/stb](https://github.com/nothings/stb) `stb_image.h` v2.29 | MIT OR Unlicense, text in `docs/licenses` | `rexbase`, `rexui` | none under the Unlicense |

## Other Third Party Code

| Name | Upstream and version | License | License files | Included in | Obligation |
|---|---|---|---|---|---|
| Xenia | [xenia-project/xenia](https://github.com/xenia-project/xenia) | BSD-3-Clause | `LICENSE` of the SDK | SDK libraries, shaders | attribution |
| XenosRecomp | [hedge-dev/XenosRecomp](https://github.com/hedge-dev/XenosRecomp) | MIT | `docs/licenses/XenosRecomp/LICENSE` | `rexxenos`, `rexglue` tool | attribution |
| ProggyTiny | [bluescan/proggyfonts](https://github.com/bluescan/proggyfonts) `139ec08` | MIT | `docs/licenses/ProggyFonts/LICENSE` | `rexui` | attribution |
| GNU binutils | GNU binutils 2.24 with the VMX128 patch of [Xenia](https://github.com/xenia-project/xenia/tree/master/third_party/binutils), the `powerpc-none-elf` tools in `tools/binutils`, with the Cygwin 1.7.25 DLLs on Windows | GPL-3.0 | `tools/binutils/LICENSE` | build only, the PowerPC tests, not installed | GPL source |

## Files From Outside the Repository

| Name | Upstream and version | License | License files | Included in | Obligation |
|---|---|---|---|---|---|
| Vulkan loader | [KhronosGroup/Vulkan-Loader](https://github.com/KhronosGroup/Vulkan-Loader) vulkan-sdk-1.4.363.0, from the Vulkan SDK 1.4.363.1 | Apache-2.0 and others | `docs/licenses/Vulkan-Loader/LICENSE.txt`, `docs/licenses/Vulkan-Loader/LICENSES` | macOS install | license text |
| MoltenVK | [KhronosGroup/MoltenVK](https://github.com/KhronosGroup/MoltenVK) v1.4.1, from the Vulkan SDK 1.4.363.1 | Apache-2.0 | `docs/licenses/MoltenVK/LICENSE` | macOS install | license text |
| Windows SDK | the Windows SDK of the build | Microsoft SDK license | none | build only | none |
| D3DCompiler and DXC | `D3DCompiler_47.dll` and `dxcompiler.dll`, loaded from the system at run time | Microsoft | none | not copied | none |

## LGPL Parts

- libmspack and FFmpeg are linked statically into the SDK libraries `rexfilesystem` and `rexkernel`. The SDK source is public, and anyone who receives a game can rebuild those two libraries with a changed copy of libmspack or FFmpeg and replace the files.
- FFmpeg is built from the libavutil and libavcodec sources that `thirdparty/CMakeLists.txt` lists, with the configuration headers in the FFmpeg folder. `CONFIG_GPL`, `CONFIG_NONFREE`, `CONFIG_VERSION3` and `CONFIG_POSTPROC` are 0 in every platform header, and `FFMPEG_LICENSE` reads LGPL version 2.1 or later.

## License Text Inside a Source File

- tlsf, renderdoc and stb hold their license text in `tlsf.h`, `renderdoc_app.h` and at the end of `stb_image.h`. The files in `docs/licenses` are those lines, unchanged.
- `fxaa.hlsli` in `src/gpu/xenos/shaders` is a changed copy of NVIDIA FXAA 3.11 with its BSD-3-Clause license text. `rexgpu-xenos-d3d12` includes the compiled shaders, and the text is in `docs/licenses/fxaa`.
- `DXBCChecksum.cpp` contains the RSA Data Security, Inc. MD5 Message Digest Algorithm, and its RSA notice stays in the file.
- pe carries only the Microsoft copyright line of `pe_image.h`, with no terms.

## The rexglue Tool and the GPL

The `rexglue` tool is distributed under GPL 2.0 or later, because it includes the PowerPC disassembler of GNU binutils (`thirdparty/disasm/ppc-dis.c`). The disassembler is licensed under the GNU General Public License version 2 or, at your option, any later version.

- A game built with the SDK does not link this code. The SDK libraries and the runtime stay under the SDK license.
- The configure fails when a target other than the codegen library, the `rexglue` tool and the test executables links the disassembler or the codegen library, directly or through other targets.
- The install puts the license text in `bin/rexglue-COPYING.txt` and `licenses/disasm/COPYING`, and the notice in `bin/rexglue-NOTICE.txt`. An [Android package](../android.md#package-layout) has the tool in `host/bin`, and the two `rexglue-` files are in that folder.
- The corresponding source is the public repository [rexglue/rexglue-sdk](https://github.com/rexglue/rexglue-sdk) at the release tag.

## Other Remarks

- dxc holds two headers of DirectXShaderCompiler. Its README gives the commit and the license.
- On macOS the install copies the Vulkan loader and MoltenVK from the Vulkan SDK, with their license texts. A build on another platform does not need the Vulkan SDK.
