# Building the PS5 title with pdirect

How to build Mario Kart World: Pit Stop with the second PS5 back end, `MKW_GPU=pdirect`
([runtime/gfx/pdirect](../../runtime/gfx/pdirect/README.md)), which needs the separate library
[ProsperoDirect](https://github.com/exploitizm/ProsperoDirect). **This is for developers.** The PC builder and
**Build on this PS5** cannot make this build, and it is an experiment: Vulkan stays the default.

Know before you start:

- The Pit Stop menu, its notices and the performance display are not drawn with pdirect, only with Vulkan. Change settings in
  `mkw.ini` instead.
- With four players it ran out of memory and froze in the second rally of a Knockout Tour
  ([#119](https://github.com/exploitizm/mkw-pit-stop/issues/119)). A fix is being tested and is not in here yet.
- Measured with game 1.9.0 on a base PS5 only. Other versions need their own shader pack and are untested.
- Our measurements used private profiles for the library and the game. A build without them may be slower.

## What you need

- Your own dump of the game, decrypted: `exefs/` and `romfs/`. Nobody can give you one, nor a finished build, shaders or
  a shader pack: they are all parts of the game. Do not share yours either, and do not attach them to an issue.
- A PS5 that runs homebrew, with an FTP server, and Pit Stop installed the normal way for the same game version
  ([installation.md](installation.md)). That puts the game's files on the console, so that only two files change here.
- Linux or WSL with about 40 GB free, git, CMake, Ninja, GNU make, nasm, Meson, flex, bison, `glslc` and `spirv-val`,
  Clang, LLD and LLVM's tools, Python 3.14 and [uv](https://docs.astral.sh/uv/). ProsperoDirect lists
  [what its parts need](https://github.com/exploitizm/ProsperoDirect/blob/main/docs/using.md#what-you-need).

Run everything below in one shell, from the root of this repository. Set these first:

```sh
export MKW_GAME=/path/to/dump            # holds exefs/ and romfs/
export stack="$PWD/build/ps5-stack"      # the PS5 toolchain's checkouts
export headers="$PWD/build/ps5-headers"
export deps="$stack/deps"
export pdirect="$PWD/build/ProsperoDirect"
uv sync
```

## 1. Toolchain

Put the four pinned checkouts into `$stack` and prepare them as [tools/ps5/README.md](../../tools/ps5/README.md)
describes under *Smoke toolchain and package*. Build the smoke title there: it proves the toolchain before the game is
involved.

## 2. Headers and libraries

```sh
mkdir -p "$deps/src" "$headers/opus" "$headers/vpx" scratchpad/vma
git clone --depth 1 --branch v1.5.2 https://gitlab.xiph.org/xiph/opus.git "$deps/src/opus"
git clone --depth 1 --branch v1.14.1 https://chromium.googlesource.com/webm/libvpx "$deps/src/libvpx"
curl -sSfL -o "$deps/src/zstd.tar.gz" https://github.com/facebook/zstd/releases/download/v1.5.7/zstd-1.5.7.tar.gz
curl -sSfL -o "$deps/src/sdl.tar.gz" https://github.com/libsdl-org/SDL/releases/download/release-3.4.18/SDL3-3.4.18.tar.gz
curl -sSfL -o "$headers/xxhash.h" https://raw.githubusercontent.com/Cyan4973/xxHash/v0.8.3/xxhash.h
curl -sSfL -o scratchpad/vma/vk_mem_alloc.h \
    https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/v3.4.0/include/vk_mem_alloc.h
sha256sum -c <<EOF
eb33e51f49a15e023950cd7825ca74a4a2b43db8354825ac24fc1b7ee09e6fa3  $deps/src/zstd.tar.gz
9c75cf16330322c217dedd2e0609f1124f1b54b8633e763467b4684d0f4334a3  $deps/src/sdl.tar.gz
17973c0dc49d9854ca26caa191f0e12f7a424b68858d9a78de3860d959d85e4b  $headers/xxhash.h
8487b7995ad3b263eb73bc5b9a77d71aa69b6bef5d58a715c02d2663afd81f1a  scratchpad/vma/vk_mem_alloc.h
EOF
tar xzf "$deps/src/zstd.tar.gz" -C "$deps" && tar xzf "$deps/src/sdl.tar.gz" -C "$deps/src"
cp "$deps"/src/opus/include/*.h "$headers/opus/"
cp "$deps"/src/libvpx/vpx/*.h "$headers/vpx/"
cp -r "$deps/src/SDL3-3.4.18/include/SDL3" "$headers/"
cp "$deps"/zstd-1.5.7/lib/zstd.h "$deps"/zstd-1.5.7/lib/zstd_errors.h "$headers/"
```

Compile the runtime once without the game. This also sets up the PS5 compiler that the libraries need:

```sh
uv run tools/ps5/build_game.py --stack "$stack" --include "$headers" --inventory
sdk="$(readlink -f build/ps5-game/title/.deps/native/ps5-payload-sdk)"
flags="-O2 -fPIC -ffunction-sections -fdata-sections -march=znver2"
cmake -S "$deps/src/opus" -B "$deps/src/opus-build" -DCMAKE_SYSTEM_NAME=FreeBSD -DCMAKE_C_FLAGS="-march=znver2 -fPIC -O2" \
    -DCMAKE_C_COMPILER="$sdk/bin/prospero-clang" -DCMAKE_AR="$sdk/bin/llvm-ar" -DCMAKE_RANLIB="$sdk/bin/llvm-ranlib" \
    -DCMAKE_INSTALL_PREFIX="$deps/opus" -DCMAKE_INSTALL_LIBDIR=lib
cmake --build "$deps/src/opus-build" -j4 --target install
make -C "$deps/zstd-1.5.7/lib" -j4 libzstd.a ZSTD_LEGACY_SUPPORT=0 CC="$sdk/bin/prospero-clang" AR="$sdk/bin/llvm-ar" CFLAGS="$flags"
uv run tools/ps5/build_libvpx.py --jobs 4
```

## 3. ProsperoDirect

```sh
git clone https://github.com/exploitizm/ProsperoDirect.git "$pdirect"
git -C "$pdirect" checkout b0f0cf34a1414e4bd3c1d705b09bb3f5cbf091a8
python3 "$pdirect/tools/build_ps5.py" --library      # build/ps5/lib/libpdirect.a
python3 "$pdirect/tools/shaderc/build.py" -j 4       # the shader compiler; downloads Mesa, about 1 GB
```

## 4. The game

```sh
uv run python recomp/gen.py --exefs "$MKW_GAME/exefs" --guest-layout ps5-high144 \
    --out build/ps5-game/generated --patches recomp/patches-mkw.txt
uv run tools/ps5/build_game.py --stack "$stack" --include "$headers" \
    --library "$deps/zstd-1.5.7/lib/libzstd.a" --library "$deps/opus/lib/libopus.a" --library "$deps/libvpx/lib/libvpx.a" \
    --pdirect "$pdirect" --library "$pdirect/build/ps5/lib/libpdirect.a" \
    --generated build/ps5-game/generated --exefs "$MKW_GAME/exefs" --jobs 4
```

The result is `build/ps5-game/title/dist/PPSA99193/eboot.bin`. It holds both back ends. The first build took 18 minutes with
four jobs.

## 5. The shader pack

pdirect compiles nothing on the console. Without a pack the title stops at start with `no shader pack`.

```sh
uv run tools/shaders/extract.py
uv run tools/shaders/translate.py --mesh-own-sizes --out build/spirv-pdirect
uv run python "$pdirect/tools/replay/list_shaders.py" build/spirv-pdirect build/pdirect-list.txt \
    --rates 0x3f,0x6f,0x7f,0xcf,0x19f,0x1ff,0x3ff,0x67f,0x7ff,0xcff
uv run python "$pdirect/tools/replay/prep_shaders.py" build/pdirect-list.txt build/spirv-pdirect build/game.pdpack \
    --jobs 4 --unwritten-w
uv run python "$pdirect/tools/pdpack.py" compress build/game.pdpack build/game.pdpackz
```

Keep `build/spirv-pdirect` apart from the SPIR-V for Vulkan (`build/spirv`): the mesh shaders differ. `--rates` names the
sets of per-instance vertex attributes that 1.9.0 was seen to use. For 1.9.0 the list has 39,247 variants of 11,605
programs, which took 7 minutes with four jobs; it held 1,211 of the 1,226 variants that our captures and runs had asked for.

## 6. Onto the console

In `/data/homebrew/PPSA99193/`, over FTP, with the title closed:

1. Rename `eboot.bin` to `eboot.bin.vulkan`, to go back later.
2. Upload the new `eboot.bin` and `build/game.pdpackz` beside it.
3. Add the line `GPU = pdirect` to `mkw.ini`.

`logs/mkw.log` then says `pdirect: <n> shaders in /app0/game.pdpackz`. For Vulkan again, set `GPU = vulkan`; for the
earlier build, rename the file back.

Do not use `tools/ps5/deploy.py --game` for this: it replaces the whole title folder, the RomFS included.

## 7. Shaders that are still missing

What the pack lacks is not drawn. The title writes each such variant to `logs/pdirect-missing.txt`. Play for a while,
fetch the file, then add them and upload the new pack:

```sh
uv run python "$pdirect/tools/replay/prep_shaders.py" pdirect-missing.txt build/spirv-pdirect build/more.pdpack \
    --jobs 4 --unwritten-w
uv run python "$pdirect/tools/pdpack.py" merge build/game.pdpack build/more.pdpack build/all.pdpack
mv build/all.pdpack build/game.pdpack
uv run python "$pdirect/tools/pdpack.py" compress build/game.pdpack build/game.pdpackz
```

Delete the console's `pdirect-missing.txt` afterwards, or it lists them again.

## When something fails

| What you see | Cause |
|---|---|
| `MKW_GPU must be null or vulkan` | The title was built without `--pdirect` |
| `pdirect: no shader pack at ...` | `game.pdpackz` is not beside `eboot.bin`, or it is damaged |
| Objects or effects are missing in the picture | Look into `logs/pdirect-missing.txt` (section 7) |
| `prep_shaders: MISSING <key>` | That program is not in `build/spirv-pdirect`: another game version, or one the game built in play (`MKW_SPIRV_DUMP`, `translate.py --dumped`) |

**How far this guide is tested** (02/01/2027, WSL, game 1.9.0): the commands for the libraries, ProsperoDirect, the game's
build and the whole shader pack were run on a PC that already had the toolchain, the generated C and the shaders'
SPIR-V; `translate.py --mesh-own-sizes` was repeated on a sample only. This exact build and pack have not run on a
console yet.

Report problems with `logs/mkw.log` and the game version, never with a pack, shaders or other files of the game.
