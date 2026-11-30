# Design targets

## Static recompilation and the host

Translate the GameCube's PowerPC code ahead of time to C++23. Use native implementations for the guest hardware interfaces, including threads and interrupts, disc I/O, GPU, audio, controller ports, and memory cards. Keep the guest's memory layout, instruction side effects, and frame timing testable independently of host presentation.

Use Vulkan 1.3 throughout the desktop renderer on Windows, Linux, and macOS through MoltenVK. Keep the core portable to x86-64 and ARM64. Target playable performance on low-power Vulkan hardware, with the Raspberry Pi 4 as a measurement target.

The shared controller-friendly launcher, local disc validation, local builds, per-platform downloads, and GitHub release updates follow the other QilinRecomp projects. The current tree builds and tests the launcher framework and real disc validation contract. The Play action and player packages depend on a playable runtime.

## Performance and correctness

- Read disc files in place. Keep guest addresses and endian conversion explicit.
- Use direct calls for discovered functions and shared fallback handling for indirect calls. Keep trimming and idle-loop substitutions tied to measured, reproducible behaviour.
- Preserve the PowerPC floating-point rules. Test ordinary operations and explicitly fused instructions independently of the host compiler's optimization.
- Cache immutable GX state and Vulkan pipelines once the renderer has a matching implementation. Measure CPU time in guest code, host submission time, GPU time, memory, and frame pacing before tuning.
- Validate PAL and other regional variants independently if supported later. Keep any eventual frame-rate and aspect-ratio enhancements behind settings and test them separately from the stock presentation.

## Boot milestones

1. Fingerprint the USA executable and use the lifter's coverage report to establish which functions it can discover and translate.
2. Build a game-specific map of startup and hardware-facing functions. Run the entry point with bounded tracing and report the first unsupported call or machine behaviour.
3. Bring up disc, video, input, and audio together through the first rendered scene. Compare the scene and frame timings against a reference GameCube run.
4. Verify game progression and saves, and connect the shared player launcher and packaging workflows.

The native probe starts with GameCube post-bootstrap MSR, HID0, and HID2 values. The lifter supports reads and writes of these registers in supervisor mode, including HID0's instruction-cache-invalidate control and HID2's read-only DMA queue length. The native runtime uses fixed mappings and coherent memory. Register writes currently do not change address translation, schedule interrupts, or drive DMA.

The L2 register model treats invalidate as complete immediately because the runtime uses coherent host memory. The supervisor performance-monitor registers support the startup reset of MMCR0, MMCR1, and PMC1 through PMC4. The guest can freeze and seed the counters. Active event counting and counter interrupts are unsupported, and unsupported control writes trap with a diagnostic.

The boot probe implements the Processor Interface cause and mask, the Memory Interface interrupt mask, DSP interrupt enables and flags, and the Audio Interface's stopped control state. These registers preserve the guest's startup settings. Hardware interrupt flags update the Processor Interface. At idle and timed loop boundaries the probe invokes the SDK’s DSP, serial, disc, and video handlers, honoring the CPU, device, and OS masks. It invokes the SDK scheduler after the callbacks to run newly ready guest threads. The timer thread only flags a poll, and the active guest thread owns the device state. The headless VI tracks beam position and latches the four display comparators from the guest time base. The model keeps fractional beam timing at the 54 MHz setting. VI scanout is pending.

The EXI model preserves status, control, and immediate data independently for all three channels. It completes immediate reads and writes to empty slots and reports transfer completion through the Processor Interface when enabled. The IPL settings read copies synthetic, checksummed SRAM to MEM1 through EXI DMA. Optional local Western font bytes are available at the standard IPL font address through immediate and DMA reads. Other IPL commands, SRAM writes, and persistent console settings are pending. The Disc Interface exposes its read-only retail boot configuration. DOL-only startup diverges and stops at an unsupported EXI transfer through `0xCC00680C`.

The Video Interface clock select starts at the NTSC 54 MHz setting. The Serial Interface retains its polling configuration and communication buffer. Commands to empty controller ports complete with a per-port no-response error and can assert the Processor Interface interrupt when enabled. Headless VI registers preserve framebuffer and display setup. Video scan timing and live controller reads are pending.

The lifter supports supervisor-mode `dcbi` and the time-base-backed decrementer. Decrementer interrupt delivery is pending. The USA boot plan provides native equivalents for the three SDK cache synchronization routines and the verified 24 MiB mapping trampoline. The fixed mapping uses the host's coherent RAM and preserves the guest's translation-enabled return state.

ARAM DMA copies between MEM1 and a 16 MiB ARAM buffer. The DSP provides its bootstrap and ROM mailbox protocols, then selects the recompiled program by image fingerprint and length. The DSP lifter reads the known image from the supplied USA executable. Its C++ output stays in the local build. The headless audio DMA model clocks buffers and generates completion interrupts. It has no host audio sink.

The drive inquiry and disc reads use the Disc Interface registers and positional reads from the user's disc. The probe completes DMA synchronously and records completion and error flags. The guest SDK continues to choose runnable threads. The boot wrapper gives each selected guest thread a host stack and runs only one at a time. It handles initial thread launch and resume from the SDK’s `SelectThread` save point. Other context restores, including switches from exception handlers, are pending.

The DSP lifter reads the 20-entry primary and four-entry secondary mailbox dispatch tables from the verified local image and models the four addressable multiplier product registers. The boot probe uses the existing guest locked-cache mapping for the SDK’s enable routine and for the movie decoder’s `dcbz_l` cache-line clears. The GX front end implements the startup command-processor, pixel-engine, and Processor Interface FIFO registers. Write-gather stores produce 32-byte bursts in guest RAM. Linked bursts decode GX setup instructions, including CP, XF, and masked BP writes, and assemble vertex packets across burst boundaries. Pixel Engine tokens and draw completion latch separate interrupt flags, which the guest acknowledges through the PE control register. A GX display-list call decodes its aligned span of MEM1 with the same register state as the FIFO. If decoding stops inside a list, the probe reports both the list address and the FIFO position. The first list in the USA boot reaches an indexed triangle strip that needs a new vertex and primitive path.

The USA disc completes its first embedded-to-external framebuffer copy at GX FIFO byte 2127. With Vulkan enabled, the probe creates color and depth attachments on the first copy, transfers the requested 640 × 480 rectangle to a GPU-resident XFB, and applies the requested clear after the transfer. The XFB is kept in RGBA on the GPU. The startup quad backend handles direct float position and texture coordinates, one or two RGBA8 vertex colors, CMPR textures, the observed two-stage textured and single-stage raster-color TEV programs, alpha tests, and the startup cull modes. It reuses the Vulkan pipeline, upload buffer, and up to four recently used textures after comparing the source bytes. Single-stage CMPR modulation also handles the 40-vertex startup batch. The startup RGBA6 mode uses a 2 × 2 dither and six-bit source color before Vulkan blending. An alpha-only pass repeats the same coverage and alpha test with constant six-bit alpha. RGB blending still uses an eight-bit host attachment, and exact post-blend storage and framebuffer format reinterpretation remain pending. Guest-memory YUV packing, copy filtering, scanout, and additional draw state remain pending. Each submission waits for completion in this synchronous boot probe. The standalone Vulkan executable reads back pixels to test the draw, viewport scissor, copy, and rectangular clear. Host audio output is pending.

The boot shader sources are in `host/shaders`. Refresh the checked-in C++ word arrays from the repository root with glslang 16.6.0.

```sh
glslang -V --target-env vulkan1.3 --vn kBootQuadVertex -o host/shaders/boot_quad_vert.inc host/shaders/boot_quad.vert
glslang -V --target-env vulkan1.3 --vn kBootQuadFragment -o host/shaders/boot_quad_frag.inc host/shaders/boot_quad.frag
```

The USA disc includes a relocatable movie module in addition to the main DOL. The local build reads `movie_module.rel` from the disc, verifies its fingerprint, applies its relocations at the observed startup placement, and adds its executable sections and entry points to the PowerPC lifter. The guest still allocates and links the module at runtime. The boot probe verifies the relocated executable section against the locally generated hash before it enters the recompiled prolog. The native build currently targets the observed module and BSS addresses. The PowerPC lifter also handles two helpers that enter the straight-line return blocks of adjacent functions with their own register values.

When booting from an image, the probe uses Mario Kart's boot-memory layout to place the disc header, BI2, and FST in guest memory. The 40.5 MHz time base uses Mario Kart's monotonic guest clock and the host's startup date. The DOL-only path remains available for comparison.

The lifter models the FPSCR access instructions used by startup, including field masks, the reserved bit, the invalid-operation summary, and CR1 for the record forms. It stops if a write enables FP exceptions or requests a different rounding direction. Lifted arithmetic still uses fixed non-IEEE denormal handling and does not produce the full set of guest arithmetic flags.

The startup values and register behaviour were cross-checked against the [IBM 750CL processor manual](https://fail0verflow.com/media/files/ppc_750cl.pdf), [Dolphin's GameCube bootstrap](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/Core/Boot/Boot_BS2Emu.cpp), and [Dolphin's register model](https://github.com/dolphin-emu/dolphin/blob/master/Source/Core/Core/PowerPC/Interpreter/Interpreter_SystemRegisters.cpp).
