# OpenBGI · BGI（Ethornell）引擎 Nintendo Switch 移植（Nintendo Switch Port）

[![Build Nintendo Switch Homebrew](https://github.com/postskt/openbgi-switch/actions/workflows/switch_build.yml/badge.svg)](https://github.com/postskt/openbgi-switch/actions/workflows/switch_build.yml)
[![Download latest](https://img.shields.io/badge/⬇️_下载最新版_v0.2.0-e60012?logo=nintendo3ds&logoColor=white)](https://github.com/postskt/openbgi-switch/releases/latest)
[![License](https://img.shields.io/badge/License-GPL--2.0-blue)](LICENSE)

## ⬇️ 一键下载 | One-click Download

| 文件 | 用途 |
|---|---|
| [`bgi.nro`](https://github.com/postskt/openbgi-switch/releases/latest/download/bgi.nro) | 放入 SD 卡（如 `sdmc:/switch/openbgi/`），homebrew 菜单直接运行 |
| [`bgi.nso`](https://github.com/postskt/openbgi-switch/releases/latest/download/bgi.nso) | NSP 打包用 ExeFS `main`（配合 `bgi.nacp`） |

> 正式版下载见 [Releases](https://github.com/postskt/openbgi-switch/releases)，开发构建见 GitHub Actions。**本项目不分发任何游戏资源**，请使用合法拥有的 BGI 引擎游戏数据。


## v0.2.0 更新

- 支持 MPEG-1 PS 视频和 MP2 音频播放，使用 [PL_MPEG](https://github.com/phoboslab/pl_mpeg)（MIT）。其他视频编码仍可能无法播放。
- 优化 1080p 画面提交、透明立绘缩放和 CBG 图像解码。重复使用的大型 CBG3 图层额外缓存上限为 32 MiB。
- 兼容性和性能数据见[测试说明](docs/switch-v0.2.0.md)。不包含游戏资源。

本项目为 **OpenBGI**（BGI / Ethornell Galgame 视觉小说引擎 C99 开源重实现）的 **Nintendo Switch 平台原生移植版**。

---

## 📌 开源协议与使用条款（License & Terms of Use）

1. **开源与自由修改**：本项目继承上游开源协议（GPL-2.0-only），完全开源。允许任何个人、爱好者或非商业研究者自由克隆、学习、阅读、调试、修改与二次开发。
2. **严格禁止商用（Non-Commercial Only）**：
   - **严禁**将本项目源码、编译生成的二进制产物（包括但不限于 `.nro`、`.elf`、`.nsp`）用于任何商业盈利行为。
   - **严禁**进行任何形式的有偿打包、商业售卖、付费移植定制服务、赞助墙挂载或任何形式的变相收费分发。
3. **衍生项目必须开源（Share-Alike / Copyleft）**：
   - 任何基于本项目代码修改、优化、移植或衍生的新版本，**必须同样以开源方式完整公布所有修改源码**。
   - 严禁闭源发布，严禁转换为商业专有软件。

---

## 🔗 参考项目与致谢（Upstream Reference）

- **上游原版仓库**：[Cytlan/openbgi](https://github.com/Cytlan/openbgi.git)
- **OpenBGI 官方网站**：[OpenBGI.net](https://openbgi.net)
- **致谢**：感谢 Cytlan 及 OpenBGI 开源社区对 BGI/Ethornell 引擎的精密逆向与重实现，使得 Lump of Sugar、August 等社的大量经典视觉小说作品得以在现代系统上跨平台延续。

---

## 🎮 Nintendo Switch 移植版特性

- **1280×720 原生渲染管线**：
  - 基于 SDL2 硬件加速渲染，强制锁定 720p 逻辑分辨率（`SDL_RenderSetLogicalSize`）；
  - 4:3 比例传统游戏自动保持等比居中并生成两侧黑边，宽屏作品点对点满屏，防撕裂并保持 60 FPS 垂直同步。
- **全套手柄与触控控制**：
  - **A 键**：对话推进 / 确认 / 鼠标左键；
  - **B 键**：取消 / 隐藏对话框 / 呼出右键菜单；
  - **X 键**：自动播放模式（Auto Mode）；
  - **Y 键**：文本履历回溯（Backlog）；
  - **R / ZR 键**：快进跳过（Skip / Fast Forward）；
  - **Plus (+) 键**：系统菜单 / 设置；
  - **左摇杆**：平滑模拟鼠标光标移动；
  - **电容触摸屏**：支持点按、双击与触控拖拽，还原原生平板触控体验。
- **低延迟流式音频**：
  - 基于 SDL2 Audio 实现 16-bit 44.1kHz 双声道实时拉取，精准还原 BGI 软件混音器表现。
- **FreeType2 与 Switch 共享字库**：
  - 支持读取内置字体文件（`romfs:/font.ttf` 或 `sdmc:/switch/openbgi/font.ttf`）；
  - 缺省时自动调用 libnx 接口读取 Switch 固件自带的 CJK 系统共享字库（`PlSharedFontType_Standard`），免除乱码困扰。
- **沙盒文件系统与安全重定向**：
  - 游戏原版 `.arc` 只读资产一律通过虚拟光驱 `romfs:/` 安全读取，支持逐层大小写不敏感匹配；
  - 存档数据（`Save/`）与注册表模拟（`registry.txt`）严格重定向到可写介质 `sdmc:/switch/openbgi/saves/`，保障 Switch 虚拟光驱只读安全。

---

## 🛠️ 项目构建方向与流程

本项目提供 **三种构建方向**，满足不同场景下的使用需求：

### 方向一：GitHub Actions 云端容器自动化构建（推荐，零环境门槛）
无需在本地搭建臃肿的交叉编译环境，仓库已内置 GitHub Actions 工作流（`.github/workflows/switch_build.yml`）：
1. 将本项目 Fork 或推送到你的 GitHub 仓库；
2. 进入仓库顶部的 **Actions** 页面，找到 **`Build Nintendo Switch Homebrew (OpenBGI)`**；
3. 点击 **Run workflow** 即可在官方 `devkitpro/devkita64:latest` 容器内完成依赖拉取与全自动构建；
4. 构建完成后，直接在页面底部的 **Artifacts** 下载打包好的 `openbgi-switch-homebrew.zip`（内含 `bgi.nro` 与 `bgi.elf`）。

### 方向二：本地 devkitA64 交叉编译
在已安装 devkitPro 的环境（Linux 或 Windows MSYS2）下：
```bash
# 1. 安装 Switch 核心开发依赖库
dkp-pacman -Syu --noconfirm switch-dev switch-sdl2 switch-freetype switch-libvorbis switch-zlib make

# 2. 导出环境并编译
export DEVKITPRO=/opt/devkitpro   # Windows 下通常为 /c/devkitPro
make -f Makefile.switch -j$(nproc)
```
构建成功后将在 `bin/switch/` 下生成 `bgi.nro`。

### 方向三：独立单 NSP 封装（杜绝外挂 SD 卡）
根据 Galgame 独立打包规范，将游戏数据完整封入单个安装包：
1. 将游戏的全部资产（`system.arc`, `sysprg.arc`, `data*.arc` 等）放入 `romfs/` 目录；
2. 运行内置的 NSP 封装工具：
   ```bash
   python tools/switch/package_nsp.py \
       --nro bin/switch/bgi.nro \
       --romfs romfs \
       --keys keys.dat \
       --titleid 0100B61000010000 \
       --title "游戏名称" \
       --author "开发商" \
       --icon icon.png
   ```
工具将结合 `hacbrewpack` 生成在 Switch 官方主界面直接安装运行的独立 NSP 安装包。

---

# OpenBGI 原版说明 (Original OpenBGI)

OpenBGI is an open-source reimplementation, in C99, of Ethornell's
"Buriko General Interpreter" (BGI), the visual-novel engine.  It is
reverse-engineered function by function from the `tayutama.exe` build
(ver 1.69, build 444.2, with the "Wave Master" sound library) and
extended to run the scripts of the engine's other builds, from ver 1.58
to ver 1.669 (`docs/versions.md`).  Every function keeps the original's
results for the same inputs, including its result codes and quirks.  The
Windows specifics sit behind an OS layer (`inc/bgi/os.h`) with a Win32
back end, a Linux back end (X11, FreeType, ALSA) and a WebAssembly back
end (a canvas, the game's files over a websocket; `docs/wasm.md`).

* Website: [OpenBGI.net](https://openbgi.net)
* Discord: <https://discord.gg/3zFTJWUNt7>

**OpenBGI is a work in progress.**  Expect bugs and missing pieces;
please report bugs and issues in our
[Discord](https://discord.gg/3zFTJWUNt7).

**OpenBGI is not a Visual Novel development platform.**  If you wish to
develop a VN on the Ethornell/BGI platform, then you must contact Buriko
Co., Ltd.

## Games

The games we have been working on, with the engine build each one needs
(`docs/versions.md` has the details of the builds):

| Game | Product name | Engine version | Status |
|---|---|---|---|
| Nursery Rhyme (trial) | `NurseryRhymeTrial` | 1.58 | Very playable |
| Nursery Rhyme | `NurseryRhyme` | 1.64 | Very playable |
| Itsuka, Todoku, Ano Sora ni. | `ItsukaTodokuAnoSorani` | 1.66 | Mostly playable |
| Tayutama -Kiss on my Deity- (trial; the reference build) | `Tayutama` | 1.69 build 444 | Very playable |
| Tayutama -Kiss on my Deity- | `Tayutama` | 1.69 build 451 | Very playable |
| Tayutama -It's happy days- | `TayutamaHD` | 1.69 build 472 | Very playable |
| Prism Rhythm | `PrismRhythm` | 1.494 | Very playable |
| Diamic Days | `DiamicDays` | 1.529 | Very playable |
| Gakuou -THE ROYAL SEVEN STARS- | `Gackoh` | 1.535 | Very playable |
| Gakuou -It's Heartful Days!!- | `Gackoh_HD` | 1.547 | Very playable |
| Hanairo Heptagram | `HanairoHeptagram` | 1.553 | Very playable |
| Magical Charming! | `MagicalCharming!` | 1.573 | Very playable |
| Sekai to Sekai no Mannaka de | `SekaiToSekaiNoMannakaDe` | 1.588 | Very playable |
| Unmei Senjou no Phi | `UnmeisenjouNoPhi` | 1.599 | Very playable |
| Kodomo no Asobi | `KodomoNoAsobi` | 1.616 | Playable |
| Sen no Hatou, Tsukisome no Kouki (trial) | `SenNoHatouTsukisomeNoKouki` | 1.636 | Testing in progress |
| Tayutama 2 -After Stories- | `Tayutama2AS` | 1.640 | Playable |
| Wakabairo no Quartet | `WakabaironoQuartet` | 1.653 | Playable |
| Nekotsuku, Sakura. | `NekoTsukuSakura` | 1.654 | Somewhat playable, glitchy |
| Madohi Shiroki no Kamikakushi | `MadoiShirokinoKamikakushi` | 1.659 | Boots, but crashes in prolouge |
| Yumahorome | `Yumahorome` | 1.662 | Boots, but crashes in prolouge |
| Arcana Alchemia | `ArcanaAlchemia` | 1.667 | Testing in progress |
| Haruka Ao no Hanayome ni | `HarukaAonoHanayomeni` | 1.669 | Testing in progress |

### Definitions

* Verified - Extensive test against all aspects of the game; Visuals, paths, choices, saving, loading, system settings, and a complete 1:1 verification against executed bytecode. Visuals are indistinguishable from the original release.
* Very playable - No noticeable glitches were encountered during gameplay. Skipping, saving, reloading, sound, cutscenes and choices all work as expected through extended gameplay. Not comprehensively tested, but confidently playable from start to finish.
* Mostly playable - Same as very playable, but more limited gameplay testing.
* Playable - Some visual glitches noticed, or incomplete gameplay testing.
* Somewhat playable - Incomplete gameplay testing. Obvious glitches noticed. May crash.
* Boots - Title screen reached, but will crash in-game. Gameplay testing impossible.
* Testing in progress - Runs basic boot routine, but nothing more is known at this time.

### Testing scope

Apart from the trial of Sen no Hatou, Tsukisome no Kouki (August), whose
build is surveyed but not yet playable, Fortune Arterial (August),
which boots (`--no-disc-check`), and Yoake mae yori Ruri iro na
(August, 1.658.2 on the 1.659 profile), whose prologue plays, only Lump
of Sugar games have been tested so far.  We are interested in testing other BGI-based games: if you have one, tell us how it goes in
our [Discord](https://discord.gg/3zFTJWUNt7).

Testing happens on a case-by-case basis, and to exercise newly implemented opcodes and subsystems. The is currently no extensive testkit again individual games, except booting up a game and actually playing it.

## Building

    make              Linux (gcc or clang; X11, Xext, FreeType, optionally
                      ALSA, fontconfig and libvorbisfile via pkg-config)
    make win          Windows through MinGW (i686-w64-mingw32-gcc)
    make wasm         the browser through Emscripten (emcc) -> bin/wasm/openbgi.html;
                      `node tools/wasm/server.js <game dir>` serves it (docs/wasm.md)
    make tools        the command-line tools: bin/bpasm, the assembler /
                      disassembler of the game's programs (docs/asm.md);
                      bin/bgiscn, the decompiler / compiler of the scenario
                      files (docs/scenario.md); bin/bgidump and bin/bgipack,
                      which turn a game's archives into editable files and
                      back, for translations (docs/dump.md)
    make check        syntax-check every translation unit with -pedantic
    make test         build and run tests/
    make clean

Plain `make` only, no autotools / CMake.  Objects go to `obj/<platform>/`,
binaries to `bin/`.  `VORBIS=vorbisfile|stb|none` selects the Vorbis
decoder, `OPT=...` the optimisation flags; `docs/building.md` has the
details, the optional dependencies and the state of the Windows and
WebAssembly builds.

## Running

    cd <the game's directory>   # ipl._bp, system.arc, sysprg.arc, ...
    /path/to/bin/bgi [arguments as for the original]

or `bin/bgi "<the game's directory>"` from anywhere: the directory given
(or the one holding the archive or program file given) becomes the game
directory, as if the engine were started there.

or just `bin/bgi` from anywhere: started outside a game directory (no
`system.arc` or `ipl._bp` where it runs, no path given) the engine opens
a "Select game" window - the games it has run before, or a directory
to pick, with the game it finds there named; "Advanced" uncovers the
engine profile and extra options, Launch starts it and records the
directory in `games.json` for the next time.

The engine build a game needs is chosen from the game's `ipl._bp` through
`games.json`, which also holds the profiles themselves: the engine writes
the default one next to `bgi` on its first run (a game's own directory
may carry one too) - see `docs/versions.md`.  `--engine=NAME` forces a
profile, `--list-engines` prints them, `--productname=NAME` gives the
product name the game's scripts check for (with `--engine=`, a game that
`games.json` does not know runs without an entry), `--games=PATH` names
another table, `--enable=FAM:OP` / `--disable=FAM:OP` override single
opcodes; these options are removed before the rest of the command line
reaches the original's parser.  The original's own options such as `"Do
not use mutex."` (needed for a second instance in the same directory)
work as before.  A game path with spaces in it may be passed as one
argument (`bin/bgi "$HOME/VN/[August] Fortune Arterial"`), as
may an option's value (`--games="$HOME/VN/my games.json"`).

A game copied straight from its disc carries the disc marker, a 16-byte
file named like the product (`Tayutama`, `HanairoHeptagram`,
`YoakemaeyoriRuriirona`, ...) that holds `0123456789ABCDEF`, and every
boot program quits at once when it finds that file next to the game -
the disc is meant to be installed, not run.  The engine hides the marker
from the scripts (a file named like the product, or one without an
extension holding those 16 characters), so such a copy starts;
`--disc-marker` gives the original's behaviour back.

Some of the older games (Fortune Arterial among them) check their
registration at boot: `comap.dat`, written for the machine by the
game's registration program `reg.exe`, which wants the disc and runs on
Windows only.  OpenBGI does not start that program, so without a
`comap.dat` made for the machine the boot program asks for the disc;
`--no-disc-check` counts the game as registered.

Movies: the frame-sequence movies of the later builds (`docs/bfmovie.md`)
are decoded by the engine itself.  The opening movies in common formats
(`.mpg`, `.wmv`, ...) go through DirectShow on Windows, as in the
original; on Linux, and on Windows when DirectShow cannot render a file,
the engine plays them through the `ffmpeg` and `ffprobe` programs when it
finds them on the PATH or next to `bgi` (no library is linked: the video
comes in through a pipe, the sound through the engine's own mixer).
Without them the movie is skipped (a note on stderr says so) and the
game goes on, as before.

The later builds (1.529 on) open their window at the size their scripts
ask for, which is the game's own resolution scaled down when the
picture would not fit the screen - the picture is scaled into the window
as the original does with the "81 64" instruction.

The engine's own messages (script errors, notices, the installer) are
shown in English; `--lang=ja` or `BGI_LANG=ja` selects the Japanese
originals, which stay in the binary (`tools/messages.txt` holds both, the
text engine's character tables and the player-facing dialog labels are
never translated).  Message boxes raised by the game's own scripts (the
"B0 80 .. 82" instructions and the installer prompts of the `_bp`
programs) carry whatever text the script passes and are marked with a
"(script)" suffix in their caption, so that an untranslated box can be
told from an engine message.  The window title is the game's own
followed by " - OpenBGI".

The same binary looks inside the game's archives: `--list=ARCHIVE`
prints every entry with what it is (a CompressedBG image and its size, a
BW sound and its codec, a program, a compiled scenario, a BF_Movie);
`--extract=ARCHIVE` writes the entries into a directory (`--out=DIR`,
default the archive's name without its extension) as the engine sees
them after the DSC layer, with `--raw` as stored, with `--convert` turned
into common formats (images as .bmp, sounds as .wav - Vorbis only with a
decoder built in -, BF_Movie frames as one .bmp each); `--entry=NAME`
picks one entry.  `bin/bpasm` (`make tools`) disassembles and assembles
the programs (`docs/asm.md`) and decompiles them to the C-like source
they were written in and compiles that back (`docs/bpc.md`; an edited
source may name the engine's memory through declared variables -
`global int gAbort @ 1124;` - and records - `stSprite[i].x` -, keep its
texts as `#define`d constants and share all of it through `#include`);
`bin/bgiscn` does the same for the scenario files of every build (the
1.494+ containers, the headerless files of 1.66 / 1.69, the 16-bit
scenes of 1.64) and repacks the archive (`docs/scenario.md`).

For what the original cannot do - a message longer than its window,
UTF-8 text in every generation, languages written from right to left -
OpenBGI has instructions of its own, the "EF xx" family, which a game's
programs call when they are rebuilt for it (`docs/obgi.md`).

To translate a game, `bin/bgidump GAMEDIR DUMPDIR` dumps every archive at
once - the programs and scenario files decompiled, the pictures as PNG,
the sounds as Ogg Vorbis, the tables as JSON - and `bin/bgipack DUMPDIR
OUTDIR` builds the archives again from the dump, compiling and encoding
what was edited and copying the rest from the originals unchanged
(`docs/dump.md`).

`--debug` opens the debugger with the game (`--debug=pause` holds the
scripts until F5); F12 in the game's window opens and closes it at any
time.  It shows the threads with their stacks and listings, the loaded
programs, the bitmap slots, the display objects, the sound channels, the
memory areas and a log, and pauses, steps and breaks the VM
(`docs/debugger.md`).  Not in the WebAssembly build.

The Windows build needs no Japanese system locale and no locale
emulator: it calls the wide-character API of Windows and converts the
games' Shift-JIS file names, titles, messages and font names itself, and
a game may sit in a directory whose name Shift-JIS cannot spell
(`docs/os_layer.md`, "Strings").

The Linux build keeps its settings (the original's registry values) in
`~/.config/bgi/`.  Fonts: `BGI_FONT_GOTHIC`, `BGI_FONT_MINCHO` or
`BGI_FONT` name a font file to use instead of what fontconfig / the font
directories offer for "ＭＳ ゴシック" / "ＭＳ 明朝".

## Layout

    inc/bgi/        headers, one per module (gfx/ for graphics, snd/ for
                    sound, sysobj/ for the script-visible system objects)
    src/core/       archives, decoders (DSC, CBG, SDC, BF_Movie), files and
                    paths, save files, strings, the loader queue, JSON;
                    arcread.c, the tools' archive reader, and what only
                    the tools use: the DSC, CBG and BF_Movie encoders, PNG
                    and zlib streams
    src/asm/        the assembler / disassembler of the programs (bin/bpasm); the
                    preprocessor of the source languages (#include, #define)
    src/bpc/        the decompiler / compiler of the programs (bin/bpasm -D / -C)
    src/scn/        the scenario files: container, command table scan,
                    decompiler and compiler (bin/bgiscn)
    src/dump/       dumping a game's archives into editable files and
                    packing them again (bin/bgidump, bin/bgipack)
    src/vm/         the script machine: threads, the scheduler, the opcode
                    families (ops_base, ops_sys, ops_sys81, ops_gfx0 .. 2,
                    ops_snd, ops_ext0, ops_ext1), the tracing aids
    src/wait/       wait objects (text output, tweens, menus, loads, ...)
    src/sys/        the engine object, main window, display and presentation,
                    input, cursor, panels, child windows, text entry,
                    dialogs, CPU identification, the game chooser
                    (launcher.c); install/ the installer
    src/sysobj/     the system objects of the "80 8x .. 80 Dx" instructions:
                    names, flags, the global database, message history,
                    rings, locks, dicts, string tables, hit targets, events
    src/gfx/        bitmaps and blitters (blit*.c), the bitmap manager, fonts,
                    display objects (sprite, map, filter, knob, effector),
                    background/ (the twelve background types), mgr/ (the
                    graphics manager), window/ (the message window), text/
                    (the text engine and layout), particle/ and rain, movies
    src/snd/        the sound manager, wm/ (the Wave Master library), bw/
                    (the BW container and its codecs)
    src/dbg/        the debugger (--debug / F12), views/ its panes
    src/os/         the OS layer: os_common.c, posix/, win32/, wasm/
    tools/          messages.txt -> inc/bgi/msg.h (every Shift-JIS string of
                    the binary, with English translations); win32stub/ and
                    wasmstub/ (the syntax-check stand-ins); wasm/ (the asset
                    server, the page, the browser-less simulator)
    tests/          unit tests (make test)
    docs/           Markdown documentation of the subsystems

`CONVENTIONS.md` has the naming, formatting and commenting rules.  Of the
docs, `building.md` covers the builds and their
optional dependencies, `vm.md` the VM, `versions.md` the engine builds
and the profiles, `bfmovie.md` the frame-sequence movies of the later
builds, `sound.md` the Wave Master library and the BW container,
`os_layer.md` the OS interface, `wasm.md` the browser build, `asm.md` the
assembler / disassembler and its listing format, `scenario.md` the
scenario files, their source language and the translation workflow,
`dump.md` the dump and pack tools and the files of a dump,
`debugger.md` the debugger, `panel_system.md`, `particle_rain.md` and
`child_edit_dialogs.md` the subsystems they name.

Development switches (environment): `BGI_MSGBOX_STDERR=1` (message boxes
print and take their default button), `BGI_TRACE`, `BGI_TRACE_FROM`,
`BGI_TRACE_LAST`, `BGI_TRACE_OPS` (instruction traces, see
`src/vm/trace.c`), `BGI_OPSTAT=<file>` (the executed opcodes),
`BGI_INPUT_DEBUG=1`, `BGI_SND_DEBUG=1` (music opens, loop restarts),
`BGI_PANEL_DEBUG=1` (the buttons of every panel at its start and the
events it queues), `BGI_DEBUG_OVERLAY=1` (the debugger over the game's
picture instead of in a window of its own).

## Special Thanks and Honourable Mentions

### Special Thanks

* Darios Sawm / Buriko Co., Ltd.
* [Anonymous]
* minirop
* Galladite
* txt231

### Honourable Mentions

* The BGI tools of the community:
  * [GARbro](https://github.com/morkt/GARbro) (morkt)
  * [arc_unpacker](https://github.com/vn-tools/arc_unpacker) (vn-tools)
  * [EthornellTools](https://github.com/arcusmaximus/EthornellTools)
    (arcusmaximus)
  * [VNTranslationTools](https://github.com/arcusmaximus/VNTranslationTools)
    (arcusmaximus)
  * [Bgi_tools](https://github.com/mchubby/Bgi_tools) (mchubby)
  * [engine_bgi](https://github.com/mnakamura1337/engine_bgi)
    (mnakamura1337)
  * [ethornell-tools](https://github.com/Jair4x/ethornell-tools) (Jair4x)
  * [bgi-extractor](https://github.com/mirinnano/bgi-extractor)
    (mirinnano)
  * [BGIextractor](https://github.com/myzert/BGIextractor) (myzert)
* [BGI](https://github.com/txt231/BGI) by txt231
* [ethornell-rs](https://github.com/xmoezzz/ethornell-rs) (xmoezzz)
* Operation Bellflower - [Adventures in the Ethornell
  Engine](https://www.operationbellflower.com/blog/adventures-in-the-ethornell-engine/part-1)

## License

OpenBGI is licensed under the GNU General Public License, version 2
(GPL-2.0); see `LICENSE`.
