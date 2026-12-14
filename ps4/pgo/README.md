# PGO for the PS4 renderer

The PS4 build compiles `runtime/nvn/vulkan/*` and `runtime/nvn/rqueue.c` with `-O2` and no profile. PGO (profile-guided
optimization) lets the compiler lay out the renderer's hot paths (draw dispatch, the recorder, buffer and descriptor
updates) from a run instead of a guess. It is opt-in: the shipping build is unchanged.

| `PS4_PGO` | What it compiles the renderer with |
|---|---|
| `off` (default) | nothing; the same flags and the same code as before |
| `use` | `-fprofile-use=ps4/pgo/render.profdata` |
| `generate` | `-fprofile-generate`, for a training run that writes `.profraw` files |

Only the renderer is instrumented or optimized with the profile: the game's generated C (`generated-ps4/`, `-O1`) and
the rest of the runtime keep their flags, so their code is the same in every build.

## Building with the profile

```sh
RETRI_PS4_PGO=use JOBS=3 RETRI_PS4_VERSION=00.92 bash ps4/build.sh
```

`RETRI_PS4_PGO_PROFILE=<file>` reads another profile. Without the file, `use` stops at configure time.

## Training the profile

```sh
ps4/pgo-train.sh                    # build the native twin with -fprofile-generate, run it, write ps4/pgo/render.profdata
FRAMES=1800 ps4/pgo-train.sh        # longer session
GAME_FILES=~/Games/extracted ps4/pgo-train.sh
```

The script needs the same things as a normal Linux build (see [docs/linux.md](../../docs/linux.md)) and your own
extracted game files. It:

1. generates `generated-ps4/` if it is missing (`make gen GEN=generated-ps4 GAME=eow DYN_BASE=1`);
2. builds `build/pgo-train/eowrecomp` with `PGO=generate`, which adds `-fprofile-generate -march=btver2` to the
   renderer only (the same CPU as the console);
3. runs it with `--play`, a scratch save dir and a 960x540 window (540 lines: the renderer's CPU work doesn't depend on
   the pixel count), with scripted input that leaves the title screen and reaches a field, and stops by itself after
   `FRAMES` rendered frames (`LARECOMP_WINDOW_SHOT` + `LARECOMP_EXIT_AFTER_SHOT`, with `LARECOMP_EXIT_PROFILE=1` so the
   profile is written before the test path's `_exit`); a `timeout` guards the run. A kill writes nothing, so the run has
   to end by itself;
4. merges the `.profraw` files with `llvm-profdata-21` into `ps4/pgo/render.profdata` and prints its size.

The profile comes from the Linux twin because the console target (`x86_64-pc-freebsd12-elf`) has no
`libclang_rt.profile` in the kit and no console is attached to the build. Clang keys PGO data by function control
flow, not by target, so the console build reads it; functions whose flow differs (the `#ifdef __ORBIS__` halves of
`exec.c` that the twin doesn't compile) are left without a profile and keep their normal `-O2`. The training build
uses `-march=btver2` and `DYN_BASE=1` to keep that difference to those blocks only.

### On the console

`PS4_PGO=generate` builds a training eboot: the host clang's x86-64 profile runtime is linked in, with
`ps4/profile_rt_shims.c` for the glibc-only entry points it was built against (`__vsnprintf_chk`, `prctl`, ...). It
links and passes the FSELF check; it has not been run on a console here. Set
`LLVM_PROFILE_FILE=/data/retri/pgo/render-%p.profraw`, play up to a frame shot
(`LARECOMP_WINDOW_SHOT=<frame> LARECOMP_EXIT_AFTER_SHOT=1 LARECOMP_EXIT_PROFILE=1`, which writes the profile before
the test exit), pull the files over FTP and merge them with `llvm-profdata`. This is the profile to use when the
renderer's PS4-only code matters: it covers every block the native twin can't compile. It is not exercised by CI here
(the committed profile was trained on the twin).

## When the renderer changes

The profile is tied to the renderer sources. After a change in `runtime/nvn/vulkan/*` or `runtime/nvn/rqueue.c`, run
`ps4/pgo-train.sh` again and rebuild with `use`; a stale profile is not an error (clang drops the functions whose
control flow changed), it just loses the gain there. The `.profdata` is committed when it stays small
(≤ 5 MB); larger ones stay in `build/` and only the script is committed.

## Measured

Numbers from 2026-12-14 on the development machine (Ryzen 5 5600G, WSL2, llvmpipe; the console was not available).
The committed profile: 900 rendered frames of the twin at 960x540 (scripted input through the title into
`EV_LinkAdventure`), 867 functions, 183,400 bytes.

| | `off` | `use` |
|---|---|---|
| PS4 `eboot.bin` (00.92) | 325,839,440 B | 325,855,808 B (+16 KB, +0.005%) |
| renderer compile (11 TUs, `-j3`) | 3.69 s | 3.74–3.79 s (+1–2%) |
| twin renderer CPU, 540p | 1.8 ms/frame | 1.7 ms/frame |
| twin renderer CPU, 108p | 1.7 ms/frame | 1.5 ms/frame |
| twin fps, 540p | 11.3 (median of 147 2-s intervals) | 12.6 (105) |

The frame rate on the twin is not a clean measure: llvmpipe spends 73–83 ms a frame on the GPU against ~1.8 ms of
renderer CPU, the scenes the scripted run reaches differ (2.5k–5.4k draws), and the run-to-run spread is larger than
the difference. The renderer CPU per frame is consistently lower with `use` (5–12% across runs). The console's frames
are ~33 ms of GPU time with a much larger renderer share, so the profile is worth a run on hardware; this page does
not claim a console gain without one.

`PS4_PGO=off` produces the same compile and link commands as the build before this option (checked against the
unmodified `ps4/CMakeLists.txt`), and the one runtime file it touches, device.c's exit hook, is compiled out: under
`off` it preprocesses to the same code as the base commit, and two build directories produced the same `retri_ps4`
ELF. The FSELF wrapper `build.sh` puts around it differs in 16 bytes between directories, so compare ELFs for
byte-for-byte. A stale profile is handled per function: `exec.c` keeps the data of 142 functions; 12 more (the
PS4-only ones: `vk_cmd`, `vk_wait_seq`, `vk_exec_init`, ...) report a control flow mismatch and keep their plain
`-O2` code.

