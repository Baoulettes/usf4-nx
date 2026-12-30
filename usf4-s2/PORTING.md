# usf4-nx on Switch 2: porting plan

Base: usf4-nx commit `0363f85` (0.7.6), the last version that renders with Vulkan.
Nothing below has run on a Switch 2 yet.

## Step 0: two tests on the console
1. Build and run `ounce-devkit/examples/vulkan-clear` (OunceVK works).
2. Build and run `probe/` (result in `sdmc:/s2probe.log`). Start it the same way you
   will start the game (hold R on a native Switch 2 game).

        docker build -t ounce-devkit ounce-devkit/
        cd usf4-s2/probe && docker run --rm -v "$PWD:/build/probe" -w /build/probe ounce-devkit make

Go on if the 3 GiB allocation, the read-only page and the fault handler all pass.

## Step 1: toolchain
- Use libounce's `cmake/Switch2.cmake`. Keep from `tools/switch/cmake/switch-devkitA64.cmake`:
  the REXGLUE_* options, `-ftls-model=local-exec`, the defines and `--no-relax`.
- CPU flags: `-mcpu=cortex-a78c+crypto` instead of the A57 flags.
- `sdk/cmake/rexglue_switch.cmake`: drop REXGLUE_SWITCH_NVK_SDK, expat and the repacked
  Mesa; link OunceVK (`-lvulkan -lnx`).
- Stub `switch_sysclk`, `switch_apm`, `switch_saltynx` and the `--wrap=nv*` hooks in `switch_perf`.
- Turn off the custom-driver paths (`patch_nvk_set4`, `nvk_switch_draw`) in `sa2_native_draws.cpp`.

## Step 2: guest memory (the real work)
`guest_memory_switch.cpp` and `mapped_memory_switch.cpp` rely on svcMapProcessCodeMemory and
svcMapProcessMemory, which the game permissions on Switch 2 do not include.
- Replace the window with one `memalign`'d 3 GiB heap block.
- Use `guest_translate.h` in `sdk/resources/templates/codegen/pch_h.inja`, then regenerate.
  Check the D-form split macros there too: they must translate the final address.
- Apply the same translation in the SDK's TranslateVirtual / physical heaps and in every
  `membase + address` in `sdk/src` and `app/src`.
- Write watches: svcSetMemoryPermission on the block. One view, so one page per watch.
- Keep the fault handler (`exception_handler_switch.cpp`) for watches and MMIO; remove its
  lazy view mapping. Test that resuming after a fault works (the probe only tests delivery).

## Step 3: boot, then speed
- Order: boots to log, menus, training fight.
- Start at 540p. On Switch 1 this renderer did 53.5 fps at 720p with the CPU at 1887 MHz.
- If the render thread is too slow, move the newer Renut renderer (HEAD) to plume's Vulkan
  back end instead of deko3d. It used far less CPU on Switch 1.

## Not needed
The forwarder. Run the NRO from hbmenu.
You need your own disc dump to generate the code and shaders (`docs/building.md`).
