# Bases

Upstream repository and base commit of the top-level repository and of every submodule (recursive), as found in the working tree this snapshot was taken from. `modified: yes` means the working tree differs from the base commit; those are vendored under `tree/` and their change sets are in `diffs/`. Unmodified submodules are not vendored: fetch them from upstream at the commit given.

| Path | Upstream | Base commit | Modified | Changed tracked files | Untracked files |
| --- | --- | --- | --- | --- | --- |
| `.` | https://github.com/cdlewis/snowboardkids2-recomp.git | `59d16215526554b9fc51b18cd3612d6ef68bb2a8` | **yes** | 10 | 136 |
| `lib/N64ModernRuntime` | https://github.com/cdlewis/N64ModernRuntime.git | `cdf5abbd5026fef5c364c676e4667c45e42b6863` | **yes** | 19 | 11 |
| `lib/N64ModernRuntime/N64Recomp` | https://github.com/N64Recomp/N64Recomp | `81213c1831fab2521a6a5459c67b63437d67e253` | no | 0 | 0 |
| `lib/N64ModernRuntime/N64Recomp/lib/ELFIO` | https://github.com/serge1/ELFIO | `ad8b641f9682b6091ba8b9f7c8152255c1a2c803` | no | 0 | 0 |
| `lib/N64ModernRuntime/N64Recomp/lib/fmt` | https://github.com/fmtlib/fmt | `407c905e45ad75fc29bf0f9bb7c5c2fd3475976f` | no | 0 | 0 |
| `lib/N64ModernRuntime/N64Recomp/lib/rabbitizer` | https://github.com/Decompollaborate/rabbitizer | `e0d8003047938e2ec3697eaf8d61a84d11d17b43` | no | 0 | 0 |
| `lib/N64ModernRuntime/N64Recomp/lib/sljit` | https://github.com/zherczeg/sljit | `f6326087b3404efb07c6d3deed97b3c3b8098c0c` | no | 0 | 0 |
| `lib/N64ModernRuntime/N64Recomp/lib/tomlplusplus` | https://github.com/marzer/tomlplusplus | `1f7884e59165e517462f922e7b6de131bd9844f3` | no | 0 | 0 |
| `lib/N64ModernRuntime/thirdparty/miniz` | https://github.com/richgel999/miniz | `8573fd7cd6f49b262a0ccc447f3c6acfc415e556` | no | 0 | 0 |
| `lib/N64ModernRuntime/thirdparty/o1heap` | https://github.com/N64Recomp/o1heap | `a124b850791db2a33f7354d2b0aa7da821cef6f5` | no | 0 | 0 |
| `lib/N64ModernRuntime/thirdparty/xxHash` | https://github.com/Cyan4973/xxHash.git | `ac3a25da3d957d9ef3e4114d9f8332d34ce83a46` | no | 0 | 0 |
| `lib/RecompFrontend` | https://github.com/cdlewis/RecompFrontend | `fa4f0ca42ba2efaca631203ef1e0753f2be78985` | **yes** | 11 | 0 |
| `lib/RecompFrontend/recompui/lib/RmlUi` | https://github.com/mikke89/RmlUi | `7a06f27db04fe5d13a5dacc19b2b4544673a4eca` | no | 0 | 0 |
| `lib/RecompFrontend/recompui/lib/freetype-windows-binaries` | https://github.com/ubawurinna/freetype-windows-binaries/ | `9124a2073f3a7055726be46bab1d54bf14f68f63` | no | 0 | 0 |
| `lib/RecompFrontend/recompui/lib/lunasvg` | https://github.com/sammycage/lunasvg | `83c58df8103dc7dca423dfd824992af94d49bed6` | no | 0 | 0 |
| `lib/freetype-windows-binaries` | https://github.com/ubawurinna/freetype-windows-binaries.git | `2fd97db170b19a9dda26131a784707611b9a4da1` | no | 0 | 0 |
| `lib/recomp-theme` | https://github.com/cdlewis/snowboardkids-recomp-theme.git | `0cb9a83a263607fbc8ab6176a758a00726e237cc` | no | 0 | 0 |
| `lib/rt64` | https://github.com/cdlewis/rt64.git | `83149d5afccebb98c0012a4fb1fd32725182f100` | **yes** | 16 | 2 |
| `lib/rt64/src/contrib/ddspp` | https://github.com/redorav/ddspp.git | `21ca0c4319dfd5a161c5f2a0c406e8f60194ea6c` | no | 0 | 0 |
| `lib/rt64/src/contrib/dxc` | https://github.com/rt64/dxc-bin | `cc15e715ee378a4f675b335bd1071ff105873fc8` | no | 0 | 0 |
| `lib/rt64/src/contrib/hlslpp` | https://github.com/redorav/hlslpp | `3a5b1cf0d807f945ec861201b316c425e9cf5061` | no | 0 | 0 |
| `lib/rt64/src/contrib/im3d` | https://github.com/john-chapman/im3d | `d03941725fd0bd08c78c46e3e5b0265526e9d060` | no | 0 | 0 |
| `lib/rt64/src/contrib/imgui` | https://github.com/ocornut/imgui | `ed73ef4e84c9488256c5710de6ff1ebc2c9a8496` | no | 0 | 0 |
| `lib/rt64/src/contrib/implot` | https://github.com/epezent/implot | `09e2ba71766e25d88053a2173936c9d1043bae42` | no | 0 | 0 |
| `lib/rt64/src/contrib/mupen64plus-core` | https://github.com/mupen64plus/mupen64plus-core | `860fac3fbae94194a392c1d9857e185eda6d083e` | no | 0 | 0 |
| `lib/rt64/src/contrib/mupen64plus-win32-deps` | https://github.com/mupen64plus/mupen64plus-win32-deps | `de8111fdcb89144abc16c85650ce4e21e028bfb5` | no | 0 | 0 |
| `lib/rt64/src/contrib/nativefiledialog-extended` | https://github.com/btzy/nativefiledialog-extended | `17b6e8ce219c0677f94b63636abb9296b28841ca` | no | 0 | 0 |
| `lib/rt64/src/contrib/plume` | https://github.com/cdlewis/plume.git | `4d97ba0aebdb2a51d5117eab6f0b73f3b6f1e621` | no | 0 | 0 |
| `lib/rt64/src/contrib/plume/contrib/D3D12MemoryAllocator` | https://github.com/GPUOpen-LibrariesAndSDKs/D3D12MemoryAllocator | `9ef66bc14edd10dee0de3a545b98578363552f66` | no | 0 | 0 |
| `lib/rt64/src/contrib/plume/contrib/Vulkan-Headers` | https://github.com/KhronosGroup/Vulkan-Headers | `2fa203425eb4af9dfc6b03f97ef72b0b5bcb8350` | no | 0 | 0 |
| `lib/rt64/src/contrib/plume/contrib/VulkanMemoryAllocator` | https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator | `29b35ea4232688c0f42cdff0c10848290760a417` | no | 0 | 0 |
| `lib/rt64/src/contrib/plume/contrib/volk` | https://github.com/zeux/volk | `be3dbd49bf77052665e96b6c7484af855e7e5f67` | no | 0 | 0 |
| `lib/rt64/src/contrib/re-spirv` | https://github.com/rt64/re-spirv | `5d6b756ee62760f71b65d37e41a0b5a3dab90507` | no | 0 | 0 |
| `lib/rt64/src/contrib/re-spirv/external/SPIRV-Headers` | https://github.com/KhronosGroup/SPIRV-Headers | `f013f08e4455bcc1f0eed8e3dd5e2009682656d9` | no | 0 | 0 |
| `lib/rt64/src/contrib/spirv-cross` | https://github.com/KhronosGroup/SPIRV-Cross.git | `6173e24b31f09a0c3217103a130e74c4ddec14a6` | no | 0 | 0 |
| `lib/rt64/src/contrib/stb` | https://github.com/nothings/stb | `ae721c50eaf761660b4f90cc590453cdb0c2acd0` | no | 0 | 0 |
| `lib/rt64/src/contrib/xxHash` | https://github.com/Cyan4973/xxHash | `1864a50c9b5cf8500d8e9e61ed92aa0dd3772750` | no | 0 | 0 |
| `lib/rt64/src/contrib/zstd` | https://github.com/facebook/zstd | `0ff651dd876823b99fa5c5f53292be28381aee9b` | no | 0 | 0 |
| `lib/sk2-decomp` | https://github.com/cdlewis/snowboardkids2-decomp.git | `1a2b705fda64bcdef6aff55f89b1ba72ac7d4bd2` | no | 0 | 0 |
| `lib/sk2-decomp/lib/f3dex2` | https://github.com/Mr-Wiseguy/f3dex2.git | `f3ef9bc0b8f8aaeafc0af6b04deaab74023943e5` | no | 0 | 0 |
| `lib/sk2-decomp/lib/libmus` | https://github.com/cdlewis/libmus.git | `123a807db6f23e2e3f1c2f0245ff586bc2aaef38` | no | 0 | 0 |
| `lib/sk2-decomp/lib/ultralib` | https://github.com/cdlewis/ultralib.git | `c2badeea898d1de3b3722a2c038e5d9597a477b8` | no | 0 | 0 |
| `lib/sk2-decomp/tools/asm-differ` | https://github.com/simonlindholm/asm-differ.git | `dd7f9f0c021063eadfbdff7f31097f7039c3a5a7` | no | 0 | 0 |
| `lib/sk2-decomp/tools/decomp-permuter` | https://github.com/simonlindholm/decomp-permuter.git | `efc5c5e7d9850f7267323b7dca6b41bc30a42d1f` | no | 0 | 0 |
| `lib/sse2neon` | https://github.com/DLTcollab/sse2neon.git | `60fc9391e378b58c60899791c0e9ee9cdaf43c08` | no | 0 | 0 |
| `snowboardkids2-recomp-syms` | https://github.com/cdlewis/snowboardkids2-recomp-syms.git | `2b4c64826ed5967097f9a09924c0c6f539dca9f8` | no | 0 | 0 |

The untracked counts include compiled Python caches, which are not part of this snapshot.
